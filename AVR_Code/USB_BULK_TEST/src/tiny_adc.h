/*
 * tiny_adc.h
 *
 * Created: 19/06/2015 7:15:32 PM
 *  Author: Esposch
 */ 


#ifndef TINY_ADC_H_
#define TINY_ADC_H_

#include <stdio.h>
#include <asf.h>
#include "globals.h"

void tiny_adc_setup(unsigned char mode);
#ifdef AIO_INTERFACE
void tiny_adc_tier_changed(void);
#endif
void tiny_adc_ch0setup(unsigned char gain_mask);
void tiny_adc_ch1setup(unsigned char gain_mask);
uint8_t ReadCalibrationByte(uint8_t index);  //FROM: http://www.avrfreaks.net/forum/xmega-production-signature-row
void tiny_adc_pid_setup(void);

//The power supply's output as its regulating loop (TC_PSU_OVF, tiny_timer.c)
//reads it: the top eight bits of ADC channel 1's latest result.  Which byte
//holds them depends on the ADC's resolution, and the ADC itself is asked for
//it.  The multimeter (mode 7) runs the ADC at 12 bits, left adjusted, and
//every other analog mode at 8; the logic analyser modes (3 and 4) leave the
//ADC as the mode before them set it, and a mode request sets the ADC up at
//once while the DMA, and with it global_mode, follows from the main loop.
//The loop used to pick the byte by global_mode == 7.  In a logic mode entered
//from the multimeter it then read the low byte of a 12-bit result, which is
//noise, and walked the supply's duty cycle to its limit in about half a
//second.  At that duty the converter's output falls to nothing, so the loop
//held it there, and the scope inputs read the bottom of their range until
//the next PSU request (0xa3) restarted the loop.  (Requests no longer do: the
//loop steps back from the limit by itself.)
static inline char tiny_adc_psu_reading(void){
	if((ADCA.CTRLB & ADC_RESOLUTION_gm) == ADC_RESOLUTION_LEFT12BIT_gc){
		//Reading the low byte latches the high byte of the same result.
		(void) ADCA.CH1.RESL;
		return ADCA.CH1.RESH;
	}
	return ADCA.CH1.RESL;
}

//Gain changes without a gap or a mislabelled sample.
//
//A mode request (0xa5) for the mode the board is already in only changes the
//scope gain.  tiny_adc_queue_gain() queues it, and as the next frame buffer
//begins, the acquisition DMA's block-complete interrupt sets it at a fixed
//point of the ADC's cycle, a fixed time after a conversion of channel 0
//finishes (tiny_adc_switch_now).  Nothing else
//changes: the ADC keeps free-running and the DMA, the buffer halves and the
//USB stream carry on.
//
//Every frame says which gain its samples were taken at.  acq_tag[b] describes
//frame buffer b (0 or 1: the buffer halves the stream sends and the meta
//checksums cover, see aio_frame_csum): bits 0-2 are the ADC GAIN code (ADC
//CH.CTRL bits 4:2, librador's gainMask >> 2), and ACQ_TAG_SWITCHED says the
//gain changed in this buffer.  A channel's first K samples in it were taken
//at the previous gain, K = n + C: n is the number of that channel's samples
//of the buffer the DMA had written as of the conversion the write is timed
//from (acq_switch_n1 for CH1, acq_switch_n2 for CH2; each channel's DMA
//starts its own blocks, and on iso1 and bulk CH2's can start a sample or two
//after CH1's), and C, the ADC's pipeline, is a constant of the mode and
//channel that librador holds.  C is constant because the counts and the
//write are both tied to that conversion: the counts are taken once the DMA
//has moved it, well before the next, and the write falls at a fixed point of
//the ADC's cycle after it, with interrupts off from the conversion to the
//write.  (Counts taken after the write caught
//the next conversion's transfer on one or two switches in a hundred on bulk
//in mode 2.)
//
//On the wire: the iso meta's byte 6 carries buffer 0's tag in its low nibble
//and buffer 1's in its high; byte 7 carries acq_switch_n1 in its low nibble
//and acq_switch_n2 in its high.  The bulk header's byte 8 carries the sent
//buffer's tag, and byte 7 the two counts the same way.
#define ACQ_TAG_SWITCHED 0x08
#define ACQ_NO_SWITCH 0xff
//The counts have four bits each.  A switch that would need more (held off
//that long) waits for the next buffer.  Both nibbles 15 (byte 0xFF) mean the
//gain was last set by a full mode set, which restarts both buffers, rather
//than switched: the host tells the two apart by it when a frame's own tag
//was lost (librador's untagged_frame_gain).
#define ACQ_SWITCH_MAX_N 14
#define ACQ_COUNTS_NONE 0x0F
extern volatile unsigned char acq_tag[2];
//The buffer a gain switch began, until the writer has moved on from it
//(the SOF upkeep in the repeating regimes); ACQ_NO_SWITCH otherwise.
extern volatile unsigned char acq_switched_buffer;
extern volatile unsigned char acq_switch_n1;
extern volatile unsigned char acq_switch_n2;
//The gain code of the samples the ADC is converting now.
extern volatile unsigned char adc_gain_code;
//Gain switches that gave up waiting for a conversion ([0]) or for the
//acquisition DMA ([1]) and went to the next buffer (tiny_adc_switch_body).
extern volatile unsigned char acq_switch_waits_timed_out[2];
//The gain write's delay after the conversion it is timed from, in passes of a
//3-cycle loop; set per tier and mode by tiny_adc_setup.
extern volatile unsigned char acq_write_delay;

//The mode the last mode request (0xa5) set the board up for, 255 before the first.
extern volatile unsigned int adc_scope_mode;
//A gain change queued by tiny_adc_queue_gain for the next frame buffer.
extern volatile unsigned char adc_gain_pending;
//The buffer and DMA start count the switch being made is for (the arguments
//of tiny_adc_switch_body, which is called through tiny_adc_switch_saved).
extern volatile unsigned char adc_switch_buffer;
extern volatile unsigned short adc_switch_block_start;
void tiny_adc_queue_gain(unsigned int gain_masks);
//A full mode set has just written the gain (tiny_adc_ch0setup): no switch is
//pending and both buffers will be refilled at it.
void tiny_adc_gain_set_directly(unsigned int gain_masks);
//After a DMA rebuild (main loop): a gain queued meanwhile is applied now, and
//both buffers are tagged with it, since the rebuild restarts them.
void tiny_adc_dma_rebuilt(void);
//tiny_adc_switch_saved (usb_isr.s) saves the registers and calls this.
void tiny_adc_switch_body(void);

//A tag store with a constant index compiles to one STS; through a computed
//index it takes the X or Z pointer, and the interrupt then saves and restores
//four more registers, whose pops ran 26 bus cycles straight.
static inline void acq_set_tag(unsigned char b, unsigned char tag){
	if(b) acq_tag[1] = tag;
	else acq_tag[0] = tag;
}

//From the acquisition DMA's block-complete interrupt, with a gain pending, as
//frame buffer b begins; block_start is the DMA's TRFCNT when b began.  The
//switch is a C function called through tiny_adc_switch_saved (usb_isr.s),
//which saves the registers it may use: called directly, it would have the
//interrupt's own prologue push every call-clobbered register on every
//frame, a long run of bus cycles (see usb_isr.s).  Interrupts are off inside
//it for at most a sample period and a few dozen cycles.
static inline void tiny_adc_switch_now(unsigned char b, unsigned short block_start){
	adc_switch_block_start = block_start;
	adc_switch_buffer = b;
	__asm__ __volatile__ ("call tiny_adc_switch_saved" ::: "memory");
}

#endif /* TINY_ADC_H_ */