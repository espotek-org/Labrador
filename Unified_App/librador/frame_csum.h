#ifndef FRAME_CSUM_H
#define FRAME_CSUM_H

// The checksum the board sends with every frame (firmware 0x0012 on): the
// low byte of the CRC-16 of the frame's bytes, polynomial 0x1021, started
// from 0, most significant bit first, which the XMEGA's CRC unit computes.
// An iso frame's checksum travels in its meta packet and a bulk frame's in
// its header.
//
// Up to firmware 0x0011 it was the XOR of the bytes.  That takes two values
// on a quiet input: an even number of equal bytes cancels, so with samples
// that are one of two neighbouring values it says only whether an odd or an
// even number of them had the other value.  The six iso6 streams are aligned
// by this checksum (realign_iso6), which left one bit a frame to do it with.
// The CRC takes all 256 values as soon as two frames differ at all.
//
// A CRC is linear over XOR, which the alignment searches rely on: the
// checksum of an iso frame is the XOR of one value per slice, each computed
// from that slice's bytes and its place in the frame alone (iso_slice_csum).
//
// The frame's size, and with it what the checksum covers, is the rate tier's
// (firmware 0x0014 on; LABRADOR_RATE_TIER_* in usbcallhandler.h).

#include <cstdint>

namespace frame_csum {

const int SLICES = 6;
const int TIERS = 3;

// A rate tier's frame as the board sends it, indexed by LABRADOR_RATE_TIER_*
// (the firmware's main_aio_set_tier holds the same numbers).
struct Layout {
    // The frame: 1 ms of samples.
    int frame_bytes;
    // What each of the six iso6 endpoints sends a frame.  Endpoints 0-2 carry
    // the frame's first half and 3-5 its second, at steps of this size, so
    // the third slice of each half can run past the half (by 2 bytes at tier
    // 500 and 4 at tier 1000).  Those bytes are not the frame's.
    int slice_bytes;
    // A bulk frame's first bytes go on the wire straight from the board's
    // buffer while it copies the rest, and it sums the rest as it copies
    // them, so they come first in a bulk frame's checksum.
    int bulk_head_bytes;

    // How many of slice k's bytes are the frame's.
    constexpr int slice_used(int k) const {
        return (k % 3 == 2) ? frame_bytes / 2 - 2 * slice_bytes : slice_bytes;
    }
};

constexpr Layout kLayouts[TIERS] = {
    {500, 84, 192},
    {750, 125, 320},
    {1000, 168, 960},
};

struct Crc16Tables {
    uint16_t step[256];                    // the CRC after one more byte, indexed by the CRC's high byte XOR that byte
    uint16_t advance[TIERS][SLICES][16];   // what bit b of slice k's CRC becomes once the slices after it have gone through
    Crc16Tables(){
        for(int v = 0; v < 256; v++){
            uint16_t c = (uint16_t)(v << 8);
            for(int b = 0; b < 8; b++) c = (uint16_t)((c & 0x8000) ? (c << 1) ^ 0x1021 : c << 1);
            step[v] = c;
        }
        for(int tier = 0; tier < TIERS; tier++){
            int bytes_after = 0;
            for(int k = SLICES - 1; k >= 0; k--){
                for(int b = 0; b < 16; b++){
                    uint16_t c = (uint16_t)(1u << b);
                    for(int i = 0; i < bytes_after; i++) c = (uint16_t)((c << 8) ^ step[c >> 8]);
                    advance[tier][k][b] = c;
                }
                bytes_after += kLayouts[tier].slice_used(k);
            }
        }
    }
};

inline const Crc16Tables &tables(){
    static const Crc16Tables t;
    return t;
}

// The CRC c carried on through n more bytes.
inline uint16_t crc16(uint16_t c, const unsigned char *p, int n){
    const Crc16Tables &t = tables();
    for(int i = 0; i < n; i++) c = (uint16_t)((c << 8) ^ t.step[(c >> 8) ^ p[i]]);
    return c;
}

// An iso frame's checksum: its bytes in order.
inline unsigned char iso_frame_csum(const unsigned char *frame, int tier){
    return (unsigned char)(crc16(0, frame, kLayouts[tier].frame_bytes) & 0xff);
}

// Slice k's share of its iso frame's checksum: the XOR of the six shares is
// the frame's checksum.  The bytes that follow a slice act on its CRC as a
// fixed map of its 16 bits, which the table holds for each slice position.
inline unsigned char iso_slice_csum(const unsigned char *slice, int k, int tier){
    const Crc16Tables &t = tables();
    const uint16_t c = crc16(0, slice, kLayouts[tier].slice_used(k));
    uint16_t out = 0;
    for(int b = 0; b < 16; b++) if(c & (1u << b)) out ^= t.advance[tier][k][b];
    return (unsigned char)(out & 0xff);
}

// A bulk frame's checksum: the bytes after the head, then the head.
inline unsigned char bulk_frame_csum(const unsigned char *frame, int tier){
    const Layout &l = kLayouts[tier];
    const uint16_t c = crc16(0, frame + l.bulk_head_bytes, l.frame_bytes - l.bulk_head_bytes);
    return (unsigned char)(crc16(c, frame, l.bulk_head_bytes) & 0xff);
}

}

#endif
