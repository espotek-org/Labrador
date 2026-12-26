/*
 * tiny_timercounter.c
 *
 * Created: 2/07/2015 10:50:11 AM
 *  Author: Esposch
 */ 

#include "tiny_timer.h"
#include "tiny_adc.h"
#include "globals.h"

#define PSU_PER 2048	
#define jump 6

void tiny_timer_setup(void){
	//Turn everything on!
		PR.PRPC &= 0b11111100; //Enable TCC0, TCC1
		PR.PRPD &= 0b11111100; //Enable TCD0, TCD1
		PR.PRGEN &= 0b11111101; //Enable EVSYS
	
	//Set up EVSYS
		EVSYS.CH2MUX = TCDAC_OVF;
		EVSYS.CH2CTRL = 0x00; //No filtering or Quadrature stuff
		
		EVSYS.CH1MUX = TCDAC_AUX_OVF;
		EVSYS.CH1CTRL = 0x00; //No filtering or Quadrature stuff
			
	//Waveform (50Hz sin wave)
		TC_DAC.CTRLA = 0x04; //Some clk setting - not 100% sure since it was SW generated
		TC_DAC.CTRLB = TC_WGMODE_SINGLESLOPE_gc;  //No enable is set
		TC_DAC.CTRLE = TC_BYTEM_NORMAL_gc;
		TC_DAC.PER = 469;
		TC_DAC.INTCTRLA = 0x00;
	//Aux channel (blank 50Hz)
		TC_AUXDAC.CTRLA = 0x04; //Some clk setting - not 100% sure since it was SW generated
		TC_AUXDAC.CTRLB = TC_WGMODE_SINGLESLOPE_gc;  //No enable is set
		TC_AUXDAC.CTRLE = TC_BYTEM_NORMAL_gc;
		TC_AUXDAC.PER = 469;
		TC_AUXDAC.INTCTRLA = 0x00;
	
	//PSU 
		PORTD.DIR |= 0b00010000;
		TC_PSU.CTRLB = 0x10 | TC_WGMODE_SINGLESLOPE_gc;  //CCAEN is set
		TC_PSU.CTRLE = TC_BYTEM_NORMAL_gc;
		TC_PSU.INTCTRLA = TC_OVFINTLVL_MED_gc;
		TC_PSU.PER = PSU_PER;  // Max value of CNT
		TC_PSU.CCA = 0; //Initial Duty cycle of 0%
		TC_PSU.CTRLA = TC_CLKSEL_DIV1_gc;
	/*	
	//PSU "PID"loop
		TCC1.CTRLB = 0x00 | TC_WGMODE_SINGLESLOPE_gc;
		TCC1.INTCTRLA = TC_OVFINTLVL_LO_gc;
		TCC1.CTRLE = TC_BYTEM_NORMAL_gc;
		TCC1.PER = 1800;  // Max value of CNT
		TCC1.CTRLA = TC_CLKSEL_DIV1_gc;
		*/
}

//The power supply's regulating loop.
//
//More duty gives more output only up to a point, about 65% on the board this was
//measured on.  Past it the output falls, to nothing at the limit, and the coil
//draws all the current it can.  A loop that always answers "too low" with more
//duty is then stuck there: that emptied the supply, and could knock the board
//off USB, at 12 V with both generators loaded.  So:
//- above PSU_FAST_TO the duty climbs one step a cycle.  The output takes several
//  ms to follow, and the old six steps a cycle went past the point before the
//  output had shown it was close enough.
//- when more duty has brought the output down, the point is behind: go back to
//  just under the duty that gave the most, stay there PSU_HOLD_CYCLES, and try
//  again.  Where the point is depends on the board's parts, so it is found each
//  time, not assumed.  Reaching the limit counts as past it.
//
//The state is in the general purpose I/O registers, which nothing else uses, are
//0 after a reset, and take no RAM: there is almost none left for the stack.
#define PSU_BEST        GPIO_GPIO0 //most output seen in this climb, half ADC counts; 0 = none yet
#define PSU_BEST_DUTY   (*(volatile unsigned short *) &GPIO_GPIO2) //the duty that gave it
#define PSU_HOLD        (*(volatile unsigned short *) &GPIO_GPIO4) //cycles left to stay
#define PSU_FILTERED    (*(volatile unsigned short *) &GPIO_GPIO6) //reading * 32, averaged over about 32 cycles
#define PSU_FAST_TO     900 //below about 1000 the board measured on stays at its 4.5 V minimum
#define PSU_FALL        6   //half counts: 0.4 V
#define PSU_CLIMB       40  //duty steps climbed before a fall is the converter's doing
#define PSU_BACK        60  //duty steps under the best one
#define PSU_HOLD_CYCLES 512 //22 ms
//Called from the TC_PSU_OVF interrupt, whose entry and exit are in usb_isr.s:
//the compiler's own popped 14 registers in a row, 23,000 times a second, which
//cost SG2 a sample or two a second over bulk.
void tiny_psu_loop(void){
	char tempvar;
	char err;
	unsigned short duty = TC_PSU.CCA;
	unsigned short filtered;
	unsigned char output;
	TC_PSU.INTFLAGS = 0xff;
	tempvar = tiny_adc_psu_reading();
	if (tempvar < 0) tempvar = 0;

	err = (char) (PSU_target - tempvar);
	if (err <= 1){
		PSU_BEST = 0;
		PSU_HOLD = 0;
		PSU_FILTERED = (unsigned short) tempvar << 5;
		if ((err < -1) & (duty > jump)){
			TC_PSU.CCABUF = duty - ((err < -8) ? jump : 1);
		}
		return;
	}

	filtered = PSU_FILTERED;
	filtered += tempvar - (filtered >> 5);
	PSU_FILTERED = filtered;
	if (PSU_HOLD){
		PSU_HOLD--;
		return;
	}
	output = filtered >> 4;
	if ((PSU_BEST == 0) | (output > PSU_BEST)){
		PSU_BEST = output;
		PSU_BEST_DUTY = duty;
	}
	if (((output + PSU_FALL < PSU_BEST) & (duty > PSU_BEST_DUTY + PSU_CLIMB)) | (duty >= PSU_PER - jump)){
		TC_PSU.CCABUF = (PSU_BEST_DUTY > PSU_BACK) ? PSU_BEST_DUTY - PSU_BACK : 0;
		PSU_HOLD = PSU_HOLD_CYCLES;
		PSU_BEST = 0;
	}
	else{
		TC_PSU.CCABUF = duty + (((err > 8) & (duty < PSU_FAST_TO)) ? jump : 1);
	}
}
