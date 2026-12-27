#include "usbcallhandler.h"
#include "frame_csum.h"
#if defined(_WIN32) && (!defined(LIBUSB_API_VERSION) || LIBUSB_API_VERSION < 0x0100010C)
#error "Windows builds need libusb_endpoint_set_raw_io(), from libusb 1.0.30 or later (the bundled copy)"
#endif
//#include <stdio.h>
#include <cstring>
#include <algorithm>
#include <fstream>
#include <string>

#include <math.h>
#include "logging_internal.h"
#include "uartstyledecoder.h"
#include <mutex>
#include <stdexcept>
#include <thread>

#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_thread.h>
#include "librador_platform.h"

// ---------------------------------------------------------------------------
// Frame ingestion.  All transports normalise to frames of the rate tier's size (frame_bytes()) dispatched
// into the o1buffers by device mode, with validity accounting fed by the
// per-frame headers (see the AIO_* notes in usbcallhandler.h).
// ---------------------------------------------------------------------------

// o1buffer steps (gain 64) per ADC step, by ADC GAIN code: 1, 2, 4, 8, 16,
// 32, 64 and 0.5.
static const int kStepsPerAdcStep[8] = {64, 32, 16, 8, 4, 2, 1, 128};

// How many conversions were already under way in the ADC when the firmware
// set a new gain, by rate tier, device mode and channel: a switched frame's
// first n + this samples are at the previous gain, n being the count the
// firmware sends.  The firmware takes the count as of a conversion of ADC
// channel 0 and writes the gain a fixed time after it (AVR_Code tiny_adc.c),
// so these are constants of that timing and of each mode's ADC set-up in each
// tier.  Measured on the board (air, 2026-12-05, with PR #503's build, then
// numbered 0x0011) with DC levels on both inputs: for each tier and mode the
// write was moved across a whole sample period to find the delays that give
// these values, and set in the middle of them (the table in tiny_adc.c); then
// 150 switches each in modes 0, 2, 6 and 7 over bulk and iso6 gave these
// every time (tier 1000 over bulk with the board on the computer's own port:
// through a USB 2.0 hub that tier loses frames).  Mode 1 is CH1 alone, as
// mode 0; modes 3 and 4 have no analog input.
static const uint8_t kSwitchPipeline[3][8][2] = {
    // tier 500
    {{2, 0}, {2, 0}, {2, 2}, {0, 0}, {0, 0}, {0, 0}, {2, 0}, {3, 0}},
    // tier 750 (the values of firmware 0x0010 to 0x0013)
    {{3, 0}, {3, 0}, {2, 2}, {0, 0}, {0, 0}, {0, 0}, {4, 0}, {4, 0}},
    // tier 1000
    {{2, 0}, {2, 0}, {2, 3}, {0, 0}, {0, 0}, {0, 0}, {3, 0}, {3, 0}},
};

usbCallHandler::FrameGain usbCallHandler::frame_gain_from_tag(unsigned char tag, unsigned char counts) const {
    FrameGain g;
    g.code = tag & 0x07;
    g.switched = (tag & 0x08) != 0;
    const int mode = deviceMode & 7;
    g.old_samples[0] = g.switched ? (counts & 0x0f) + kSwitchPipeline[rate_tier][mode][0] : 0;
    g.old_samples[1] = g.switched ? (counts >> 4) + kSwitchPipeline[rate_tier][mode][1] : 0;
    return g;
}

// One channel's raw samples into gain-64 steps: the first `old` at prev_code's
// gain, the rest at code's.
template <typename Raw>
static void scale_samples(const Raw *raw, int n, int old, uint8_t prev_code, uint8_t code, int *out){
    for(int i = 0; i < n; i++){
        out[i] = (int)raw[i] * kStepsPerAdcStep[(i < old ? prev_code : code) & 7];
    }
}

void usbCallHandler::add_frame(const unsigned char *frame, const FrameGain &gain, uint8_t prev_code){
    const int n = half_bytes();
    int a[MAX_FRAME_BYTES], b[MAX_FRAME_BYTES / 2];
    const signed char *s8 = (const signed char *)frame;
    switch(deviceMode){
    case 0:
        scale_samples(s8, n, gain.old_samples[0], prev_code, gain.code, a);
        internal_o1_buffer_CHA->addVector(a, n);
        break;
    case 1:
        scale_samples(s8, n, gain.old_samples[0], prev_code, gain.code, a);
        internal_o1_buffer_CHA->addVector(a, n);
        internal_o1_buffer_CHB->addVector((unsigned char*) &frame[n], n);
        break;
    case 2:
        scale_samples(s8, n, gain.old_samples[0], prev_code, gain.code, a);
        scale_samples(s8 + n, n, gain.old_samples[1], prev_code, gain.code, b);
        internal_o1_buffer_CHA->addVector(a, n);
        internal_o1_buffer_CHB->addVector(b, n);
        break;
    case 3:
        internal_o1_buffer_CHA->addVector((unsigned char*) frame, n);
        break;
    case 4:
        internal_o1_buffer_CHA->addVector((unsigned char*) frame, n);
        internal_o1_buffer_CHB->addVector((unsigned char*) &frame[n], n);
        break;
    case 6:
        scale_samples(s8, frame_bytes(), gain.old_samples[0], prev_code, gain.code, a);
        internal_o1_buffer_fast->addVector(a, frame_bytes());
        break;
    case 7: {
        // 12-bit left-adjusted results, inverted (the multimeter's input).
        int raw12[MAX_FRAME_BYTES / 2];
        for(int i = 0; i < n; i++){
            const short v = (short)(frame[2 * i] | (frame[2 * i + 1] << 8));
#ifdef MULTIMETER_INVERT
            raw12[i] = -v >> 4;
#else
            raw12[i] = v >> 4;
#endif
        }
        scale_samples(raw12, n, gain.old_samples[0], prev_code, gain.code, a);
        internal_o1_buffer_CHA->addVector(a, n);
        break;
    }
    }
}

void usbCallHandler::dispatch_frame(const unsigned char *frame, const FrameGain &gain){
    if(stream_start_frames_to_drop > 0){
        stream_start_frames_to_drop--;
        stream_gain_code = gain.code;
        return;
    }
    const uint8_t prev_code = stream_gain_code;
    buffer_read_write_mutex.lock();
    add_frame(frame, gain, prev_code);
    buffer_read_write_mutex.unlock();
    stream_gain_code = gain.code;
    memcpy(last_good_frame, frame, frame_bytes());
    last_good_gain = gain;
    last_good_prev_code = prev_code;
}

void usbCallHandler::dispatch_lost_frames(uint64_t count){
    // Sample-and-hold filler for frames that never arrived intact.  Bounded
    // so a long stall (unplug, debugger pause) cannot flood the buffers.
    if(stream_start_frames_to_drop > 0){
        const uint64_t dropped = std::min<uint64_t>(count, (uint64_t)stream_start_frames_to_drop);
        stream_start_frames_to_drop -= (int)dropped;
        count -= dropped;
    }
    if(count > 250){
        count = 250;
    }
    buffer_read_write_mutex.lock();
    for(uint64_t i = 0; i < count; i++){
        add_frame(last_good_frame, last_good_gain, last_good_prev_code);
    }
    buffer_read_write_mutex.unlock();
}

// iso frames, in order, until their gain is known (see pending_frames).
void usbCallHandler::queue_iso_frame(const unsigned char *frame){
    PendingFrame f;
    f.index = data_frame_counter;
    f.lost = frame == nullptr;
    if(frame) memcpy(f.data.data(), frame, frame_bytes());
    pending_frames.push_back(f);
}

// Dispatches waiting iso frames from the oldest while each one's gain is
// known, its meta can no longer arrive, or `all`.  A lost frame is a repeat
// of the last good one, which keeps its own gains, so it needs no tag.
void usbCallHandler::flush_iso_frames(bool all){
    while(!pending_frames.empty()){
        const PendingFrame &f = pending_frames.front();
        if(f.lost){
            dispatch_lost_frames(1);
            pending_frames.pop_front();
            continue;
        }
        // score_pending_meta() scores a meta once its candidate frames are in,
        // or as its queue nears the ring's length, so a frame this far back
        // has had every chance of a meta.
        const bool out_of_reach = data_frame_counter - f.index > (uint64_t)(CSUM_RING_SIZE / 2);
        if(!all && !out_of_reach && !frame_gain_final(f.index)) return;
        const FrameGainSlot &slot = frame_gain_ring[f.index % CSUM_RING_SIZE];
        const bool known = slot.known && slot.index == f.index;
        dispatch_frame(f.data.data(), known ? slot.gain : untagged_frame_gain(f.index));
        pending_frames.pop_front();
    }
}

// Whether frame `index`'s gain is final, so that it can go to the buffers.
// No meta still to be scored may be able to tag it: metas are scored in
// order, a meta matches frames from its own slot + meta_lag - 2 on, and lag
// adoption (score_pending_meta) can lower meta_lag by 2 before the next one
// is scored, so frames below next meta + meta_lag - 4 are out of every
// pending meta's reach.  A frame no meta tagged also needs the first tagged
// frame after it to be final, since untagged_frame_gain() infers its gain
// from that one.  When the scored metas tagged no frame for
// UNTAGGED_RELEASE_FRAMES, there is none to wait for (each meta that matched
// nothing was counted as a bad frame): the frame goes with the gain before.
// Waiting instead for a frame to leave the checksum ring's reach held it,
// and every frame queued behind it, for about a second: in a VM, where a
// meta now and then matches nothing, the samples reached the buffers in
// one-second bursts, a second late.
bool usbCallHandler::frame_gain_final(uint64_t index){
    const long next_meta = pending_meta.empty() ? (long)meta_frame_counter : (long)pending_meta.front().index;
    const long final_below = next_meta + meta_lag - 4;
    if((long)index >= final_below) return false;
    for(uint64_t i = index; (long)i < final_below && i < data_frame_counter; i++){
        const FrameGainSlot &s = frame_gain_ring[i % CSUM_RING_SIZE];
        if(s.known && s.index == i) return true;
    }
    return data_frame_counter - index > (uint64_t)UNTAGGED_RELEASE_FRAMES;
}

// The gain of iso frame `index`, which no meta tagged (its meta was lost, or
// the alignment with the metas was in doubt), from the first tagged frame
// after it.  The gain only changes in a switched frame, and the buffer after
// a switched one carries the new gain unswitched: so when that frame is the
// next one and the one before was tagged, this one was the switched frame,
// with the counts its successor's meta still carries (the firmware keeps
// them until the next switch).  When the untagged run it belongs to is two
// frames or more, the switch was in one of them and which is unknown: each
// counts as a bad frame and keeps the gain before.  (Judging each frame of
// a run by its own distance from the tag rebuilt the switch in the run's
// last frame, a frame late, whenever it was in an earlier one.)
// Counts of 0xFF say the gain was last set by a full mode set, which
// restarts the buffers (and set_device_mode() discards what came before).
usbCallHandler::FrameGain usbCallHandler::untagged_frame_gain(uint64_t index){
    const FrameGain before{stream_gain_code, false, {0, 0}};
    for(uint64_t i = index + 1; i < data_frame_counter && i - index < (uint64_t)CSUM_RING_SIZE; i++){
        const FrameGainSlot &s = frame_gain_ring[i % CSUM_RING_SIZE];
        if(!(s.known && s.index == i)) continue;
        if(s.gain.switched || s.gain.code == stream_gain_code || s.counts == 0xFF) return before;
        const FrameGainSlot &p = frame_gain_ring[(index - 1) % CSUM_RING_SIZE];
        const bool previous_tagged = index > 0 && p.known && p.index == index - 1;
        if(i == index + 1 && previous_tagged) return frame_gain_from_tag(s.gain.code | 0x08, s.counts);
        frames_bad_checksum++;
        return before;
    }
    return before;
}

void usbCallHandler::note_frame_csum(unsigned char csum, bool valid){
    frame_csum_ring[data_frame_counter % CSUM_RING_SIZE] = csum;
    frame_csum_valid[data_frame_counter % CSUM_RING_SIZE] = valid;
    data_frame_counter++;
    // A newly noted frame may complete the candidate window of a waiting meta.
    score_pending_meta();
    flush_iso_frames(false);
}

void usbCallHandler::note_seq(uint16_t seq, uint8_t marker){
    // An ISO completion can re-arm the same meta twice.
    if(!seq_started || seq != last_seq)
        acquisition.observe(marker);
    if(seq_started){
        uint16_t expect = (uint16_t)(last_seq + 1);
        int16_t delta = (int16_t)(seq - expect);
        if(delta > 0){
            frames_dropped += delta;
        }
        // delta < 0: the device re-sent a header it had already sent (its
        // meta endpoint was re-armed before the SOF latched a new one) or
        // the stream restarted.  Neither is a drop; previously this added
        // 65535 to frames_dropped.
    }
    seq_started = true;
    last_seq = seq;
}

void usbCallHandler::reset_frame_state(){
    acquisition.reset();
    seq_started = false;
    // The frame counter restarts, so frames still waiting for their gain go
    // now, with what is known of it.
    flush_iso_frames(true);
    for(int i = 0; i < CSUM_RING_SIZE; i++) frame_gain_ring[i] = FrameGainSlot{};
    off_lag_run = 0;
    last_matched_half = -1;
    data_frame_counter = 0;
    meta_frame_counter = 0;
    pending_meta.clear();
    bulk_stream.clear();
    for(int i = 0; i < CSUM_RING_SIZE; i++) frame_csum_valid[i] = false;
    for(int k = 0; k < MAX_DATA_ENDPOINTS; k++){
        iso6_queues[k].clear();
        iso6_received[k] = 0;
        iso6_skip[k] = 0;
        iso6_begun[k] = false;
        for(int i = 0; i < ISO6_HIST; i++) iso6_hist[k][i] = -1;
    }
    iso6_meta_begun = false;
    recent_meta.clear();
    meta_misses = 0;
    aligned_from_frame = 0;
    iso6_realign_wanted = false;
    iso1_realign_wanted = false;
    iso6_restart_asked = false;
    iso6_wide_after = 0;
    meta_lag = -1;
    // Until a frame says otherwise, the gain is the one last set.
    stream_gain_code = (gainMask >> 2) & 0x07;
}

// The transfers were restarted (hold_for_resync): what follows is a new
// stream.  The metas still waiting for their frames never get them.
void usbCallHandler::iso6_restarted(){
    frames_unvalidated += pending_meta.size();
    reset_frame_state();
    stream_start_frames_to_drop = STREAM_START_DROP_FRAMES;
}

void usbCallHandler::reset_frame_stats(){
    frames_ok = 0;
    frames_bad_checksum = 0;
    frames_dropped = 0;
    frames_unvalidated = 0;
}

void usbCallHandler::get_frame_stats(uint64_t *ok, uint64_t *bad_checksum, uint64_t *dropped, uint64_t *unvalidated){
    if(ok) *ok = frames_ok.load();
    if(bad_checksum) *bad_checksum = frames_bad_checksum.load();
    if(dropped) *dropped = frames_dropped.load();
    if(unvalidated) *unvalidated = frames_unvalidated.load();
}

// iso1 data packet: one packet per frame, frame_bytes() when healthy.
void usbCallHandler::handle_data_iso_packet(unsigned char *data, int length){
    if(length == frame_bytes()){
        queue_iso_frame(data);
        note_frame_csum(frame_csum::iso_frame_csum(data, rate_tier), true);
    } else {
        // Device skipped this frame (or partial) - hole in the stream.
        queue_iso_frame(nullptr);
        note_frame_csum(0, false);
        if(length != 0) frames_bad_checksum++;
    }
}

// iso6: queue per-endpoint packets, assemble frames in lockstep once all
// six endpoints have delivered their slice of the frame.
//
// A stream counts from its first packet that carries a slice.  Transfers that
// have just been started can come back with their first packets empty, and
// not the same number on each endpoint: after hold_for_resync() resubmitted
// everything on 32-bit Windows 10, endpoint 0 began with 15 to 18 more or
// fewer empty packets than the other five, though the first packets with
// data arrived within a frame or two of each other on all six.  Counted as
// frames, those empty packets put the endpoints 17 to 19 frames apart, beyond
// what realign_iso6() searches, so every restart ended in another: 20 in a
// row in one session, which never produced a good frame.  The meta stream
// counts from its first meta in the same way.
void usbCallHandler::handle_iso6_packet(int ep_index, unsigned char *data, int length){
    if(!iso6_begun[ep_index]){
        if(length != iso6_slice_bytes()) return;
        iso6_begun[ep_index] = true;
    }
    const uint64_t n = iso6_received[ep_index]++;
    if(length == iso6_slice_bytes()){
        // This slice's share of its frame's checksum (frame_csum.h), over the
        // slice's payload only: the XOR of a frame's six shares is the
        // checksum its meta carries, which is what the alignment searches
        // work from.
        iso6_hist[ep_index][n % ISO6_HIST] = frame_csum::iso_slice_csum(data, ep_index, rate_tier);
    } else {
        iso6_hist[ep_index][n % ISO6_HIST] = -1;
    }
    if(iso6_skip[ep_index]){
        // realign_iso6() moved this endpoint on past this packet.
        iso6_skip[ep_index]--;
        iso6_dropped_packet(ep_index);
        return;
    }
    iso6_queues[ep_index].emplace_back(data, data + length);
    // An endpoint whose queue passes ISO6_QUEUE_LIMIT is further ahead of
    // another than every queued transfer explains.  The one behind does not
    // catch up: it delivers a packet a frame like the others, so no frame
    // would be whole again.
    if(iso6_queues[ep_index].size() > ISO6_QUEUE_LIMIT){
        ask_for_iso6_restart("an endpoint has fallen out of reach of the others");
    }
}

// On the ingest thread: asks the event thread for a restart (hold_for_resync),
// once until it has happened, since packets from before it are still coming
// through here for a moment after the event thread has done it.
void usbCallHandler::ask_for_iso6_restart(const char *why){
    if(iso6_restart_asked) return;
    iso6_restart_asked = true;
    LIBRADOR_LOG(LOG_DEBUG, "iso6: %s; restarting the transfers together\n", why);
    iso6_resync_wanted = true;
}

// A packet left an endpoint's queue without being assembled.  On endpoint 0
// that is a lost frame: noting it keeps data_frame_counter equal to endpoint
// 0's packet number, which meta pairing and realign_iso6() rely on.
void usbCallHandler::iso6_dropped_packet(int ep_index){
    if(ep_index == 0){
        queue_iso_frame(nullptr);
        note_frame_csum(0, false);
    }
}

void usbCallHandler::drain_iso6_queues(){
    while(true){
        for(int k = 0; k < AIO_EP_ISO6_COUNT; k++){
            if(iso6_queues[k].empty()) return;
        }
        unsigned char frame[MAX_FRAME_BYTES];
        bool complete = true;
        int off = 0;
        for(int k = 0; k < AIO_EP_ISO6_COUNT; k++){
            std::vector<unsigned char> &pkt = iso6_queues[k].front();
            if(pkt.size() != iso6_slice_bytes()){
                complete = false;
            } else if(complete){
                memcpy(&frame[off], pkt.data(), iso6_slice_used(k));
                off += iso6_slice_used(k);
            }
            iso6_queues[k].pop_front();
        }
        if(complete){
            queue_iso_frame(frame);
            note_frame_csum(frame_csum::iso_frame_csum(frame, rate_tier), true);
        } else {
            queue_iso_frame(nullptr);
            note_frame_csum(0, false);
        }
    }
}

// Meta packet (iso transports): EB 58 seqL seqH csum_half0 csum_half1
// usb_state mode, describing the previous frame (lag-1).  Because the meta
// and data URB streams can start a frame or two apart, each meta is matched
// against a small window of recent frame checksums.  The match is deferred
// until that window has been assembled: on iso6 the data slices of the
// meta's own block are often still queued when the meta is processed
// (the ingest thread sees a block's six data URBs and its meta URB in one
// batch, and iso6 frames are only assembled by drain_iso6_queues()), and
// scoring immediately then mis-reported about 0.6% bad and 12%
// unvalidated frames on a healthy stream.
void usbCallHandler::handle_meta_packet(unsigned char *data, int length){
    if(active_transport == LABRADOR_TRANSPORT_ISO6 && !iso6_meta_begun){
        // As for the data endpoints (handle_iso6_packet): the empty packets a
        // freshly started stream begins with are not counted.
        if(length == 0) return;
        iso6_meta_begun = true;
    }
    meta_frame_counter++;
    if(length == 0) return;   // device had no meta armed that frame
    if(length != AIO_META_PACKET_SIZE || data[0] != AIO_HDR_MAGIC0 || !aio_header_matches(data[1], AIO_HDR_MAGIC1_META)){
        frames_bad_checksum++;  // corrupt meta counts against validity
        return;
    }
    note_seq((uint16_t)(data[2] | (data[3] << 8)), data[1]);
    pending_meta.push_back({meta_frame_counter - 1, data[4], data[5], data[6], data[7]});
    recent_meta.push_back({meta_frame_counter - 1, data[4], data[5]});
    if(recent_meta.size() > ISO6_HIST) recent_meta.pop_front();
    score_pending_meta();
    flush_iso_frames(false);
}

// Scores every pending meta whose candidate frames (meta_lag -2..+2 around
// its slot; meta_lag is -1 nominally) have all been noted, or which would
// otherwise fall out of the checksum ring.  Called whenever a meta or a
// frame arrives.
void usbCallHandler::score_pending_meta(){
    while(!pending_meta.empty()){
        const PendingMeta &p = pending_meta.front();
        const bool window_complete = (long)data_frame_counter > (long)p.index + meta_lag + 2;
        const bool about_to_lap = pending_meta.size() > CSUM_RING_SIZE / 2;
        if(!window_complete && !about_to_lap) return;
        bool any_candidate = false;
        // The expected lag first, then one either side, then two: the first
        // frame that matches one of the meta's checksums is the one it
        // describes.  (Requiring the match to be the only one in the window
        // left too many frames untagged when the checksum was an XOR, which
        // takes few values on a signal near zero, so that a neighbour often
        // matched too.  With the CRC a neighbour matches by chance once in
        // 256, or when it holds the same bytes.)
        static const int kLagOrder[5] = {0, -1, 1, -2, 2};
        int hit_lag = 0;
        long hit_idx = -1;
        bool hit_m0 = false, hit_m1 = false;
        for(int o = 0; o < 5; o++){
            long idx = (long)p.index + meta_lag + kLagOrder[o];
            if(idx < 0 || idx >= (long)data_frame_counter) continue;
            if((long)data_frame_counter - idx > CSUM_RING_SIZE) continue;
            int slot = idx % CSUM_RING_SIZE;
            if(!frame_csum_valid[slot]) continue;
            any_candidate = true;
            const bool m0 = frame_csum_ring[slot] == p.c0, m1 = frame_csum_ring[slot] == p.c1;
            if(m0 || m1){
                hit_idx = idx;
                hit_lag = kLagOrder[o];
                hit_m0 = m0;
                hit_m1 = m1;
                break;
            }
        }
        const bool matched = hit_idx >= 0;
        if(matched){
            // Which buffer half the frame was (the meta has both halves'
            // checksums and tags).  When both checksums match, the halves
            // alternate frame by frame.
            int half = hit_m0 ? 0 : 1;
            if(hit_m0 && hit_m1 && last_matched_half >= 0)
                half = ((uint64_t)hit_idx - last_matched_index) % 2 ? 1 - last_matched_half : last_matched_half;
            last_matched_half = half;
            last_matched_index = (uint64_t)hit_idx;
            const FrameGain g = frame_gain_from_tag(half ? p.tags >> 4 : p.tags & 0x0f, p.counts);
            FrameGainSlot &s = frame_gain_ring[hit_idx % CSUM_RING_SIZE];
            if(s.index == (uint64_t)hit_idx && (s.known || s.conflict)){
                // A second meta matched this frame too: if the two disagree on
                // its gain, it has none.
                if(s.conflict || s.gain.code != g.code || s.gain.switched != g.switched){
                    s.known = false;
                    s.conflict = true;
                }
            } else {
                s = {(uint64_t)hit_idx, true, g, p.counts, false};
            }
            // The lag the metas keep matching at is the lag: a session can
            // settle one off, and the metas then never miss, so realign_iso1/6
            // never runs.
            if(hit_lag == 0){
                off_lag_run = 0;
            } else if(off_lag_run > 0 && hit_lag == off_lag_last){
                if(++off_lag_run >= 3){
                    LIBRADOR_LOG(LOG_DEBUG, "meta lag %ld -> %ld: three metas in a row matched there\n", meta_lag, meta_lag + hit_lag);
                    meta_lag += hit_lag;
                    off_lag_run = 0;
                }
            } else {
                off_lag_last = hit_lag;
                off_lag_run = 1;
            }
        }
        if(matched){
            frames_ok++;
            meta_misses = 0;
        } else if(any_candidate){
            frames_bad_checksum++;
            // Ask the ingest loop for realign_iso6() rather than calling it
            // here: it drops packets, which notes frames, which re-enters
            // this function.  Metas describing frames assembled before the
            // last realignment don't count.
            if((long)p.index + meta_lag >= (long)aligned_from_frame &&
               ++meta_misses >= ISO6_MISSES_TO_REALIGN){
                if(active_transport == LABRADOR_TRANSPORT_ISO6) iso6_realign_wanted = true;
                else if(active_transport == LABRADOR_TRANSPORT_ISO1) iso1_realign_wanted = true;
            }
        } else {
            frames_unvalidated++;
        }
        pending_meta.pop_front();
    }
}

// The wide search, for when the start-order one in realign_iso6() finds
// nothing.  It covers two things that one cannot reach:
//  - any order, a few frames either way.  A stream that loses packets
//    mid-stream leaves each endpoint (and the metas) off by its own number of
//    frames, in no particular order (seen in Windows and Linux VMs, where the
//    start-order search then failed for the rest of the stream).
//  - start order over a spread far wider than ISO6_MAX_SPREAD.  On Windows
//    the seven first transfers are sometimes submitted tens of milliseconds
//    apart, so the first streams have run that many frames before the last
//    begins: in Windows 10 and 11 VMs a few starts in a hundred had endpoint
//    0 from 12 to 44 frames ahead of the metas, with the endpoints in
//    between in order.
// Endpoint k's packet for meta j is taken as j + d[k].  Meet in the middle:
// (d0, d1, d2) and (d3, d4, d5) are each taken from `triples`
// (iso6_wide_triples()); for every first triple the XOR of endpoints 0-2's
// checksums on nine key metas, in three groups of three, is indexed; for
// every second triple the XOR endpoints 0-2 would need on a group's three
// metas (one of two values each: a meta gives both buffer halves' checksums)
// is looked up, and every pair found is judged on all the metas like the
// start-order candidates; the first one with at most allowed_misses misses is
// taken (wrong alignments match about 6% of metas).  Such an alignment hits
// every meta of at least one group when allowed_misses < 3, so it is always
// found, unless max_candidates pairs have been judged first: the search stops
// there and sets *gave_up.  The keys only narrow the pairs down when the
// slices' checksums differ; where nearly all of them are alike, nearly every
// pair is found and judged.  hist is endpoint-major, hist_len slots each
// (packet n at n % hist_len, -1 for a short slice); every judged meta's
// packets for every offset in `triples` must be in history.  Returns the best
// alignment's hits, its offsets in d_out; the pairs judged are added to
// *candidates.
namespace {
struct Iso6Meta { uint64_t index; unsigned char c0, c1; };
struct Iso6Triple { short d[3]; };
const int ISO6_KEY_GROUPS = 3;
const int ISO6_KEY_METAS = 3;   // per group: a 24-bit key

// The offsets the wide search tries for three neighbouring endpoints: every
// order within lo..hi, and start order (never rising from one endpoint to the
// next) within lo..hi_start_order.
std::vector<Iso6Triple> iso6_wide_triples(long lo, long hi, long hi_start_order){
    std::vector<Iso6Triple> triples;
    for(long a = lo; a <= hi_start_order; a++){
        for(long b = lo; b <= hi_start_order; b++){
            for(long c = lo; c <= hi_start_order; c++){
                const bool any_order = a <= hi && b <= hi && c <= hi;
                const bool start_order = a >= b && b >= c;
                if(any_order || start_order) triples.push_back({{(short)a, (short)b, (short)c}});
            }
        }
    }
    return triples;
}

int iso6_search_wide(const short *hist, int hist_len, const std::vector<Iso6Meta> &judge,
                     const std::vector<Iso6Triple> &triples, int allowed_misses, long max_candidates, long d_out[6],
                     long *candidates, bool *gave_up){
    *gave_up = false;
    auto at = [&](int k, uint64_t index, long d) -> int {
        return hist[k * hist_len + (long)((index + d) % (uint64_t)hist_len)];
    };
    // XOR of three endpoints' packets for meta j, or -1 if any slice is short.
    auto triple = [&](int k0, const Iso6Triple &t, const Iso6Meta &m) -> int {
        const int x = at(k0, m.index, t.d[0]), y = at(k0 + 1, m.index, t.d[1]), z = at(k0 + 2, m.index, t.d[2]);
        return (x < 0 || y < 0 || z < 0) ? -1 : (x ^ y ^ z);
    };
    std::vector<uint64_t> table[ISO6_KEY_GROUPS];
    for(size_t a = 0; a < triples.size(); a++){
        for(int g = 0; g < ISO6_KEY_GROUPS; g++){
            uint32_t key = 0;
            bool full = true;
            for(int i = 0; i < ISO6_KEY_METAS && full; i++){
                const int x = triple(0, triples[a], judge[g * ISO6_KEY_METAS + i]);
                if(x < 0) full = false;
                key = (key << 8) | (uint32_t)x;
            }
            if(full) table[g].push_back(((uint64_t)key << 32) | (uint64_t)a);
        }
    }
    for(int g = 0; g < ISO6_KEY_GROUPS; g++) std::sort(table[g].begin(), table[g].end());
    int best = -1;
    long judged = 0;
    for(const Iso6Triple &second : triples){
        for(int g = 0; g < ISO6_KEY_GROUPS; g++){
            int xb[ISO6_KEY_METAS];
            bool full = true;
            for(int i = 0; i < ISO6_KEY_METAS && full; i++){
                xb[i] = triple(3, second, judge[g * ISO6_KEY_METAS + i]);
                if(xb[i] < 0) full = false;
            }
            if(!full) continue;
            for(int mask = 0; mask < (1 << ISO6_KEY_METAS); mask++){
                uint32_t target = 0;
                for(int i = 0; i < ISO6_KEY_METAS; i++){
                    const Iso6Meta &m = judge[g * ISO6_KEY_METAS + i];
                    target = (target << 8) | (uint32_t)(xb[i] ^ ((mask >> i) & 1 ? m.c1 : m.c0));
                }
                auto it = std::lower_bound(table[g].begin(), table[g].end(), (uint64_t)target << 32);
                for(; it != table[g].end() && (uint32_t)(*it >> 32) == target; ++it){
                    const Iso6Triple &first = triples[(size_t)(*it & 0xffffffffu)];
                    const long d[6] = {first.d[0], first.d[1], first.d[2], second.d[0], second.d[1], second.d[2]};
                    if(judged == max_candidates){
                        *gave_up = true;
                        return best;
                    }
                    judged++;
                    (*candidates)++;
                    int hits = 0, misses = 0;
                    for(const Iso6Meta &m : judge){
                        int x = 0;
                        bool slices = true;
                        for(int k = 0; k < 6 && slices; k++){
                            const int v = at(k, m.index, d[k]);
                            if(v < 0) slices = false;
                            else x ^= v;
                        }
                        if(slices && (x == m.c0 || x == m.c1)) hits++;
                        else if(++misses > allowed_misses) break;
                    }
                    if(hits > best){
                        best = hits;
                        for(int k = 0; k < 6; k++) d_out[k] = d[k];
                        if(best >= (int)judge.size() - allowed_misses) return best;
                    }
                }
            }
        }
    }
    return best;
}
}

// Finds the endpoint shifts and meta lag under which the recent metas match
// the data, and moves the iso6 queues to that alignment.  Frame m is taken
// as endpoint 0's packet m and endpoint k's packet m + shift[k]; a meta with
// index j describes frame j + lag.
//
// submit_iso_transfers() submits each stream's first transfer in order (data
// endpoints 0 to 5, then the meta endpoint) and hosts start isochronous
// transfers as soon as they can, so each stream starts on the same frame as
// the one before it or a later one.  An endpoint that starts d frames after
// endpoint 0 has shift -d, so the shifts never rise from one endpoint to the
// next; and since a meta describes the frame before its own, the lag is
// -1 - shift[5] plus however many frames the metas started after endpoint 5.
// Every such alignment whose seven streams started within ISO6_MAX_SPREAD
// frames is tried against the last ISO6_JUDGE_METAS metas (18,564
// candidates, most rejected at their third mismatch), and one is taken only
// if 90% of those metas match it.  Measured on air: wrong alignments match
// about 6% of metas, the right one 99%.
void usbCallHandler::realign_iso6(){
    iso6_realign_wanted = false;
    meta_misses = 0;
    const auto search_start = std::chrono::steady_clock::now();
    const int n_ep = AIO_EP_ISO6_COUNT;
    // A meta with index j is checked against packet j + lag + shift[k] of
    // each endpoint, which runs from j - 1 (every stream started together)
    // to j + ISO6_MAX_SPREAD - 1 (endpoint 0 alone, with the metas a full
    // spread after it).
    const long first_needed = -1;
    const long last_needed = ISO6_MAX_SPREAD - 1;
    // The most recent metas whose packets are in every endpoint's history
    // for any candidate.
    std::vector<RecentMeta> judge;
    for(auto it = recent_meta.rbegin(); it != recent_meta.rend() && (int)judge.size() < ISO6_JUDGE_METAS; ++it){
        bool in_history = (long)it->index + first_needed >= 0;
        for(int k = 0; k < n_ep && in_history; k++){
            if((long)it->index + first_needed < (long)iso6_received[k] - ISO6_HIST) in_history = false;
            if((long)it->index + last_needed >= (long)iso6_received[k]) in_history = false;
        }
        if(in_history) judge.push_back(*it);
    }
    if((int)judge.size() < ISO6_JUDGE_METAS) return;   // too early; tried again after more misses
    const int allowed_misses = ISO6_JUDGE_METAS / 10;
    int best_hits = -1;
    long best_lag = 0;
    int best_shift[MAX_DATA_ENDPOINTS] = {0};
    // Walks every 0 = shift[0] >= shift[1] >= ... >= shift[5] >= -ISO6_MAX_SPREAD
    // once, starting from all zeros.
    int shift[MAX_DATA_ENDPOINTS] = {0};
    long candidates = 0;
    for(bool more = true; more; ){
        for(long meta_delay = 0; meta_delay <= ISO6_MAX_SPREAD + shift[n_ep - 1]; meta_delay++){
            candidates++;
            const long lag = -1 - shift[n_ep - 1] + meta_delay;
            int hits = 0;
            int misses = 0;
            for(const RecentMeta &m : judge){
                int x = 0;
                bool full = true;
                for(int k = 0; k < n_ep && full; k++){
                    const short v = iso6_hist[k][((long)m.index + lag + shift[k]) % ISO6_HIST];
                    if(v < 0) full = false;
                    else x ^= v;
                }
                if(full && (x == m.c0 || x == m.c1)) hits++;
                else if(++misses > allowed_misses) break;
            }
            if(hits > best_hits){
                best_hits = hits;
                best_lag = lag;
                for(int k = 0; k < n_ep; k++) best_shift[k] = shift[k];
            }
        }
        // Next sequence: lower the last shift that can still go lower, and
        // bring every later one down to it.
        int k = n_ep - 1;
        while(k > 0 && shift[k] == -ISO6_MAX_SPREAD) k--;
        more = k > 0;
        if(more){
            shift[k]--;
            for(int i = k + 1; i < n_ep; i++) shift[i] = shift[k];
        }
    }
    // Nothing in start order within ISO6_MAX_SPREAD: the wide search
    // (iso6_search_wide), but at most once every ISO6_WIDE_BACKOFF metas while
    // it keeps failing (once every transfer's worth in a stream's first
    // ISO6_WIDE_SETTLE), since it costs tens of milliseconds of the ingest
    // thread (ISO6_WIDE_MAX_CANDIDATES keeps it to that).
    const char *found_by = "start order";
    if(best_hits < ISO6_JUDGE_METAS - allowed_misses && recent_meta.back().index >= iso6_wide_after){
        const long lo = first_needed - ISO6_ANY_ORDER_SLACK;
        const long hi = ISO6_WIDE_SPREAD - 1;
        static const std::vector<Iso6Triple> triples = iso6_wide_triples(lo, last_needed + ISO6_ANY_ORDER_SLACK, hi);
        std::vector<Iso6Meta> judge_wide;
        for(auto it = recent_meta.rbegin(); it != recent_meta.rend() && (int)judge_wide.size() < ISO6_JUDGE_METAS; ++it){
            bool in_history = (long)it->index + lo >= 0;
            for(int k = 0; k < n_ep && in_history; k++){
                if((long)it->index + lo < (long)iso6_received[k] - ISO6_HIST) in_history = false;
                if((long)it->index + hi >= (long)iso6_received[k]) in_history = false;
            }
            if(in_history) judge_wide.push_back({it->index, it->c0, it->c1});
        }
        if((int)judge_wide.size() == ISO6_JUDGE_METAS){
            long d[6];
            bool gave_up;
            const int hits = iso6_search_wide(&iso6_hist[0][0], ISO6_HIST, judge_wide, triples, allowed_misses,
                                              ISO6_WIDE_MAX_CANDIDATES, d, &candidates, &gave_up);
            if(hits >= ISO6_JUDGE_METAS - allowed_misses){
                best_hits = hits;
                best_lag = d[0];
                for(int k = 0; k < n_ep; k++) best_shift[k] = (int)(d[k] - d[0]);
                found_by = "wide";
            } else if(recent_meta.back().index < ISO6_WIDE_SETTLE){
                // A stream's first packets do not all follow the alignment it
                // settles into: the search is tried again once another
                // transfer of each stream is in.
                iso6_wide_after = recent_meta.back().index + ISO_PACKETS_PER_CTX;
            } else {
                iso6_wide_after = recent_meta.back().index + ISO6_WIDE_BACKOFF;
                // Out of every search's reach: after a long stall (a Linux VM
                // paused for 3 s) the endpoints carried on up to 32 frames
                // apart, with the same number of packets each.  Restarting the
                // transfers starts them together again, and it is also what a
                // search that gave up comes to: a new stream's alignment is
                // within the start-order search's reach.
                ask_for_iso6_restart(gave_up ? "the slices' checksums are too alike for the wide search"
                                             : "no alignment within reach");
            }
        }
    }
    const long search_us = (long)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - search_start).count();
    if(best_hits < ISO6_JUDGE_METAS - allowed_misses){
        LIBRADOR_LOG(LOG_DEBUG, "iso6: no alignment explains the metas (best %d of %d; %ld candidates in %ld us)\n",
            best_hits, ISO6_JUDGE_METAS, candidates, search_us);
        return;
    }
    // Move every queue forward (never back) until the next packet each will
    // give the lockstep sits best_shift[k] after endpoint 0's.
    long next[MAX_DATA_ENDPOINTS];
    long advance = 0;
    for(int k = 0; k < n_ep; k++){
        next[k] = (long)(iso6_received[k] - iso6_queues[k].size() + iso6_skip[k]);
    }
    for(int k = 0; k < n_ep; k++){
        const long d = (next[k] - next[0]) - best_shift[k];
        if(d > advance) advance = d;
    }
    meta_lag = best_lag;
    off_lag_run = 0;
    for(int k = 0; k < n_ep; k++){
        long move = best_shift[k] + advance - (next[k] - next[0]);
        while(move > 0 && !iso6_queues[k].empty()){
            iso6_queues[k].pop_front();
            iso6_dropped_packet(k);
            move--;
        }
        iso6_skip[k] += move;
    }
    aligned_from_frame = data_frame_counter + iso6_skip[0];
    LIBRADOR_LOG(LOG_DEBUG, "iso6 realigned (%s): endpoint shifts %d %d %d %d %d, meta lag %ld, %d of %d metas matched (%ld candidates in %ld us)\n",
        found_by, best_shift[1], best_shift[2], best_shift[3], best_shift[4], best_shift[5], best_lag, best_hits,
        ISO6_JUDGE_METAS, candidates, search_us);
}

// iso1's data and its metas come from two endpoints, and a host that stops
// servicing them for a while can carry on with them some frames apart: in
// a Linux VM paused for 3 s, no meta matched a frame within meta_lag +-2
// for the rest of the stream (84% of frames counted bad).  The lag is
// searched over every frame the checksum ring still holds, and one is taken
// only if 90% of the last ISO6_JUDGE_METAS metas whose frames are in the
// ring match it.
void usbCallHandler::realign_iso1(){
    iso1_realign_wanted = false;
    meta_misses = 0;
    const int allowed_misses = ISO6_JUDGE_METAS / 10;
    int best_hits = -1;
    long best_lag = meta_lag;
    for(long lag = -ISO_INFLIGHT_FRAMES; lag <= ISO_INFLIGHT_FRAMES; lag++){
        int hits = 0;
        int misses = 0;
        for(auto it = recent_meta.rbegin(); it != recent_meta.rend() && hits + misses < ISO6_JUDGE_METAS; ++it){
            const long idx = (long)it->index + lag;
            if(idx < 0 || idx >= (long)data_frame_counter || (long)data_frame_counter - idx > CSUM_RING_SIZE) continue;
            const int slot = idx % CSUM_RING_SIZE;
            if(frame_csum_valid[slot] && (frame_csum_ring[slot] == it->c0 || frame_csum_ring[slot] == it->c1)) hits++;
            else if(++misses > allowed_misses) break;
        }
        if(hits + misses == ISO6_JUDGE_METAS && hits > best_hits){
            best_hits = hits;
            best_lag = lag;
        }
    }
    if(best_hits < ISO6_JUDGE_METAS - allowed_misses){
        LIBRADOR_LOG(LOG_DEBUG, "iso1: no meta lag explains the metas (best %d of %d)\n", best_hits, ISO6_JUDGE_METAS);
        return;
    }
    LIBRADOR_LOG(LOG_DEBUG, "iso1 realigned: meta lag %ld (was %ld), %d of %d metas matched\n",
        best_lag, meta_lag, best_hits, ISO6_JUDGE_METAS);
    meta_lag = best_lag;
    off_lag_run = 0;
    aligned_from_frame = data_frame_counter;
}

// Bulk stream parser: the payload (frame_bytes()), then the header [EB 57
// seqL seqH lenL lenH csum counts tag], 8 diagnostic bytes and padding to
// the tier's fixed stride (bulk_stride_bytes(); firmware 0x0014 and later;
// counts and tag, the frame's gain: see FrameGain).
void usbCallHandler::handle_bulk_bytes(unsigned char *data, int length){
    // Diagnostic: raw stream capture (LABRADOR_DUMP_BULK=<path>, first 1 MB)
    static FILE *dump_fp = nullptr;
    static long dump_left = -1;
    if(dump_left < 0){
        const char *env = getenv("LABRADOR_DUMP_BULK");
        if(env){ dump_fp = fopen(env, "wb"); dump_left = 1024L*1024L; }
        else dump_left = 0;
    }
    if(dump_fp && dump_left > 0){
        long n = (length < dump_left) ? length : dump_left;
        fwrite(data, 1, n, dump_fp);
        dump_left -= n;
        if(dump_left <= 0){ fclose(dump_fp); dump_fp = nullptr; }
    }
    bulk_stream.insert(bulk_stream.end(), data, data + length);
    const size_t frame = (size_t)frame_bytes(), stride = (size_t)bulk_stride_bytes();
    // pos is a frame start: the payload, then its header at offset frame_bytes().
    size_t pos = 0;
    while(true){
        while(bulk_stream.size() - pos >= stride &&
              !(bulk_stream[pos+frame] == AIO_HDR_MAGIC0 &&
                aio_header_matches(bulk_stream[pos+frame+1], AIO_HDR_MAGIC1_BULK))){
            pos++;
        }
        if(bulk_stream.size() - pos < stride) break;
        const unsigned char *hdr = bulk_stream.data() + pos + frame;
        uint16_t len = hdr[4] | (hdr[5] << 8);
        if(len != frame){ pos++; continue; }
        uint16_t seq = hdr[2] | (hdr[3] << 8);
        unsigned char csum = hdr[6];
        unsigned char *payload = bulk_stream.data() + pos;
        if(seq_started){
            uint16_t expect = (uint16_t)(last_seq + 1);
            if(seq != expect){
                // Device skipped frames: keep the sample clock honest.
                dispatch_lost_frames((uint16_t)(seq - expect));
            }
        }
        note_seq(seq, hdr[1]);
        if(frame_csum::bulk_frame_csum(payload, rate_tier) == csum){
            frames_ok++;
            dispatch_frame(payload, frame_gain_from_tag(hdr[8], hdr[7]));
        } else {
            // Stomped mid-flight by the ADC/DMA loop - substitute a hold of
            // the last good frame rather than plot torn data or silently
            // compress the timebase.
            frames_bad_checksum++;
            dispatch_lost_frames(1);
        }
        pos += stride;
    }
    bulk_stream.erase(bulk_stream.begin(), bulk_stream.begin() + pos);
}

// ---------------------------------------------------------------------------
// Ingest thread: takes raw bytes from the libusb event thread and does all
// parsing / validation / o1buffer dispatch, so the event thread never
// blocks on buffer_read_write_mutex (blocking there stalls URB
// resubmission, the wire NAK-starves, and the device blows its 1 ms drain
// deadline against the 2 ms ADC overwrite horizon).
// ---------------------------------------------------------------------------

void usbCallHandler::queue_ingest(uint8_t kind, uint8_t ep_index, const unsigned char *data, int length){
    // TEMP A/B diagnostic: dispatch inline on the event thread (the
    // pre-ingest-thread behavior) to measure what the ingest thread buys.
    static int inline_dispatch = -1;
    if(inline_dispatch < 0){
        const char *env = getenv("LABRADOR_INLINE_DISPATCH");
        inline_dispatch = (env && env[0] == '1') ? 1 : 0;
    }
    if(inline_dispatch){
        switch(kind){
        case 0: handle_bulk_bytes((unsigned char *)data, length); return;
        case 1: handle_data_iso_packet((unsigned char *)data, length); return;
        case 2: handle_iso6_packet(ep_index, (unsigned char *)data, length);
                drain_iso6_queues(); return;
        case 3: handle_meta_packet((unsigned char *)data, length); return;
        case 4: iso6_restarted(); return;
        }
        return;
    }
    IngestItem item;
    item.kind = kind;
    item.ep_index = ep_index;
    item.bytes.assign(data, data + length);
    {
        std::lock_guard<std::mutex> lock(ingest_mutex);
        // Backstop against an unbounded queue if the ingest thread dies:
        // about 10 s of iso6 (seven items a millisecond).  Dropping items
        // leaves iso6's endpoints out of step, so it must not be reached by
        // an ingest thread that was only held up (a Linux VM held it up for
        // about half a second, 3,234 items; this was 4,096).
        if(ingest_queue.size() > 70000){
            ingest_queue.pop_front();
        }
        ingest_queue.push_back(std::move(item));
    }
    ingest_cv.notify_one();
}

// Windows: the USB threads run ahead of normal-priority work.  A Windows 11
// guest busy with its own background work (100% CPU and thousands of disk
// transfers a second for minutes after an install) held the ingest thread up
// for 6 to 24 s at normal priority, so its hand-off queue overflowed and iso6
// came out of step, in every one of five 60 s streams; at these priorities
// the same conditions cost nothing in four of five and 55 frames in the
// fifth.  The event thread, which resubmits every transfer, goes to
// time-critical, as does libusb's I/O completion thread (deps/libusb patch
// 0002); the ingest thread, which does the per-frame work, to high, where it
// still outranks normal work but can't take a core from the system.
static void raise_usb_thread_priority(SDL_ThreadPriority priority, const char *thread){
#ifdef _WIN32
    if(!SDL_SetCurrentThreadPriority(priority)){
        LIBRADOR_LOG(LOG_WARNING, "couldn't raise the %s thread's priority: %s\n", thread, SDL_GetError());
    }
#else
    (void)priority;
    (void)thread;
#endif
}

void usbCallHandler::ingest_thread_function(){
    LIBRADOR_LOG(LOG_DEBUG, "ingest thread spawned\n");
    raise_usb_thread_priority(SDL_THREAD_PRIORITY_HIGH, "ingest");
    while(true){
        std::deque<IngestItem> batch;
        {
            std::unique_lock<std::mutex> lock(ingest_mutex);
            // The last batch is done.  With nothing queued either, a stream
            // that is stopping has had everything it received worked through
            // (stop_streaming() waits for this).
            ingest_busy = false;
            if(ingest_queue.empty()){
                ingest_idle_cv.notify_all();
            }
            ingest_cv.wait(lock, [this]{ return ingest_stop || !ingest_queue.empty(); });
            if(ingest_queue.empty()){
                break;  // ingest_stop, with nothing left
            }
            batch.swap(ingest_queue);
            ingest_busy = true;
        }
        for(IngestItem &item : batch){
            switch(item.kind){
            case 0:
                handle_bulk_bytes(item.bytes.data(), (int)item.bytes.size());
                break;
            case 1:
                handle_data_iso_packet(item.bytes.data(), (int)item.bytes.size());
                break;
            case 2:
                handle_iso6_packet(item.ep_index, item.bytes.data(), (int)item.bytes.size());
                // Assemble as soon as a frame's six slices are in rather than
                // at the end of the batch, so frames reach the buffers (and
                // the checksum ring) with no batch-sized lag.
                drain_iso6_queues();
                break;
            case 3:
                handle_meta_packet(item.bytes.data(), (int)item.bytes.size());
                break;
            case 4:
                iso6_restarted();
                break;
            }
            if(iso6_realign_wanted){
                realign_iso6();
            }
            if(iso1_realign_wanted){
                realign_iso1();
            }
        }
    }
    LIBRADOR_LOG(LOG_DEBUG, "ingest thread finished\n");
}

// ---------------------------------------------------------------------------
// libusb async callbacks (event-loop thread)
// ---------------------------------------------------------------------------

void usbCallHandler::rearm_or_retire(struct libusb_transfer *transfer){
    std::lock_guard<std::mutex> lock(transfer_mutex);
    if(iso6_resync_wanted && transfer->status == LIBUSB_TRANSFER_NO_DEVICE){
        // The board has gone, so there is nothing to restart, and its alt
        // setting must not be touched (see stop_streaming()).
        iso_thread_shutdown_requested = true;
    }
    if(!iso_thread_shutdown_requested && iso6_resync_wanted){
        hold_for_resync(transfer);
    } else if(!iso_thread_shutdown_requested){
        int error = libusb_submit_transfer(transfer);
        if(error){
            LIBRADOR_LOG(LOG_WARNING, "Error re-arming the endpoint!\n");
            iso_thread_shutdown_requested = true;
            iso_thread_shutdown_remaining_transfers--;
            LIBRADOR_LOG(LOG_WARNING, "Transfer not being rearmed!  %d armed transfers remaining\n", iso_thread_shutdown_remaining_transfers.load());
        }
    } else {
        // Normal teardown: every in-flight transfer retires here once.  Any
        // that were being held for a restart (hold_for_resync) retire with
        // the first of them, since that restart is not going to happen.
        iso_thread_shutdown_remaining_transfers -= iso6_resync_held;
        iso6_resync_held = 0;
        iso_thread_shutdown_remaining_transfers--;
        LIBRADOR_LOG(LOG_DEBUG, "Transfer not being rearmed!  %d armed transfers remaining\n", iso_thread_shutdown_remaining_transfers.load());
    }
    note_if_stream_ended();
}

// With transfer_mutex held: once none of the stream's transfers is in flight
// any more, the stream has ended, whether stop_streaming() asked for that or
// the transfers failed by themselves (the board unplugged), and whoever waits
// for them in stop_streaming() is told.
void usbCallHandler::note_if_stream_ended(){
    if(iso_thread_shutdown_remaining_transfers == 0){
        iso_thread_active = false;
        transfers_back_cv.notify_all();
    }
}

// Restarting iso6's transfers together: each one is held as it comes back
// instead of resubmitted, and once every one is back (about half a second,
// as each covers frames already scheduled) the ingest thread is told to
// start afresh, after every packet already queued, the streaming alt setting
// is deselected and selected again, and they are all submitted again in the
// order a new stream submits them, so the endpoints start within a frame or
// two of each other as they do at a stream's start.
//
// Selecting the alt setting again is what makes it a new stream for
// everything between here and the board.  Resubmitting the transfers alone
// leaves the endpoints running, and whatever has put them out of step can be
// kept there: a VM's redirected USB device queues each endpoint's packets by
// itself, and after its emulated controller skipped two seconds the queues
// held different numbers of them.  Measured in a Windows 10 VM (QEMU,
// usb-redir), four restarts in a row left the endpoints within two frames of
// where they found them, 13 apart in an order realign_iso6() doesn't search,
// and one release's QA restarted 69 times without recovering.  The board
// keeps its mode, gain and generators across it, and numbers its frames from
// 0 again.
//
// A held transfer stays counted as armed.  The stream counts as ended when
// iso_thread_shutdown_remaining_transfers reaches zero, and these callbacks
// run on whichever thread is handling libusb's events, which is the caller's
// own thread while it is inside a synchronous control transfer.  When held
// transfers were counted as retired, the count stood at zero from the last
// one being held until they had all been submitted again, and a stream that
// was looked at in that moment was taken for ended: the teardown freed
// transfers that were still in flight (an access violation on 32-bit
// Windows 10).  If the stream is torn down while transfers are held,
// rearm_or_retire() retires them.
void usbCallHandler::hold_for_resync(struct libusb_transfer *transfer){
    if(transfer->endpoint == meta_pipeID) iso6_metas_stopped = std::chrono::steady_clock::now();
    if(++iso6_resync_held < total_inflight_transfers()) return;
    iso6_resync_held = 0;
    iso6_resync_wanted = false;
    queue_ingest(4, 0, nullptr, 0);
    int submitted = 0;
    int error = libusb_set_interface_alt_setting(handle, claimed_iface, 0);
    if(!error) error = libusb_set_interface_alt_setting(handle, claimed_iface, rate_tier + 1);
    if(!error) error = submit_iso_transfers(&submitted);
    iso_thread_shutdown_remaining_transfers = submitted;
    if(error){
        LIBRADOR_LOG(LOG_WARNING, "iso6: restarting the transfers failed after %d of %d (%s); stopping the stream\n",
            submitted, total_inflight_transfers(), libusb_error_name(error));
        iso_thread_shutdown_requested = true;
        return;
    }
    // The board's new numbering can't show the frames that passed since the
    // last meta, one a millisecond, so they are counted here.  An endpoint two
    // seconds behind keeps the others waiting that long.
    const auto missed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - iso6_metas_stopped).count();
    frames_dropped += (uint64_t)missed;
    LIBRADOR_LOG(LOG_DEBUG, "iso6: restarted all %d transfers together, %lld ms after the last meta\n", submitted, (long long)missed);
}

// A transfer that fails (status other than COMPLETED) still
// spanned num_iso_packets frames on its endpoint, so each of its packets is
// queued empty, to be counted as a lost frame.  Dropping the transfer
// outright would leave that endpoint's packet count, or the meta count,
// num_iso_packets behind the others for the rest of the stream: iso6 would
// assemble every later frame from slices of different milliseconds, and meta
// pairing would compare checksums against the wrong frames.
void LIBUSB_CALL isoCallback(struct libusb_transfer * transfer){
    usbCallHandler *usb_driver = (usbCallHandler *)transfer->user_data;
    const bool transfer_ok = transfer->status == LIBUSB_TRANSFER_COMPLETED;
    // Which data endpoint is this?
    int ep_index = 0;
    if(usb_driver->active_transport == LABRADOR_TRANSPORT_ISO6){
        ep_index = transfer->endpoint - AIO_EP_ISO6_FIRST;
    }
    for(int i=0;i<transfer->num_iso_packets;i++){
        unsigned char *packetPointer = libusb_get_iso_packet_buffer_simple(transfer, i);
        int actual = transfer->iso_packet_desc[i].actual_length;
        if(!transfer_ok || transfer->iso_packet_desc[i].status != LIBUSB_TRANSFER_COMPLETED){
            actual = 0;
        }
        if(usb_driver->active_transport == LABRADOR_TRANSPORT_ISO6){
            usb_driver->queue_ingest(2, (uint8_t)ep_index, packetPointer, actual);
        } else {
            usb_driver->queue_ingest(1, 0, packetPointer, actual);
        }
    }
    usb_driver->rearm_or_retire(transfer);
}

void LIBUSB_CALL metaIsoCallback(struct libusb_transfer * transfer){
    usbCallHandler *usb_driver = (usbCallHandler *)transfer->user_data;
    const bool transfer_ok = transfer->status == LIBUSB_TRANSFER_COMPLETED;
    for(int i=0;i<transfer->num_iso_packets;i++){
        unsigned char *packetPointer = libusb_get_iso_packet_buffer_simple(transfer, i);
        int actual = transfer->iso_packet_desc[i].actual_length;
        if(!transfer_ok || transfer->iso_packet_desc[i].status != LIBUSB_TRANSFER_COMPLETED){
            actual = 0;
        }
        usb_driver->queue_ingest(3, 0, packetPointer, actual);
    }
    usb_driver->rearm_or_retire(transfer);
}

void LIBUSB_CALL bulkCallback(struct libusb_transfer * transfer){
    usbCallHandler *usb_driver = (usbCallHandler *)transfer->user_data;
    if(transfer->status==LIBUSB_TRANSFER_COMPLETED || transfer->status==LIBUSB_TRANSFER_TIMED_OUT)
    {
        if(transfer->actual_length > 0){
            usb_driver->queue_ingest(0, 0, transfer->buffer, transfer->actual_length);
        }
    }
    usb_driver->rearm_or_retire(transfer);
}

const char* usbCallHandler::daq_unit_labels[] = {"Volts", "ADC", "Bits", "None"};// TODO: allow DAQ of decoded chars

std::atomic<uint32_t> g_ctrl_req_counts[256];

// The two stream threads live as long as the connection: the first stream
// start creates them (start_stream_threads) and teardown_connection() ends
// them (stop_stream_threads).  Each stream used to create both and join both
// when it stopped, so every mode change, which stops the stream and starts it
// again, created and joined two threads.  That is where mode changes lose
// their time when the app's threads are short of CPU.  The QA rig's Windows
// guests showed it while the rig launched the app at Below Normal priority
// (its scheduled task's default) on two virtual CPUs that are never idle: in
// one Windows 11 soak, 44 of 2,072 joins took over a second after the
// thread's function had returned (up to 6.7 s) and 16 of 1,963 new threads
// ran their first statement over a second after being created (up to 7.0 s),
// against none over 0.01 s on Linux and macOS.  A stream whose threads had not
// started within two seconds delivered no samples, which is the "sample
// stream stalled" of the December 2026 exploration campaign (finding F9).
// With the process switched to Normal priority inside the same session,
// thread starts and exits of over 0.4 s fell from 78 to 1 on that guest, so
// this is about a machine whose CPU is the bottleneck, not about Windows.
void usbCallHandler::usb_event_function(libusb_context *ctx){
    LIBRADOR_LOG(LOG_DEBUG, "USB event thread spawned\n");
    raise_usb_thread_priority(SDL_THREAD_PRIORITY_TIME_CRITICAL, "USB event");
    struct timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    auto last_stats = std::chrono::steady_clock::now();
    while(!usb_event_thread_stop){
        if(libusb_event_handling_ok(ctx)){
            libusb_handle_events_timeout(ctx, &tv);
        } else {
            // A device is being closed and wants the event lock.
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        auto now = std::chrono::steady_clock::now();
        if(iso_thread_active && now - last_stats > std::chrono::seconds(10)){
            last_stats = now;
            LIBRADOR_LOG(LOG_DEBUG, "frame stats: ok=%llu bad_csum=%llu dropped=%llu unvalidated=%llu (transport %d)\n",
                (unsigned long long)frames_ok.load(), (unsigned long long)frames_bad_checksum.load(),
                (unsigned long long)frames_dropped.load(), (unsigned long long)frames_unvalidated.load(),
                active_transport);
            {
                char req_summary[256];
                int off = 0;
                for(int rc = 0; rc < 256; rc++){
                    uint32_t n = g_ctrl_req_counts[rc].load();
                    if(n && off < 200){
                        off += snprintf(&req_summary[off], sizeof(req_summary)-off, "%02x:%u ", rc, n);
                    }
                }
                LIBRADOR_LOG(LOG_DEBUG, "ctrl sends: %s\n", req_summary);
            }
        }
    }
    LIBRADOR_LOG(LOG_DEBUG, "USB event thread finished\n");
}

void usbCallHandler::start_stream_threads(){
    if(!ingest_thread){
        ingest_thread = new std::thread(&usbCallHandler::ingest_thread_function, this);
    }
    if(!usb_event_thread){
        usb_event_thread = new std::thread(&usbCallHandler::usb_event_function, this, ctx);
    }
}

// The caller holds teardown_mutex and has stopped the stream, so nothing is
// in flight and the ingest queue is empty.
void usbCallHandler::stop_stream_threads(){
    if(usb_event_thread){
        usb_event_thread_stop = true;
        libusb_interrupt_event_handler(ctx);
        usb_event_thread->join();
        delete usb_event_thread;
        usb_event_thread = nullptr;
        usb_event_thread_stop = false;
    }
    if(ingest_thread){
        {
            std::lock_guard<std::mutex> lock(ingest_mutex);
            ingest_stop = true;
        }
        ingest_cv.notify_one();
        ingest_thread->join();
        delete ingest_thread;
        ingest_thread = nullptr;
        ingest_stop = false;
    }
}

usbCallHandler::usbCallHandler(unsigned short VID_in, unsigned short PID_in)
{
    VID = VID_in;
    PID = PID_in;

    internal_o1_buffer_CHA = new o1buffer(scope_sample_rate());
    internal_o1_buffer_CHB = new o1buffer(scope_sample_rate());
    internal_o1_buffer_fast = new o1buffer(fast_sample_rate());
    m_i2c_decoder = new i2c::i2cDecoder(internal_o1_buffer_CHA, internal_o1_buffer_CHB);

    //In case it was deleted before; reset the shared variables.
    iso_thread_shutdown_requested = false;
    iso_thread_shutdown_remaining_transfers = NUM_FUTURE_CTX;
}


usbCallHandler::~usbCallHandler(){
    LIBRADOR_LOG(LOG_DEBUG, "Calling destructor for librador USB call handler\n");

    // Also stops streaming (alt setting 0); without it the board keeps its ISO
    // alt setting selected after exit and the next session degrades or fails to connect.
    teardown_connection();

    if(daq_thread && daq_thread->joinable()){
        daq_thread->join();
    }

    if(ctx){
        libusb_exit(ctx);
        LIBRADOR_LOG(LOG_DEBUG, "Libusb exited\n");
    }

    // The decoder reads the CHA and CHB buffers, so it goes first. Nothing writes the
    // buffers any more: teardown_connection() ended the USB event and ingest threads, and
    // the DAQ thread was joined above.
    delete m_i2c_decoder;
    delete internal_o1_buffer_CHA;
    delete internal_o1_buffer_CHB;
    delete internal_o1_buffer_fast;
    LIBRADOR_LOG(LOG_DEBUG, "librador USB call handler deleted\n");
}

void usbCallHandler::set_bootloader_mode_allowed(bool allowed) {
    if(librador_get_host_hooks().set_bootloader_mode_allowed)
        librador_get_host_hooks().set_bootloader_mode_allowed(allowed);
    LIBRADOR_LOG(LOG_DEBUG, "bootloader_mode_allowed set");
}

// call sequence: usbcallhandler.cpp(requestFirmwareFlash) -> MainActivity.java -> librador -> here, all just to get a dialog window before reset_device (below) triggers a usb permission request
void usbCallHandler::initiateFirmwareFlash()
{
    set_bootloader_mode_allowed(true);
    reset_device(true); // will trigger respondToStartupOrUsbStateChange with the device in bootloader mode.
    // The session ends through the one teardown path, which also ends the
    // stream threads: the event thread must not be handling this context's
    // events when it is destroyed.
    teardown_connection();
    libusb_exit(ctx);
    ctx = nullptr;
}

// The USB controller of a Chromebook's Linux environment is emulated by
// crosvm, the virtual machine ChromeOS runs Linux in, which gives it the PCI
// identity of a Fresco Logic FL1400 (an early USB 3.0 card; what librador does
// differently here is harmless on a real one).  ChromeOS has two kinds of
// Linux environment, and this is the same in both, unlike
// /dev/.cros_milestone.
bool usb_is_crosvm(){
#if defined(__linux__) && !defined(__ANDROID__)
    static const bool crosvm = []{
        // A controller that is not a PCI device (a Raspberry Pi's, for one)
        // has no such files, and the strings stay empty.
        std::string vendor, device;
        std::ifstream("/sys/bus/usb/devices/usb1/../vendor") >> vendor;
        std::ifstream("/sys/bus/usb/devices/usb1/../device") >> device;
        return vendor == "0x1b73" && device == "0x1400";
    }();
    return crosvm;
#else
    return false;
#endif
}

//Initialise libusb
int usbCallHandler::init_libusb(){
    // libusb lists the devices there are when its context is made and then
    // goes by the kernel's events.  None reach the container a Chromebook
    // keeps its Linux programs in, so there a board shared after that is never
    // listed, nor is the bootloader a firmware update waits for.  While no
    // board is open, every look for one therefore starts from a new context.
    const bool look_again = ctx && !handle && usb_is_crosvm();
    if(look_again){
        libusb_exit(ctx);
        ctx = nullptr;
    } else if(ctx){
        // Called every device poll on desktop — stay quiet when already up
        return 1;
    } else LIBRADOR_LOG(LOG_DEBUG, "libusb context is null\n");
#ifdef PLATFORM_ANDROID
    // Android hands us an fd from UsbManager; libusb must not enumerate itself.
    struct libusb_init_option libusb_options[2] = {
        {.option = LIBUSB_OPTION_NO_DEVICE_DISCOVERY},
        {.option = LIBUSB_OPTION_LOG_LEVEL, .value = {.ival = 3}}
    };
    int error = libusb_init_context(&ctx, libusb_options, 2);
#else
    // Desktop: use the classic libusb_init() unconditionally so the binary stays
    // compatible with the older system libusb shipped by long-lived Linux
    // distros (e.g. 1.0.24/1.0.25 on Debian 11-12, Ubuntu 20.04/22.04, Raspberry
    // Pi OS). libusb_init_context() (libusb >= 1.0.27) would only let us pass the
    // log level as an init option, which libusb_set_option() does identically on
    // every libusb >= 1.0.22 — so there is nothing to gain and much to lose by
    // requiring the newer symbol here. (Android still needs the context API for
    // NO_DEVICE_DISCOVERY with fd-passing; that path is above.)
    int error = libusb_init(&ctx);
    if (!error)
        libusb_set_option(ctx, LIBUSB_OPTION_LOG_LEVEL, 3);
#endif
    if(error){
        LIBRADOR_LOG(LOG_WARNING, "libusb_init FAILED\n");
        return -1;
    } else {
        if(!look_again) LIBRADOR_LOG(LOG_DEBUG, "Libusb context initialised\n");
        return 0;
    }
}

int usbCallHandler::setup_usb_control(int file_descriptor){
    LIBRADOR_LOG(LOG_DEBUG, "usbCallHandler::setup_usb_control()\n");
    //Get a handle on the Labrador device
    libusb_wrap_sys_device(ctx, file_descriptor, &handle);

    if(!handle){
        LIBRADOR_LOG(LOG_DEBUG, "DEVICE NOT FOUND\n");
        return -2;
    }
    LIBRADOR_LOG(LOG_DEBUG, "Device found!!\n");
    return claim_and_prepare();
}

int usbCallHandler::claim_and_prepare(){
#ifdef __APPLE__
    // Do NOT claim any interface before the firmware check.  Device-level
    // control transfers work unclaimed on Darwin, and claiming interface 0
    // on a board still running pre-AIO firmware (iso endpoints in alt
    // setting 0) kernel-panics macOS Tahoe.  The streaming interface is
    // claimed in start_streaming() once the firmware is known to be AIO.
    iface0_claimed = false;
    return 0;
#else
    if(libusb_kernel_driver_active(handle, 0)) {
        LIBRADOR_LOG(LOG_DEBUG, "KERNEL DRIVER ACTIVE");
    } else {
        LIBRADOR_LOG(LOG_DEBUG, "KERNEL DRIVER INACTIVE");
    }
    if(libusb_kernel_driver_active(handle, 0)){
        libusb_detach_kernel_driver(handle, 0);
    }

    //Claim interface 0.  On AIO firmware its default alt setting has no
    //endpoints, so this is inert; it exists to keep control transfers
    //working on platforms that expect a claimed interface (WinUSB).
    int error = libusb_claim_interface(handle, 0);
    if(error){
        LIBRADOR_LOG(LOG_WARNING, "libusb_claim_interface FAILED\n");
        libusb_close(handle);
        handle = nullptr;
        return -3;
    } else LIBRADOR_LOG(LOG_DEBUG, "Interface claimed!\n");
    iface0_claimed = true;
    return 0;
#endif
}

int usbCallHandler::set_transport(int transport){
    if(transport < LABRADOR_TRANSPORT_AUTO || transport > LABRADOR_TRANSPORT_BULK){
        return -1;
    }
    requested_transport = transport;
    return 0;
}

int usbCallHandler::get_active_transport(){
    return active_transport;
}

int usbCallHandler::resolve_transport(){
    int t = requested_transport;
    // Developer/test override; same values as LABRADOR_TRANSPORT_*.
    const char *env = getenv("LABRADOR_TRANSPORT");
    if(env && env[0] >= '1' && env[0] <= '3' && env[1] == '\0'){
        t = env[0] - '0';
        LIBRADOR_LOG(LOG_WARNING, "transport overridden to %d via LABRADOR_TRANSPORT\n", t);
    }
    if(t == LABRADOR_TRANSPORT_AUTO){
#if defined(__APPLE__)
        t = LABRADOR_TRANSPORT_BULK;
#elif defined(__ANDROID__)
        // Phone USB stacks haven't been exercised with six concurrent iso
        // pipes; hold Android at the single-endpoint transport until iso6
        // is validated on-device.
        t = LABRADOR_TRANSPORT_ISO1;
#else
        // A Chromebook: bulk.  crosvm hands every iso packet to the guest as
        // an event of its own, 7000 a second for iso6, and when the guest
        // falls behind and its event ring fills, crosvm stops the whole USB
        // controller until the Linux environment is restarted (ChromeOS 144
        // within seconds, ChromeOS 162 once the CPU was busy; 2026-12-26).
        // Some versions carry no iso at all.
        if(usb_is_crosvm()){
            t = LABRADOR_TRANSPORT_BULK;
        } else {
            // Windows (64- and 32-bit) and Linux/Pi: iso6.  Cross-endpoint
            // arrival order stopped mattering when frames became per-endpoint
            // queues assembled in lockstep and validated against the meta
            // stream's seq+checksum (the ordering problem that once forced the
            // Qt app onto libusbK.dll on Windows).
            t = LABRADOR_TRANSPORT_ISO6;
        }
#endif
    }
#if defined(__APPLE__) && !defined(LIBRADOR_MACOS_ALLOW_ISO)
    // Opening a full-speed isochronous pipe kernel-panics macOS Tahoe
    // (IOUSBHostFamily's getEndpointMult dereferences the NULL SuperSpeed
    // companion descriptor for full-speed iso endpoints).  Bulk only.
    if(t != LABRADOR_TRANSPORT_BULK){
        LIBRADOR_LOG(LOG_WARNING, "iso transports are disabled on macOS (Tahoe kernel panic); using bulk\n");
        t = LABRADOR_TRANSPORT_BULK;
    }
#endif
    active_transport = t;
    return t;
}

int usbCallHandler::configure_transport_endpoints(){
    switch(active_transport){
    case LABRADOR_TRANSPORT_ISO6:
        num_data_endpoints = AIO_EP_ISO6_COUNT;
        data_packet_size = iso6_slice_bytes();
        for(int k = 0; k < AIO_EP_ISO6_COUNT; k++) pipeID[k] = AIO_EP_ISO6_FIRST + k;
        meta_pipeID = AIO_EP_ISO6_META;
        claimed_iface = AIO_IFACE_ISO6;
        break;
    case LABRADOR_TRANSPORT_ISO1:
        num_data_endpoints = 1;
        data_packet_size = frame_bytes();
        pipeID[0] = AIO_EP_ISO1;
        meta_pipeID = AIO_EP_ISO1_META;
        claimed_iface = AIO_IFACE_ISO1;
        break;
    case LABRADOR_TRANSPORT_BULK:
        num_data_endpoints = 0;
        meta_pipeID = 0;
        claimed_iface = AIO_IFACE_BULK;
        break;
    default:
        return -1;
    }
    return 0;
}

// Starts a stream.  There must be none: stop_streaming() ends the one before.
int usbCallHandler::setup_usb_iso(){
    LIBRADOR_LOG(LOG_DEBUG, "usbCallHandler::setup_usb_iso()\n");
    if(stream_exists) {
        LIBRADOR_LOG(LOG_DEBUG, "a stream already exists");
        return -1;
    }
    // Before any transfer is submitted, so its callbacks have a thread.
    start_stream_threads();
    int error = start_streaming();
    // Once transfers are allocated the stream exists, even when submitting
    // them failed part of the way: the ones submitted are in flight, and
    // stop_streaming() ends a stream that failed to start the same way as any
    // other.  (start_streaming() has requested the shutdown in that case.)
    stream_exists = alloc_transport >= 0;
    if(error) {
        LIBRADOR_LOG(LOG_WARNING, "setup_usb_iso failed (%d)\n", error);
        return error;
    }
    LIBRADOR_LOG(LOG_DEBUG, "streaming started on transport %d", active_transport);
    return 0;
}

int usbCallHandler::total_inflight_transfers(){
    if(active_transport == LABRADOR_TRANSPORT_BULK) return NUM_BULK_CTX;
    return (num_data_endpoints + 1) * NUM_FUTURE_CTX;
}

int usbCallHandler::start_streaming(){
    resolve_transport();
    configure_transport_endpoints();
    reset_frame_state();
    iso_thread_shutdown_requested = false;
    iso_thread_shutdown_remaining_transfers = total_inflight_transfers();

    // Claim the transport's interface and select its streaming alt setting.
    // (Interface 0/alt 0 has no endpoints, so the initial claim during
    // connection is always safe - including on macOS Tahoe.)
    if(claimed_iface != 0 || !iface0_claimed){
        if(libusb_kernel_driver_active(handle, claimed_iface) == 1){
            libusb_detach_kernel_driver(handle, claimed_iface);
        }
        int error = libusb_claim_interface(handle, claimed_iface);
        if(error){
            LIBRADOR_LOG(LOG_WARNING, "claim_interface(%d) FAILED: %s\n", claimed_iface, libusb_error_name(error));
            return -3;
        }
        if(claimed_iface == 0){
            iface0_claimed = true;
        }
    }
    // Alternate settings 1, 2 and 3 stream at rate tiers 500, 750 and 1000.
    const int alt = rate_tier + 1;
    int error = libusb_set_interface_alt_setting(handle, claimed_iface, alt);
    if(error){
        LIBRADOR_LOG(LOG_WARNING, "set_interface_alt_setting(%d,%d) FAILED: %s\n", claimed_iface, alt, libusb_error_name(error));
        return -4;
    }
#ifdef _WIN32
    if(active_transport == LABRADOR_TRANSPORT_BULK){
        // RAW_IO: the driver (WinUSB, or libusbK.sys, which takes the same
        // pipe policies) passes every queued bulk read straight to the USB
        // stack.  Without it the driver queues them itself, and the pipe can
        // sit idle between two reads while a completion and the next
        // submission go round.  The board has to start each
        // frame within 700 us of its SOF, so whenever that round trip is slow
        // a frame is lost: in a Windows VM, 531 to 2,702 of 60,000 frames a
        // minute without RAW_IO and none with it.  RAW_IO reads must be whole
        // packets, which BULK_CTX_SIZE is.  (Don't call
        // libusb_get_max_raw_io_transfer_size(): it crashes in the libusbK.dll
        // 3.0.7 the driver packages install.)
        static_assert(BULK_CTX_SIZE % 64 == 0, "RAW_IO bulk reads must be whole 64-byte packets");
        error = libusb_endpoint_set_raw_io(handle, AIO_EP_BULK, 1);
        if(error){
            LIBRADOR_LOG(LOG_WARNING, "endpoint_set_raw_io(0x%02x) FAILED: %s\n", AIO_EP_BULK, libusb_error_name(error));
            return -5;
        }
    }
#endif

    // The mode and gain, once the transport is selected and before any
    // transfer runs.  For a mode the board is not in (the first request after
    // power-up, or a new mode, see set_device_mode) the board sets up its ADC
    // and DMA again; with transfers running that cost VMware guests tens of
    // frames and a restart of the iso6 transfers.  (Before the alt setting it
    // could wait on the calibration timer, which the first SOF of the
    // selected transport starts.)
    error = send_mode_and_gain();
    if(error){
        LIBRADOR_LOG(LOG_WARNING, "the mode request at the stream's start FAILED (%d)\n", error);
        return error;
    }

    // The board's first frames can still be its previous set-up: selecting
    // the alt setting rebuilds the acquisition in the mode the board was in,
    // and the mode request just sent is only built after that, in its main
    // loop.  Each rebuild waits up to 1 ms for its start phase, and the new
    // acquisition then needs a frame to fill its first buffer, so frames from
    // the first 5 ms or so can carry the old mode's samples: after mode 7
    // (12-bit, two bytes a sample) the first 4 ms of a mode-0 stream at tier
    // 1000 were rail-to-rail garbage (measured on air, 2026-12-05).  They are
    // dropped, with a margin.
    stream_start_frames_to_drop = STREAM_START_DROP_FRAMES;
    alloc_iso_transfers();
    iso6_resync_wanted = false;
    iso6_resync_held = 0;
    int submitted = 0;
    // From here the transfers' callbacks can run, on the event thread.
    iso_thread_active = true;
    error = submit_iso_transfers(&submitted);
    if(error){
        // The ones that never went out will never retire.
        std::lock_guard<std::mutex> lock(transfer_mutex);
        iso_thread_shutdown_remaining_transfers -= total_inflight_transfers() - submitted;
        iso_thread_shutdown_requested = true;
        note_if_stream_ended();
    }
    return error;
}

void usbCallHandler::alloc_iso_transfers(){
    alloc_transport = active_transport;
    if(active_transport == LABRADOR_TRANSPORT_BULK){
        for(int n=0;n<NUM_BULK_CTX;n++){
            bulkCtx[n] = libusb_alloc_transfer(0);
            // Timeout 0: with a deep queue the tail URBs legitimately wait
            // longer than any finite timeout before data reaches them
            // (libusb counts from submission).  stop_streaming() cancels them.
            libusb_fill_bulk_transfer(bulkCtx[n], handle, AIO_EP_BULK, bulkBuffer[n], BULK_CTX_SIZE, bulkCallback, this, 0);
        }
        return;
    }
    // Timeout 0: an isochronous transfer ends by itself once its frames have
    // passed (with an error if the device has gone), so a timeout can only
    // cancel one that is merely late.  libusb counts from submission, and a
    // transfer queued behind NUM_FUTURE_CTX - 1 others is due about
    // ISO_PACKETS_PER_CTX * NUM_FUTURE_CTX ms later, so a finite timeout
    // leaves only the slack beyond that for completion to be delivered.
    // Inside a VM that slack is regularly exceeded under iso6, and the
    // cancels did real damage: Windows aborts the whole pipe, restarting the
    // endpoint on an arbitrary frame, and VMware's emulated xHCI under Linux
    // fell out of step with the guest's driver until it was declared dead.
    for(int n=0;n<NUM_FUTURE_CTX;n++){
        for (int k=0;k<num_data_endpoints;k++){
            isoCtx[k][n] = libusb_alloc_transfer(ISO_PACKETS_PER_CTX);
            libusb_fill_iso_transfer(isoCtx[k][n], handle, pipeID[k], dataBuffer[k][n], data_packet_size*ISO_PACKETS_PER_CTX, ISO_PACKETS_PER_CTX, isoCallback, this, 0);
            libusb_set_iso_packet_lengths(isoCtx[k][n], data_packet_size);
        }
        metaCtx[n] = libusb_alloc_transfer(ISO_PACKETS_PER_CTX);
        libusb_fill_iso_transfer(metaCtx[n], handle, meta_pipeID, metaBuffer[n], AIO_META_PACKET_SIZE*ISO_PACKETS_PER_CTX, ISO_PACKETS_PER_CTX, metaIsoCallback, this, 0);
        libusb_set_iso_packet_lengths(metaCtx[n], AIO_META_PACKET_SIZE);
    }
}

// Submits every transfer allocated for the transport; *submitted counts the
// ones now in flight, also when one fails.
int usbCallHandler::submit_iso_transfers(int *submitted){
    *submitted = 0;
    if(active_transport == LABRADOR_TRANSPORT_BULK){
        for(int n=0;n<NUM_BULK_CTX;n++){
            int error = libusb_submit_transfer(bulkCtx[n]);
            if(!error) (*submitted)++;
            if(error){
                LIBRADOR_LOG(LOG_ERROR, "bulk submit #%d FAILED with error %d %s\n", n, error, libusb_error_name(error));
                return error;
            }
        }
        return 0;
    }
    for(int n=0;n<NUM_FUTURE_CTX;n++){
        for (int k=0;k<num_data_endpoints;k++){
            int error = libusb_submit_transfer(isoCtx[k][n]);
            if(!error) (*submitted)++;
            if(error){
                LIBRADOR_LOG(LOG_ERROR, "libusb_submit_transfer #%d:%d FAILED with error %d %s\n", n, k, error, libusb_error_name(error));
                return error;
            }
        }
        int error = libusb_submit_transfer(metaCtx[n]);
        if(!error) (*submitted)++;
        if(error){
            LIBRADOR_LOG(LOG_ERROR, "meta submit #%d FAILED with error %d %s\n", n, error, libusb_error_name(error));
            return error;
        }
    }
    return 0;
}

int usbCallHandler::send_control_transfer(uint8_t RequestType, uint8_t Request, uint16_t Value, uint16_t Index, uint16_t Length, unsigned char *LDATA){
    unsigned char *controlBuffer;

    if(!connected){
        LIBRADOR_LOG(LOG_DEBUG, "Control packet requested before device has connected!\n");
        return -1;
    }

    if (!LDATA){
        controlBuffer = inBuffer;
    }
    else controlBuffer = LDATA;

    // Diagnostic: per-request-code send counters, dumped with frame stats.
    extern std::atomic<uint32_t> g_ctrl_req_counts[256];
    g_ctrl_req_counts[Request]++;
    // EP0 can report a transient stall when a control request races the
    // streaming event thread (observed ~5% of the time on macOS with async
    // bulk transfers in flight; every occurrence recovers on an immediate
    // retry - the stall self-clears at the next SETUP).  All Labrador
    // vendor requests are idempotent, so retrying is safe.
    int error = 0;
    for(int attempt = 0; attempt < 3; attempt++){
        error = libusb_control_transfer(handle, RequestType, Request, Value, Index, controlBuffer, Length, 4000);
        if(error >= 0){
            return 0;
        }
        if(error != LIBUSB_ERROR_PIPE){
            break;
        }
        LIBRADOR_LOG(LOG_DEBUG, "control req 0x%02x stalled, retry %d\n", Request, attempt + 1);
    }
    LIBRADOR_LOG(LOG_WARNING, "send_control_transfer(req 0x%02x, val 0x%04x, idx 0x%04x, len %u) FAILED with error %s", Request, Value, Index, Length, libusb_error_name(error));
    connected = false;
    return error - 100;
}


int usbCallHandler::avrDebug(void){
    send_control_transfer_with_error_checks(0xc0, 0xa0, 0, 0, sizeof(unified_debug), nullptr);

    LIBRADOR_LOG(LOG_DEBUG, "unified debug is of size %lu\n", sizeof(unified_debug));

    unified_debug *udsPtr = (unified_debug *) inBuffer;
    uint16_t trfcnt0 = (udsPtr->trfcntH0 << 8) + udsPtr->trfcntL0;
    uint16_t trfcnt1 = (udsPtr->trfcntH1 << 8) + udsPtr->trfcntL1;
    uint16_t medianTrfcnt = (udsPtr->medianTrfcntH << 8) + udsPtr->medianTrfcntL;
    uint16_t outOfRange = (udsPtr->outOfRangeH << 8) + udsPtr->outOfRangeL;
    uint16_t counter = (udsPtr->counterH << 8) + udsPtr->counterL;
    uint16_t dma_ch0_cnt = (udsPtr->dma_ch0_cntH << 8) + udsPtr->dma_ch0_cntL;
    uint16_t dma_ch1_cnt = (udsPtr->dma_ch1_cntH << 8) + udsPtr->dma_ch1_cntL;

    LIBRADOR_LOG(LOG_DEBUG, "%s", udsPtr->header);
    LIBRADOR_LOG(LOG_DEBUG, "trfcnt0 = %d\n", trfcnt0);
    LIBRADOR_LOG(LOG_DEBUG, "trfcnt1 = %d\n", trfcnt1);
    LIBRADOR_LOG(LOG_DEBUG, "medianTrfcnt = %d\n", medianTrfcnt);
    LIBRADOR_LOG(LOG_DEBUG, "outOfRange = %d\n", outOfRange);
    LIBRADOR_LOG(LOG_DEBUG, "counter = %d\n", counter);
    LIBRADOR_LOG(LOG_DEBUG, "calValNeg = %d\n", udsPtr->calValNeg);
    LIBRADOR_LOG(LOG_DEBUG, "calValPos = %d\n", udsPtr->calValPos);
    LIBRADOR_LOG(LOG_DEBUG, "CALA = %d\n", udsPtr->CALA);
    LIBRADOR_LOG(LOG_DEBUG, "CALB = %d\n", udsPtr->CALB);
    LIBRADOR_LOG(LOG_DEBUG, "dma_ch0_cnt = %d\n", dma_ch0_cnt);
    LIBRADOR_LOG(LOG_DEBUG, "dma_ch1_cnt = %d\n", dma_ch1_cnt);

    return 0;
}

void usbCallHandler::spawn_daq_thread(int channel, int numToGet, int interval_samples, daqUnitOptions units_sel[2], const char* filename) {
    daq_thread_active = true;
    daq_thread = new std::thread(&usbCallHandler::drive_daq, this, channel, numToGet, interval_samples, units_sel, filename);
    daq_thread_active = false;
}

bool usbCallHandler::poll_daq_status() {
    if(daq_thread_active) {
        return true;
    } else {
        if(daq_thread && daq_thread->joinable()) {
            daq_thread->join();
            daq_thread = nullptr;
        }
        return false;
    }
}

void usbCallHandler::daq_for_channel(int channel, int numToGet, int interval_samples, daqUnitOptions unit_sel, SDL_IOStream* iostream) {
    o1buffer* buffer_for_daq;
    if(channel==1) {
        // TODO: mutex needed for deviceMode
        if(deviceMode==6) {
            buffer_for_daq = internal_o1_buffer_fast;
        } else {
            buffer_for_daq = internal_o1_buffer_CHA;
        }
    } else {
        buffer_for_daq = internal_o1_buffer_CHB;
    }
    const char* volts_fmt_template = "%%.%dg ";
    char volts_fmt[8];
    if(deviceMode==7) {
        sprintf(volts_fmt, volts_fmt_template, 4);
    } else {
        sprintf(volts_fmt, volts_fmt_template, 3);
    }

    // Channel names in the app's canonical form (CH1/CH2, matching the
    // scope UI and the OSC1/OSC2 pins). Loaders keep accepting the legacy
    // "CH A"/"CH B" headers written before the rename.
    const char* ch_names[2] = {"CH1", "CH2"};
    SDL_IOprintf(iostream, "%s\n", ch_names[channel-1]);
    if(unit_sel==usbCallHandler::daqUnitOptions::Bits) {
        std::vector<double>* daq_vals = getMany_singleBit(channel, numToGet * 8, interval_samples, 0, true);
        for(auto it = (*daq_vals).rbegin(); it != (*daq_vals).rend(); it++)
            SDL_IOprintf(iostream, "%.0f ", *it);
    } else if (unit_sel==usbCallHandler::daqUnitOptions::Volts) {
        // volts
        std::vector<double>* daq_vals = getMany_double(channel, numToGet, interval_samples, 0, 0, true);
        for(auto it = (*daq_vals).rbegin(); it != (*daq_vals).rend(); it++)
            SDL_IOprintf(iostream, volts_fmt, *it);
    } else if (unit_sel==usbCallHandler::daqUnitOptions::ADC){
        // adc units
        int ix;
        for(int i = 0; i < numToGet; i++) {
            int i2 = buffer_for_daq->mostRecentAddressDAQ + (i - (numToGet-1)) * interval_samples;
            ix = i2 >= 0 ? i2 : i2 + buffer_for_daq->m_bufferLen;
            SDL_IOprintf(iostream, "%.0f ", buffer_for_daq->get_filtered_sample(ix, -1, 0, false, true));
        }
    }
}

void usbCallHandler::drive_daq(int channel, int numToGet, int interval_samples, daqUnitOptions units_sel[2], const char * filepath) {
    LIBRADOR_LOG(LOG_DEBUG, "filepath: %s", filepath);
    SDL_IOStream* iostream = open_file(filepath);
    buffer_read_write_mutex.lock(); 
    if((channel == 1) || (channel == 3)) {
        if(deviceMode==6) {
            internal_o1_buffer_fast->copy_to_daq();
        } else {
            internal_o1_buffer_CHA->copy_to_daq();
        }
    }
    if((channel == 2) || (channel == 3)) {
        internal_o1_buffer_CHB->copy_to_daq();
    }
    buffer_read_write_mutex.unlock(); 

    if((channel == 1) || (channel == 3)) {
        daq_for_channel(1, numToGet, interval_samples, units_sel[0], iostream);
    }
    if(channel == 3) {
        SDL_IOprintf(iostream, "\n");
    }
    if((channel == 2) || (channel == 3)) {
        daq_for_channel(2, numToGet, interval_samples, units_sel[1], iostream);
    }

    SDL_CloseIO(iostream);

    if(librador_get_host_hooks().daq_file_written)
        librador_get_host_hooks().daq_file_written(filepath);
}

// The newest samples, less delay_sample, whatever the scope view's trigger is doing.
std::vector<double>* usbCallHandler::getMany_double(int channel, int numToGet, double interval_samples, int delay_sample, int filter_mode, bool daq) {
    std::unique_lock<std::mutex> lock(buffer_read_write_mutex, std::defer_lock);
    if(!daq) lock.lock(); //daq uses its own buffer (TODO: same for paused state?)
    o1buffer *buf = analog_buffer(channel);
    if(!buf) return nullptr;
    return buf->getMany_double(numToGet, interval_samples, delay_sample, filter_mode, deviceMode == 7, daq);
}

std::vector<double> * usbCallHandler::getMany_singleBit(int channel, int numToGet, double interval_subsamples, int delay_subsamples, bool daq){
    std::unique_lock<std::mutex> lock(buffer_read_write_mutex, std::defer_lock);
    if(!daq) lock.lock(); // daq uses its own buffer
    o1buffer *buf = digital_buffer(channel);
    if(!buf) return nullptr;
    std::vector<double> *samples = buf->getMany_singleBit(numToGet, interval_subsamples, delay_subsamples, daq);
    run_decoders(channel);
    return samples;
}

// The decoders run as the logic input is read.  Caller must hold buffer_read_write_mutex.
void usbCallHandler::run_decoders(int channel){
    digital_buffer(channel)->UartDecode();
    if(deviceMode != 4) return;
    try
    {
        m_i2c_decoder->run();
    }
    catch(...)
    {
        LIBRADOR_LOG(LOG_DEBUG, "Resetting I2C");
        m_i2c_decoder->reset();
    }
}

o1buffer *usbCallHandler::analog_buffer(int channel) const {
    if(channel == 1){
        if(deviceMode == 6) return internal_o1_buffer_fast;
        if(deviceMode == 0 || deviceMode == 1 || deviceMode == 2 || deviceMode == 7) return internal_o1_buffer_CHA;
    } else if(channel == 2 && deviceMode == 2){
        return internal_o1_buffer_CHB;
    }
    return nullptr;
}

o1buffer *usbCallHandler::digital_buffer(int channel) const {
    if(channel == 1 && (deviceMode == 3 || deviceMode == 4)) return internal_o1_buffer_CHA;
    if(channel == 2 && (deviceMode == 1 || deviceMode == 4)) return internal_o1_buffer_CHB;
    return nullptr;
}

char * usbCallHandler::getUart_String(int channel, bool* parity_check)
{
    char * temp_to_return = nullptr;
    if(channel == 1)
        temp_to_return = internal_o1_buffer_CHA->getUart_String(parity_check);
    else if (channel == 2)
        temp_to_return = internal_o1_buffer_CHB->getUart_String(parity_check);
    return temp_to_return;
}

std::vector<double> *usbCallHandler::getMany_sincelast(int channel, int feasible_window_begin, int feasible_window_end, int interval_samples, int filter_mode){
    std::vector<double>* temp_to_return = nullptr;
    buffer_read_write_mutex.lock();
        switch(deviceMode){
        case 0:
            if(channel == 1) temp_to_return = internal_o1_buffer_CHA->getSinceLast(feasible_window_begin, feasible_window_end, interval_samples, filter_mode, false);
            break;
        case 1:
            if(channel == 1) temp_to_return = internal_o1_buffer_CHA->getSinceLast(feasible_window_begin, feasible_window_end, interval_samples, filter_mode, false);
            break;
        case 2:
            if(channel == 1) temp_to_return = internal_o1_buffer_CHA->getSinceLast(feasible_window_begin, feasible_window_end, interval_samples, filter_mode, false);
            else if (channel == 2) temp_to_return = internal_o1_buffer_CHB->getSinceLast(feasible_window_begin, feasible_window_end, interval_samples, filter_mode, false);
            break;
        case 6:
            if(channel == 1) temp_to_return = internal_o1_buffer_fast->getSinceLast(feasible_window_begin, feasible_window_end, interval_samples, filter_mode, false);
            break;
        case 7:
            if(channel == 1) temp_to_return = internal_o1_buffer_CHA->getSinceLast(feasible_window_begin, feasible_window_end, interval_samples, filter_mode, false);
            break;
        }
        buffer_read_write_mutex.unlock();
        return temp_to_return;

}

int usbCallHandler::send_device_reset(){
    libusb_reset_device(handle);
    return 0;
}


// librador's mode as the board knows it: mode 5 runs the board in mode 0.
static int board_mode(int mode){
    return mode == 5 ? 0 : mode;
}

// The 0xa5 request, the mode and the gain.  For the mode the board is in it
// only queues the gain, which the board changes within the running stream
// (firmware 0x0010); for another mode, or the first request since power-up,
// the board sets up its ADC and DMA again, which start_streaming() and
// set_device_mode() keep to moments with no transfer running.
int usbCallHandler::send_mode_and_gain(){
    send_control_transfer_with_error_checks(0x40, 0xa5, board_mode(deviceMode), gainMask, 0, nullptr);
    return 0;
}

// "bus 1, ports 1.2": the bus and the chain of hub ports that lead to a device.
static std::string usb_place(libusb_device *dev){
    uint8_t ports[8];
    const int n_ports = libusb_get_port_numbers(dev, ports, sizeof ports);
    if(n_ports < 0){
        throw std::runtime_error(std::string("libusb_get_port_numbers failed: ") + libusb_error_name(n_ports));
    }
    std::string out = "bus " + std::to_string(libusb_get_bus_number(dev)) + ", ports ";
    for(int i = 0; i < n_ports; i++){
        out += (i ? "." : "") + std::to_string(ports[i]);
    }
    return out;
}

std::vector<UsbHub> usbCallHandler::usb_hubs(){
    if(!handle){
        throw std::runtime_error("no board is open");
    }
    // libusb_get_parent() is only valid while a device list is held.
    libusb_device **list = nullptr;
    const ssize_t n_devices = libusb_get_device_list(ctx, &list);
    if(n_devices < 0){
        throw std::runtime_error(std::string("libusb_get_device_list failed: ") + libusb_error_name((int)n_devices));
    }
    std::vector<UsbHub> hubs;
    try{
        for(libusb_device *p = libusb_get_parent(libusb_get_device(handle)); p; p = libusb_get_parent(p)){
            // The host controller's own root hub is not a hub in the path.
            // libusb lists it on Linux and Windows, as a device with no
            // parent that sits on no port, and leaves it out on macOS, where
            // the last device of the chain is a real hub on one of the
            // computer's ports.
            uint8_t ports[8];
            if(!libusb_get_parent(p) && libusb_get_port_numbers(p, ports, sizeof ports) == 0) break;
            libusb_device_descriptor d;
            const int rc = libusb_get_device_descriptor(p, &d);
            if(rc != 0){
                throw std::runtime_error(std::string("libusb_get_device_descriptor failed for a hub: ") + libusb_error_name(rc));
            }
            hubs.push_back({d.idVendor, d.idProduct, libusb_get_device_speed(p) == LIBUSB_SPEED_HIGH, usb_place(p)});
        }
    }
    catch(...){
        libusb_free_device_list(list, 1);
        throw;
    }
    libusb_free_device_list(list, 1);
    return hubs;
}

std::string usbCallHandler::usb_location(){
    const std::vector<UsbHub> hubs = usb_hubs();
    libusb_device *dev = libusb_get_device(handle);
    std::string out = usb_place(dev);
    const int speed = libusb_get_device_speed(dev);
    out += speed == LIBUSB_SPEED_FULL ? ", full speed" : speed == LIBUSB_SPEED_HIGH ? ", high speed" : ", speed " + std::to_string(speed);
    std::string chain;
    for(const UsbHub &hub : hubs){
        char id[16];
        snprintf(id, sizeof id, "%04x:%04x", hub.vendor_id, hub.product_id);
        chain += (chain.empty() ? "" : ", ") + std::string(id);
    }
    out += hubs.empty() ? "; no hub between it and the computer"
                        : "; behind " + std::to_string(hubs.size()) + " hub" + (hubs.size() > 1 ? "s" : "") + " (" + chain + ")";
    return out;
}

int usbCallHandler::set_rate_tier(int tier){
    if(tier < LABRADOR_RATE_TIER_500 || tier > LABRADOR_RATE_TIER_1000){
        return -1;
    }
    if(tier == rate_tier){
        return 0;
    }
    if(!stream_exists){
        // Not streaming: start_streaming() selects it.
        rate_tier = tier;
        apply_rate_tier_to_buffers();
        return 0;
    }
    // As for a new mode (set_device_mode): the stream stops and starts again
    // on the tier's alternate setting, so the board rebuilds its acquisition
    // with no transfer running.
    std::lock_guard<std::mutex> teardown_lock(teardown_mutex);
    stop_streaming();
    rate_tier = tier;
    apply_rate_tier_to_buffers();
    send_function_gen_settings(1);
    send_function_gen_settings(2);
    return setup_usb_iso();
}

// The buffers hold samples at the tier's rates; the UART and I2C decoders
// read them from there.  What they held is from the old tier, so it goes, and
// a pause goes with it: the record it froze was taken at the old rates and
// would be read at the new ones (a frozen trace was redrawn at the new tier's
// time scale).
void usbCallHandler::apply_rate_tier_to_buffers(){
    {
        std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
        internal_o1_buffer_CHA->setSamplesPerSecond(scope_sample_rate());
        internal_o1_buffer_CHB->setSamplesPerSecond(scope_sample_rate());
        internal_o1_buffer_fast->setSamplesPerSecond(fast_sample_rate());
        pause_channel(1, false);
        pause_channel(2, false);
    }
    reset_scope_buffers();
}

int usbCallHandler::set_device_mode(int mode){
    if((mode < 0) || (mode > MAX_SUPPORTED_DEVICE_MODE)){
        return -1;
    }
    if(!stream_exists){
        // Not streaming: start_streaming() sends it.
        deviceMode = mode;
        return 0;
    }
    if(board_mode(mode) != board_mode(deviceMode)){
        // A new mode: the stream stops and starts again in it, as at a
        // connect, so the board sets it up with no transfer running (about
        // half a second on the iso transports, while their queued transfers
        // run out).  The generators' settings go first: a new waveform
        // length makes the board rebuild the mode it is in, and after the
        // mode request that could replace the new mode with the old.
        std::lock_guard<std::mutex> teardown_lock(teardown_mutex);
        stop_streaming();
        deviceMode = mode;
        send_function_gen_settings(1);
        send_function_gen_settings(2);
        reset_scope_buffers();
        return setup_usb_iso();
    }
    // The mode the board is in: only the gain, within the running stream.
    deviceMode = mode;
    const int error = send_mode_and_gain();
    if(error) return error;
    send_function_gen_settings(1);
    send_function_gen_settings(2);
    reset_scope_buffers();
    return 0;
}

// Under the same lock as dispatch_frame(), so no frame lands between two of
// the resets.  One that did (a frame added to CH1's buffer just after its
// reset and to CH2's just before) left CH2's sample count a frame or more
// behind CH1's until the next mode change: a window copied from both at the
// same start index was then out of step by that much, or, when it reached
// past CH2's newest sample, failed ("copying CH2's samples failed (code -2)"
// in the QA).
void usbCallHandler::reset_scope_buffers(){
    std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
    internal_o1_buffer_CHA->reset(false);
    internal_o1_buffer_CHB->reset(false);
    internal_o1_buffer_fast->reset(false);
    view_edges.restart(0);
    view_shot_from = 0;
}

// Oscilloscope calibration, ported from the Qt app's 3-stage wizard
// (Desktop_Interface/mainwindow.cpp on_actionCalibrate_triggered / calibrateStage2/3).
// vref is the measured reference-bias voltage exactly as the Qt app persists it
// (QSettings CalibrateVrefCHx, neutral 1.65); the value entering the conversion
// is 3.3 - vref, matching Qt's readSettingsFile (mainwindow.cpp:1510-1516).
// gain_scale multiplies the nominal R4/(R3+R4) = 75k/1075k frontend divider
// gain (neutral 1.0); Qt persists the absolute product as CalibrateGainCHx.
// Channel 1 owns both the CHA buffer and the mode-6 fast buffer (Qt
// mirrors the CH1 values onto internalBuffer750); channel 2 owns the CHB
// buffer.  No USB traffic: safe to call while disconnected (e.g. restoring
// stored calibration at app startup).
int usbCallHandler::set_channel_calibration(int channel, double vref, double gain_scale){
    const double nominal_frontend_gain = 75.0/1075.0; // R4/(R3+R4), xmega.h
    double new_voltage_ref = 3.3 - vref;
    double new_frontend_gain = nominal_frontend_gain * gain_scale;

    buffer_read_write_mutex.lock();
    if(channel == 1){
        internal_o1_buffer_CHA->voltage_ref = new_voltage_ref;
        internal_o1_buffer_CHA->frontendGain = new_frontend_gain;
        internal_o1_buffer_fast->voltage_ref = new_voltage_ref;
        internal_o1_buffer_fast->frontendGain = new_frontend_gain;
    } else if(channel == 2){
        internal_o1_buffer_CHB->voltage_ref = new_voltage_ref;
        internal_o1_buffer_CHB->frontendGain = new_frontend_gain;
    } else {
        buffer_read_write_mutex.unlock();
        return -1; //Invalid channel
    }
    buffer_read_write_mutex.unlock();
    return 0;
}

// PSU calibration offset (Qt genericusbdriver psu_offset / QSettings
// CalibratePsu).  Stored here and applied on the next set_psu_voltage call,
// exactly like Qt.  No USB traffic: safe to call while disconnected.
int usbCallHandler::set_psu_calibration_offset(double offset){
    psu_offset = offset;
    return 0;
}

#define CAL_PAGE_SIZE 32
#define CAL_MAGIC0 0xCA
#define CAL_MAGIC1 0x1B
#define CAL_VERSION 1

int usbCallHandler::save_calibration_to_device(double vref_ch1, double gain_scale_ch1,
        double vref_ch2, double gain_scale_ch2, double psu_offset_v){
    unsigned char page[CAL_PAGE_SIZE];
    float vals[5] = {(float)vref_ch1, (float)gain_scale_ch1,
                     (float)vref_ch2, (float)gain_scale_ch2, (float)psu_offset_v};
    memset(page, 0xFF, sizeof page);
    page[0] = CAL_MAGIC0;
    page[1] = CAL_MAGIC1;
    page[2] = CAL_VERSION;
    page[3] = 0;
    memcpy(&page[4], vals, sizeof vals);
    unsigned char cs = 0;
    for(int i = 0; i < 24; i++) cs ^= page[i];
    page[24] = cs;
    send_control_transfer_with_error_checks(0x40, 0xac, 0, 0, CAL_PAGE_SIZE, page);
    return 0;
}

int usbCallHandler::load_calibration_from_device(double *vref_ch1, double *gain_scale_ch1,
        double *vref_ch2, double *gain_scale_ch2, double *psu_offset_v){
    unsigned char page[CAL_PAGE_SIZE];
    memset(page, 0, sizeof page);
    send_control_transfer_with_error_checks(0xc0, 0xad, 0, 0, CAL_PAGE_SIZE, page);
    if(page[0] != CAL_MAGIC0 || page[1] != CAL_MAGIC1 || page[2] != CAL_VERSION){
        return 1;   // nothing (valid) stored - e.g. fresh EEPROM after a DFU erase
    }
    unsigned char cs = 0;
    for(int i = 0; i < 24; i++) cs ^= page[i];
    if(cs != page[24]){
        return 1;
    }
    float vals[5];
    memcpy(vals, &page[4], sizeof vals);
    if(vref_ch1) *vref_ch1 = vals[0];
    if(gain_scale_ch1) *gain_scale_ch1 = vals[1];
    if(vref_ch2) *vref_ch2 = vals[2];
    if(gain_scale_ch2) *gain_scale_ch2 = vals[3];
    if(psu_offset_v) *psu_offset_v = vals[4];
    return 0;
}

double usbCallHandler::get_scope_gain(){
    return current_scope_gain;
}

// Caller must hold buffer_read_write_mutex.
static o1buffer* scope_buffer_for_channel(int channel, int mode, o1buffer* cha, o1buffer* chb, o1buffer* b750){
    if(channel == 1){
        if(mode == 6) return b750;
        if(mode == 0 || mode == 1 || mode == 2) return cha;
    } else if(channel == 2 && mode == 2){
        return chb;
    }
    return nullptr;
}

int usbCallHandler::get_analog_sample_count(int channel, uint64_t *count){
    std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
    o1buffer *buf = scope_buffer_for_channel(channel, deviceMode, internal_o1_buffer_CHA, internal_o1_buffer_CHB, internal_o1_buffer_fast);
    if(!buf) return -1;
    *count = buf->total_samples_added;
    return 0;
}

int usbCallHandler::get_analog_samples_since_reset(int channel, uint64_t *count){
    std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
    // The scope streams, and the multimeter's 12-bit samples (mode 7).
    o1buffer *buf = (channel == 1 && deviceMode == 7) ? internal_o1_buffer_CHA
        : scope_buffer_for_channel(channel, deviceMode, internal_o1_buffer_CHA, internal_o1_buffer_CHB, internal_o1_buffer_fast);
    if(!buf) return -1;
    *count = buf->total_samples_added;
    return 0;
}

int usbCallHandler::get_analog_window(int channel, uint64_t start, int num, double *volts_out){
    std::vector<int> raw(num > 0 ? num : 0);
    std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
    o1buffer *buf = scope_buffer_for_channel(channel, deviceMode, internal_o1_buffer_CHA, internal_o1_buffer_CHB, internal_o1_buffer_fast);
    if(!buf) return -1;
    if(!buf->copyWindow(start, num, raw.data())) return -2;
    for(int i = 0; i < num; i++){
        volts_out[i] = buf->toVolts(raw[i]);
    }
    return 0;
}

int usbCallHandler::set_gain(double newGain){
    LIBRADOR_LOG(LOG_DEBUG, "set_gain(%f) -> 0xa5, gain only\n", newGain);
    //See XMEGA_AU Manual, page 359.  ADC.CTRL.GAIN.
    if(newGain==0.5) gainMask = 0x07;
    else if (newGain == 1) gainMask = 0x00;
    else if (newGain == 2) gainMask = 0x01;
    else if (newGain == 4) gainMask = 0x02;
    else if (newGain == 8) gainMask = 0x03;
    else if (newGain == 16) gainMask = 0x04;
    else if (newGain == 32) gainMask = 0x05;
    else if (newGain == 64) gainMask = 0x06;
    else{
      LIBRADOR_LOG(LOG_ERROR, "Invalid gain value.  Valid values are 0.1, 1, 2, 4, 8, 16, 32, 64\n");
      return -1;
    }

    gainMask = gainMask << 2;
    gainMask |= (gainMask << 8);
    const int error = send_mode_and_gain();
    if(error) return error;
    current_scope_gain = newGain;
    return 0;
}

int usbCallHandler::update_function_gen_settings(int channel, unsigned char *sampleBuffer, int numSamples, double usecs_between_samples, double amplitude_v, double offset_v){


    //Parse the channel
    fGenSettings *fGenSelected;
    if(channel == 1){
        fGenSelected = &functionGen_CH1;
    } else if (channel == 2){
        fGenSelected = &functionGen_CH2;
    } else {
        return -1;  //Invalid channel
    }

    // Everything that can refuse the request is checked before any of the
    // channel's state changes, so a refused request leaves the stored
    // settings matching what the board is still playing.
    if ((numSamples < 1) || (numSamples > FGEN_MAX_SAMPLES)){
        return -2;  //The board's buffer holds 1 to FGEN_MAX_SAMPLES samples
    }

    //Calculate timer values: the smallest divider whose period fits the 16-bit timer.
    const int validClockDivs[7] = {1, 2, 4, 8, 64, 256, 1024};
    // Written so that NaN, zero and negative intervals are refused too.
    if (!(usecs_between_samples > 0)){
        return -3;
    }
    int clkSetting;
    for(clkSetting = 0; clkSetting<7; clkSetting++){
        if ( ((XMEGA_MAIN_FREQ * usecs_between_samples)/(1000000 * validClockDivs[clkSetting])) < 65535)
             break;
    }
    if (clkSetting == 7){
        return -3;  //Slower than the timer can count even with the largest divider
    }

    //Update number of samples.
    fGenSelected->numSamples = numSamples;

    //Does the output amplifier need to be enabled?
    if ((amplitude_v+offset_v) > FGEN_LIMIT){
        amplitude_v = amplitude_v / 3;
        offset_v = offset_v / 3;
        if(channel == 1){
            fGenTriple |= 0b00000001;
        } else {
            fGenTriple |= 0b00000010;
        }
    }
    else {
        if(channel == 1){
            fGenTriple &= 0b11111110;
        } else {
            fGenTriple &= 0b11111101;
        }
    }

    //Fiddle with the waveform to deal with the fact that the Xmega has a minimum DAC output value.
    double amplitude_sample = (amplitude_v * 255) / FGEN_LIMIT;
    double offset_sample = (offset_v * 255) / FGEN_LIMIT;
    if (offset_sample < FGEN_SAMPLE_MIN){  //If the offset is in the range where the XMEGA output cannot physically drive the signal that low...
        if (amplitude_sample > FGEN_SAMPLE_MIN){  //And the amplitude of the signal can go above this minimum range
            amplitude_sample -= FGEN_SAMPLE_MIN;  //Then reduce the amplitude and add a small offset
            }
        else {
            amplitude_sample = 0;
        }
        offset_sample = FGEN_SAMPLE_MIN;
    }

    //Apply amplitude and offset scaling to all samples.
    double tempDouble;
    for (int i=0;i<numSamples;i++){
        tempDouble = (double) sampleBuffer[i];
        tempDouble *= amplitude_sample;
        tempDouble /= 255.0;
        tempDouble += offset_sample;
        fGenSelected->samples[i] = (uint8_t) tempDouble;
    }

    fGenSelected->timerPeriod = (usecs_between_samples * XMEGA_MAIN_FREQ) / (1000000 * validClockDivs[clkSetting]) - 0.5;
    fGenSelected->clockDividerSetting = clkSetting + 1;

    return 0;
}

int usbCallHandler::get_function_gen_output(int channel, double *frequency_hz, double *v_min, double *v_max){
    const fGenSettings *fGen;
    bool triple;
    if(channel == 1){
        fGen = &functionGen_CH1;
        triple = fGenTriple & 0b00000001;
    } else if (channel == 2){
        fGen = &functionGen_CH2;
        triple = fGenTriple & 0b00000010;
    } else {
        return -1;  //Invalid channel
    }
    if(fGen->numSamples == 0){
        return -2; //Channel not initialised
    }

    // Mirrors update_function_gen_settings: the timer overflows every
    // timerPeriod + 1 ticks of XMEGA_MAIN_FREQ / divider, one sample per overflow.
    const int validClockDivs[7] = {1, 2, 4, 8, 64, 256, 1024};
    const double ticks = (double)validClockDivs[fGen->clockDividerSetting - 1] * (fGen->timerPeriod + 1.0);
    *frequency_hz = XMEGA_MAIN_FREQ / (ticks * fGen->numSamples);

    uint8_t lo = 255, hi = 0;
    for(int i = 0; i < fGen->numSamples; i++){
        lo = std::min(lo, fGen->samples[i]);
        hi = std::max(hi, fGen->samples[i]);
    }
    const double volts_per_sample = FGEN_LIMIT / 255.0 * (triple ? 3.0 : 1.0);
    *v_min = lo * volts_per_sample;
    *v_max = hi * volts_per_sample;
    return 0;
}

int usbCallHandler::send_function_gen_settings(int channel){
    if(channel == 1){
        if(functionGen_CH1.numSamples == 0){
            return -1; //Channel not initialised
        }
        send_control_transfer_with_error_checks(0x40, 0xa2, functionGen_CH1.timerPeriod, functionGen_CH1.clockDividerSetting, functionGen_CH1.numSamples, functionGen_CH1.samples);
    } else if (channel == 2){
        if(functionGen_CH2.numSamples == 0){
            return -1; //Channel not initialised
        }
        send_control_transfer_with_error_checks(0x40, 0xa1, functionGen_CH2.timerPeriod, functionGen_CH2.clockDividerSetting, functionGen_CH2.numSamples, functionGen_CH2.samples);
    } else {
        return -2; //Invalid channel
    }
    send_control_transfer_with_error_checks(0x40, 0xa4, fGenTriple, 0, 0, nullptr);
    return 0;
}

int usbCallHandler::set_psu_voltage(double voltage){
    // The range is checked on the requested volts, before any conversion: the
    // old check on the converted duty let 3 V and 12 V through, and a request
    // far out of range wrapped in the uint8_t cast to a duty inside it.
    // Written so that NaN is refused too.
    if (!(voltage >= LIBRADOR_PSU_MIN_V && voltage <= LIBRADOR_PSU_MAX_V)){
        return -1;  //Out of range
    }
    // psu_offset mirrors the Qt app's PSU calibration
    // (Desktop_Interface/genericusbdriver.cpp setPsu: vinp = (voltage - psu_offset)/11).
    double vinp = (voltage - psu_offset)/11;
    double vinn = 0;

    uint8_t dutyPsu = (uint8_t) ((vinp - vinn)/vref_psu * gain_psu * PSU_ADC_TOP);

    send_control_transfer_with_error_checks(0x40, 0xa3, dutyPsu, 0, 0, nullptr);
    return 0;
}

int usbCallHandler::set_digital_state(uint8_t digState){
    send_control_transfer_with_error_checks(0x40, 0xa6, digState, 0, 0, nullptr);
    return 0;
}

// The reset request (0xa7): the board restarts at once, into its firmware or
// into its bootloader, and leaves the bus without answering.  This is the one
// place that sends it, for the firmware flash on desktop and on Android and
// for the two API calls, and the rule lives here: a board is never asked to
// reset while its stream is running.  The stream is stopped first, as at a
// mode change, so its transfers are back and its alt setting is deselected
// when the board vanishes, and the connection stays open for the caller to
// end.
//
// A streaming board that vanished upset the Windows guests of the QA rig.
// Windows 11's xHCI driver logged, for each of an iso6 stream's seven
// endpoints, event 50 of Microsoft-Windows-USB-USBXHCI ("The xHCI stop
// endpoint command returned an unhandled completion code", recovery action
// Reset) and reset the whole controller: in 25 of 25 flash round trips with
// the request sent to a running stream, and in none of 59 with the stream
// stopped first.  That reset mostly recovers in a second or two.  On a busy
// guest it took over 20 s, longer than a flash waits for the bootloader, and
// in 5 of 229 round trips on Windows 10 and 11 it never recovered: the
// controller was left with problem code 43 and the guest listed no USB device
// until it was powered off, with the board in its bootloader (4 of 207 with
// the app at Below Normal priority, 1 of 22 at Normal; 0 of 118 with the
// stream stopped first, at Normal).  All of this is VMware's virtual xHCI
// controller under Microsoft's driver; a real controller was not tested.
//
// The request used to go out with the stream still running.  The transfers
// still queued then failed as the board left and were resubmitted as they
// failed: single round trips logged 13,000 to 87,000 failed transfers
// (Windows error 170) and a 31-round-trip run 108,000, where a run with the
// stream stopped first logged at most two.
int usbCallHandler::reset_device(bool goToBootloader){
    // The lock is held until the request has gone out: a mode change waiting
    // for it (set_device_mode) would otherwise take it between the stop and
    // the request and start the stream again.
    std::lock_guard<std::mutex> teardown_lock(teardown_mutex);
    stop_streaming();
    LIBRADOR_LOG(LOG_DEBUG, "resetting device: unimportant error LIBUSB_ERROR_NO_DEVICE for send_control_transfer expected"); // only if goToBootloader?
    send_control_transfer_with_error_checks(0x40, 0xa7, (goToBootloader ? 1 : 0), 0, 0, nullptr);
    return 0;
}

// Version and variant are immutable for the lifetime of a connection, so
// they are read over USB once, at connect, and kept until teardown.  Callers
// poll them every UI frame; reading them each time was 60-120 control
// transfers per second racing the streaming event thread.  (The two getters
// this replaces returned a failed read's error code cast to uint16_t/uint8_t:
// "firmware 0xfe5b variant 91" is -421, and the "sentinel variants" 179/176
// were LIBUSB_ERROR_IO/NO_DEVICE.  A failed read then looked like other
// firmware and raised the flash prompt.)
int usbCallHandler::read_firmware(){
    int error = send_control_transfer(0xc0, 0xa8, 0, 0, 2, nullptr);
    if(error)
        return error;
    uint16_t version;
    memcpy(&version, inBuffer, sizeof version);
    error = send_control_transfer(0xc0, 0xa9, 0, 0, 1, nullptr);
    if(error)
        return error;
    board_firmver = version;
    board_variant = inBuffer[0];
    board_firmware_known = true;
    return 0;
}

int usbCallHandler::get_firmware(uint16_t *version, uint8_t *variant){
    if(!board_firmware_known)
        return -421;
    *version = board_firmver;
    *variant = board_variant;
    return 0;
}

double usbCallHandler::get_samples_per_second(){
    switch(deviceMode){
    case 0:
    case 1:
    case 2:
    case 3:
    case 4:
    case 7:
        return scope_sample_rate();
    case 6:
        return fast_sample_rate();
    default:
        return 0;
    }
}

int usbCallHandler::set_synchronous_pause_state(bool newState){
    if(newState && !synchronous_pause_state){
        buffer_read_write_mutex.lock();
        synchronous_pause_state = true;
        return 0;
    }

    if(!newState && synchronous_pause_state){
        buffer_read_write_mutex.unlock();
        return 0;
    }

    //Otherwise you don't want to do anything.  You should never set the state twice.
    return 1;
}

int usbCallHandler::setPaused(int channel, bool is_paused)
{
    if(channel != 1 && channel != 2) return 1;
    std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
    pause_channel(channel, is_paused);
    return 0;
}

// Caller must hold buffer_read_write_mutex.
void usbCallHandler::pause_channel(int channel, bool is_paused)
{
    if(getPaused(channel) && !is_paused){
        // Running again, a single shot waits for an edge still to come.
        const o1buffer *trigger_channel = analog_buffer(view_trigger.channel);
        if(trigger_channel) view_shot_from = trigger_channel->total_samples_added;
    }
    if(channel==1){
        // CH1 owns two capture buffers (CHA and the mode-6 fast one).
        // Drive both in lockstep, so a pause set in one mode can't leave the
        // other buffer stranded frozen after a device-mode change.
        internal_o1_buffer_fast->setPaused(is_paused);
        internal_o1_buffer_CHA->setPaused(is_paused);
    } else {
        internal_o1_buffer_CHB->setPaused(is_paused);
    }
}

bool usbCallHandler::getPaused(int channel)
{
    if(channel==1){
        if(deviceMode==6)
            return internal_o1_buffer_fast->getPaused();
        else
            return internal_o1_buffer_CHA->getPaused();
    } else if (channel == 2){
        return internal_o1_buffer_CHB->getPaused();
    }
    return 1;
}

void usbCallHandler::set_view_transform(int channel, const librador_view_transform &transform)
{
    std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
    if(channel == 1){
        internal_o1_buffer_CHA->view_transform = transform;
        internal_o1_buffer_fast->view_transform = transform;
    } else if(channel == 2){
        internal_o1_buffer_CHB->view_transform = transform;
    }
}

double usbCallHandler::get_view_mean(int channel)
{
    std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
    const o1buffer *buf = analog_buffer(channel);
    return buf ? buf->view_mean : 0;
}

void usbCallHandler::set_view_trigger(const librador_view_trigger &trigger)
{
    std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
    view_trigger = trigger;
}

// A trigger is looked for over the axis's length before the place it would be
// shown, and over at least this long, so that a wave slower than the axis is
// wide holds still too.
static constexpr double kViewSearchSeconds = 0.2;

// Settles which sample is at time 0 of the view for the frame about to be
// drawn, once for both channels: the samples that arrive while the frame is
// being read cannot move one channel against the other.
int usbCallHandler::update_view(const librador_view_request &request, librador_view *view)
{
    std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
    *view = librador_view{};

    std::vector<o1buffer*> shown;
    for(int channel : {1, 2}){
        if(o1buffer *buf = analog_buffer(channel)) shown.push_back(buf);
        if(o1buffer *buf = digital_buffer(channel)) shown.push_back(buf);
    }
    if(shown.empty()) return -1;

    const double rate = shown[0]->m_samples_per_second;
    const auto samples = [rate](double seconds){ return (int64_t) llround(seconds * rate); };
    const int64_t span = samples(std::max(kViewSearchSeconds, request.t_max - request.t_min));

    // Samples of a channel that was paused before the view ever showed it.
    for(o1buffer *buf : shown){
        if(buf->getPaused() && !buf->view_origin_valid){
            buf->view_origin = (int64_t) buf->recordEnd() - 1 - samples(request.t_newest);
            buf->view_origin_valid = true;
        }
    }

    o1buffer *const source = analog_buffer(view_trigger.channel);
    const int level = source ? source->triggerLevel(view_trigger.level_v, deviceMode == 7) : 0;
    const int level_shown = source ? level + source->triggerAcOffset(view_trigger.level_v, deviceMode == 7) : 0;
    const bool same_edge = view_trigger.channel == view_trigger_seen.channel && view_trigger.rising == view_trigger_seen.rising;
    const bool running = std::any_of(shown.begin(), shown.end(), [](const o1buffer *buf){ return !buf->getPaused(); });

    if(running){
        const int64_t newest = (int64_t) shown[0]->total_samples_added - 1;
        int64_t origin = newest - samples(request.t_newest);
        view_triggered = false;
        if(source){
            // The last place an edge can be shown: where t_trigger is while
            // the newest sample is at t_newest.
            const int64_t bound = newest + std::min<int64_t>(0, samples(request.t_trigger - request.t_newest));
            const uint64_t oldest = (uint64_t) std::max<int64_t>((int64_t) source->liveBegin(), bound - span);
            // A level that moves by less than an ADC step (Auto Level follows
            // the signal's noise) does not change which edges there are.
            const bool same_level = std::abs(level - view_level) < trigger_steps_per_lsb();
            if(!same_edge || !same_level || (view_trigger.single_shot && !view_trigger_seen.single_shot)){
                view_shot_from = source->total_samples_added;
            }
            // A single shot also needs what arrived since it last looked, so
            // that a frame that took long passes over no edge.
            const uint64_t needed = view_trigger.single_shot
                ? std::max(source->liveBegin(), std::min(oldest, view_shot_from)) : oldest;
            if(!same_edge || !same_level || view_edges.begin() > needed || view_edges.end() < needed
               || view_edges.end() > source->total_samples_added){
                view_edges.restart(needed);
                view_level = level;
            }
            view_edges.scan(source->total_samples_added, view_trigger.rising, level_shown, trigger_steps_per_lsb(),
                [source](uint64_t k){ return source->liveSample(k); });

            int64_t edge = -1;
            for(const uint64_t e : view_edges.edges()){
                if((int64_t) e > bound) break;
                if(e >= oldest) edge = (int64_t) e;
                if(view_trigger.single_shot && e >= view_shot_from){
                    edge = (int64_t) e;
                    view->shot = true;
                    break;
                }
            }
            view_edges.forgetBefore(oldest);
            view_shot_from = std::max(view_shot_from, std::min((uint64_t) std::max<int64_t>(0, bound + 1), view_edges.end()));
            if(edge >= 0){
                view_triggered = true;
                origin = edge - samples(request.t_trigger);
            }
            if(view->shot){
                // Both channels stop with the axis filled up to t_newest.
                const uint64_t end = (uint64_t) std::max<int64_t>(edge, origin + samples(request.t_newest)) + 1;
                for(o1buffer *buf : {internal_o1_buffer_CHA, internal_o1_buffer_CHB, internal_o1_buffer_fast}){
                    buf->freeze(end);
                    buf->view_origin_valid = false;
                }
                for(o1buffer *buf : shown){
                    buf->view_origin = origin;
                    buf->view_origin_valid = true;
                }
            }
        }
        for(o1buffer *buf : shown){
            if(buf->getPaused()) continue;
            buf->view_origin = origin;
            buf->view_origin_valid = true;
        }
    } else if(source){
        // Both paused: the view stays on the samples it shows, except that
        // they move with the trigger's marker, and that a trigger changed
        // meanwhile goes to the nearest edge the record holds.
        const int64_t marker = source->view_origin + samples(request.t_trigger);
        int64_t shift = view_triggered ? samples(view_t_trigger) - samples(request.t_trigger) : 0;
        if(!same_edge || level != view_level){
            const int64_t from = std::max((int64_t) source->recordBegin(), marker - span);
            const int64_t to = std::min((int64_t) source->recordEnd(), marker + span);
            view_triggered = false;
            shift = 0;
            if(from < to){
                EdgeFinder record;
                record.restart((uint64_t) from);
                record.scan((uint64_t) to, view_trigger.rising, level_shown, trigger_steps_per_lsb(),
                    [source](uint64_t k){ return source->recordSample(k); });
                int64_t nearest = -1;
                for(const uint64_t e : record.edges()){
                    if(nearest < 0 || std::abs((int64_t) e - marker) < std::abs(nearest - marker)) nearest = (int64_t) e;
                }
                if(nearest >= 0){
                    view_triggered = true;
                    shift = nearest - marker;
                }
            }
            view_level = level;
        }
        for(o1buffer *buf : shown) buf->view_origin += shift;
    } else {
        view_triggered = false;
    }

    view_trigger_seen = view_trigger;
    view_t_trigger = request.t_trigger;
    view->triggered = view_triggered;
    return 0;
}

int usbCallHandler::get_view_analog(int channel, double t_min, double t_max, double sample_rate_hz, std::vector<double> &t, std::vector<double> &v)
{
    std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
    o1buffer *buf = analog_buffer(channel);
    if(!buf) return -1;
    buf->getViewVolts(t_min, t_max, sample_rate_hz, deviceMode == 7, t, v);
    return 0;
}

int usbCallHandler::get_view_digital(int channel, double t_min, double t_max, double sample_rate_hz, std::vector<double> &t, std::vector<double> &v)
{
    std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
    o1buffer *buf = digital_buffer(channel);
    if(!buf) return -1;
    buf->getViewBits(t_min, t_max, sample_rate_hz, t, v);
    run_decoders(channel);
    return 0;
}

int usbCallHandler::find_view_edges(int channel, bool rising, double level_v, double t_min, double t_max, std::vector<double> &t)
{
    std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
    t.clear();
    o1buffer *buf = analog_buffer(channel);
    if(!buf) return -1;
    const double rate = buf->m_samples_per_second;
    const int64_t from = std::max<int64_t>((int64_t) buf->recordBegin(), buf->view_origin + llround(t_min * rate));
    const int64_t to = std::min<int64_t>((int64_t) buf->recordEnd(), buf->view_origin + llround(t_max * rate) + 1);
    if(from >= to) return 0;
    EdgeFinder edges;
    edges.restart((uint64_t) from);
    edges.scan((uint64_t) to, rising, buf->triggerLevel(level_v, deviceMode == 7) + buf->triggerAcOffset(level_v, deviceMode == 7),
        trigger_steps_per_lsb(), [buf](uint64_t k){ return buf->recordSample(k); });
    for(const uint64_t e : edges.edges()) t.push_back((double)((int64_t) e - buf->view_origin) / rate);
    return 0;
}

void usbCallHandler::setUartDecodeSettings(int channel, UartSettings new_settings)
{
    if(channel==1)
        internal_o1_buffer_CHA->setUartDecodeSettings(new_settings);
    else if (channel==2)
        internal_o1_buffer_CHB->setUartDecodeSettings(new_settings);
}
 char *usbCallHandler::getI2c_String()
{
    return m_i2c_decoder->getString();
}

// Under dispatch_frame()'s lock.  The decoder empties both channels' buffers when they
// are out of step, which halfway through a frame they always look.  Without the lock that
// could leave CH2's samples behind CH1's until the next mode change (one call in 160, by up
// to a second, in a simulation of it at 1000 frames a second).
void usbCallHandler::setI2cIsDecoding(bool new_decode_on){
    std::lock_guard<std::mutex> lock(buffer_read_write_mutex);
    m_i2c_decoder->setIsDecoding(new_decode_on);
}

bool usbCallHandler::isoThreadIsActive(){
    return iso_thread_active;
}

#ifdef PLATFORM_ANDROID
int usbCallHandler::flashFirmware(int file_descriptor){

    libusb_device *device_ptr;

    init_libusb();
    int error = setup_usb_control(file_descriptor);

    char firmware_filename[64];
    snprintf(firmware_filename, sizeof firmware_filename, "labrafirm_%04X_%02x.hex",
        EXPECTED_FIRMWARE_VERSION, DEFINED_EXPECTED_VARIANT);

    if(!librador_get_host_hooks().prepare_firmware_hex){
        LIBRADOR_LOG(LOG_ERROR, "No prepare_firmware_hex host hook registered; cannot flash");
        return -1;
    }
    const char* firmware_copy_filepath
        = librador_get_host_hooks().prepare_firmware_hex(firmware_filename);
    if(!firmware_copy_filepath){
        LIBRADOR_LOG(LOG_ERROR, "prepare_firmware_hex failed for %s", firmware_filename);
        return -1;
    }

    LIBRADOR_LOG(LOG_DEBUG, "FLASHING %s", firmware_copy_filepath);

    //Set up interface to dfuprog
    int exit_code;
    char command[256];

    //Run stage 1
    LIBRADOR_LOG(LOG_DEBUG, "\n\nFlashing Firmware, stage 1.\n\n");
    snprintf(command, sizeof command, "dfu-programmer atxmega32a4u erase --force --debug 300");
    exit_code = dfuprog_virtual_cmd(command, device_ptr, handle, ctx, 0);
    if (exit_code) {
        LIBRADOR_LOG(LOG_WARNING, "ERROR ERASING FIRMWARE.");
    } else {
        LIBRADOR_LOG(LOG_DEBUG, "ERASED FIRMWARE.");
    }
    ctx = nullptr;
    handle=  nullptr;

    init_libusb();
    error = setup_usb_control(file_descriptor);

    //Run stage 2
    LIBRADOR_LOG(LOG_DEBUG, "\n\nFlashing Firmware, stage 2.\n\n");
    snprintf(command, sizeof command, "dfu-programmer atxmega32a4u flash %s --debug 300", firmware_copy_filepath);
    exit_code = dfuprog_virtual_cmd(command, device_ptr, handle, ctx, 0);
    if (exit_code) {
        LIBRADOR_LOG(LOG_WARNING, "\n\n\nERROR WRITING NEW FIRMWARE TO DEVICE.\n\n\n");
        //return exit_code+200;
    }
    ctx = nullptr;
    handle=  nullptr;

    init_libusb();
    error = setup_usb_control(file_descriptor);

    //Run stage 3
    LIBRADOR_LOG(LOG_DEBUG, "\n\nFlashing Firmware, stage 3.\n\n");
    dfu_launch();
    starting_after_flash = true;
    return 0;
}
#endif

void usbCallHandler::dfu_launch() {
    LIBRADOR_LOG(LOG_DEBUG, "\n\n\nDFU LAUNCH.\n\n\n");
    int exit_code;
    char command[256];
    snprintf(command, sizeof command, "dfu-programmer atxmega32a4u launch");
#ifdef PLATFORM_ANDROID
    libusb_device *device_ptr;
    exit_code = dfuprog_virtual_cmd(command, device_ptr, handle, ctx, 0);
    ctx = nullptr;
    handle=  nullptr;
#else
    // Desktop libdfuprog manages its own libusb context and device discovery
    exit_code = dfuprog_virtual_cmd(command);
#endif
    if (exit_code) {
        LIBRADOR_LOG(LOG_WARNING, "\n\n\n DFU LAUNCH ERROR\n\n\n");
        //return exit_code+300;
    }
}

int usbCallHandler::check_firmware_and_start_iso(){
    // A board that does not answer is not one on other firmware: fail the
    // connect instead of offering a flash it could not take either.
    const int error = read_firmware();
    if(error){
        LIBRADOR_LOG(LOG_WARNING, "could not read the board's firmware version (error %d)\n", error);
        teardown_connection();
        return error;
    }
    const uint16_t firmver = board_firmver;
    const uint8_t variant = board_variant;
    LIBRADOR_LOG(LOG_DEBUG, "BOARD IS RUNNING FIRMWARE VERSION 0x%04hx", firmver);
    LIBRADOR_LOG(LOG_DEBUG, "EXPECTING FIRMWARE VERSION 0x%04hx", EXPECTED_FIRMWARE_VERSION);
    LIBRADOR_LOG(LOG_DEBUG, "FIRMWARE VARIANT = 0x%02hx", variant);
    LIBRADOR_LOG(LOG_DEBUG, "EXPECTED VARIANT = 0x%02hx", DEFINED_EXPECTED_VARIANT);

    if((firmver != EXPECTED_FIRMWARE_VERSION) || (variant != DEFINED_EXPECTED_VARIANT)){
        LIBRADOR_LOG(LOG_DEBUG, "Unexpected Firmware!!");
        if(librador_get_host_hooks().request_firmware_flash)
            librador_get_host_hooks().request_firmware_flash();
        return 1;
    }
    return setup_usb_iso();
}

void usbCallHandler::teardown_connection(){
    // Idempotent and thread-safe: may be reached concurrently by the flash
    // worker and the main thread's disconnect detection (SIGABRT from a
    // double std::thread::join otherwise).
    std::lock_guard<std::mutex> teardown_lock(teardown_mutex);
    connected = false;
    board_firmware_known = false;
    if(data_frame_counter || frames_ok || frames_dropped){
        LIBRADOR_LOG(LOG_DEBUG, "frame stats at teardown: ok=%llu bad_csum=%llu dropped=%llu unvalidated=%llu (transport %d)\n",
            (unsigned long long)frames_ok.load(), (unsigned long long)frames_bad_checksum.load(),
            (unsigned long long)frames_dropped.load(), (unsigned long long)frames_unvalidated.load(),
            active_transport);
    }
    stop_streaming();
    stop_stream_threads();
    if(handle){
        if(iface0_claimed){
            libusb_release_interface(handle, 0);
            iface0_claimed = false;
        }
        LIBRADOR_LOG(LOG_DEBUG, "Interface released\n");
        libusb_close(handle);
        handle = nullptr;
        LIBRADOR_LOG(LOG_DEBUG, "Device Closed\n");
    }
}

// Stops the stream: waits for every transfer to come back and for the ingest
// thread to have worked through what they delivered, then deselects the
// streaming alt setting.  The stream threads carry on.  The caller holds
// teardown_mutex.  Frames still waiting for their gain are dropped with the
// stream they came from: after a mode change they would be decoded as the
// new mode, into buffers that have been reset for it.
//
// How a transfer ends decides how the stream's transfers are brought back.
// An isochronous transfer ends by itself once its frames have passed, with
// data or with an error, so the iso transports' queued transfers are left to
// run out (about half a second).  They are not cancelled at once: in the QA
// rig's VMs cancelling them at every stop crashed the Linux guest's UHCI
// driver, and Windows aborts the whole pipe for each cancel.  But they get
// ISO_DRAIN_MS and no more: when the computer's USB controller loses its place
// in a transfer ring, none of them ever ends (Linux's xhci_hcd then logs
// "Transfer event TRB DMA ptr not part of current TD"), and the automatic
// reset that the app answers a silent stream with waited here for ever, with
// the window frozen.  A bulk read ends only when
// data arrives (its timeout is 0, see alloc_iso_transfers).  From a board
// that is streaming, the queued reads fill one after another and are all back
// in about a third of a second; from one that has stopped sending they never
// come back, and after a failed session open on Windows 11 the join below
// waited for sixteen of them for ever.  So the bulk reads get bulk_drain_ms(),
// twice the time a streaming board takes to fill them.  Whatever is still out
// after its time is cancelled, which is the one place a transfer is cancelled.
// (Cancelling them at once made every stop of a bulk stream on Windows take
// two seconds, where each cancel is a pipe abort.)
void usbCallHandler::stop_streaming(){
    if(stream_exists) {
        {
            // Under the callbacks' lock, so that one in the middle of
            // resubmitting its transfer has finished before the flag is set
            // and none resubmits after it.  The event thread brings the
            // transfers back; this thread waits for the last of them.
            std::unique_lock<std::mutex> lock(transfer_mutex);
            iso_thread_shutdown_requested = true;
            const auto all_back = [this]{ return iso_thread_shutdown_remaining_transfers == 0; };
            const int drain_ms = alloc_transport == LABRADOR_TRANSPORT_BULK ? bulk_drain_ms() : ISO_DRAIN_MS;
            if(!transfers_back_cv.wait_for(lock, std::chrono::milliseconds(drain_ms), all_back)){
                LIBRADOR_LOG(LOG_WARNING, "%d transfers did not come back within %d ms of the stop; cancelling them\n",
                    iso_thread_shutdown_remaining_transfers.load(), drain_ms);
                lock.unlock();
                for(libusb_transfer *transfer : allocated_transfers()){
                    // NOT_FOUND: already back.
                    const int error = libusb_cancel_transfer(transfer);
                    if(error && error != LIBUSB_ERROR_NOT_FOUND){
                        LIBRADOR_LOG(LOG_WARNING, "cancelling a transfer FAILED: %s\n", libusb_error_name(error));
                    }
                }
                lock.lock();
            }
            transfers_back_cv.wait(lock, all_back);
        }

        // prepare for possible replug
        iso_thread_shutdown_requested = false;
        free_transfers();
        stream_exists = false;

        // Everything the stream delivered is worked through before its state
        // is dropped; nothing more is queued now its transfers are back.
        std::unique_lock<std::mutex> lock(ingest_mutex);
        ingest_idle_cv.wait(lock, [this]{ return ingest_queue.empty() && !ingest_busy; });
    }
    pending_frames.clear();
    if(handle){
        if(claimed_iface >= 0){
            // Deselect the streaming alt setting so the device stops
            // producing, then release.  Only while the board still answers:
            // when it has gone (unplugged, or sent to its bootloader for a
            // firmware flash) the request could not reach it anyway, and
            // libusb 1.0.25 and 1.0.26 must not be asked.  Their
            // libusb_set_interface_alt_setting() unlocks the handle's mutex
            // without having locked it when the device is detached, and the
            // libusb_close() below then aborts the process on its
            // pthread_mutex_destroy() assertion.  Those are the system libusb
            // of Ubuntu 22.04 and Debian 12, which the .deb links.
            if(device_answers()){
                libusb_set_interface_alt_setting(handle, claimed_iface, 0);
            }
            if(claimed_iface != 0 || !iface0_claimed){
                libusb_release_interface(handle, claimed_iface);
            }
            claimed_iface = -1;
        }
    }
}

// Whether the board behind `handle` still answers a standard request
// (GET_STATUS).  Once the kernel has disconnected a device every request on
// its handle fails, whatever has since appeared on the same port, so this
// tells a board that is still there from one that has left.
bool usbCallHandler::device_answers(){
    unsigned char status[2];
    const int transferred = libusb_control_transfer(handle,
        LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_STANDARD | LIBUSB_RECIPIENT_DEVICE,
        LIBUSB_REQUEST_GET_STATUS, 0, 0, status, sizeof status, 250);
    if(transferred != (int)sizeof status){
        LIBRADOR_LOG(LOG_DEBUG, "the board no longer answers (%s); leaving its alt setting alone\n",
            transferred < 0 ? libusb_error_name(transferred) : "short answer");
        return false;
    }
    return true;
}

// Every transfer alloc_iso_transfers() made for the transport in use.
std::vector<libusb_transfer *> usbCallHandler::allocated_transfers(){
    std::vector<libusb_transfer *> transfers;
    if(alloc_transport == LABRADOR_TRANSPORT_BULK){
        transfers.assign(bulkCtx, bulkCtx + NUM_BULK_CTX);
    } else {
        const int ndata = (alloc_transport == LABRADOR_TRANSPORT_ISO6) ? AIO_EP_ISO6_COUNT : 1;
        for (int i=0; i<NUM_FUTURE_CTX; i++){
            for (int k=0; k<ndata; k++) transfers.push_back(isoCtx[k][i]);
            transfers.push_back(metaCtx[i]);
        }
    }
    return transfers;
}

void usbCallHandler::free_transfers(){
    if(alloc_transport < 0) return;
    for(libusb_transfer *transfer : allocated_transfers()) libusb_free_transfer(transfer);
    alloc_transport = -1;
    LIBRADOR_LOG(LOG_DEBUG, "Transfers freed.\n");
}

#ifdef PLATFORM_ANDROID
void usbCallHandler::respondToStartupOrUsbStateChange(bool is_plugged_in, int file_descriptor, bool bootloader_mode){
    if(is_plugged_in) {
        if(bootloader_mode) {
            LIBRADOR_LOG(LOG_DEBUG, "found in bootloader mode");
            if(starting_after_flash) {
                LIBRADOR_LOG(LOG_DEBUG, "startup after flash");
                starting_after_flash = false;
                init_libusb();
                int error = setup_usb_control(file_descriptor);
                set_bootloader_mode_allowed(false);
                dfu_launch();// firmware >= 0x000A boots after a single launch (bootloader-flag bug fixed)

                if(librador_get_host_hooks().confirm_firmware_flash)
                    librador_get_host_hooks().confirm_firmware_flash();
            } else {
                int flashRet = flashFirmware(file_descriptor);
                LIBRADOR_LOG(LOG_DEBUG, "flashRet: %d", flashRet);
            }
        } else {
            if(connected) {
                return;
            }
            // As in desktop_connect(): a session a failed control request
            // left behind goes before a new one opens.
            teardown_connection();
            init_libusb();
            int control_setup_success = setup_usb_control(file_descriptor);
            if(control_setup_success==0) {
                connected = true;
                check_firmware_and_start_iso();
                return;
            } else {
                connected = false;
                if(handle){
                    libusb_release_interface(handle, 0);
                    libusb_close(handle);
                    handle = nullptr;
                }
                return;
            }
        }
    } else {
        teardown_connection();
    }
}
#endif

SDL_IOStream* usbCallHandler::open_file(const char * filepath) {
    LIBRADOR_LOG(LOG_DEBUG, "daq filename: %s", filepath);
    if(librador_get_host_hooks().open_daq_stream)
        return librador_get_host_hooks().open_daq_stream(filepath);
    return SDL_IOFromFile(filepath, "w");
}

#ifndef PLATFORM_ANDROID
bool usbCallHandler::desktop_device_present(bool* bootloader_mode_out){
    // Legacy semantics: only the application-firmware and bootloader devices
    // count as present; a Gobindar-state (0xa000) board is NOT reported here
    // (callers of this signature predate Gobindar detection).
    bool app_mode = false;
    bool gobindar_mode = false;
    desktop_device_present_ex(&app_mode, bootloader_mode_out, &gobindar_mode);
    return app_mode || *bootloader_mode_out;
}

bool usbCallHandler::desktop_device_present_ex(bool* app_mode_out, bool* bootloader_mode_out, bool* gobindar_mode_out){
    *app_mode_out = false;
    *bootloader_mode_out = false;
    *gobindar_mode_out = false;
    if(init_libusb() < 0)
        return false;
    libusb_device** list;
    ssize_t n = libusb_get_device_list(ctx, &list);
    if(n < 0)
        return false;
    for(ssize_t i = 0; i < n; i++){
        libusb_device_descriptor desc;
        if(libusb_get_device_descriptor(list[i], &desc) != 0)
            continue;
        if(desc.idVendor != VID)
            continue;
        if(desc.idProduct == PID)
            *app_mode_out = true;
        else if(desc.idProduct == LABRADOR_BOOTLOADER_PID)
            *bootloader_mode_out = true;
        else if(desc.idProduct == LABRADOR_GOBINDAR_PID)
            *gobindar_mode_out = true;
    }
    libusb_free_device_list(list, 1);
    return *app_mode_out || *bootloader_mode_out || *gobindar_mode_out;
}

// On Linux a device's node is listed before udev has applied the rule that
// lets this user open it.  dfu-programmer run in that moment lists the
// bootloader, fails to open it and reports "no device present", which is how
// a firmware update failed a tenth of a second after the board re-enumerated.
// So there the bootloader counts as arrived once it can be opened.  (Elsewhere
// being listed is enough: Windows lists a device only once its driver is
// bound, and the bootloader's driver there is not one libusb can always open.)
bool usbCallHandler::desktop_bootloader_openable(){
#ifdef __linux__
    libusb_device_handle *bootloader = libusb_open_device_with_vid_pid(ctx, VID, LABRADOR_BOOTLOADER_PID);
    if(!bootloader)
        return false;
    libusb_close(bootloader);
#endif
    return true;
}

int usbCallHandler::desktop_connect(){
    if(connected)
        return 1;
    // A failed control request clears `connected` but leaves the session's
    // handle, interfaces and stream in place, and the app then connects
    // again: a second handle opened over them replaced the first in `handle`,
    // leaving the old one and its stream with nothing to close them.  So a
    // session still held is torn down first, through the one teardown path.
    teardown_connection();
    if(init_libusb() < 0)
        return -1;
    handle = libusb_open_device_with_vid_pid(ctx, VID, PID);
    if(!handle){
        LIBRADOR_LOG(LOG_WARNING, "Labrador device not found or could not be opened\n");
        return -2;
    }
    int error = claim_and_prepare();
    if(error)
        return error;
    connected = true;
    return check_firmware_and_start_iso();
}

void usbCallHandler::desktop_disconnect(){
    teardown_connection();
}

int usbCallHandler::desktop_flash_firmware(const char* hex_path){
    LIBRADOR_LOG(LOG_DEBUG, "desktop_flash_firmware: %s\n", hex_path);
    if(connected){
        set_bootloader_mode_allowed(true);
        reset_device(true);
        teardown_connection();
    }

    // Wait for the board to enumerate in bootloader mode.  libusb only lists
    // the device once the OS has configured it, and on Windows that means
    // after PnP has bound libusb0.sys to the freshly appeared 03EB:2FE4
    // device - several seconds the first time a machine sees it - so allow
    // well beyond the ~1 s the board itself needs (#450).  On Linux the wait
    // also covers the moment between the device being listed and udev letting
    // this user open it (desktop_bootloader_openable); a bootloader that is
    // listed but never becomes openable still goes on to the erase, which
    // then reports that it could not reach it.  A Chromebook asks its user
    // before Linux gets the bootloader, a device it has not seen before, so
    // there the wait is for a person: two minutes.
    const int appear_attempts = usb_is_crosvm() ? 1200 : 200;
    bool bootloader = false;
    for(int attempt = 0; attempt < appear_attempts; attempt++){
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if(desktop_device_present(&bootloader) && bootloader && desktop_bootloader_openable())
            break;
    }
    if(!bootloader){
        LIBRADOR_LOG(LOG_ERROR, "Board never appeared in bootloader mode\n");
        return -1;
    }

    int exit_code = dfuprog_virtual_cmd("dfu-programmer atxmega32a4u erase --force --debug 300");
    if(exit_code){
        // Never program a bootloader that would not erase: the link to it is
        // not working, and pressing on is how a board ends up blank (#450).
        // The old firmware is normally still intact, so hand control back to
        // it and report the failure.
        LIBRADOR_LOG(LOG_ERROR, "ERROR ERASING FIRMWARE (%d); not flashing\n", exit_code);
        dfuprog_virtual_cmd("dfu-programmer atxmega32a4u launch");
        set_bootloader_mode_allowed(false);
        return -3;
    }

    // The flash command goes through dfuprog_virtual_main as argv directly:
    // dfuprog_virtual_cmd tokenises its command string on spaces, which would
    // split hex_path (e.g. the default Windows install directory
    // "C:\Program Files\EspoTek Labrador\...").
    char argv_prog[] = "dfu-programmer";
    char argv_target[] = "atxmega32a4u";
    char argv_flash[] = "flash";
    std::vector<char> argv_hex(hex_path, hex_path + strlen(hex_path) + 1);
    char argv_debug[] = "--debug";
    char argv_level[] = "300";
    char *flash_argv[] = { argv_prog, argv_target, argv_flash, argv_hex.data(), argv_debug, argv_level };
    exit_code = dfuprog_virtual_main(6, flash_argv);
    if(exit_code){
        LIBRADOR_LOG(LOG_ERROR, "ERROR WRITING NEW FIRMWARE TO DEVICE (%d)\n", exit_code);
        return -2;
    }

    exit_code = dfuprog_virtual_cmd("dfu-programmer atxmega32a4u launch");
    if(exit_code)
        LIBRADOR_LOG(LOG_WARNING, "dfu launch reported %d (often benign)\n", exit_code);

    // The board may re-enumerate in bootloader mode once more (EEPROM flag);
    // keep launching (once a second) until it comes up as the application
    // firmware.  Allow as long as the wait for the bootloader above: through a
    // VM's USB passthrough the re-enumeration took longer than the 5 s this
    // used to allow, and the connect below then read the bootloader's answer
    // to the version request ("0xfe5b variant 91") and failed the update.
    for(int attempt = 0; attempt < appear_attempts; attempt++){
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if(!desktop_device_present(&bootloader))
            continue;
        if(!bootloader)
            break;
        if(attempt % 10 == 0)
            dfuprog_virtual_cmd("dfu-programmer atxmega32a4u launch");
    }

    if(librador_get_host_hooks().confirm_firmware_flash)
        librador_get_host_hooks().confirm_firmware_flash();
    set_bootloader_mode_allowed(false);
    // The application's device node can appear before udev has applied the
    // rule that lets this user open it: in a Linux VM the connect right after
    // the board came back failed with EACCES ("libusb requires write access
    // to USB device nodes").  Keep trying for up to 5 s while the board is
    // there but can't be opened (-2; nothing is held open then).
    int error = desktop_connect();
    for(int attempt = 0; error == -2 && attempt < 50; attempt++){
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        error = desktop_connect();
    }
    return error;
}

// WARNING: currently unused — calling libusb_reset_device with live iso
// transfers crashed on macOS (2026-07-04). A working version must stop the
// iso thread and cancel transfers BEFORE the port reset. Kept as the anchor
// for that future fix; do not wire this up as-is.
int usbCallHandler::desktop_hard_reset(){
    if(!connected || !handle)
        return -1;
    LIBRADOR_LOG(LOG_DEBUG, "Hard USB reset (uninitialised-state auto-heal)\n");
    libusb_reset_device(handle);
    teardown_connection();
    return 0;
}

int usbCallHandler::desktop_bootloader_recover(const char* hex_path){
    LIBRADOR_LOG(LOG_DEBUG, "Bootloader-mode board found: attempting launch\n");
    dfu_launch();

    // Wait for the board to come back as the application firmware.  The
    // bootloader's device is often still listed just after the launch, so
    // this waits for the application's device itself: stopping at the first
    // Labrador seen sent a board that was launching fine to be reflashed,
    // by when it had left the bootloader, and the recovery then failed
    // though the board was running its firmware.  5 s, as after a flash.
    bool app_mode = false;
    bool bootloader = false;
    bool gobindar = false;
    for(int attempt = 0; attempt < 50 && !app_mode; attempt++){
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        desktop_device_present_ex(&app_mode, &bootloader, &gobindar);
    }
    if(app_mode){
        int error = desktop_connect();
        if(error == 0 || error == 1){
            // 0 = streaming; 1 = connected but wrong firmware (the
            // request_firmware_flash hook has fired, the app takes it from here)
            LIBRADOR_LOG(LOG_DEBUG, "Bootloader recovery via launch succeeded\n");
            return error;
        }
    }

    // Launch didn't bring it back (application flash erased or corrupt):
    // do the full erase + flash + launch cycle.
    LIBRADOR_LOG(LOG_DEBUG, "Launch alone insufficient, reflashing\n");
    return desktop_flash_firmware(hex_path);
}

int usbCallHandler::desktop_gobindar_recover(const char* hex_path){
    LIBRADOR_LOG(LOG_DEBUG, "Gobindar-state board (PID 0x%04x): waiting for user to force bootloader\n", LABRADOR_GOBINDAR_PID);

    // Qt parity (genericusbdriver.cpp deGobindarise -> flashFirmware): the
    // 0xa000 device is never sent anything (Qt's bootloaderJump control
    // transfer is skipped because the driver is not "connected").  The user
    // shorts Digital Out 1 to GND and replugs the board, which forces the
    // hardware bootloader (0x2fe4); Qt then retries the dfu erase every
    // 200 ms until that device answers.  We wait for the bootloader to
    // enumerate at the same cadence, with a generous cap instead of Qt's
    // infinite loop, then reuse the standard erase + flash + launch cycle.
    set_bootloader_mode_allowed(true);

    bool app_mode = false;
    bool bootloader_mode = false;
    bool gobindar_mode = false;
    bool entered_bootloader = false;
    const int poll_interval_ms = 200;               // Qt's retry cadence
    const int max_attempts = 10 * 60 * 1000 / poll_interval_ms;  // ~10 minutes, user-paced
    for(int attempt = 0; attempt < max_attempts; attempt++){
        std::this_thread::sleep_for(std::chrono::milliseconds(poll_interval_ms));
        desktop_device_present_ex(&app_mode, &bootloader_mode, &gobindar_mode);
        if(bootloader_mode){
            entered_bootloader = true;
            break;
        }
    }
    if(!entered_bootloader){
        set_bootloader_mode_allowed(false);
        LIBRADOR_LOG(LOG_ERROR, "Gobindar recovery: board never entered bootloader mode\n");
        return -10;
    }

    // Bootloader is up: erase + flash + launch + double-launch, then connect.
    // (desktop_flash_firmware sees the bootloader immediately and resets
    // set_bootloader_mode_allowed(false) itself when done.)
    LIBRADOR_LOG(LOG_DEBUG, "Gobindar recovery: bootloader found, reflashing\n");
    return desktop_flash_firmware(hex_path);
}
#endif


