#pragma once

// Installs an update that Updater.cpp has already verified over the copy that
// is running, and gets the new build started. Paths are UTF-8 strings: the app
// does not use std::filesystem (its macOS 10.13 floor).
//
// macOS: the .dmg is attached without a Finder window and its bundle copied
//   beside the old one, checked (same bundle id, intact signature, same
//   Developer ID team) and swapped in with one atomic rename.
// Linux AppImage: the file is replaced by rename(2).
//   Both start the new build with kAfterUpdateFlag. Once it reports in, this
//   process quits; if it never does, the previous copy is put back.
// Linux .deb: apt installs the package through pkexec (one password prompt), or
//   on a Chromebook through sudo (none).
// Windows: a hidden PowerShell script runs the installer silently (one UAC
//   prompt), which waits for this process to exit, and starts the app again.
//
// Everywhere the new build is first tried out with kTryStartFlag, before anything
// is replaced: one that doesn't run here leaves this one as it is, and open.

#include "app/ProcessRun.h"

#include <functional>
#include <string>
#include <vector>

namespace update
{

// `<app> --after-update <old pid> <ready file>`: how an old build starts the new
// one. The build that installs is always the old one, so every later build must
// keep accepting this.
inline constexpr const char* kAfterUpdateFlag = "--after-update";

// `<app> --try-start`: draws a few frames unseen and exits, with 0 if that worked.
// Every later build must keep this too: installed copies ask it of a new one, and
// refuse the update when it fails.
inline constexpr const char* kTryStartFlag = "--try-start";

// Runs a tool to completion and returns its exit code and output.
using Run = std::function<process_run::Result(const std::string& program, const std::vector<std::string>& args)>;

// The copy this process runs from.
struct Target
{
    std::string path;  // the .app bundle, the AppImage, or the executable
    std::string asset; // the release file that replaces it
};

// Throws, in words for the update dialog, when this copy did not come from one
// of the release's packages or cannot be replaced by this user right now.
Target findTarget();

// Replaces `target` with the verified `artifact` and starts the new build or,
// on Windows, the script that will. The caller quits next. `work` is this
// process's scratch folder, ending in a separator. Throws the reason if the
// update was not installed; this build is then still in place.
//
// `run` may be stopped because the app is closing, so it is only used where
// stopping leaves nothing half done. `finish` always runs to completion.
void install(const std::string& artifact, const Target& target, const std::string& work,
    const std::string& result_file, const Run& run, const Run& finish);

// The new build's side of kAfterUpdateFlag: reports in and waits for the old
// build to exit. Returns true when this process should exit straight away,
// because it has opened the app as a fresh process (macOS, where the Dock would
// otherwise show two copies).
bool afterUpdate(const std::string& old_pid, const std::string& ready_file);

// Removes what an install left beside the running copy: the previous build,
// kept until the new one ran, or a copy an interrupted install half made.
void removeLeftovers(const Target& target, const Run& finish);

// The reason an update was not installed, which Windows' script left in `result_file`.
// Reading it removes it.
std::string takeResult(const std::string& result_file);

// Removes a scratch folder whose process is gone, detaching first an image an
// interrupted install left mounted in it (macOS).
void removeWorkFolder(const std::string& work, const Run& finish);

// ---- Text, separate so that tests/update_tests.cpp can check it

// What a failed `curl -fsSL` means, in words for the dialog.
std::string curlFailure(int code, const std::string& output);
// A PowerShell single-quoted string literal.
std::string powershellQuote(const std::string& utf8);
// powershell.exe -EncodedCommand takes base64 of the script in UTF-16LE.
std::string powershellEncode(const std::string& utf8_script);

struct Handover
{
    long app_pid;
    std::string installer;
    std::string app;          // started again afterwards
    std::string started_file; // written first: PowerShell runs scripts here
    std::string tried_out_file; // written by the installer once the new version ran: the app can quit
    std::string result_file;  // holds the reason, if the update was not installed
};
std::string windowsHandoverScript(const Handover& h);

} // namespace update
