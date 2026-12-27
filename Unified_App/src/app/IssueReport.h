#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// "Report a problem": collects diagnostics (app and firmware version, OS,
// USB transport and rate tier, where the board sits on the bus and whether a
// hub is in the way, the stream's frame counters, recent log lines and, if
// the user agrees, the last half second of each scope channel's samples) and
// uploads them with the user's description to the issue server
// (updates.espotek.com/labrador-issues/, an HTTP PUT made by the system curl,
// as the 56 Controller Tester's updater does).
//
// The UI only calls submit() and reads state(). submit() takes its snapshot
// of librador on the calling (UI) thread, which is quick; building the report
// and the upload happen on a background thread, so the frame loop never waits
// on the network.
class IssueReporter
{
  public:
    enum class State
    {
        Idle,       // nothing submitted yet (or reset() since)
        Collecting, // gathering diagnostics
        Sending,    // uploading
        Sent,       // done: reportId() is the id to quote
        Failed      // done: error() says what went wrong
    };

    ~IssueReporter();

    // Where the recent log lines come from (App's debug console). Set once
    // at startup, before the first submit().
    void setLogSource(std::function<std::string()> source) { m_log_source = std::move(source); }

    // Starts a report. Ignored while one is in flight. `contact` is
    // optional (an email address the user chose to give).
    void submit(const std::string& description, const std::string& contact,
        bool include_signal_buffers);

    State state() const;
    std::string reportId() const; // valid in State::Sent
    std::string error() const;    // valid in State::Failed

    // Back to Idle after Sent or Failed (the dialog's "Close" / "Try again").
    void reset();

#ifdef LABRADOR_QA
    // GUI tests: the dialog as it is in this state, with nothing sent.
    void pretend(State state) { finish(state, "", state == State::Failed ? "this is only a test" : ""); }
#endif

    // One line per item a report carries, for the dialog to list before the
    // user sends it (the buffer line only when include_signal_buffers).
    static std::vector<std::string> contentsSummary(bool include_signal_buffers);

  private:
    struct Snapshot
    {
        std::string id;
        std::string created_utc;
        std::string description;
        std::string contact;
        std::string log;
        bool connected = false;
        // The firmware the board reported at connect. firmware_error is
        // librador's code when it had none to give; the version and variant
        // then mean nothing and the report leaves them out.
        int firmware_error = 0;
        int firmware_version = 0;
        int firmware_variant = 0;
        int transport = 0;
        int rate_tier = 0;
        double samples_per_second = 0;
        std::string usb_location;
        uint64_t frames_ok = 0, frames_bad = 0, frames_dropped = 0, frames_unvalidated = 0;
        // The last half second of each channel, in millivolts (empty when the
        // user left the buffers out or nothing was streaming).
        std::vector<int16_t> ch1_mv, ch2_mv;
    };

    Snapshot takeSnapshot(const std::string& description, const std::string& contact,
        bool include_signal_buffers);
    void run(Snapshot snapshot);
    void finish(State state, const std::string& id, const std::string& error);

    std::function<std::string()> m_log_source;
    mutable std::mutex m_mutex;
    State m_state = State::Idle;
    std::string m_report_id;
    std::string m_error;
    std::thread m_worker;
};
