// See Updater.h. Ported from the 56 Controller Tester's src/updater.cpp.
//
// Files: each process works in its own folder, <pref dir>/update/<pid>/, so two
// copies never share a download. A process removes those of processes that are
// gone, the build that installed it among them.

#include "update/Updater.h"

#include "platform/paths.h"
#include "update/Install.h"

#include <SDL3/SDL.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>

using update::Phase;
using update::Trigger;

namespace
{

// Thrown out of a job when shutdown() has stopped it. Not a std::exception, so
// that nothing can take stopping for a failure.
struct Stopped
{
};

const update::Build& self()
{
    static const update::Build build{ LABRADOR_GIT_SHA, LABRADOR_GIT_TIME };
    return build;
}

std::string rootFolder() { return getPrefPath() + "update/"; }
std::string workFolder(long pid) { return rootFolder() + std::to_string(pid) + "/"; }
// Where Windows' script leaves the reason an update was not installed. Outside
// every process's folder, so that the next launch finds it.
std::string resultFile() { return rootFolder() + "install-result.txt"; }

std::string readFile(const std::string& path)
{
    size_t size = 0;
    void* data = SDL_LoadFile(path.c_str(), &size);
    if (!data)
        throw std::runtime_error("could not read " + path + ": " + SDL_GetError());
    std::string text((const char*)data, size);
    SDL_free(data);
    return text;
}

std::string makeWorkFolder()
{
    const std::string work = workFolder(process_run::currentPid());
    if (!SDL_CreateDirectory(work.c_str()))
        throw std::runtime_error("could not create " + work + ": " + SDL_GetError());
    return work;
}

update::Clocks clocks()
{
    using namespace std::chrono;
    return { duration<double>(steady_clock::now().time_since_epoch()).count(),
        duration<double>(system_clock::now().time_since_epoch()).count() };
}

void logLine(const std::string& text) { fprintf(stderr, "updater: %s\n", text.c_str()); }

} // namespace

void Updater::start()
{
#if LABRADOR_UPDATER
    m_state.st.phase = Phase::Checking;
    m_request = Request::Check;
    m_thread = std::thread([this] {
        try
        {
            tidyUp();
            serve();
        }
        catch (const Stopped&)
        {
        }
    });
#endif
}

update::Status Updater::status()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state.st.phase == Phase::Downloading)
    {
        // Missing until curl has connected: nothing downloaded yet.
        SDL_PathInfo info;
        if (!m_part.empty() && SDL_GetPathInfo(m_part.c_str(), &info))
            m_state.st.bytes = info.size;
    }
    return m_state.st;
}

void Updater::check()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!update::mayAsk(m_state.st.phase) || !m_thread.joinable())
        return;
    m_state.st = update::Status{};
    m_state.st.phase = Phase::Checking;
    m_request = Request::Check;
    m_wake.notify_one();
}

void Updater::install()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state.st.phase != Phase::Available || !m_thread.joinable())
        return;
    m_state.st.phase = Phase::Downloading;
    m_state.st.bytes = 0;
    m_request = Request::Install;
    m_wake.notify_one();
}

void Updater::shutdown()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
        if (m_child)
            process_run::stop(*m_child);
        m_wake.notify_all();
    }
    if (m_thread.joinable())
        m_thread.join();
}

#ifdef LABRADOR_QA
void Updater::pretend(const update::Status& st)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_state.st = st;
}
#endif

void Updater::setPhase(Phase phase)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_state.st.phase = phase;
}

// A request first, then a scheduled check when one is due, else wait.
void Updater::serve()
{
    update::Schedule schedule(clocks());
    std::unique_lock<std::mutex> lock(m_mutex);
    while (!m_stop)
    {
        const Request request = m_request;
        m_request = Request::None;
        const bool may_check = update::mayCheck(m_state.st.phase);
        if (request == Request::None && !(may_check && schedule.due(clocks())))
        {
            const double seconds = may_check ? schedule.wait(clocks()) : update::kTick;
            m_wake.wait_for(lock, std::chrono::milliseconds((long long)(seconds * 1000)));
            schedule.look(clocks());
            continue;
        }
        lock.unlock();
        if (request == Request::Install)
            runInstall();
        else
        {
            schedule.checked(clocks());
            runCheck(request == Request::Check ? Trigger::Asked : Trigger::Scheduled);
        }
        lock.lock();
        schedule.busyUntil(clocks());
    }
}

void Updater::runCheck(Trigger trigger)
{
    try
    {
        update::Manifest found = fetchManifest();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_state = update::afterCheck(std::move(m_state), trigger, std::move(found), self());
    }
    catch (const std::exception& e)
    {
        logLine(std::string("could not check for updates: ") + e.what());
        std::lock_guard<std::mutex> lock(m_mutex);
        m_state = update::afterFailedCheck(std::move(m_state), trigger, e.what());
    }
}

void Updater::runInstall()
{
    try
    {
        // Before anything is downloaded: can this copy be replaced at all?
        const update::Target target = update::findTarget();
        // The newest manifest: the release only keeps the newest build's files.
        const update::Manifest m = fetchManifest();
        const std::string work = makeWorkFolder(), file = work + target.asset;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_state.st.commit = m.commit;
            m_state.st.version = m.version;
            m_part = file;
        }
        if (m.time <= self().time)
            throw std::runtime_error("there is no newer version any more");
        fetch(target.asset, file, 1800);
        update::requireAsset(m, target.asset, file);
        setPhase(Phase::Installing);
        update::install(file, target, work, resultFile(),
            [this](const std::string& p, const std::vector<std::string>& a) { return runStoppable(p, a); },
            [this](const std::string& p, const std::vector<std::string>& a) { return runToEnd(p, a); });
        setPhase(Phase::Restarting);
    }
    catch (const std::exception& e)
    {
        logLine(std::string("the update was not installed: ") + e.what());
        std::lock_guard<std::mutex> lock(m_mutex);
        m_state.st.phase = Phase::Failed;
        m_state.st.error = e.what();
        m_state.st.install_failed = true;
    }
}

// What earlier updates left behind goes. Failing at that costs some disk space,
// which is no reason to stop the app from updating, so it is only logged.
void Updater::tidyUp()
{
    const update::Run finish
        = [this](const std::string& p, const std::vector<std::string>& a) { return runToEnd(p, a); };
    try
    {
        update::removeLeftovers(update::findTarget(), finish);
    }
    catch (const std::exception& e)
    {
        logLine(std::string("did not look for what the last update left: ") + e.what());
    }
    int count = 0;
    char** names = SDL_GlobDirectory(rootFolder().c_str(), "*", 0, &count);
    if (!names)
        return; // no update has ever been downloaded here
    const std::vector<std::string> found(names, names + count);
    SDL_free(names);
    for (const std::string& name : found)
    {
        char* end = nullptr;
        const long pid = std::strtol(name.c_str(), &end, 10);
        if (*end || pid <= 0 || pid == process_run::currentPid() || process_run::alive(pid))
            continue;
        try
        {
            update::removeWorkFolder(workFolder(pid), finish);
        }
        catch (const std::exception& e)
        {
            logLine(std::string("could not remove an old download: ") + e.what());
        }
    }
    if (!SDL_GetPathInfo(resultFile().c_str(), nullptr))
        return;
    std::string reason = readFile(resultFile());
    SDL_RemovePath(resultFile().c_str());
    if (reason.rfind("\xEF\xBB\xBF", 0) == 0) // Windows PowerShell writes one
        reason.erase(0, 3);
    logLine("the last update was not installed: " + reason);
    // Shown instead of this launch's check; the schedule checks again later.
    std::lock_guard<std::mutex> lock(m_mutex);
    m_state.st.phase = Phase::Failed;
    m_state.st.error = process_run::tail(reason);
    m_state.st.install_failed = true;
    m_request = Request::None;
}

update::Manifest Updater::fetchManifest()
{
    const std::string out = makeWorkFolder() + "update-manifest.txt";
    fetch("update-manifest.txt", out, 30);
    return update::parseSignedManifest(readFile(out), LABRADOR_UPDATE_PUBLIC_KEY);
}

void Updater::fetch(const std::string& name, const std::string& out, int max_seconds)
{
    const process_run::Result r = runStoppable(process_run::curl(),
        { "-fsSL", "--connect-timeout", "15", "--max-time", std::to_string(max_seconds), "-o", out,
            LABRADOR_UPDATE_URL + name });
    if (r.code != 0)
        throw std::runtime_error(update::curlFailure(r.code, r.output));
}

process_run::Result Updater::runStoppable(const std::string& program, const std::vector<std::string>& args)
{
    process_run::Watch watch;
    watch.started = [this](process_run::Child child) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_child = child;
        if (m_stop) // shutdown() came too early to see this child
            process_run::stop(child);
    };
    watch.finished = [this] {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_child.reset();
    };
    process_run::Result r = process_run::run(program, args, makeWorkFolder() + "tool.log", &watch);
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stop)
        throw Stopped{};
    return r;
}

process_run::Result Updater::runToEnd(const std::string& program, const std::vector<std::string>& args)
{
    return process_run::run(program, args, makeWorkFolder() + "tool.log");
}
