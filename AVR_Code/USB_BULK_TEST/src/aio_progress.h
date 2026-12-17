#ifndef AIO_PROGRESS_H
#define AIO_PROGRESS_H

// Firmware 0x0013. Header byte 1 retains its transport marker in bits 0-6.
// Bit 7 reports one observation, not a verdict that the board is stuck.
#define AIO_DMA_IDLE 0x80

static inline unsigned char aio_header_matches(unsigned char byte, unsigned char marker)
{
    return (byte & ~AIO_DMA_IDLE) == marker;
}

// Read the transfer counts twice WITHIN a frame. Sampling once per USB
// frame can see the same count indefinitely on a phase-locked stream.
// DMA CH2 fills the first input and CH3 the second in the two-input modes.
static inline unsigned char aio_dma_status(unsigned char mode,
    unsigned short before2, unsigned short before3,
    unsigned short after2, unsigned short after3)
{
    const unsigned char dual = mode == 1 || mode == 2 || mode == 4;
    return (before2 == after2 || (dual && before3 == after3)) ? AIO_DMA_IDLE : 0;
}
#endif
