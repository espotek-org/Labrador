#ifndef VIEWTRIGGER_H
#define VIEWTRIGGER_H

#include <algorithm>
#include <cstdint>
#include <deque>
#include <utility>

// The scope view's trigger: one for both channels.
struct librador_view_trigger {
    int channel = 0;          // 1 or 2; 0 switches it off
    bool rising = true;
    double level_v = 0;       // as the channel is shown, after its virtual transform
    bool single_shot = false; // the next edge pauses both channels
    bool operator==(const librador_view_trigger &o) const {
        return channel == o.channel && rising == o.rising && level_v == o.level_v && single_shot == o.single_shot;
    }
};

// How a channel is shown: (volts at the input - their mean) * scale + offset_v.
// Only the scope view has it; every other read, and what the data logger
// writes, is the volts at the input.
struct librador_view_transform {
    double scale = 1;
    double offset_v = 0;
    bool ac_coupled = false; // take the mean over the time axis off
};

// What a frame of the scope view shows, in seconds on its time axis.
struct librador_view_request {
    double t_min = 0;     // the axis
    double t_max = 0;
    double t_trigger = 0; // where the trigger's edge goes
    double t_newest = 0;  // where the newest sample goes while there is no edge to show
};
struct librador_view {
    bool triggered = false; // an edge is at t_trigger
    bool shot = false;      // this frame took the single shot, and both channels are now paused
};

// librador's edge trigger: the scope view (ViewTrigger) and
// librador_capture_around_trigger() both fire by this rule.
// The signal has to go past the level by the hysteresis on the far side, which
// arms the trigger; the edge is then the first sample to reach the level.
template <typename T>
struct EdgeDetector
{
    bool rising = true;
    T level = 0;
    T hysteresis = 0;
    bool armed = false;

    bool step(T v)
    {
        if(!armed){
            armed = rising ? (v < level - hysteresis) : (v > level + hysteresis);
            return false;
        }
        if(rising ? (v < level) : (v > level)) return false;
        armed = false;
        return true;
    }
};

// Finds a channel's edges in its full-rate samples, going over each one once.
// Sample numbers are absolute: sample 0 is the first since the buffer's reset.
class EdgeFinder
{
public:
    // The hysteresis is this much of the signal's height over the last
    // kHeightBlocks blocks, so that noise on a large wave makes no extra
    // edges, and never less than kMinHysteresisSteps ADC steps, so that the
    // converter's own noise makes none on a steady input.
    static constexpr double kHysteresisFraction = 0.25;
    static constexpr int kMinHysteresisSteps = 4;
    static constexpr int kBlockSamples = 375; // a USB frame of one channel at rate tier 750 (1 ms at 375 ksps); as many samples at every tier
    static constexpr int kHeightBlocks = 200;

    // Looks for edges afresh from sample `from` on.
    void restart(uint64_t from)
    {
        m_begin = m_end = from;
        m_edges.clear();
        m_heights.clear();
        m_detector.armed = false;
    }

    // Goes over the whole blocks between the last call and sample `end`.
    // sample(k) is sample k in stored units; level_offset is added to level.
    template <typename Sample>
    void scan(uint64_t end, bool rising, int level, int steps_per_lsb, Sample sample)
    {
        m_detector.rising = rising;
        m_detector.level = level;
        while(m_end + kBlockSamples <= end){
            int block[kBlockSamples];
            for(int i = 0; i < kBlockSamples; i++) block[i] = sample(m_end + i);
            const auto range = std::minmax_element(block, block + kBlockSamples);
            m_heights.emplace_back(*range.first, *range.second);
            if((int)m_heights.size() > kHeightBlocks) m_heights.pop_front();
            int lowest = m_heights.front().first, highest = m_heights.front().second;
            for(const auto &h : m_heights){
                lowest = std::min(lowest, h.first);
                highest = std::max(highest, h.second);
            }
            m_detector.hysteresis = std::max(kMinHysteresisSteps * steps_per_lsb,
                (int)(kHysteresisFraction * (highest - lowest)));
            for(int i = 0; i < kBlockSamples; i++){
                if(m_detector.step(block[i])) m_edges.push_back(m_end + i);
            }
            m_end += kBlockSamples;
        }
    }

    // Forgets the edges before sample `from`.
    void forgetBefore(uint64_t from)
    {
        while(!m_edges.empty() && m_edges.front() < from) m_edges.pop_front();
        m_begin = std::max(m_begin, std::min(from, m_end));
    }

    uint64_t begin() const { return m_begin; } // edges are known from here
    uint64_t end() const { return m_end; }     // to here
    const std::deque<uint64_t> &edges() const { return m_edges; }

private:
    uint64_t m_begin = 0;
    uint64_t m_end = 0;
    std::deque<uint64_t> m_edges;
    std::deque<std::pair<int, int>> m_heights; // each block's lowest and highest sample
    EdgeDetector<int> m_detector;
};

#endif // VIEWTRIGGER_H
