#ifndef USBCALLHANDLER_H
#define USBCALLHANDLER_H

#include "libusb.h"
extern "C"
{
    #include "libdfuprog.h"
}
#include "o1buffer.h"
#include "uartstyledecoder.h"
#include "i2cdecoder.h"
#include <thread>
#include <vector>
#include <deque>
#include <array>
#include <chrono>
#include <atomic>
#include <condition_variable>

#ifdef PLATFORM_ANDROID
#include <jni.h>
#endif

// Isochronous transfers queued per endpoint, each ISO_PACKETS_PER_CTX frames
// long: 16 keep about half a second queued.  With 4 (132 ms) a host that
// stalled librador's threads for longer (a Windows VM on a busy two-core host
// did so constantly) let some of iso6's seven endpoints run dry and not
// others; each then skipped its own number of frames, which no realignment
// can explain, and iso6 assembled garbage for the rest of the stream.
#define NUM_FUTURE_CTX (16)
#define ISO_PACKET_SIZE (750)
#define ISO_PACKETS_PER_CTX (33)
#define MAX_SUPPORTED_DEVICE_MODE (7)
#define FGEN_LIMIT (3.2)
#define FGEN_MAX_SAMPLES (512)
#define FGEN_SAMPLE_MIN (5.0)
#define XMEGA_MAIN_FREQ (48000000)
#define PSU_ADC_TOP (128)

// AIO (variant 3) firmware transport layout: three interfaces, each with
// alt setting 0 = no endpoints and alt setting 1 = the streaming endpoints.
//   iface 0 (iso6): iso IN 0x81..0x86 (128B) + 8-byte iso meta EP 0x89
//   iface 1 (iso1): iso IN 0x87 (1023B, carries 750B/frame) + meta EP 0x8a
//   iface 2 (bulk): bulk IN 0x88 (64B packets, 8-byte in-stream headers)
// Every frame is protected by {magic, seq16, checksum}: in-stream right after
// each bulk payload (EB 57), lag-1 on the iso meta endpoints (EB 58, which
// carry the checksum of BOTH double-buffer halves - a frame is valid if it
// matches either, stomped by the ADC/DMA loop if it matches neither).
#define LABRADOR_TRANSPORT_AUTO 0
#define LABRADOR_TRANSPORT_ISO6 1
#define LABRADOR_TRANSPORT_ISO1 2
#define LABRADOR_TRANSPORT_BULK 3

#define AIO_IFACE_ISO6 0
#define AIO_IFACE_ISO1 1
#define AIO_IFACE_BULK 2
#define AIO_EP_ISO6_FIRST 0x81
#define AIO_EP_ISO6_COUNT 6
#define AIO_EP_ISO1 0x87
#define AIO_EP_BULK 0x88
#define AIO_EP_ISO6_META 0x89
#define AIO_EP_ISO1_META 0x8a
// iso6 packets: the board sends 125 bytes (a sixth of the 750-byte frame) on
// each 128-byte endpoint.  Asking for exactly 125 means no packet ends short:
// in a VMware Fusion Linux guest, the emulated xHCI lost track of the short
// isochronous packets under load ("TRB DMA ptr not part of current TD",
// completion code 13, on all six endpoints) and the controller then died.
// WinUSB only takes isochronous buffers in multiples of the endpoint's
// 128-byte MaximumBytesPerInterval, so Windows asks for 128.
#ifdef _WIN32
#define AIO_ISO6_PACKET_SIZE 128
#else
#define AIO_ISO6_PACKET_SIZE 125
#endif
#define AIO_META_PACKET_SIZE 8
#define AIO_HDR_MAGIC0 0xEB
#define AIO_HDR_MAGIC1_BULK 0x57
#define AIO_HDR_MAGIC1_META 0x58
// Bulk framing: every frame is 12 full 64-byte packets, so the stream never
// contains a short packet (a short packet would terminate a queued URB early
// and collapse the read-ahead runway).  Each frame is the 750-byte payload,
// the 8-byte header (magic at payload offset 750), 9 diagnostic bytes and
// 1 pad byte - a fixed 768-byte stride.  (Firmware before 0x000D gave the
// header a packet of its own, 13 per frame, more than a full-speed device
// behind a USB 2.0 hub can stream in a millisecond.)
#define AIO_BULK_FRAME_XFER 768
#define MAX_DATA_ENDPOINTS 6
// Bulk URB queue depth: the host controller keeps draining the pipe into
// pre-queued kernel buffers even while the app's event thread is busy (on
// Windows only with RAW_IO, which start_streaming() sets), so
// this is the stall runway protecting the device's 1 ms drain deadline
// (ADC overwrites its double buffer every 2 ms).  16 x 16 KB = 256 KB =
// ~340 ms at full rate.
#define NUM_BULK_CTX 16
#define BULK_CTX_SIZE 16384

// Single source of truth for the firmware the app expects on the board.
// Flip these together with the .hex shipped in the app assets.
#define EXPECTED_FIRMWARE_VERSION 0x0012
#define FRAME_CSUM_KIND 1   // EXPERIMENT: see frame_csum.h
#define DEFINED_EXPECTED_VARIANT 3
#define LABRADOR_BOOTLOADER_PID 0x2fe4
// "Gobindar" state (Qt Desktop_Interface GOBINDAR_PID): a misconfigured/
// misflashed board that enumerates with PID 0xa000 instead of 0xba94.
// It accepts no useful control traffic; recovery needs the user to force
// the hardware bootloader (short DO1 to GND, replug) and then a reflash.
#define LABRADOR_GOBINDAR_PID 0xa000

//EVERYTHING MUST BE SENT ONE BYTE AT A TIME, HIGH AND LOW BYTES SEPARATE, IN ORDER TO AVOID ISSUES WITH ENDIANNESS.
typedef struct uds{
    volatile char header[9];
    volatile uint8_t trfcntL0;
    volatile uint8_t trfcntH0;
    volatile uint8_t trfcntL1;
    volatile uint8_t trfcntH1;
    volatile uint8_t medianTrfcntL;
    volatile uint8_t medianTrfcntH;
    volatile uint8_t calValNeg;
    volatile uint8_t calValPos;
    volatile uint8_t CALA;
    volatile uint8_t CALB;
    volatile uint8_t outOfRangeL;
    volatile uint8_t outOfRangeH;
    volatile uint8_t counterL;
    volatile uint8_t counterH;
    volatile uint8_t dma_ch0_cntL;
    volatile uint8_t dma_ch0_cntH;
    volatile uint8_t dma_ch1_cntL;
    volatile uint8_t dma_ch1_cntH;

} unified_debug;

typedef struct fGenSettings{
    uint8_t samples[FGEN_MAX_SAMPLES];
    int numSamples = 0;
    uint16_t timerPeriod = 0;
    uint8_t clockDividerSetting = 0;
} fGenSettings;

#define send_control_transfer_with_error_checks(A, B, C, D, E, F) \
    int temp_control_transfer_error_value = send_control_transfer(A,B,C,D,E,F); \
    if(temp_control_transfer_error_value < 0){ \
        return temp_control_transfer_error_value - 1000; \
    }

struct SDL_IOStream;

class usbCallHandler
{
public:
    usbCallHandler(unsigned short VID_in, unsigned short PID_in);
    ~usbCallHandler();
    int setup_usb_control(int file_descriptor);
    int setup_usb_iso();
    void alloc_iso_transfers();
    int submit_iso_transfers(int *submitted);
    void delete_iso_thread();
    int send_control_transfer(uint8_t RequestType, uint8_t Request, uint16_t Value, uint16_t Index, uint16_t Length, unsigned char *LDATA);
    int avrDebug(void);
    int send_device_reset();
    double get_samples_per_second();
    std::vector<double> *getMany_double(int channel, int numToGet, double interval_samples, int delay_sample, int filter_mode, bool daq = false);
    std::vector<double> * getMany_singleBit(int channel, int numToGet, double interval_subsamples, int delay_subsamples, bool daq = false);
    std::vector<double> *getMany_sincelast(int channel, int feasible_window_begin, int feasible_window_end, int interval_samples, int filter_mode);
    bool connected = false;
    //Control Commands
    int set_device_mode(int mode);
    int set_gain(double newGain);
    int update_function_gen_settings(int channel, unsigned char* sampleBuffer, int numSamples, double usecs_between_samples, double amplitude_v, double offset_v);
    int send_function_gen_settings(int channel);
    // What update_function_gen_settings configured for `channel`, after the
    // timer and 8-bit DAC rounding; see librador_get_signal_gen_output.
    int get_function_gen_output(int channel, double *frequency_hz, double *v_min, double *v_max);
    int set_psu_voltage(double voltage);
    // Oscilloscope calibration (Qt Desktop_Interface 3-stage wizard parity).
    // vref = measured channel bias as the Qt app persists it (CalibrateVrefCHx,
    // neutral 1.65); the conversion adds (3.3 - vref) to every scope sample.
    // gain_scale multiplies the nominal R4/(R3+R4) frontend gain (neutral 1.0).
    // Channel 1 covers both the 375 kSps CHA buffer and the 750 kSps buffer
    // (Qt mirrors CH1 calibration onto its 750 buffer the same way);
    // channel 2 covers the 375 kSps CHB buffer.  Works while disconnected.
    int set_channel_calibration(int channel, double vref, double gain_scale);
    // PSU calibration offset in volts (Qt genericusbdriver psu_offset /
    // QSettings CalibratePsu).  Applied on the next set_psu_voltage call.
    int set_psu_calibration_offset(double offset);
    // On-device calibration storage (EEPROM page via vendor requests
    // 0xac/0xad; firmware >= 0x000A).  Layout: magic CA 1B, version 1,
    // five LE floats {vref_ch1, gain_scale_ch1, vref_ch2, gain_scale_ch2,
    // psu_offset}, xor checksum.  NOTE: a DFU chip erase wipes EEPROM, so
    // the host should re-save after flashing firmware.
    // load returns 0 on success, 1 if the device has no valid calibration
    // stored, <0 on transfer errors.
    int save_calibration_to_device(double vref_ch1, double gain_scale_ch1,
        double vref_ch2, double gain_scale_ch2, double psu_offset);
    int load_calibration_from_device(double *vref_ch1, double *gain_scale_ch1,
        double *vref_ch2, double *gain_scale_ch2, double *psu_offset);
    double get_scope_gain();
    // Absolute-indexed access to the live scope buffers (channel 1 or 2).
    // Index 0 is the first sample since the last device-mode change.
    // get_analog_sample_count: 0 ok, -1 channel not a scope stream in this mode.
    // get_analog_window: volts for samples [start, start+num); 0 ok, -1 bad
    // channel, -2 range overwritten or not yet received.
    int get_analog_sample_count(int channel, uint64_t *count);
    int get_analog_window(int channel, uint64_t start, int num, double *volts_out);
    int set_digital_state(uint8_t digState);
    int reset_device(bool goToBootloader);
    uint16_t get_firmware_version();
    uint8_t get_firmware_variant();
    int set_synchronous_pause_state(bool newState);
    int setPaused(int channel, bool is_paused);
    bool getPaused(int channel);
    void setTriggerSettings(int channel, o1buffer::trigger_settings new_trigger_settings);
    void setVirtualTransformSettings(int channel, o1buffer::virtual_transform_settings new_virtual_transform_settings);
    template <typename T>
    void setSettingsForChannel(int ch, T channel_scope_settings, o1buffer* ch1_375, o1buffer* ch2_375, o1buffer* ch1_750, bool (o1buffer::*setSettings)(T));
    void setUartDecodeSettings(int channel, UartSettings new_settings);
    char * getUart_String(int channel, bool* parity_check);
    char * getI2c_String();
    void setI2cIsDecoding(bool new_decode_on);
    bool isoThreadIsActive();
    void teardown_connection();        // stop iso thread, free transfers, close handle
    bool device_answers();             // the board behind `handle` still answers a standard request
    int init_libusb();
    // Transport selection.  Must be set before connecting; AUTO resolves to
    // the platform default (macOS: bulk; win64: iso6; win32/linux/android:
    // iso1).  On macOS the iso transports are refused unless the build
    // defines LIBRADOR_MACOS_ALLOW_ISO - opening a full-speed iso pipe
    // panics the kernel on macOS Tahoe (IOUSBHostFamily getEndpointMult
    // NULL-dereferences the SuperSpeed companion descriptor).
    int set_transport(int transport);
    int get_active_transport();
    // Frame-validation statistics accumulated from the per-frame headers.
    void get_frame_stats(uint64_t *ok, uint64_t *bad_checksum, uint64_t *dropped, uint64_t *unvalidated);
    void reset_frame_stats();
    void respondToStartupOrUsbStateChange(bool is_plugged_in, int file_descriptor, bool bootloader_mode);
    void set_bootloader_mode_allowed(bool allowed);
    void initiateFirmwareFlash();
#ifndef PLATFORM_ANDROID
    // Desktop connection path: the app polls for the device and connects
    // directly (no fd injection, libusb enumerates devices itself).
    bool desktop_device_present(bool* bootloader_mode_out);
    // Extended presence scan: reports the application-firmware (0xba94),
    // bootloader (0x2fe4) and Gobindar (0xa000) devices independently.
    // Returns true if any of the three is attached.
    bool desktop_device_present_ex(bool* app_mode_out, bool* bootloader_mode_out, bool* gobindar_mode_out);
    // Whether the bootloader's device, once listed, can be opened yet.
    bool desktop_bootloader_openable();
    int desktop_connect();
    void desktop_disconnect();
    int desktop_flash_firmware(const char* hex_path);  // blocking, seconds
    // Board found stuck in bootloader mode: try a plain launch first (firmware
    // may be intact), full reflash only if it doesn't come back healthy.
    int desktop_bootloader_recover(const char* hex_path);  // blocking, seconds
    // Board found in Gobindar state (PID 0xa000, Qt deGobindarise parity):
    // the caller must FIRST tell the user to short Digital Out 1 to GND and
    // replug the board (forcing the hardware bootloader), then call this.
    // Blocks waiting for the bootloader to enumerate (user-paced, minutes),
    // then runs the full erase + flash + launch cycle.
    int desktop_gobindar_recover(const char* hex_path);  // blocking, minutes
    // USB port reset (software replug): clears the wedged post-flash state
    // where the ADC pipeline never starts and the board streams a constant.
    int desktop_hard_reset();
#endif

    // DAQ
    enum daqUnitOptions {Volts, ADC, Bits, None, QUANT};
    const static char* daq_unit_labels[] ;//= {"Volts", "ADC", "Bits", "None"};// TODO: allow DAQ of decoded chars
    static constexpr bool daqUnitIsForScope[daqUnitOptions::QUANT] = {true, true, false, false};
    void spawn_daq_thread(int channel, int numToGet, int interval_samples, daqUnitOptions units_sel[2], const char* filename);
    void drive_daq(int channel, int numToGet, int interval_samples, daqUnitOptions units_sel[2], const char * filename);
    void daq_for_channel(int channel, int numToGet, int interval_samples, daqUnitOptions units_sel, SDL_IOStream* iostream);
    bool poll_daq_status();

private:

    unsigned short VID, PID;
    libusb_context *ctx = nullptr;
    libusb_device_handle *handle = nullptr;
    unsigned char inBuffer[256];

    //USBIso Vars
    // Data endpoints for the active transport (1 for iso1, 6 for iso6),
    // plus one meta endpoint for the iso transports.  Buffers are sized for
    // the worst case (750-byte packets).
    int num_data_endpoints = 1;
    unsigned char pipeID[MAX_DATA_ENDPOINTS];
    unsigned char meta_pipeID = 0;
    int data_packet_size = ISO_PACKET_SIZE;
    libusb_transfer *isoCtx[MAX_DATA_ENDPOINTS][NUM_FUTURE_CTX];
    libusb_transfer *metaCtx[NUM_FUTURE_CTX];
    unsigned char dataBuffer[MAX_DATA_ENDPOINTS][NUM_FUTURE_CTX][ISO_PACKET_SIZE*ISO_PACKETS_PER_CTX];
    unsigned char metaBuffer[NUM_FUTURE_CTX][AIO_META_PACKET_SIZE*ISO_PACKETS_PER_CTX];
    // Bulk transport: queued bulk reads parsed as a framed byte stream.
    libusb_transfer *bulkCtx[NUM_BULK_CTX];
    unsigned char bulkBuffer[NUM_BULK_CTX][BULK_CTX_SIZE];
    std::vector<unsigned char> bulk_stream;
    // Transport state
    int requested_transport = LABRADOR_TRANSPORT_AUTO;
    int active_transport = LABRADOR_TRANSPORT_AUTO;   // resolved at connect
    int claimed_iface = -1;
    bool iface0_claimed = false;
    int alloc_transport = -1;   // transport the transfer arrays were built for
    int total_inflight_transfers();
    // Frame validation state (event-loop thread only, except the atomics)
    std::atomic<uint64_t> frames_ok{0};
    std::atomic<uint64_t> frames_bad_checksum{0};
    std::atomic<uint64_t> frames_dropped{0};
    std::atomic<uint64_t> frames_unvalidated{0};
    bool seq_started = false;
    uint16_t last_seq = 0;
    // Frames an endpoint's queued transfers cover.  One endpoint's (or the
    // metas') transfers can complete up to this many frames before another's
    // with nothing lost: in a Linux VM three iso6 endpoints delivered 264
    // frames after the other three, then caught up.  The iso6 queues, the
    // checksum history and the checksum ring below are sized from it.
    static const int ISO_INFLIGHT_FRAMES = NUM_FUTURE_CTX * ISO_PACKETS_PER_CTX;
    // Recent reassembled-frame checksums for meta (lag-1) pairing:
    // ring indexed by frame counter, holds the XOR of each 750-byte frame.
    // Must exceed the largest frame backlog between a data URB completion
    // and the matching meta URB completion, either way round (metas are
    // scored early once half the ring's worth are waiting): 128 frames
    // left every meta unvalidated when the metas fell 200 frames behind.
    static const int CSUM_RING_SIZE = 4 * ISO_INFLIGHT_FRAMES;
    unsigned char frame_csum_ring[CSUM_RING_SIZE];
    bool frame_csum_valid[CSUM_RING_SIZE];
    uint64_t data_frame_counter = 0;
    uint64_t meta_frame_counter = 0;
    // Meta packets waiting for their candidate frames (meta_lag -2..+2 around
    // the meta's slot) to be assembled before they are scored; see
    // score_pending_meta().  Scoring a meta the moment it arrives was wrong
    // for iso6, where the six data slices of a frame may still sit in
    // iso6_queues when the meta is processed.
    // tags and counts: the meta's bytes 6 and 7, the two frame buffers' gain
    // tags and the counts behind a switch (see FrameGain).
    struct PendingMeta { uint64_t index; unsigned char c0, c1, tags, counts; };
    std::deque<PendingMeta> pending_meta;
    void score_pending_meta();
    // iso6 reassembly: per-endpoint packet queues consumed in lockstep
    std::deque<std::vector<unsigned char>> iso6_queues[MAX_DATA_ENDPOINTS];
    // A queue longer than this means another endpoint stalled for longer than
    // its queued transfers explain; see handle_iso6_packet().
    static const size_t ISO6_QUEUE_LIMIT = 2 * ISO_INFLIGHT_FRAMES;
    // iso6 alignment; see realign_iso6().  An endpoint can start streaming a
    // frame or more before or after the others (seen natively behind a USB
    // 2.0 hub, and on most starts in a VM), after which every lockstep frame
    // mixes slices of neighbouring milliseconds.  Each endpoint's recent
    // packet checksums are kept by packet number so that the alignment the
    // metas describe can be searched for.
    // Packets of checksum history per endpoint: a realignment judges metas
    // whose packets every endpoint has delivered, so the history must span
    // the endpoints' delivery skew as well as the search.
    static const int ISO6_HIST = 2 * ISO_INFLIGHT_FRAMES;
    static const int ISO6_MAX_SPREAD = 12;       // frames between the first and the last stream to start (5 measured)
    static const int ISO6_JUDGE_METAS = 24;      // metas a candidate alignment is judged on
    static const int ISO6_MISSES_TO_REALIGN = 8; // metas in a row that matched no frame
    // Metas in a row that must match their frame at the expected lag for a
    // stream to count as in step; until then a match at another lag is a
    // miss (score_pending_meta).  Measured on 124 recorded stream starts
    // that were out of step with both generators off, in Linux, Windows 10
    // and Windows 11 VMs, each followed by a signal that showed which
    // alignment was right, and on the same streams once they were in step:
    //  - in step, 0.04% of metas fail to match at the expected lag, and
    //    never two in a row, so a stream in step is proven 32 metas in;
    //  - out of step with two bits of noise or more (gain x4 in every analog
    //    mode, the multimeter at any gain), 50 to 97% fail, so 32 in a row
    //    do not come, and eight failures in a row do: replayed on the
    //    recordings, 52 of those 53 starts were sent to the search, which
    //    took the right alignment every time, after 40 to 65 metas in most
    //    modes (40 is the earliest the search has the history it needs) and
    //    after about 200, at worst 930, in the two where a wrong alignment
    //    explains half the metas (750 kS/s, and the scope with a logic
    //    channel);
    //  - out of step with one bit of noise in the two-channel, 750 kS/s and
    //    scope-with-logic modes (gain x0.5), 18 to 26% fail, a wrong
    //    alignment explains three metas in four, and the 24 metas a search
    //    judges no longer decide.  Eight failures in a row came once in
    //    those 27 starts; such a stream stays as it started until a signal
    //    arrives, as it always did.
    static const int ISO6_IN_STEP_TO_PROVE = 32;
    // The wide search (iso6_search_wide), for what the start-order one cannot
    // reach: any order within ISO6_ANY_ORDER_SLACK frames beyond that one's
    // reach either way, and start order with up to ISO6_WIDE_SPREAD frames
    // between the first and the last stream to start.
    static const int ISO6_ANY_ORDER_SLACK = 4;
    static const int ISO6_WIDE_SPREAD = 48;      // 45 measured (Windows 10 VM)
    static const int ISO6_WIDE_BACKOFF = 1000;   // metas (about 1 s) after a wide search that failed
    // Metas a new stream gets before a wide search that fails restarts its
    // transfers.  Of 8 starts in a Windows 10 VM whose first wide search
    // failed (99 packets in), 5 had an alignment within reach that held from
    // 33 to 132 packets later.
    static const int ISO6_WIDE_SETTLE = 8 * ISO_PACKETS_PER_CTX;
    // Candidates the wide search may judge before it gives up.  Checksums
    // that differ from slice to slice leave it from a hundred to judge to,
    // on a clean 830 Hz sine, 104,000; a stream whose slices nearly all share
    // a few checksums (a logic mode's square wave, and the bytes its unused
    // channel leaves in the buffer) left the any-order part alone up to 429
    // million, with the ingest thread inside the search for up to 60 s and
    // no frame assembled meanwhile.
    static const long ISO6_WIDE_MAX_CANDIDATES = 400000;
    uint64_t iso6_wide_after = 0;                // meta index before which no wide search runs
    // QA only: the first ISO6_RAW packets of a stream as they arrived on each
    // endpoint (checksum, -1 empty, -2 short), empty ones included, written
    // to the log when the stream's first alignment is out of reach.
    static const int ISO6_RAW = 256;
    short iso6_raw[MAX_DATA_ENDPOINTS][ISO6_RAW];
    int iso6_raw_n[MAX_DATA_ENDPOINTS] = {};
    int iso6_meta_raw[ISO6_RAW];                 // c0 << 8 | c1, -1 empty, -2 not a meta
    int iso6_meta_raw_n = 0;
    bool iso6_raw_dump_wanted = false;
    bool iso6_raw_lead_logged = false;
    void dump_iso6_raw();
    void log_iso6_raw_lead();
    short iso6_hist[MAX_DATA_ENDPOINTS][ISO6_HIST];  // XOR of packet n at [n % ISO6_HIST], -1 if not a full slice
    uint64_t iso6_received[MAX_DATA_ENDPOINTS];      // packets received per endpoint
    uint64_t iso6_skip[MAX_DATA_ENDPOINTS];          // packets to drop on arrival to reach the new alignment
    // Whether each stream has delivered a packet with something in it since
    // it was started or restarted; see handle_iso6_packet().
    bool iso6_begun[MAX_DATA_ENDPOINTS] = {};
    bool iso6_meta_begun = false;
    struct RecentMeta { uint64_t index; unsigned char c0, c1; };
    std::deque<RecentMeta> recent_meta;              // the last ISO6_HIST metas (iso6 and iso1)
    int meta_misses = 0;
    int metas_in_step = 0;                       // in a row at the expected lag, while the stream is not yet proven
    bool alignment_proven = false;               // the stream has been in step since it started (ISO6_IN_STEP_TO_PROVE)
    uint64_t aligned_from_frame = 0;             // first frame assembled after the last realignment
    bool iso6_realign_wanted = false;
    bool iso1_realign_wanted = false;
    // A meta describes frame (meta index + meta_lag); -1 nominally, and
    // whatever realign_iso6() or realign_iso1() finds when the streams started
    // (or, after a stall, carried on) further apart.
    long meta_lag = -1;
    void iso6_dropped_packet(int ep_index);
    void realign_iso6();
    void realign_iso1();

    // Hand-off between the libusb event thread and the ingest thread.  The
    // event thread must NEVER block on buffer_read_write_mutex: while it
    // is blocked it cannot resubmit bulk URBs, the host controller stops
    // issuing IN tokens, and the device blows the 1 ms drain deadline (the
    // ADC overwrites its double buffer every 2 ms).  Callbacks push raw
    // bytes here under a short-lived lock; the ingest thread does all
    // parsing, validation and o1buffer dispatch.
    struct IngestItem {
        uint8_t kind;        // 0=bulk bytes, 1=iso data, 2=iso6 data, 3=meta, 4=iso6 transfers restarted
        uint8_t ep_index;    // iso6 endpoint index
        std::vector<unsigned char> bytes;
    };
    std::deque<IngestItem> ingest_queue;
    std::mutex ingest_mutex;
    std::condition_variable ingest_cv;
    std::thread *ingest_thread = nullptr;
    bool ingest_stop = false;               // the connection is ending: leave once the queue is empty
    bool ingest_busy = false;               // a batch is being worked through (under ingest_mutex)
    std::condition_variable ingest_idle_cv; // the queue is empty and no batch is being worked through
    void ingest_thread_function();
    void queue_ingest(uint8_t kind, uint8_t ep_index, const unsigned char *data, int length);

    // The gain a frame's samples were taken at.  Firmware 0x0010 tags each
    // frame buffer with the ADC GAIN code its samples were converted at
    // (librador's gainMask >> 2) and, when the gain changed in that buffer,
    // with how many of each channel's samples the DMA had written by then;
    // the first old_samples[ch] samples of the frame are at the previous
    // gain.  Bulk frames carry it in their header, iso frames in the meta
    // that validates them (see AVR_Code/USB_BULK_TEST/src/tiny_adc.h).
    struct FrameGain { uint8_t code; bool switched; uint8_t old_samples[2]; };
    FrameGain frame_gain_from_tag(unsigned char tag, unsigned char counts) const;
    // The gain of the newest sample dispatched; frames whose tag never
    // arrives (an iso frame no meta validated) are taken to be at it.
    uint8_t stream_gain_code = 0;

    // Timebase preservation: lost or torn frames are replaced with a
    // repeat of the last good frame (sample-and-hold) so the sample clock
    // in the o1buffers stays honest instead of silently compressing.  The
    // repeat keeps the gains the frame was taken at.
    unsigned char last_good_frame[ISO_PACKET_SIZE] = {0};
    FrameGain last_good_gain = {0, false, {0, 0}};
    uint8_t last_good_prev_code = 0;
    void dispatch_lost_frames(uint64_t count);
    // Scales a frame's analog samples to the o1buffers' gain-64 steps and
    // adds it; prev_code is the gain of the samples before a switch.
    void add_frame(const unsigned char *frame750, const FrameGain &gain, uint8_t prev_code);

    // iso frames wait here until their gain is final (frame_gain_final; up
    // to a meta transfer's 33 frames, usually), so that they are dispatched
    // with it; one no meta tagged goes with the gain untagged_frame_gain()
    // finds.
    struct PendingFrame { uint64_t index; bool lost; std::array<unsigned char, ISO_PACKET_SIZE> data; };
    std::deque<PendingFrame> pending_frames;
    // counts: the meta's byte 7, kept so that a frame before this one can be
    // given the switch these counts describe (untagged_frame_gain).
    // conflict: two metas matched this frame and disagreed on its gain, so
    // it has none.
    struct FrameGainSlot { uint64_t index; bool known; FrameGain gain; unsigned char counts; bool conflict; };
    FrameGainSlot frame_gain_ring[CSUM_RING_SIZE];
    // Metas matching their frame in a row at the same lag either side of
    // meta_lag: at three, that is the lag (see score_pending_meta).
    int off_lag_run = 0;
    int off_lag_last = 0;
    FrameGain untagged_frame_gain(uint64_t index);
    bool frame_gain_final(uint64_t index);
    // Frames a final, untagged frame waits for a tagged one after it before
    // it goes anyway (frame_gain_final): four meta transfers.
    static const int UNTAGGED_RELEASE_FRAMES = 4 * ISO_PACKETS_PER_CTX;
    int last_matched_half = -1;             // the buffer half the last validated frame came from
    uint64_t last_matched_index = 0;
    void queue_iso_frame(const unsigned char *frame750);  // nullptr: a lost frame
    void flush_iso_frames(bool all);
    // Handles libusb's events for the connection (usb_event_function).
    std::thread *usb_event_thread = nullptr;
    std::atomic<bool> usb_event_thread_stop = false;
    void usb_event_function(libusb_context *ctx);
    void start_stream_threads();
    void stop_stream_threads();
    // A stream's transfers are allocated: from setup_usb_iso() until
    // stop_streaming() has seen them all back and freed them.
    bool stream_exists = false;
    std::thread *daq_thread = nullptr;
    //Control Vars
    uint8_t fGenTriple = 0;
    fGenSettings functionGen_CH1;
    fGenSettings functionGen_CH2;
    double gain_psu = 1;
    double vref_psu = 1.65;
    // PSU calibration offset (volts); see set_psu_calibration_offset.
    double psu_offset = 0;
    uint16_t gainMask = 0x0000;
    double current_scope_gain = 1;
    // o1buffer units per ADC step at the gain set now (the trigger's hysteresis is in ADC steps).
    int trigger_steps_per_lsb() const { return (int)(o1buffer::kNormalisedScopeGain / current_scope_gain); }
    bool synchronous_pause_state = false;
    i2c::i2cDecoder* m_i2c_decoder;

    bool starting_after_flash = false;

    // Firmware identity cache: valid from the first successful reads after
    // connect until teardown_connection.
    uint16_t cached_firmver = 0;
    uint8_t cached_variant = 0;
    bool fw_version_cached = false;
    bool fw_variant_cached = false;

    int flashFirmware(int file_descriptor);
    void closeDevice_cpp();
    int findDevice_cpp();
    void dfu_launch();
    int claim_and_prepare();           // detach kernel driver + claim interface 0
    int check_firmware_and_start_iso();// version/variant check, then iso stream or flash request

    // LIBUSB_CALL matters: it is __stdcall on 32-bit Windows, so without it
    // these friends declare different (cdecl) functions than the callback
    // definitions - a mismatch invisible everywhere else, where the calling
    // conventions coincide.
    friend void LIBUSB_CALL isoCallback(struct libusb_transfer * transfer);
    friend void LIBUSB_CALL metaIsoCallback(struct libusb_transfer * transfer);
    friend void LIBUSB_CALL bulkCallback(struct libusb_transfer * transfer);
    int deviceMode = 0;

    // Transport plumbing (all called on the event-loop thread unless noted)
    int resolve_transport();                     // AUTO -> platform default, macOS iso lockout
    int configure_transport_endpoints();         // fill pipeID/meta/packet sizes
    int start_streaming();                       // claim iface, alt 1, mode and gain, submit transfers
    void stop_streaming();
    int send_mode_and_gain();
    void reset_scope_buffers();
    void dispatch_frame(const unsigned char *frame750, const FrameGain &gain);// deviceMode switch into o1buffers
    void note_frame_csum(unsigned char csum, bool valid);
    void handle_data_iso_packet(unsigned char *data, int length);
    void handle_iso6_packet(int ep_index, unsigned char *data, int length);
    void drain_iso6_queues();
    void handle_meta_packet(unsigned char *data, int length);
    void handle_bulk_bytes(unsigned char *data, int length);
    void note_seq(uint16_t seq);
    void reset_frame_state();
    void reset_alignment_state();

    o1buffer *internal_o1_buffer_375_CHA;
    o1buffer *internal_o1_buffer_375_CHB;
    o1buffer *internal_o1_buffer_750;

    void free_transfers();
    void rearm_or_retire(struct libusb_transfer *transfer);
    // Restarting iso6's transfers together; see hold_for_resync().  Set by the
    // ingest thread, the rest on the event thread.
    std::atomic<bool> iso6_resync_wanted{false};
    int iso6_resync_held = 0;
    void hold_for_resync();


    std::atomic<bool> iso_thread_shutdown_requested = false;
    std::atomic<int> iso_thread_shutdown_remaining_transfers = NUM_FUTURE_CTX;
    // Held while a callback decides whether to resubmit its transfer (and
    // while it resubmits), and while stop_streaming() requests the shutdown,
    // so that no transfer is resubmitted once the request is made: the bulk
    // reads stop_streaming() goes on to cancel are then all there are.
    // Callbacks run on the event thread or inside a synchronous control
    // transfer on the caller's thread, so the flag alone left that moment
    // open.
    std::mutex transfer_mutex;
    // Signalled, under transfer_mutex, when the last of the stream's
    // transfers has come back (note_if_stream_ended).
    std::condition_variable transfers_back_cv;
    void note_if_stream_ended();
    // How long a stopping bulk stream's queued reads get to come back by
    // themselves before the rest are cancelled: twice the time a streaming
    // board takes to fill them all at a frame a millisecond (a read ends
    // only when it is full, since a frame is a whole number of packets).
    static constexpr int BULK_DRAIN_MS = 2 * NUM_BULK_CTX * BULK_CTX_SIZE / AIO_BULK_FRAME_XFER;
    // A stream's transfers are in flight (isoThreadIsActive): set as they
    // are submitted, cleared when the last has come back, stopped or failed.
    std::atomic<bool> iso_thread_active = false;
    std::atomic<bool> daq_thread_active = false;

    std::mutex buffer_read_write_mutex;
    // Serialises teardown_connection: during a firmware flash the worker
    // thread and the main thread's disconnect detection can both reach it.
    std::mutex teardown_mutex;

    static SDL_IOStream* open_file(const char * filepath);
};

template <typename T>
void usbCallHandler::setSettingsForChannel(int ch, T channel_scope_settings, o1buffer* ch1_375, o1buffer* ch2_375, o1buffer* ch1_750, bool (o1buffer::*setSettings)(T))
{
    bool trigger_reset_needed;
    if(ch==1) {
        trigger_reset_needed = (ch1_375->*setSettings)(channel_scope_settings);
        if(trigger_reset_needed)
            ch1_375->resetTrigger(trigger_steps_per_lsb(), deviceMode==7);
        trigger_reset_needed = (ch1_750->*setSettings)(channel_scope_settings);
        if(trigger_reset_needed)
            ch1_750->resetTrigger(trigger_steps_per_lsb(), deviceMode==7);
    } else if (ch==2) {
        trigger_reset_needed = (ch2_375->*setSettings)(channel_scope_settings);
        if(trigger_reset_needed)
            ch2_375->resetTrigger(trigger_steps_per_lsb(), deviceMode==7);
    }
}
#endif // USBCALLHANDLER_H
