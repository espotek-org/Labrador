#include "autoqa/HwTests.h"

#include "autoqa/Environment.h"
#include "autoqa/Plot.h"
#include "autoqa/Tolerances.h"
#include "instruments/NetworkAnalyser.hpp"
#include "platform/paths.h"
#include "state/Board.h"

#include "DeviceSession.h"
#include "JsonWriter.h"
#include "SampleCsv.h"
#include "Signal.h"
#include "SignalStats.h"
#include "StreamCheck.h"
#include "WaveFit.h"

#include "librador.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>

namespace autoqa
{
namespace
{
using Wave = SignalSpec::Wave;

constexpr double SETTLE_S = 0.5;          // after configuring the generators and scope
constexpr size_t CSV_KEEP_ROWS = 5000;    // rows saved per CSV artifact
constexpr double NETWORK_SWEEP_TIMEOUT_S = 30; // two points take about a second and a half
constexpr double NETWORK_FIT_S = 0.02;         // of samples after a sweep, and four periods more
// A soak judges the running stream one window at a time. A level asks for a number of clean
// windows; a window that is not clean is an interruption.
constexpr double SOAK_WINDOW_S = 60;
constexpr int SOAK_WINDOWS = 1;
constexpr int THOROUGH_SOAK_WINDOWS = 5; // a run at the thorough level
// Real hardware polls the board on the USB controller's own schedule, so a soak there allows
// no interruption. A hypervisor services a passed-through device in software and now and
// then leaves it unserviced for 0.1 to 0.9 s (on the QA tester about once in three or four
// minutes of streaming, FINDINGS.md), which costs an isochronous stream its frames however
// good the app is. In a virtual machine a soak therefore allows this many interrupted
// windows before it has its clean ones; each is recorded. A stream that keeps losing frames
// never has a clean window and fails as before.
constexpr int SOAK_INTERRUPTIONS_ALLOWED_VM = 7;
// A window that lost more than this share of its frames is a broken link, not an
// interruption, and ends the soak at once.
constexpr double SOAK_BROKEN_LOSS = 0.05;
// After an interrupted window the stream gets this long to realign before the next window.
constexpr double SOAK_RECOVERY_S = 1.0;
// How many times in a row hw.transport.<t>.restarts_831hz opens a transport. iso6 used to
// start with its endpoints out of step on five starts in eight (FINDINGS.md of the QA
// server), which a suite that opens each transport once or twice can pass by luck.
constexpr int TRANSPORT_RESTARTS = 8;
// The hardware sessions pass librador's debug messages to the log (the iso6 realignment
// among them, without which a misaligned stream on a test machine fails invisibly).
constexpr bool LIBRADOR_DEBUG_LOG = true;
constexpr double MAX_SHAPE_FREQUENCY_HZ = 20000; // above: under 19 samples a period
// The noise floor tests capture this long and judge the median of slices this long.
constexpr double NOISE_WINDOW_S = 0.5;
constexpr double NOISE_SLICE_S = 0.005;
// Below this a lost 1 ms frame moves a waveform by under a tenth of a period whatever the
// frequency, so the sweep's lowest points cannot show one.
constexpr double SWEEP_SHOWS_LOST_FRAMES_FROM_HZ = 100;
// The gain tests capture this long and judge each input on its longest stretch
// of undisturbed periods, which must be at least GAIN_MIN_STRETCH_S.
constexpr double GAIN_WINDOW_S = 0.25;
constexpr double GAIN_MIN_STRETCH_S = 0.04;
// How much of the app's own stream a replug test judges at a time.
constexpr double LIVE_WINDOW_S = 0.25;
const Wave WAVES[] = {Wave::Sine, Wave::Square, Wave::Triangle, Wave::Sawtooth};
// The waveform tests run at 2237 Hz and again at exactly 831 Hz (owner's requirement, a hard
// constraint: every waveform test has an 831 Hz version). At the default rate tier the scope
// streams 375 kS/s in 1 ms USB frames of 375 samples, and a frequency whose period divides that frame evenly (500 Hz,
// 1 kHz, 2 kHz) repeats exactly every frame, so a frame that librador back-fills with the
// previous one, or an endpoint a frame out of step, reads exactly like a clean capture. Both
// frequencies here are incommensurate with the frame: 2237 Hz is prime and 167.635 samples a
// period, and 831 Hz is 451.26 samples a period, so a dropped, repeated or shifted frame shows
// up as a kink, a step, a wrong pulse width or a wrong cycle count. Two are kept because they
// sit on either side of the frame length (several periods a frame against more than a frame a
// period) and the 831 Hz battery is a hard constraint of its own.
constexpr double BASE_HZ = 2237;
constexpr double ODD_HZ = 831.0;
// The hw.pause tests read the scope the way a layout does once a display frame
// (src/ui/android/plot_ui.cpp): librador_update_view with an axis of VIEW_WINDOW_S that
// ends at the trigger, then each input as VIEW_SAMPLES points, CH1 before CH2, once the
// stream has moved on by a frame's worth of samples. A pause has to hold through
// PAUSE_FRAMES of those. The hw.view_trigger tests read it the same way on other axes.
constexpr double VIEW_WINDOW_S = 0.5;
constexpr int VIEW_SAMPLES = 512;
constexpr int VIEW_FRAME_SAMPLES = 6250; // 1/60 s at 375 kS/s
constexpr int PAUSE_FRAMES = 30;
constexpr double VIEW_TRIGGER_V = 1.5;
constexpr double VIEW_RECORD_S = 2.5; // what the longest axis and its search go back over
constexpr int VIEW_TRIGGER_FRAMES = 30;
constexpr int VIEW_STEADY_FRAMES = 180; // 3 s
constexpr double VIEW_SMALL_VPP = 0.5;
// How long the stream may take to deliver a frame's samples before a hw.pause test gives
// up: far longer than the 0.1 to 0.9 s a hypervisor now and then leaves the board unserviced.
constexpr double VIEW_FRAME_TIMEOUT_S = 5;
// CH1 as a scope input with CH2 as a logic input, which ScopeMode does not offer.
constexpr int DEVICE_MODE_SCOPE_LOGIC = 1;

// Whole periods [begin, end) of a sine capture whose residual from the window's
// fit stays near the typical period's, and how many periods did not.
struct Stretch
{
    size_t begin = 0;
    size_t end = 0;
    int disturbed = 0;
};

// Residual sum of squares of y against the best a*sin + b*cos + c at frequency f.
double sineSse(const std::vector<double>& y, double rate, double f)
{
    double ss = 0, cc = 0, sc = 0, s1 = 0, c1 = 0, ys = 0, yc = 0, y1 = 0, yy = 0;
    // sin and cos of w*i by rotating a phasor, renormalised now and then; calling sin and cos
    // per sample made a gain test take half a minute in a busy Windows VM.
    const double w = 2 * M_PI * f / rate;
    const double cw = std::cos(w), sw = std::sin(w);
    double s = 0, c = 1;
    for (size_t i = 0; i < y.size(); i++)
    {
        if (i % 4096 == 0)
        {
            s = std::sin(w * static_cast<double>(i));
            c = std::cos(w * static_cast<double>(i));
        }
        ss += s * s;
        cc += c * c;
        sc += s * c;
        s1 += s;
        c1 += c;
        ys += y[i] * s;
        yc += y[i] * c;
        y1 += y[i];
        yy += y[i] * y[i];
        const double next_s = s * cw + c * sw;
        c = c * cw - s * sw;
        s = next_s;
    }
    const double n = static_cast<double>(y.size());
    // Solve [ss sc s1; sc cc c1; s1 c1 n] [a b k] = [ys yc y1] by Cramer's rule.
    const double det = ss * (cc * n - c1 * c1) - sc * (sc * n - c1 * s1) + s1 * (sc * c1 - cc * s1);
    if (!(std::fabs(det) > 0))
        throw std::runtime_error("sineSse: singular fit (too few samples for the frequency)");
    const double a = (ys * (cc * n - c1 * c1) - sc * (yc * n - c1 * y1) + s1 * (yc * c1 - cc * y1)) / det;
    const double b = (ss * (yc * n - y1 * c1) - ys * (sc * n - c1 * s1) + s1 * (sc * y1 - yc * s1)) / det;
    const double k = (ss * (cc * y1 - c1 * yc) - sc * (sc * y1 - c1 * ys) + s1 * (sc * yc - cc * ys)) / det;
    return yy - (a * ys + b * yc + k * y1);
}

// The least-squares frequency of a sine near f0: a grid over +/-2% in 0.05% steps (the fit's
// main lobe is about 1/T wide, 0.45% for a 0.1 s stretch at 2237 Hz), then two finer grids
// around the best point, to 0.000125%.
double sineFrequency(const std::vector<double>& y, double rate, double f0)
{
    double best_f = f0;
    double span = 0.02, step = 0.0005;
    for (int pass = 0; pass < 3; pass++)
    {
        const double centre = best_f;
        double best = std::numeric_limits<double>::infinity();
        for (double r = -span; r <= span + step / 2; r += step)
        {
            const double f = centre * (1 + r);
            const double sse = sineSse(y, rate, f);
            if (sse < best)
            {
                best = sse;
                best_f = f;
            }
        }
        span = step * 2;
        step /= 20;
    }
    return best_f;
}

// The longest run of periods whose fit residual stays near the typical period's: a
// period is disturbed when its residual RMS, or its largest residual, is over three
// times the median period's plus one LSB (the LSB so that the near-perfect periods of a
// quiet input don't make ordinary noise look like a disturbance). The largest residual
// catches a lone spike, which barely moves a period's RMS: one such sample at the
// bottom of gain 64's range failed hw.gain.x64's "minimum inside the range".
Stretch steadyStretch(const std::vector<double>& y, double rate, double frequency_hz, double lsb)
{
    const WaveFit fit = fitWave(Wave::Sine, frequency_hz, tol::FREQUENCY, y, rate, 0);
    const double per_period = rate / fit.frequency_hz;
    const int periods = static_cast<int>(static_cast<double>(y.size()) / per_period);
    if (periods < 3)
        throw std::logic_error("steadyStretch: fewer than 3 periods in the window");
    std::vector<size_t> edge(periods + 1);
    for (int k = 0; k <= periods; k++)
        edge[k] = static_cast<size_t>(std::llround(k * per_period));
    std::vector<double> rms(periods), peak(periods);
    for (int k = 0; k < periods; k++)
    {
        double squares = 0, largest = 0;
        for (size_t i = edge[k]; i < edge[k + 1]; i++)
        {
            const double r = y[i] - fit.at(Wave::Sine, static_cast<double>(i) / rate);
            squares += r * r;
            largest = std::max(largest, std::fabs(r));
        }
        rms[k] = std::sqrt(squares / static_cast<double>(edge[k + 1] - edge[k]));
        peak[k] = largest;
    }
    const auto median = [periods](std::vector<double> v) {
        std::nth_element(v.begin(), v.begin() + periods / 2, v.end());
        return v[periods / 2];
    };
    const double rms_limit = 3 * median(rms) + lsb;
    const double peak_limit = 3 * median(peak) + lsb;
    Stretch best;
    int run_start = 0;
    for (int k = 0; k <= periods; k++)
    {
        if (k < periods && rms[k] <= rms_limit && peak[k] <= peak_limit)
            continue;
        if (k < periods)
            best.disturbed++;
        if (edge[k] - edge[run_start] > best.end - best.begin)
        {
            best.begin = edge[run_start];
            best.end = edge[k];
        }
        run_start = k + 1;
    }
    return best;
}
const char* TRANSPORTS[] = {"bulk", "iso1", "iso6"};

double shapeLimit(Wave w)
{
    switch (w)
    {
    case Wave::Sine: return tol::SHAPE_SINE;
    case Wave::Triangle: return tol::SHAPE_TRIANGLE;
    case Wave::Sawtooth: return tol::SHAPE_SAWTOOTH;
    case Wave::Square: return tol::SHAPE_SQUARE;
    default: throw std::logic_error("no shape limit");
    }
}

std::string num(double v)
{
    char text[32];
    std::snprintf(text, sizeof text, "%g", v);
    return text;
}

// A number for a test id: "0.5" becomes "0_5".
std::string idNum(double v)
{
    std::string s = num(v);
    std::replace(s.begin(), s.end(), '.', '_');
    return s;
}

// Lowest PSU setting that lets the generators reach both peaks.
double psuFor(const SignalSpec& a, const SignalSpec& b)
{
    const double peak = std::max(a.peakV(), b.peakV());
    return std::max(PSU_MIN_V, std::ceil((peak + SIGGEN_PSU_HEADROOM_V) * 2) / 2);
}

UsbTransport parseTransport(const std::string& name)
{
    if (name == "bulk")
        return UsbTransport::Bulk;
    if (name == "iso1")
        return UsbTransport::Iso1;
    if (name == "iso6")
        return UsbTransport::Iso6;
    throw std::logic_error("unknown transport " + name);
}

std::string version(unsigned v, unsigned variant)
{
    char text[40];
    std::snprintf(text, sizeof text, "0x%04x variant %u", v, variant);
    return text;
}

// The connected board's firmware as version() writes it, or the librador
// error that kept it unread (which then fails any comparison with a version).
std::string boardFirmware()
{
    uint16_t v = 0;
    uint8_t variant = 0;
    const int error = librador_get_device_firmware(&v, &variant);
    if (error)
        return "unreadable (librador error " + std::to_string(error) + ")";
    return version(v, variant);
}

struct Capture
{
    SignalSpec spec[2];
    SignalOutput out[2];
    double psu_v = 0;
    double gain = 4;
    SampleWindow window;
    ChannelStats stats[2];

    const std::vector<double>& samples(int ch) const { return ch == 1 ? window.ch1 : window.ch2; }
};

// What the hw.supply tests do with the supply while they watch it.
enum class SupplyUse
{
    Steady,   // the app holds 8 V
    Repeated, // the board is asked for the 8 V it already has, ten times a second
    Slider,   // the app's supply slider goes from 8 V to 9 V and back
    Highest   // the app holds 12 V, the most there is, with both generators near their highest
};

class Suite;
using TestFn = std::function<void(Suite&, TestContext&)>;
struct HwTest
{
    TestSpec spec;
    TestFn fn;
};

// How many clean windows each transport soak needs at a level: thorough runs the long soak.
int soakWindows(Level level)
{
    return level == Level::Thorough ? THOROUGH_SOAK_WINDOWS : SOAK_WINDOWS;
}

// What a lost 1 ms USB frame does to a waveform of this frequency: the fraction of a period
// by which everything after it is out of place (0 to 1). Near 0 or 1 the lost frame is
// invisible, which is how 1 kHz and 2 kHz signals passed with half their frames missing.
// The frequency to give is the one the generator really makes: a request for 997 Hz is
// realised as 997.34 Hz, a period of exactly 376 samples, and hides a lost frame as well as
// 1 kHz does.
double lostFrameShift(double realised_hz)
{
    const double periods_per_frame = realised_hz / 1000.0;
    return periods_per_frame - std::floor(periods_per_frame);
}

// One Suite serves a whole run (every iteration, both the hardware phase and the firmware
// round trip), so what hw.board.present learnt about the board reaches the round trip.
class Suite
{
  public:
    Suite(Runner& runner, std::string out_dir, Level level, std::function<void(const std::string&)> status)
        : m_runner(runner), m_out(std::move(out_dir)), m_status(std::move(status)),
          m_soak_windows(soakWindows(level)), m_machine(detectMachine()), m_tests(catalogue(level))
    {
    }

    static std::vector<HwTest> catalogue(Level level);
    static void declareConditions(Runner& runner);
    // Back to the state the first iteration started from: no device session (a transport
    // test leaves one on its own transport behind) and nothing known about the board.
    void startIteration();
    // Runs these planned tests in order, on the calling thread.
    void run(const std::vector<PlannedTest>& planned);
    void judgeLive(TestContext& ctx, const std::string& when, const LiveSignals& live);
    void judgeLivePeak(TestContext& ctx, const std::string& when, double gain);

  private:
    // --- helpers ---------------------------------------------------------
    // The session the test in hand streams on, opened on the default rate tier
    // (750) when there is none.  A test on another tier opens its own and
    // closes it when it ends (tierModes), so the next test to ask gets tier
    // 750 back.
    DeviceSession& session()
    {
        if (!m_session)
            m_session = std::make_unique<DeviceSession>(LIBRADOR_DEBUG_LOG, UsbTransport::Auto, ScopeRateTier::T750);
        return *m_session;
    }

    std::string machineText() const
    {
        if (!m_machine.virtual_machine)
            return "real hardware";
        return m_machine.hypervisor.empty() ? "virtual machine" : "virtual machine (" + m_machine.hypervisor + ")";
    }

    // librador's triggered capture. A capture that lost or corrupted USB frames is judged as
    // it is: those tests judge where the trigger landed, and a spoilt stream must fail the
    // test that saw it rather than be taken again.
    int captureAroundTrigger(TestContext& ctx, const std::string& name, const librador_capture_request& req,
                             librador_capture_result& res)
    {
        (void)ctx;
        (void)name;
        res = librador_capture_result();
        return librador_capture_around_trigger(&req, &res);
    }

    // Fails a test whose triggered capture returned `rc`. When no trigger came in time (-5)
    // it first records what the trigger input carried straight afterwards, because the two
    // causes look the same from outside: the generator's signal was not there, or it was and
    // the capture missed it.
    [[noreturn]] void failCapture(TestContext& ctx, const std::string& name, int rc, int ch)
    {
        std::string seen;
        if (rc == -5)
        {
            const SampleWindow w = session().acquire(0.02);
            const std::vector<double>& y = ch == 1 ? w.ch1 : w.ch2;
            const ChannelStats st = analyseChannel(y, w.sample_rate_hz, scopeLsbVolts(4));
            const std::string csv = ctx.path("captures", name + "_after_timeout.csv");
            {
                std::ofstream out(ctx.absolute(csv), std::ios::binary | std::ios::trunc);
                writeSamplesCsv(out, w.ch1, w.ch2, w.sample_rate_hz, 0);
            }
            ctx.artifact(csv, "csv", name + ": both inputs for 20 ms straight after the capture timed out");
            seen = "; straight afterwards CH" + std::to_string(ch) + " read " + num(st.min_v) + " to " + num(st.max_v) +
                   " V" + (st.periodic ? " at " + num(st.frequency_hz) + " Hz" : ", with no periodic signal");
        }
        ctx.fail(name + ": librador_capture_around_trigger returned " + std::to_string(rc) + seen);
    }

    Capture measure(TestContext& ctx, const std::string& name, const SignalSpec& sg1,
                    const SignalSpec& sg2, double gain = 4, ScopeMode mode = ScopeMode::Ch1Ch2,
                    double seconds = 0.05)
    {
        Capture c;
        c.spec[0] = sg1;
        c.spec[1] = sg2;
        c.gain = gain;
        c.psu_v = psuFor(sg1, sg2);
        DeviceSession& s = session();
        applyPsu(c.psu_v);
        c.out[0] = applySignal(1, sg1);
        c.out[1] = applySignal(2, sg2);
        s.configureScope(mode, gain, SETTLE_S);
        capture(ctx, name, c, seconds);
        return c;
    }

    // Takes the capture `c` describes from the session librador has now.
    void capture(TestContext& ctx, const std::string& name, Capture& c, double seconds)
    {
        c.window = DeviceSession::acquire(seconds);
        const double lsb = scopeLsbVolts(c.gain);
        c.stats[0] = analyseChannel(c.window.ch1, c.window.sample_rate_hz, lsb);
        if (!c.window.ch2.empty())
            c.stats[1] = analyseChannel(c.window.ch2, c.window.sample_rate_hz, lsb);

        const std::string csv = ctx.path("captures", name + ".csv");
        {
            const size_t n = std::min(CSV_KEEP_ROWS, c.window.ch1.size());
            const std::vector<double> ch1(c.window.ch1.begin(), c.window.ch1.begin() + n);
            const std::vector<double> ch2 = c.window.ch2.empty()
                ? std::vector<double>()
                : std::vector<double>(c.window.ch2.begin(), c.window.ch2.begin() + n);
            std::ofstream out(ctx.absolute(csv), std::ios::binary | std::ios::trunc);
            writeSamplesCsv(out, ch1, ch2, c.window.sample_rate_hz, 0);
        }
        ctx.artifact(csv, "csv", name + ": first " + std::to_string(CSV_KEEP_ROWS) + " samples (SG1 " +
                                     c.spec[0].text() + ", SG2 " + c.spec[1].text() + ", gain " + num(c.gain) + ")");
        // Every capture fails on a lost or corrupt frame, whatever else it checks: librador
        // fills a lost frame with a repeat, so the window no longer holds what the inputs saw.
        // A check that only looks at a swing or a level can still pass on such a window (the
        // wiring test did, with 28 of 64 frames lost).
        const FrameStats& f = c.window.frames;
        ctx.measure(name + ": USB frames lost or corrupt in the window (of " +
                        std::to_string(f.ok + f.dropped + f.bad_checksum) + ")",
                    "", static_cast<double>(f.dropped + f.bad_checksum), 0, std::nullopt, 0);
    }

    void checkDacLevels(TestContext& ctx, const std::string& label, const SignalSpec& spec,
                        const SignalOutput& out)
    {
        const double step = tol::dacStepV(spec.peakV());
        ctx.measure(label + " DAC low level", "V", out.v_min, spec.base_v,
                    spec.base_v - 1.5 * step, spec.base_v + 1.5 * step);
        if (spec.isPeriodic())
            ctx.measure(label + " DAC high level", "V", out.v_max, spec.peakV(),
                        spec.peakV() - 1.5 * step, spec.peakV() + 1.5 * step);
    }

    void checkFrequency(TestContext& ctx, const std::string& label, const SignalSpec& spec,
                        const SignalOutput& out, const ChannelStats& stats)
    {
        const double req = spec.frequency_hz, real = out.frequency_hz;
        ctx.measure(label + " realised frequency", "Hz", real, req, req * (1 - tol::REALISED_FREQUENCY),
                    req * (1 + tol::REALISED_FREQUENCY));
        ctx.measure(label + " frequency", "Hz", stats.periodic ? stats.frequency_hz : NAN, real,
                    real * (1 - tol::FREQUENCY), real * (1 + tol::FREQUENCY));
    }

    // How far a lost USB frame would move generator `ch`'s waveform. The waveform tests are
    // there to show lost frames among other things, so for them (judged) the shift must be
    // well clear of a whole period; the lowest sweep points cannot avoid a small one.
    void checkLostFrameShift(TestContext& ctx, int ch, const SignalOutput& out, bool judged)
    {
        const double shift = lostFrameShift(out.frequency_hz);
        const std::string name = "SG" + std::to_string(ch) + " shift a lost 1 ms USB frame would cause";
        if (judged)
            ctx.measure(name + " (near 0 or 1 would hide it)", "period", shift, std::nullopt,
                        tol::LOST_FRAME_SHIFT_MIN, 1 - tol::LOST_FRAME_SHIFT_MIN);
        else
            ctx.measure(name + " (not judged: under one tenth of a period at this frequency)", "period", shift);
    }

    // Frequency, fitted levels and (unless check_shape is false) shape of
    // generator `ch` as seen on input `ch`, plus a plot. `shows_lost_frames` is false only
    // for the sweep's low points (checkLostFrameShift).
    // How badly another wave shape fits the samples, for the comparison with the expected one.
    // fitWave throws when no upright wave of that shape fits at all, which for this comparison
    // is an answer, the worst one: that shape is not what the input carries.
    static double residualOrNoFit(Wave w, double frequency_hz, const std::vector<double>& y, double rate)
    {
        try
        {
            return fitWave(w, frequency_hz, tol::FREQUENCY, y, rate, 0).residual_fraction;
        }
        catch (const std::runtime_error&)
        {
            return INFINITY;
        }
    }

    void checkWave(TestContext& ctx, const std::string& label, const Capture& c, int ch,
                   const std::string& title, bool check_shape = true, bool shows_lost_frames = true)
    {
        const SignalSpec& spec = c.spec[ch - 1];
        const SignalOutput& out = c.out[ch - 1];
        checkLostFrameShift(ctx, ch, out, shows_lost_frames);
        checkFrequency(ctx, label, spec, out, c.stats[ch - 1]);
        const std::vector<double>& y = c.samples(ch);
        const double rate = c.window.sample_rate_hz;
        // An input that shows no waveform at all is said to be flat, with its level, and nothing
        // is fitted to it. (A fresh bulk session once started with CH2 at the top of its range
        // for a whole window while CH1 was right; the fits turned that into the error "no
        // upright square fits the samples".)
        const ChannelStats& stats = c.stats[ch - 1];
        const double swing = out.v_max - out.v_min;
        ctx.measure(label + " swing", "Vpp", stats.vpp, swing, 0.1 * swing);
        if (stats.vpp < 0.1 * swing)
        {
            char flat[240];
            std::snprintf(flat, sizeof flat,
                          "%s is flat at %.3f V where SG%d should drive %s between %.3f and %.3f V: the "
                          "generator's output is not running, or the input is stuck",
                          label.c_str(), stats.mean_v, ch, waveName(spec.wave), out.v_min, out.v_max);
            ctx.note(flat);
            return;
        }
        const WaveFit fit = fitWave(spec.wave, out.frequency_hz, tol::FREQUENCY, y, rate, 0);
        const double lo_tol = tol::level(out.v_min, c.gain), hi_tol = tol::level(out.v_max, c.gain);
        ctx.measure(label + " low level", "V", fit.low_v, out.v_min, out.v_min - lo_tol, out.v_min + lo_tol);
        ctx.measure(label + " high level", "V", fit.high_v, out.v_max, out.v_max - hi_tol, out.v_max + hi_tol);
        if (check_shape)
        {
            // The limit is the shape's own allowance plus the noise an input is allowed
            // (tol::NOISE_RMS_V), as a fraction of this signal's swing: see tol::shapeResidual.
            ctx.measure(label + " shape residual", "fraction", fit.residual_fraction, std::nullopt,
                        std::nullopt, tol::shapeResidual(shapeLimit(spec.wave), swing));
            double nearest = INFINITY;
            const char* nearest_name = "";
            for (const Wave w : WAVES)
            {
                if (w == spec.wave)
                    continue;
                const double r = residualOrNoFit(w, out.frequency_hz, y, rate);
                if (r < nearest)
                {
                    nearest = r;
                    nearest_name = waveName(w);
                }
            }
            ctx.measure(label + " next-best shape (" + nearest_name + ") residual / " +
                            waveName(spec.wave) + " residual",
                        "ratio", nearest / fit.residual_fraction, std::nullopt, 1.0);
        }
        else
            ctx.measure(label + " shape residual (not judged: too few samples per period)", "fraction",
                        fit.residual_fraction);
        if (spec.wave == Wave::Square)
            ctx.measure(label + " duty cycle", "fraction",
                        c.stats[ch - 1].periodic ? c.stats[ch - 1].duty : NAN, 0.5,
                        0.5 - tol::SQUARE_DUTY, 0.5 + tol::SQUARE_DUTY);
        plotWave(ctx, label, c, ch, fit, title);
    }

    void plotWave(TestContext& ctx, const std::string& label, const Capture& c, int ch,
                  const WaveFit& fit, const std::string& title)
    {
        const SignalSpec& spec = c.spec[ch - 1];
        const SignalOutput& out = c.out[ch - 1];
        const double rate = c.window.sample_rate_hz;
        const double span = 5.0 / out.frequency_hz;
        const size_t n = std::min(c.samples(ch).size(), static_cast<size_t>(span * rate) + 1);
        const bool ms = span > 2e-3;
        const double scale = ms ? 1e3 : 1e6;
        Plot::Series measured, other, fitted, expected;
        measured.label = "CH" + std::to_string(ch) + " measured";
        const int other_ch = ch == 1 ? 2 : 1;
        other.label = c.samples(other_ch).empty() ? "" : "CH" + std::to_string(other_ch);
        other.rgb = Plot::GREY;
        other.width = 1;
        fitted.label = "best fit of the expected shape";
        fitted.rgb = Plot::RED;
        fitted.width = 1;
        char exp_label[96];
        std::snprintf(exp_label, sizeof exp_label, "expected: %s %.3f-%.3f V", waveName(spec.wave),
                      out.v_min, out.v_max);
        expected.label = exp_label;
        expected.rgb = Plot::GREEN;
        expected.dashed = true;
        for (size_t i = 0; i < n; i++)
        {
            const double t = i / rate;
            measured.x.push_back(t * scale);
            measured.y.push_back(c.samples(ch)[i]);
            if (!c.samples(other_ch).empty())
            {
                other.x.push_back(t * scale);
                other.y.push_back(c.samples(other_ch)[i]);
            }
            fitted.x.push_back(t * scale);
            fitted.y.push_back(fit.at(spec.wave, t));
            expected.x.push_back(t * scale);
            expected.y.push_back(out.v_min + (out.v_max - out.v_min) *
                                                 idealShape(spec.wave, fit.frequency_hz * t + fit.phase));
        }
        Plot plot(title, ms ? "time (ms)" : "time (us)", "volts");
        if (!other.x.empty())
            plot.add(other);
        plot.add(measured);
        plot.add(fitted);
        plot.add(expected);
        std::string file = label;
        std::replace(file.begin(), file.end(), ' ', '_');
        file.erase(std::remove(file.begin(), file.end(), ':'), file.end()); // not allowed on Windows
        const std::string png = ctx.path("plots", file + ".png");
        plot.save(ctx.absolute(png));
        ctx.artifact(png, "png", label + ": captured waveform (blue), best fit (red) and expected (green dashed)");
    }

    // --- hw.view_trigger and hw.pause: the trigger every layout's plot uses, and the pause
    // of each input --------------------------------------------------------------
    // The hw.trigger tests judge librador_capture_around_trigger (labrador-cli's capture).
    // These judge what a layout draws: the trigger set with librador_set_view_trigger, which
    // librador_update_view places on the axis and, as a single shot, pauses both inputs with.

    // Both inputs running and no view trigger, whatever a test set and wherever it stopped.
    static void resetView()
    {
        const librador_view_trigger off;
        librador_set_view_trigger(&off);
        for (int ch = 1; ch <= 2; ch++)
        {
            const librador_view_transform plain;
            librador_set_view_transform(ch, &plain);
            librador_set_paused(ch, false);
        }
    }
    struct ViewGuard
    {
        ViewGuard() { resetView(); }
        ~ViewGuard() { resetView(); }
    };

    static void setViewTrigger(int ch, bool rising, double level_v, bool single_shot)
    {
        librador_view_trigger t;
        t.channel = ch;
        t.rising = rising;
        t.level_v = level_v;
        t.single_shot = single_shot;
        librador_set_view_trigger(&t);
    }
    // The hw.pause tests' trigger: rising through VIEW_TRIGGER_V on `ch`.
    static void setViewTrigger(int ch, bool single_shot) { setViewTrigger(ch, true, VIEW_TRIGGER_V, single_shot); }

    // A pause of one input alone, which the mobile layout has a box for.
    static void setPauseBox(int ch, bool paused) { librador_set_paused(ch, paused); }

    static std::string pausedText()
    {
        return std::string("CH1 ") + (librador_get_paused(1) ? "paused" : "running") + ", CH2 " +
               (librador_get_paused(2) ? "paused" : "running");
    }

    // Settles what is on the axis this frame, as a layout does before it reads the inputs.
    static librador_view updateView(TestContext& ctx, const librador_view_request& axis)
    {
        librador_view view;
        const int rc = librador_update_view(&axis, &view);
        if (rc != 0)
            ctx.fail("librador_update_view returned " + std::to_string(rc));
        return view;
    }
    // The axis of the hw.pause tests: the trigger, or the newest sample, at its right-hand end.
    static librador_view_request pauseAxis() { return {-VIEW_WINDOW_S, 0, 0, 0}; }

    // What a layout draws of one input this frame. `logic` reads CH2 as the logic input.
    std::vector<double> viewFetch(TestContext& ctx, int ch, bool logic)
    {
        std::vector<double> t, v;
        const double rate = VIEW_SAMPLES / VIEW_WINDOW_S;
        const int rc = logic ? librador_get_view_digital(ch, -VIEW_WINDOW_S, 0, rate, &t, &v)
                             : librador_get_view_analog(ch, -VIEW_WINDOW_S, 0, rate, &t, &v);
        if (rc != 0 || v.size() < static_cast<size_t>(VIEW_SAMPLES))
            ctx.fail("librador returned " + std::to_string(v.size()) + " " + (logic ? "logic" : "scope") +
                     " samples for CH" + std::to_string(ch) + " (code " + std::to_string(rc) + ")");
        return v;
    }

    // Waits until the stream has delivered a display frame's worth of new samples, then
    // settles what that frame shows.
    librador_view nextViewFrame(TestContext& ctx) { return nextViewFrame(ctx, pauseAxis()); }
    // Waits until CH1 has `seconds` of samples since its input mode was set: a trace only goes
    // back as far as that.
    void waitForRecord(TestContext& ctx, double seconds)
    {
        const uint64_t wanted = static_cast<uint64_t>(seconds * librador_get_samples_per_second());
        uint64_t have = 0;
        const double t0 = nowSeconds();
        while (librador_get_analog_sample_count(1, &have) == 0 && have < wanted)
        {
            if (nowSeconds() - t0 > seconds + VIEW_FRAME_TIMEOUT_S)
                ctx.fail("the stream delivered " + std::to_string(have) + " samples in " +
                         num(seconds + VIEW_FRAME_TIMEOUT_S) + " s");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    // The input's mean, lowest and highest over the axis, recorded under `name`.
    double traceLevels(TestContext& ctx, int ch, const librador_view_request& axis, const std::string& name)
    {
        std::vector<double> t, v;
        if (librador_get_view_analog(ch, axis.t_min, axis.t_max, librador_get_samples_per_second(), &t, &v) != 0 ||
            v.empty())
            ctx.fail("librador returned no samples for CH" + std::to_string(ch));
        double mean = 0;
        for (const double x : v)
            mean += x / static_cast<double>(v.size());
        const auto range = std::minmax_element(v.begin(), v.end());
        ctx.measure(name + ": mean", "V", mean);
        ctx.measure(name + ": lowest", "V", *range.first);
        ctx.measure(name + ": highest", "V", *range.second);
        return mean;
    }
    librador_view nextViewFrame(TestContext& ctx, const librador_view_request& axis)
    {
        uint64_t start = 0, now = 0;
        if (librador_get_analog_sample_count(1, &start) != 0)
            ctx.fail("CH1 is not streaming");
        const double t0 = nowSeconds();
        while (true)
        {
            if (librador_get_analog_sample_count(1, &now) != 0 || now < start)
                ctx.fail("the stream restarted while a pause was being checked");
            if (now - start >= static_cast<uint64_t>(VIEW_FRAME_SAMPLES))
                return updateView(ctx, axis);
            if (nowSeconds() - t0 > VIEW_FRAME_TIMEOUT_S)
                ctx.fail("the stream delivered " + std::to_string(now - start) + " samples in " +
                         num(VIEW_FRAME_TIMEOUT_S) + " s");
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    // `frames` display frames, each reading `inputs` in that order. Counts, per input, the
    // frames after which it was paused and the frames whose samples differed from the frame
    // before; `last` carries each input's samples in and out (empty: nothing to compare with).
    struct ViewFrames
    {
        int paused[2] = {0, 0};
        int changed[2] = {0, 0};
    };
    ViewFrames viewFrames(TestContext& ctx, int frames, const std::vector<int>& inputs, bool ch2_logic,
                          std::vector<double> last[2])
    {
        ViewFrames f;
        for (int i = 0; i < frames; i++)
        {
            nextViewFrame(ctx);
            for (const int ch : inputs)
            {
                std::vector<double> v = viewFetch(ctx, ch, ch == 2 && ch2_logic);
                if (!last[ch - 1].empty() && v != last[ch - 1])
                    f.changed[ch - 1]++;
                last[ch - 1] = std::move(v);
            }
            for (int ch = 1; ch <= 2; ch++)
                f.paused[ch - 1] += librador_get_paused(ch) ? 1 : 0;
        }
        return f;
    }

    // A count that must be exactly `expected`.
    static void measureCount(TestContext& ctx, const std::string& name, int value, int expected)
    {
        ctx.measure(name, "", value, expected, expected, expected);
    }

    // Both generators and the scope for a hw.pause test in the two-input mode: a sine of `hz`
    // on the trigger input and a triangle of the other test frequency on the other one, so the
    // two never keep step and an input that is running shows different samples every frame.
    void pauseSignals(TestContext& ctx, int trigger_ch, double hz)
    {
        const SignalSpec trig = SignalSpec::periodic(Wave::Sine, hz, 2, 0.5);
        const SignalSpec other = SignalSpec::periodic(Wave::Triangle, hz == BASE_HZ ? ODD_HZ : BASE_HZ, 2, 0.5);
        DeviceSession& s = session();
        applyPsu(PSU_MIN_V);
        const SignalOutput out1 = applySignal(1, trigger_ch == 1 ? trig : other);
        const SignalOutput out2 = applySignal(2, trigger_ch == 2 ? trig : other);
        s.configureScope(ScopeMode::Ch1Ch2, 4, SETTLE_S);
        waitForRecord(ctx, VIEW_RECORD_S);
        const std::string c = "trigger on CH" + std::to_string(trigger_ch) + ": ";
        ctx.measure(c + "SG1 realised frequency", "Hz", out1.frequency_hz);
        ctx.measure(c + "SG2 realised frequency", "Hz", out2.frequency_hz);
    }

    // --- tests -------------------------------------------------------------
    void boardPresent(TestContext& ctx);
    void wiring(TestContext& ctx, int ch);
    void noise(TestContext& ctx, int ch);
    void wave(TestContext& ctx, int ch, Wave w, double hz);
    void bigSine(TestContext& ctx, int ch, double hz);
    void dcLevels(TestContext& ctx);
    void supply(TestContext& ctx, SupplyUse use);
    void gain(TestContext& ctx, double g, double hz);
    void sweep(TestContext& ctx, double f);
    void network(TestContext& ctx, double f);
    void modeScope1(TestContext& ctx, double hz);
    void modeFast(TestContext& ctx, double hz);
    void skipIfHubTooSlow(TestContext& ctx, ScopeRateTier tier);
    void tierModes(TestContext& ctx, ScopeRateTier tier);
    void tierSoak(TestContext& ctx, ScopeRateTier tier);
    void isolation(TestContext& ctx, int src, Wave w);
    void trigger(TestContext& ctx, int ch, bool rising, double level, Wave w, double hz);
    void triggerPlacement(TestContext& ctx, double hz);
    void triggerTimeout(TestContext& ctx);
    void triggerDc(TestContext& ctx);
    void pauseSingleShot(TestContext& ctx, double hz);
    void pauseBesideTrigger(TestContext& ctx, double hz);
    void viewTriggerPlacement(TestContext& ctx, double hz);
    void viewTriggerSmallWave(TestContext& ctx, double hz);
    void viewTriggerRecord(TestContext& ctx, double hz);
    void viewTriggerSteady(TestContext& ctx);
    void pauseScopeLogic(TestContext& ctx, double hz);
    void transportMeasure(TestContext& ctx, const std::string& t, double hz, bool gates_soak);
    void transportRestarts(TestContext& ctx, const std::string& t);
    void transportQuiet(TestContext& ctx, const std::string& t);
    void transportSoak(TestContext& ctx, const std::string& t);
    void soak(TestContext& ctx, const std::string& name);
    bool soakWindowClean(const StreamCheckResult& r, const SignalOutput out[2]);
    void recordSoakWindow(TestContext& ctx, const StreamCheckResult& r, const SignalOutput out[2]);
    void firmwareRoundTrip(TestContext& ctx);
    void ensureBundledFirmware(TestContext& ctx);

    Runner& m_runner;
    std::string m_out;
    std::function<void(const std::string&)> m_status;
    int m_soak_windows;
    Machine m_machine;
    std::vector<HwTest> m_tests;
    std::unique_ptr<DeviceSession> m_session;
    bool m_calibration_stored = false;
    // What hw.wiring found wrong with the loopback on a capture it could trust; empty while the
    // loopback is right, or unknown. The hw.transport tests don't wait for hw.wiring's verdict
    // (it is made over the default transport, which may be the broken one), but they stop on this.
    std::string m_wiring_fault;
};

// ---------------------------------------------------------------------------
void Suite::boardPresent(TestContext& ctx)
{
    try
    {
        session();
    }
    catch (const std::runtime_error& e)
    {
        ctx.fail(std::string("no usable board: ") + e.what() +
                 " (the hardware tests need a board with SG1 wired to CH1 and SG2 to CH2)");
    }
    const DeviceSession& s = *m_session;
    ctx.measureText("firmware", boardFirmware(),
                    version(EXPECTED_FIRMWARE_VERSION, DEFINED_EXPECTED_VARIANT));
    ctx.measureText("default USB transport", transportName(s.activeTransport()));
    m_calibration_stored = s.calibration().stored;
    ctx.measureText("calibration stored on the board", m_calibration_stored ? "yes" : "no");
    ctx.measureText("machine (a virtual machine's soaks may be interrupted, real hardware's may not)", machineText());
    m_runner.setCondition("board", true);
}

void Suite::wiring(TestContext& ctx, int ch)
{
    const int other = ch == 1 ? 2 : 1;
    const SignalSpec sine = SignalSpec::periodic(Wave::Sine, BASE_HZ, 2, 0.5);
    const Capture c = ch == 1 ? measure(ctx, "sg1_only", sine, SignalSpec::off())
                              : measure(ctx, "sg2_only", SignalSpec::off(), sine);
    const ChannelStats& driven = c.stats[ch - 1];
    const ChannelStats& idle = c.stats[other - 1];
    ctx.measure("CH" + std::to_string(ch) + " swing", "Vpp", driven.vpp, 2.0, 1.0);
    ctx.measure("CH" + std::to_string(other) + " AC RMS (should stay at the noise floor)", "V",
                idle.rms_ac_v, std::nullopt, std::nullopt, 0.1);
    const std::string cond = "sg" + std::to_string(ch) + "_ch" + std::to_string(ch);
    // A window that lost frames can't say where the wires go: lost
    // frames are filled with repeats, and iso6 endpoints out of step put one input's samples
    // on the other. (A Windows 7 VM whose iso6 stream lost most of its frames was reported
    // as "the loopback wires look swapped".) That is a fault of the stream. The tests that
    // need the loopback over this transport can't run, and the hw.transport tests, which
    // each open their own transport, show which transports work.
    const FrameStats& f = c.window.frames;
    const unsigned long long lost = f.dropped + f.bad_checksum;
    if (lost && (driven.vpp < 1.0 || idle.rms_ac_v > 0.1))
    {
        const std::string reason =
            "the SG" + std::to_string(ch) + "->CH" + std::to_string(ch) + " loopback could not be checked: " +
            std::to_string(lost) + " of " + std::to_string(f.ok + lost) +
            " USB frames were lost or corrupt in the window, over the default transport (" +
            transportName(session().activeTransport()) +
            "); the hw.transport tests show which transports work";
        m_runner.setCondition(cond, false, reason);
        ctx.fail(reason);
    }
    if (driven.vpp < 1.0)
    {
        char reason[200];
        if (idle.vpp >= 1.0)
            std::snprintf(reason, sizeof reason,
                          "SG%d's sine appears on CH%d instead of CH%d: the loopback wires look swapped",
                          ch, other, ch);
        else
            std::snprintf(reason, sizeof reason,
                          "CH%d reads the noise floor (Vpp %.3f V) while SG%d drives 2 Vpp: the "
                          "SG%d->CH%d loopback is not wired",
                          ch, driven.vpp, ch, ch, ch);
        m_wiring_fault = std::string("needs the SG->CH loopback: ") + reason;
        m_runner.setCondition(cond, false, m_wiring_fault);
        ctx.fail(reason);
    }
    if (idle.rms_ac_v > 0.1)
    {
        const std::string reason = "SG" + std::to_string(ch) + " also appears on CH" +
                                   std::to_string(other) + ": the inputs look shorted together";
        m_wiring_fault = reason;
        m_runner.setCondition(cond, false, reason);
        ctx.fail(reason);
    }
    m_runner.setCondition(cond, true);
    ctx.note("measured wiring: SG" + std::to_string(ch) + " -> CH" + std::to_string(ch));
}

void Suite::noise(TestContext& ctx, int ch)
{
    const Capture c = measure(ctx, "parked", SignalSpec::off(), SignalSpec::off(), 4,
                              ScopeMode::Ch1Ch2, NOISE_WINDOW_S);
    const ChannelStats& s = c.stats[ch - 1];
    const double parked = c.out[ch - 1].v_min;
    // The noise floor is the typical slice's AC RMS, not the whole window's: an input can
    // pick up short bursts from outside the board (on the QA tester CH2 gets about 7 ms of
    // one every 102.4 ms, a Wi-Fi beacon), which say nothing about the scope's front end and
    // put the whole window's RMS anywhere from 20 to 37 mV. The median slice ignores them;
    // the whole window and the noisiest slice are recorded beside it.
    const std::vector<double>& y = c.samples(ch);
    const size_t per_slice = static_cast<size_t>(std::llround(NOISE_SLICE_S * c.window.sample_rate_hz));
    std::vector<double> slice_rms;
    for (size_t begin = 0; begin + per_slice <= y.size(); begin += per_slice)
    {
        double sum = 0, squares = 0;
        for (size_t i = begin; i < begin + per_slice; i++)
        {
            sum += y[i];
            squares += y[i] * y[i];
        }
        const double mean = sum / static_cast<double>(per_slice);
        slice_rms.push_back(std::sqrt(std::max(0.0, squares / static_cast<double>(per_slice) - mean * mean)));
    }
    if (slice_rms.size() < 10)
        throw std::logic_error("noise: the window holds fewer than 10 slices");
    std::sort(slice_rms.begin(), slice_rms.end());
    const std::string name = "CH" + std::to_string(ch);
    ctx.measure(name + " noise floor (median AC RMS of " + num(NOISE_SLICE_S * 1000) + " ms slices)", "V",
                slice_rms[slice_rms.size() / 2], std::nullopt, std::nullopt, tol::NOISE_RMS_V);
    ctx.measure(name + " noisiest slice's AC RMS (bursts from outside the board; not judged)", "V", slice_rms.back());
    ctx.measure(name + " AC RMS of the whole " + num(NOISE_WINDOW_S) + " s window (not judged)", "V", s.rms_ac_v);
    ctx.measure("CH" + std::to_string(ch) + " mean (generator parked)", "V", s.mean_v, parked,
                parked - tol::level(parked, 4), parked + tol::level(parked, 4));
}

void Suite::wave(TestContext& ctx, int ch, Wave w, double hz)
{
    const SignalSpec spec = SignalSpec::periodic(w, hz, 2, 0.5);
    const std::string name = std::string("sg") + std::to_string(ch) + "_" + waveName(w);
    const Capture c = ch == 1 ? measure(ctx, name, spec, SignalSpec::off())
                              : measure(ctx, name, SignalSpec::off(), spec);
    checkDacLevels(ctx, "SG" + std::to_string(ch), spec, c.out[ch - 1]);
    checkWave(ctx, "CH" + std::to_string(ch), c, ch,
              "SG" + std::to_string(ch) + " " + spec.text() + " -> CH" + std::to_string(ch) + ", gain 4");
}

void Suite::bigSine(TestContext& ctx, int ch, double hz)
{
    const SignalSpec spec = SignalSpec::periodic(Wave::Sine, hz, 6, 0.5);
    const Capture c = ch == 1 ? measure(ctx, "big", spec, SignalSpec::off(), 2)
                              : measure(ctx, "big", SignalSpec::off(), spec, 2);
    ctx.measure("PSU", "V", c.psu_v, 8.0);
    checkDacLevels(ctx, "SG" + std::to_string(ch), spec, c.out[ch - 1]);
    checkWave(ctx, "CH" + std::to_string(ch), c, ch,
              "SG" + std::to_string(ch) + " " + spec.text() + " (x3 stage, PSU 8 V) -> CH" +
                  std::to_string(ch) + ", gain 2");
}

// The supply feeds the generators' output stage, so a wave that reaches up to what it allows
// shows a supply that drops: its tops are cut off. Until firmware 0x0016 every request for a
// voltage restarted the converter from nothing, even for the voltage it had, and the app sent
// one every second: the supply was at its 4.5 V minimum for about 10 ms of each. The tests that
// set the supply once and measure for a moment never saw it.
//
// At 12 V with both generators near their highest, the converter is close to the most it can
// give, past which more duty cycle gives less. Until 0x0016 its loop ran past that point and
// stayed there with the output at nothing, which could take the board off USB.
//
// The app's own Board sends the settings here, as it does once a display frame.
void Suite::supply(TestContext& ctx, SupplyUse use)
{
    constexpr double SLIDER_TOP_V = 9, BASE_V = 0.5, GAIN = 2;
    const double SUPPLY_V = use == SupplyUse::Highest ? PSU_MAX_V : 8, VPP = use == SupplyUse::Highest ? 8.5 : 6;
    constexpr double WATCH_S = 3.2; // three of the app's old one-second repeats
    constexpr double FRAME_S = 1.0 / 60;
    DeviceSession& s = session();
    InstrumentState state;
    state.supply_v = static_cast<float>(SUPPLY_V);
    state.gain = GAIN;
    state.auto_gain = false;
    state.trigger.on = false; // later tests start with no view trigger
    const Waveform::Kind shapes[2] = {Waveform::Kind::Sine, Waveform::Kind::Triangle};
    for (int i = 0; i < 2; i++)
    {
        GeneratorState& g = state.gen[i];
        g.on = true;
        g.wave = waveformIndex(shapes[i]);
        g.current().hz = static_cast<float>(ODD_HZ);
        g.current().vpp = static_cast<float>(VPP);
        g.current().base_v = static_cast<float>(BASE_V);
    }
    Board board;
    board.onConnected();
    const auto frame = [&]() {
        board.update(state, false);
        std::this_thread::sleep_for(std::chrono::duration<double>(FRAME_S));
    };
    for (double t = 0; t < 3 * SETTLE_S; t += FRAME_S)
        frame();

    SampleWindow w;
    std::string error;
    std::atomic<bool> done{false};
    std::thread watcher([&]() {
        try
        {
            w = s.acquire(WATCH_S);
        }
        catch (const std::exception& e)
        {
            error = e.what();
        }
        done = true;
    });
    int requests = 0;
    try
    {
        using clock = std::chrono::steady_clock;
        const auto start = clock::now();
        double repeated_at = 0;
        while (!done)
        {
            const double t = std::chrono::duration<double>(clock::now() - start).count();
            if (use == SupplyUse::Slider) // up for half the time and down for the other half
                state.supply_v = static_cast<float>(
                    SUPPLY_V + (SLIDER_TOP_V - SUPPLY_V) * std::max(0.0, 1 - std::fabs(2 * t / WATCH_S - 1)));
            if (use == SupplyUse::Repeated && t - repeated_at >= 0.1)
            {
                applyPsu(SUPPLY_V);
                repeated_at = t;
                requests++;
            }
            frame();
        }
    }
    catch (...)
    {
        watcher.join();
        throw;
    }
    watcher.join();
    if (!error.empty())
        throw std::runtime_error(error);
    if (use == SupplyUse::Repeated)
        ctx.measure("requests for the voltage it already had", "", requests, std::nullopt, 10);
    ctx.measure("USB frames lost or corrupt in the window (of " +
                    std::to_string(w.frames.ok + w.frames.dropped + w.frames.bad_checksum) + ")",
                "", static_cast<double>(w.frames.dropped + w.frames.bad_checksum), 0, std::nullopt, 0);

    Plot plot("Highest voltage of each period, supply " + num(SUPPLY_V) +
                  (use == SupplyUse::Slider ? " V to " + num(SLIDER_TOP_V) + " V and back" : " V"),
              "time (s)", "volts");
    size_t worst_at = 0;
    double worst = INFINITY;
    for (int ch = 1; ch <= 2; ch++)
    {
        SignalOutput out;
        if (librador_get_signal_gen_output(ch, &out.frequency_hz, &out.v_min, &out.v_max) != 0)
            throw std::runtime_error("librador does not know what SG" + std::to_string(ch) + " plays");
        checkLostFrameShift(ctx, ch, out, true);
        const std::vector<double>& y = ch == 1 ? w.ch1 : w.ch2;
        const double period = w.sample_rate_hz / out.frequency_hz; // samples
        const size_t periods = static_cast<size_t>(static_cast<double>(y.size()) / period);
        const double limit = out.v_max - tol::level(out.v_max, GAIN);
        Plot::Series peaks;
        peaks.rgb = ch == 1 ? Plot::BLUE : Plot::ORANGE;
        peaks.label = "CH" + std::to_string(ch);
        double lowest = INFINITY;
        int cut_off = 0;
        for (size_t k = 0; k < periods; k++)
        {
            const auto from = y.begin() + static_cast<std::ptrdiff_t>(static_cast<double>(k) * period);
            const double peak = *std::max_element(from, from + static_cast<std::ptrdiff_t>(period));
            cut_off += peak < limit;
            lowest = std::min(lowest, peak);
            if (peak < worst)
            {
                worst = peak;
                worst_at = static_cast<size_t>(from - y.begin());
            }
            peaks.x.push_back(static_cast<double>(k) / out.frequency_hz);
            peaks.y.push_back(peak);
        }
        const std::string name = "CH" + std::to_string(ch);
        ctx.measure(name + " periods with their top cut off (of " + std::to_string(periods) + ")", "", cut_off, 0,
                    std::nullopt, 0);
        ctx.measure(name + " lowest top of a period", "V", lowest, out.v_max, limit);
        plot.add(peaks);
        if (ch == 1)
            plot.hline(limit, Plot::GREEN, "limit");
    }
    const std::string png = ctx.path("plots", "tops.png");
    plot.save(ctx.absolute(png));
    ctx.artifact(png, "png", "the highest voltage of each period on both inputs: a supply that drops cuts it off");
    // The rows around the lowest top, where a drop is if there was one.
    const size_t first = worst_at > CSV_KEEP_ROWS / 2 ? worst_at - CSV_KEEP_ROWS / 2 : 0;
    const size_t last = std::min(first + CSV_KEEP_ROWS, w.ch1.size());
    const std::string csv = ctx.path("captures", "lowest_top.csv");
    {
        const auto part = [first, last](const std::vector<double>& y) {
            return std::vector<double>(y.begin() + static_cast<std::ptrdiff_t>(first),
                                       y.begin() + static_cast<std::ptrdiff_t>(last));
        };
        std::ofstream file(ctx.absolute(csv), std::ios::binary | std::ios::trunc);
        writeSamplesCsv(file, part(w.ch1), part(w.ch2), w.sample_rate_hz, 0);
    }
    ctx.artifact(csv, "csv", "both inputs around the period with the lowest top");
    board.shutDown();
}

void Suite::dcLevels(TestContext& ctx)
{
    std::vector<double> set[2], err[2], tol_hi[2];
    for (const double level : {0.25, 0.5, 1.0, 2.0, 3.0, 4.0, 6.0})
    {
        const SignalSpec spec = SignalSpec::dc(level);
        const Capture c = measure(ctx, "dc_" + num(level), spec, spec);
        for (int ch = 1; ch <= 2; ch++)
        {
            const double actual = c.out[ch - 1].v_min;
            const double t = tol::level(actual, 4);
            const double mean = c.stats[ch - 1].mean_v;
            ctx.measure("CH" + std::to_string(ch) + " at " + num(level) + " V", "V", mean, actual,
                        actual - t, actual + t);
            set[ch - 1].push_back(actual);
            err[ch - 1].push_back(mean - actual);
            tol_hi[ch - 1].push_back(t);
        }
    }
    for (int ch = 1; ch <= 2; ch++)
    {
        // Least-squares line through (set, measured).
        const std::vector<double>& x = set[ch - 1];
        double sx = 0, sy = 0, sxx = 0, sxy = 0;
        for (size_t i = 0; i < x.size(); i++)
        {
            const double y = x[i] + err[ch - 1][i];
            sx += x[i];
            sy += y;
            sxx += x[i] * x[i];
            sxy += x[i] * y;
        }
        const double n = static_cast<double>(x.size());
        const double slope = (n * sxy - sx * sy) / (n * sxx - sx * sx);
        const double intercept = (sy - slope * sx) / n;
        ctx.measure("CH" + std::to_string(ch) + " gain (slope of measured vs set)", "ratio", slope, 1.0,
                    1 - tol::CHANNEL_GAIN, 1 + tol::CHANNEL_GAIN);
        ctx.measure("CH" + std::to_string(ch) + " offset (intercept)", "V", intercept, 0.0);

        Plot plot("SG" + std::to_string(ch) + " DC levels read on CH" + std::to_string(ch) +
                      " (gain 4): error against the limit",
                  "set level (V)", "measured - set (V)");
        Plot::Series e, lim_hi, lim_lo;
        e.x = x;
        e.y = err[ch - 1];
        e.markers = true;
        e.label = "CH" + std::to_string(ch) + " error";
        lim_hi.x = x;
        lim_lo.x = x;
        for (const double t : tol_hi[ch - 1])
        {
            lim_hi.y.push_back(t);
            lim_lo.y.push_back(-t);
        }
        lim_hi.rgb = lim_lo.rgb = Plot::GREEN;
        lim_hi.dashed = lim_lo.dashed = true;
        lim_hi.label = "limit";
        plot.add(lim_hi);
        plot.add(lim_lo);
        plot.add(e);
        plot.hline(0, Plot::GREY, "");
        const std::string png = ctx.path("plots", "ch" + std::to_string(ch) + "_dc.png");
        plot.save(ctx.absolute(png));
        ctx.artifact(png, "png", "CH" + std::to_string(ch) + ": DC reading error against its limit");
    }
}

// One sine per scope gain (at 2237 Hz, and at 831 Hz for the _831hz tests), filling a good
// part of that gain's input range (1.65 V +/- 23.65 V / gain) without clipping. The generators cannot go below
// about 0.06 V or above 9.6 V, so the low gains' ranges are only partly used.
SignalSpec gainSignal(double g, double hz)
{
    if (g == 64) return SignalSpec::periodic(Wave::Sine, hz, 0.4, 1.45);  // range 1.28-2.02 V
    if (g == 32) return SignalSpec::periodic(Wave::Sine, hz, 0.9, 1.2);   // 0.91-2.39 V
    if (g == 16) return SignalSpec::periodic(Wave::Sine, hz, 1.8, 0.75);  // 0.17-3.13 V
    if (g == 8) return SignalSpec::periodic(Wave::Sine, hz, 2.8, 0.3);    // -1.31-4.61 V
    if (g == 4) return SignalSpec::periodic(Wave::Sine, hz, 5, 0.5);      // -4.26-7.56 V
    if (g == 2) return SignalSpec::periodic(Wave::Sine, hz, 6, 0.5);      // -10.2-13.5 V
    if (g == 1 || g == 0.5) return SignalSpec::periodic(Wave::Sine, hz, 8, 0.5);
    throw std::logic_error("no signal for gain " + num(g));
}

void Suite::gain(TestContext& ctx, double g, double hz)
{
    const SignalSpec spec = gainSignal(g, hz);
    const Capture whole = measure(ctx, "gain_" + num(g), spec, spec, g, ScopeMode::Ch1Ch2, GAIN_WINDOW_S);
    const double lsb = tol::lsbV(g);
    const double rate = whole.window.sample_rate_hz;
    for (int ch = 1; ch <= 2; ch++)
    {
        // At the high gains a disturbance from outside the board swamps the small
        // signal for a few milliseconds (on the QA tester, a burst on CH2 every
        // 102.4 ms, the Wi-Fi beacon interval, from the router next to it). Each
        // input is judged on its longest undisturbed stretch, and what was left
        // out is recorded.
        const std::string name = "CH" + std::to_string(ch);
        const Stretch st = steadyStretch(whole.samples(ch), rate, whole.out[ch - 1].frequency_hz, scopeLsbVolts(g));
        ctx.measure(name + " periods disturbed (fit residual RMS or peak over 3x the median period's), left out",
                    "periods",
                    st.disturbed);
        ctx.measure(name + " undisturbed stretch judged", "s", static_cast<double>(st.end - st.begin) / rate,
                    std::nullopt, GAIN_MIN_STRETCH_S);
        if (st.disturbed)
            ctx.note(name + ": " + std::to_string(st.disturbed) + " disturbed periods left out of a " +
                     num(GAIN_WINDOW_S) + " s window");
        Capture c = whole;
        c.window.ch1.assign(whole.window.ch1.begin() + st.begin, whole.window.ch1.begin() + st.end);
        c.window.ch2.assign(whole.window.ch2.begin() + st.begin, whole.window.ch2.begin() + st.end);
        c.stats[0] = analyseChannel(c.window.ch1, rate, scopeLsbVolts(g));
        c.stats[1] = analyseChannel(c.window.ch2, rate, scopeLsbVolts(g));
        // The frequency from a least-squares sine fit over the stretch, not from counting
        // level crossings: at gain 64 the noise between disturbances reaches the crossing
        // detector's hysteresis (1/8 of the range) and adds crossings of its own.
        c.stats[ch - 1].frequency_hz = sineFrequency(c.samples(ch), rate, whole.out[ch - 1].frequency_hz);
        // Clipping is judged on the 0.1st and 99.9th percentiles, not the single lowest and
        // highest samples: a clipped sine sits at the range's end for a run of samples every
        // period, while at gain 64 one noise sample at a trough (86 mV above the bottom code,
        // with CH2's noise peaking near 50 mV on the QA tester) can touch it on its own.
        std::vector<double> sorted(c.samples(ch).begin(), c.samples(ch).end());
        std::sort(sorted.begin(), sorted.end());
        const size_t tail = sorted.size() / 1000;
        ctx.measure("CH" + std::to_string(ch) + " low end (0.1st percentile) inside the range", "V", sorted[tail],
                    std::nullopt, tol::scopeLow(g) + lsb / 2);
        ctx.measure("CH" + std::to_string(ch) + " high end (99.9th percentile) inside the range", "V",
                    sorted[sorted.size() - 1 - tail], std::nullopt, std::nullopt, tol::scopeHigh(g) - lsb / 2);
        checkWave(ctx, "CH" + std::to_string(ch), c, ch,
                  "Gain x" + num(g) + ": " + spec.text() + " on SG1 and SG2, CH" + std::to_string(ch));
    }
}

void Suite::sweep(TestContext& ctx, double f)
{
    const SignalSpec spec = SignalSpec::periodic(Wave::Sine, f, 2, 0.5);
    const double seconds = std::max(0.05, 20 / f);
    // One generator at a time: with both running, the DAC steps of one couple
    // into the other input and spoil its shape above about 10 kHz.
    for (int ch = 1; ch <= 2; ch++)
    {
        const std::string name = "sweep_sg" + std::to_string(ch);
        const Capture c = ch == 1 ? measure(ctx, name, spec, SignalSpec::off(), 4, ScopeMode::Ch1Ch2, seconds)
                                  : measure(ctx, name, SignalSpec::off(), spec, 4, ScopeMode::Ch1Ch2, seconds);
        checkWave(ctx, "CH" + std::to_string(ch), c, ch,
                  num(f) + " Hz sine on SG" + std::to_string(ch) + ", CH" + std::to_string(ch),
                  f <= MAX_SHAPE_FREQUENCY_HZ, f >= SWEEP_SHOWS_LOST_FRAMES_FROM_HZ);
    }
}

// The app's network analyser on a network of known gain. The loopback has no path from one
// generator to both inputs, so the network's output is the other generator, already playing
// the frequency the sweep ends on at half the stimulus's swing. The sweep has two points, the
// first two octaves below: a second point measured on samples from before the tone changed
// finds the first point's tone on the reference input and reads a wrong gain.
// Both generators play on after the sweep, so the point is judged against sines fitted to the
// samples that follow it: the same signals, crosstalk included, by other arithmetic. That holds
// at every frequency, and for the phase, which depends on when the generators started. The
// ratio of the swings is judged too, up to MAX_SHAPE_FREQUENCY_HZ: above that the crosstalk
// between the channels, which grows with frequency (at 44527 Hz CH2 reads 18 % of SG1 alone and
// CH1 5 % of SG2 alone), moves the gain by more than the limit.
// The firmware sets its DMA up again when a generator's buffer changes length (udc.c, 0xa1 and
// 0xa2), which can tear the frame in progress. The analyser measures well after that, so the
// sweep may lose one frame for each such change and no other.
void Suite::network(TestContext& ctx, double f)
{
    for (int ch = 1; ch <= 2; ch++)
    {
        const int other = 3 - ch;
        const std::string label = "SG" + std::to_string(ch) + " as the stimulus: ";
        NetworkAnalyser::Config cfg;
        cfg.gen_channel = ch;
        cfg.ch_input = ch;
        cfg.ch_output = other;
        cfg.f_start = f / 4;
        cfg.f_stop = f;
        cfg.points = 2;
        const SignalSpec response = SignalSpec::periodic(Wave::Sine, f, cfg.gen_amplitude_v / 2, 0.5);
        DeviceSession& s = session();
        applyPsu(PSU_MIN_V);
        const SignalOutput out = applySignal(other, response);
        applySignal(ch, SignalSpec::periodic(Wave::Sine, 1000, 1, 0.5)); // the 512 samples the sweep starts with
        s.configureScope(ScopeMode::Ch1Ch2, 4, SETTLE_S);

        const auto buffer_length = [](double hz) { return 2 * (static_cast<int>(std::min(1e6 / hz, 512.0)) / 2); };
        const int length_changes = (buffer_length(cfg.f_start) != 512) +
                                   (buffer_length(cfg.f_stop) != buffer_length(cfg.f_start));
        const FrameStats before = FrameStats::now();
        NetworkAnalyser analyser;
        const auto start = std::chrono::steady_clock::now();
        const auto elapsed = [start] {
            return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        };
        analyser.StartSweep(cfg);
        while (!analyser.done())
        {
            analyser.Tick();
            if (elapsed() > NETWORK_SWEEP_TIMEOUT_S)
                ctx.fail(label + "the sweep did not finish in " + num(NETWORK_SWEEP_TIMEOUT_S) + " s");
            std::this_thread::sleep_for(std::chrono::milliseconds(16)); // the app ticks once a display frame
        }
        const double took = elapsed();
        const FrameStats lost = FrameStats::now().since(before);
        ctx.measure(label + "USB frames lost or corrupt during the sweep (the generator's buffer changed length " +
                        std::to_string(length_changes) + " times)", "",
                    static_cast<double>(lost.dropped + lost.bad_checksum), 0, std::nullopt, length_changes);

        SignalOutput stimulus;
        const int rc = librador_get_signal_gen_output(ch, &stimulus.frequency_hz, &stimulus.v_min, &stimulus.v_max);
        if (rc != 0)
            ctx.fail(label + "librador_get_signal_gen_output returned " + std::to_string(rc));
        const double expected = 20 * std::log10((out.v_max - out.v_min) / (stimulus.v_max - stimulus.v_min));
        const double gain = analyser.mag_dB().at(1);
        const double phase = analyser.phase_rad().at(1);
        if (f <= MAX_SHAPE_FREQUENCY_HZ)
            ctx.measure(label + "gain at " + num(f) + " Hz, against the generators' swings", "dB", gain, expected,
                        expected - tol::NETWORK_GAIN_DB, expected + tol::NETWORK_GAIN_DB);
        else
            ctx.measure(label + "gain at " + num(f) + " Hz (the generators' swings alone would give " + num(expected) +
                            " dB)", "dB", gain);

        const SampleWindow w = s.acquire(NETWORK_FIT_S + 4 / f);
        ctx.measure(label + "USB frames lost or corrupt in the samples after the sweep", "",
                    static_cast<double>(w.frames.dropped + w.frames.bad_checksum), 0, std::nullopt, 0);
        // Time 0 at the window's middle, where the fitted phase is surest.
        const auto fit = [&](const std::vector<double>& y) {
            return fitWave(Wave::Sine, stimulus.frequency_hz, 0.001, y, w.sample_rate_hz,
                           static_cast<double>(y.size() / 2));
        };
        const WaveFit reference = fit(ch == 1 ? w.ch1 : w.ch2);
        const WaveFit output = fit(ch == 1 ? w.ch2 : w.ch1);
        const double fitted_gain = 20 * std::log10(output.vpp() / reference.vpp());
        const double fitted_phase = std::remainder(2 * M_PI * (output.phase - reference.phase), 2 * M_PI);
        ctx.measure(label + "gain against the sines fitted to the samples after the sweep", "dB", gain, fitted_gain,
                    fitted_gain - tol::NETWORK_FIT_GAIN_DB, fitted_gain + tol::NETWORK_FIT_GAIN_DB);
        ctx.measure(label + "phase", "rad", phase);
        ctx.measure(label + "phase less that of the fitted sines", "rad", std::remainder(phase - fitted_phase, 2 * M_PI),
                    0, -tol::NETWORK_FIT_PHASE_RAD, tol::NETWORK_FIT_PHASE_RAD);
        ctx.measure(label + "sweep time (the button's estimate was " + num(analyser.EstimateSweepSeconds_UI(cfg)) + " s)",
                    "s", took);
        ctx.measure(label + "samples' way to the buffers, as the sweep timed it", "s", analyser.stream_delay_s());
    }
}

void Suite::modeScope1(TestContext& ctx, double hz)
{
    const SignalSpec spec = SignalSpec::periodic(Wave::Sine, hz, 2, 0.5);
    const Capture c = measure(ctx, "scope1", spec, SignalSpec::off(), 4, ScopeMode::Ch1);
    ctx.measure("sample rate", "S/s", c.window.sample_rate_hz, librador_get_scope_sample_rate(), librador_get_scope_sample_rate(), librador_get_scope_sample_rate());
    ctx.measureText("CH2 streamed", c.window.ch2.empty() ? "no" : "yes", "no");
    checkWave(ctx, "CH1", c, 1, "scope1: SG1 " + spec.text() + " -> CH1");
}

void Suite::modeFast(TestContext& ctx, double hz)
{
    const SignalSpec spec = SignalSpec::periodic(Wave::Sine, hz, 2, 0.5);
    const Capture c = measure(ctx, "scope1_fast", spec, SignalSpec::off(), 4, ScopeMode::Ch1Fast);
    ctx.measure("sample rate", "S/s", c.window.sample_rate_hz, librador_get_fast_sample_rate(), librador_get_fast_sample_rate(), librador_get_fast_sample_rate());
    ctx.measureText("CH2 streamed", c.window.ch2.empty() ? "no" : "yes", "no");
    checkWave(ctx, "CH1", c, 1, "scope1-fast: SG1 " + spec.text() + " -> CH1");
}

// Skips the test in hand when its session cannot carry the tier.
void Suite::skipIfHubTooSlow(TestContext& ctx, ScopeRateTier tier)
{
    // Tier 1000 over bulk is 16 full packets a millisecond, and the transaction
    // translator of a USB 2.0 hub carries about 12.5 for a full-speed device
    // (usbcallhandler.h), so behind one the stream loses frames whatever the
    // build under test does.  The test is skipped only when libusb names such a
    // hub in the board's path.  When it names none, or cannot describe the
    // path, the test runs and is judged as on any other machine.
    if (tier == ScopeRateTier::T1000 && m_session->activeTransport() == LABRADOR_TRANSPORT_BULK)
    {
        std::vector<UsbHub> hubs;
        if (librador_get_usb_hubs(&hubs) != 0)
            ctx.note("librador could not list the hubs between the board and the computer, so the test ran as on a "
                     "board with none");
        for (const UsbHub& hub : hubs)
        {
            if (!hub.high_speed)
                continue;
            char id[16];
            std::snprintf(id, sizeof id, "%04x:%04x", hub.vendor_id, hub.product_id);
            char where[256];
            librador_get_usb_location(where, sizeof where);
            ctx.skip(std::string("tier 1000 over bulk does not fit through the transaction translator of a USB 2.0 "
                                 "hub, and the board is behind one: hub ") +
                     id + " at " + hub.location + " (the board: " + where +
                     "). The test runs with the board on one of the computer's own ports.");
        }
    }
}

// A rate tier other than the default: both channels at 831 Hz (a sine on
// CH1, a triangle on CH2), then CH1 alone in the fast mode, each at the
// tier's rate, with the same shape, level and lost-frame checks as the
// default tier's tests.  831 Hz moves 0.83 of a period per lost frame at any
// tier, since the frame is still 1 ms.
void Suite::tierModes(TestContext& ctx, ScopeRateTier tier)
{
    m_session.reset();
    m_session = std::make_unique<DeviceSession>(LIBRADOR_DEBUG_LOG, UsbTransport::Auto, tier);
    // Every helper below streams on this session (session()); it goes when
    // the test ends, passed or failed, so no later test runs on this tier.
    struct CloseSession
    {
        std::unique_ptr<DeviceSession>& session;
        ~CloseSession() { session.reset(); }
    } close_session{m_session};
    const std::string t = scopeRateTierName(tier);
    skipIfHubTooSlow(ctx, tier);
    // What the tier's 1 ms frame holds, said here and not asked of librador,
    // so a stream on another tier fails the rate checks.
    const double frame_bytes = tier == ScopeRateTier::T500 ? 500 : tier == ScopeRateTier::T750 ? 750 : 1000;
    const double scope_rate = frame_bytes * 500;
    const double fast_rate = frame_bytes * 1000;
    const SignalSpec sine = SignalSpec::periodic(Wave::Sine, ODD_HZ, 2, 0.5);
    const SignalSpec tri = SignalSpec::periodic(Wave::Triangle, ODD_HZ, 2, 0.5);
    const Capture dual = measure(ctx, "tier" + t + "_scope2", sine, tri, 4, ScopeMode::Ch1Ch2);
    ctx.measure("scope2 sample rate", "S/s", dual.window.sample_rate_hz, scope_rate, scope_rate, scope_rate);
    checkWave(ctx, "CH1", dual, 1, "tier " + t + " scope2: SG1 " + sine.text() + " -> CH1");
    checkWave(ctx, "CH2", dual, 2, "tier " + t + " scope2: SG2 " + tri.text() + " -> CH2");
    const Capture fast = measure(ctx, "tier" + t + "_scope1_fast", sine, SignalSpec::off(), 4, ScopeMode::Ch1Fast);
    ctx.measure("scope1-fast sample rate", "S/s", fast.window.sample_rate_hz, fast_rate, fast_rate, fast_rate);
    checkWave(ctx, "CH1", fast, 1, "tier " + t + " scope1-fast: SG1 " + sine.text() + " -> CH1");
}

void Suite::isolation(TestContext& ctx, int src, Wave w)
{
    const int dst = src == 1 ? 2 : 1;
    const SignalSpec spec = SignalSpec::periodic(w, BASE_HZ, 6, 0.5);
    const Capture c = src == 1 ? measure(ctx, "driven", spec, SignalSpec::off())
                               : measure(ctx, "driven", SignalSpec::off(), spec);
    const double driven = c.stats[src - 1].rms_ac_v, idle = c.stats[dst - 1].rms_ac_v;
    ctx.measure("CH" + std::to_string(src) + " (driven) AC RMS", "V", driven);
    ctx.measure("CH" + std::to_string(dst) + " (idle) AC RMS / CH" + std::to_string(src) + " AC RMS", "ratio",
                idle / driven, std::nullopt, std::nullopt,
                w == Wave::Square ? tol::CROSSTALK_SQUARE : tol::CROSSTALK_SINE);
    Plot plot("SG" + std::to_string(src) + " " + spec.text() + ", SG" + std::to_string(dst) +
                  " parked: crosstalk into CH" + std::to_string(dst),
              "time (ms)", "volts");
    Plot::Series a, b;
    const size_t n = std::min<size_t>(c.samples(src).size(), 940);
    for (size_t i = 0; i < n; i++)
    {
        a.x.push_back(i / c.window.sample_rate_hz * 1e3);
        a.y.push_back(c.samples(src)[i]);
        b.x.push_back(a.x.back());
        b.y.push_back(c.samples(dst)[i]);
    }
    a.rgb = Plot::GREY;
    a.width = 1;
    a.label = "CH" + std::to_string(src) + " (driven)";
    b.label = "CH" + std::to_string(dst) + " (idle)";
    plot.add(a);
    plot.add(b);
    const std::string png = ctx.path("plots", "isolation.png");
    plot.save(ctx.absolute(png));
    ctx.artifact(png, "png", "CH" + std::to_string(dst) + " should stay near flat while CH" +
                                 std::to_string(src) + " swings 6 V");
}

void Suite::trigger(TestContext& ctx, int ch, bool rising, double level, Wave w, double hz)
{
    const SignalSpec spec = SignalSpec::periodic(w, hz, 2, 0.5);
    DeviceSession& s = session();
    applyPsu(PSU_MIN_V);
    SignalOutput out[2] = {applySignal(1, ch == 1 ? spec : SignalSpec::off()),
                           applySignal(2, ch == 2 ? spec : SignalSpec::off())};
    s.configureScope(ScopeMode::Ch1Ch2, 4, SETTLE_S);
    librador_capture_request req;
    req.trigger_channel = ch;
    req.rising = rising;
    req.level_v = level;
    req.hysteresis_v = 0.25;
    req.pre_s = 0.002;
    req.post_s = 0.004;
    req.timeout_s = 10;
    librador_capture_result res;
    const int rc = captureAroundTrigger(ctx, "trigger", req, res);
    if (rc != 0)
        failCapture(ctx, "trigger", rc, ch);
    checkLostFrameShift(ctx, ch, out[ch - 1], true);
    const double rate = res.sample_rate_hz;
    const int expected_n = static_cast<int>(std::lround((req.pre_s + req.post_s) * rate));
    const int expected_pre = static_cast<int>(std::lround(req.pre_s * rate));
    ctx.measure("samples", "", static_cast<double>(res.ch1.size()), expected_n, expected_n, expected_n);
    ctx.measure("pre-trigger samples", "", res.pre_samples, expected_pre, expected_pre, expected_pre);
    const std::vector<double>& y = ch == 1 ? res.ch1 : res.ch2;
    const double at = y[res.pre_samples], before = y[res.pre_samples - 1];
    if (rising)
    {
        ctx.measure("trigger sample", "V", at, std::nullopt, level);
        ctx.measure("sample before the trigger", "V", before, std::nullopt, std::nullopt, level - 1e-9);
    }
    else
    {
        ctx.measure("trigger sample", "V", at, std::nullopt, std::nullopt, level);
        ctx.measure("sample before the trigger", "V", before, std::nullopt, level + 1e-9);
    }
    // The fitted generator waveform must cross the level, in the right
    // direction, at t = 0: the trigger fired on the signal, not on a glitch.
    const SignalOutput& o = out[ch - 1];
    const WaveFit fit = fitWave(w, o.frequency_hz, tol::FREQUENCY, y, rate, res.pre_samples);
    const double period = 1 / o.frequency_hz;
    double nearest = NAN;
    double prev = fit.at(w, -0.1 * period);
    for (int i = 1; i <= 2000; i++)
    {
        const double t = -0.1 * period + 0.2 * period * i / 2000;
        const double v = fit.at(w, t);
        const bool crossed = rising ? (v - level >= 0 && prev - level < 0) : (v - level <= 0 && prev - level > 0);
        if (crossed && (std::isnan(nearest) || std::fabs(t) < std::fabs(nearest)))
            nearest = t;
        prev = v;
    }
    const char* edge = rising ? "rising" : "falling";
    // How far from t = 0 the crossing may be: three samples, or on a gentle slope the time the
    // waveform takes to cover the input's noise. The trigger fires at the first sample to
    // reach the level, so noise brings it forward by its peak over the slope: on an 831 Hz
    // triangle (8.9 mV a sample) CH2's bursts on the QA tester moved it up to 9 samples.
    const double half_sample = 0.5 / rate;
    const double slope = std::isnan(nearest) ? NAN
        : std::fabs(fit.at(w, nearest + half_sample) - fit.at(w, nearest - half_sample)) / (2 * half_sample);
    const double allowed = std::isnan(slope) ? 3 / rate : std::max(3 / rate, tol::TRIGGER_NOISE_V / slope);
    ctx.measure(std::string(edge) + " level crossing of the fitted " + waveName(w) + " nearest t=0", "s",
                nearest, 0.0, -allowed, allowed);
    ctx.measure("slope of the fitted " + std::string(waveName(w)) + " at that crossing (sets the limit above; not judged)",
                "V/s", slope);
    ctx.measure(std::string(waveName(w)) + " fit residual", "fraction", fit.residual_fraction, std::nullopt,
                std::nullopt, tol::shapeResidual(shapeLimit(w), out[ch - 1].v_max - out[ch - 1].v_min));
    ctx.measure("frames dropped while waiting", "", static_cast<double>(res.frames_dropped));

    Plot plot("capture trigger ch" + std::to_string(ch) + ":" + edge + ":" + num(level) + " on SG" +
                  std::to_string(ch) + " " + spec.text(),
              "time (us)", "volts");
    Plot::Series m, f;
    m.label = "CH" + std::to_string(ch);
    f.label = "best fit";
    f.rgb = Plot::RED;
    f.width = 1;
    const size_t end = std::min(y.size(), static_cast<size_t>(res.pre_samples + 1.5 * period * rate));
    for (size_t i = 0; i < end; i++)
    {
        const double t = (static_cast<double>(i) - res.pre_samples) / rate;
        m.x.push_back(t * 1e6);
        m.y.push_back(y[i]);
        f.x.push_back(t * 1e6);
        f.y.push_back(fit.at(w, t));
    }
    plot.add(m);
    plot.add(f);
    plot.vline(0, Plot::ORANGE, "trigger");
    plot.hline(level, Plot::ORANGE, "level " + num(level) + " V");
    const std::string png = ctx.path("plots", "trigger.png");
    plot.save(ctx.absolute(png));
    ctx.artifact(png, "png", std::string("CH") + std::to_string(ch) + " around the trigger: the " + edge +
                                 " edge should cross the dotted level at t=0");
}

void Suite::triggerPlacement(TestContext& ctx, double hz)
{
    const SignalSpec spec = SignalSpec::periodic(Wave::Sine, hz, 2, 0.5);
    DeviceSession& s = session();
    applyPsu(PSU_MIN_V);
    applySignal(1, spec);
    applySignal(2, SignalSpec::off());
    s.configureScope(ScopeMode::Ch1Ch2, 4, SETTLE_S);
    struct Case
    {
        const char* name;
        double pre, post;
    };
    for (const Case cs : {Case{"all_post", 0.0, 0.005}, Case{"mostly_pre", 0.009, 0.001}, Case{"long", 0.5, 1.0}})
    {
        librador_capture_request req;
        req.trigger_channel = 1;
        req.level_v = 1.5;
        req.pre_s = cs.pre;
        req.post_s = cs.post;
        req.timeout_s = 10;
        librador_capture_result res;
        const int rc = captureAroundTrigger(ctx, cs.name, req, res);
        if (rc != 0)
            failCapture(ctx, cs.name, rc, 1);
        const int n = static_cast<int>(std::lround((cs.pre + cs.post) * res.sample_rate_hz));
        const int pre = static_cast<int>(std::lround(cs.pre * res.sample_rate_hz));
        ctx.measure(std::string(cs.name) + ": samples", "", static_cast<double>(res.ch1.size()), n, n, n);
        ctx.measure(std::string(cs.name) + ": pre-trigger samples", "", res.pre_samples, pre, pre, pre);
        ctx.measure(std::string(cs.name) + ": trigger sample", "V", res.ch1[res.pre_samples], std::nullopt, 1.5);
        if (res.pre_samples > 0)
            ctx.measure(std::string(cs.name) + ": sample before the trigger", "V", res.ch1[res.pre_samples - 1],
                        std::nullopt, std::nullopt, 1.5 - 1e-9);
    }
}

void Suite::triggerTimeout(TestContext& ctx)
{
    DeviceSession& s = session();
    applyPsu(PSU_MIN_V);
    applySignal(1, SignalSpec::periodic(Wave::Sine, BASE_HZ, 2, 0.5));
    applySignal(2, SignalSpec::off());
    s.configureScope(ScopeMode::Ch1Ch2, 4, SETTLE_S);
    librador_capture_request req;
    req.trigger_channel = 1;
    req.level_v = 4.0; // above the 2.5 V peak
    req.timeout_s = 2;
    librador_capture_result res;
    const double t0 = nowSeconds();
    const int rc = librador_capture_around_trigger(&req, &res);
    ctx.measure("librador_capture_around_trigger result (-5: timed out)", "", rc, -5, -5, -5);
    ctx.measure("time to give up", "s", nowSeconds() - t0, 2.0, 2.0, 10.0);
}

void Suite::triggerDc(TestContext& ctx)
{
    DeviceSession& s = session();
    applyPsu(PSU_MIN_V);
    applySignal(1, SignalSpec::dc(1.5));
    applySignal(2, SignalSpec::off());
    s.configureScope(ScopeMode::Ch1Ch2, 4, SETTLE_S);
    librador_capture_request req;
    req.trigger_channel = 1;
    req.level_v = 1.5;
    req.hysteresis_v = 0.25;
    req.timeout_s = 2;
    librador_capture_result res;
    const int rc = librador_capture_around_trigger(&req, &res);
    ctx.measure("librador_capture_around_trigger result (-5: no trigger)", "", rc, -5, -5, -5);
}

// One frame's trace of `ch` judged at the trigger's marker: how far the first sample from
// the marker on is past the level, and the one before it short of it (both in the edge's
// direction, so neither is negative on a clean signal).
struct AtMarker
{
    double past = 0;
    double before = 0;
    bool filled = false; // the trace reaches both ends of the axis
};
static AtMarker readAtMarker(TestContext& ctx, int ch, const librador_view_request& axis, bool rising, double level)
{
    const double rate = librador_get_samples_per_second();
    std::vector<double> t, v;
    if (librador_get_view_analog(ch, axis.t_min, axis.t_max, rate, &t, &v) != 0 || t.empty())
        ctx.fail("librador returned no samples for CH" + std::to_string(ch));
    AtMarker m;
    m.filled = t.front() < axis.t_min + 2 / rate && t.back() > axis.t_max - 2 / rate;
    const size_t at = std::lower_bound(t.begin(), t.end(), axis.t_trigger - 0.5 / rate) - t.begin();
    if (at == 0 || at >= t.size())
        ctx.fail("the trigger's marker is not on the trace");
    const double sign = rising ? 1 : -1;
    m.past = sign * (v[at] - level);
    m.before = sign * (level - v[at - 1]);
    return m;
}

// The edge is on the level and at the marker in every frame, wherever the marker is and
// however little of the wave the axis shows: the 1 ms axis is shorter than an 831 Hz period.
// (The trigger used to fire past the level by its hysteresis, and only to look for an edge
// over one axis's length, which missed it in most frames of an axis shorter than a period.)
void Suite::viewTriggerPlacement(TestContext& ctx, double hz)
{
    for (int trig = 1; trig <= 2; trig++)
    {
        pauseSignals(ctx, trig, hz);
        const ViewGuard guard;
        for (const bool rising : {true, false})
            for (const double width : {0.001, 0.02, 1.0})
                for (const double place : {-0.4, 0.0, 0.4})
                {
                    const librador_view_request axis{-width / 2, width / 2, place * width, width / 2};
                    setViewTrigger(trig, rising, VIEW_TRIGGER_V, false);
                    int triggered = 0, filled = 0;
                    std::vector<double> past, before;
                    double least = 1e9;
                    for (int i = 0; i < VIEW_TRIGGER_FRAMES; i++)
                    {
                        triggered += nextViewFrame(ctx, axis).triggered ? 1 : 0;
                        const AtMarker m = readAtMarker(ctx, trig, axis, rising, VIEW_TRIGGER_V);
                        filled += m.filled ? 1 : 0;
                        past.push_back(m.past);
                        before.push_back(m.before);
                        least = std::min({least, m.past, m.before});
                    }
                    const std::string c = "CH" + std::to_string(trig) + (rising ? " rising" : " falling") + ", " +
                                          num(width * 1000) + " ms axis, marker at " + num(place * width * 1000) + " ms: ";
                    const std::string of = " (of " + std::to_string(VIEW_TRIGGER_FRAMES) + ")";
                    measureCount(ctx, c + "frames with a trigger" + of, triggered, VIEW_TRIGGER_FRAMES);
                    measureCount(ctx, c + "frames that fill the axis" + of, filled, VIEW_TRIGGER_FRAMES);
                    // A sine of 2 Vpp moves at most pi * 2 V * hz between samples.
                    const double step = M_PI * 2 * hz / librador_get_samples_per_second() + tol::TRIGGER_NOISE_V;
                    // Over the frames' median: one of the input's own spikes can land on a frame's edge.
                    const auto middle = [](std::vector<double>& v) {
                        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
                        return v[v.size() / 2];
                    };
                    ctx.measure(c + "sample at the marker, past the level by", "V", middle(past), 0, std::nullopt, step);
                    ctx.measure(c + "sample before it, short of the level by", "V", middle(before), 0, std::nullopt, step);
                    // the stored level is rounded to a gain-64 step, 1.4 mV
                    ctx.measure(c + "either one on the wrong side of the level", "V", least, 0, -0.002);
                }
    }
}

// A wave of a tenth of the input's range at gain 4 still holds the trace. (0.7 Vpp was the
// least that did.)
void Suite::viewTriggerSmallWave(TestContext& ctx, double hz)
{
    for (int trig = 1; trig <= 2; trig++)
    {
        session();
        applyPsu(PSU_MIN_V);
        const SignalSpec wave = SignalSpec::periodic(Wave::Sine, hz, VIEW_SMALL_VPP, 1.4);
        applySignal(1, trig == 1 ? wave : SignalSpec::off());
        applySignal(2, trig == 2 ? wave : SignalSpec::off());
        session().configureScope(ScopeMode::Ch1Ch2, 4, SETTLE_S);
        const ViewGuard guard;
        waitForRecord(ctx, 0.5);
        const librador_view_request axis{-0.005, 0.005, 0, 0.005};
        const std::string c = "CH" + std::to_string(trig) + ", ";
        // The level goes to the middle of the wave as it is measured.
        nextViewFrame(ctx, axis);
        const double level = traceLevels(ctx, trig, axis, c + "before");
        setViewTrigger(trig, true, level, false);
        int triggered = 0;
        for (int i = 0; i < VIEW_TRIGGER_FRAMES; i++)
            triggered += nextViewFrame(ctx, axis).triggered ? 1 : 0;
        traceLevels(ctx, trig, axis, c + "after");
        measureCount(ctx, c + num(VIEW_SMALL_VPP) + " Vpp: frames with a trigger (of " +
                              std::to_string(VIEW_TRIGGER_FRAMES) + ")", triggered, VIEW_TRIGGER_FRAMES);
    }
}

// What can be done with a single shot's record: the axis pans and zooms over it without
// moving it, the marker carries it along, and a new level goes to the edge beside the old one.
void Suite::viewTriggerRecord(TestContext& ctx, double hz)
{
    pauseSignals(ctx, 1, hz);
    const ViewGuard guard;
    const librador_view_request axis{-0.01, 0.01, 0, 0.01};
    setViewTrigger(1, false);
    for (int i = 0; i < 10; i++)
        nextViewFrame(ctx, axis);
    setViewTrigger(1, true);
    int frames = 0;
    bool shot = false;
    while (!shot && frames++ < 60)
        shot = nextViewFrame(ctx, axis).shot;
    ctx.measure("frames read before the shot was taken", "", frames, 1, 1, 10);
    const double rate = librador_get_samples_per_second();
    const auto read = [&](int ch, double from, double to) {
        std::vector<double> t, v;
        if (librador_get_view_analog(ch, from, to, rate, &t, &v) != 0)
            ctx.fail("librador returned no samples for CH" + std::to_string(ch));
        return v;
    };
    const std::vector<double> shown[2] = {read(1, -0.01, 0.01), read(2, -0.01, 0.01)};
    const double expected = 0.02 * rate;
    ctx.measure("samples shown at the shot, both sides of the marker", "", static_cast<double>(shown[0].size()), expected,
                expected - 2, expected + 2);

    nextViewFrame(ctx, {-0.3, -0.1, 0, -0.1}); // pan back
    ctx.measure("samples shown 100 to 300 ms before the shot", "", static_cast<double>(read(1, -0.3, -0.1).size()),
                0.2 * rate, 0.2 * rate - 2, 0.2 * rate + 2);
    nextViewFrame(ctx, axis);
    ctx.measureText("after panning away and back",
                    read(1, -0.01, 0.01) == shown[0] && read(2, -0.01, 0.01) == shown[1] ? "the same samples" : "moved",
                    "the same samples");

    const librador_view_request dragged{-0.01, 0.01, 0.004, 0.01};
    nextViewFrame(ctx, dragged);
    const AtMarker moved = readAtMarker(ctx, 1, dragged, true, VIEW_TRIGGER_V);
    const double step = M_PI * 2 * hz / rate + tol::TRIGGER_NOISE_V;
    ctx.measure("marker dragged by 4 ms: sample at the marker past the level", "V", moved.past, 0, -0.002, step);

    setViewTrigger(1, true, VIEW_TRIGGER_V + 0.4, true);
    updateView(ctx, dragged);
    const AtMarker raised = readAtMarker(ctx, 1, dragged, true, VIEW_TRIGGER_V + 0.4);
    ctx.measure("level raised by 0.4 V: sample at the marker past the new level", "V", raised.past, 0, -0.002, step);
    ctx.measureText("through all of this", pausedText(), "CH1 paused, CH2 paused");
}

// A single shot waits: neither input's own noise around the level may fire it.
void Suite::viewTriggerSteady(TestContext& ctx)
{
    session();
    applyPsu(PSU_MIN_V);
    for (int ch = 1; ch <= 2; ch++)
        applySignal(ch, SignalSpec::dc(1.5));
    session().configureScope(ScopeMode::Ch1Ch2, 4, SETTLE_S);
    for (int trig = 1; trig <= 2; trig++)
    {
        const ViewGuard guard;
        // the level on the input's own mean, where its noise crosses it all the time
        const librador_view_request axis{-0.01, 0.01, 0, 0.01};
        nextViewFrame(ctx, axis);
        const double mean = traceLevels(ctx, trig, axis, "CH" + std::to_string(trig) + ", before");
        setViewTrigger(trig, true, mean, true);
        int shots = 0;
        for (int i = 0; i < VIEW_STEADY_FRAMES && shots == 0; i++)
            shots += nextViewFrame(ctx, axis).shot ? 1 : 0;
        traceLevels(ctx, trig, axis, "CH" + std::to_string(trig) + ", after");
        measureCount(ctx, "CH" + std::to_string(trig) + ": single shots taken in " + std::to_string(VIEW_STEADY_FRAMES) +
                              " frames", shots, 0);
    }
}

// A single shot on one input pauses both at the shot, and both stay paused while a layout
// keeps reading the scope. (The fetch that took the shot paused the other input, and every
// fetch after it released that pause again: the trigger input stayed frozen and the other
// one ran on.) Then the way out: un-pausing the trigger input leaves the other one paused,
// and the next read takes a second shot, which moves the other input's frozen samples too.
void Suite::pauseSingleShot(TestContext& ctx, double hz)
{
    for (int trig = 1; trig <= 2; trig++)
    {
        const int other = trig == 1 ? 2 : 1;
        const std::string c = "single shot on CH" + std::to_string(trig) + ": ";
        const std::string both = "CH1 paused, CH2 paused";
        pauseSignals(ctx, trig, hz);
        const ViewGuard guard;
        std::vector<double> last[2];
        setViewTrigger(trig, false);
        const ViewFrames running = viewFrames(ctx, 10, {1, 2}, false, last);
        measureCount(ctx, c + "frames with an input paused while the trigger only runs (of 10)",
                     running.paused[0] + running.paused[1], 0);

        setViewTrigger(trig, true);
        int frames_to_shot = 0;
        while (!librador_get_paused(trig) && frames_to_shot < 60)
        {
            frames_to_shot++;
            nextViewFrame(ctx);
            last[0] = viewFetch(ctx, 1, false);
            last[1] = viewFetch(ctx, 2, false);
        }
        ctx.measure(c + "frames read before the shot was taken", "", frames_to_shot, 1, 1, 10);
        ctx.measureText(c + "after the read that took the shot", pausedText(), both);
        const std::vector<double> at_shot = last[other - 1];

        const ViewFrames held = viewFrames(ctx, PAUSE_FRAMES, {1, 2}, false, last);
        const std::string of = " (of " + std::to_string(PAUSE_FRAMES) + ")";
        measureCount(ctx, c + "frames after which CH" + std::to_string(trig) + " was still paused" + of,
                     held.paused[trig - 1], PAUSE_FRAMES);
        measureCount(ctx, c + "frames after which CH" + std::to_string(other) + " was still paused" + of,
                     held.paused[other - 1], PAUSE_FRAMES);
        measureCount(ctx, c + "frames in which CH" + std::to_string(trig) + "'s samples changed" + of,
                     held.changed[trig - 1], 0);
        measureCount(ctx, c + "frames in which CH" + std::to_string(other) + "'s samples changed" + of,
                     held.changed[other - 1], 0);

        setPauseBox(trig, false);
        ctx.measureText(c + "after un-pausing CH" + std::to_string(trig), pausedText(),
                        trig == 1 ? "CH1 running, CH2 paused" : "CH1 paused, CH2 running");
        nextViewFrame(ctx);
        viewFetch(ctx, 1, false);
        viewFetch(ctx, 2, false);
        ctx.measureText(c + "after the next read (a second shot)", pausedText(), both);
        ctx.measureText(c + "CH" + std::to_string(other) + "'s frozen samples moved to the second shot",
                        viewFetch(ctx, other, false) != at_shot ? "yes" : "no", "yes");
    }
}

// A trigger that keeps running on one input leaves a pause on the other alone: the paused
// input stays paused and keeps showing the same samples, and un-pausing it brings it back.
void Suite::pauseBesideTrigger(TestContext& ctx, double hz)
{
    for (int trig = 1; trig <= 2; trig++)
    {
        const int other = trig == 1 ? 2 : 1;
        const std::string c = "trigger on CH" + std::to_string(trig) + ", CH" + std::to_string(other) + " paused: ";
        pauseSignals(ctx, trig, hz);
        const ViewGuard guard;
        std::vector<double> last[2];
        setViewTrigger(trig, false);
        viewFrames(ctx, 10, {1, 2}, false, last);

        setPauseBox(other, true);
        ctx.measureText(c + "after the pause", pausedText(),
                        other == 1 ? "CH1 paused, CH2 running" : "CH1 running, CH2 paused");
        // The paused input's samples from here on are its frozen record, with nothing live to
        // compare against yet.
        last[other - 1].clear();
        const ViewFrames held = viewFrames(ctx, PAUSE_FRAMES, {1, 2}, false, last);
        const std::string of = " (of " + std::to_string(PAUSE_FRAMES) + ")";
        measureCount(ctx, c + "frames after which CH" + std::to_string(other) + " was still paused" + of,
                     held.paused[other - 1], PAUSE_FRAMES);
        measureCount(ctx, c + "frames in which CH" + std::to_string(other) + "'s samples changed (of " +
                              std::to_string(PAUSE_FRAMES - 1) + ")",
                     held.changed[other - 1], 0);
        measureCount(ctx, c + "frames after which CH" + std::to_string(trig) + " was paused" + of,
                     held.paused[trig - 1], 0);

        setPauseBox(other, false);
        const ViewFrames live = viewFrames(ctx, 10, {1, 2}, false, last);
        measureCount(ctx, c + "frames after which CH" + std::to_string(other) + " was paused once un-paused (of 10)",
                     live.paused[other - 1], 0);
        ctx.measure(c + "frames in which CH" + std::to_string(other) + "'s samples changed once un-paused (of 10)",
                    "", live.changed[other - 1], std::nullopt, 1);
    }
}

// The same with CH2 as the logic input, where reading CH1 used to release a pause on CH2
// with no trigger set at all. The QA rig wires nothing to the logic input, so its samples
// never change and only its pause is judged here.
void Suite::pauseScopeLogic(TestContext& ctx, double hz)
{
    session();
    applyPsu(PSU_MIN_V);
    const SignalOutput out = applySignal(1, SignalSpec::periodic(Wave::Sine, hz, 2, 0.5));
    applySignal(2, SignalSpec::off());
    if (librador_set_oscilloscope_gain(4) < 0)
        ctx.fail("the board rejected gain 4");
    const int rc = librador_set_device_mode(DEVICE_MODE_SCOPE_LOGIC);
    if (rc != 0)
        ctx.fail("the board rejected the scope + logic mode (code " + std::to_string(rc) + ")");
    std::this_thread::sleep_for(std::chrono::duration<double>(SETTLE_S));
    waitForRecord(ctx, VIEW_RECORD_S);
    ctx.measure("SG1 realised frequency", "Hz", out.frequency_hz);
    const ViewGuard guard;
    const std::string of = " (of " + std::to_string(PAUSE_FRAMES) + ")";
    std::vector<double> last[2];

    // no trigger, and only CH1 read
    viewFrames(ctx, 10, {1, 2}, true, last);
    setPauseBox(2, true);
    ctx.measureText("no trigger: after pausing CH2", pausedText(), "CH1 running, CH2 paused");
    ViewFrames held = viewFrames(ctx, PAUSE_FRAMES, {1}, true, last);
    measureCount(ctx, "no trigger, CH1 read: frames after which CH2 was still paused" + of, held.paused[1],
                 PAUSE_FRAMES);

    // a trigger running on CH1, and only CH2 read
    resetView();
    setViewTrigger(1, false);
    viewFrames(ctx, 10, {1, 2}, true, last);
    setPauseBox(2, true);
    last[1].clear(); // from here on CH2's samples are its frozen record
    held = viewFrames(ctx, PAUSE_FRAMES, {2}, true, last);
    measureCount(ctx, "trigger on CH1, CH2 read: frames after which CH2 was still paused" + of, held.paused[1],
                 PAUSE_FRAMES);
    // The frozen record must also be drawn in the same place every frame: CH1's trigger delay,
    // which changes from frame to frame, is not applied to a paused CH2. A record with no edge
    // in it looks the same wherever it is drawn, so on a rig with nothing wired to the logic
    // input there is nothing to judge, and the measurement says so.
    const bool has_edges = *std::min_element(last[1].begin(), last[1].end()) !=
                           *std::max_element(last[1].begin(), last[1].end());
    const std::string moved = "trigger on CH1, CH2 read: frames in which CH2's frozen samples moved (of " +
                              std::to_string(PAUSE_FRAMES - 1) + ")";
    if (has_edges)
        measureCount(ctx, moved, held.changed[1], 0);
    else
        ctx.measure(moved + ", not judged: the logic input shows no edges, so nothing could be seen to move", "",
                    held.changed[1]);

    // a single shot on CH1
    resetView();
    setViewTrigger(1, false);
    viewFrames(ctx, 10, {1, 2}, true, last);
    setViewTrigger(1, true);
    int frames_to_shot = 0;
    while (!librador_get_paused(1) && frames_to_shot < 60)
    {
        frames_to_shot++;
        nextViewFrame(ctx);
        last[0] = viewFetch(ctx, 1, false);
        last[1] = viewFetch(ctx, 2, true);
    }
    ctx.measure("single shot on CH1: frames read before the shot was taken", "", frames_to_shot, 1, 1, 10);
    ctx.measureText("single shot on CH1: after the read that took the shot", pausedText(), "CH1 paused, CH2 paused");
    held = viewFrames(ctx, PAUSE_FRAMES, {1, 2}, true, last);
    measureCount(ctx, "single shot on CH1: frames after which CH1 was still paused" + of, held.paused[0], PAUSE_FRAMES);
    measureCount(ctx, "single shot on CH1: frames after which CH2 was still paused" + of, held.paused[1], PAUSE_FRAMES);
    measureCount(ctx, "single shot on CH1: frames in which CH1's samples changed" + of, held.changed[0], 0);
}

// The 2237 Hz measure decides whether the transport is usable (gates_soak): its result is the
// condition the soak and the 831 Hz measure need. At 2237 Hz the triangle runs at twice the
// sine's frequency (4474 Hz), which tells the inputs apart; at 831 Hz both run at exactly
// 831 Hz and the wave shapes tell them apart.
void Suite::transportMeasure(TestContext& ctx, const std::string& t, double hz, bool gates_soak)
{
    if (!m_wiring_fault.empty())
    {
        if (gates_soak)
            m_runner.setCondition("transport_" + t, false, m_wiring_fault);
        ctx.fail(m_wiring_fault);
    }
    m_session.reset();
    m_session = std::make_unique<DeviceSession>(LIBRADOR_DEBUG_LOG, parseTransport(t), ScopeRateTier::T750);
    const std::string active = transportName(m_session->activeTransport());
    if (active != t)
    {
#ifdef __APPLE__
        const std::string reason = "librador runs only bulk on macOS (iso transports panic macOS 26's USB "
                                   "stack); asked for " + t + ", got " + active;
        if (gates_soak)
            m_runner.setCondition("transport_" + t, false, reason);
        ctx.skip(reason);
#else
        const std::string reason = "asked for transport " + t + " but librador used " + active;
        if (gates_soak)
            m_runner.setCondition("transport_" + t, false, reason);
        ctx.fail(reason);
#endif
    }
    ctx.measureText("transport", active, t);
    // Both inputs at once, with smooth waves: a square's edges couple into the
    // other input as single-sample spikes, and one landing on the sine's
    // mid-level crossing adds a false crossing (seen when this test ran at 2 kHz, which read as
    // 2990 Hz).
    const SignalSpec a = SignalSpec::periodic(Wave::Sine, hz, 2, 0.5);
    const SignalSpec b = SignalSpec::periodic(Wave::Triangle, hz == BASE_HZ ? 2 * hz : hz, 1.5, 0.8);
    const Capture c = measure(ctx, t, a, b);
    checkWave(ctx, "CH1", c, 1, t + ": SG1 " + a.text() + " -> CH1");
    checkWave(ctx, "CH2", c, 2, t + ": SG2 " + b.text() + " -> CH2");
    if (gates_soak)
        m_runner.setCondition("transport_" + t, true);
}

// A stream must come up right every time it is started, not only the first time. Each start
// opens a new session on the transport and measures both inputs at 831 Hz: a start whose
// endpoints are out of step, or whose frames are lost, reads a wrong frequency or a broken
// shape, as it does in hw.transport.<t>.measure_831hz.
void Suite::transportRestarts(TestContext& ctx, const std::string& t)
{
    const SignalSpec a = SignalSpec::periodic(Wave::Sine, ODD_HZ, 2, 0.5);
    const SignalSpec b = SignalSpec::periodic(Wave::Triangle, ODD_HZ, 1.5, 0.8);
    for (int start = 1; start <= TRANSPORT_RESTARTS; start++)
    {
        m_status("hw.transport." + t + ".restarts_831hz: start " + std::to_string(start) + " of " +
                 std::to_string(TRANSPORT_RESTARTS));
        m_session.reset();
        m_session = std::make_unique<DeviceSession>(LIBRADOR_DEBUG_LOG, parseTransport(t), ScopeRateTier::T750);
        const std::string label = "start " + std::to_string(start);
        ctx.measureText(label + ": transport", transportName(m_session->activeTransport()), t);
        // measure() records the start's lost or corrupt frames, which fail it.
        const Capture c = measure(ctx, t + "_start" + std::to_string(start), a, b);
        for (int ch = 1; ch <= 2; ch++)
        {
            const SignalOutput& out = c.out[ch - 1];
            const ChannelStats& stats = c.stats[ch - 1];
            const std::string name = label + ": CH" + std::to_string(ch);
            ctx.measure(name + " frequency", "Hz", stats.periodic ? stats.frequency_hz : NAN, out.frequency_hz,
                        out.frequency_hz * (1 - tol::FREQUENCY), out.frequency_hz * (1 + tol::FREQUENCY));
            // An input that came up flat is said to be flat, as in checkWave; nothing fits it.
            const double swing = out.v_max - out.v_min;
            ctx.measure(name + " swing", "Vpp", stats.vpp, swing, 0.1 * swing);
            if (stats.vpp < 0.1 * swing)
            {
                char flat[200];
                std::snprintf(flat, sizeof flat, "%s is flat at %.3f V where SG%d should drive %s between %.3f and %.3f V",
                              name.c_str(), stats.mean_v, ch, waveName(c.spec[ch - 1].wave), out.v_min, out.v_max);
                ctx.note(flat);
                continue;
            }
            const WaveFit fit = fitWave(c.spec[ch - 1].wave, out.frequency_hz, tol::FREQUENCY, c.samples(ch),
                                        c.window.sample_rate_hz, 0);
            ctx.measure(name + " shape residual", "fraction", fit.residual_fraction, std::nullopt, std::nullopt,
                        tol::shapeResidual(shapeLimit(c.spec[ch - 1].wave), swing));
        }
    }
}

void Suite::transportQuiet(TestContext& ctx, const std::string& t)
{
    m_session.reset();
    m_session = std::make_unique<DeviceSession>(LIBRADOR_DEBUG_LOG, parseTransport(t), ScopeRateTier::T750);
    ctx.measureText("transport", transportName(m_session->activeTransport()), t);
    applyPsu(PSU_MIN_V);
    applySignal(1, SignalSpec::off());
    applySignal(2, SignalSpec::off());
    m_session->configureScope(ScopeMode::Ch1Ch2, 64, SETTLE_S);
    // Both inputs clip to a constant code. Require enough validated frames
    // to trip the watchdog if the board were reporting no DMA progress.
    const SampleWindow w = m_session->acquire(3.0);
    ctx.measure("frames received intact", "", static_cast<double>(w.frames.ok), 3000, 2000);
    measureCount(ctx, "acquisition stalled", librador_acquisition_stalled(), 0);
}

void Suite::transportSoak(TestContext& ctx, const std::string& t)
{
    m_session.reset();
    m_session = std::make_unique<DeviceSession>(LIBRADOR_DEBUG_LOG, parseTransport(t), ScopeRateTier::T750);
    soak(ctx, t);
}

// The same soak on another rate tier, over the transport the app uses. hw.tier.<n>_831hz
// judges 66 ms of a stream; over iso6 tier 1000 lost 5% of its frames on a Windows laptop
// (firmware 0x0018, 2026-12-27) while every tester run passed it.
void Suite::tierSoak(TestContext& ctx, ScopeRateTier tier)
{
    m_session.reset();
    m_session = std::make_unique<DeviceSession>(LIBRADOR_DEBUG_LOG, UsbTransport::Auto, tier);
    // It goes when the test ends, passed or failed, so no later test runs on this tier.
    struct CloseSession
    {
        std::unique_ptr<DeviceSession>& session;
        ~CloseSession() { session.reset(); }
    } close_session{m_session};
    ctx.measureText("transport", transportName(m_session->activeTransport()));
    skipIfHubTooSlow(ctx, tier);
    soak(ctx, "tier" + scopeRateTierName(tier));
}

// Judges the session's stream. `t` names it in the progress lines and the files.
void Suite::soak(TestContext& ctx, const std::string& t)
{
    // 354.1 Hz and 1234.5 Hz have periods that are not a whole fraction of a
    // USB frame's samples (375 at the default tier, 500 at tier 1000), so a lost or repeated
    // frame shifts the waveform and shows up as a period anomaly even when no counter sees it.
    const SignalSpec a = SignalSpec::periodic(Wave::Sine, 354.1, 2, 0.5);
    const SignalSpec b = SignalSpec::periodic(Wave::Triangle, 1234.5, 1.5, 0.8);
    applyPsu(PSU_MIN_V);
    const SignalOutput out[2] = {applySignal(1, a), applySignal(2, b)};
    m_session->configureScope(ScopeMode::Ch1Ch2, 4, SETTLE_S);
    const bool check[2] = {true, true};
    // The stream is judged one window at a time and runs on between them, so after an
    // interruption the next window also shows whether the stream recovered by itself.
    const int allowed = m_machine.virtual_machine ? SOAK_INTERRUPTIONS_ALLOWED_VM : 0;
    const double expected_frames = std::round(SOAK_WINDOW_S * 1000);
    int clean = 0, interrupted = 0;
    bool broken = false;
    StreamCheckResult last; // recorded below: the window that completed the soak, or the one that ended it
    for (int window = 1; clean < m_soak_windows && interrupted <= allowed && !broken; window++)
    {
        const std::string label = "soak " + t + " window " + std::to_string(window);
        if (interrupted)
            // The window before was interrupted: the stream gets a moment to realign before
            // it is judged again.
            std::this_thread::sleep_for(std::chrono::duration<double>(SOAK_RECOVERY_S));
        try
        {
            last = runStreamCheck(*m_session, SOAK_WINDOW_S, check, 4,
                                  [&](const std::string& line) { m_status(label + ": " + line); });
        }
        catch (const std::runtime_error& e)
        {
            // The check gives up when the stream restarts or stops carrying the signals it
            // follows, which an interruption can cause. Where interruptions are allowed that
            // is one more of them; where the soak is over, it is the soak's error.
            interrupted++;
            if (interrupted > allowed)
                throw;
            ctx.note("window " + std::to_string(window) + " was interrupted: " + e.what());
            continue;
        }
        const bool ok = soakWindowClean(last, out);
        const std::string json_path = ctx.path("captures", "stream_test_w" + std::to_string(window) + ".json");
        {
            std::ofstream f(ctx.absolute(json_path), std::ios::binary | std::ios::trunc);
            JsonWriter json(f);
            json.beginObject();
            json.field("transport", transportName(m_session->activeTransport()));
            json.field("window", window);
            json.field("clean", ok);
            last.writeJson(json);
            json.endObject();
            json.finish();
        }
        ctx.artifact(json_path, "json", "stream check result, window " + std::to_string(window) +
                                            (ok ? " (clean)" : " (interrupted)"));
        if (ok)
        {
            clean++;
            continue;
        }
        interrupted++;
        const uint64_t lost = last.frames.bad_checksum + last.frames.dropped;
        broken = static_cast<double>(lost) > SOAK_BROKEN_LOSS * expected_frames;
        ctx.note("window " + std::to_string(window) + " was interrupted: " + std::to_string(lost) +
                 " frames lost or corrupt, longest pause " + num(std::round(last.max_stall_s * 1000) / 1000) + " s" +
                 (broken ? "; over " + num(SOAK_BROKEN_LOSS * 100) + "% of a window lost is a broken link, so the soak stopped"
                         : ""));
    }
    recordSoakWindow(ctx, last, out);
    ctx.measureText("machine", machineText());
    ctx.measure("clean " + num(SOAK_WINDOW_S) + " s windows", "", clean, m_soak_windows, m_soak_windows);
    ctx.measure("windows interrupted by lost, corrupt or late frames (a virtual machine is allowed " +
                    std::to_string(SOAK_INTERRUPTIONS_ALLOWED_VM) + ", real hardware none)",
                "", interrupted, 0, std::nullopt, allowed);
}

// Whether a window meets every limit recordSoakWindow sets, found by recording it into a
// scratch result.
bool Suite::soakWindowClean(const StreamCheckResult& r, const SignalOutput out[2])
{
    TestResult scratch;
    TestContext probe(scratch, m_out, std::string());
    recordSoakWindow(probe, r, out);
    return std::all_of(scratch.measurements.begin(), scratch.measurements.end(),
                       [](const Measurement& m) { return m.inLimits(); });
}

// One window's measurements, each with the limit a clean window meets.
void Suite::recordSoakWindow(TestContext& ctx, const StreamCheckResult& r, const SignalOutput out[2])
{
    const double expected_frames = std::round(SOAK_WINDOW_S * 1000);
    ctx.measure("frames received intact", "", static_cast<double>(r.frames.ok), expected_frames,
                std::round(expected_frames * 0.99));
    ctx.measure("frames with a bad checksum", "", static_cast<double>(r.frames.bad_checksum), 0, std::nullopt, 0);
    ctx.measure("frames dropped", "", static_cast<double>(r.frames.dropped), 0, std::nullopt, 0);
    ctx.measure("frames without a checksum record (iso meta lost; not an error)", "",
                static_cast<double>(r.frames.unvalidated));
    ctx.measure("delivered sample rate", "S/s", r.delivered_sample_rate_hz, r.sample_rate_hz,
                r.sample_rate_hz * (1 - tol::SAMPLE_RATE), r.sample_rate_hz * (1 + tol::SAMPLE_RATE));
    ctx.measure("longest pause in the stream", "s", r.max_stall_s, std::nullopt, std::nullopt, tol::MAX_STALL_S);
    for (const StreamContinuity& c : r.continuity)
    {
        const std::string chs = "CH" + std::to_string(c.channel);
        const double f = out[c.channel - 1].frequency_hz;
        ctx.measure(chs + " periods more than 5% off the median", "", static_cast<double>(c.anomalies), 0,
                    std::nullopt, 0);
        ctx.measure(chs + " largest period deviation", "fraction", c.max_period_deviation);
        ctx.measure(chs + " longest stretch repeating the samples of 2 ms before", "s", c.longest_repeat_s, 0,
                    std::nullopt, tol::MAX_REPEAT_S);
        ctx.measure(chs + " median frequency", "Hz", c.frequency_hz, f, f * (1 - tol::FREQUENCY),
                    f * (1 + tol::FREQUENCY));
        if (!c.anomaly_times_s.empty())
        {
            std::string times;
            for (size_t i = 0; i < std::min<size_t>(5, c.anomaly_times_s.size()); i++)
                times += (i ? ", " : "") + num(std::round(c.anomaly_times_s[i] * 1000) / 1000);
            ctx.note(chs + " first anomalies at " + times + " s");
        }
    }
}

// --- firmware round trip ---------------------------------------------------
std::string firmwareImage(unsigned v, unsigned variant)
{
    char name[64];
    std::snprintf(name, sizeof name, "firmware/labrafirm_%04X_%02u.hex", v, variant);
    return getResourcePath(name);
}

void Suite::firmwareRoundTrip(TestContext& ctx)
{
    if (m_calibration_stored)
        ctx.skip("the board stores calibration, which the DFU erase in a flash would wipe; the "
                 "QA never changes a board's calibration");
    m_session.reset();
    const std::string old_image = firmwareImage(0x0007, 2);
    const std::string bundled = firmwareImage(EXPECTED_FIRMWARE_VERSION, DEFINED_EXPECTED_VARIANT);
    const bool verbose = false;
    try
    {
        // 1. Down to 0x0007: librador reports 1 (flashed, but not the firmware it streams from).
        m_status("firmware.round_trip: flashing firmware 0x0007");
        {
            LibradorScope librador(&verbose, UsbTransport::Auto, ScopeRateTier::T750);
            const int connect = librador_connect();
            ctx.measure("before: connect result (0: current firmware)", "", connect, 0, 0, 0);
            const double t0 = nowSeconds();
            const int rc = librador_flash_firmware(old_image.c_str());
            ctx.measure("downgrade: flash time", "s", nowSeconds() - t0, std::nullopt, std::nullopt, 120);
            ctx.measure("downgrade: librador_flash_firmware result (1: runs other firmware)", "", rc, 1, 1, 1);
            ctx.measureText("downgrade: firmware after flashing",
                            boardFirmware(),
                            version(0x0007, 2));
        }
        // 2. Back to the bundled image, the way the app's flash dialog does it.
        m_status("firmware.round_trip: flashing the bundled firmware back");
        {
            LibradorScope librador(&verbose, UsbTransport::Auto, ScopeRateTier::T750);
            const int connect = librador_connect();
            ctx.measure("old firmware: connect result (1: other firmware)", "", connect, 1, 1, 1);
            const double t0 = nowSeconds();
            const int rc = librador_flash_firmware(bundled.c_str());
            ctx.measure("update: flash time", "s", nowSeconds() - t0, std::nullopt, std::nullopt, 120);
            ctx.measure("update: librador_flash_firmware result (0: current firmware)", "", rc, 0, 0, 0);
            ctx.measureText("update: firmware after flashing",
                            boardFirmware(),
                            version(EXPECTED_FIRMWARE_VERSION, DEFINED_EXPECTED_VARIANT));
        }
        // 3. The re-flashed board streams.
        m_status("firmware.round_trip: streaming from the re-flashed board");
        {
            DeviceSession s(false, UsbTransport::Auto, ScopeRateTier::T750);
            s.configureScope(ScopeMode::Ch1Ch2, 4, SETTLE_S);
            const SampleWindow w = s.acquire(0.05);
            ctx.measure("after update: USB frames received in 50 ms", "", static_cast<double>(w.frames.ok),
                        std::nullopt, 1);
        }
    }
    catch (...)
    {
        ensureBundledFirmware(ctx);
        throw;
    }
    ensureBundledFirmware(ctx);
}

// Whatever happened, leave the board on the bundled firmware.
void Suite::ensureBundledFirmware(TestContext& ctx)
{
    const bool verbose = false;
    LibradorScope librador(&verbose, UsbTransport::Auto, ScopeRateTier::T750);
    bool bootloader = false, gobindar = false;
    if (librador_device_present_ex(&bootloader, &gobindar) && !bootloader && !gobindar &&
        librador_connect() == 0)
        return;
    const std::string bundled = firmwareImage(EXPECTED_FIRMWARE_VERSION, DEFINED_EXPECTED_VARIANT);
    ctx.note("the board was not on the bundled firmware after the round trip; flashing it back");
    const int rc = bootloader ? librador_bootloader_recover(bundled.c_str())
                              : librador_flash_firmware(bundled.c_str());
    if (rc != 0)
        ctx.fail("BOARD LEFT OFF THE BUNDLED FIRMWARE (recovery returned " + std::to_string(rc) +
                 "): it needs the Labrador app's flash dialog or `labrador-cli update-firmware` "
                 "before further use");
}

// Every hardware test and the firmware round trip, in the suite's fixed order, with the
// parameters of a run at `level`. A test that establishes a condition says so here
// (provide), because the plan adds a selected test's prerequisites from these declarations
// before anything runs; the Runner refuses a condition set by a test that does not declare it.
std::vector<HwTest> Suite::catalogue(Level level)
{
    std::vector<HwTest> tests;
    const auto provide = [&tests](const std::string& id, const std::string& title, const std::vector<std::string>& needs,
                                  const std::vector<std::string>& provides, TestFn fn) {
        const std::string group = id.rfind("firmware.", 0) == 0 ? "firmware" : "hw";
        tests.push_back({TestSpec{id, group, title, needs, provides}, std::move(fn)});
    };
    const auto add = [&provide](const std::string& id, const std::string& title, const std::vector<std::string>& needs,
                                TestFn fn) { provide(id, title, needs, {}, std::move(fn)); };
    const int soak_windows = soakWindows(level);
    const std::string soak_length = soak_windows == 1 ? "a " + num(SOAK_WINDOW_S) + " s stream"
                                                      : std::to_string(soak_windows) + " streams of " +
                                                            num(SOAK_WINDOW_S) + " s";

    const std::vector<std::string> board = {"board"};
    // "board" first, so a missing board is what an unmet test reports.
    const std::vector<std::string> sg1 = {"board", "sg1_ch1"}, sg2 = {"board", "sg2_ch2"},
                                   both = {"board", "sg1_ch1", "sg2_ch2"};

    provide("hw.board.present", "A Labrador board is attached, running the firmware this release needs", {}, board,
            [](Suite& s, TestContext& c) { s.boardPresent(c); });
    for (int ch = 1; ch <= 2; ch++)
        provide("hw.wiring.sg" + std::to_string(ch),
                "SG" + std::to_string(ch) + " is looped back to scope input CH" + std::to_string(ch) + " and nowhere else",
                board, {"sg" + std::to_string(ch) + "_ch" + std::to_string(ch)},
                [ch](Suite& s, TestContext& c) { s.wiring(c, ch); });
    for (int ch = 1; ch <= 2; ch++)
        add("hw.noise.ch" + std::to_string(ch),
            "CH" + std::to_string(ch) + " noise floor with the generators parked (gain 4)", board,
            [ch](Suite& s, TestContext& c) { s.noise(c, ch); });
    for (int ch = 1; ch <= 2; ch++)
    {
        for (const Wave w : WAVES)
        {
            add("hw.siggen.ch" + std::to_string(ch) + "." + waveName(w) + "_2237hz",
                "SG" + std::to_string(ch) + " " + waveName(w) + ", 2237 Hz, 0.5-2.5 V: frequency, levels and shape on CH" +
                    std::to_string(ch),
                ch == 1 ? sg1 : sg2, [ch, w](Suite& s, TestContext& c) { s.wave(c, ch, w, BASE_HZ); });
            add("hw.siggen.ch" + std::to_string(ch) + "." + waveName(w) + "_831hz",
                "SG" + std::to_string(ch) + " " + waveName(w) + ", 831 Hz, 0.5-2.5 V: frequency, levels and shape on CH" +
                    std::to_string(ch),
                ch == 1 ? sg1 : sg2, [ch, w](Suite& s, TestContext& c) { s.wave(c, ch, w, ODD_HZ); });
        }
        add("hw.siggen.ch" + std::to_string(ch) + ".sine_6vpp_x3",
            "SG" + std::to_string(ch) + " 6 Vpp 2237 Hz sine through the x3 output stage (PSU raised to 8 V)",
            ch == 1 ? sg1 : sg2, [ch](Suite& s, TestContext& c) { s.bigSine(c, ch, BASE_HZ); });
        add("hw.siggen.ch" + std::to_string(ch) + ".sine_6vpp_x3_831hz",
            "SG" + std::to_string(ch) + " 6 Vpp 831 Hz sine through the x3 output stage (PSU raised to 8 V)",
            ch == 1 ? sg1 : sg2, [ch](Suite& s, TestContext& c) { s.bigSine(c, ch, ODD_HZ); });
    }
    add("hw.supply.steady_831hz",
        "The app holds the supply at 8 V for 3 s: no top of a 6.5 V, 831 Hz wave on either generator is cut off", both,
        [](Suite& s, TestContext& c) { s.supply(c, SupplyUse::Steady); });
    add("hw.supply.repeated_831hz",
        "Asking the board again for the supply voltage it has does not disturb it: no 831 Hz wave is cut off", both,
        [](Suite& s, TestContext& c) { s.supply(c, SupplyUse::Repeated); });
    add("hw.supply.slider_831hz",
        "The app's supply slider moves from 8 V to 9 V and back: no top of a 6.5 V, 831 Hz wave is cut off", both,
        [](Suite& s, TestContext& c) { s.supply(c, SupplyUse::Slider); });
    add("hw.supply.highest_831hz",
        "The app holds the supply at 12 V with both generators up to 9 V for 3 s: no top of an 831 Hz wave is cut off", both,
        [](Suite& s, TestContext& c) { s.supply(c, SupplyUse::Highest); });
    add("hw.siggen.dc_levels", "DC levels 0.25-6 V on both generators read back on both inputs", both,
        [](Suite& s, TestContext& c) { s.dcLevels(c); });
    for (const double g : {0.5, 1.0, 2.0, 4.0, 8.0, 16.0, 32.0, 64.0})
    {
        add("hw.gain.x" + idNum(g), "Scope gain x" + num(g) + ": a 2237 Hz sine filling most of the range reads back right on both inputs",
            both, [g](Suite& s, TestContext& c) { s.gain(c, g, BASE_HZ); });
        add("hw.gain.x" + idNum(g) + "_831hz",
            "Scope gain x" + num(g) + ": an 831 Hz sine filling most of the range reads back right on both inputs", both,
            [g](Suite& s, TestContext& c) { s.gain(c, g, ODD_HZ); });
    }
    // From 113 Hz up each point is chosen by the frequency the generator really makes, so that
    // a lost USB frame moves the waveform by a good part of a period (checkLostFrameShift
    // holds them to it). The round figures they replaced (1, 2, 5, 10, 20 and 50 kHz) are
    // all realised within a sample or two of a whole number of periods per frame. The top
    // point was 49487 Hz while librador held the generators to 512 kSa/s; at 1 MSa/s it is
    // realised as exactly 50 kHz (20 samples of 48 ticks), and 44527 Hz as 44526.9 Hz (22
    // samples of 49 ticks), a shift of 0.53.
    for (const double f : {10.0, 50.0, 113.0, 354.1, 1250.0, 1789.0, 5477.0, 10477.0, 19433.0, 44527.0})
    {
        add("hw.sweep.f" + idNum(f) + "hz", "Frequency sweep: " + num(f) + " Hz sine on each generator in turn, frequency, levels and shape",
            both, [f](Suite& s, TestContext& c) { s.sweep(c, f); });
    }
    for (const double f : {113.0, ODD_HZ, BASE_HZ, 5477.0, 10477.0, 19433.0, 44527.0, 62500.0})
    {
        add("hw.network.f" + idNum(f) + "hz",
            "Network analyser: the gain it reads at " + num(f) + " Hz, with the other generator as a network of known gain",
            both, [f](Suite& s, TestContext& c) { s.network(c, f); });
    }
    add("hw.mode.scope1", "Scope mode scope1 (CH1 only, 375 kS/s at the default tier) with a 2237 Hz sine", sg1,
        [](Suite& s, TestContext& c) { s.modeScope1(c, BASE_HZ); });
    add("hw.mode.scope1_831hz", "Scope mode scope1 (CH1 only, 375 kS/s at the default tier) with an 831 Hz sine", sg1,
        [](Suite& s, TestContext& c) { s.modeScope1(c, ODD_HZ); });
    add("hw.mode.scope1_fast", "Scope mode scope1-fast (CH1 only, 750 kS/s at the default tier) with a 10477 Hz sine", sg1,
        [](Suite& s, TestContext& c) { s.modeFast(c, 10477); });
    add("hw.mode.scope1_fast_831hz", "Scope mode scope1-fast (CH1 only, 750 kS/s at the default tier) with an 831 Hz sine", sg1,
        [](Suite& s, TestContext& c) { s.modeFast(c, ODD_HZ); });
    for (const ScopeRateTier tier : {ScopeRateTier::T500, ScopeRateTier::T1000})
    {
        const std::string t = scopeRateTierName(tier);
        add("hw.tier." + t + "_831hz",
            "Rate tier " + t + ": both channels at 831 Hz (sine on CH1, triangle on CH2), then CH1 alone in "
            "the fast mode, at the tier's sample rates",
            both, [tier](Suite& s, TestContext& c) { s.tierModes(c, tier); });
        if (tier == ScopeRateTier::T1000)
            add("hw.tier." + t + ".soak",
                "Rate tier " + t + ": " + soak_length + " with no lost, corrupt or late frames, over the app's own "
                "transport",
                both, [tier](Suite& s, TestContext& c) { s.tierSoak(c, tier); });
    }
    for (const Wave w : {Wave::Sine, Wave::Square})
        for (int src = 1; src <= 2; src++)
            add("hw.isolation.sg" + std::to_string(src) + "_to_ch" + std::to_string(src == 1 ? 2 : 1) + "." +
                    waveName(w),
                std::string("Crosstalk from a 6 Vpp ") + waveName(w) + " on SG" + std::to_string(src) + " into the idle input",
                both, [src, w](Suite& s, TestContext& c) { s.isolation(c, src, w); });
    for (const double f : {BASE_HZ, ODD_HZ})
    {
        const std::string sfx = f == BASE_HZ ? "" : "_831hz";
        const std::string hz = f == BASE_HZ ? "2237 Hz" : "831 Hz";
        add("hw.trigger.ch1_rising" + sfx, "Trigger: CH1 rising through 1.5 V on a " + hz + " sine", sg1,
            [f](Suite& s, TestContext& c) { s.trigger(c, 1, true, 1.5, Wave::Sine, f); });
        add("hw.trigger.ch1_falling" + sfx, "Trigger: CH1 falling through 1.0 V on a " + hz + " sine", sg1,
            [f](Suite& s, TestContext& c) { s.trigger(c, 1, false, 1.0, Wave::Sine, f); });
        add("hw.trigger.ch2_rising_square" + sfx, "Trigger: CH2 rising through 1.5 V on a " + hz + " square", sg2,
            [f](Suite& s, TestContext& c) { s.trigger(c, 2, true, 1.5, Wave::Square, f); });
        add("hw.trigger.ch2_falling_triangle" + sfx, "Trigger: CH2 falling through 2.0 V on a " + hz + " triangle", sg2,
            [f](Suite& s, TestContext& c) { s.trigger(c, 2, false, 2.0, Wave::Triangle, f); });
        add("hw.trigger.placement" + sfx,
            "Trigger window placement on a " + hz + " sine: all-post, mostly-pre and long windows", sg1,
            [f](Suite& s, TestContext& c) { s.triggerPlacement(c, f); });
    }
    add("hw.trigger.timeout_unreachable", "A trigger level above the signal times out cleanly", sg1,
        [](Suite& s, TestContext& c) { s.triggerTimeout(c); });
    add("hw.trigger.no_false_trigger_on_dc", "A DC level on the trigger level does not trigger on noise", sg1,
        [](Suite& s, TestContext& c) { s.triggerDc(c); });
    for (const double f : {BASE_HZ, ODD_HZ})
    {
        const std::string sfx = f == BASE_HZ ? "" : "_831hz";
        const std::string sine = f == BASE_HZ ? "a 2237 Hz sine" : "an 831 Hz sine";
        add("hw.view_trigger.placement" + sfx,
            "View trigger: the edge of " + sine + " is on the level and at the marker in every frame, on 1 ms to 1 s axes",
            both, [f](Suite& s, TestContext& c) { s.viewTriggerPlacement(c, f); });
        add("hw.view_trigger.small_wave" + sfx, "View trigger: " + sine + " of 0.5 Vpp at gain 4 triggers in every frame",
            both, [f](Suite& s, TestContext& c) { s.viewTriggerSmallWave(c, f); });
        add("hw.view_trigger.record" + sfx,
            "View trigger: the record of a single shot on " + sine + " pans, follows the marker and takes a new level", both,
            [f](Suite& s, TestContext& c) { s.viewTriggerRecord(c, f); });
        add("hw.pause.single_shot" + sfx,
            "Pause: a single shot of the view trigger on " + sine + " freezes both inputs, and they stay frozen",
            both, [f](Suite& s, TestContext& c) { s.pauseSingleShot(c, f); });
        add("hw.pause.beside_trigger" + sfx,
            "Pause: an input paused while the view trigger runs on the other (" + sine + ") stays paused", both,
            [f](Suite& s, TestContext& c) { s.pauseBesideTrigger(c, f); });
        add("hw.pause.scope_logic" + sfx,
            "Pause: with CH2 as the logic input, its pause holds through reads, a trigger and a single shot on CH1 (" +
                sine + ")",
            sg1, [f](Suite& s, TestContext& c) { s.pauseScopeLogic(c, f); });
    }
    add("hw.view_trigger.steady", "View trigger: the noise of a steady input on the level takes no single shot", both,
        [](Suite& s, TestContext& c) { s.viewTriggerSteady(c); });
    // The transport tests need the board and not hw.wiring's conditions: those are measured over
    // the default transport, and when that one is the broken transport these tests are what
    // shows it. Each measures both loopbacks over its own transport (and stops on a wiring
    // fault hw.wiring was able to establish, m_wiring_fault).
    for (const char* t : TRANSPORTS)
    {
        const std::string ts = t;
        provide("hw.transport." + ts + ".measure",
                "USB transport " + ts + ": connects and measures a 2237 Hz sine on CH1 and a 4474 Hz triangle on CH2",
                board, {"transport_" + ts},
                [ts](Suite& s, TestContext& c) { s.transportMeasure(c, ts, BASE_HZ, true); });
        add("hw.transport." + ts + ".measure_831hz",
            "USB transport " + ts + ": an 831 Hz sine on CH1 and an 831 Hz triangle on CH2",
            {"board", "transport_" + ts},
            [ts](Suite& s, TestContext& c) { s.transportMeasure(c, ts, ODD_HZ, false); });
        add("hw.transport." + ts + ".quiet",
            "USB transport " + ts + " keeps acquiring with both generators off at 64x",
            {"board", "transport_" + ts},
            [ts](Suite& s, TestContext& c) { s.transportQuiet(c, ts); });
        add("hw.transport." + ts + ".restarts_831hz",
            "USB transport " + ts + ": " + std::to_string(TRANSPORT_RESTARTS) +
                " streams started one after another all come up clean, with 831 Hz on both inputs",
            {"board", "transport_" + ts},
            [ts](Suite& s, TestContext& c) { s.transportRestarts(c, ts); });
        add("hw.transport." + ts + ".soak",
            "USB transport " + ts + ": " + soak_length + " with no lost, corrupt or late frames",
            {"board", "transport_" + ts}, [ts](Suite& s, TestContext& c) { s.transportSoak(c, ts); });
    }
    add("firmware.round_trip", "Flash firmware 0x0007, then the bundled image back, through the DFU bootloader",
        {"board"}, [](Suite& s, TestContext& c) { s.firmwareRoundTrip(c); });
    return tests;
}

void Suite::declareConditions(Runner& runner)
{
    runner.declareCondition("board", "no usable board (see hw.board.present)", true);
    for (const char* c : {"sg1_ch1", "sg2_ch2"})
        runner.declareCondition(c, std::string("hw.wiring did not confirm the ") + c + " loopback", true);
    for (const char* t : TRANSPORTS)
        runner.declareCondition(std::string("transport_") + t,
                                std::string("hw.transport.") + t + ".measure did not pass", false);
}

void Suite::startIteration()
{
    m_session.reset();
    m_calibration_stored = false;
    m_wiring_fault.clear();
}

void Suite::run(const std::vector<PlannedTest>& planned)
{
    for (const PlannedTest& p : planned)
    {
        const auto it = std::find_if(m_tests.begin(), m_tests.end(),
                                     [&p](const HwTest& t) { return t.spec.id == p.test.id; });
        if (it == m_tests.end())
            throw std::logic_error("the plan holds " + p.test.id + ", which is not a hardware or firmware test");
        m_status(p.test.id);
        const TestFn& fn = it->fn;
        m_runner.run(p.test, [this, &fn](TestContext& c) { fn(*this, c); });
    }
    // The next phase, or the app, opens its own session.
    m_session.reset();
}

void Suite::judgeLive(TestContext& ctx, const std::string& when, const LiveSignals& live)
{
    Capture c;
    c.gain = live.gain;
    const int channels = live.ch2 ? 2 : 1;
    for (int ch = 1; ch <= channels; ch++)
    {
        c.spec[ch - 1] = live.sg[ch - 1];
        // What librador last sent the generator, which is what the board should be playing.
        SignalOutput& out = c.out[ch - 1];
        const int rc = librador_get_signal_gen_output(ch, &out.frequency_hz, &out.v_min, &out.v_max);
        if (rc != 0)
            throw std::runtime_error("cannot read back SG" + std::to_string(ch) + "'s setting (code " +
                                     std::to_string(rc) + ")");
    }
    capture(ctx, when, c, LIVE_WINDOW_S);
    for (int ch = 1; ch <= channels; ch++)
    {
        const std::string label = when + ": CH" + std::to_string(ch);
        checkDacLevels(ctx, when + ": SG" + std::to_string(ch), c.spec[ch - 1], c.out[ch - 1]);
        checkWave(ctx, label, c, ch, label + ", SG" + std::to_string(ch) + " " + c.spec[ch - 1].text());
    }
}

void Suite::judgeLivePeak(TestContext& ctx, const std::string& when, double gain)
{
    SignalOutput out;
    const int rc = librador_get_signal_gen_output(1, &out.frequency_hz, &out.v_min, &out.v_max);
    if (rc != 0)
        throw std::runtime_error("cannot read back SG1's setting (code " + std::to_string(rc) + ")");
    const SampleWindow w = DeviceSession::acquire(LIVE_WINDOW_S);
    const double per_period = w.sample_rate_hz / out.frequency_hz;
    std::vector<double> peaks;
    for (size_t k = 0; (k + 1) * per_period <= static_cast<double>(w.ch1.size()); k++)
        peaks.push_back(*std::max_element(w.ch1.begin() + static_cast<size_t>(k * per_period),
                                          w.ch1.begin() + static_cast<size_t>((k + 1) * per_period)));
    std::nth_element(peaks.begin(), peaks.begin() + peaks.size() / 2, peaks.end());
    const double allowed = tol::level(out.v_max, gain);
    ctx.measure(when + ": CH1 median peak of a wave that needs the raised supply", "V", peaks[peaks.size() / 2],
                out.v_max, out.v_max - allowed, out.v_max + allowed);
}

std::vector<TestSpec> specsOfGroup(Level level, const std::string& group)
{
    std::vector<TestSpec> specs;
    for (const HwTest& t : Suite::catalogue(level))
        if (t.spec.group == group)
            specs.push_back(t.spec);
    return specs;
}
} // namespace

std::vector<TestSpec> hardwareTestSpecs(Level level)
{
    return specsOfGroup(level, "hw");
}

std::vector<TestSpec> firmwareTestSpecs(Level level)
{
    return specsOfGroup(level, "firmware");
}

struct HardwareTests::Impl
{
    Suite suite;
};

HardwareTests::HardwareTests(Runner& runner, std::string out_dir, Level level,
                             std::function<void(const std::string&)> status)
    : m_impl(new Impl{Suite(runner, std::move(out_dir), level, std::move(status))})
{
    Suite::declareConditions(runner);
}

HardwareTests::~HardwareTests() = default;

void HardwareTests::startIteration()
{
    m_impl->suite.startIteration();
}

void HardwareTests::run(const std::vector<PlannedTest>& planned)
{
    m_impl->suite.run(planned);
}

void HardwareTests::judgeLive(TestContext& ctx, const std::string& when, const LiveSignals& live)
{
    m_impl->suite.judgeLive(ctx, when, live);
}

void HardwareTests::judgeLivePeak(TestContext& ctx, const std::string& when, double gain)
{
    m_impl->suite.judgeLivePeak(ctx, when, gain);
}
} // namespace autoqa
