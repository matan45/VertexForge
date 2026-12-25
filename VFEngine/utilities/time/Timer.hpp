#pragma once
#include "Clock.hpp"

namespace engineTime {

	class Timer
	{
	private:
		// Static variables for time tracking
		inline static TimePoint startTime;
		inline static TimePoint lastTime;
		inline static TimePoint currentTime;
		inline static double deltaTime;

		// Gameplay time state (Phase 2: pause / step / time-scale). Driven by the
		// editor mode service; the renderer/UI keep using the raw deltaTime above so
		// editor camera/UI/render pacing is never affected by slow-mo or pause.
		inline static double timeScale = 1.0;
		inline static bool gamePaused = false;
		inline static bool stepRequested = false;
		inline static double gameDeltaTime = 0.0;

		// Hard freeze (VK-992): halts gameplay time independently of gamePaused /
		// timeScale. When set, computeGameDelta() returns 0 regardless of scale.
		inline static bool gameFrozen = false;
		// Accumulated gameplay clock (sum of gameDeltaTime): in the editor the gameplay
		// time since Play, because resetGameTime() clears it.
		inline static double scaledElapsedTime = 0.0;

		// The clock of everything a shader animates (VK-1904): the camera time and the
		// billboard natives. Also a sum of gameDeltaTime, so pause, step, time scale and
		// freeze show, but resetGameTime() leaves it alone: a jump would teleport waves,
		// clouds and UV scrolls when Play starts. Only the editor's Stop sets it back,
		// together with the scene (restoreShaderTime()).
		inline static double shaderElapsedTime = 0.0;

	public:
		// Pure arithmetic for the gameplay delta, factored out of update() so it can
		// be unit-tested deterministically (update() reads the wall clock). Public so
		// the CPU test suite can exercise it directly.
		static double computeGameDelta(double rawDelta, double scale, bool paused, bool frozen, bool& step);

		static void initialize();
		static void update();
		static double getDeltaTime();
		static double getElapsedTime();
		static double getFPS();
		static void reset();

		// Gameplay time accessors (Phase 2).
		static double getGameDeltaTime();
		static bool isGameTimeActive();
		static void setTimeScale(double scale);
		static void setGamePaused(bool paused);
		static void requestStep();
		static void resetGameTime();

		// Scaled-time accessors (VK-992).
		static double getTimeScale();
		static double getScaledElapsedTime();
		// VK-1904. Only the EXE's Timer ticks, so never read it in a DLL.
		static double getShaderTime();
		// Only for the scene restore of the editor's Stop: the value the clock had when Play started.
		static void restoreShaderTime(double time);
		static void freeze();
		static void unfreeze();
		static bool isFrozen();
	};
}


