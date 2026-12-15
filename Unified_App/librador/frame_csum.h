#ifndef FRAME_CSUM_H
#define FRAME_CSUM_H

// EXPERIMENT (not for release): the checksum an iso meta carries for its
// frame, in two candidate forms that replace the plain XOR.
//
// The XOR of a frame's 750 bytes takes few values on a quiet input: an even
// number of equal bytes cancels, so with samples that are one of two
// neighbouring values the checksum only says whether an odd or an even
// number of them had the other value.  Aligning the six iso6 streams by
// checksum then has one bit a frame to go on.  Both forms here make the
// position of a byte matter, so a frame of noise one bit deep gives a
// checksum that takes all 256 values.
//
// Both are linear over XOR, which the alignment searches need: the checksum
// of a frame is the XOR of one value per slice, each computed from that
// slice's bytes and its place in the frame alone (iso_slice_csum).
//
//   FRAME_CSUM_KIND 1: rotating XOR.  c = rol(c, 1) ^ byte, bytes in frame order.
//   FRAME_CSUM_KIND 2: the low byte of CRC-16 (polynomial 0x1021, start 0,
//                      most significant bit first), which the XMEGA's CRC
//                      unit computes.
//
// The bulk transport keeps the plain XOR in this experiment.

#include <cstdint>

#ifndef FRAME_CSUM_KIND
#error "FRAME_CSUM_KIND must be 1 (rotating XOR) or 2 (CRC-16 low byte)"
#endif

namespace frame_csum {

const int FRAME_BYTES = 750;
const int SLICES = 6;
const int SLICE_BYTES = FRAME_BYTES / SLICES;

#if FRAME_CSUM_KIND == 1

inline unsigned char rol8(unsigned char c, int n){
    n &= 7;
    return (unsigned char)((c << n) | (c >> ((8 - n) & 7)));
}

inline unsigned char run(const unsigned char *p, int n){
    unsigned char c = 0;
    for(int i = 0; i < n; i++) c = (unsigned char)(rol8(c, 1) ^ p[i]);
    return c;
}

// The checksum of a whole frame, as the board computes it.
inline unsigned char iso_frame_csum(const unsigned char *frame){
    return run(frame, FRAME_BYTES);
}

// Slice k's share of its frame's checksum: the XOR of the six is the frame's.
// Every byte that follows a slice rotates its checksum once more.
inline unsigned char iso_slice_csum(const unsigned char *slice, int k){
    return rol8(run(slice, SLICE_BYTES), SLICE_BYTES * (SLICES - 1 - k));
}

#elif FRAME_CSUM_KIND == 2

struct Crc16Tables {
    uint16_t step[256];             // the register after one byte, from a register whose high byte XOR the byte is the index
    uint16_t advance[SLICES][16];   // what bit b of a slice's CRC becomes once the slices after slice k have gone through
    Crc16Tables(){
        for(int v = 0; v < 256; v++){
            uint16_t c = (uint16_t)(v << 8);
            for(int b = 0; b < 8; b++) c = (uint16_t)((c & 0x8000) ? (c << 1) ^ 0x1021 : c << 1);
            step[v] = c;
        }
        for(int k = 0; k < SLICES; k++){
            for(int b = 0; b < 16; b++){
                uint16_t c = (uint16_t)(1u << b);
                for(int i = 0; i < SLICE_BYTES * (SLICES - 1 - k); i++) c = (uint16_t)((c << 8) ^ step[c >> 8]);
                advance[k][b] = c;
            }
        }
    }
};

inline const Crc16Tables &tables(){
    static const Crc16Tables t;
    return t;
}

inline uint16_t crc16(const unsigned char *p, int n){
    const Crc16Tables &t = tables();
    uint16_t c = 0;
    for(int i = 0; i < n; i++) c = (uint16_t)((c << 8) ^ t.step[(c >> 8) ^ p[i]]);
    return c;
}

inline unsigned char iso_frame_csum(const unsigned char *frame){
    return (unsigned char)(crc16(frame, FRAME_BYTES) & 0xff);
}

// Slice k's share of its frame's checksum: the XOR of the six is the frame's.
// A CRC is linear, so the bytes that follow a slice act on its CRC as a fixed
// map of its 16 bits, which the table holds for each slice position.
inline unsigned char iso_slice_csum(const unsigned char *slice, int k){
    const Crc16Tables &t = tables();
    const uint16_t c = crc16(slice, SLICE_BYTES);
    uint16_t out = 0;
    for(int b = 0; b < 16; b++) if(c & (1u << b)) out ^= t.advance[k][b];
    return (unsigned char)(out & 0xff);
}

#else
#error "FRAME_CSUM_KIND must be 1 (rotating XOR) or 2 (CRC-16 low byte)"
#endif

}

#endif
