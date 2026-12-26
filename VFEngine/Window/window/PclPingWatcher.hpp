#pragma once

#include <cstdint>

namespace window {
	// VK-1840: notices Streamline's PCL stats ping (sl::PCLState::statsWindowMessage) in the CALLING thread's message
	// queue, through a thread-local WH_GETMESSAGE hook. Construct and destroy it on the thread that pumps the window;
	// at most one per thread.
	//
	// The ping belongs to Streamline's PCL stats: sl.pcl's ping thread runs only while an ETW consumer (a FrameView-type
	// tool) enables PCL, and posts the registered message to the foreground window when it belongs to this process
	// (PostMessageW), or to PCLOptions::idThread when one is set (PostThreadMessageW). MainLoop answers it with an
	// InputPing marker (PCLMarker::ePCLatencyPing) on the frame whose simulation consumes that input.
	//
	// A hook rather than a window subclass: the hook sees thread messages (no window, so no window procedure) as well as
	// window messages, and also what the thread's other message loops retrieve with GetMessage or PeekMessage (a file
	// dialog or a message box), which pump the queue themselves. A GWLP_WNDPROC subclass would also share the window
	// with Dear ImGui's GLFW backend, whose shutdown restores its saved PrevWndProc unconditionally, whatever was
	// installed after it.
	// The engine never calls slPCLSetOptions to point the ping at a thread of its own: sl.reflex copies
	// ReflexOptions::idThread and virtualKey into the PCL options on every slReflexSetOptions.
	class PclPingWatcher
	{
	public:
		// pingMessage 0 (no PCL, or no message id) installs nothing, and so does a second watcher on a thread that
		// already has an installed one.
		explicit PclPingWatcher(uint32_t pingMessage);
		~PclPingWatcher();

		PclPingWatcher(const PclPingWatcher&) = delete;
		PclPingWatcher& operator=(const PclPingWatcher&) = delete;

		// True when this watcher's hook is installed on the constructing thread.
		[[nodiscard]] bool isInstalled() const noexcept;

		// Returns and clears the flag: the message was REMOVED from this thread's queue (GetMessage, or PeekMessage
		// with PM_REMOVE) since the previous call. Owner thread only.
		[[nodiscard]] bool takePing() noexcept;

	private:
		friend struct PclPingHook;

		void* hook = nullptr; // HHOOK; void* keeps <Windows.h> out of this header
		uint32_t message = 0;
		// A plain bool: the hook runs on the owner thread, inside that thread's own PeekMessage / GetMessage calls.
		bool pingPending = false;
	};
}
