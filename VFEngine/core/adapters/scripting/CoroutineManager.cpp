#include "CoroutineManager.hpp"
#include <algorithm>

namespace core
{
    value::Value CoroutineManager::waitForSeconds(uint64_t instanceId, double seconds)
    {
        auto promise = std::make_shared<value::AsyncPromiseValue>();

        PendingWait wait;
        wait.id = nextWaitId++;
        wait.scriptInstanceId = instanceId;
        wait.promise = promise;
        wait.type = WaitType::Seconds;
        wait.resolveTime = scaledElapsed + seconds;

        pendingWaits.push_back(std::move(wait));
        return value::Value(std::static_pointer_cast<value::PromiseValue>(promise));
    }

    value::Value CoroutineManager::waitForRealSeconds(uint64_t instanceId, double seconds)
    {
        auto promise = std::make_shared<value::AsyncPromiseValue>();

        PendingWait wait;
        wait.id = nextWaitId++;
        wait.scriptInstanceId = instanceId;
        wait.promise = promise;
        wait.type = WaitType::RealSeconds;
        wait.resolveTime = unscaledElapsed + seconds;

        pendingWaits.push_back(std::move(wait));
        return value::Value(std::static_pointer_cast<value::PromiseValue>(promise));
    }

    value::Value CoroutineManager::waitForFrames(uint64_t instanceId, int frames)
    {
        auto promise = std::make_shared<value::AsyncPromiseValue>();

        PendingWait wait;
        wait.id = nextWaitId++;
        wait.scriptInstanceId = instanceId;
        wait.promise = promise;
        wait.type = WaitType::Frames;
        wait.framesRemaining = frames;

        pendingWaits.push_back(std::move(wait));
        return value::Value(std::static_pointer_cast<value::PromiseValue>(promise));
    }

    value::Value CoroutineManager::waitForFixedUpdate(uint64_t instanceId)
    {
        auto promise = std::make_shared<value::AsyncPromiseValue>();

        PendingWait wait;
        wait.id = nextWaitId++;
        wait.scriptInstanceId = instanceId;
        wait.promise = promise;
        wait.type = WaitType::FixedUpdate;

        pendingWaits.push_back(std::move(wait));
        return value::Value(std::static_pointer_cast<value::PromiseValue>(promise));
    }

    void CoroutineManager::tickFrame(double scaledDelta, double unscaledDelta)
    {
        scaledElapsed += scaledDelta;
        unscaledElapsed += unscaledDelta;

        std::vector<uint64_t> due;
        for (PendingWait& wait : pendingWaits)
        {
            bool isDue = false;
            switch (wait.type)
            {
            case WaitType::Seconds:
                isDue = (scaledElapsed >= wait.resolveTime);
                break;
            case WaitType::RealSeconds:
                isDue = (unscaledElapsed >= wait.resolveTime);
                break;
            case WaitType::Frames:
                wait.framesRemaining--;
                isDue = (wait.framesRemaining <= 0);
                break;
            case WaitType::FixedUpdate:
                // Resolved only in tickFixedUpdate
                break;
            }
            if (isDue) due.push_back(wait.id);
        }
        resolveWaits(due);
    }

    void CoroutineManager::tickFixedUpdate()
    {
        std::vector<uint64_t> due;
        for (const PendingWait& wait : pendingWaits)
        {
            if (wait.type == WaitType::FixedUpdate) due.push_back(wait.id);
        }
        resolveWaits(due);
    }

    void CoroutineManager::resolveWaits(const std::vector<uint64_t>& waitIds)
    {
        for (const uint64_t waitId : waitIds)
        {
            const auto it = std::ranges::lower_bound(pendingWaits, waitId, {}, &PendingWait::id);
            if (it == pendingWaits.end() || it->id != waitId) continue;

            const auto promise = std::move(it->promise);
            pendingWaits.erase(it);
            promise->resolve(value::Value(std::monostate{}));
        }
    }

    void CoroutineManager::removeAllForInstance(uint64_t instanceId)
    {
        pendingWaits.erase(
            std::remove_if(pendingWaits.begin(), pendingWaits.end(),
                           [instanceId](const PendingWait& w) { return w.scriptInstanceId == instanceId; }),
            pendingWaits.end());
    }

    void CoroutineManager::clear()
    {
        pendingWaits.clear();
        scaledElapsed = 0.0;
        unscaledElapsed = 0.0;
    }
}
