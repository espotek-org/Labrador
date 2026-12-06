/*
 * globals.h
 *
 * Created: 18/04/2015 12:44:42 PM
 *  Author: Esposch
 */ 


#ifndef GLOBALS_H_
#define GLOBALS_H_

//#define SINGLE_ENDPOINT_INTERFACE
//#define AIO_INTERFACE

#ifdef AIO_INTERFACE
	#ifdef SINGLE_ENDPOINT_INTERFACE
		#error "AIO_INTERFACE and SINGLE_ENDPOINT_INTERFACE are mutually exclusive"
	#endif
	//Transport selected by the host via SET_INTERFACE (alt setting 1 on one of the three interfaces)
	#define TRANSPORT_NONE 0
	#define TRANSPORT_ISO6 1
	#define TRANSPORT_ISO1 2
	#define TRANSPORT_BULK 3
#endif

//#define VERO
#define OVERCLOCK 48
//#define FIRMWARE_VERSION_ID 0x0007
#define ATMEL_DFU_OFFSET 0x01fc

#define TC_SPISLAVE TCD0
#define TC_PSU TCD1
#define TC_PSU_OVF TCD1_OVF_vect
#define TC_DAC TCC0
#define TCDAC_OVF EVSYS_CHMUX_TCC0_OVF_gc
#define TC_AUXDAC TCC1
#define TC_CALI TCE0
#define TCDAC_AUX_OVF EVSYS_CHMUX_TCC1_OVF_gc
//Rate tiers: alternate settings 1, 2 and 3 of each transport interface
//carry 500, 750 or 1000 bytes of acquisition a frame (1 ms).  A frame is
//two halves, one a channel in modes 0-4, or one channel's samples in modes
//6 (8-bit) and 7 (12-bit, two bytes each):
//  tier 500:  250 kS/s a channel, 500 kS/s in mode 6, logic at 2 Mbit/s
//  tier 750:  375 kS/s a channel, 750 kS/s in mode 6, logic at 3 Mbit/s
//  tier 1000: 500 kS/s a channel, 1 MS/s in mode 6, logic at 4 Mbit/s
//The tier is set by SET_INTERFACE (main_aio_set_tier) before a stream
//starts; 750 is the rates of firmware 0x0010 and before.
#define ACQ_TIER_500  0
#define ACQ_TIER_750  1
#define ACQ_TIER_1000 2
#ifdef AIO_INTERFACE
extern volatile unsigned char acq_tier;
extern volatile unsigned short acq_frame_bytes;
extern volatile unsigned short acq_half_bytes;
//Each iso6 data endpoint sends this many bytes a frame (84, 125 or 168), its
//wMaxPacketSize.  Three of them carry a half (slices at 0, S and 2S), so the
//third slice can run past the half by a few bytes (2 at tier 500, 4 at
//1000), which are not payload; the host drops them.  Every packet is the
//endpoint's full size because short isochronous packets killed VMware's
//emulated xHCI (see librador's AIO_ISO6_PACKET_SIZE).
extern volatile unsigned char iso6_slice_bytes;
#define HALFPACKET_SIZE acq_half_bytes
#define PACKET_SIZE acq_frame_bytes
//Two of the largest frames, then room for the largest tier's bulk tail
//(see main.c): each tier's tail sits right after its two frames.
#define ISOBUF_SIZE (2 * 1000 + 64)
#else
#define HALFPACKET_SIZE 375
#define PACKET_SIZE 750
#define acq_tier ACQ_TIER_750
#define ISOBUF_SIZE 1500
#endif
//The ring the acquisition DMA writes in modes 6 and 7: two frames.
#define BUFFER_SIZE (PACKET_SIZE*2)
#define DACBUF_SIZE 512

//A free cycle in a run of CPU data-bus accesses.  The CPU has the bus ahead
//of the DMA controller, and a signal generator's DMA channel holds one
//pending trigger, so a run much over 24 bus cycles can cost it a sample;
//see src/usb_isr.s.
#define BUS_GAP() __asm__ __volatile__ ("nop" ::: "memory")

COMPILER_WORD_ALIGNED
extern volatile unsigned char isoBuf[ISOBUF_SIZE];
COMPILER_WORD_ALIGNED
extern volatile unsigned char dacBuf_CH1[DACBUF_SIZE];
extern volatile unsigned char dacBuf_CH2[DACBUF_SIZE];

extern volatile unsigned char b1_state;
extern volatile unsigned char b2_state;
extern volatile unsigned char usb_state;

extern volatile bool main_b_vendor_enable;

extern volatile uint16_t dacBuf_len;
extern volatile uint16_t auxDacBufLen;

extern volatile unsigned char dummy;

extern volatile unsigned char global_mode;
extern volatile bool repeat_forever;

extern volatile char PSU_target;

extern volatile unsigned char test_byte;

extern volatile unsigned char debugOnNextEnd;

extern volatile unsigned int median_TRFCNT;

extern volatile unsigned short dma_ch0_ran;
extern volatile unsigned short dma_ch1_ran;

extern volatile unsigned char futureMode;
extern volatile unsigned char modeChanged;

#ifdef AIO_INTERFACE
extern volatile unsigned char active_transport;
//Debug state readable via vendor request 0xab:
//[0]=active_transport [1]=endpoint arm-failure mask [2]=iso_callback count
//[3]=meta_callback count [4]=bulk hdr cb count [5]=bulk payload cb count
//[6]=usb_state [7]=global_mode [8],[9]=gain switch waits that timed out
//(acq_switch_waits_timed_out)
extern volatile unsigned char aio_dbg[10];
#endif

COMPILER_WORD_ALIGNED
extern const unsigned short firmver;
extern const unsigned char variant;

#include "unified_debug_structure.h"
extern unified_debug uds;

#endif /* GLOBALS_H_ */
