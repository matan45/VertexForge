#include "PclPingWatcher.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include "print/Log.hpp"

#include <utility>

namespace window {
	namespace {
		// The installed watcher of this thread, if any. A hook procedure receives no user data, and the hook is
		// installed for one thread only, so a thread-local pointer is all it needs.
		thread_local PclPingWatcher* threadWatcher = nullptr;
	}

	struct PclPingHook
	{
		// WH_GETMESSAGE: called on the hooked thread for every message GetMessage or PeekMessage retrieves, before the
		// caller sees it. wParam says whether the message was removed. GLFW also peeks with PM_NOREMOVE while it handles
		// a key (win32_window.c, the AltGr check), so only a removed message counts: each ping counts once.
		static LRESULT CALLBACK onGetMessage(int code, WPARAM wParam, LPARAM lParam) noexcept
		{
			if (code == HC_ACTION && (wParam & PM_REMOVE) != 0) {
				PclPingWatcher* const watcher = threadWatcher;
				const auto* const msg = reinterpret_cast<const MSG*>(lParam);
				if (watcher != nullptr && msg != nullptr && msg->message == watcher->message)
					watcher->pingPending = true;
			}
			// The message is never changed or swallowed.
			return CallNextHookEx(nullptr, code, wParam, lParam);
		}
	};

	PclPingWatcher::PclPingWatcher(uint32_t pingMessage)
	{
		if (pingMessage == 0 || threadWatcher != nullptr)
			return;

		message = pingMessage;
		threadWatcher = this;
		hook = SetWindowsHookExW(WH_GETMESSAGE, &PclPingHook::onGetMessage, nullptr, GetCurrentThreadId());
		if (hook == nullptr) {
			const DWORD error = GetLastError();
			threadWatcher = nullptr;
			vfLogWarning("Reflex: cannot watch Streamline's PCL stats ping (SetWindowsHookExW failed, error {}); "
				"no PC latency ping marker will be sent", error);
		}
	}

	PclPingWatcher::~PclPingWatcher()
	{
		if (hook == nullptr)
			return;
		UnhookWindowsHookEx(static_cast<HHOOK>(hook));
		threadWatcher = nullptr;
	}

	bool PclPingWatcher::isInstalled() const noexcept
	{
		return hook != nullptr;
	}

	bool PclPingWatcher::takePing() noexcept
	{
		return std::exchange(pingPending, false);
	}
}
