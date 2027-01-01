#pragma once
#ifdef APIENTRY
#undef APIENTRY
#endif

#include "spdlog/spdlog.h"
#include "spdlog/fmt/bundled/core.h"
#include "spdlog/sinks/rotating_file_sink.h"
#include "LogEntry.hpp"

#include <chrono>
#include <format>
#include <iomanip>
#include <sstream>
#include <vector>
#include <mutex>
#include <atomic>
#include <memory>
#include <filesystem>


#define __FILENAME__ (strrchr(__FILE__, '\\') ? strrchr(__FILE__, '\\') + 1 : __FILE__)

#define vfLogTrace(...) util::logTrace(__VA_ARGS__)
#define vfLogDebug(...) util::logDebug(__VA_ARGS__)
#define vfLogInfo(...) util::logInfo(__VA_ARGS__)
#define vfLogWarning(...) util::logWarning(__VA_ARGS__)
#define vfLogError(...) util::logError(__VA_ARGS__)
#define vfLogAssert(condition, ...) util::logAssert(__FILENAME__, __LINE__, condition, __VA_ARGS__)

// Script log channel (mType script output, see core/adapters/api/LogAPI.cpp).
// Not gated by engineLogsEnabled - script logs always flow in every config.
#define vfLogScriptInfo(...) util::logScriptInfo(__VA_ARGS__)
#define vfLogScriptWarning(...) util::logScriptWarning(__VA_ARGS__)
#define vfLogScriptError(...) util::logScriptError(__VA_ARGS__)


namespace util {

	// Minimum log level threshold. Default Info shows Info/Warning/Error.
	// Set to LogLevel::Debug or LogLevel::Trace for verbose output.
	// Set to LogLevel::Error for shipped/exported games (errors always log).
	// Atomic: the main thread writes it (EditorSettingsService) while every thread logs (VK-1819).
	inline std::atomic<LogLevel> minLogLevel{LogLevel::Info};

	// Engine log gate: when false, engine Trace/Debug/Info/Warning are
	// suppressed everywhere (console, spdlog, ImGui console buffer) - only
	// engine errors and the script channel (vfLogScript*) get through.
	// Release defaults to script-logs-only; Debug/Development show everything.
	// Runtime-mutable so it can be wired to an editor preference later.
#if defined(NDEBUG) && !defined(VF_DEVELOPMENT)
	inline bool engineLogsEnabled = false;
#else
	inline bool engineLogsEnabled = true;
#endif

	inline std::string getCurrentTime() {
		auto now = std::chrono::system_clock::now();
		std::time_t now_time = std::chrono::system_clock::to_time_t(now);

		std::tm local_time;
		localtime_s(&local_time, &now_time);

		std::ostringstream oss;
		oss << std::put_time(&local_time, "[%H:%M:%S] ");
		return oss.str();
	}

	// The in-memory log the editor Console shows and MCP logs_read serves (VK-1650), oldest first,
	// sorted by sequenceNumber. VK-1722: nothing but this cap removes entries. The Console's Clear only
	// hides what is already there (it used to erase the buffer and so lost entries an agent had not
	// read yet); the oldest kConsoleBufferTrim entries go once kConsoleBufferMaxEntries is reached,
	// which keeps a long session bounded without moving the vector on every line.
	inline constexpr std::size_t kConsoleBufferMaxEntries = 50000;
	inline constexpr std::size_t kConsoleBufferTrim = 5000;

	inline std::mutex imguiConsoleBufferMutex;
	inline std::vector<LogEntry> imguiConsoleBuffer;
	inline std::atomic<uint64_t> logSequenceCounter{0};

	inline void appendToConsoleBuffer(const std::string& message, LogLevel level) {
		std::lock_guard<std::mutex> lock(imguiConsoleBufferMutex);
		if (imguiConsoleBuffer.size() >= kConsoleBufferMaxEntries) {
			imguiConsoleBuffer.erase(imguiConsoleBuffer.begin(),
			                         imguiConsoleBuffer.begin() + static_cast<std::ptrdiff_t>(kConsoleBufferTrim));
		}
		imguiConsoleBuffer.emplace_back(message, level, logSequenceCounter++);
	}

	inline void setConsoleColor(WORD color) {
		SetConsoleTextAttribute(GetStdHandle(STD_OUTPUT_HANDLE), color);
	}

	inline void resetConsoleColor() {
		SetConsoleTextAttribute(GetStdHandle(STD_OUTPUT_HANDLE), 0x0F);
	}

	// Registers a rotating on-disk log file (logs/<appName>.log) as spdlog's
	// default logger, so spdlog::* calls in the log functions below are mirrored
	// to disk with zero changes to those functions. flush_on(err) guarantees
	// errors hit the file before any subsequent crash, so the log survives a hard
	// fault. Call once at startup, right after util::installCrashHandler().
	//
	// Only the executable calls it. The lines of a DLL or a plugin reach the file
	// through the executable's LogHost.
	//
	// Note: the vfLog* engine functions early-return on !engineLogsEnabled
	// before reaching spdlog, so in Release only errors and the script channel
	// (vfLogScript*) reach this file.
	//
	// `folder` (VK-1732): the editor passes launch::processUserState().logsDir, the per-user
	// ~/.vertexforge/editor/logs in an installed engine; the Runtime (VK-1726) passes
	// launch::processGameState().logsDir, %LOCALAPPDATA%\<Publisher>\<Game>\logs for a shipped game.
	// The default "logs" is relative to the working directory.
	inline void initLogFile(const std::string& appName,
	                        const std::filesystem::path& folder = std::filesystem::path("logs")) {
		try {
			std::error_code ec;
			std::filesystem::create_directories(folder, ec);

			constexpr std::size_t maxSize = 5 * 1024 * 1024;  // 5 MB per file
			constexpr std::size_t maxFiles = 3;
			auto sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
				(folder / (appName + ".log")).string(), maxSize, maxFiles);

			auto logger = std::make_shared<spdlog::logger>(appName, sink);
			logger->set_level(spdlog::level::trace);
			logger->flush_on(spdlog::level::err);
			logger->set_pattern("%Y-%m-%d %H:%M:%S.%e [%l] %v");

			spdlog::set_default_logger(logger);
		} catch (const std::exception& e) {
			printf("Failed to initialize log file: %s\n", e.what());
		}
	}

	template<typename... Args>
	using format_string_t = fmt::format_string<Args...>;

	// The log of the process. Every binary has its own copy of the variables above, and only the
	// executable's copy is shown (Console, logs_read, the log file). So a DLL or a plugin hands its
	// lines to the executable, which offers this struct in print/LogHost.hpp (VK-1959).
	// When the struct changes, change kLogHostSymbol too: a plugin built before would read it wrongly.
	struct LogHost {
		bool (*accepts)(LogLevel level, bool script) noexcept;
		void (*write)(LogLevel level, const char* text, std::size_t length) noexcept;  // copies the text
	};
	inline constexpr const char* kLogHostSymbol = "vfLogHost";

	// Null before the executable installed its host and after it began to exit: the line then stays in
	// this binary. Only the address of the slot is kept, because a DLL may log before main() starts.
	inline const LogHost* logHost() noexcept {
		static const auto* const slot = reinterpret_cast<const std::atomic<const LogHost*>*>(
			GetProcAddress(GetModuleHandleW(nullptr), kLogHostSymbol));
		return slot ? slot->load(std::memory_order_acquire) : nullptr;
	}

	// Errors always log. The script channel ignores engineLogsEnabled.
	inline bool acceptsHere(LogLevel level, bool script) noexcept {
		if (level == LogLevel::Error) return true;
		return (script || engineLogsEnabled) && minLogLevel.load() <= level;
	}

	inline void writeHere(LogLevel level, const std::string& message) {
		const char* label = "ERROR";
		WORD color = FOREGROUND_RED;
		spdlog::level::level_enum fileLevel = spdlog::level::err;
		switch (level) {
		case LogLevel::Trace:
			label = "TRACE";
			color = FOREGROUND_INTENSITY;
			fileLevel = spdlog::level::trace;
			break;
		case LogLevel::Debug:
			label = "DEBUG";
			color = FOREGROUND_GREEN | FOREGROUND_BLUE;
			fileLevel = spdlog::level::debug;
			break;
		case LogLevel::Info:
			label = "INFO";
			color = FOREGROUND_GREEN;
			fileLevel = spdlog::level::info;
			break;
		case LogLevel::Warning:
			label = "WARNING";
			color = FOREGROUND_GREEN | FOREGROUND_RED;
			fileLevel = spdlog::level::warn;
			break;
		case LogLevel::Error:
			break;
		}
		const std::string fullMessage = fmt::format("{}{}: {}", getCurrentTime(), label, message);

		setConsoleColor(color);
		printf("%s\n", fullMessage.c_str());
		resetConsoleColor();

		spdlog::log(fileLevel, "{}", message);
		appendToConsoleBuffer(fullMessage, level);
	}

	template<typename... Args>
	inline void logLine(LogLevel level, bool script, format_string_t<Args...> fmt, Args&&... args) {
		const LogHost* host = logHost();
		if (!(host ? host->accepts(level, script) : acceptsHere(level, script))) return;
		const std::string message = fmt::format(fmt, std::forward<Args>(args)...);
		if (host) {
			host->write(level, message.data(), message.size());
		} else {
			writeHere(level, message);
		}
	}

	template<typename... Args>
	inline void logTrace(format_string_t<Args...> fmt, Args&&... args) {
		logLine(LogLevel::Trace, false, fmt, std::forward<Args>(args)...);
	}

	template<typename... Args>
	inline void logDebug(format_string_t<Args...> fmt, Args&&... args) {
		logLine(LogLevel::Debug, false, fmt, std::forward<Args>(args)...);
	}

	template<typename... Args>
	inline void logInfo(format_string_t<Args...> fmt, Args&&... args) {
		logLine(LogLevel::Info, false, fmt, std::forward<Args>(args)...);
	}

	template<typename... Args>
	inline void logWarning(format_string_t<Args...> fmt, Args&&... args) {
		logLine(LogLevel::Warning, false, fmt, std::forward<Args>(args)...);
	}

	template<typename... Args>
	inline void logError(format_string_t<Args...> fmt, Args&&... args) {
		logLine(LogLevel::Error, false, fmt, std::forward<Args>(args)...);
	}

	// === Script log channel (mType script output) ===
	// Same pipeline as the engine functions, but never gated by
	// engineLogsEnabled - script logs always show, in every config.

	template<typename... Args>
	inline void logScriptInfo(format_string_t<Args...> fmt, Args&&... args) {
		logLine(LogLevel::Info, true, fmt, std::forward<Args>(args)...);
	}

	template<typename... Args>
	inline void logScriptWarning(format_string_t<Args...> fmt, Args&&... args) {
		logLine(LogLevel::Warning, true, fmt, std::forward<Args>(args)...);
	}

	template<typename... Args>
	inline void logScriptError(format_string_t<Args...> fmt, Args&&... args) {
		logLine(LogLevel::Error, true, fmt, std::forward<Args>(args)...);
	}

	template<typename... Args>
	inline void logAssert(const char* filename, int line, bool condition, format_string_t<Args...> fmt, Args&&... args)
	{
		if (condition) {
			std::string msg = fmt::format(fmt, std::forward<Args>(args)...);
			std::string fullErrorMessage = std::format(
				"Critical Assertion Failure\r\n\r\n{} (line {}) Assertion Failure: \r\n{}",
				filename, line, msg);

			logError("{}", fullErrorMessage);

			MessageBoxA(nullptr, fullErrorMessage.c_str(), "Critical Assertion Failure", MB_ICONEXCLAMATION | MB_OK);
			exit(-1);
		}
	}

}  // namespace util
