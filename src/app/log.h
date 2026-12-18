#pragma once

#include <filesystem>
#include <string>
#include <vector>

enum class LogLevel
{
    Info,
    Ok,
    Warning,
    Error,
};

struct Notice
{
    LogLevel level;
    std::string text;
};

// Opens Unishade.log in the data folder and writes a header with the version and system. The previous run's log
// is kept as Unishade.old.log. Lines also go to stderr.
void InitLog();
// For the command-line modes, which may run beside the launcher: lines go to stderr only, so the launcher's log is
// neither rotated away nor written by two processes. Crashes are reported on stderr too.
void InitTerminalLog();

// GCC and Clang check the arguments against the format. MSVC has no such attribute.
#ifdef _MSC_VER
#define PRINTF_FORMAT(string, first)
#else
#define PRINTF_FORMAT(string, first) __attribute__((format(printf, string, first)))
#endif

// Writes a timestamped line to the log. Warnings and errors are also shown in the launcher and the menu.
// printf-style. Safe from any thread. At 16 MB the file rolls over to Unishade.previous.log.
void Log(LogLevel level, const char* format, ...) PRINTF_FORMAT(2, 3);

// Like Log, but shown in the launcher and the menu at any level.
void Report(LogLevel level, const char* format, ...) PRINTF_FORMAT(2, 3);

// What Report and warnings and errors have shown so far, oldest first: the last 40, each message once.
std::vector<Notice> Notices();
// Empties that list. The log keeps the messages.
void ClearNotices();

const std::filesystem::path& LogPath();
void FlushLog();

#ifdef _WIN32
// Writes to the log where another of Unishade's threads is: each address of its stack in its module, as a crash has
// them. thread is a handle that may suspend the thread and read its context.
void LogStack(void* thread);
#endif
