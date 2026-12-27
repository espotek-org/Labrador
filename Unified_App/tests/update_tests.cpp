// The updater's checks and decisions (src/update/), with made-up times and a
// manifest made by packaging/update-manifest.sh with a throwaway key.
//   cmake --build build/linux --target update_tests && build/linux/update_tests

#include "update/Install.h"
#include "update/Manifest.h"
#include "update/Policy.h"

#include <cstdio>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>

using namespace update;

static const std::string kKey = "48c3d01d0e8900d8876e97645ddacec883c8296800ae8f6acf75290c998451f3";
static const std::string kCommit = "8704bb1f9c716f3be067d2477464263f082acec6";
static const std::string kBody = "labrador-update 1\ncommit " + kCommit + "\ntime 1798177893\nversion 2.0.57\n"
    "1f001aa9141737736ef0130a8bbf2f85610280fa20c7bb6de6758f58f35ea007"
    "08c567153c3ca0d7fa3868eb45693f1468f31bb1683e47e1b73f6236e36c742b"
    "  asset.bin\n";
static const std::string kSignature
    = "signature dc4e1d774f78711f68d4ae4a9fd08ba5e6c96f764748e1d63b5ca3c148525612"
      "f20805a44ed96f8dc6ade7cd501c2cb49d261718e70ad683768bb59732347a0b\n";
static constexpr int64_t kTime = 1798177893;

static int g_failures = 0;

static void check(bool ok, const char* what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        g_failures++;
}

static bool refused(const std::function<void()>& fn)
{
    try
    {
        fn();
    }
    catch (const std::runtime_error&)
    {
        return true;
    }
    return false;
}

static void manifestTests()
{
    const std::string good = kBody + kSignature;
    const Manifest m = parseSignedManifest(good, kKey);
    check(m.commit == kCommit && m.time == kTime && m.version == "2.0.57", "a signed manifest is read");

    std::string changed = good;
    changed.replace(changed.find("2.0.57"), 6, "2.0.58");
    check(refused([&] { parseSignedManifest(changed, kKey); }), "a changed manifest is refused");
    check(refused([&] { parseSignedManifest(kBody, kKey); }), "an unsigned manifest is refused");
    check(refused([&] { parseSignedManifest(good + "x", kKey); }), "text after the signature is refused");
    std::string other = kKey;
    other[0] = other[0] == '0' ? '1' : '0';
    check(refused([&] { parseSignedManifest(good, other); }), "another key's signature is refused");
    check(refused([&] { parseSignedManifest("<html>Not Found</html>", kKey); }), "a web page is refused");
    check(refused([&] { parseSignedManifest("", kKey); }), "an empty file is refused");

    const std::string path = "update_tests_asset.bin";
    std::ofstream(path, std::ios::binary) << "hello updater\n";
    check(!refused([&] { requireAsset(m, "asset.bin", path); }), "the signed file is accepted");
    check(refused([&] { requireAsset(m, "other.bin", path); }), "a file that isn't listed is refused");
    std::ofstream(path, std::ios::binary) << "hello updater!\n";
    check(refused([&] { requireAsset(m, "asset.bin", path); }), "a changed file is refused");
    std::remove(path.c_str());
    check(refused([&] { requireAsset(m, "asset.bin", path); }), "a missing file is refused");
}

static State inPhase(Phase phase, const std::string& commit = "")
{
    State s;
    s.st.phase = phase;
    s.st.commit = commit;
    return s;
}

static void policyTests()
{
    const Build self{ std::string(40, '1'), 1000 };
    Manifest newer, older, newest;
    newer.commit = std::string(40, '2');
    newer.time = 2000;
    newer.version = "2.0.2";
    older.commit = std::string(40, '0');
    older.time = 500;
    newest = newer;
    newest.commit = std::string(40, '3');
    newest.time = 3000;
    Manifest same = newer;
    same.commit = self.commit;

    State s = afterCheck(inPhase(Phase::Checking), Trigger::Asked, newer, self);
    check(s.st.phase == Phase::Available && s.st.version == "2.0.2" && s.manifest.commit == newer.commit,
        "a newer build is offered");
    check(afterCheck(inPhase(Phase::Checking), Trigger::Asked, older, self).st.phase == Phase::UpToDate,
        "an older build is not offered");
    check(afterCheck(inPhase(Phase::Checking), Trigger::Asked, same, self).st.phase == Phase::UpToDate,
        "this build is not offered to itself");
    check(afterCheck(s, Trigger::Scheduled, newest, self).st.commit == newest.commit,
        "a build found later replaces the offer");
    check(afterCheck(s, Trigger::Scheduled, older, self).st.phase == Phase::UpToDate,
        "an offer that was withdrawn goes away");

    for (const Phase busy : { Phase::Downloading, Phase::Installing, Phase::Restarting, Phase::Checking })
        check(!mayCheck(busy) && !mayAsk(busy)
                && afterCheck(inPhase(busy, newer.commit), Trigger::Scheduled, newest, self).st.phase == busy,
            "a scheduled check leaves an update under way alone");

    State failed = inPhase(Phase::Failed, newer.commit);
    failed.st.install_failed = true;
    check(afterCheck(failed, Trigger::Scheduled, newer, self).st.phase == Phase::Failed,
        "a failed install stays on show");
    check(afterCheck(failed, Trigger::Scheduled, newest, self).st.phase == Phase::Available,
        "a newer build replaces a failed install");
    check(afterCheck(failed, Trigger::Asked, newer, self).st.phase == Phase::Available,
        "trying again offers the same build");
    check(afterFailedCheck(s, Trigger::Scheduled, "offline").st.phase == Phase::Available,
        "going offline keeps the offer");
    s = afterFailedCheck(inPhase(Phase::Checking), Trigger::Asked, "offline");
    check(s.st.phase == Phase::Failed && s.st.error == "offline" && !s.st.install_failed,
        "a failed check says why");
}

static void scheduleTests()
{
    const Clocks t0{ 1000, 1.7e9 };
    const auto after = [&](double mono, double wall) { return Clocks{ t0.mono + mono, t0.wall + wall }; };
    Schedule s(t0);
    check(!s.due(after(kInterval - 1, kInterval - 1)), "no check before the interval is over");
    check(s.due(after(kInterval, kInterval)), "a check once it is");
    check(s.wait(t0) == kTick, "the clocks are looked at every minute");

    // Asleep for an hour with the monotonic clock stopped.
    s.look(after(60, 60));
    s.look(after(61, 3700));
    check(!s.due(after(62, 3701)), "after a wake the network gets time to return");
    check(s.due(after(61 + kWakeSettle, 3700 + kWakeSettle)), "then a check follows");
    s.checked(after(90, 3730));
    s.look(after(91, 3731));
    s.look(after(92, 3731 + 240)); // a short nap
    check(!s.due(after(92 + kWakeSettle, 3731 + 240 + kWakeSettle)), "naps don't cause check after check");

    Schedule back(t0);
    check(back.due(after(kInterval, -5000)), "a clock set back doesn't stop the checks");
}

static void textTests()
{
    check(powershellQuote("C:\\it's\\\xE2\x80\x99") == "'C:\\it''s\\\xE2\x80\x99\xE2\x80\x99'",
        "quotes in a path are escaped");
    check(powershellEncode("Hi\xC3\xA9") == "SABpAOkA", "the script is encoded as UTF-16LE");
    check(curlFailure(22, "curl: (22) The requested URL returned error: 404") == "GitHub answered with HTTP error 404",
        "an HTTP error is named");
    check(curlFailure(28, "curl: (28) Operation too slow.").find("curl") == std::string::npos,
        "a dead connection is described in words");
    const std::string script
        = windowsHandoverScript({ 42, "C:\\u\\setup.exe", "C:\\a\\labrador.exe", "C:\\s", "C:\\my t", "C:\\r" });
    check(script.find("/Updating=42 \"/TriedOut=C:\\my t\"'") != std::string::npos,
        "Windows' installer knows which app to wait for");
    check(script.find("Get-Process -Id 42") < script.find("Start-Process -FilePath $app"),
        "the app is not opened twice");
}

int main()
{
    manifestTests();
    policyTests();
    scheduleTests();
    textTests();
    printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
