#pragma once

// Keeps an installed copy up to date with the "continuous" release on GitHub.
// It looks at launch and every half hour; when there is a newer build, the
// dialog (ui/UpdateDialog.h) offers it, and one click downloads, verifies and
// installs it and restarts the app.
//
// On only in the release's own packages (LABRADOR_UPDATER in CMakeLists.txt) and
// never in a QA run. A copy built from source has no updater, nor does Android.
//
// One thread does all the work; nothing here makes the UI wait on the network.

#include "app/ProcessRun.h"
#include "update/Policy.h"

#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

class Updater
{
  public:
    ~Updater() { shutdown(); }

    void start();            // tidies up after the last update, then checks
    update::Status status();
    void check();            // somebody asked: check now
    void install();          // Available: download, install, start the new build
    void shutdown();         // stops any download and joins the thread

#ifdef LABRADOR_QA
    // For the GUI tests and screenshots of the dialog: shows this and does nothing.
    void pretend(const update::Status& st);
#endif

  private:
    enum class Request { None, Check, Install };

    void serve();
    void runCheck(update::Trigger trigger);
    void runInstall();
    void tidyUp();
    void setPhase(update::Phase phase);
    update::Manifest fetchManifest();
    void fetch(const std::string& name, const std::string& out, int max_seconds);
    process_run::Result runStoppable(const std::string& program, const std::vector<std::string>& args);
    process_run::Result runToEnd(const std::string& program, const std::vector<std::string>& args);

    std::mutex m_mutex; // guards what follows
    std::condition_variable m_wake;
    update::State m_state;
    Request m_request = Request::None;
    bool m_stop = false;
    std::optional<process_run::Child> m_child; // the download in flight

    std::string m_part; // where the download in flight is written
    std::thread m_thread;
};
