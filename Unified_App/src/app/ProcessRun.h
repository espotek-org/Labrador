#pragma once

// Processes for the problem reporter and the updater: running a tool (the system
// curl) to completion with its output kept for error messages, and starting one
// that outlives this process. Ported from the 56 Controller Tester's update_run
// (src/update_run.*), with paths as UTF-8 strings: the app does not use
// std::filesystem (its macOS 10.13 floor).

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace process_run {

#ifdef _WIN32
using Child = void*; // the process HANDLE
#else
using Child = int; // pid_t
#endif

// Lets the caller of run() keep track of the child, to stop() it from another thread.
struct Watch
{
    std::function<void(Child)> started;
    std::function<void()> finished;
};

struct Result
{
    int code;           // exit code; 128 + signal number when killed (POSIX)
    std::string output; // what it wrote to stdout and stderr
};

// Runs `program` (a path, or a name looked up on PATH) to completion, with
// stdout and stderr captured in the file `log`. Throws if it cannot be started.
Result run(const std::string& program, const std::vector<std::string>& args, const std::string& log,
    const Watch* watch = nullptr);

// Asks a running child to stop (SIGTERM / TerminateProcess).
void stop(Child child);

// Starts a program that outlives this process, without a console window.
// Throws if it cannot be started. The caller must release() it.
Child spawnWatched(const std::string& program, const std::vector<std::string>& args);
// Its exit code once it has exited; nothing while it still runs.
std::optional<int> exitCodeOrNone(Child child);
void release(Child child);

long currentPid();
bool alive(long pid);
// This process's executable, with links resolved.
std::string currentExecutable();
#ifdef __linux__
// Whether another file has taken its place since this process started.
bool executableReplaced();
#endif
// Whether another process of this user runs the same executable (Windows, macOS).
bool otherRunning(const std::string& exe);

// A program that comes with the OS. On Windows its full path under System32, so
// that a file of the same name in the current folder is never run instead.
std::string systemTool(const std::string& name);
// The system's curl, which Windows has since 10 version 1803, or the AppImage's own
// (LABRADOR_BUNDLED_CURL): Ubuntu's desktop comes without one.
std::string curl();

// The last `max` bytes of a tool's output, trimmed, for an error message.
std::string tail(const std::string& output, size_t max = 300);

// An argument quoted for a Windows command line (CommandLineToArgvW rules).
std::string windows_quote(const std::string& arg);

} // namespace process_run
