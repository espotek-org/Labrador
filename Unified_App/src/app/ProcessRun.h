#pragma once

// Running a helper tool (the system curl) to completion with its output kept
// for error messages. Ported from the 56 Controller Tester's update_run
// (src/update_run.*), with paths as UTF-8 strings: the app does not use
// std::filesystem (its macOS 10.13 floor).

#include <string>
#include <vector>

namespace process_run {

struct Result
{
    int code;           // exit code; 128 + signal number when killed (POSIX)
    std::string output; // what it wrote to stdout and stderr
};

// Runs `program` (a path, or a name looked up on PATH) to completion, with
// stdout and stderr captured in the file `log`. Throws if it cannot be started.
Result run(const std::string& program, const std::vector<std::string>& args, const std::string& log);

// The last `max` bytes of a tool's output, trimmed, for an error message.
std::string tail(const std::string& output, size_t max = 300);

// An argument quoted for a Windows command line (CommandLineToArgvW rules).
std::string windows_quote(const std::string& arg);

} // namespace process_run
