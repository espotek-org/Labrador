#pragma once

// The replug tests (group replug, docs/auto-qa.md): the board really loses its power while the
// app is using it, and gets it back. Unlike the hardware tests they leave the app's own librador
// session in place, because what they test is the app: that it notices, says so and keeps
// running, and that it reconnects and sets the board up again by itself.
//
// Only the caller can unplug the board. It says that it will by making the directory
// <out_dir>/unplug before it starts the app; without it these tests are skipped.

#include "autoqa/HwTests.h"
#include "autoqa/Plan.h"
#include "autoqa/Report.h"
#include "state/InstrumentState.h"

#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class App;

namespace autoqa
{
std::vector<TestSpec> replugTestSpecs();

// Each test is a script on a thread of its own, while the app goes on drawing and looking for
// its board as it does for a user. Everything the script does to the app or to librador runs in
// the frame loop (onMain), and every frame is watched for what the app says about the board.
class ReplugTests
{
  public:
    ReplugTests(Runner& runner, HardwareTests& hw, std::string out_dir,
                std::function<void(const std::string&)> status, std::function<void(const std::string&)> log);
    ~ReplugTests();

    // Starts these planned tests. The app has its own session, with USB on.
    void start(const std::vector<PlannedTest>& planned);
    // Once per frame after start(). True when they have all run and the app is as it was.
    bool frame(App& app);
    // Why the sequence stopped early; empty if it didn't.
    const std::string& error() const { return m_error; }

  private:
    struct Setup
    {
        int transport;
        InputMode input = InputMode::ScopeScope;
        bool paused = false;
    };
    struct Cut
    {
        int off_ms; // without power
        int on_ms;  // with power after it, before the next one
        int times;
    };
    // What the frame loop has seen since the last watchFrom().
    struct Seen
    {
        double since = 0;
        double absent_at = -1;     // the app first said that there is no board
        double last_frame_at = -1; // USB frames last arrived before that
        double ended_at = -1;      // the stream there was at the start ended (the app first stopped saying streaming)
        double streaming_since = -1; // the app says streaming, and frames have arrived every half second since
        double longest_gap_s = 0;  // between two frames the app drew
        std::string board;         // the status line's word for it now
        std::string history;       // each change of that word, with the time
    };

    void script(const std::vector<PlannedTest>& planned);
    void onMain(std::function<void(App&)> job);
    void watch(App& app);
    void watchFrom();
    Seen seen();
    bool waitUntil(double timeout_s, const std::function<bool(const Seen&)>& done);

    void setUp(TestContext& ctx, const Setup& setup);
    void waitStreaming(const std::string& when, double timeout_s);
    // The same for a stream begun since the board lost its power, and still running a while after
    // `power_back_at`.
    void waitNewStream(double power_back_at);
    void judge(TestContext& ctx, const std::string& when, const Setup& setup);
    void recordReturn(TestContext& ctx, double power_back_at);
    // Asks the caller for the cut; returns its request number.
    int askFor(const Cut& cut);
    bool answered(int request);
    // Waits for the caller to have finished and returns when that was; throws if it refused.
    double waitForAnswer(int request, const Cut& cut);
    void screenshot(TestContext& ctx, const std::string& name, const std::string& caption);

    void unplugged(TestContext& ctx, const Setup& setup);
    void brieflyUnplugged(TestContext& ctx, const Cut& cut);

    Runner& m_runner;
    HardwareTests& m_hw;
    std::string m_out;
    std::function<void(const std::string&)> m_status, m_log;
    int m_requests = 0; // over the whole run, so that no request file is ever reused

    std::thread m_thread;
    std::string m_error;
    InstrumentState m_saved; // the app's settings, given back at the end

    std::mutex m_mutex; // everything below
    std::condition_variable m_job_done;
    std::function<void(App&)> m_job;
    std::exception_ptr m_job_error;
    bool m_finished = false;
    Seen m_seen;
    double m_last_drawn = -1;
    uint64_t m_last_total = 0;
    double m_last_arrival = -1;
};
} // namespace autoqa
