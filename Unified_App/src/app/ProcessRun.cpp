// Running a helper tool to completion: see ProcessRun.h. Ported from the 56
// Controller Tester's src/update_run.cpp and src/update_plan.cpp.

#include "app/ProcessRun.h"

#include <SDL3/SDL.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX // some toolchains' headers define it already
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif
#ifdef __APPLE__
#include <libproc.h>
#include <mach-o/dyld.h>
#endif

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace process_run {

namespace {

std::string read_all(const std::string& path)
{
    size_t size = 0;
    void* data = SDL_LoadFile(path.c_str(), &size); // takes a UTF-8 path on Windows too
    if (!data)
        throw std::runtime_error("could not read " + path + ": " + SDL_GetError());
    std::string text((const char*)data, size);
    SDL_free(data);
    return text;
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

Result run(const std::string& program, const std::vector<std::string>& args, const std::string& log,
    const Watch* watch)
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
    if (watch)
        watch->started(pi.hProcess);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    if (watch)
        watch->finished();
    CloseHandle(pi.hProcess);
    return {(int)code, read_all(log)};
}

void stop(Child child) { TerminateProcess((HANDLE)child, 1); }

Child spawnWatched(const std::string& program, const std::vector<std::string>& args)
{
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring cmd = command_line(program, args);
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
            nullptr, nullptr, &si, &pi))
        throw std::runtime_error("could not start " + program + " (error " + std::to_string(GetLastError()) + ")");
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

std::optional<int> exitCodeOrNone(Child child)
{
    if (WaitForSingleObject((HANDLE)child, 0) == WAIT_TIMEOUT)
        return std::nullopt;
    DWORD code = 0;
    if (!GetExitCodeProcess((HANDLE)child, &code))
        throw std::runtime_error("could not read an exit code (error " + std::to_string(GetLastError()) + ")");
    return (int)code;
}

void release(Child child) { CloseHandle((HANDLE)child); }

long currentPid() { return (long)GetCurrentProcessId(); }

bool alive(long pid)
{
    const HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
    if (!h)
        return false;
    const bool running = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return running;
}

namespace
{

std::string narrow(const wchar_t* w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        throw std::runtime_error("could not convert a Windows path to UTF-8");
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    s.pop_back(); // the terminator, which n counts
    return s;
}

} // namespace

std::string currentExecutable()
{
    std::vector<wchar_t> buf(32768); // the longest path Windows has
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
    if (n == 0 || n >= buf.size())
        throw std::runtime_error("could not find this program's path (error " + std::to_string(GetLastError()) + ")");
    return narrow(buf.data());
}

bool otherRunning(const std::string& exe)
{
    const std::wstring want = wide(exe);
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        throw std::runtime_error("could not list processes (error " + std::to_string(GetLastError()) + ")");
    bool found = false;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    for (BOOL more = Process32FirstW(snap, &e); more && !found; more = Process32NextW(snap, &e))
    {
        if (e.th32ProcessID == GetCurrentProcessId())
            continue;
        // Refused for other users' and system processes: not this user's to close.
        const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, e.th32ProcessID);
        if (!h)
            continue;
        std::vector<wchar_t> path(32768);
        DWORD n = (DWORD)path.size();
        found = QueryFullProcessImageNameW(h, 0, path.data(), &n) && _wcsicmp(path.data(), want.c_str()) == 0;
        CloseHandle(h);
    }
    CloseHandle(snap);
    return found;
}

std::string systemTool(const std::string& name)
{
    wchar_t dir[MAX_PATH];
    const UINT n = GetSystemDirectoryW(dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        throw std::runtime_error("could not find the Windows system folder");
    return narrow(dir) + "\\" + name;
}

std::string curl() { return systemTool("curl.exe"); }

#else // POSIX

Result run(const std::string& program, const std::vector<std::string>& args, const std::string& log,
    const Watch* watch)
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
    if (watch)
        watch->started(pid);
    // Left unreaped until finished() has been told, so that stop() can never
    // reach some other process that was given the same pid.
    siginfo_t info;
    while (waitid(P_PID, (id_t)pid, &info, WEXITED | WNOWAIT) < 0 && errno == EINTR)
    {
    }
    if (watch)
        watch->finished();
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
    {
    }
    const int code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    return {code, read_all(log)};
}

void stop(Child child) { kill(child, SIGTERM); }

#ifdef __linux__
// Keeps this process's open files from the programs it starts. The AppImage
// runtime leaves one open in the app and keeps the AppImage mounted for as long
// as any process has it, so the version an update starts would otherwise keep
// the old one mounted.
static void keepFilesFromChildren()
{
    DIR* dir = opendir("/proc/self/fd");
    if (!dir)
        throw std::runtime_error(std::string("could not list open files: ") + strerror(errno));
    while (const dirent* e = readdir(dir))
    {
        const int fd = std::atoi(e->d_name); // "." and ".." give 0
        if (fd > 2)
            fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    closedir(dir);
}
#endif

Child spawnWatched(const std::string& program, const std::vector<std::string>& args)
{
#ifdef __linux__
    keepFilesFromChildren();
#endif
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    // Its own process group: Ctrl-C in this app's terminal is not for it.
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);
    std::vector<char*> argv = argv_of(program, args);
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, program.c_str(), nullptr, &attr, argv.data(), environ);
    posix_spawnattr_destroy(&attr);
    if (rc != 0)
        throw std::runtime_error("could not start " + program + ": " + strerror(rc));
    return pid;
}

std::optional<int> exitCodeOrNone(Child child)
{
    int st = 0;
    pid_t r;
    while ((r = waitpid(child, &st, WNOHANG)) < 0 && errno == EINTR)
    {
    }
    if (r < 0)
        throw std::runtime_error(std::string("could not check on a process: ") + strerror(errno));
    if (r == 0)
        return std::nullopt;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

void release(Child) {} // a pid needs no handle closed

long currentPid() { return (long)getpid(); }

#ifdef __linux__
// Not one that has exited: it keeps its pid until its parent asks how it went, which
// some launchers never do.
bool alive(long pid)
{
    FILE* f = fopen(("/proc/" + std::to_string(pid) + "/stat").c_str(), "r");
    if (!f)
        return false;
    char text[512];
    const size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    text[n] = '\0';
    // "<pid> (<name>) <state> ...", where the name can hold anything
    const char* state = strrchr(text, ')');
    return state && state[1] == ' ' && state[2] != 'Z' && state[2] != 'X';
}

bool executableReplaced()
{
    struct stat info{};
    if (stat("/proc/self/exe", &info) != 0)
        throw std::runtime_error(std::string("could not look at this program's file: ") + strerror(errno));
    return info.st_nlink == 0;
}
#else
bool alive(long pid) { return kill((pid_t)pid, 0) == 0 || errno == EPERM; }
#endif

std::string currentExecutable()
{
#ifdef __APPLE__
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string link(size, '\0');
    if (_NSGetExecutablePath(&link[0], &size) != 0)
        throw std::runtime_error("could not find this program's path");
#else
    const std::string link = "/proc/self/exe";
#endif
    char path[PATH_MAX];
    if (!realpath(link.c_str(), path))
        throw std::runtime_error(std::string("could not find this program's path: ") + strerror(errno));
    return path;
}

#ifdef __APPLE__
bool otherRunning(const std::string& exe)
{
    std::vector<pid_t> pids((size_t)proc_listallpids(nullptr, 0) + 64);
    const int n = proc_listallpids(pids.data(), (int)(pids.size() * sizeof(pid_t)));
    if (n <= 0)
        throw std::runtime_error(std::string("could not list processes: ") + strerror(errno));
    for (int i = 0; i < n; i++)
    {
        char path[PROC_PIDPATHINFO_MAXSIZE];
        // Fails for other users' processes: not this user's to close.
        if (pids[i] != getpid() && proc_pidpath(pids[i], path, sizeof path) > 0 && exe == path)
            return true;
    }
    return false;
}
#endif

std::string systemTool(const std::string& name) { return name; }
#if LABRADOR_BUNDLED_CURL
std::string curl()
{
    const std::string exe = currentExecutable();
    return exe.substr(0, exe.rfind('/')) + "/../libexec/curl";
}
#else
std::string curl() { return "curl"; }
#endif

#endif

} // namespace process_run
