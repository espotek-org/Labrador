#ifndef LIBRADOR_H
#define LIBRADOR_H

#include "librador_global.h"
#include "usbcallhandler.h"
#include "logging.h"
#include "librador_platform.h"
#include <vector>
#include <stdarg.h>
#include <stdint.h>

#ifdef PLATFORM_ANDROID
#include <android/log.h>
#include <jni.h>
#endif

#ifdef PLATFORM_ANDROID
#ifdef __cplusplus
extern "C" {
#endif
JNIEXPORT void JNICALL Java_com_EspoTek_Labrador_MainActivity_nativeRespondToStartupOrUsbStateChange(JNIEnv *, jobject, jboolean, jint, jboolean);
JNIEXPORT void JNICALL Java_com_EspoTek_Labrador_MainActivity_nativeInitiateFirmwareFlash(JNIEnv *, jobject);
#ifdef __cplusplus
}
#endif
#endif // PLATFORM_ANDROID

// transport_type: one of the LABRADOR_TRANSPORT_* values (usbcallhandler.h).
// AUTO resolves at connect time to the platform default: macOS and Linux on a
// Chromebook bulk, Windows and other Linux iso6, Android iso1.  On macOS the
// iso transports are coerced to bulk unless built with
// LIBRADOR_MACOS_ALLOW_ISO: opening a full-speed iso pipe kernel-panics
// macOS Tahoe (IOUSBHostFamily NULL-dereference in getEndpointMult).
LIBRADORSHARED_EXPORT int librador_init(int transport_type = LABRADOR_TRANSPORT_AUTO);
// The transport actually in use once connected (AUTO resolved).
LIBRADORSHARED_EXPORT int librador_get_active_transport();
// Buffer-validity counters accumulated from the per-frame headers:
//   frames_ok            frames whose checksum matched
//   frames_bad_checksum  frames stomped by the ADC/DMA loop mid-flight
//                        (bulk drops these before they reach the scope
//                        buffers; iso counts them after the fact via the
//                        lag-1 meta endpoint), and iso frames whose gain
//                        could not be told: two or more in a row without a
//                        meta across a gain change (firmware 0x0010)
//   frames_dropped       frames lost in transit (sequence-number gaps)
//   frames_unvalidated   frames received without a pairable meta record
// Any pointer may be null.  Returns -1 before librador_init.
LIBRADORSHARED_EXPORT int librador_get_frame_stats(uint64_t* frames_ok,
    uint64_t* frames_bad_checksum, uint64_t* frames_dropped, uint64_t* frames_unvalidated);
LIBRADORSHARED_EXPORT int librador_reset_frame_stats();
// How many streams have been started: one for each connection, input mode and
// rate tier.  The iso6 endpoints of a new stream begin a frame or two apart,
// and the frames until they have been lined up (about 50 ms) are in the
// statistics as corrupt.  A stream librador restarts because of a fault is
// still the same stream here.
LIBRADORSHARED_EXPORT int librador_get_stream_starts(uint64_t* starts);
// True after 2000 distinct frame reports without acquisition DMA progress.
// Starting a stream clears this independently of the frame statistics.
LIBRADORSHARED_EXPORT bool librador_acquisition_stalled();
// On-device calibration storage (EEPROM; firmware >= 0x000A).  Values use
// the same semantics as librador_set_channel_calibration /
// librador_set_psu_calibration_offset.  A DFU chip erase wipes EEPROM, so
// re-save after a firmware flash.  Load returns 0 on success, 1 if the
// device has no valid stored calibration, <0 on transfer errors.
LIBRADORSHARED_EXPORT int librador_save_calibration_to_device(double vref_ch1,
    double gain_scale_ch1, double vref_ch2, double gain_scale_ch2, double psu_offset);
LIBRADORSHARED_EXPORT int librador_load_calibration_from_device(double* vref_ch1,
    double* gain_scale_ch1, double* vref_ch2, double* gain_scale_ch2, double* psu_offset);
LIBRADORSHARED_EXPORT int librador_exit();
LIBRADORSHARED_EXPORT int librador_reset_usb();
//Control
//a0
LIBRADORSHARED_EXPORT int librador_avr_debug();
//a1
LIBRADORSHARED_EXPORT int librador_update_signal_gen_settings(int channel, unsigned char* sampleBuffer, int numSamples, double usecs_between_samples, double amplitude_v, double offset_v);
// librador_update_signal_gen_settings refuses a sample count outside
// 1..FGEN_MAX_SAMPLES with -1002 and a sample interval the Xmega timer cannot
// count with -1003. The send_*_wave functions refuse with -5 a frequency that
// is not positive or leaves too few samples a period to draw the shape: a
// sample lasts at least 1 us, a square needs two a period and every other
// shape four. The generator controls take their upper limits from here.
constexpr double LIBRADOR_SIGGEN_SQUARE_MAX_HZ = 500000.0;
constexpr double LIBRADOR_SIGGEN_MAX_HZ = 250000.0;
LIBRADORSHARED_EXPORT int librador_send_sin_wave(int channel, double frequency_Hz, double amplitude_v, double offset_v, double phase_rad = 0.0);
LIBRADORSHARED_EXPORT int librador_send_square_wave(int channel, double frequency_Hz, double amplitude_v, double offset_v, double phase_rad = 0.0);
LIBRADORSHARED_EXPORT int librador_send_sawtooth_wave(int channel, double frequency_Hz, double amplitude_v, double offset_v, double phase_rad = 0.0);
LIBRADORSHARED_EXPORT int librador_send_triangle_wave(int channel, double frequency_Hz, double amplitude_v, double offset_v, double phase_rad = 0.0);
LIBRADORSHARED_EXPORT int librador_send_wave(int wf, int channel, double frequency_Hz, double amplitude_v, double offset_v);
// What signal generator `channel` (1 or 2) was last set to output, after the
// timer's integer period and the 8-bit DAC rounding (including the floor the
// DAC cannot drive below and the x3 output stage used above 3.2 V): the
// waveform's actual frequency and its lowest and highest output voltage.
// Returns 0, -1 for an invalid channel, -2 if the channel was never set.
LIBRADORSHARED_EXPORT int librador_get_signal_gen_output(int channel, double* frequency_hz, double* v_min, double* v_max);
//a2
////As above
//a3
// Refuses (-1) a voltage outside LIBRADOR_PSU_MIN_V..LIBRADOR_PSU_MAX_V (usbcallhandler.h).
LIBRADORSHARED_EXPORT int librador_set_power_supply_voltage(double voltage);
//a4
///As above, a1 and a2
//a5
LIBRADORSHARED_EXPORT int librador_set_device_mode(int mode);
LIBRADORSHARED_EXPORT int librador_set_oscilloscope_gain(double gain);
// Last gain applied via librador_set_oscilloscope_gain (power-on default 1).
// Returns 0 if librador_init has not run yet (0 is never a valid gain).
LIBRADORSHARED_EXPORT double librador_get_oscilloscope_gain();
// Oscilloscope calibration (Qt Desktop_Interface parity; see the Qt app's
// 3-stage calibration wizard in mainwindow.cpp).
// channel: 1 (applies to both the 500 kSps CHA buffer and the 1 MSps
//   double-rate buffer, as Qt does) or 2 (500 kSps CHB buffer).
// vref: measured channel bias voltage, Qt CalibrateVrefCHx semantics
//   (neutral 1.65).  The sample->voltage conversion adds (3.3 - vref).
// gain_scale: multiplier on the nominal R4/(R3+R4) frontend divider gain
//   (neutral 1.0).  Qt persists the absolute gain; gain_scale = that / (R4/(R3+R4)).
// Also honoured by the multimeter (mode 7) conversion, which uses the
// calibrated frontend gain but never adds vref — same as Qt's analogConvert.
// Works while disconnected, so stored calibration can be applied at startup.
LIBRADORSHARED_EXPORT int librador_set_channel_calibration(int channel, double vref, double gain_scale);
// PSU calibration offset in volts (Qt CalibratePsu semantics, neutral 0.0).
// Applied on the next librador_set_power_supply_voltage call:
// vinp = (voltage - offset)/11.  Works while disconnected.
LIBRADORSHARED_EXPORT int librador_set_psu_calibration_offset(double offset);
LIBRADORSHARED_EXPORT bool librador_get_paused(int channel);
LIBRADORSHARED_EXPORT int librador_set_paused(int channel, bool is_paused);
//a6
LIBRADORSHARED_EXPORT int librador_set_digital_out(int channel, bool state_on);
//a7
LIBRADORSHARED_EXPORT int librador_reset_device();
LIBRADORSHARED_EXPORT int librador_jump_to_bootloader();
//a8, a9
// The firmware version and variant the board reported when the current
// connection was made (read once, at connect).  Returns 0, or a negative
// error: -421 when no board is connected or its firmware has not been read.
LIBRADORSHARED_EXPORT int librador_get_device_firmware(uint16_t *version, uint8_t *variant);
//aa
//LIBRADORSHARED_EXPORT int librador_kickstart_isochronous_loop();

LIBRADORSHARED_EXPORT std::vector<double> * librador_get_analog_data(int channel, double timeWindow_seconds, int numToGet, double delay_seconds, int filter_mode);
// Monash-API semantics: decimate to sample_rate_hz across the window (the
// Android-era function above takes an exact sample count instead).
LIBRADORSHARED_EXPORT std::vector<double> * librador_get_analog_data_by_rate(int channel, double timeWindow_seconds, double sample_rate_hz, double delay_seconds, int filter_mode);
LIBRADORSHARED_EXPORT std::vector<double> * librador_get_analog_data_sincelast(int channel, double timeWindow_max_seconds, double sample_rate_hz, double delay_seconds, int filter_mode);
LIBRADORSHARED_EXPORT std::vector<double> * librador_get_digital_data(int channel, double timeWindow_seconds, int numToGet, double delay_seconds, bool daq = false);

// Absolute-indexed access to the live full-rate scope buffers (channel 1 or
// 2).  Sample 0 is the first sample since the last device-mode change; the
// buffers hold the most recent 10 s.  Returns 0 on success, -1 if the channel
// is not a scope stream in the current mode, -2 if the requested range was
// overwritten or has not arrived yet.
LIBRADORSHARED_EXPORT int librador_get_analog_sample_count(int channel, uint64_t* count);
LIBRADORSHARED_EXPORT int librador_copy_analog_window(int channel, uint64_t start, int num, double* volts_out);
// How many of `channel`'s samples librador_get_analog_data() has to draw on:
// those taken in since the device mode was last set, when the buffer starts
// again from empty.  The memory keeps what it held before, and that is what a
// window reaching further back reads.  Returns 0 on success, -1 if the channel
// has no analog samples in the current mode.
LIBRADORSHARED_EXPORT int librador_get_analog_samples_since_reset(int channel, uint64_t* count);

struct librador_capture_request {
    int trigger_channel = 1;        // 1 or 2
    bool rising = true;
    double level_v = 3.0;
    double hysteresis_v = 0.25;     // the signal must leave level +/- this before the trigger re-arms
    double pre_s = 0.2;
    double post_s = 0.3;
    double timeout_s = 0;           // wait for the trigger; <= 0 waits forever
};
struct librador_capture_result {
    double sample_rate_hz = 0;
    uint64_t trigger_index = 0;     // absolute sample index of the first sample past the level
    int pre_samples = 0;            // trigger sample is ch1[pre_samples]
    std::vector<double> ch1;        // volts, chronological
    std::vector<double> ch2;        // empty unless CH2 streams in the current mode
    // Counted over the whole wait, so they cannot say whether a bad frame fell inside the
    // window. A dropped frame is filled with a repeat of the last good one; on the iso
    // transports a bad-checksum frame is only detected after its samples were stored,
    // so it stays as received.
    uint64_t frames_bad_checksum = 0;
    uint64_t frames_dropped = 0;
};
// Blocks until the trigger fires and the post-trigger samples have arrived,
// then returns both channels over [trigger - pre, trigger + post) with a
// shared time origin.  Returns 0, -3 no scope stream on the trigger channel,
// -4 bad request, -5 timed out, -6 stream restarted (mode change) meanwhile,
// or a negative error from the buffer access.
LIBRADORSHARED_EXPORT int librador_capture_around_trigger(const librador_capture_request* request, librador_capture_result* result);

LIBRADORSHARED_EXPORT int librador_daq(int channel, int numToGet, int interval_samples, usbCallHandler::daqUnitOptions units_sel[2], const char* filename);
LIBRADORSHARED_EXPORT bool librador_poll_daq_status();

//TODO: flashFirmware();


/*
 * Should never be unsynchronised...  Hide these ones
LIBRADORSHARED_EXPORT int librador_synchronise_begin();
LIBRADORSHARED_EXPORT int librador_synchronise_end();
*/

typedef void (*librador_logger_p)(void * userdata, const int level, const char * format, va_list);

LIBRADORSHARED_EXPORT void librador_logger_set(void * userdata, librador_logger_p logger);
LIBRADORSHARED_EXPORT librador_logger_p librador_logger_get(void);
LIBRADORSHARED_EXPORT void * librador_logger_get_userdata(void);

// --- The scope view ---
// What every layout's plot shows.  Each frame: librador_set_view_trigger() if
// the trigger changed, librador_update_view(), which settles once, for both
// channels, which samples are on the axis, and then the reads, in seconds on
// that axis.  A trigger edge is the first sample to reach the level after the
// signal has been past it, on the other side, by a quarter of its height and
// at least 4 ADC steps.  Every sample is looked at, however few are drawn.
//
// While both channels are paused the view stays on the same samples, so an
// axis that pans or zooms moves over the record; a paused channel keeps its
// place while the other one runs.  A single shot pauses both at the first edge
// after it was set (or after the pause ended) once the axis is filled.
LIBRADORSHARED_EXPORT void librador_set_view_trigger(const librador_view_trigger* trigger);
LIBRADORSHARED_EXPORT void librador_set_view_transform(int channel, const librador_view_transform* transform);
// The mean that AC coupling last took off the channel's trace, in volts at the
// input; 0 if it took none.
LIBRADORSHARED_EXPORT double librador_get_view_mean(int channel);
// 0, or -1 if the mode streams nothing to show.
LIBRADORSHARED_EXPORT int librador_update_view(const librador_view_request* request, librador_view* view);
// The samples from t_min to t_max, oldest first, with their times; fewer where
// the record ends.  0, or -1 (both emptied) if the channel has no such input
// in this mode.  The digital read also runs the decoders.
LIBRADORSHARED_EXPORT int librador_get_view_analog(int channel, double t_min, double t_max, double sample_rate_hz, std::vector<double>* t, std::vector<double>* volts);
LIBRADORSHARED_EXPORT int librador_get_view_digital(int channel, double t_min, double t_max, double sample_rate_hz, std::vector<double>* t, std::vector<double>* levels);
// The times of all the edges of `channel` from t_min to t_max, oldest first.
LIBRADORSHARED_EXPORT int librador_find_view_edges(int channel, bool rising, double level_v, double t_min, double t_max, std::vector<double>* t);

LIBRADORSHARED_EXPORT double librador_get_samples_per_second();
// Rate tier (LABRADOR_RATE_TIER_500, _750 or _1000, usbcallhandler.h): the
// alternate setting the stream runs on.  Setting it while streaming restarts
// the stream on the new tier.  A new tier empties the sample buffers and
// releases a pause on either channel, since what they held was taken at the
// old tier's rates.  Returns 0, or -1 for an unknown tier.
LIBRADORSHARED_EXPORT int librador_set_rate_tier(int tier);
LIBRADORSHARED_EXPORT int librador_get_rate_tier();
// The tier's rates, connected or not: a channel in modes 0-4 and 7, and CH1
// alone in mode 6 (librador_get_samples_per_second gives the current mode's,
// and 0 while not streaming).  They throw std::logic_error before
// librador_init: there is no number to give, and none is made up.
LIBRADORSHARED_EXPORT double librador_get_scope_sample_rate();
LIBRADORSHARED_EXPORT double librador_get_fast_sample_rate();
// Where the board sits on the USB bus, for problem reports: bus, port path,
// speed and the hubs between it and the computer (VID:PID), as one line.
// Copies at most len - 1 bytes and a NUL.  Returns 0, -420 before
// librador_init, or -1 when no board is open (buf then says why).
LIBRADORSHARED_EXPORT int librador_get_usb_location(char* buf, int len);
// The hubs between the board and the computer, nearest the board first; the
// computer's own root hub is not one of them.  Returns 0, -420 before
// librador_init, or -1 when no board is open or libusb cannot describe the
// path (hubs is then left empty).
LIBRADORSHARED_EXPORT int librador_get_usb_hubs(std::vector<UsbHub>* hubs);
LIBRADORSHARED_EXPORT void librador_set_uart_decode_settings(int ch, UartSettings new_settings);
LIBRADORSHARED_EXPORT void librador_set_i2c_is_decoding(bool new_decode_on);
LIBRADORSHARED_EXPORT char * librador_get_uart_string(int ch, bool* parity_check);
LIBRADORSHARED_EXPORT char * librador_get_i2c_string();

LIBRADORSHARED_EXPORT int librador_init_libusb();
LIBRADORSHARED_EXPORT bool librador_iso_thread_is_active();
LIBRADORSHARED_EXPORT bool librador_is_connected();
// Whether this is the Linux environment of a Chromebook.  ChromeOS asks its user
// before Linux gets a USB device it has not seen, a board's bootloader included.
LIBRADORSHARED_EXPORT bool librador_on_chromebook();

// Jump to bootloader in preparation for a flash (fires the platform's
// connect/disconnect machinery; Android continues via USB attach events).
LIBRADORSHARED_EXPORT void librador_initiate_firmware_flash();

#ifndef PLATFORM_ANDROID
// Desktop connection management. Android drives connection through
// nativeRespondToStartupOrUsbStateChange (USB attach intents + fd injection);
// on desktop the app polls librador_device_present() and connects directly.
LIBRADORSHARED_EXPORT bool librador_device_present(bool* bootloader_mode);
// Extended presence scan (Qt Desktop_Interface Gobindar parity).  A
// "Gobindar" board is one that enumerated with PID 0xa000 instead of 0xba94
// — misconfigured/misflashed firmware.  Returns true if any Labrador-family
// device is attached (application firmware, bootloader, or Gobindar);
// *bootloader_mode / *gobindar_mode flag the two needs-recovery states.
// librador_device_present() is unchanged and never reports Gobindar boards.
// A Gobindar board accepts no useful control traffic, so its recovery is
// user-driven: tell the user to connect Digital Out 1 to GND and reconnect the
// board, which forces the hardware bootloader, wait for *bootloader_mode, then
// call librador_flash_firmware().
LIBRADORSHARED_EXPORT bool librador_device_present_ex(bool* bootloader_mode, bool* gobindar_mode);
// Opens the board and starts streaming.  Returns 0 when streaming, a negative
// value when no board could be opened, and 1 when the board is open but runs
// a firmware other than EXPECTED_FIRMWARE_VERSION/DEFINED_EXPECTED_VARIANT: no
// stream is started, librador_is_connected() is true (the handle stays open so
// a host can flash), and the request_firmware_flash host hook is invoked if set.
LIBRADORSHARED_EXPORT int librador_connect();
LIBRADORSHARED_EXPORT int librador_disconnect();
// Blocking, takes several seconds — call from a worker thread.
LIBRADORSHARED_EXPORT int librador_flash_firmware(const char* hex_path);
// Recover a board stuck in bootloader mode: launch first, reflash if needed.
// Blocking, takes several seconds — call from a worker thread.
LIBRADORSHARED_EXPORT int librador_bootloader_recover(const char* hex_path);
// USB port reset (software replug) + disconnect; the app's poll loop
// reconnects. Clears the post-flash constant-output wedge.
LIBRADORSHARED_EXPORT int librador_hard_reset();
#endif
#endif // LIBRADOR_H
