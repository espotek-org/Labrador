#pragma once

#include <vector>
#include <string>
#include <cmath>
#include <algorithm>  // std::min, std::max, std::clamp
#include <chrono>
#include <cstdint>
#include <limits>
#include <cstdio>

#include "librador.h"
#include "implot.h"

class NetworkAnalyser {
public:
    // The highest frequency a sweep can end at: four samples a period on each channel at the
    // slowest rate tier, and sixteen a period from the generator.
    static constexpr double MAX_HZ = 62500;

    struct Config {
        // Sweep
        double f_start = 1;
        double f_stop = 1e3;
        int    points = 100;
        bool   log_spacing = true;

        // Lock-in / timing
        double IFBW_Hz = 1e3;
        double min_settle_s = 0.00025;
        int    settle_cycles = 1;
        int    dwell_cycles = 4;
        double min_dwell_s = 0.005; // more cycles than that of a high tone, to average the noise out

        // Optional IFBW ? limits; OFF by default
        bool   use_ifbw_limits = false;
        double dwell_tau_mult = 4.0;
        double settle_tau_mult = 3.0;

        // I/O
        int    ch_input = 1;
        int    ch_output = 2;

        // Generator
        int    gen_channel = 1;
        double gen_amplitude_v = 3.0;  // hard cap
        double gen_offset_v = 0.0;

        // Amplitude shaping: [freq, amplitude] step points
        bool amp_shaping_enable = true;
        std::vector<std::pair<double, double>> amp_points = {
            {1.0, 1.0}, {10.0, 2.0}, {30.0, 3.0}
        };

        // Prefilter (Savitzky-Golay, quadratic)
        bool   denoise_enable = true;
        double denoise_frac_cycle = 0.15; // window ~= frac * samples-per-cycle (5..21, odd)

        // Coherence gate
        double coherence_min = 0.65;

        // Display / safety
        double mag_floor_dB = -100.0;
    };

    // ===== ETA & Button Label (matches runtime) =====
    std::string AcquireButtonLabelFromUI(const Config& ui_cfg, const char* base = "Acquire") const {
        char eta[32];
        std::snprintf(eta, sizeof(eta), "%.f seconds", EstimateSweepSeconds_UI(ui_cfg));
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%s (est. %s)", base, eta);
        return std::string(buf);
    }

    // ETA: the timing of the stream, then for each point the settling, the dwell and the
    // samples' way to the buffers.
    double EstimateSweepSeconds_UI(const Config& c) const {
        if (c.points <= 0) return 0.0;

        auto point = [&](double f) {
            return MARGIN_S + settle_time_(c, f) + dwell_time_(c, f) + delay_s_;
        };

        double total = 2 * PROBE_WAIT_S;
        if (c.log_spacing) {
            const double n_1 = (double)std::max(1, c.points - 1);
            const double r = std::pow(c.f_stop / c.f_start, 1.0 / n_1);
            double f = c.f_start;
            for (int i = 0; i < c.points; ++i, f *= r) {
                total += point(f);
            }
        }
        else {
            const double n_1 = (double)std::max(1, c.points - 1);
            const double df = (c.f_stop - c.f_start) / n_1;
            for (int i = 0; i < c.points; ++i) {
                const double f = c.f_start + i * df;
                total += point(f);
            }
        }
        return total;
    }

    // Readonly for plotting
    std::vector<double> freqs() const {
        const int n = std::clamp(idx_ + (state_ == State::Done ? 0 : 0), 0, (int)freqs_.size());
        return std::vector<double>(freqs_.begin(), freqs_.begin() + n);
    }

    std::vector<double> mag_linear() const {
        const int n = std::clamp(idx_, 0, (int)mag_.size());
        return std::vector<double>(mag_.begin(), mag_.begin() + n);
    }

    std::vector<double> mag_dB() const {
        const int n = std::clamp(idx_, 0, (int)mag_dB_.size());
        return std::vector<double>(mag_dB_.begin(), mag_dB_.begin() + n);
    }

    std::vector<double> phase_rad() const {
        const int n = std::clamp(idx_, 0, (int)ph_.size());
        return std::vector<double>(ph_.begin(), ph_.begin() + n);
    }


    bool done() const { return state_ == State::Done || state_ == State::Idle; }
    bool running() const {
        return state_ == State::Silence || state_ == State::WaitSilence ||
            state_ == State::Probe || state_ == State::WaitProbe || state_ == State::SetTone || state_ == State::WaitSettle ||
            state_ == State::Capture || state_ == State::NextPoint;
    }
    int  current_index() const { return idx_; }
    double stream_delay_s() const { return delay_s_; } // how late the last sweep found the samples to arrive

    const Config& CurrentConfig() const { return cfg_; }

    // Lifecycle
    void Reset() {
        freqs_.clear(); mag_.clear(); mag_dB_.clear(); ph_.clear();
        plan_.clear();
        state_ = State::Idle; idx_ = -1;
    }

    void StartSweep(const Config& cfg) {
        cfg_ = cfg;
        Reset();

        // Sort & dedup amplitude breakpoints
        if (!cfg_.amp_points.empty()) {
            std::sort(cfg_.amp_points.begin(), cfg_.amp_points.end(),
                [](const auto& a, const auto& b) { return a.first < b.first; });
            std::vector<std::pair<double, double>> dedup;
            for (const auto& p : cfg_.amp_points) {
                if (dedup.empty() || p.first != dedup.back().first) dedup.push_back(p);
                else dedup.back().second = p.second;
            }
            cfg_.amp_points.swap(dedup);
        }

        make_sweep_(cfg_.f_start, cfg_.f_stop, cfg_.points, cfg_.log_spacing);

        mag_.assign(plan_.size(), 0.0);
        ph_.assign(plan_.size(), 0.0);
        mag_dB_.assign(plan_.size(), 0.0);

        idx_ = 0;
        state_ = State::Silence;
    }

    // ====== MULTI-ADVANCE TICK ======
    void Tick() {
        // Advance through as many non-waiting states as possible in this call.
        // Only WaitSettle may cause us to return early (single-frame pause).
        for (int steps = 0; steps < 16; ++steps) { // guard
            if (state_ == State::Idle || state_ == State::Done)
                return;

            switch (state_) {
            // How long samples take to reach the buffers depends on the transport and the
            // computer, so each sweep times it: the stimulus goes silent, then plays a probe
            // tone, and where that tone starts in the reference input's samples says which
            // sample the board was taking when it was sent.
            case State::Silence: {
                if (!play_(PROBE_HZ, 0.0)) { fail_sweep_(); return; }
                rate_ = librador_get_samples_per_second();
                window_start_ = tone_count_;
                window_size_ = (int)std::lround(PROBE_WAIT_S * rate_);
                state_ = State::WaitSilence;
            } continue;

            case State::WaitSilence: {
                if (!window_arrived_()) return;
                if (state_ == State::WaitSilence) state_ = State::Probe;
            } continue;

            case State::Probe: {
                probe_sent_ = Clock::now();
                if (!play_(PROBE_HZ, cfg_.gen_amplitude_v)) { fail_sweep_(); return; }
                // From a little before the tone, so that the window starts in the silence even
                // when samples arrive at once.
                window_start_ = tone_count_ - (uint64_t)std::llround(PROBE_LEAD_S * rate_);
                window_size_ = (int)std::lround(PROBE_WAIT_S * rate_);
                state_ = State::WaitProbe;
            } continue;

            case State::WaitProbe: {
                if (!window_arrived_()) return;
                if (state_ != State::WaitProbe) continue;
                if (!find_probe_()) { fail_sweep_(); return; }
                state_ = State::SetTone;
            } continue;

            case State::SetTone: {
                const auto& p = plan_[idx_];

                const double a_eff = std::min(amp_for_freq_(p.f), cfg_.gen_amplitude_v);
                if (!play_(p.f, a_eff)) {
                    fail_point_();
                    continue;
                }
                // The generator's timer realises the request to within about 1 %. The point
                // is measured, and plotted, at the frequency really played.
                freqs_[idx_] = tone_hz_;
                // The sample the board is taking now, counted from the probe's first.
                const double since_probe = std::chrono::duration<double>(Clock::now() - probe_sent_).count();
                window_start_ = probe_start_ +
                    (uint64_t)std::llround((since_probe + MARGIN_S + settle_time_(cfg_, tone_hz_)) * rate_);
                window_size_ = (int)std::lround(dwell_time_(cfg_, tone_hz_) * rate_);
                state_ = State::WaitSettle;
            } continue;

            case State::WaitSettle: {
                // Not yet: accept a single-frame delay. Return without advancing further.
                if (!window_arrived_()) return;
                if (state_ == State::WaitSettle) state_ = State::Capture;
            } continue;

            case State::Capture: {
                // Single capture per point
                std::vector<double> xin(window_size_), yout(window_size_);
                if (librador_copy_analog_window(cfg_.ch_input, window_start_, window_size_, xin.data()) != 0 ||
                    librador_copy_analog_window(cfg_.ch_output, window_start_, window_size_, yout.data()) != 0) {
                    fail_point_();
                    continue;
                }

                // Optional SG prefilter
                if (cfg_.denoise_enable) {
                    const double spc = rate_ / tone_hz_;
                    int win = (int)std::round(std::clamp(cfg_.denoise_frac_cycle * spc, 5.0, 21.0));
                    if (win % 2 == 0) ++win;
                    if (spc >= 10.0) {
                        savgol_q2_filter_inplace_(xin, win);
                        savgol_q2_filter_inplace_(yout, win);
                    }
                }

                // Lock-in on single window
                IQ X{}, Y{};
                const double omega = 2.0 * M_PI * tone_hz_ / rate_;
                lockin_accumulate_demean_(xin, omega, 0.0, X);
                lockin_accumulate_demean_(yout, omega, 0.0, Y);

                const double N = (double)xin.size();
                if (N > 0.0) {
                    X.I /= N; X.Q /= N; Y.I /= N; Y.Q /= N;

                    const double Xr = X.I, Xi = X.Q;
                    const double Yr = Y.I, Yi = Y.Q;
                    const double Sxx = (Xr * Xr + Xi * Xi);
                    const double Syy = (Yr * Yr + Yi * Yi);
                    const double Sxy_re = (Yr * Xr + Yi * Xi);
                    const double Sxy_im = (Yi * Xr - Yr * Xi);

                    const double eps = 1e-30;
                    const double coh_num = Sxy_re * Sxy_re + Sxy_im * Sxy_im;
                    const double coh_den = (Sxx * Syy) + eps;
                    const double gamma2 = coh_num / coh_den;

                    const double H_re = Sxy_re / (Sxx + eps);
                    const double H_im = Sxy_im / (Sxx + eps);
                    const double m = std::hypot(H_re, H_im);
                    const double a = std::atan2(H_im, H_re);

                    const double m_floor = std::pow(10.0, cfg_.mag_floor_dB / 20.0);
                    const double m_safe = std::max(m, m_floor);
                    const bool   bad = (!std::isfinite(gamma2)) || gamma2 < cfg_.coherence_min;

                    mag_[idx_] = m;
                    mag_dB_[idx_] = bad ? std::numeric_limits<double>::quiet_NaN()
                        : 20.0 * std::log10(m_safe);
                    ph_[idx_] = bad ? std::numeric_limits<double>::quiet_NaN() : a;
                }
                else {
                    mag_[idx_] = std::numeric_limits<double>::quiet_NaN();
                    mag_dB_[idx_] = std::numeric_limits<double>::quiet_NaN();
                    ph_[idx_] = std::numeric_limits<double>::quiet_NaN();
                }

                state_ = State::NextPoint;
            } continue;

            case State::NextPoint: {
                idx_++;
                if (idx_ >= (int)plan_.size()) {
                    state_ = State::Done;
                    return;
                }
                else {
                    state_ = State::SetTone; // advance immediately this frame
                }
            } continue;

            default: return;
            }
        }
    }

private:
    using Clock = std::chrono::steady_clock;

    static constexpr double PROBE_HZ = 1000;
    // Longer than samples take to arrive: librador keeps about half a second of transfers queued.
    static constexpr double PROBE_WAIT_S = 0.5;
    static constexpr double PROBE_LEAD_S = 0.01;   // the silence kept in front of the probe
    static constexpr double PROBE_BLOCK_S = 0.001; // a period of the probe: how finely its start is found
    static constexpr double MARGIN_S = 0.005;      // for that, and for the two clocks drifting apart

    struct PointPlan { double f; };
    struct IQ { double I = 0.0, Q = 0.0; };

    enum class State { Idle, Silence, WaitSilence, Probe, WaitProbe, SetTone, WaitSettle, Capture, NextPoint, Done };

    Config cfg_;
    State  state_ = State::Idle;

    std::vector<PointPlan> plan_;
    std::vector<double> freqs_, mag_, mag_dB_, ph_;

    int    idx_ = -1;

    // The point in hand: the tone really played, the stream's rate, how many samples had
    // arrived when the tone was set, and the samples the point is measured on.
    double tone_hz_ = 0.0;
    double rate_ = 0.0;
    uint64_t tone_count_ = 0;
    uint64_t window_start_ = 0;
    int window_size_ = 0;

    // The stream's timing: when the probe tone was sent, the first sample that shows it, and
    // how long samples take to arrive (a typical figure until a sweep has measured it).
    Clock::time_point probe_sent_{};
    uint64_t probe_start_ = 0;
    double delay_s_ = 0.05;

    // ===== timing models =====
    static double dwell_time_(const Config& c, double f) {
        const double by_cycles = std::max((double)std::max(1, c.dwell_cycles), std::ceil(c.min_dwell_s * f)) / f;
        if (!c.use_ifbw_limits) return by_cycles;
        const double tau = 1.0 / (2.0 * M_PI * c.IFBW_Hz);
        const double by_tau = c.dwell_tau_mult * tau;
        return std::max(by_cycles, by_tau);
    }
    static double settle_time_(const Config& c, double f) {
        const double by_cycles = std::max(1, c.settle_cycles) / f;
        if (!c.use_ifbw_limits) return std::max(by_cycles, c.min_settle_s);
        const double tau = 1.0 / (2.0 * M_PI * c.IFBW_Hz);
        const double by_tau = c.settle_tau_mult * tau;
        return std::max({ by_cycles, by_tau, c.min_settle_s });
    }

    // ===== hardware/flow helpers =====
    // Plays a sine and notes how many samples had arrived before it and the frequency it really has.
    bool play_(double f, double amplitude_v) {
        double v_min, v_max;
        return librador_get_analog_sample_count(cfg_.ch_input, &tone_count_) == 0 &&
            librador_send_sin_wave(cfg_.gen_channel, f, amplitude_v, cfg_.gen_offset_v) == 0 &&
            librador_get_signal_gen_output(cfg_.gen_channel, &tone_hz_, &v_min, &v_max) == 0;
    }
    // Whether the window's samples are in the buffers. A stream that started again counts from
    // sample 0, so its timing is measured again.
    bool window_arrived_() {
        uint64_t count;
        if (librador_get_analog_sample_count(cfg_.ch_input, &count) != 0) {
            fail_sweep_();
            return false;
        }
        if (count < tone_count_) {
            state_ = State::Silence;
            return true;
        }
        return count >= window_start_ + window_size_;
    }
    // Finds the probe's first sample in the window: the first block with half the tone the last
    // one has. False when the tone never shows, as with a reference input that is not wired to
    // the stimulus.
    bool find_probe_() {
        std::vector<double> x(window_size_);
        if (librador_copy_analog_window(cfg_.ch_input, window_start_, window_size_, x.data()) != 0)
            return false;
        const int block = (int)std::lround(PROBE_BLOCK_S * rate_);
        const auto level = [&](int start) {
            IQ iq;
            lockin_accumulate_demean_(std::vector<double>(x.begin() + start, x.begin() + start + block),
                2.0 * M_PI * tone_hz_ / rate_, 0.0, iq);
            return std::hypot(iq.I, iq.Q);
        };
        const double full = level(window_size_ - block);
        if (full < 4 * level(0) + 0.05) return false; // volts: well above the noise
        int start = 0;
        while (level(start) < full / 2) start += block;
        probe_start_ = window_start_ + start;
        delay_s_ = start / rate_ - PROBE_LEAD_S;
        return true;
    }
    // Nothing to measure (no samples, or no stimulus on the reference input): gaps from here on.
    void fail_sweep_() {
        const double nan = std::numeric_limits<double>::quiet_NaN();
        std::fill(mag_.begin() + idx_, mag_.end(), nan);
        std::fill(mag_dB_.begin() + idx_, mag_dB_.end(), nan);
        std::fill(ph_.begin() + idx_, ph_.end(), nan);
        idx_ = (int)plan_.size();
        state_ = State::Done;
    }
    // No samples for this point (no board, or a mode without both inputs): a gap in the plot.
    void fail_point_() {
        mag_[idx_] = std::numeric_limits<double>::quiet_NaN();
        mag_dB_[idx_] = std::numeric_limits<double>::quiet_NaN();
        ph_[idx_] = std::numeric_limits<double>::quiet_NaN();
        state_ = State::NextPoint;
    }
    void make_sweep_(double f0, double f1, int n, bool logsp) {
        freqs_.resize(n);
        plan_.resize(n);
        if (logsp) {
            const double r = std::pow(f1 / f0, 1.0 / (n - 1));
            double f = f0;
            for (int i = 0; i < n; ++i, f *= r) { freqs_[i] = f; plan_[i] = { f }; }
        }
        else {
            const double df = (f1 - f0) / (n - 1);
            for (int i = 0; i < n; ++i) {
                const double f = f0 + i * df;
                freqs_[i] = f; plan_[i] = { f };
            }
        }
    }
    double amp_for_freq_(double f) const {
        if (!cfg_.amp_shaping_enable || cfg_.amp_points.empty())
            return cfg_.gen_amplitude_v;

        double a = cfg_.amp_points.front().second;
        for (const auto& bp : cfg_.amp_points) {
            if (f >= bp.first) a = bp.second;
            else break;
        }
        return a;
    }

    // Lock-in & filtering helpers
    static void lockin_accumulate_demean_(const std::vector<double>& sig, double omega, double phi0, IQ& out) {
        if (sig.empty()) return;

        double mean = 0.0;
        for (double v : sig) mean += v;
        mean /= sig.size();

        double c = std::cos(phi0), s = std::sin(phi0);
        const double dc = std::cos(omega), ds = std::sin(omega);

        double Scc = 0.0, Sss = 0.0;
        for (double v : sig) {
            const double x = v - mean;
            out.I += x * c;
            out.Q -= x * s; // the phase of the signal, so that a lagging output reads negative
            Scc += c * c;
            Sss += s * s;

            const double c_next = c * dc - s * ds;
            const double s_next = c * ds + s * dc;
            c = c_next; s = s_next;
        }
        out.I /= (Scc + 1e-30);
        out.Q /= (Sss + 1e-30);
    }
    static void savgol_q2_filter_inplace_(std::vector<double>& x, int window) {
        if (window < 5) return;
        if (window % 2 == 0) ++window;
        const int N = (int)x.size();
        if (N < window) return;

        std::vector<double> w(window);
        gen_savgol_q2_weights_(window, w.data());

        std::vector<double> y(N);
        const int half = window / 2;

        for (int i = half; i < N - half; ++i) {
            double s = 0.0;
            for (int k = -half; k <= half; ++k) s += w[k + half] * x[i + k];
            y[i] = s;
        }
        for (int i = 0; i < half; ++i) y[i] = x[i];
        for (int i = N - half; i < N; ++i) y[i] = x[i];

        x.swap(y);
    }
    static void gen_savgol_q2_weights_(int window, double* w) {
        const int m = window / 2;
        double S0 = (double)window;
        double S2 = 0.0, S4 = 0.0;
        for (int k = -m; k <= m; ++k) { S2 += (double)k * (double)k; S4 += (double)k * (double)k * (double)k * (double)k; }

        const double detA = S0 * (S2 * S4) - S2 * (S2 * S2);
        const double a00 = (S2 * S4) / detA;
        const double a02 = -(S2 * S2) / detA;

        double sumw = 0.0;
        for (int k = -m; k <= m; ++k) {
            const double kk = (double)k * (double)k;
            w[k + m] = a00 + a02 * kk;
            sumw += w[k + m];
        }
        const double inv = 1.0 / sumw;
        for (int i = 0; i < window; ++i) w[i] *= inv;
    }
};
