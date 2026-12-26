/*
 * tiny_calibration.c
 *
 * Created: 9/01/2017 4:20:59 PM
 *  Author: Esposch
 */ 

#include "tiny_calibration.h"
#include "globals.h"
#include "tiny_adc.h"

volatile unsigned char median_TRFCNT_delay = 255;
volatile unsigned char cali_value_positive_gradient;
volatile unsigned char cali_value_negative_gradient;

void tiny_calibration_init(){
		//Set up 48MHz DFLL for USB.
		OSC.DFLLCTRL = OSC_RC32MCREF_USBSOF_gc;
		DFLLRC32M.CALB = ReadCalibrationByte(offsetof(NVM_PROD_SIGNATURES_t, USBRCOSC)); //THIS is the val for 48MHz.  RCOSC32M is for a 32MHz calibration.  That makes a lot of sense now...
		DFLLRC32M.COMP2 = 0xBB;
		DFLLRC32M.COMP1= 0x80;  //0xBB80 = 48,000.
		DFLLRC32M.CTRL = 0x01; //Enable
		
		//Turn on the 48MHz clock and scale it down to 24MHz
		CCP = CCP_IOREG_gc;
		#if OVERCLOCK == 48
			CLK.PSCTRL = CLK_PSADIV_1_gc | CLK_PSBCDIV_1_1_gc;  //All peripheral clocks = CLKsys / 2.
		#else
			CLK.PSCTRL = CLK_PSADIV_2_gc | CLK_PSBCDIV_1_1_gc;  //All peripheral clocks = CLKsys / 2.
		#endif 
		//CLK.USBCTRL handled by udc
		OSC.CTRL = OSC_RC32MEN_bm | OSC_RC2MEN_bm;  //Enable 32MHz reference.  Keep 2MHz on.
		while(OSC.STATUS != (OSC_RC32MRDY_bm | OSC_RC2MRDY_bm)); //Wait for it to be ready before continuing
		
		//4 step process from ASF manual.  Puts a 48MHz clock on the PLL output
		OSC.CTRL |= OSC_RC2MEN_bm;  //1. Enable reference clock source.
		OSC.PLLCTRL = OSC_PLLSRC_RC2M_gc | 24; //2. Set the multiplication factor and select the clock reference for the PLL.
		while(!(OSC.STATUS & OSC_RC2MRDY_bm)); //3. Wait until the clock reference source is stable.
		OSC.CTRL |= OSC_PLLEN_bm; //4. Enable the PLL
		
		//Move CPU + Peripherals to 48MHz PLLL clock.
		while(!(OSC.STATUS & OSC_PLLRDY_bm));
		CCP = CCP_IOREG_gc;
		CLK.CTRL = CLK_SCLKSEL_PLL_gc;
		
		//DFLLRC2M.CALB -= 1;
		//DFLLRC2M.CALA -= 21;
		return;
}

void tiny_calibration_first_sof(){
		PR.PRPE &= 0b11111110;
		TC_CALI.PER = 23999;
		TC_CALI.CNT = 12000;
		#if OVERCLOCK == 48
			TC_CALI.CTRLA = TC_CLKSEL_DIV2_gc;
		#else
			TC_CALI.CTRLA = TC_CLKSEL_DIV1_gc;
		#endif 
		return;
}

unsigned char deadTime = 0;
volatile unsigned long outOfRange = 0;

//How many frames in a row the timer may read out of range at SOF before the
//clock counts as lost and its two settings are searched for again.  One such
//reading used to be enough (after a short warm-up).  But the SOF handler reads
//the timer when it gets to run, and when that is over 42us late (1000 counts),
//because another USB request is being handled, a clock that is right reads as
//lost; the next frame reads right again.  About one stream start in twelve on
//bulk did that.  The search then changed the clock's speed, and the
//acquisition, which runs off the clock, drifted back and forth against the
//USB frame, for hundreds of ms when one search led to the next.  Where it had
//drifted by about 80 of the frame's 375 samples, bulk frames were overwritten
//on the wire: their checksums failed and none was dropped.  A clock that
//really is off is steered back above meanwhile, by about 80 counts a frame.
#define OUT_OF_RANGE_FRAMES 30
volatile unsigned char out_of_range_left = OUT_OF_RANGE_FRAMES;
void tiny_calibration_maintain(){
	unsigned int cnt = TC_CALI.CNT;
	
	if(cnt > 12000){
		DFLLRC2M.CALA = cali_value_negative_gradient;
	}
	if(cnt < 12000){
		DFLLRC2M.CALA = cali_value_positive_gradient;
	}
	if((cnt >= 11000) && (cnt <= 13000)){
		out_of_range_left = OUT_OF_RANGE_FRAMES;
	}
	else if(out_of_range_left){
		out_of_range_left--;
	}
	else{
		//A last resort against runaway, if there's significant drift over time.
		calibration_values_found = 0x00;
		outOfRange++;
		uds.outOfRangeH = (outOfRange >> 8) & 0xff;
		uds.outOfRangeL = outOfRange & 0xff;
		out_of_range_left = OUT_OF_RANGE_FRAMES;
	}
	
	if((median_TRFCNT == 65535) && (global_mode != 255)){
		if(!median_TRFCNT_delay){  
			median_TRFCNT_delay--;  
		} else median_TRFCNT = DMA.CH2.TRFCNT;
	}
	return;
}

volatile unsigned int calTemp;
void tiny_calibration_safe_add(int rawValue){
	unsigned int addValue;
	unsigned char subtract;
	if(rawValue == 0){
		return;
	}
	if(rawValue > 0){
		addValue = (unsigned int) rawValue;
		subtract = 0;
	}
	if(rawValue < 0){
		rawValue = -rawValue;
		addValue = rawValue;
		subtract = 1;
	}
	calTemp = DFLLRC2M.CALB;
	calTemp = calTemp << 7;
	calTemp += DFLLRC2M.CALA;
	asm("nop");
	if(calTemp < addValue){
		calTemp=0;
		return;
	}
	if((calTemp + addValue) > 0x1fff){
		calTemp = 0x1fff;
		return;
	}
	if(subtract){
		calTemp -= addValue;
	}
	else{
		calTemp += addValue;
	}
	DFLLRC2M.CALA = calTemp & 0x7f;
	//DFLLRC2M.CALB = calTemp >> 7;	
	}

int tiny_distance_from_centre(unsigned int point){
	int midVal = point-12000;
	return midVal < 0 ? -midVal : midVal;
}

volatile unsigned char calibration_values_found = 0x00;
volatile unsigned int last_val = 12000;
volatile int gradient;
volatile unsigned int calChange;
#define NUM_INAROW 12
volatile unsigned char inarow = NUM_INAROW;

void tiny_calibration_find_values(){
	unsigned int cnt = TC_CALI.CNT;
	gradient = cnt - last_val;
	
	//Find the negative value first.
	if(calibration_values_found == 0x00){
		if((gradient < -50) && (gradient > -150)){
			if(inarow){
				inarow--;
				}else{
				cali_value_negative_gradient = DFLLRC2M.CALA;
				calibration_values_found = 0x01;
				inarow = NUM_INAROW;
			}
		}
		else{
			inarow = NUM_INAROW;
			calChange = gradient < -150 ? 1 : -1;
			calChange -= gradient / 48;
			tiny_calibration_safe_add(calChange);
		}
	}
	
	//Search for the positive gradient
	if(calibration_values_found == 0x01){
		if(gradient > 50){
			if(inarow){
				inarow--;
				} else{
				cali_value_positive_gradient = DFLLRC2M.CALA;
				calibration_values_found = 0x03;
			}
		}
		else tiny_calibration_safe_add((gradient > 150 ? -1 : 1));
	}
	last_val = cnt;
}

#define LAYER2_INTERVAL 64
#define MAXIMUM_DEVIATION 1
volatile unsigned int layer2_counter = LAYER2_INTERVAL;
void tiny_calibration_layer2(){
	//Run only once every LAYER2_INTERVAL milliseconds.
	if(layer2_counter){
		layer2_counter--;
		return;
	}
	layer2_counter = LAYER2_INTERVAL;
	
	//Return if a median TRFCNT hasn't been set yet.
	if(median_TRFCNT == 65535){
		return;
	}
	unsigned int TRFCNT_temp = DMA.CH2.TRFCNT;
	TRFCNT_temp = TRFCNT_temp % (global_mode > 5 ? PACKET_SIZE : HALFPACKET_SIZE);
	
	if((TRFCNT_temp > median_TRFCNT) &&  (magnitude_difference(TRFCNT_temp, median_TRFCNT) > MAXIMUM_DEVIATION)){
		TC_CALI.PERBUF = 24000;
		return;
	}
	if((TRFCNT_temp < median_TRFCNT) &&  (magnitude_difference(TRFCNT_temp, median_TRFCNT) > MAXIMUM_DEVIATION)){
		TC_CALI.PERBUF = 23999;
		return;
	}
}

unsigned int magnitude_difference(unsigned int a, unsigned int b){
	if(a==b) return 0;
	if(a>b)	return a - b;
	if(b>a)	return b - a;
}

//Starts the acquisition DMA at a phase of the calibration timer (24000
//counts a frame, SOF at 12000): `channels` says which of its channels to
//enable there, in which order (ACQ_START_*, tiny_calibration.h).
//
//The channels are enabled by the timer's compare interrupt, at the high
//level, so nothing below that level can delay the start or keep it from
//happening.  It used to be made from the main loop, which polled the timer
//until it read a count within 200 of the phase: a window 17 us long, once a
//frame, 512 us after SOF for the iso transports.  The loop only runs when no
//interrupt handler does, and handlers could cover that window on every frame.
//At tier 1000 on iso1 the SOF handler alone runs until about 450 us after SOF
//(two 1000-byte checksums), and USB transfer handlers queue behind it; on
//some enumerations the two together reached past the window.  The loop then
//never left its wait: the acquisition was never started, and the stream
//carried whatever was left in the buffers, checksums and all, until it was
//stopped (the same two frames over and over).  Measured on the board with the
//SOF handler made 140 us longer: a 3 s stream, and the loop waited 3282
//frames.  With the handler 200 us longer iso6 at tier 1000 did the same, and
//with 220 us iso1 at tier 750.
//
//The timer only runs once a stream has been selected (the first SOF after a
//SET_INTERFACE starts it), so a mode requested before that is built then.
volatile unsigned char acq_start_channels = 0;

void tiny_calibration_start_at_phase(unsigned int phase, unsigned char channels){
	irqflags_t flags = cpu_irq_save();
	acq_start_channels = channels;
	TC_CALI.CCA = phase;
	TC_CALI.INTFLAGS = TC0_CCAIF_bm;
	TC_CALI.INTCTRLB = TC_CCAINTLVL_HI_gc;
	cpu_irq_restore(flags);
	while(acq_start_channels);
}

ISR(TCE0_CCA_vect){
	unsigned char channels = acq_start_channels;
	TC_CALI.INTCTRLB = 0x00;
	if(channels & ACQ_START_CH3_FIRST) DMA.CH3.CTRLA |= DMA_CH_ENABLE_bm;
	if(channels & ACQ_START_CH2) DMA.CH2.CTRLA |= DMA_CH_ENABLE_bm;
	if(channels & ACQ_START_CH3) DMA.CH3.CTRLA |= DMA_CH_ENABLE_bm;
	if(channels & ACQ_START_CH0) DMA.CH0.CTRLA |= DMA_CH_ENABLE_bm;
	acq_start_channels = 0;
}
