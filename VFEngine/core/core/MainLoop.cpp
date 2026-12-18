#include "MainLoop.hpp"
#include "Graphics.hpp"
#include "RenderController.hpp"
#include "WindowController.hpp"
#include "../window/Window.hpp"
#include "../window/PclPingWatcher.hpp"
#include "time/Timer.hpp"
#include "../controllers/imguiHandler/ImguiWindowHandler.hpp"
#include "resource/ResourceManager.hpp"
#include "print/Log.hpp"
#include "scene/LevelHandler.hpp"
#include "scene/ComponentPoolAudit.hpp"
#include "threading/JobSystem.hpp"
#include "../../graphics/core/VulkanLoader.hpp"
#include "../../graphics/render/upscaling/UpscaleManager.hpp"

#include <optional>
#include <thread>
#include <imgui.h>
#include <imgui_impl_vulkan.h>
#include <imgui_impl_glfw.h>
#include <ImGuizmo.h>

namespace core {

	MainLoop::MainLoop(bool imguiEnabled)
		: imguiEnabled{ imguiEnabled }
	{
		threading::JobSystem::instance().init();
		resource::ResourceManager::init();
		controllers::WindowController::init(core::vulkanInstanceProcAddr(), imguiEnabled);
		mainWindow = controllers::WindowController::getWindow();
		controllers::Graphics::createContext(mainWindow, !imguiEnabled);
		renderController = std::make_unique<controllers::RenderController>(imguiEnabled);
	}

	void MainLoop::init()
	{
		renderController->init();
		engineTime::Timer::initialize();

		// Expose internal steps so the task graph can orchestrate the full frame
		sceneGraphUpdateFn = []() { scene::LevelHandler::update(); };

		if (imguiEnabled) {
			imguiDrawFn = [this]() {
				newFrame();
				editorDraw();
				endFrame();
			};
		}

		renderFn = [this]() {
			// VK-1841: the render handoff ends the frame's simulation. The frame graph's "Render" task runs this
			// while the main thread waits in frameCallback; SimulationEnd goes out on this frame's token before
			// endFrame() wakes the render thread, whose RenderSubmitStart for the same token used to come first.
			if (auto* reflex = render::upscaling::UpscaleManager::getMutableInstance())
				reflex->markSimulationEnd();
			renderController->render();
		};
	}

	void MainLoop::run()
	{
		// VK-1840: the PC latency ping belongs to Streamline's PCL stats. While an ETW consumer enables PCL, sl.pcl
		// posts its stats message (UpscaleManager::getPclStatsWindowMessage) to our foreground window; the watcher
		// notices it in this thread's queue, and InputPing answers it on the frame whose simulation consumes it.
		// Without PCL, or without a message id, no watcher is created and no InputPing is ever sent.
		std::optional<window::PclPingWatcher> pclPing;
		if (const auto* pclSource = render::upscaling::UpscaleManager::getInstance();
			pclSource && pclSource->getPclStatsWindowMessage() != 0) {
			pclPing.emplace(pclSource->getPclStatsWindowMessage());
			if (pclPing->isInstalled())
				vfLogInfo("Reflex: watching Streamline's PCL stats ping (window message 0x{:x})",
					pclSource->getPclStatsWindowMessage());
		}

		while (!mainWindow->shouldClose()) {
			// Wait for the render thread to finish the previous frame BEFORE sampling input
			// and time. Under FIFO VSync this wait is up to a full frame long; sampling input
			// and the frame delta *after* the wait (not before) keeps the frame we simulate
			// aligned with the frame actually being produced, so editor/camera movement is
			// smooth instead of stepped (VK-1428). Also ensures descriptor sets aren't updated
			// while the GPU is still using them.
			renderController->beginFrame();

			// VK-1825 (Debug/Development): the first point where the render thread is idle and no frame task runs,
			// before pollEvents and the frame callback. Logs each EnTT pool created since the previous frame's tasks
			// started (by a task, the render thread or main-thread work after execute()).
			scene::poolAudit::reportPoolsCreatedSinceArm();

			// NVIDIA Reflex: mint this frame's token, then sleep as early as possible to reduce
			// render/input latency. VK-1830: the sleep and the markers run every frame while
			// Reflex / PCL are supported, also with Reflex Off. VK-1840: InputPing goes out only
			// when Streamline's PCL stats message arrived during this frame's poll (below). The
			// process's first slPCLSetMarker is still made on the main thread before frameCallback
			// first kicks the render thread (that ping or SimulationStart), so Streamline's lazy,
			// unsynchronized function-pointer cache is filled before the render thread's markers
			// can race it.
			auto* reflex = render::upscaling::UpscaleManager::getMutableInstance();
			if (reflex) {
				reflex->beginReflexFrame();
				reflex->reflexSleep();
			}

			mainWindow->pollEvents();

			// VK-1840: the ping goes on THIS frame's token (minted above, before the poll): the frame whose
			// simulation consumes the input that arrived with it. A ping removed from the queue by a modal loop
			// inside the previous frame's callback (a file dialog, say) is reported here too.
			if (reflex && pclPing && pclPing->takePing())
				reflex->setMarkerMain(render::upscaling::UpscaleManager::FrameMarker::InputPing);

			// VK-1812: a swapchain the render thread found out of date (or suboptimal at a stale size) is
			// recreated here, through the regular resize path: main thread, render thread idle since
			// beginFrame(), no frame task running yet. A window resize reported by this poll is left to the
			// WindowState exclusive stage, which resizes through the same path.
			renderController->recreateSwapchainIfStale(mainWindow->isWindowResized());

			engineTime::Timer::update();

			// The frame callback orchestrates the entire frame pipeline
			// (service updates, scene graph, post-update, imgui, render)
			if (reflex)
				reflex->setMarkerMain(render::upscaling::UpscaleManager::FrameMarker::SimulationStart);
			if (frameCallback) {
				// Publish the frame index before frameCallback kicks the render thread,
				// so the render thread re-fetches the matching Reflex token.
				if (reflex)
					reflex->publishRenderFrameIndex();
				frameCallback();
			}
			// VK-1841: the render handoff (renderFn) already sent this frame's SimulationEnd, before it woke the
			// render thread. This sends it only for a frame whose callback kicked no render, so the marker still
			// goes out every frame (VK-1830); markSimulationEnd never sends it twice on one token.
			if (reflex)
				reflex->markSimulationEnd();
		}
	}

	void MainLoop::triggerResize()
	{
		renderController->reSize();
	}

	void MainLoop::setResizeCallback(std::function<void()> callback)
	{
		renderController->setResizeCallback(std::move(callback));
	}

	void MainLoop::stopRenderThread()
	{
		renderController->stopRenderThread();
	}

	void MainLoop::cleanUp()
	{
		renderController->cleanUp();
		controllers::Graphics::destroyContext();
		controllers::WindowController::cleanUp();
		resource::ResourceManager::cleanUp();
		threading::JobSystem::instance().shutdown();
	}


	void MainLoop::close()
	{
		mainWindow->closeWindow();
	}

	MainLoop::~MainLoop() = default;

	void MainLoop::setBlitSourceProvider(std::function<void*(uint32_t)> provider)
	{
		renderController->setBlitSourceProvider([p = std::move(provider)](uint32_t idx) -> vk::Image
		{
			VkImage raw = static_cast<VkImage>(p(idx));
			return vk::Image(raw);
		});
	}

	void MainLoop::setPreRenderCallback(std::function<void()> callback)
	{
		renderController->setPreRenderCallback(std::move(callback));
	}

	void MainLoop::newFrame() const
	{
		ImGui_ImplVulkan_NewFrame();
		ImGui_ImplGlfw_NewFrame();
		ImGui::NewFrame();
		// Dear ImGui 1.92.9 turned ImGuiItemFlags_LiveEditOnInputScalar OFF by default (typed
		// Drag/Slider/InputScalar values are only written on Enter/tab-out/focus loss). Re-enable it
		// for the whole frame to keep the editor's pre-1.92.9 behavior (write while typing).
		// Popped in endFrame().
		ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputScalar, true);
		ImGuizmo::BeginFrame();
	}

	void MainLoop::endFrame() const
	{
		ImGui::PopItemFlag(); // ImGuiItemFlags_LiveEditOnInputScalar, pushed in newFrame()
		ImGui::EndFrame();
	}

	void MainLoop::editorDraw() const
	{
		controllers::imguiHandler::ImguiWindowHandler::draw();
	}

}
