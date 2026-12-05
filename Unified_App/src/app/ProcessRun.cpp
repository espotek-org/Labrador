// Running a helper tool to completion: see ProcessRun.h. Ported from the 56
// Controller Tester's src/update_run.cpp and src/update_plan.cpp.

#include "app/ProcessRun.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX // some toolchains' headers define it already
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include <cerrno>
#include <cstring>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace process_run {

namespace {

std::string read_all(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    if (!f)
        throw std::runtime_error("could not read " + path);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

#ifdef _WIN32
std::wstring wide(const std::string& s)
{
    if (s.empty())
        return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0)
        throw std::runtime_error("invalid UTF-8 in a command line: " + s);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::wstring command_line(const std::string& program, const std::vector<std::string>& args)
{
    std::string cmd = windows_quote(program);
    for (const std::string& a : args)
        cmd += " " + windows_quote(a);
    return wide(cmd);
}
#else
std::vector<char*> argv_of(const std::string& program, const std::vector<std::string>& args)
{
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(program.c_str()));
    for (const std::string& a : args)
        argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    return argv;
}
#endif

} // namespace

std::string tail(const std::string& output, size_t max)
{
    std::string t = output.size() > max ? output.substr(output.size() - max) : output;
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' '))
        t.pop_back();
    size_t start = 0;
    while (start < t.size() && (t[start] == '\n' || t[start] == '\r' || t[start] == ' '))
        start++;
    return t.substr(start);
}

std::string windows_quote(const std::string& arg)
{
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos)
        return arg;
    std::string out = "\"";
    for (size_t i = 0;; i++)
    {
        size_t slashes = 0;
        while (i < arg.size() && arg[i] == '\\')
        {
            slashes++;
            i++;
        }
        if (i == arg.size())
        {
            // Doubled, so the closing quote stays a quote.
            out.append(slashes * 2, '\\');
            break;
        }
        if (arg[i] == '"')
        {
            out.append(slashes * 2 + 1, '\\');
            out += '"';
        }
        else
        {
            out.append(slashes, '\\');
            out += arg[i];
        }
    }
    out += '"';
    return out;
}

#ifdef _WIN32

Result run(const std::string& program, const std::vector<std::string>& args, const std::string& log)
{
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE out = CreateFileW(wide(log).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE)
        throw std::runtime_error("could not create " + log + " (error " + std::to_string(GetLastError()) + ")");
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = out;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = command_line(program, args);
    BOOL ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
        &si, &pi);
    const DWORD err = GetLastError();
    CloseHandle(out);
    if (!ok)
        throw std::runtime_error("could not start " + program + " (error " + std::to_string(err) + ")");
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return {(int)code, read_all(log)};
}

#else // POSIX

Result run(const std::string& program, const std::vector<std::string>& args, const std::string& log)
{
    int fd = open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        throw std::runtime_error("could not create " + log + ": " + strerror(errno));
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, fd, 1);
    posix_spawn_file_actions_adddup2(&fa, fd, 2);
    std::vector<char*> argv = argv_of(program, args);
    pid_t pid = 0;
    const int rc = posix_spawnp(&pid, program.c_str(), &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    close(fd);
    if (rc != 0)
        throw std::runtime_error("could not start " + program + ": " + strerror(rc));
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
    {
    }
    const int code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    return {code, read_all(log)};
}

#endif

} // namespace process_run
