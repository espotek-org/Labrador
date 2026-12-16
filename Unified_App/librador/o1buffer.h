#ifndef O1BUFFER_H
#define O1BUFFER_H

#include <vector>
#include <stdint.h>
#include <mutex>
#include <chrono>

#define NUM_SAMPLES_PER_CHANNEL (375000 * 10) //10 seconds of samples at 375ksps!
#define MULTIMETER_INVERT

class uartStyleDecoder;
struct UartSettings;

// Analog samples are stored in steps of the ADC at gain 64: dispatch_frame
// (usbcallhandler.cpp) multiplies each raw sample by 64 / the gain it was
// taken at, which the firmware tags every frame with (0x0010), so a gain
// change never relabels samples already taken.  The gains are powers of two
// from 0.5 to 64, so the factor is a whole number from 128 to 1.  Digital
// samples (the logic analyser's bytes) are stored as they come.
class o1buffer
{
public:
    static constexpr double kNormalisedScopeGain = 64;
    struct virtual_transform_settings {
        float offset = 0.f;
        int gain = 1;
        bool is_ac = false;
        bool is_paused = false;
        bool operator==(const virtual_transform_settings& other) const{
            return (offset == other.offset) && (gain == other.gain) && (is_ac == other.is_ac) && (is_paused == other.is_paused);
        }
    };
    o1buffer(double sps);
    ~o1buffer();
    int reset(bool hard);
    void add(int value, int address);
    int addVector(int *firstElement, int numElements);
    int addVector(unsigned char *firstElement, int numElements);
    int get(int address, bool daq = false);
    int mostRecentAddress = 0;
    // Samples written since the last reset(); sample k lives at the address
    // (mostRecentAddress - (total_samples_added - 1 - k)) mod buffer length.
    uint64_t total_samples_added = 0;
    int mostRecentAddressPaused = 0;
    int mostRecentAddressDAQ = 0;
    int stream_index_at_last_call = 0;
    int distanceFromMostRecentAddress(int index);
    std::vector<double> *getMany_double(int numToGet, double interval_samples, int delay_sample, int filter_mode, bool twelve_bit_multimeter, bool daq = false);
    std::vector<double> *getMany_singleBit(int numToGet, double interval_subsamples, int delay_subsamples, bool daq = false);
    std::vector<double> *getSinceLast(int feasible_window_begin, int feasible_window_end, int interval_samples, int filter_mode, bool twelve_bit_multimeter);
    double vcc = 3.3;
    // Conversion constants, adjustable via usbCallHandler::set_channel_calibration
    // (Qt parity: isobuffer m_frontendGain / m_voltage_ref).
    // frontendGain: nominal R4/(R3+R4) input-divider gain, scaled by the
    // calibrated gain correction.  voltage_ref: value added to converted scope
    // samples (Qt stores the measured bias v and applies 3.3 - v here).
    double frontendGain = (75.0/1075.0);
    double voltage_ref = 1.65;
    int setPaused(bool is_paused);
    // Pauses the buffer with sample end - 1 as its newest, replacing the
    // record of an earlier pause.
    void freeze(uint64_t end);

    // --- The scope view (usbCallHandler::update_view and get_view_*) ---
    // What the view shows of this buffer: the record frozen by a pause, or
    // the live samples.  Both are numbered as total_samples_added counts.
    uint64_t recordBegin() const; // the oldest sample still held
    uint64_t recordEnd() const;   // one past the newest
    int recordSample(uint64_t k) const;
    uint64_t liveBegin() const;
    int liveSample(uint64_t k) const;
    // The sample at time 0 of the view's axis (before the record's start
    // when the axis begins later than 0).  Not valid until a frame has set it.
    int64_t view_origin = 0;
    bool view_origin_valid = false;
    // The samples on the axis from t_min to t_max, oldest first, no closer
    // together than sample_rate_hz asks, and only those the record holds.
    void getViewVolts(double t_min, double t_max, double sample_rate_hz, bool twelve_bit_multimeter, std::vector<double> &t, std::vector<double> &v);
    void getViewBits(double t_min, double t_max, double sample_rate_hz, std::vector<double> &t, std::vector<double> &v) const;
    // A level on the shown trace, in stored units, and what AC coupling adds
    // to it (the mean that the view last took off the trace).
    int triggerLevel(double shown_volts, bool twelve_bit_multimeter) const;
    int triggerAcOffset(double shown_volts, bool twelve_bit_multimeter) const;
    void copy_to_daq();
    // Copies raw samples [start, start+num) by absolute index into out.
    // False if any of them was overwritten or has not arrived yet.
    // Caller must hold the buffer mutex (as for copy_to_daq).
    bool copyWindow(uint64_t start, int num, int *out) const;
    double toVolts(int raw_sample) const { return sampleConvert(raw_sample, false); }
    bool getPaused() const;
    void setVirtualTransformSettings(virtual_transform_settings new_virtual_transform_settings);
    void setUartDecodeSettings(UartSettings new_settings);
    double m_samples_per_second;
    int m_bufferLen = NUM_SAMPLES_PER_CHANNEL;
    void UartDecode();
    char * getUart_String(bool* parity_check);
    double get_filtered_sample(int index, int filter_type, int filter_size, bool twelve_bit_multimeter, bool daq = false);
private:
    virtual_transform_settings m_virtual_transform_settings;
    int *buffer;
    int *buffer_paused;
    int *buffer_daq;
    uint64_t m_frozen_begin = 0;
    uint64_t m_frozen_end = 0;
    std::vector<double> convertedStream_double;
    std::vector<double> convertedStream_double_daq;
    std::vector<uint8_t> convertedStream_digital;
    void updateMostRecentAddress(int newAddress);
    double sampleConvert(double sample, bool twelve_bit_multimeter) const;
    int inverseSampleConvert(double voltageLevel, bool twelve_bit_multimeter) const;
    double m_view_ac_mean = 0; // volts; 0 unless AC coupled
    uartStyleDecoder* m_uart_decoder = NULL;
};

#endif // O1BUFFER_H
