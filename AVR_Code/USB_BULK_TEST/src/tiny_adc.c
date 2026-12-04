/*
 * tiny_adc.c
 *
 * Created: 19/06/2015 7:17:23 PM
 *  Author: Esposch
 */ 

#include "tiny_adc.h"
#include "globals.h"
#include "tiny_dma.h"
#include "string.h"
#include <asf.h>
#include <stdio.h>
#include <avr/io.h>

// These 2 files need to be included in order to read
// the production calibration values from EEPROM
#include <avr/pgmspace.h>
#include <stddef.h>

//The ADC free-runs, converting one channel per ADC clock and sweeping the
//channels in turn: 0 (scope CH1), 1 (the PSU's feedback), 2 (scope CH2) and,
//in tier 750's mode 2, 3 (unused).  A channel's rate is the ADC clock over
//the number swept.  At 48 MHz:
//  tier   modes 0, 1, 2, 5, 7            mode 6
//  500    sweep 012 at 750 kHz: 250k     sweep 012 at 1.5 MHz: 500k
//  750    sweep 01 at 750 kHz: 375k      sweep 01 at 1.5 MHz: 750k
//         (mode 2: 0123 at 1.5 MHz)
//  1000   sweep 012 at 1.5 MHz: 500k     sweep 012 at 3 MHz: 1M
//Tier 750 is exactly the set-up of firmware 0x0010 to 0x0013.  3 MHz is over
//the 2 MHz XMEGA application notes give; on the boards tried the noise and
//the fit of a sine were the same as at 1.5 MHz.  Mode 7 converts 12 bits.
//Interrupts are off while the ADC is off: a gain switch waiting for a
//conversion (tiny_adc_switch_body) must not start in that window.
void tiny_adc_setup(unsigned char mode){
	unsigned char sweep, prescaler;
	const unsigned char fast = (mode == 6);
	if(acq_tier == ACQ_TIER_750){
		sweep = (mode == 2) ? ADC_SWEEP_0123_gc : ADC_SWEEP_01_gc;
		prescaler = (fast || mode == 2) ? ADC_PRESCALER_DIV32_gc : ADC_PRESCALER_DIV64_gc;
	}
	else if(acq_tier == ACQ_TIER_1000){
		sweep = ADC_SWEEP_012_gc;
		prescaler = fast ? ADC_PRESCALER_DIV16_gc : ADC_PRESCALER_DIV32_gc;
	}
	else{
		sweep = ADC_SWEEP_012_gc;
		prescaler = fast ? ADC_PRESCALER_DIV32_gc : ADC_PRESCALER_DIV64_gc;
	}
	irqflags_t flags = cpu_irq_save();
	PR.PRPA &=0b11111101;

	ADCA.CTRLA = 0x00; //Turn off
	ADCA.CTRLB = ADC_FREERUN_bm | ((mode == 7) ? ADC_RESOLUTION_LEFT12BIT_gc : ADC_RESOLUTION_8BIT_gc) | ADC_CONMODE_bm ;
	ADCA.REFCTRL = ADC_REFSEL_INTVCC2_gc;
	ADCA.EVCTRL = sweep;
	ADCA.PRESCALER = prescaler;
	ADCA.CALL = ReadCalibrationByte(offsetof(NVM_PROD_SIGNATURES_t, ADCACAL0));	//Load calibration bytes from production row.
	ADCA.CALH = ReadCalibrationByte(offsetof(NVM_PROD_SIGNATURES_t, ADCACAL1));	//Load calibration bytes from production row.
	ADCA.CMP = 0x0000;		//No compare used

	ADCA.CTRLA = ADC_ENABLE_bm;
	cpu_irq_restore(flags);

	tiny_adc_pid_setup();
	return;
}

#ifdef AIO_INTERFACE
//The tier changed (SET_INTERFACE): set the ADC up again for the scope mode
//it is in.  Modes 3 and 4 have no analog input, and before the first mode
//request the boot set-up stands.
void tiny_adc_tier_changed(void){
	switch(adc_scope_mode){
		case 0: case 1: case 2: case 5: case 6: case 7:
			tiny_adc_setup((unsigned char)adc_scope_mode);
			break;
	}
}
#endif

volatile unsigned int adc_scope_mode = 255;
volatile unsigned char adc_gain_pending = 0;
static volatile unsigned char adc_gain_ch0;
static volatile unsigned char adc_gain_ch2;
static volatile unsigned char adc_gain_next_code;
volatile unsigned char adc_switch_buffer;
volatile unsigned short adc_switch_block_start;
volatile unsigned char adc_gain_code = 0;
volatile unsigned char acq_tag[2] = {0, 0};
volatile unsigned char acq_switched_buffer = ACQ_NO_SWITCH;
volatile unsigned char acq_switch_n1 = ACQ_COUNTS_NONE;
volatile unsigned char acq_switch_n2 = ACQ_COUNTS_NONE;

//A mode request (0xa5) for the mode the board is already in: wIndex carries
//the gain bits for CH0 in its low byte and for CH2 in its high byte, as for a
//full mode set (tiny_adc_ch0setup, tiny_adc_ch1setup).  Runs in the USB
//interrupt.  The DMA interrupt that applies it is at a higher level, so the
//values are written before the pending flag.  In the repeating regimes the
//block-complete interrupt is off, so it is armed for the next wrap, after
//clearing the flag earlier wraps left set.
void tiny_adc_queue_gain(unsigned int gain_masks){
	adc_gain_ch0 = (gain_masks & 0x1c) | ADC_CH_INPUTMODE_DIFFWGAIN_gc;
	adc_gain_ch2 = ((gain_masks >> 8) & 0x1c) | ADC_CH_INPUTMODE_DIFFWGAIN_gc;
	adc_gain_next_code = (gain_masks >> 2) & 0x07;
	adc_gain_pending = 1;
	if(tiny_dma_acq_repeats()){
		DMA.INTFLAGS = DMA_CH2TRNIF_bm;
		DMA.CH2.CTRLB = DMA_CH_TRNINTLVL_HI_gc;
	}
}

void tiny_adc_gain_set_directly(unsigned int gain_masks){
	adc_gain_pending = 0;
	adc_gain_code = (gain_masks >> 2) & 0x07;
	acq_switch_n1 = ACQ_COUNTS_NONE;
	acq_switch_n2 = ACQ_COUNTS_NONE;
	acq_tag[0] = adc_gain_code;
	acq_tag[1] = adc_gain_code;
	acq_switched_buffer = ACQ_NO_SWITCH;
}

void tiny_adc_dma_rebuilt(void){
	irqflags_t flags = cpu_irq_save();
	if(adc_gain_pending){
		adc_gain_pending = 0;
		ADCA.CH0.CTRL = adc_gain_ch0;
		BUS_GAP();
		ADCA.CH2.CTRL = adc_gain_ch2;
		BUS_GAP();
		adc_gain_code = adc_gain_next_code;
	}
	acq_switch_n1 = ACQ_COUNTS_NONE;
	acq_switch_n2 = ACQ_COUNTS_NONE;
	acq_tag[0] = adc_gain_code;
	BUS_GAP();
	acq_tag[1] = adc_gain_code;
	acq_switched_buffer = ACQ_NO_SWITCH;
	cpu_irq_restore(flags);
}

//The gain write falls a fixed time after a conversion of channel 0 finishes,
//between the points where moving it changes which conversion is the first at
//the new gain.  Measured on the board, in cycles of these delays: modes 0, 1
//and 7 (a sample every 128 CPU cycles) change at about 72 and so at -56, mode
//6 (every 64) at about 10 and 74, and mode 2 at about 0 for CH1 and 57 for
//CH2.  Anything that holds the CPU up can only make the write later.  Mode
//6's is short of the middle of its window so that the counts, taken after
//the delay, come well before the next conversion.
//Tier 750 (the measurements above, firmware 0x0010):
#define ACQ_EDGE_TO_WRITE_CYCLES 8
#define ACQ_EDGE_TO_WRITE_CYCLES_MODE2 28
#define ACQ_EDGE_TO_WRITE_CYCLES_750K 28
//Tiers 1000 and 500, every mode: a sample every 96 (192 at tier 500) CPU
//cycles, 48 (96) in mode 6.  Tier 500 at 8 checked on the board (air,
//2026-12-04): 150 switches each in modes 0, 2, 6 and 7 over bulk and iso6,
//no sample at the wrong gain either side of a switch.  Tier 1000's 8 is
//PROVISIONAL: its streams still lose frames, so it has not been swept.
#ifndef ACQ_EDGE_TO_WRITE_CYCLES_T1000
#define ACQ_EDGE_TO_WRITE_CYCLES_T1000 8
#endif
#ifndef ACQ_EDGE_TO_WRITE_CYCLES_T500
#define ACQ_EDGE_TO_WRITE_CYCLES_T500 8
#endif

//How many times a switch gave up waiting for a conversion or for the DMA
//(read with the 0xab debug request, aio_dbg[8] and [9]).
volatile unsigned char acq_switch_waits_timed_out[2];

//Re-arm the block-complete interrupt for the next wrap in the repeating
//regimes, so a switch that could not be made now is made at the next buffer.
static void tiny_adc_switch_retry(void){
	if(tiny_dma_acq_repeats()){
		DMA.INTFLAGS = DMA_CH2TRNIF_bm;
		DMA.CH2.CTRLB = DMA_CH_TRNINTLVL_HI_gc;
	}
}

void tiny_adc_switch_body(void){
	unsigned short block = adc_switch_block_start, c1, c2, done, done2;
	unsigned char code, b = adc_switch_buffer;
	const unsigned char mode2 = (global_mode == 2);
	//Called from a high-level interrupt.  Interrupts are off from here to
	//the write, so nothing can move the write: a sample period at most
	//waiting for the conversion, then about 80 cycles, under 4 us in all.
	//The USART the logic analyser reads (mode 1) buffers two bytes, so its
	//DMA can wait that long.
	unsigned char guard;
	cpu_irq_disable();
	ADCA.CH0.INTFLAGS = ADC_CH_CHIF_bm;
	//Every wait here is bounded (256 tries, well over a sample period): a
	//conversion that never comes, or a DMA request that never clears, defers
	//the switch to the next buffer and is counted, rather than leaving the
	//board stuck with interrupts off.
	guard = 0;
	while(!(ADCA.CH0.INTFLAGS & ADC_CH_CHIF_bm)){
		if(!--guard){
			acq_switch_waits_timed_out[0]++;
			cpu_irq_enable();
			tiny_adc_switch_retry();
			return;
		}
	}
	if(acq_tier == ACQ_TIER_750){
		if(global_mode == 6) __builtin_avr_delay_cycles(ACQ_EDGE_TO_WRITE_CYCLES_750K);
		else if(mode2) __builtin_avr_delay_cycles(ACQ_EDGE_TO_WRITE_CYCLES_MODE2);
		else __builtin_avr_delay_cycles(ACQ_EDGE_TO_WRITE_CYCLES);
	}
	else if(acq_tier == ACQ_TIER_1000) __builtin_avr_delay_cycles(ACQ_EDGE_TO_WRITE_CYCLES_T1000);
	else __builtin_avr_delay_cycles(ACQ_EDGE_TO_WRITE_CYCLES_T500);
	//The counts as of this conversion, while the next is still well away.
	//Its transfers (both channels' in mode 2, on the same trigger) start as
	//the flag is set, but the generators' channels come first and the USB
	//module's memory reads can hold them up: wait until neither is pending,
	//then until two reads agree, so one under way (a two-byte burst in mode
	//7) has finished.  Taken straight after the conversion, before the
	//request showed as pending, they were one short once in 300 switches.
	do{
		guard = 0;
		while(DMA.STATUS & (DMA_CH2PEND_bm | DMA_CH3PEND_bm)){
			if(!--guard){
				acq_switch_waits_timed_out[1]++;
				cpu_irq_enable();
				tiny_adc_switch_retry();
				return;
			}
		}
		c1 = DMA.CH2.TRFCNT;
		c2 = DMA.CH3.TRFCNT;
		BUS_GAP();
		BUS_GAP();
		BUS_GAP();
		BUS_GAP();
	}while(c1 != DMA.CH2.TRFCNT || c2 != DMA.CH3.TRFCNT);
	done = (global_mode == 7) ? (block - c1) >> 1 : block - c1;  //two bytes a sample in mode 7
	done2 = mode2 ? block - c2 : 0;
	if(done > ACQ_SWITCH_MAX_N || done2 > ACQ_SWITCH_MAX_N){
		//Too far into the buffer to say in four bits: the next buffer tries
		//again (the repeating regimes re-arm the block-complete interrupt for
		//their next wrap).
		cpu_irq_enable();
		tiny_adc_switch_retry();
		return;
	}
	ADCA.CH0.CTRL = adc_gain_ch0;
	ADCA.CH2.CTRL = adc_gain_ch2;
	cpu_irq_enable();
	code = adc_gain_next_code;
	adc_gain_pending = 0;
	adc_gain_code = code;
	acq_switch_n1 = (unsigned char)done;
	acq_switch_n2 = (unsigned char)done2;
	acq_set_tag(b, code | ACQ_TAG_SWITCHED);
	acq_switched_buffer = b;
}

void tiny_adc_ch0setup(unsigned char gain_mask){
	ADCA.CH0.CTRL = 0x00; //Reset
	ADCA.CH0.CTRL = ADC_CH_START_bm | (gain_mask&0x1c) | ADC_CH_INPUTMODE_DIFFWGAIN_gc;
	#ifdef VERO
			ADCA.CH0.MUXCTRL = ADC_CH_MUXPOS_PIN0_gc | ((gain_mask&0x80) ? ADC_CH_MUXNEG_PIN6_gc :  ADC_CH_MUXNEG_PIN4_gc);
	#else
			ADCA.CH0.MUXCTRL = ((gain_mask&0x80) ? ADC_CH_MUXPOS_PIN2_gc :  ADC_CH_MUXPOS_PIN0_gc) | ((gain_mask&0x80) ? ADC_CH_MUXNEG_PIN6_gc :  ADC_CH_MUXNEG_PIN4_gc);
	#endif
	ADCA.CH0.INTCTRL = ADC_CH_INTLVL_OFF_gc;
	ADCA.CH0.SCAN = 0x00;  //Disable scanning
}

void tiny_adc_ch1setup(unsigned char gain_mask){
	ADCA.CH2.CTRL = 0x00; //Reset
	ADCA.CH2.CTRL = ADC_CH_START_bm | gain_mask | ADC_CH_INPUTMODE_DIFFWGAIN_gc;
	ADCA.CH2.MUXCTRL = ADC_CH_MUXPOS_PIN2_gc | ADC_CH_MUXNEG_PIN4_gc;
	ADCA.CH2.INTCTRL = ADC_CH_INTLVL_OFF_gc;
	ADCA.CH2.SCAN = 0x00;  //Disable scanning
}

void tiny_adc_pid_setup(void){
	ADCA.CH1.CTRL = 0x00; //Reset
	ADCA.CH1.CTRL = ADC_CH_START_bm | ADC_CH_GAIN_1X_gc | ADC_CH_INPUTMODE_DIFFWGAIN_gc;
	ADCA.CH1.MUXCTRL = ADC_CH_MUXPOS_PIN5_gc | 0b00000111;
	ADCA.CH1.INTCTRL = ADC_CH_INTLVL_OFF_gc;
	ADCA.CH1.SCAN = 0x00;  //Disable scanning
}


//FROM: http://www.avrfreaks.net/forum/xmega-production-signature-row
uint8_t ReadCalibrationByte(uint8_t index){
	uint8_t result;

	/* Load the NVM Command register to read the calibration row. */
	NVM_CMD = NVM_CMD_READ_CALIB_ROW_gc;
	result = pgm_read_byte(index);

	/* Clean up NVM Command register. */
	NVM_CMD = NVM_CMD_NO_OPERATION_gc;

	return( result );
}
