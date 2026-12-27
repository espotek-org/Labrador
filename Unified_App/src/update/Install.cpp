// See Install.h. Ported from the 56 Controller Tester's src/update_install.cpp.

#include "update/Install.h"

#include "librador.h"

#include <SDL3/SDL.h>

#ifndef _WIN32
#include <climits>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <cstdio> // renamex_np
#endif

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <thread>

namespace update
{

namespace
{

[[noreturn]] void fail(const std::string& why) { throw std::runtime_error(why); }

bool exists(const std::string& path) { return SDL_GetPathInfo(path.c_str(), nullptr); }

void removeFile(const std::string& path) // SDL counts one that isn't there as removed
{
    if (!SDL_RemovePath(path.c_str()))
        fail("could not remove " + path + ": " + SDL_GetError());
}

std::string parentOf(const std::string& path) { return path.substr(0, path.find_last_of("/\\")); }

void pause(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// How long the app waits for what it hands over to. Starting takes a second or
// two; a slow computer with an antivirus scan can take many.
constexpr int kHandoverWaitMs = 60000;

// Waits for a process just started to create `marker`. Nothing when it did,
// otherwise what happened to it (it is not left running).
std::optional<std::string> handoverFailureOrNone(process_run::Child child, const std::string& marker)
{
    std::optional<int> exited;
    for (int waited = 0; waited < kHandoverWaitMs && !exited && !exists(marker); waited += 100)
    {
        pause(100);
        exited = process_run::exitCodeOrNone(child);
    }
    const bool started = exists(marker);
    if (!started && !exited)
        process_run::stop(child);
    if (started)
        return std::nullopt;
    return exited ? "it stopped at once with code " + std::to_string(*exited)
                  : "it had not started after " + std::to_string(kHandoverWaitMs / 1000) + " seconds";
}

#ifndef _WIN32
void removeTree(const std::string& path, const Run& finish)
{
    const process_run::Result r = finish("/bin/rm", { "-rf", path });
    if (r.code != 0)
        fail("could not remove " + path + ": " + process_run::tail(r.output));
}

// Has the new build draw a few frames unseen; returns its exit code.
int tryStart(const std::string& exe, const Run& run)
{
    const process_run::Result r = run(exe, { kTryStartFlag });
    if (r.code != 0)
        fprintf(stderr, "updater: the new version stopped with code %d: %s\n", r.code,
            process_run::tail(r.output).c_str());
    return r.code;
}

constexpr const char* kDoesNotRun = "the new version does not run on this computer";

// Starts the new build and waits for it to report in.
std::optional<std::string> startFailureOrNone(const std::string& exe, const std::string& work)
{
    const std::string ready = work + "ready";
    removeFile(ready);
    try
    {
        return handoverFailureOrNone(process_run::spawnWatched(exe,
                                         { kAfterUpdateFlag, std::to_string(process_run::currentPid()), ready }),
            ready);
    }
    catch (const std::exception& e)
    {
        return e.what(); // it could not be started at all
    }
}
#endif

#ifdef __APPLE__

// ---- CoreFoundation / Security helpers (Ref releases what it owns)

template <class T> struct Ref
{
    T ref = nullptr;
    Ref() = default;
    explicit Ref(T r) : ref(r) {}
    Ref(const Ref&) = delete;
    Ref& operator=(const Ref&) = delete;
    ~Ref()
    {
        if (ref)
            CFRelease(ref);
    }
};

std::string text(CFStringRef s)
{
    const CFIndex max = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    std::string buf((size_t)max, '\0');
    if (!CFStringGetCString(s, &buf[0], max, kCFStringEncodingUTF8))
        fail("could not read a string from macOS");
    buf.resize(strlen(buf.c_str()));
    return buf;
}

std::string secError(OSStatus st)
{
    Ref<CFStringRef> m(SecCopyErrorMessageString(st, nullptr));
    return m.ref ? text(m.ref) + " (" + std::to_string(st) + ")" : "OSStatus " + std::to_string(st);
}

CFURLRef urlOf(const std::string& path)
{
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, (const UInt8*)path.data(),
        (CFIndex)path.size(), true);
    if (!url)
        fail("could not make a URL of " + path);
    return url;
}

// Read from disk: CFBundleCreate would return the running bundle's cached copy.
std::string infoString(const std::string& bundle, CFStringRef key, const char* what)
{
    Ref<CFURLRef> url(urlOf(bundle));
    Ref<CFDictionaryRef> info(CFBundleCopyInfoDictionaryInDirectory(url.ref));
    if (!info.ref)
        fail(bundle + " has no readable Info.plist");
    const void* v = CFDictionaryGetValue(info.ref, key);
    if (!v || CFGetTypeID(v) != CFStringGetTypeID())
        fail(bundle + " has no " + what);
    return text((CFStringRef)v);
}

SecStaticCodeRef staticCode(const std::string& bundle)
{
    Ref<CFURLRef> url(urlOf(bundle));
    SecStaticCodeRef code = nullptr;
    const OSStatus st = SecStaticCodeCreateWithPath(url.ref, kSecCSDefaultFlags, &code);
    if (st != errSecSuccess)
        fail("could not read the code signature of " + bundle + ": " + secError(st));
    return code;
}

std::string teamOf(const std::string& bundle)
{
    Ref<SecStaticCodeRef> code(staticCode(bundle));
    CFDictionaryRef raw = nullptr;
    const OSStatus st = SecCodeCopySigningInformation(code.ref, kSecCSSigningInformation, &raw);
    Ref<CFDictionaryRef> info(raw);
    if (st != errSecSuccess)
        fail("could not read the code signature of " + bundle + ": " + secError(st));
    const void* team = CFDictionaryGetValue(info.ref, kSecCodeInfoTeamIdentifier);
    if (!team)
        fail("this copy is not signed by EspoTek, so it cannot update itself");
    return text((CFStringRef)team);
}

// The new copy is this app, its signature is intact, and it comes from the team
// that signed this one: a second key, besides the manifest's, that an attacker
// would need.
void checkStaged(const std::string& staged, const std::string& old)
{
    const std::string want = infoString(old, kCFBundleIdentifierKey, "bundle identifier");
    const std::string got = infoString(staged, kCFBundleIdentifierKey, "bundle identifier");
    if (got != want)
        fail("the downloaded image holds " + got + ", not " + want);
    const std::string rule
        = "anchor apple generic and certificate leaf[subject.OU] = \"" + teamOf(old) + "\"";
    Ref<CFStringRef> rs(CFStringCreateWithCString(nullptr, rule.c_str(), kCFStringEncodingUTF8));
    Ref<SecRequirementRef> req;
    OSStatus st = SecRequirementCreateWithString(rs.ref, kSecCSDefaultFlags, &req.ref);
    if (st != errSecSuccess)
        fail("could not build the signing requirement: " + secError(st));
    Ref<SecStaticCodeRef> code(staticCode(staged));
    st = SecStaticCodeCheckValidity(code.ref,
        kSecCSCheckAllArchitectures | kSecCSStrictValidate | kSecCSCheckNestedCode, req.ref);
    if (st != errSecSuccess)
        fail("the new version's code signature does not check out: " + secError(st));
}

std::string nameOf(const std::string& path) { return path.substr(path.find_last_of('/') + 1); }

// What updates put beside the bundle: these names, or these with a number after them.
std::string stagingName(const std::string& bundle) { return "." + nameOf(bundle) + ".update"; }

// A free one. The previous version ends up there, and where another account
// installed it this one can't remove it: it then stays for good.
std::string freeStagingPath(const std::string& bundle)
{
    const std::string first = parentOf(bundle) + "/" + stagingName(bundle);
    std::string path = first;
    for (int n = 2; exists(path); n++)
        path = first + std::to_string(n);
    return path;
}

void detach(const std::string& mount, const Run& finish)
{
    if (finish("/usr/bin/hdiutil", { "detach", mount }).code == 0)
        return;
    const process_run::Result r = finish("/usr/bin/hdiutil", { "detach", "-force", mount });
    if (r.code != 0)
        fail("could not detach the update image at " + mount + ": " + process_run::tail(r.output));
}

void swapPaths(const std::string& a, const std::string& b)
{
    if (renamex_np(a.c_str(), b.c_str(), RENAME_SWAP) != 0)
        fail("could not swap " + a + " with " + b + ": " + strerror(errno));
}

std::string executableOf(const std::string& bundle)
{
    return bundle + "/Contents/MacOS/" + infoString(bundle, kCFBundleExecutableKey, "executable name");
}

void installMac(const std::string& dmg, const std::string& bundle, const std::string& work, const Run& run,
    const Run& finish)
{
    const std::string staged = freeStagingPath(bundle);
    const std::string mount = work + "mnt";
    if (!SDL_CreateDirectory(mount.c_str()))
        fail("could not create " + mount + ": " + SDL_GetError());
    // Our own mount point, so that other mounted copies are never touched. Not
    // stoppable: an attach cut short could still mount after the detach.
    process_run::Result r = finish("/usr/bin/hdiutil",
        { "attach", "-nobrowse", "-readonly", "-noautoopen", "-mountpoint", mount, dmg });
    if (r.code != 0)
        fail("could not open the downloaded disk image: " + process_run::tail(r.output));
    try
    {
        // ditto keeps the signature, links and extended attributes.
        r = run("/usr/bin/ditto", { mount + "/Labrador.app", staged });
        if (r.code != 0)
            fail("could not copy the new version next to " + bundle + ": " + process_run::tail(r.output));
    }
    catch (...) // the copy failed, or the app is closing: leave no image mounted
    {
        detach(mount, finish);
        removeTree(staged, finish);
        throw;
    }
    detach(mount, finish);
    try
    {
        checkStaged(staged, bundle);
        if (tryStart(executableOf(staged), run) != 0)
            fail(kDoesNotRun);
    }
    catch (...)
    {
        removeTree(staged, finish);
        throw;
    }
    swapPaths(staged, bundle);
    if (const std::optional<std::string> why = startFailureOrNone(executableOf(bundle), work))
    {
        swapPaths(staged, bundle);
        removeTree(staged, finish);
        fail("the new version would not start (" + *why + "), so this one was put back");
    }
}

#elif defined(_WIN32)

void installWindows(const std::string& installer, const std::string& exe, const std::string& work,
    const std::string& result_file)
{
    Handover h;
    h.app_pid = process_run::currentPid();
    h.installer = installer;
    h.app = exe;
    h.started_file = work + "started";
    h.tried_out_file = work + "tried-out";
    h.result_file = result_file;
    removeFile(h.started_file);
    removeFile(h.tried_out_file);
    const process_run::Child helper
        = process_run::spawnWatched(process_run::systemTool("WindowsPowerShell\\v1.0\\powershell.exe"),
            { "-NoProfile", "-NonInteractive", "-EncodedCommand", powershellEncode(windowsHandoverScript(h)) });
    // PowerShell can be blocked on managed PCs.
    const std::optional<std::string> blocked = handoverFailureOrNone(helper, h.started_file);
    // Windows now asks the user, and gives up by itself if nobody answers. After a
    // yes, the installer tries the new version out and then waits for this one to
    // quit; after a no, or if that fails, the script ends and this one carries on.
    if (!blocked)
        while (!exists(h.tried_out_file) && !process_run::exitCodeOrNone(helper))
            pause(100);
    process_run::release(helper);
    if (blocked)
        fail("Windows did not run the update script (PowerShell may be blocked on this PC): " + *blocked);
    if (!exists(h.tried_out_file))
        fail(takeResult(result_file));
}

#else // Linux

constexpr const char* kDebExecutable = "/usr/lib/labrador/labrador";

#if defined(__x86_64__)
#define LABRADOR_PACKAGE_ARCH "x86_64"
#elif defined(__aarch64__)
#define LABRADOR_PACKAGE_ARCH "arm64"
#elif defined(__i386__)
#define LABRADOR_PACKAGE_ARCH "i386"
#elif LABRADOR_UPDATER
#error "no release package is built for this architecture"
#else
#define LABRADOR_PACKAGE_ARCH "none"
#endif

std::string realPath(const std::string& path)
{
    char buf[PATH_MAX];
    if (!realpath(path.c_str(), buf))
        fail("could not find " + path + ": " + strerror(errno));
    return buf;
}

void installAppImage(const std::string& fresh, const std::string& target, const std::string& work, const Run& run)
{
    const std::string staged = target + ".new", previous = target + ".previous";
    struct stat info{};
    if (stat(target.c_str(), &info) != 0)
        fail("could not look at " + target + ": " + strerror(errno));
    if (!SDL_CopyFile(fresh.c_str(), staged.c_str()))
        fail("could not copy the new version to " + staged + ": " + SDL_GetError());
    if (chmod(staged.c_str(), info.st_mode & 0777) != 0)
        fail("could not make " + staged + " executable: " + strerror(errno));
    try
    {
        if (tryStart(staged, run) != 0)
            fail(kDoesNotRun);
    }
    catch (...) // it doesn't run, or the app is closing
    {
        removeFile(staged);
        throw;
    }
    // Hard-linked rather than moved, so that there is always an app at `target`.
    removeFile(previous);
    if (link(target.c_str(), previous.c_str()) != 0)
        fail("could not keep this version as " + previous + ": " + strerror(errno));
    if (rename(staged.c_str(), target.c_str()) != 0)
        fail("could not replace " + target + ": " + strerror(errno));
    if (const std::optional<std::string> why = startFailureOrNone(target, work))
    {
        if (rename(previous.c_str(), target.c_str()) != 0)
            fail("the new version would not start (" + *why + "). This version is at " + previous);
        fail("the new version would not start (" + *why + "), so this one was put back");
    }
}

void installDeb(const std::string& deb, const std::string& work, const Run& run, const Run& finish)
{
    const std::string unpacked = work + "unpacked";
    const process_run::Result unpack = run("dpkg-deb", { "-x", deb, unpacked });
    if (unpack.code != 0)
        fail("could not unpack the package: " + process_run::tail(unpack.output));
    const int code = tryStart(unpacked + kDebExecutable, run);
    removeTree(unpacked, finish);
    // 127: a library is missing, which apt is about to install with the package.
    if (code != 0 && code != 127)
        fail(kDoesNotRun);

    // apt also installs anything new it needs. pkexec asks for the password; a
    // Chromebook's Linux doesn't have it, and its sudo is set up to need none
    // (-n: fail, not wait, where the user has changed that).
    const bool chromebook = librador_on_chromebook();
    std::vector<std::string> args = { "/usr/bin/env", "DEBIAN_FRONTEND=noninteractive", "/usr/bin/apt-get",
        "install", "-y", deb };
    if (chromebook)
        args.insert(args.begin(), "-n");
    const process_run::Result r = finish(chromebook ? "sudo" : "pkexec", args);
    if (!chromebook && r.code == 126)
        fail("the administrator password was not given");
    // A wrong password, or a desktop without a window to ask for it.
    if (!chromebook && r.code == 127)
        fail("the administrator password was wrong, or this desktop could not ask for it. You can also download "
             "the package and install it with \"sudo apt install\"");
    if (r.code != 0)
        fail("apt could not install the package: " + process_run::tail(r.output));
    if (const std::optional<std::string> why = startFailureOrNone(kDebExecutable, work))
        fail("the new version is installed but would not start (" + *why + "). Close Labrador and open it again");
}

#endif

} // namespace

Target findTarget()
{
#ifdef __linux__
    if (process_run::executableReplaced()) // it has no path any more
        fail("another open copy has already updated Labrador. Close this one and open it again");
#endif
    const std::string exe = process_run::currentExecutable();
#if defined(__APPLE__)
    const size_t at = exe.rfind("/Contents/MacOS/");
    if (at == std::string::npos || at < 4 || exe.compare(at - 4, 4, ".app") != 0)
        fail("this copy is not an app bundle, so it cannot update itself");
    const Target t{ exe.substr(0, at), "Labrador-for-macOS.dmg" };
    const std::string move = " Drag \"" + nameOf(t.path)
        + "\" into the Applications folder, open it from there and update again";
    const bool writable = access(parentOf(t.path).c_str(), W_OK) == 0;
    // macOS runs an app that was opened where it was downloaded from a random
    // read-only place.
    if (t.path.find("/AppTranslocation/") != std::string::npos)
        fail("macOS is running this copy from a temporary place, because it was opened where it was "
             "downloaded." + move);
    if (!writable && t.path.compare(0, 9, "/Volumes/") == 0)
        fail("it is running from the disk image, which cannot be changed." + move);
    if (!writable)
        fail("this account cannot change " + parentOf(t.path)
            + ". Update from an administrator account, or download the new version");
    if (process_run::otherRunning(exe))
        fail("another copy of Labrador is open. Close it and try again");
    return t;
#elif defined(_WIN32)
    // A copy Setup didn't put here has no uninstaller; Setup would install
    // somewhere else and leave this copy as it is.
    if (!exists(parentOf(exe) + "\\unins000.exe"))
        fail("this copy was not installed by the Labrador installer, so it cannot update itself");
    if (process_run::otherRunning(exe)) // it would keep labrador.exe locked
        fail("another copy of Labrador is open. Close it and try again");
    return { exe, "Labrador-for-Windows.exe" };
#else
    // The AppImage runtime names its file in APPIMAGE and its mount in APPDIR.
    // Programs started from some other AppImage inherit both, so this process
    // must be the one inside that mount.
    const char* appimage = std::getenv("APPIMAGE");
    const char* appdir = std::getenv("APPDIR");
    if (appimage && appdir && exe.rfind(realPath(appdir) + "/", 0) == 0)
    {
        const Target t{ realPath(appimage), "Labrador-for-Linux-" LABRADOR_PACKAGE_ARCH ".AppImage" };
        if (access(parentOf(t.path).c_str(), W_OK) != 0)
            fail("this account cannot change " + parentOf(t.path)
                + ". Move the AppImage to a folder of yours and update again");
        return t;
    }
    if (exe == kDebExecutable)
        return { exe, "Labrador-for-Linux-" LABRADOR_PACKAGE_ARCH ".deb" };
    fail("this copy was not installed from one of the release's packages, so it cannot update itself");
#endif
}

void install(const std::string& artifact, const Target& target, const std::string& work,
    const std::string& result_file, const Run& run, const Run& finish)
{
#if defined(__APPLE__)
    (void)result_file;
    installMac(artifact, target.path, work, run, finish);
#elif defined(_WIN32)
    (void)run;
    (void)finish;
    installWindows(artifact, target.path, work, result_file);
#else
    (void)result_file;
    if (target.path == kDebExecutable)
        installDeb(artifact, work, run, finish);
    else
        installAppImage(artifact, target.path, work, run);
#endif
}

bool afterUpdate(const std::string& old_pid, const std::string& ready_file)
{
    char* end = nullptr;
    const long pid = std::strtol(old_pid.c_str(), &end, 10);
    if (*end || pid <= 0)
        fail("not a process id: " + old_pid);
    if (!SDL_SaveFile(ready_file.c_str(), "", 0))
        fail("could not write " + ready_file + ": " + SDL_GetError());
    // The old build quits once it sees that; until then it holds the board.
    while (process_run::alive(pid))
        pause(50);
#ifdef __APPLE__
    const process_run::Child opener = process_run::spawnWatched("/usr/bin/open", { "-n", findTarget().path });
    std::optional<int> code;
    while (!(code = process_run::exitCodeOrNone(opener)))
        pause(50);
    if (*code != 0)
        fail("macOS could not open the new version (open exited with " + std::to_string(*code) + ")");
    return true;
#else
    return false;
#endif
}

void removeLeftovers(const Target& target, const Run& finish)
{
#if defined(__APPLE__)
    const std::string folder = parentOf(target.path) + "/", name = stagingName(target.path);
    std::vector<std::string> files;
    if (!SDL_EnumerateDirectory(folder.c_str(),
            [](void* out, const char*, const char* file) {
                ((std::vector<std::string>*)out)->push_back(file);
                return SDL_ENUM_CONTINUE;
            },
            &files))
        fail("could not list " + folder + ": " + SDL_GetError());
    std::string refused;
    for (const std::string& file : files)
        if (file.rfind(name, 0) == 0 && finish("/bin/rm", { "-rf", folder + file }).code != 0)
            refused = folder + file;
    if (!refused.empty())
        fail("an earlier version belongs to another account and stays at " + refused);
#elif defined(_WIN32)
    (void)target; // Setup leaves nothing beside the app
    (void)finish;
#else
    (void)finish;
    if (target.path != kDebExecutable)
    {
        removeFile(target.path + ".new");
        removeFile(target.path + ".previous");
    }
#endif
}

std::string takeResult(const std::string& result_file)
{
    size_t size = 0;
    void* data = SDL_LoadFile(result_file.c_str(), &size);
    if (!data)
        fail("the installer did not say what went wrong");
    std::string reason((const char*)data, size);
    SDL_free(data);
    removeFile(result_file);
    if (reason.rfind("\xEF\xBB\xBF", 0) == 0) // Windows PowerShell writes one
        reason.erase(0, 3);
    return process_run::tail(reason);
}

void removeWorkFolder(const std::string& work, const Run& finish)
{
#ifdef __APPLE__
    // Never delete into a mounted image.
    const std::string mount = work + "mnt";
    struct stat in{}, outside{};
    if (stat(mount.c_str(), &in) == 0 && stat(work.c_str(), &outside) == 0 && in.st_dev != outside.st_dev)
        detach(mount, finish);
#endif
#ifndef _WIN32
    removeTree(work, finish);
#else
    (void)finish; // the folder holds only files here
    int count = 0;
    char** names = SDL_GlobDirectory(work.c_str(), nullptr, 0, &count);
    if (!names)
        fail("could not list " + work + ": " + SDL_GetError());
    const std::vector<std::string> files(names, names + count);
    SDL_free(names);
    for (const std::string& f : files)
        removeFile(work + f);
    removeFile(work.substr(0, work.size() - 1));
#endif
}

} // namespace update
