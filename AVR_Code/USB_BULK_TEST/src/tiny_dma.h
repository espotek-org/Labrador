/*
 * tiny_dma.h
 *
 * Created: 25/06/2015 9:01:15 AM
 *  Author: Esposch
 */ 


#ifndef TINY_DMA_H_
#define TINY_DMA_H_

#include <stdio.h>
#include <asf.h>
#include "globals.h"

void tiny_dma_setup(void);
void tiny_dma_flush(void);

void tiny_dma_set_mode_0(void);
void tiny_dma_loop_mode_0(void);

void tiny_dma_set_mode_1(void);
void tiny_dma_loop_mode_1(void);

void tiny_dma_set_mode_2(void);
void tiny_dma_loop_mode_2(void);

void tiny_dma_set_mode_3(void);
void tiny_dma_loop_mode_3(void);

void tiny_dma_set_mode_4(void);
void tiny_dma_loop_mode_4(void);

void tiny_dma_set_mode_5(void);

void tiny_dma_set_mode_6(void);
void tiny_dma_loop_mode_6(void);

void tiny_dma_set_mode_7(void);
void tiny_dma_loop_mode_7(void);

void tiny_dma_delayed_set(unsigned char mode);
void tiny_dma_delayed_rebuild(void);

#ifdef AIO_INTERFACE
void tiny_dma_apply_transport(void);
#endif

//The acquisition DMA (CH2, and CH3 in mode 2) runs in one of two regimes.
//Repeating: one block holds both frame buffers and wraps, with no interrupt
//(iso6 in modes 0-4, and modes 6 and 7 on every transport).  Single-shot:
//one block per frame buffer, re-armed from the block-complete interrupt
//(iso1 and bulk in modes 0-4).  Variant 01 always repeats; variant 02 uses
//single-shot blocks in modes 0-4.
static inline unsigned char tiny_dma_acq_repeats(void){
#if defined(AIO_INTERFACE)
	return (global_mode >= 5) || (active_transport == TRANSPORT_ISO6);
#elif defined(SINGLE_ENDPOINT_INTERFACE)
	return global_mode >= 5;
#else
	return 1;
#endif
}
//Bytes of the acquisition block per frame buffer: the repeating block is two of them.
static inline unsigned short tiny_dma_acq_half_bytes(void){
	return (global_mode >= 5) ? PACKET_SIZE : HALFPACKET_SIZE;
}
//The repeating block's length in bytes (its TRFCNT as it wraps).
static inline unsigned short tiny_dma_acq_block_bytes(void){
	return (global_mode >= 5) ? BUFFER_SIZE : PACKET_SIZE;
}


#endif /* TINY_DMA_H_ */