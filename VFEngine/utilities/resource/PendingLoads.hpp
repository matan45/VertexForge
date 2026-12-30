#pragma once
#include "ResourceLoadTypes.hpp"
#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace resource {

	// One load in flight and everyone who waits for it. Guarded by the mutex of the map that holds it.
	template <typename T>
	struct PendingLoad
	{
		std::vector<std::promise<std::shared_ptr<T>>> callers;
		LoadImportance importance = LoadImportance::Normal; // the strongest that any caller asked for
		uint64_t requestId = 0;                             // 0 until the scheduler has given one

		// VK-1939: every caller has a promise of its own, so each of them can poll its future.
		std::future<std::shared_ptr<T>> addCaller() { return callers.emplace_back().get_future(); }
	};

	template <typename Key, typename T, typename Hash = std::hash<Key>>
	using PendingLoadMap = std::unordered_map<Key, std::shared_ptr<PendingLoad<T>>, Hash>;

	// Answers the callers of one load, exactly once. Only the load's own job owns it: when the scheduler drops the job
	// without running it, the destructor takes the load out of the map and answers null (VK-1942). The map holds the
	// PendingLoad and never this object, or it would keep it alive.
	template <typename Key, typename T, typename Hash>
	class LoadDelivery
	{
	public:
		LoadDelivery(PendingLoadMap<Key, T, Hash>& pendingLoads, const Key& loadKey,
			std::shared_ptr<PendingLoad<T>> pendingLoad, std::mutex& pendingMutex, std::atomic<int32_t>& openCounter)
			: loads(pendingLoads), key(loadKey), load(std::move(pendingLoad)), mapMutex(pendingMutex),
			openLoads(openCounter)
		{
			openLoads.fetch_add(1, std::memory_order_relaxed);
		}
		~LoadDelivery() { deliver(nullptr); }
		LoadDelivery(const LoadDelivery&) = delete;
		LoadDelivery& operator=(const LoadDelivery&) = delete;

		// Caller holds the map's mutex.
		bool isShared() const { return load->callers.size() > 1; }

		// Takes the load out of the map, so nobody joins it any more. Caller holds the map's mutex. False when the
		// entry is gone or belongs to a newer load: the file was rewritten since (VK-1900), and this data is the old one.
		bool close()
		{
			closed = true;
			const auto it = loads.find(key);
			if (it == loads.end() || it->second != load) return false;
			loads.erase(it);
			return true;
		}

		// Never with the map's mutex held. The scheduler's mutex may be held.
		void deliver(std::shared_ptr<T> result) noexcept
		{
			if (delivered) return;
			delivered = true;
			if (!closed)
			{
				std::scoped_lock lock(mapMutex);
				close();
			}
			for (auto& caller : load->callers)
				caller.set_value(result);
			// Last: ResourceManager::cleanUp() waits for this before it takes everything down.
			openLoads.fetch_sub(1, std::memory_order_release);
		}

	private:
		PendingLoadMap<Key, T, Hash>& loads;
		const Key key;
		const std::shared_ptr<PendingLoad<T>> load;
		std::mutex& mapMutex;
		std::atomic<int32_t>& openLoads;
		bool closed = false;
		bool delivered = false;
	};

}
