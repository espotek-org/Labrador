#include "autoqa/ReplugTests.h"

#include "app/App.h"
#include "autoqa/Png.h"

#include "DeviceSession.h"
#include "JsonWriter.h"
#include "librador.h"
#include "librador_platform.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>

namespace autoqa
{
namespace
{
// Settings the board doesn't start with, so that one the app didn't set again after the board
// restarted shows in what the inputs read. SG1 also plays a wave that needs the raised supply.
// 831 Hz: see BASE_HZ and ODD_HZ in HwTests.cpp.
constexpr double HZ = 831.0;
constexpr float SUPPLY_V = 8.0f;
constexpr double GAIN = 4;
constexpr float VPP = 2.0f, BASE_V = 0.5f;
constexpr float HIGH_VPP = 6.0f;
constexpr double WAVE_SETTLE_S = 0.5;

constexpr int LONG_OFF_MS = 4000;
// Shorter than the app's 0.5 s look for a board, so that it may never see the board missing.
constexpr int BLIP_OFF_MS = 100;
constexpr int QUICK_OFF_MS = 400, QUICK_ON_MS = 900, QUICK_TIMES = 5;

constexpr double SETTLE_S = 1.0;
constexpr double ARRIVING_S = 0.5; // frames that stay away longer than this have stopped
constexpr double STEADY_S = 1.0;
constexpr double START_TIMEOUT_S = 20;
// Windows goes on delivering the frames of a board that has gone for about a second, so a stream
// counts as the new one only once it has outlived that.
constexpr double OUTLIVE_S = 2.5;
// The caller may look for a request only every ten seconds or so.
constexpr double ANSWER_TIMEOUT_S = 90;
// What a user may expect: the app looks for a board twice a second.
constexpr double NOTICE_LIMIT_S = 3;
constexpr double RECONNECT_LIMIT_S = 10;
// After this long Windows calls a window "not responding".
constexpr double FROZEN_LIMIT_S = 5;

std::map<std::string, std::string> statusFields(App& app)
{
    std::map<std::string, std::string> fields;
    std::istringstream in(app.statusLine());
    for (std::string item; in >> item;)
        if (const size_t eq = item.find('='); eq != std::string::npos)
            fields[item.substr(0, eq)] = item.substr(eq + 1);
    return fields;
}

void sleepFor(double seconds)
{
    std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
}

std::string oneDecimal(double v)
{
    char text[32];
    std::snprintf(text, sizeof text, "%.1f", v);
    return text;
}

struct ReplugTest
{
    const char* id;
    const char* title;
};
const ReplugTest TESTS[] = {
    {"replug.bulk_831hz", "Unplugged for 4 s while streaming over bulk: the app says so, and measures 831 Hz again after"},
    {"replug.iso1_831hz", "Unplugged for 4 s while streaming over iso1: the app says so, and measures 831 Hz again after"},
    {"replug.iso6_831hz", "Unplugged for 4 s while streaming over iso6: the app says so, and measures 831 Hz again after"},
    {"replug.paused_831hz", "Unplugged for 4 s with both inputs paused: still paused after, and measures 831 Hz once resumed"},
    {"replug.idle_831hz", "Unplugged for 4 s with no input measured: measures 831 Hz once the scope is switched on"},
    {"replug.scope1_fast_831hz", "Unplugged for 4 s in the fast one-channel mode: comes back in that mode, measuring 831 Hz"},
    {"replug.blip_831hz", "Power lost for a tenth of a second, too short to see the board missing: measures 831 Hz again after"},
    {"replug.quick_831hz", "Unplugged and plugged back in five times within seconds: measures 831 Hz again after"},
};
} // namespace

std::vector<TestSpec> replugTestSpecs()
{
    std::vector<TestSpec> specs;
    for (const ReplugTest& t : TESTS)
        specs.push_back(TestSpec{t.id, "replug", t.title, {"board", "sg1_ch1", "sg2_ch2"}, {}});
    return specs;
}

ReplugTests::ReplugTests(Runner& runner, HardwareTests& hw, std::string out_dir,
                         std::function<void(const std::string&)> status, std::function<void(const std::string&)> log)
    : m_runner(runner), m_hw(hw), m_out(std::move(out_dir)), m_status(std::move(status)), m_log(std::move(log))
{
}

ReplugTests::~ReplugTests()
{
    if (m_thread.joinable())
        m_thread.join();
}

void ReplugTests::start(const std::vector<PlannedTest>& planned)
{
    m_error.clear();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_finished = false;
        m_last_drawn = -1;
    }
    m_thread = std::thread([this, planned]() {
        try
        {
            script(planned);
        }
        catch (const std::exception& e)
        {
            m_error = e.what();
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_finished = true;
    });
}

bool ReplugTests::frame(App& app)
{
    watch(app);
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_job)
    {
        const std::function<void(App&)> job = m_job;
        lock.unlock();
        std::exception_ptr error;
        try
        {
            job(app);
        }
        catch (...)
        {
            error = std::current_exception(); // for the script, which asked for it
        }
        lock.lock();
        m_job = nullptr;
        m_job_error = error;
        // A capture takes its time in the frame loop, and is no freeze of the app's.
        m_last_drawn = -1;
        m_job_done.notify_all();
    }
    if (!m_finished)
        return false;
    lock.unlock();
    m_thread.join();
    return true;
}

void ReplugTests::onMain(std::function<void(App&)> job)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_job = std::move(job);
    m_job_done.wait(lock, [this] { return !m_job; });
    if (m_job_error)
        std::rethrow_exception(m_job_error);
}

void ReplugTests::watch(App& app)
{
    const double now = nowSeconds();
    const std::string board = statusFields(app).at("board");
    uint64_t total = 0;
    if (librador_is_connected())
    {
        const FrameStats f = FrameStats::now();
        total = f.ok + f.bad_checksum + f.dropped + f.unvalidated;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_last_drawn >= 0)
        m_seen.longest_gap_s = std::max(m_seen.longest_gap_s, now - m_last_drawn);
    m_last_drawn = now;
    // The counters start again from nothing with every connection.
    if (total > m_last_total)
        m_last_arrival = now;
    m_last_total = total;

    if (board != m_seen.board)
    {
        m_seen.history += (m_seen.history.empty() ? "" : ", ") + board + " at " + oneDecimal(now - m_seen.since) + " s";
        if (board == "absent" && m_seen.absent_at < 0)
        {
            m_seen.absent_at = now;
            m_seen.last_frame_at = m_last_arrival;
        }
        m_seen.board = board;
    }
    if (board != "streaming" && m_seen.ended_at < 0)
        m_seen.ended_at = now;
    if (board != "streaming" || now - m_last_arrival > ARRIVING_S)
        m_seen.streaming_since = -1;
    else if (m_seen.streaming_since < 0)
        m_seen.streaming_since = now;
}

void ReplugTests::watchFrom()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_seen = Seen();
    m_seen.since = nowSeconds();
}

ReplugTests::Seen ReplugTests::seen()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_seen;
}

bool ReplugTests::waitUntil(double timeout_s, const std::function<bool(const Seen&)>& done)
{
    const double give_up = nowSeconds() + timeout_s;
    while (!done(seen()))
    {
        if (nowSeconds() >= give_up)
            return false;
        sleepFor(0.02);
    }
    return true;
}

void ReplugTests::setUp(TestContext& ctx, const Setup& setup)
{
    onMain([&](App& app) {
        app.setLayoutMode(App::LayoutMode::Desktop);
        app.setThemeId("classic-dark");
        app.setFontScale(1.0f);
        app.setWindowSize(1280, 720);
        app.showSidePanelPage(0);

        InstrumentState& s = app.state();
        s = InstrumentState();
        s.calibration = m_saved.calibration;
        s.auto_gain = false;
        s.gain = GAIN;
        s.supply_v = SUPPLY_V;
        s.input = setup.input;
        const Waveform::Kind shapes[2] = {Waveform::Kind::Sine, Waveform::Kind::Triangle};
        for (int i = 0; i < 2; i++)
        {
            GeneratorState& g = s.gen[i];
            g.wave = waveformIndex(shapes[i]);
            g.current().hz = static_cast<float>(HZ);
            g.current().vpp = VPP;
            g.current().base_v = BASE_V;
            g.on = true;
        }

        // A session of its own on the transport asked for; the app connects it by itself.
        const librador_host_hooks hooks = librador_get_host_hooks();
        const librador_logger_p logger = librador_logger_get();
        void* const userdata = librador_logger_get_userdata();
        librador_exit();
        if (librador_init(setup.transport) < 0)
            throw std::runtime_error("librador_init failed");
        librador_logger_set(userdata, logger);
        librador_set_host_hooks(hooks);
    });
    watchFrom();
    if (setup.input != InputMode::None)
    {
        waitStreaming("before the unplug", START_TIMEOUT_S);
        onMain([&](App&) {
            const std::string active = transportName(librador_get_active_transport());
            if (setup.transport != LABRADOR_TRANSPORT_AUTO)
                ctx.measureText("transport", active, transportName(setup.transport));
            else
                ctx.measureText("transport", active);
        });
        judge(ctx, "before", setup);
    }
    else if (!waitUntil(START_TIMEOUT_S, [](const Seen& s) { return s.board == "streaming" || s.board == "connected"; }))
        throw TestFailed{"the app had no board before the unplug (" + seen().history + ")"};
    if (setup.paused)
        onMain([](App& app) { app.state().setPaused(true); });
    sleepFor(SETTLE_S);
}

void ReplugTests::waitStreaming(const std::string& when, double timeout_s)
{
    if (!waitUntil(timeout_s,
                   [](const Seen& s) { return s.streaming_since >= 0 && nowSeconds() - s.streaming_since >= STEADY_S; }))
        throw TestFailed{when + ": the app's stream didn't run within " + oneDecimal(timeout_s) + " s (board: " +
                         seen().history + ")"};
}

void ReplugTests::waitNewStream(double power_back_at)
{
    // A board that has lost its power can't carry on with a stream: the app must have ended the
    // one it had, however briefly the board was gone.
    const auto running = [power_back_at](const Seen& s) {
        return s.ended_at >= 0 && s.streaming_since > s.ended_at &&
               nowSeconds() - std::max(s.streaming_since, power_back_at + OUTLIVE_S - STEADY_S) >= STEADY_S;
    };
    if (!waitUntil(START_TIMEOUT_S, running))
        throw TestFailed{std::string("after the replug: ") +
                         (seen().ended_at < 0 ? "the app never noticed that its stream had ended"
                                              : "the app's new stream didn't run") +
                         " within " + oneDecimal(START_TIMEOUT_S) + " s (board: " + seen().history + ")"};
}

void ReplugTests::judge(TestContext& ctx, const std::string& when, const Setup& setup)
{
    // What happens in a stream's first moments isn't judged.
    sleepFor(SETTLE_S);
    onMain([&](App& app) {
        const std::map<std::string, std::string> fields = statusFields(app);
        for (const char* flag : {"safety_mode", "uninitialised_mode", "flashing"})
            ctx.measure(when + ": " + flag + " warning", "", std::stod(fields.at(flag)), 0, 0, 0);
        LiveSignals live;
        live.sg[0] = SignalSpec::periodic(SignalSpec::Wave::Sine, HZ, VPP, BASE_V);
        live.sg[1] = SignalSpec::periodic(SignalSpec::Wave::Triangle, HZ, VPP, BASE_V);
        live.gain = GAIN;
        live.ch2 = setup.input == InputMode::ScopeScope;
        const double tier = 750; // InstrumentState's default: samples a millisecond in the fast mode
        const double rate = (setup.input == InputMode::ScopeFast ? tier : tier / 2) * 1000;
        ctx.measure(when + ": sample rate", "S/s", librador_get_samples_per_second(), rate, rate, rate);
        m_hw.judgeLive(ctx, when, live);
        app.state().gen[0].current().vpp = HIGH_VPP;
    });
    sleepFor(WAVE_SETTLE_S);
    onMain([&](App& app) {
        m_hw.judgeLivePeak(ctx, when, GAIN);
        app.state().gen[0].current().vpp = VPP;
    });
}

int ReplugTests::askFor(const Cut& cut)
{
    const int n = ++m_requests;
    const std::string path = m_out + "/unplug/request-" + std::to_string(n) + ".json";
    const std::string tmp = path + ".tmp";
    {
        std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
        file << "{\"request\": " << n << ", \"off_ms\": " << cut.off_ms << ", \"on_ms\": " << cut.on_ms
             << ", \"times\": " << cut.times << "}\n";
        if (!file)
            throw std::runtime_error("writing " + tmp + " failed");
    }
    if (!SDL_RenamePath(tmp.c_str(), path.c_str()))
        throw std::runtime_error("cannot rename " + tmp + ": " + SDL_GetError());
    m_log("  unplug request " + std::to_string(n) + ": " + std::to_string(cut.times) + " x " +
          std::to_string(cut.off_ms) + " ms without power");
    return n;
}

// The caller's answer-<n>.txt: a first line "ok" once the board has its power back for good, or
// "refused" and why. It counts once its line has ended, so one half written is not read.
bool ReplugTests::answered(int request)
{
    std::ifstream file(m_out + "/unplug/answer-" + std::to_string(request) + ".txt", std::ios::binary);
    std::string line;
    if (!std::getline(file, line) || file.eof())
        return false;
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    if (line != "ok")
        throw std::runtime_error("the caller didn't unplug the board: " + line);
    return true;
}

double ReplugTests::waitForAnswer(int request, const Cut& cut)
{
    const double give_up = nowSeconds() + ANSWER_TIMEOUT_S + cut.times * (cut.off_ms + cut.on_ms) / 1000.0;
    while (!answered(request))
    {
        if (nowSeconds() >= give_up)
            throw std::runtime_error("the caller made " + m_out + "/unplug but never answered request " +
                                     std::to_string(request));
        sleepFor(0.1);
    }
    return nowSeconds();
}

// What the app did from the unplug to its running stream, which there is one of again.
void ReplugTests::recordReturn(TestContext& ctx, double power_back_at)
{
    const Seen s = seen();
    ctx.note("board: " + s.history);
    ctx.measure("from the caller saying that the power is back to a running stream", "s",
                std::max(0.0, s.streaming_since - power_back_at), std::nullopt, std::nullopt, RECONNECT_LIMIT_S);
    ctx.measure("longest time the app drew nothing", "s", s.longest_gap_s, std::nullopt, std::nullopt,
                FROZEN_LIMIT_S);
}

void ReplugTests::screenshot(TestContext& ctx, const std::string& name, const std::string& caption)
{
    onMain([](App& app) { app.requestFrameCapture(); });
    int w = 0, h = 0;
    std::vector<unsigned char> rgb;
    for (bool taken = false; !taken;)
        onMain([&](App& app) { taken = app.takeFrameCapture(&w, &h, &rgb); });
    const std::string png = ctx.path("screenshots", name + ".png");
    writePngRgb(ctx.absolute(png), w, h, rgb);
    ctx.artifact(png, "png", caption);
}

// Out for long enough that the app must notice, and back.
void ReplugTests::unplugged(TestContext& ctx, const Setup& setup)
{
    setUp(ctx, setup);
    watchFrom();
    const Cut cut{LONG_OFF_MS, 0, 1};
    const int request = askFor(cut);
    // An answer with the app still saying that it has a board: it missed the whole unplug.
    const double give_up = nowSeconds() + ANSWER_TIMEOUT_S;
    while (seen().absent_at < 0 && !answered(request))
    {
        if (nowSeconds() >= give_up)
            throw std::runtime_error("the caller never answered unplug request " + std::to_string(request));
        sleepFor(0.02);
    }
    const Seen gone = seen();
    ctx.measureText("the app said that there was no board while it was unplugged", gone.absent_at >= 0 ? "yes" : "no",
                    "yes");
    if (gone.absent_at >= 0)
    {
        if (setup.input != InputMode::None)
            ctx.measure("from the last USB frame to saying so", "s", gone.absent_at - gone.last_frame_at, std::nullopt,
                        std::nullopt, NOTICE_LIMIT_S);
        screenshot(ctx, "unplugged", "the app while the board was unplugged: it should say that no Labrador is found");
    }
    const double power_back_at = waitForAnswer(request, cut);

    if (setup.input == InputMode::None)
    {
        const bool back = waitUntil(START_TIMEOUT_S, [](const Seen& s) {
            return s.absent_at >= 0 && (s.board == "streaming" || s.board == "connected");
        });
        if (!back)
            ctx.fail("the app didn't connect the board again within " + oneDecimal(START_TIMEOUT_S) + " s (board: " +
                     seen().history + ")");
        onMain([](App& app) { app.state().input = InputMode::ScopeScope; });
    }
    waitNewStream(power_back_at);
    recordReturn(ctx, power_back_at);
    Setup now = setup;
    if (setup.input == InputMode::None)
        now.input = InputMode::ScopeScope;
    if (setup.paused)
    {
        bool paused = false;
        onMain([&](App& app) {
            paused = app.state().ch[0].paused && app.state().ch[1].paused;
            app.state().setPaused(false);
        });
        ctx.measureText("both inputs still paused after the replug", paused ? "yes" : "no", "yes");
    }
    judge(ctx, "after", now);
}

// Out so briefly, or so often, that what the app shows meanwhile isn't judged. It must come right.
void ReplugTests::brieflyUnplugged(TestContext& ctx, const Cut& cut)
{
    const Setup setup{LABRADOR_TRANSPORT_AUTO};
    setUp(ctx, setup);
    watchFrom();
    const double power_back_at = waitForAnswer(askFor(cut), cut);
    waitNewStream(power_back_at);
    recordReturn(ctx, power_back_at);
    judge(ctx, "after", setup);
}

void ReplugTests::script(const std::vector<PlannedTest>& planned)
{
    const std::map<std::string, std::function<void(TestContext&)>> tests = {
        {"replug.bulk_831hz", [this](TestContext& c) { unplugged(c, {LABRADOR_TRANSPORT_BULK}); }},
        {"replug.iso1_831hz", [this](TestContext& c) { unplugged(c, {LABRADOR_TRANSPORT_ISO1}); }},
        {"replug.iso6_831hz", [this](TestContext& c) { unplugged(c, {LABRADOR_TRANSPORT_ISO6}); }},
        {"replug.paused_831hz",
         [this](TestContext& c) { unplugged(c, {LABRADOR_TRANSPORT_AUTO, InputMode::ScopeScope, true}); }},
        {"replug.idle_831hz", [this](TestContext& c) { unplugged(c, {LABRADOR_TRANSPORT_AUTO, InputMode::None}); }},
        {"replug.scope1_fast_831hz",
         [this](TestContext& c) { unplugged(c, {LABRADOR_TRANSPORT_AUTO, InputMode::ScopeFast}); }},
        {"replug.blip_831hz", [this](TestContext& c) { brieflyUnplugged(c, {BLIP_OFF_MS, 0, 1}); }},
        {"replug.quick_831hz",
         [this](TestContext& c) { brieflyUnplugged(c, {QUICK_OFF_MS, QUICK_ON_MS, QUICK_TIMES}); }},
    };
    // Here rather than in start(): a run without screenshots has no instruments before this phase's
    // first frame.
    onMain([this](App& app) { m_saved = app.state(); });
    for (const PlannedTest& p : planned)
    {
        m_status(p.test.id);
        const std::function<void(TestContext&)>& test = tests.at(p.test.id);
        m_runner.run(p.test, [&](TestContext& ctx) {
            if (!SDL_GetPathInfo((m_out + "/unplug").c_str(), nullptr))
                ctx.skip("nobody here can unplug the board (the caller made no unplug directory)");
#ifdef __APPLE__
            if (p.test.id.rfind("replug.iso", 0) == 0)
                ctx.skip("librador runs only bulk on macOS");
#endif
            test(ctx);
        });
    }
    // The transport the app chooses for itself again.
    onMain([this](App& app) {
        app.state() = m_saved;
        const librador_host_hooks hooks = librador_get_host_hooks();
        const librador_logger_p logger = librador_logger_get();
        void* const userdata = librador_logger_get_userdata();
        librador_exit();
        if (librador_init(LABRADOR_TRANSPORT_AUTO) < 0)
            throw std::runtime_error("librador_init failed after the replug tests");
        librador_logger_set(userdata, logger);
        librador_set_host_hooks(hooks);
    });
}
} // namespace autoqa
