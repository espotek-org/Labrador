#include "autoqa/HwTests.h"

#include "autoqa/Environment.h"
#include "autoqa/Plot.h"
#include "autoqa/ProcessMemory.h"
#include "autoqa/Tolerances.h"
#include "platform/paths.h"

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
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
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
const Wave WAVES[] = {Wave::Sine, Wave::Square, Wave::Triangle, Wave::Sawtooth};
// The waveform tests run at 2237 Hz and again at exactly 831 Hz (owner's requirement, a hard
// constraint: every waveform test has an 831 Hz version). The scope streams 375 kS/s in 1 ms
// USB frames of 375 samples, and a frequency whose period divides that frame evenly (500 Hz,
// 1 kHz, 2 kHz) repeats exactly every frame, so a frame that librador back-fills with the
// previous one, or an endpoint a frame out of step, reads exactly like a clean capture. Both
// frequencies here are incommensurate with the frame: 2237 Hz is prime and 167.635 samples a
// period, and 831 Hz is 451.26 samples a period, so a dropped, repeated or shifted frame shows
// up as a kink, a step, a wrong pulse width or a wrong cycle count. Two are kept because they
// sit on either side of the frame length (several periods a frame against more than a frame a
// period) and the 831 Hz battery is a hard constraint of its own.
constexpr double BASE_HZ = 2237;
constexpr double ODD_HZ = 831.0;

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

// --- exploration: the state space and its walks (HwTests.h, explore.*) ----------------

// Each step settles for SETTLE_S, then judges a window this long (41 periods at 831 Hz).
constexpr double EXPLORE_WINDOW_S = 0.05;
// A step that found a fault looks again this much later without changing anything, which
// tells a disturbance that clears by itself from a stream that stays wrong.
constexpr double EXPLORE_RECHECK_S = 0.5;
// A test stops starting steps after this long; the QA server stops a low-priority run at 50 min.
constexpr double EXPLORE_BUDGET_S = 40 * 60;
// Loose on purpose: a stream that lost or misplaced frames reads far off, and the exact
// figures go in the step log for the analysis.
constexpr double EXPLORE_FREQUENCY_TOL = 0.02;
// A lost, repeated or shifted frame at 831 Hz makes one period 0.83 or 0.17 of a period
// long or short. Up to gain 16 the crossings are clean enough to judge this; above, noise
// near the crossing detector's hysteresis can add a crossing, so it is only recorded.
constexpr double EXPLORE_PERIOD_TOL = 0.05;
constexpr double EXPLORE_PERIOD_JUDGED_MAX_GAIN = 16;
constexpr size_t EXPLORE_SAVED_WINDOWS = 20;
constexpr double EXPLORE_MEMORY_GROWTH_MB = 50;
constexpr int EXPLORE_MAX_STEPS = 20000;

// The app's device modes, in the order its Inputs control lists them (InputsControl.hpp),
// and which scope inputs carry analog samples to judge. In the logic and multimeter modes
// the stream is judged by its frame counters alone.
struct ExploreMode
{
    int device_mode;
    const char* name;
    bool analog_ch1;
    bool analog_ch2;
};
const ExploreMode EXPLORE_MODES[] = {
    {2, "scope2", true, true},          {0, "scope1", true, false}, {6, "scope1-750k", true, false},
    {1, "scope1-logic2", true, false}, {3, "logic1", false, false}, {4, "logic2", false, false},
    {7, "multimeter", false, false},
};
constexpr int EXPLORE_MODE_COUNT = 7;
// Each generator runs at one of two frequencies chosen for their sample counts: 831 Hz uses
// librador's full 512 samples and 2237 Hz 446, and a new sample count makes the board
// rebuild its DMA (where the CH2 fault of 29 Nov 2026 lived). Both show a lost frame.
const double EXPLORE_FREQS[] = {ODD_HZ, BASE_HZ};

// One state of the walk, as indexes into the mode, transport, gain and frequency lists.
struct ExploreNode
{
    int mode = 0;
    int transport = 0;
    int gain = 0;
    int f1 = 0;
    int f2 = 0;
};

std::string transportLabel(UsbTransport t)
{
    switch (t)
    {
    case UsbTransport::Iso6: return "iso6";
    case UsbTransport::Iso1: return "iso1";
    case UsbTransport::Bulk: return "bulk";
    case UsbTransport::Auto: return "auto";
    }
    throw std::logic_error("transportLabel: not a transport");
}

// This platform's stream states. macOS has bulk alone (librador's rule); a 32-bit build
// walks three gains, the ends and the middle, to keep its slower VMs' tour short.
struct ExploreSpace
{
    std::vector<UsbTransport> transports;
    std::vector<double> gains;

    static constexpr int COORDS = 5; // mode, transport, gain, SG1 frequency, SG2 frequency

    int dims(int c) const
    {
        switch (c)
        {
        case 0: return EXPLORE_MODE_COUNT;
        case 1: return static_cast<int>(transports.size());
        case 2: return static_cast<int>(gains.size());
        case 3:
        case 4: return 2;
        }
        throw std::logic_error("ExploreSpace::dims: no coordinate " + std::to_string(c));
    }
    static int& coord(ExploreNode& n, int c)
    {
        switch (c)
        {
        case 0: return n.mode;
        case 1: return n.transport;
        case 2: return n.gain;
        case 3: return n.f1;
        case 4: return n.f2;
        }
        throw std::logic_error("ExploreSpace::coord: no coordinate " + std::to_string(c));
    }
    int size() const
    {
        int n = 1;
        for (int c = 0; c < COORDS; c++)
            n *= dims(c);
        return n;
    }
    // Every state has this many one-action transitions out (and in).
    int degree() const
    {
        int d = 0;
        for (int c = 0; c < COORDS; c++)
            d += dims(c) - 1;
        return d;
    }
    int index(ExploreNode n) const
    {
        int i = 0;
        for (int c = 0; c < COORDS; c++)
            i = i * dims(c) + coord(n, c);
        return i;
    }
    ExploreNode node(int i) const
    {
        ExploreNode n;
        for (int c = COORDS - 1; c >= 0; c--)
        {
            coord(n, c) = i % dims(c);
            i /= dims(c);
        }
        return n;
    }
    // The k-th transition out of state i: one coordinate changed, coordinates in order and
    // the new values ascending.
    int neighbour(int i, int k) const
    {
        ExploreNode n = node(i);
        for (int c = 0; c < COORDS; c++)
        {
            const int alternatives = dims(c) - 1;
            if (k < alternatives)
            {
                int& v = coord(n, c);
                v = k < v ? k : k + 1;
                return index(n);
            }
            k -= alternatives;
        }
        throw std::logic_error("ExploreSpace::neighbour: state " + std::to_string(i) + " has no transition " +
                               std::to_string(k));
    }
    std::string label(ExploreNode n) const
    {
        char text[96];
        std::snprintf(text, sizeof text, "%s/%s/x%g/%g/%g", EXPLORE_MODES[n.mode].name,
                      transportLabel(transports[n.transport]).c_str(), gains[n.gain], EXPLORE_FREQS[n.f1],
                      EXPLORE_FREQS[n.f2]);
        return text;
    }
    // The gain index nearest 4, the suite's usual gain, for the soaks.
    int usualGain() const
    {
        for (size_t i = 0; i < gains.size(); i++)
            if (gains[i] == 4)
                return static_cast<int>(i);
        throw std::logic_error("ExploreSpace: gain 4 is not in the list");
    }
};

ExploreSpace exploreSpace()
{
    ExploreSpace s;
#ifdef __APPLE__
    s.transports = {UsbTransport::Bulk};
#else
    s.transports = {UsbTransport::Iso6, UsbTransport::Iso1, UsbTransport::Bulk};
#endif
    if (sizeof(void*) == 4)
        s.gains = {0.5, 4, 64};
    else
        s.gains = {0.5, 1, 2, 4, 8, 16, 32, 64};
    return s;
}

// An Euler circuit from node 0 through every edge of a strongly connected graph whose
// nodes all have `degree` edges out and as many in, which holds for every walk here (each
// is a product of complete graphs): the nodes in order, nodes * degree + 1 of them.
// Hierholzer's algorithm, deterministic, so every run of a build walks the same circuit.
std::vector<int> eulerCircuit(int nodes, int degree, const std::function<int(int, int)>& neighbour)
{
    std::vector<int> next(static_cast<size_t>(nodes), 0), stack{0}, circuit;
    circuit.reserve(static_cast<size_t>(nodes) * static_cast<size_t>(degree) + 1);
    while (!stack.empty())
    {
        const int u = stack.back();
        if (next[u] < degree)
            stack.push_back(neighbour(u, next[u]++));
        else
        {
            circuit.push_back(u);
            stack.pop_back();
        }
    }
    std::reverse(circuit.begin(), circuit.end());
    if (circuit.size() != static_cast<size_t>(nodes) * static_cast<size_t>(degree) + 1)
        throw std::logic_error("eulerCircuit: " + std::to_string(circuit.size() - 1) + " edges walked of " +
                               std::to_string(nodes * degree) + ": the graph is not Eulerian");
    return circuit;
}

// The tour: every one-action transition between this platform's stream states, once.
const std::vector<int>& tourCircuit()
{
    static const std::vector<int> circuit = [] {
        const ExploreSpace s = exploreSpace();
        std::vector<int> c = eulerCircuit(s.size(), s.degree(), [&s](int u, int k) { return s.neighbour(u, k); });
        for (size_t i = 1; i < c.size(); i++)
        {
            ExploreNode a = s.node(c[i - 1]), b = s.node(c[i]);
            int changed = 0;
            for (int k = 0; k < ExploreSpace::COORDS; k++)
                changed += ExploreSpace::coord(a, k) != ExploreSpace::coord(b, k);
            if (changed != 1)
                throw std::logic_error("tourCircuit: step " + std::to_string(i) + " changes " + std::to_string(changed) +
                                       " settings, not one");
        }
        return c;
    }();
    return circuit;
}

// A complete graph's every ordered pair, as a circuit through its n values.
std::vector<int> completeCircuit(int n)
{
    return eulerCircuit(n, n - 1, [](int u, int k) { return k < u ? k : k + 1; });
}

// What an id asks for (HwTests.h has the grammar).
struct ExploreRequest
{
    std::string kind; // tour | soak | flash | edges
    std::string soak; // transport | mode | sglen
    int from = 0;
    int to = 0;
    int count = 0;
};

std::vector<std::string> splitDots(const std::string& s)
{
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;)
    {
        const size_t dot = s.find('.', start);
        parts.push_back(s.substr(start, dot == std::string::npos ? std::string::npos : dot - start));
        if (dot == std::string::npos)
            return parts;
        start = dot + 1;
    }
}

ExploreRequest parseExploreId(const std::string& id)
{
    const auto bad = [&id](const std::string& why) {
        return UsageError("exploration test '" + id + "': " + why);
    };
    const auto number = [&](const std::string& text, int lo, int hi) {
        const bool digits = !text.empty() && text.size() <= 6 &&
                            std::all_of(text.begin(), text.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
        const int v = digits ? std::stoi(text) : -1;
        if (v < lo || v > hi)
            throw bad("'" + text + "' is not a whole number from " + std::to_string(lo) + " to " + std::to_string(hi));
        return v;
    };
    const std::vector<std::string> p = splitDots(id);
    if (p.size() < 2 || p[0] != "explore")
        throw bad("not of the form explore.<kind>...");
    ExploreRequest r;
    r.kind = p[1];
    if (r.kind == "tour")
    {
        const int edges = static_cast<int>(tourCircuit().size()) - 1;
        const size_t dash = p.size() == 3 ? p[2].find('-') : std::string::npos;
        if (dash == std::string::npos)
            throw bad("a tour is explore.tour.<from>-<to>");
        r.from = number(p[2].substr(0, dash), 0, edges - 1);
        r.to = number(p[2].substr(dash + 1), r.from + 1, edges);
        if (r.to - r.from > EXPLORE_MAX_STEPS)
            throw bad("at most " + std::to_string(EXPLORE_MAX_STEPS) + " edges in one test");
    }
    else if (r.kind == "soak")
    {
        if (p.size() != 4 || (p[2] != "transport" && p[2] != "mode" && p[2] != "sglen"))
            throw bad("a soak is explore.soak.<transport|mode|sglen>.<reps>");
        r.soak = p[2];
        if (r.soak == "transport" && exploreSpace().transports.size() < 2)
            throw bad("this platform has a single USB transport (librador runs only bulk on macOS)");
        r.count = number(p[3], 1, 1000);
    }
    else if (r.kind == "flash")
    {
        if (p.size() != 3)
            throw bad("a flash soak is explore.flash.<n>");
        r.count = number(p[2], 1, 200);
    }
    else if (r.kind == "edges")
    {
        if (p.size() != 2)
            throw bad("the boundary probes are explore.edges");
    }
    else if (r.kind == "quiet")
    {
        // QA only (finding F6).
        if (p.size() != 3)
            throw bad("the quiet starts are explore.quiet.<rounds>");
        r.count = number(p[2], 1, 20);
    }
    else
        throw bad("unknown kind '" + r.kind + "' (tour, soak, flash or edges)");
    return r;
}

// A soak's walk: every ordered pair of one kind of setting, `reps` times over, from the
// suite's usual state (both inputs at 831 Hz, gain 4). The mode soak moves to the next
// transport after each round, so it covers each mode change on every transport.
std::vector<ExploreNode> soakWalk(const ExploreSpace& s, const std::string& kind, int reps)
{
    ExploreNode base;
    base.gain = s.usualGain();
    std::vector<ExploreNode> walk{base};
    for (int r = 0; r < reps; r++)
    {
        if (kind == "transport")
        {
            const std::vector<int> c = completeCircuit(static_cast<int>(s.transports.size()));
            for (size_t i = 1; i < c.size(); i++)
            {
                ExploreNode n = base;
                n.transport = c[i];
                walk.push_back(n);
            }
        }
        else if (kind == "mode")
        {
            ExploreNode n = base;
            n.transport = r % static_cast<int>(s.transports.size());
            if (n.transport != walk.back().transport)
                walk.push_back(n);
            const std::vector<int> c = completeCircuit(EXPLORE_MODE_COUNT);
            for (size_t i = 1; i < c.size(); i++)
            {
                n.mode = c[i];
                walk.push_back(n);
            }
        }
        else if (kind == "sglen")
        {
            // Both generators' sample counts, as a product of two complete graphs.
            const std::vector<int> c = eulerCircuit(4, 2, [](int u, int k) { return k == 0 ? u ^ 1 : u ^ 2; });
            for (size_t i = 1; i < c.size(); i++)
            {
                ExploreNode n = base;
                n.f1 = c[i] & 1;
                n.f2 = (c[i] >> 1) & 1;
                walk.push_back(n);
            }
        }
        else
            throw std::logic_error("soakWalk: unknown kind " + kind);
    }
    return walk;
}

// What changed between two states, for the step log: "mode", "transport", "gain", "sg1",
// "sg2", joined with + when more than one did.
std::string changeKind(const ExploreNode& a, const ExploreNode& b)
{
    std::string kind;
    const auto add = [&kind](bool changed, const char* name) {
        if (changed)
            kind += (kind.empty() ? "" : "+") + std::string(name);
    };
    add(a.mode != b.mode, "mode");
    add(a.transport != b.transport, "transport");
    add(a.gain != b.gain, "gain");
    add(a.f1 != b.f1, "sg1");
    add(a.f2 != b.f2, "sg2");
    return kind.empty() ? "none" : kind;
}

std::string jsonText(const std::string& s)
{
    std::string out = "\"";
    for (const char ch : s)
    {
        if (ch == '"' || ch == '\\')
            out += std::string("\\") + ch;
        else if (static_cast<unsigned char>(ch) < 0x20)
        {
            char esc[8];
            std::snprintf(esc, sizeof esc, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(ch)));
            out += esc;
        }
        else
            out += ch;
    }
    return out + "\"";
}

std::string jsonNumber(double v)
{
    if (!std::isfinite(v))
        return "null";
    char text[32];
    std::snprintf(text, sizeof text, "%.7g", v);
    return text;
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

  private:
    // --- helpers ---------------------------------------------------------
    DeviceSession& session()
    {
        if (!m_session)
            m_session = std::make_unique<DeviceSession>(LIBRADOR_DEBUG_LOG, UsbTransport::Auto);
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
        c.window = s.acquire(seconds);
        const double lsb = scopeLsbVolts(gain);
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
                                     sg1.text() + ", SG2 " + sg2.text() + ", gain " + num(gain) + ")");
        // Every capture fails on a lost or corrupt frame, whatever else it checks: librador
        // fills a lost frame with a repeat, so the window no longer holds what the inputs saw.
        // A check that only looks at a swing or a level can still pass on such a window (the
        // wiring test did, with 28 of 64 frames lost).
        const FrameStats& f = c.window.frames;
        ctx.measure(name + ": USB frames lost or corrupt in the window (of " +
                        std::to_string(f.ok + f.dropped + f.bad_checksum) + ")",
                    "", static_cast<double>(f.dropped + f.bad_checksum), 0, std::nullopt, 0);
        return c;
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
        const std::string png = ctx.path("plots", file + ".png");
        plot.save(ctx.absolute(png));
        ctx.artifact(png, "png", label + ": captured waveform (blue), best fit (red) and expected (green dashed)");
    }

    // --- tests -------------------------------------------------------------
    void boardPresent(TestContext& ctx);
    void wiring(TestContext& ctx, int ch);
    void noise(TestContext& ctx, int ch);
    void wave(TestContext& ctx, int ch, Wave w, double hz);
    void bigSine(TestContext& ctx, int ch, double hz);
    void dcLevels(TestContext& ctx);
    void gain(TestContext& ctx, double g, double hz);
    void sweep(TestContext& ctx, double f);
    void modeScope1(TestContext& ctx, double hz);
    void mode750k(TestContext& ctx, double hz);
    void isolation(TestContext& ctx, int src, Wave w);
    void trigger(TestContext& ctx, int ch, bool rising, double level, Wave w, double hz);
    void triggerPlacement(TestContext& ctx, double hz);
    void triggerTimeout(TestContext& ctx);
    void triggerDc(TestContext& ctx);
    void transportMeasure(TestContext& ctx, const std::string& t, double hz, bool gates_soak);
    void transportRestarts(TestContext& ctx, const std::string& t);
    void transportSoak(TestContext& ctx, const std::string& t);
    bool soakWindowClean(const StreamCheckResult& r, const SignalOutput out[2]);
    void recordSoakWindow(TestContext& ctx, const StreamCheckResult& r, const SignalOutput out[2]);
    void firmwareRoundTrip(TestContext& ctx);
    void ensureBundledFirmware(TestContext& ctx);

    // --- exploration (HwTests.h, explore.*) ------------------------------
    // The state the board was last brought to, and what the generators output there.
    struct ExploreLive
    {
        bool open = false; // false: the next step sets everything up in a new session
        ExploreNode node;
        SignalOutput out[2];
        double psu_v = 0;
    };
    // One look at the stream in a state.
    struct ExploreCheck
    {
        std::vector<std::string> faults;
        FrameStats frames;
        bool judged[2] = {false, false};
        ChannelStats stats[2];
        double period_deviation[2] = {NAN, NAN};
        SampleWindow window; // empty in the modes judged by frame counters alone
        bool ok() const { return faults.empty(); }
    };
    void explore(TestContext& ctx, const std::string& id);
    SignalSpec exploreSignal(int ch, const ExploreNode& n) const;
    // Brings the board to `to`: everything, in a new session, when `fresh` or when the
    // transport changes; otherwise only what differs, the way the app's controls do it.
    void exploreApply(const ExploreNode& to, bool fresh);
    ExploreCheck exploreCheck(const ExploreNode& n);
    void exploreWalk(TestContext& ctx, const std::string& id, const std::vector<ExploreNode>& walk);
    void exploreFlash(TestContext& ctx, const std::string& id, int n);
    void exploreEdges(TestContext& ctx, const std::string& id);
    void exploreQuiet(TestContext& ctx, const std::string& id, int rounds);

    ExploreSpace m_space = exploreSpace();
    ExploreLive m_explore;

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
    ctx.measureText("firmware", version(librador_get_device_firmware_version(),
                                        librador_get_device_firmware_variant()),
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

void Suite::modeScope1(TestContext& ctx, double hz)
{
    const SignalSpec spec = SignalSpec::periodic(Wave::Sine, hz, 2, 0.5);
    const Capture c = measure(ctx, "scope1", spec, SignalSpec::off(), 4, ScopeMode::Ch1);
    ctx.measure("sample rate", "S/s", c.window.sample_rate_hz, 375000, 375000, 375000);
    ctx.measureText("CH2 streamed", c.window.ch2.empty() ? "no" : "yes", "no");
    checkWave(ctx, "CH1", c, 1, "scope1: SG1 " + spec.text() + " -> CH1");
}

void Suite::mode750k(TestContext& ctx, double hz)
{
    const SignalSpec spec = SignalSpec::periodic(Wave::Sine, hz, 2, 0.5);
    const Capture c = measure(ctx, "scope1_750k", spec, SignalSpec::off(), 4, ScopeMode::Ch1Fast);
    ctx.measure("sample rate", "S/s", c.window.sample_rate_hz, 750000, 750000, 750000);
    ctx.measureText("CH2 streamed", c.window.ch2.empty() ? "no" : "yes", "no");
    checkWave(ctx, "CH1", c, 1, "scope1-750k: SG1 " + spec.text() + " -> CH1");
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
    m_session = std::make_unique<DeviceSession>(LIBRADOR_DEBUG_LOG, parseTransport(t));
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
        m_session = std::make_unique<DeviceSession>(LIBRADOR_DEBUG_LOG, parseTransport(t));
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

void Suite::transportSoak(TestContext& ctx, const std::string& t)
{
    m_session.reset();
    m_session = std::make_unique<DeviceSession>(LIBRADOR_DEBUG_LOG, parseTransport(t));
    // 354.1 Hz and 1234.5 Hz have periods that are not a whole fraction of the
    // 375-sample USB frame, so a lost or repeated frame shifts the waveform and
    // shows up as a period anomaly even when no counter sees it.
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
            json.field("transport", t);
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
            LibradorScope librador(&verbose, UsbTransport::Auto);
            const int connect = librador_connect();
            ctx.measure("before: connect result (0: current firmware)", "", connect, 0, 0, 0);
            const double t0 = nowSeconds();
            const int rc = librador_flash_firmware(old_image.c_str());
            ctx.measure("downgrade: flash time", "s", nowSeconds() - t0, std::nullopt, std::nullopt, 120);
            ctx.measure("downgrade: librador_flash_firmware result (1: runs other firmware)", "", rc, 1, 1, 1);
            ctx.measureText("downgrade: firmware after flashing",
                            version(librador_get_device_firmware_version(), librador_get_device_firmware_variant()),
                            version(0x0007, 2));
        }
        // 2. Back to the bundled image, the way the app's flash dialog does it.
        m_status("firmware.round_trip: flashing the bundled firmware back");
        {
            LibradorScope librador(&verbose, UsbTransport::Auto);
            const int connect = librador_connect();
            ctx.measure("old firmware: connect result (1: other firmware)", "", connect, 1, 1, 1);
            const double t0 = nowSeconds();
            const int rc = librador_flash_firmware(bundled.c_str());
            ctx.measure("update: flash time", "s", nowSeconds() - t0, std::nullopt, std::nullopt, 120);
            ctx.measure("update: librador_flash_firmware result (0: current firmware)", "", rc, 0, 0, 0);
            ctx.measureText("update: firmware after flashing",
                            version(librador_get_device_firmware_version(), librador_get_device_firmware_variant()),
                            version(EXPECTED_FIRMWARE_VERSION, DEFINED_EXPECTED_VARIANT));
        }
        // 3. The re-flashed board streams.
        m_status("firmware.round_trip: streaming from the re-flashed board");
        {
            DeviceSession s(false, UsbTransport::Auto);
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
    LibradorScope librador(&verbose, UsbTransport::Auto);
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

// --- exploration -------------------------------------------------------------
void Suite::explore(TestContext& ctx, const std::string& id)
{
    const ExploreRequest r = parseExploreId(id);
    ctx.measureText("machine", machineText());
    if (r.kind == "tour")
    {
        const std::vector<int>& circuit = tourCircuit();
        ctx.measure("states in this platform's tour", "", m_space.size());
        ctx.measure("transitions in this platform's tour", "", static_cast<double>(circuit.size() - 1));
        std::vector<ExploreNode> walk;
        for (int i = r.from; i <= r.to; i++)
            walk.push_back(m_space.node(circuit[static_cast<size_t>(i)]));
        exploreWalk(ctx, id, walk);
    }
    else if (r.kind == "soak")
        exploreWalk(ctx, id, soakWalk(m_space, r.soak, r.count));
    else if (r.kind == "flash")
        exploreFlash(ctx, id, r.count);
    else if (r.kind == "edges")
        exploreEdges(ctx, id);
    else if (r.kind == "quiet")
        exploreQuiet(ctx, id, r.count);
    else
        throw std::logic_error("explore: unhandled kind " + r.kind);
}

// SG1 a sine and SG2 a triangle, filling most of the input range at the state's gain.
SignalSpec Suite::exploreSignal(int ch, const ExploreNode& n) const
{
    const SignalSpec g = gainSignal(m_space.gains[n.gain], EXPLORE_FREQS[ch == 1 ? n.f1 : n.f2]);
    return SignalSpec::periodic(ch == 1 ? Wave::Sine : Wave::Triangle, g.frequency_hz, g.vpp, g.base_v);
}

void Suite::exploreApply(const ExploreNode& to, bool fresh)
{
    const SignalSpec s1 = exploreSignal(1, to), s2 = exploreSignal(2, to);
    const double psu = psuFor(s1, s2);
    const double gain = m_space.gains[to.gain];
    const int mode = EXPLORE_MODES[to.mode].device_mode;
    const auto setGain = [gain] {
        if (librador_set_oscilloscope_gain(gain) < 0)
            throw std::runtime_error("the board rejected gain " + num(gain));
    };
    const auto setMode = [mode] {
        const int rc = librador_set_device_mode(mode);
        if (rc != 0)
            throw std::runtime_error("the board rejected device mode " + std::to_string(mode) + " (code " +
                                     std::to_string(rc) + ")");
    };
    if (fresh || !m_explore.open || !m_session || m_explore.node.transport != to.transport)
    {
        m_explore.open = false;
        m_session.reset();
        m_session = std::make_unique<DeviceSession>(LIBRADOR_DEBUG_LOG, m_space.transports[to.transport]);
        applyPsu(psu);
        m_explore.out[0] = applySignal(1, s1);
        m_explore.out[1] = applySignal(2, s2);
        setGain();
        setMode();
    }
    else
    {
        const ExploreNode& from = m_explore.node;
        const bool sg1 = from.gain != to.gain || from.f1 != to.f1;
        const bool sg2 = from.gain != to.gain || from.f2 != to.f2;
        // The output stage runs off the PSU: raise it before a bigger signal, lower it after a smaller one.
        if (psu > m_explore.psu_v)
            applyPsu(psu);
        if (sg1)
            m_explore.out[0] = applySignal(1, s1);
        if (sg2)
            m_explore.out[1] = applySignal(2, s2);
        if (psu < m_explore.psu_v)
            applyPsu(psu);
        if (from.gain != to.gain)
            setGain(); // within the running stream, as the app's gain control does
        if (from.mode != to.mode)
            setMode();
    }
    m_explore.node = to;
    m_explore.psu_v = psu;
    m_explore.open = true;
    std::this_thread::sleep_for(std::chrono::duration<double>(SETTLE_S));
}

Suite::ExploreCheck Suite::exploreCheck(const ExploreNode& n)
{
    ExploreCheck c;
    const ExploreMode& m = EXPLORE_MODES[n.mode];
    const double gain = m_space.gains[n.gain];
    if (m.analog_ch1)
    {
        c.window = m_session->acquire(EXPLORE_WINDOW_S);
        c.frames = c.window.frames;
        const double lsb = scopeLsbVolts(gain);
        for (int ch = 1; ch <= 2; ch++)
        {
            if (ch == 2 && !m.analog_ch2)
                continue;
            const std::string chs = "CH" + std::to_string(ch);
            const std::vector<double>& y = ch == 1 ? c.window.ch1 : c.window.ch2;
            if (y.empty())
            {
                c.faults.push_back(chs + " delivered no samples in mode " + m.name);
                continue;
            }
            c.judged[ch - 1] = true;
            const ChannelStats& st = c.stats[ch - 1] = analyseChannel(y, c.window.sample_rate_hz, lsb);
            const SignalOutput& out = m_explore.out[ch - 1];
            const double swing = out.v_max - out.v_min;
            if (!st.periodic)
            {
                c.faults.push_back(chs + " carries no periodic signal (" + num(st.vpp) + " Vpp around " +
                                   num(st.mean_v) + " V) where SG" + std::to_string(ch) + " drives " +
                                   num(out.frequency_hz) + " Hz");
                continue;
            }
            const double rel = std::fabs(st.frequency_hz - out.frequency_hz) / out.frequency_hz;
            if (rel > EXPLORE_FREQUENCY_TOL)
                c.faults.push_back(chs + " reads " + num(st.frequency_hz) + " Hz where SG" + std::to_string(ch) +
                                   " makes " + num(out.frequency_hz) + " Hz");
            const double dev = std::max(st.period_max_s * out.frequency_hz - 1, 1 - st.period_min_s * out.frequency_hz);
            c.period_deviation[ch - 1] = dev;
            if (dev > EXPLORE_PERIOD_TOL && gain <= EXPLORE_PERIOD_JUDGED_MAX_GAIN)
                c.faults.push_back("a period on " + chs + " is " + num(std::round(dev * 1000) / 10) +
                                   "% off (a lost, repeated or misplaced frame)");
            if (st.vpp < 0.5 * swing || st.vpp > 1.5 * swing + 4 * lsb)
                c.faults.push_back(chs + " swings " + num(st.vpp) + " Vpp where SG" + std::to_string(ch) + " drives " +
                                   num(swing) + " Vpp");
        }
    }
    else
    {
        const FrameStats before = FrameStats::now();
        std::this_thread::sleep_for(std::chrono::duration<double>(2 * EXPLORE_WINDOW_S));
        c.frames = FrameStats::now().since(before);
        if (c.frames.ok < 50)
            c.faults.push_back("only " + std::to_string(c.frames.ok) + " intact USB frames arrived in " +
                               num(2 * EXPLORE_WINDOW_S) + " s in mode " + m.name);
    }
    if (c.frames.dropped || c.frames.bad_checksum)
        c.faults.push_back(std::to_string(c.frames.dropped) + " USB frames lost and " +
                           std::to_string(c.frames.bad_checksum) + " corrupt in the window");
    return c;
}

void Suite::exploreWalk(TestContext& ctx, const std::string& id, const std::vector<ExploreNode>& walk)
{
    const auto member = [](const char* key, const std::string& body) { return std::string(",\"") + key + "\":" + body; };
    const std::string rel = ctx.path("explore", "steps.jsonl");
    std::ofstream steps(ctx.absolute(rel), std::ios::binary | std::ios::trunc);
    if (!steps)
        throw std::runtime_error("cannot create " + rel);
    ctx.artifact(rel, "jsonl", "every step: the transition, what the stream showed and the verdict");
    const double t0 = nowSeconds();
    const uint64_t mem0 = residentBytes();
    std::map<std::string, int> faults_by_kind;
    int faults = 0, errors = 0, cleared_recheck = 0, cleared_reopen = 0, stayed = 0;
    size_t saved = 0, run = 0;
    std::vector<double> step_s;
    std::vector<std::string> first_faults;
    m_explore.open = false;
    for (size_t i = 0; i < walk.size(); i++)
    {
        if (nowSeconds() - t0 > EXPLORE_BUDGET_S)
        {
            ctx.note("stopped at step " + std::to_string(i) + " of " + std::to_string(walk.size()) + ": the " +
                     num(EXPLORE_BUDGET_S / 60) + " min budget ran out");
            break;
        }
        const ExploreNode& to = walk[i];
        const std::string kind = i == 0 ? "start" : changeKind(walk[i - 1], to);
        const double s0 = nowSeconds();
        double apply_s = NAN;
        ExploreCheck check;
        std::string error;
        try
        {
            exploreApply(to, i == 0);
            apply_s = nowSeconds() - s0;
            check = exploreCheck(to);
        }
        catch (const std::runtime_error& e)
        {
            // librador refused a setting or the stream stalled: recorded as this step's fault,
            // and the recovery below starts a new session.
            error = e.what();
            errors++;
        }
        const bool fault = !error.empty() || !check.ok();
        std::string recheck = "null", reopen = "null", recheck_faults = "[]";
        if (fault)
        {
            faults++;
            faults_by_kind[kind]++;
            if (first_faults.size() < 5)
                first_faults.push_back("step " + std::to_string(i) + " (" + kind + " to " + m_space.label(to) +
                                       "): " + (error.empty() ? check.faults.front() : error));
            if (!check.window.ch1.empty() && saved < EXPLORE_SAVED_WINDOWS)
            {
                saved++;
                const std::string csv = ctx.path("captures", "step" + std::to_string(i) + ".csv");
                std::ofstream out(ctx.absolute(csv), std::ios::binary | std::ios::trunc);
                writeSamplesCsv(out, check.window.ch1, check.window.ch2, check.window.sample_rate_hz, 0);
            }
            // Does it clear by itself (a disturbance) or stay wrong (a fault of the running stream)?
            bool cleared = false;
            if (error.empty())
            {
                std::this_thread::sleep_for(std::chrono::duration<double>(EXPLORE_RECHECK_S));
                try
                {
                    const ExploreCheck again = exploreCheck(to);
                    cleared = again.ok();
                    std::string list;
                    for (const std::string& f : again.faults)
                        list += (list.empty() ? "" : ",") + jsonText(f);
                    recheck_faults = "[" + list + "]";
                }
                catch (const std::runtime_error& e)
                {
                    recheck_faults = "[" + jsonText(std::string("error: ") + e.what()) + "]";
                }
                recheck = cleared ? "true" : "false";
                if (cleared)
                    cleared_recheck++;
            }
            if (!cleared)
            {
                // A new session in the same state. If even that fails the board is gone, and
                // the exception ends the test with what the log already holds.
                exploreApply(to, true);
                const bool ok = exploreCheck(to).ok();
                reopen = ok ? "true" : "false";
                if (ok)
                    cleared_reopen++;
                else
                    stayed++;
            }
        }
        const double total_s = nowSeconds() - s0;
        step_s.push_back(total_s);
        run++;

        std::string line = "{\"i\":" + std::to_string(i) + ",\"t\":" + jsonNumber(s0 - t0) +
                           ",\"kind\":" + jsonText(kind) + ",\"to\":" + jsonText(m_space.label(to)) +
                           ",\"apply_s\":" + jsonNumber(apply_s) + ",\"step_s\":" + jsonNumber(total_s) +
                           ",\"active_transport\":" +
                           (m_session ? jsonText(transportName(m_session->activeTransport())) : "null") +
                           ",\"frames\":{\"ok\":" + std::to_string(check.frames.ok) +
                           ",\"bad_checksum\":" + std::to_string(check.frames.bad_checksum) +
                           ",\"dropped\":" + std::to_string(check.frames.dropped) +
                           ",\"unvalidated\":" + std::to_string(check.frames.unvalidated) + "}" +
                           ",\"rss_mb\":" + jsonNumber(static_cast<double>(residentBytes()) / (1024.0 * 1024.0));
        for (int ch = 1; ch <= 2; ch++)
        {
            const char* key = ch == 1 ? "ch1" : "ch2";
            if (!check.judged[ch - 1])
            {
                line += member(key, "null");
                continue;
            }
            const ChannelStats& st = check.stats[ch - 1];
            const SignalOutput& out = m_explore.out[ch - 1];
            line += member(key,
                              "{\"f\":" + jsonNumber(st.periodic ? st.frequency_hz : NAN) +
                                  ",\"expect_f\":" + jsonNumber(out.frequency_hz) + ",\"vpp\":" + jsonNumber(st.vpp) +
                                  ",\"expect_vpp\":" + jsonNumber(out.v_max - out.v_min) +
                                  ",\"mean\":" + jsonNumber(st.mean_v) +
                                  ",\"period_dev\":" + jsonNumber(check.period_deviation[ch - 1]) + "}");
        }
        std::string list;
        for (const std::string& f : check.faults)
            list += (list.empty() ? "" : ",") + jsonText(f);
        line += ",\"faults\":[" + list + "],\"error\":" + (error.empty() ? "null" : jsonText(error)) +
                ",\"recheck_ok\":" + recheck + ",\"recheck_faults\":" + recheck_faults + ",\"reopen_ok\":" + reopen +
                "}\n";
        steps << line;
        steps.flush();
        if (fault || i % 10 == 0)
            m_status(id + ": step " + std::to_string(i + 1) + " of " + std::to_string(walk.size()) + ", " +
                     std::to_string(faults) + " with a fault");
    }
    const uint64_t mem1 = residentBytes();
    std::vector<double> sorted = step_s;
    std::sort(sorted.begin(), sorted.end());
    ctx.measure("steps planned (the first sets up the starting state)", "", static_cast<double>(walk.size()));
    ctx.measure("steps run", "", static_cast<double>(run), static_cast<double>(walk.size()));
    ctx.measure("steps with a fault after settling", "", faults, 0, std::nullopt, 0);
    for (const auto& [kind, n] : faults_by_kind)
        ctx.measure("faults after a " + kind + " step", "", n);
    ctx.measure("faults that were an error (a setting refused, or the stream stalled)", "", errors);
    ctx.measure("faults gone on a second look " + num(EXPLORE_RECHECK_S) + " s later", "", cleared_recheck);
    ctx.measure("faults cleared by a new session in the same state", "", cleared_reopen);
    ctx.measure("faults still there in a new session", "", stayed);
    if (!sorted.empty())
    {
        ctx.measure("median step time", "s", sorted[sorted.size() / 2]);
        ctx.measure("slowest step", "s", sorted.back());
    }
    ctx.measure("resident memory at the start", "MB", static_cast<double>(mem0) / 1e6);
    ctx.measure("resident memory growth over the walk", "MB",
                (static_cast<double>(mem1) - static_cast<double>(mem0)) / 1e6, std::nullopt, std::nullopt,
                EXPLORE_MEMORY_GROWTH_MB);
    for (const std::string& f : first_faults)
        ctx.note(f);
}

// Firmware round trips, as firmware.round_trip does one, each recorded and judged; the board
// goes back to the bundled image after a failed one before the next starts.
void Suite::exploreFlash(TestContext& ctx, const std::string& id, int n)
{
    if (m_calibration_stored)
        ctx.skip("the board stores calibration, which the DFU erase in a flash would wipe; the "
                 "QA never changes a board's calibration");
    m_session.reset();
    m_explore.open = false;
    const std::string rel = ctx.path("explore", "flashes.jsonl");
    std::ofstream log(ctx.absolute(rel), std::ios::binary | std::ios::trunc);
    if (!log)
        throw std::runtime_error("cannot create " + rel);
    ctx.artifact(rel, "jsonl", "every round trip: each flash's result and time, and the stream afterwards");
    const std::string old_image = firmwareImage(0x0007, 2);
    const std::string bundled = firmwareImage(EXPECTED_FIRMWARE_VERSION, DEFINED_EXPECTED_VARIANT);
    const bool verbose = false;
    const double t0 = nowSeconds();
    int faults = 0, run = 0;
    // The first window is the one judged. The later ones are data only, taken in the same
    // session without changing anything, to see whether a stream that comes up corrupt after a
    // flash clears by itself as the firmware's clock servo re-locks.
    const std::array<double, 5> look_at_s = {SETTLE_S, 1, 2, 5, 10};
    struct Look
    {
        double t;
        FrameStats frames;
    };
    const auto windowClean = [](const FrameStats& f) { return f.ok != 0 && !f.dropped && !f.bad_checksum; };
    std::array<int, look_at_s.size()> clean_at{};
    int signal_looks = 0, clean_with_signal = 0, clean_quiet_again = 0;
    try
    {
        for (int k = 1; k <= n; k++)
        {
            if (nowSeconds() - t0 > EXPLORE_BUDGET_S)
            {
                ctx.note("stopped after " + std::to_string(run) + " of " + std::to_string(n) +
                         " round trips: the time budget ran out");
                break;
            }
            m_status(id + ": round trip " + std::to_string(k) + " of " + std::to_string(n));
            int down_rc = 99, up_connect = 99, up_rc = 99;
            double down_s = NAN, up_s = NAN;
            std::string down_fw, up_fw, error, looks_error;
            FrameStats frames;
            std::vector<Look> looks;
            // QA only (finding F6): the same session with a signal on the scope's inputs,
            // and with the inputs quiet again.
            FrameStats with_signal, quiet_again;
            bool signal_looked = false;
            std::string signal_error;
            const double s0 = nowSeconds();
            try
            {
                {
                    LibradorScope librador(&verbose, UsbTransport::Auto);
                    librador_connect();
                    const double t = nowSeconds();
                    down_rc = librador_flash_firmware(old_image.c_str());
                    down_s = nowSeconds() - t;
                    down_fw = version(librador_get_device_firmware_version(), librador_get_device_firmware_variant());
                }
                {
                    LibradorScope librador(&verbose, UsbTransport::Auto);
                    up_connect = librador_connect();
                    const double t = nowSeconds();
                    up_rc = librador_flash_firmware(bundled.c_str());
                    up_s = nowSeconds() - t;
                    up_fw = version(librador_get_device_firmware_version(), librador_get_device_firmware_variant());
                }
                // QA only (finding F6): librador's own lines for this session go to the log,
                // and its streams are recorded packet by packet.
                const std::string raw_rel = ctx.path("explore", "raw" + std::to_string(k));
                librador_qa_record_stream(ctx.absolute(raw_rel).c_str());
                DeviceSession s(LIBRADOR_DEBUG_LOG, UsbTransport::Auto);
                const double up0 = nowSeconds();
                s.configureScope(ScopeMode::Ch1Ch2, 4, SETTLE_S);
                looks.push_back({nowSeconds() - up0, s.acquire(EXPLORE_WINDOW_S).frames});
                frames = looks.front().frames;
                // An error in a later look is kept apart from `error` so that it cannot change
                // the verdict, which rests on the first look alone.
                try
                {
                    for (size_t j = 1; j < look_at_s.size(); j++)
                    {
                        const double wait = look_at_s[j] - (nowSeconds() - up0);
                        if (wait > 0)
                            std::this_thread::sleep_for(std::chrono::duration<double>(wait));
                        const double t = nowSeconds() - up0;
                        looks.push_back({t, s.acquire(EXPLORE_WINDOW_S).frames});
                    }
                }
                catch (const std::runtime_error& e)
                {
                    looks_error = e.what();
                }
                // QA only (finding F6): after a firmware update the generators are silent
                // and the scope's inputs are quiet. The stream is left as it is; the
                // generators are started, looked at, and stopped again, so that the next
                // round trip starts as quiet as this one did.
                try
                {
                    applySignal(1, SignalSpec::periodic(Wave::Sine, 831.0, 2, 0.5));
                    applySignal(2, SignalSpec::periodic(Wave::Sine, 2237.0, 2, 0.5));
                    std::this_thread::sleep_for(std::chrono::duration<double>(SETTLE_S));
                    with_signal = s.acquire(EXPLORE_WINDOW_S).frames;
                    applySignal(1, SignalSpec::off());
                    applySignal(2, SignalSpec::off());
                    std::this_thread::sleep_for(std::chrono::duration<double>(SETTLE_S));
                    quiet_again = s.acquire(EXPLORE_WINDOW_S).frames;
                    signal_looked = true;
                }
                catch (const std::runtime_error& e)
                {
                    signal_error = e.what();
                }
            }
            catch (const std::runtime_error& e)
            {
                error = e.what();
            }
            librador_qa_record_stream("");
            const bool fault = !error.empty() || down_rc != 1 || up_connect != 1 || up_rc != 0 || !windowClean(frames);
            std::string looks_json;
            for (size_t j = 0; j < looks.size(); j++)
            {
                const FrameStats& f = looks[j].frames;
                const bool clean = windowClean(f);
                if (clean)
                    clean_at[j]++;
                looks_json += std::string(j == 0 ? "" : ",") + "{\"t\":" + jsonNumber(looks[j].t) +
                              ",\"ok\":" + std::to_string(f.ok) + ",\"bad_checksum\":" + std::to_string(f.bad_checksum) +
                              ",\"dropped\":" + std::to_string(f.dropped) +
                              ",\"unvalidated\":" + std::to_string(f.unvalidated) +
                              ",\"clean\":" + (clean ? "true" : "false") + "}";
            }
            if (fault)
            {
                faults++;
                ensureBundledFirmware(ctx);
            }
            run++;
            const auto statsJson = [&](const FrameStats& f) {
                return "{\"ok\":" + std::to_string(f.ok) + ",\"bad_checksum\":" + std::to_string(f.bad_checksum) +
                       ",\"dropped\":" + std::to_string(f.dropped) + ",\"clean\":" +
                       (windowClean(f) ? "true" : "false") + "}";
            };
            if (signal_looked)
            {
                clean_with_signal += windowClean(with_signal);
                clean_quiet_again += windowClean(quiet_again);
                signal_looks++;
            }
            log << "{\"k\":" << k << ",\"t\":" << jsonNumber(s0 - t0) << ",\"down_rc\":" << down_rc
                << ",\"down_s\":" << jsonNumber(down_s) << ",\"down_fw\":" << jsonText(down_fw)
                << ",\"up_connect\":" << up_connect << ",\"up_rc\":" << up_rc << ",\"up_s\":" << jsonNumber(up_s)
                << ",\"up_fw\":" << jsonText(up_fw) << ",\"frames_ok\":" << frames.ok
                << ",\"frames_dropped\":" << frames.dropped << ",\"frames_bad\":" << frames.bad_checksum
                << ",\"error\":" << (error.empty() ? "null" : jsonText(error)) << ",\"fault\":" << (fault ? "true" : "false")
                << ",\"looks\":[" << looks_json << "],\"looks_error\":"
                << (looks_error.empty() ? "null" : jsonText(looks_error))
                << ",\"with_signal\":" << (signal_looked ? statsJson(with_signal) : "null")
                << ",\"quiet_again\":" << (signal_looked ? statsJson(quiet_again) : "null")
                << ",\"signal_error\":" << (signal_error.empty() ? "null" : jsonText(signal_error))
                << ",\"step_s\":" << jsonNumber(nowSeconds() - s0) << "}\n";
            log.flush();
        }
    }
    catch (...)
    {
        ensureBundledFirmware(ctx);
        throw;
    }
    ensureBundledFirmware(ctx);
    ctx.measure("round trips run", "", run, n);
    ctx.measure("round trips with a fault", "", faults, 0, std::nullopt, 0);
    for (size_t j = 0; j < look_at_s.size(); j++)
        ctx.measure("round trips clean at " + num(look_at_s[j]) + " s after the stream came up", "", clean_at[j],
                    run);
    ctx.measure("round trips clean in the same session with the generators running", "", clean_with_signal,
                signal_looks);
    ctx.measure("round trips clean in the same session with the generators stopped again", "", clean_quiet_again,
                signal_looks);
}

// QA only (finding F6): stream starts with both generators off, in every device mode at three
// gains, each recorded packet by packet (librador_qa_record_stream). Every stream is looked at
// three times without being touched: while its inputs are quiet, with both generators running,
// and with them off again. Nothing is judged; the looks and the records are the result.
void Suite::exploreQuiet(TestContext& ctx, const std::string& id, int rounds)
{
    m_session.reset();
    m_explore.open = false;
    const std::string rel = ctx.path("explore", "quiet.jsonl");
    std::ofstream log(ctx.absolute(rel), std::ios::binary | std::ios::trunc);
    if (!log)
        throw std::runtime_error("cannot create " + rel);
    ctx.artifact(rel, "jsonl", "every quiet stream start: its mode and gain, its record's name and the three looks");
    static const int MODES[] = {0, 1, 2, 3, 4, 6, 7};
    static const double GAINS[] = {0.5, 4, 64};
    const auto windowClean = [](const FrameStats& f) { return f.ok != 0 && !f.dropped && !f.bad_checksum; };
    const auto look = [](double seconds) {
        const FrameStats before = FrameStats::now();
        std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
        return FrameStats::now().since(before);
    };
    const auto statsJson = [&](const FrameStats& f) {
        return "{\"ok\":" + std::to_string(f.ok) + ",\"bad_checksum\":" + std::to_string(f.bad_checksum) +
               ",\"dropped\":" + std::to_string(f.dropped) + ",\"unvalidated\":" + std::to_string(f.unvalidated) +
               ",\"clean\":" + (windowClean(f) ? "true" : "false") + "}";
    };
    int streams = 0, clean_quiet = 0, clean_signal = 0, clean_after = 0;
    librador_qa_record_stream(ctx.absolute(ctx.path("explore", "quiet_before")).c_str());
    try
    {
        DeviceSession s(LIBRADOR_DEBUG_LOG, UsbTransport::Auto);
        applySignal(1, SignalSpec::off());
        applySignal(2, SignalSpec::off());
        // The first stream of the walk is in mode 0, so the one before it must not be.
        if (librador_set_device_mode(7) != 0)
            throw std::runtime_error("the board rejected mode 7");
        for (int round = 1; round <= rounds; round++)
        {
            for (size_t g = 0; g < std::size(GAINS); g++)
            {
                for (const int mode : MODES)
                {
                    m_status(id + ": round " + std::to_string(round) + " of " + std::to_string(rounds) + ", gain " +
                             num(GAINS[g]) + ", mode " + std::to_string(mode));
                    if (librador_set_oscilloscope_gain(GAINS[g]) < 0)
                        throw std::runtime_error("the board rejected gain " + num(GAINS[g]));
                    // The stream before this one ends here, and its record is written under
                    // its own name; this one's packets are recorded from its first.
                    const int rc = librador_set_device_mode(mode);
                    if (rc != 0)
                        throw std::runtime_error("the board rejected mode " + std::to_string(mode));
                    const std::string raw_rel = ctx.path(
                        "explore", "quiet_r" + std::to_string(round) + "_g" + std::to_string(g) + "_m" + std::to_string(mode));
                    librador_qa_record_stream(ctx.absolute(raw_rel).c_str());
                    std::this_thread::sleep_for(std::chrono::duration<double>(1.0));
                    const FrameStats quiet = look(0.5);
                    applySignal(1, SignalSpec::periodic(Wave::Sine, 831.0, 2, 0.5));
                    applySignal(2, SignalSpec::periodic(Wave::Sine, 2237.0, 2, 0.5));
                    std::this_thread::sleep_for(std::chrono::duration<double>(0.3));
                    const FrameStats with_signal = look(0.4);
                    applySignal(1, SignalSpec::off());
                    applySignal(2, SignalSpec::off());
                    std::this_thread::sleep_for(std::chrono::duration<double>(0.3));
                    const FrameStats after = look(0.4);
                    streams++;
                    clean_quiet += windowClean(quiet);
                    clean_signal += windowClean(with_signal);
                    clean_after += windowClean(after);
                    log << "{\"round\":" << round << ",\"gain\":" << jsonNumber(GAINS[g]) << ",\"mode\":" << mode
                        << ",\"record\":" << jsonText(raw_rel) << ",\"quiet\":" << statsJson(quiet)
                        << ",\"with_signal\":" << statsJson(with_signal) << ",\"quiet_again\":" << statsJson(after)
                        << "}\n";
                    log.flush();
                }
            }
        }
    }
    catch (...)
    {
        librador_qa_record_stream("");
        throw;
    }
    librador_qa_record_stream("");
    ctx.measure("quiet stream starts", "", streams);
    ctx.measure("clean 1 s after a quiet start", "", clean_quiet, streams);
    ctx.measure("clean with the generators running", "", clean_signal, streams);
    ctx.measure("clean with the generators off again", "", clean_after, streams);
}

// Settings at the edges of what the generators, the PSU and the digital outputs take, each
// followed by a look at the stream in the walks' usual state, so that a setting that upsets
// the board or librador shows as a stream that did not survive. What librador returned and
// what it says it set up are recorded for every probe: the expected behaviour at these edges
// is for the owner to decide, so only the stream's survival is judged.
void Suite::exploreEdges(TestContext& ctx, const std::string& id)
{
    const std::string rel = ctx.path("explore", "edges.jsonl");
    std::ofstream log(ctx.absolute(rel), std::ios::binary | std::ios::trunc);
    if (!log)
        throw std::runtime_error("cannot create " + rel);
    ctx.artifact(rel, "jsonl", "every probe: what was asked, what librador returned and set up, and the stream after");
    struct Probe
    {
        std::string name;
        std::function<int()> apply;
        double measure_hz; // > 0: capture CH1 long enough to see this frequency
    };
    const auto sine = [](double hz, double vpp, double base) {
        return [hz, vpp, base] { return librador_send_sin_wave(1, hz, vpp, base); };
    };
    std::vector<Probe> probes;
    for (const double hz : {1.0, 1.43, 1.44, 1953.0, 1954.0, 19433.0, 100000.0, 249000.0, 250001.0, 300000.0,
                            499000.0, 500000.0, 500001.0, 600000.0, 1000000.0})
        probes.push_back({"sg1 sine " + num(hz) + " Hz, 2 Vpp on 0.5 V", sine(hz, 2, 0.5), hz <= 20000 ? hz : 0});
    for (const auto& [vpp, base] : std::vector<std::pair<double, double>>{
             {0.15, 0.0}, {3.0, 0.15}, {3.0, 0.25}, {6.0, 3.6}, {9.0, 0.6}, {9.0, 1.0}, {1.0, 0.03}, {0.0, 0.0}})
        probes.push_back({"sg1 sine 831 Hz, " + num(vpp) + " Vpp on " + num(base) + " V", sine(ODD_HZ, vpp, base), ODD_HZ});
    for (const double v : {3.0, 4.5, 11.0, 12.0})
        probes.push_back({"psu " + num(v) + " V", [v] { return librador_set_power_supply_voltage(v); }, 0});
    for (const int pattern : {0x0, 0xF, 0x5})
        probes.push_back({"digital outputs " + std::to_string(pattern), [pattern] {
                              int rc = 0;
                              for (int ch = 1; ch <= 4; ch++)
                                  rc |= librador_set_digital_out(ch, (pattern >> (ch - 1)) & 1);
                              return rc;
                          },
                          0});

    ExploreNode base;
    base.gain = m_space.usualGain();
    int lost = 0;
    for (size_t i = 0; i < probes.size(); i++)
    {
        const Probe& p = probes[i];
        m_status(id + ": " + p.name);
        exploreApply(base, i == 0 || !m_explore.open);
        int rc = 99, readback_rc = 99;
        double f = NAN, v_min = NAN, v_max = NAN;
        std::string measured = "null", error;
        try
        {
            rc = p.apply();
            readback_rc = librador_get_signal_gen_output(1, &f, &v_min, &v_max);
            std::this_thread::sleep_for(std::chrono::duration<double>(SETTLE_S));
            if (p.measure_hz > 0)
            {
                const SampleWindow w = m_session->acquire(std::min(3.0, std::max(EXPLORE_WINDOW_S, 3 / p.measure_hz)));
                const ChannelStats st = analyseChannel(w.ch1, w.sample_rate_hz, scopeLsbVolts(4));
                measured = "{\"periodic\":" + std::string(st.periodic ? "true" : "false") +
                           ",\"f\":" + jsonNumber(st.periodic ? st.frequency_hz : NAN) + ",\"min\":" + jsonNumber(st.min_v) +
                           ",\"max\":" + jsonNumber(st.max_v) + ",\"frames_lost\":" +
                           std::to_string(w.frames.dropped + w.frames.bad_checksum) + "}";
            }
        }
        catch (const std::runtime_error& e)
        {
            error = e.what();
        }
        // Back to the usual state, and does the stream there come right?
        std::string after = "null";
        bool survived = false;
        try
        {
            applyPsu(m_explore.psu_v);
            m_explore.out[0] = applySignal(1, exploreSignal(1, base));
            for (int ch = 1; ch <= 4; ch++)
                librador_set_digital_out(ch, false);
            std::this_thread::sleep_for(std::chrono::duration<double>(SETTLE_S));
            const ExploreCheck c = exploreCheck(base);
            survived = c.ok();
            std::string list;
            for (const std::string& fault : c.faults)
                list += (list.empty() ? "" : ",") + jsonText(fault);
            after = "[" + list + "]";
        }
        catch (const std::runtime_error& e)
        {
            after = "[" + jsonText(std::string("error: ") + e.what()) + "]";
            m_explore.open = false; // the next probe starts in a new session
        }
        if (!survived)
            lost++;
        log << "{\"probe\":" << jsonText(p.name) << ",\"rc\":" << rc << ",\"readback_rc\":" << readback_rc
            << ",\"readback\":{\"f\":" << jsonNumber(f) << ",\"v_min\":" << jsonNumber(v_min)
            << ",\"v_max\":" << jsonNumber(v_max) << "},\"measured\":" << measured
            << ",\"error\":" << (error.empty() ? "null" : jsonText(error)) << ",\"stream_after_ok\":"
            << (survived ? "true" : "false") << ",\"stream_after_faults\":" << after << "}\n";
        log.flush();
    }
    ctx.measure("probes", "", static_cast<double>(probes.size()));
    ctx.measure("probes after which the stream did not come right", "", lost, 0, std::nullopt, 0);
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
    add("hw.mode.scope1", "Scope mode scope1 (CH1 only, 375 kS/s) with a 2237 Hz sine", sg1,
        [](Suite& s, TestContext& c) { s.modeScope1(c, BASE_HZ); });
    add("hw.mode.scope1_831hz", "Scope mode scope1 (CH1 only, 375 kS/s) with an 831 Hz sine", sg1,
        [](Suite& s, TestContext& c) { s.modeScope1(c, ODD_HZ); });
    add("hw.mode.scope1_750k", "Scope mode scope1-750k (CH1 only, 750 kS/s) with a 10477 Hz sine", sg1,
        [](Suite& s, TestContext& c) { s.mode750k(c, 10477); });
    add("hw.mode.scope1_750k_831hz", "Scope mode scope1-750k (CH1 only, 750 kS/s) with an 831 Hz sine", sg1,
        [](Suite& s, TestContext& c) { s.mode750k(c, ODD_HZ); });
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
        if (isExploreId(p.test.id))
        {
            m_status(p.test.id);
            const std::string id = p.test.id;
            m_runner.run(p.test, [this, id](TestContext& c) { explore(c, id); });
            continue;
        }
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

bool isExploreId(const std::string& id)
{
    return id.rfind("explore.", 0) == 0;
}

TestSpec exploreSpec(const std::string& id)
{
    const ExploreRequest r = parseExploreId(id);
    std::string title;
    if (r.kind == "tour")
        title = "Exploration: transitions " + std::to_string(r.from) + " to " + std::to_string(r.to) + " of " +
                std::to_string(tourCircuit().size() - 1) +
                " in this platform's tour of every one-action change of mode, transport, gain and generator sample count";
    else if (r.kind == "soak")
        title = "Exploration: every " + r.soak + " change, " + std::to_string(r.count) + " times over";
    else if (r.kind == "flash")
        title = "Exploration: " + std::to_string(r.count) + " firmware round trips through the DFU bootloader";
    else
        title = "Exploration: generator, PSU and digital-output boundary settings, each followed by a stream check";
    return TestSpec{id, "hw", title, {"board"}, {}};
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
} // namespace autoqa
