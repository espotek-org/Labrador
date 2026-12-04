/*
 * tiny_dma.c
 *
 * Created: 25/06/2015 9:00:42 AM
 *  Author: Esposch
 */ 

#include "tiny_dma.h"
#include "tiny_adc.h"
#include "tiny_uart.h"
#include "tiny_calibration.h"
#include "globals.h"
#include "util/delay.h"

#if defined(AIO_INTERFACE)
	//The DMA regime follows the transport the host selected at runtime:
	//iso6 streams from continuously-repeating full-packet blocks (classic
	//variant 01); iso1 and bulk use single-shot half-packet blocks re-armed
	//from the DMA interrupt (classic variant 02).
	#define DMA_STANDARD_INTERRUPT ((active_transport == TRANSPORT_ISO6) ? 0x00 : 0x03)
	#define DMA_STANDARD_CTRLA ((active_transport == TRANSPORT_ISO6) ? \
		(DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm) : \
		(DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm))
	#define DMA_STANDARD_TRANSFER_LENGTH ((active_transport == TRANSPORT_ISO6) ? PACKET_SIZE : HALFPACKET_SIZE)
	//Acquisition block phase (modes 0-4).  TC_CALI counts 24000/frame with
	//SOF at 12000.  The classic start phase (CNT=500 = SOF+521us) puts each
	//500-sample block boundary - and the DMA re-arm that begins overwriting
	//the OTHER buffer half - at ~SOF+533us.  An iso transaction has drained
	//by then, but bulk transactions trickle out across the whole frame, and
	//the second channel's region (payload bytes 500 and up) can still be on
	//the wire at ~500us (with 375-sample frames this race was lost on ~20%
	//of frames, measured in mode 2 under signal-gen load).  For bulk, start
	//the DMA at CNT=7200 (=SOF-200us) so the block boundary lands at
	//~SOF+800us, and the re-arm interrupt stays 200us clear of the SOF
	//handler.  The median TRFCNT is where the block stands at SOF, in bytes of
	//the tier's half frame: 467us in (200 of 375 at tier 750) and 200us in
	//(300 of 375).
	#define AIO_DMA_START_PHASE   ((active_transport == TRANSPORT_BULK) ? 7200 : 500)
	#define AIO_DMA_MEDIAN_TRFCNT ((active_transport == TRANSPORT_BULK) ? (unsigned short)(HALFPACKET_SIZE * 4UL / 5) : (unsigned short)(HALFPACKET_SIZE * 8UL / 15))
#elif !defined(SINGLE_ENDPOINT_INTERFACE)
	#define DMA_STANDARD_INTERRUPT (0x00)
	#define DMA_STANDARD_CTRLA (DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm)
	#define DMA_STANDARD_TRANSFER_LENGTH (PACKET_SIZE)
	#define AIO_DMA_START_PHASE   500
	#define AIO_DMA_MEDIAN_TRFCNT 200
#else
	#define DMA_STANDARD_INTERRUPT (0x03)
	#define DMA_STANDARD_CTRLA (DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm)
	#define DMA_STANDARD_TRANSFER_LENGTH (HALFPACKET_SIZE)
	#define AIO_DMA_START_PHASE   500
	#define AIO_DMA_MEDIAN_TRFCNT 200
#endif

void tiny_dma_setup(void){
	//Turn on DMA
	PR.PRGEN &=0b111111110; //Turn on DMA clk
	#if defined(AIO_INTERFACE)
		//Fixed priority, CH0 first.  The signal generators' channels are
		//CH0/CH1 in every mode and acquisition (ADC, or the logic analyser's
		//UART/SPI data) is CH2/CH3.  A generator channel moves one sample
		//per timer tick and holds only one pending trigger, so any wait for
		//the bus that outlasts a tick drops a sample and the waveform runs
		//slow; an acquisition channel has a whole frame's buffer behind it.
		//Measured on firmware 0x000F with SG1 and SG2 at 1 MSa/s, generators
		//first took the last few dropped generator samples on bulk to none,
		//with the ADC dropping none and the frame checksums unchanged.
		//Round-robin is not an option: it let the generators delay the ADC
		//re-arm cadence enough to slip the double-buffer phase (bulk
		//checksum pass rate fell from ~99.9% to ~67% with them running).
		DMA.CTRL = DMA_ENABLE_bm | DMA_PRIMODE_CH0123_gc;
	#elif !defined(SINGLE_ENDPOINT_INTERFACE)
		DMA.CTRL = DMA_ENABLE_bm | DMA_PRIMODE_CH0123_gc;
	#else
		DMA.CTRL = DMA_ENABLE_bm | DMA_PRIMODE_RR0123_gc;
		#warning "Round Robin on DMA"
	#endif

}

#ifdef AIO_INTERFACE
void tiny_dma_apply_transport(void){
	//Match the DMA priority scheme to the transport and rebuild the current
	//acquisition mode so block lengths and interrupts fit the new regime.
	DMA.CTRL = DMA_ENABLE_bm | DMA_PRIMODE_CH0123_gc;
	//A mode request the main loop has not built yet stands: re-posting
	//global_mode here replaced it with the mode it was replacing (mode 2
	//requested, then the stream started, left the DMA in mode 0 with the
	//ADC set up for mode 2, and CH2 streaming zeros).
	if(modeChanged){
		return;
	}
	if(global_mode < 8){
		tiny_dma_delayed_set(global_mode);
	}
}
#endif
//Stops one DMA channel and puts it back in its reset state.
//Writing CTRLA to zero does not stop a channel that is in the middle of a
//burst: it stops when the burst ends, and until then RESET is ignored (it
//can only be set on a disabled channel).  A channel that came through its
//"reset" that way kept its settings and its transfer-complete flag.  After
//iso6, which runs the ADC channels without their interrupt, that flag is
//always set, so the next write that enabled the interrupt ran the handler
//in the middle of tiny_dma_set_mode_X, and the handler enabled the channel
//before its set-up was finished: the second ADC channel then ran a third of
//a frame ahead of the first and copied the wrong byte until the next mode
//set.  Interrupts are off for these few cycles so the handler cannot re-arm
//the channel in between.  The wait is bounded; a burst is one byte.
static void tiny_dma_stop_channel(DMA_CH_t *ch){
	unsigned char i;
	irqflags_t flags = cpu_irq_save();
	ch->CTRLA = 0x00;
	for(i = 0; (ch->CTRLA & DMA_CH_ENABLE_bm) && (i < 200); i++);
	ch->CTRLA = DMA_CH_RESET_bm;
	cpu_irq_restore(flags);
}

void tiny_dma_flush(void){
	tiny_dma_stop_channel(&DMA.CH2);
	tiny_dma_stop_channel(&DMA.CH3);
	tiny_dma_stop_channel(&DMA.CH0);
	tiny_dma_stop_channel(&DMA.CH1);
	//A channel's reset leaves its block-complete and error flags set in
	//DMA.INTFLAGS.  tiny_dma_set_mode_X then enabled the channel's interrupt
	//with a flag still set, the handler ran at once and re-armed the channel
	//before the synchronised start, and CH2's ADC channel ran ahead of CH1's
	//for the rest of the session: by 210 samples (0.56 ms) on bulk in mode 2
	//in the first session after a boot, on 0x000E and 0x000F alike.  All four
	//channels are stopped here, so no new flag can be set until they restart.
	DMA.INTFLAGS = 0xFF;

	b1_state = 0;
	b2_state = 0;
	usb_state = 0;
	
	dma_ch0_ran = 0;
	dma_ch1_ran = 0;
}
void tiny_dma_delayed_set(unsigned char mode){
	futureMode = mode;
	modeChanged = 1;	
}
void tiny_dma_set_mode_0(void){
	
	global_mode = 0;
	
	tiny_dma_flush();
	
	// TX UART waveform
	if(!repeat_forever)
	{
		DMA.CH0.REPCNT = 1; //Do not repeat
		DMA.CH0.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm;
	}
	// Remaining waveforms
	else
	{
		DMA.CH0.REPCNT = 0; //Repeat forever!
		DMA.CH0.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm;
	}
	DMA.CH0.CTRLB = 0x00; //No interrupt for DacBuf!!
	DMA.CH0.ADDRCTRL = DMA_CH_DESTRELOAD_BURST_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_SRCRELOAD_BLOCK_gc | DMA_CH_SRCDIR_INC_gc;   //Dest reloads after each burst, with byte incrementing.  Src reloads at end of block, also incrementing address.
	DMA.CH0.TRIGSRC = DMA_CH_TRIGSRC_EVSYS_CH1_gc;	//Triggered from TCC0 when it hits PER
	DMA.CH0.TRFCNT = auxDacBufLen;

	DMA.CH0.SRCADDR0 = (( (uint16_t) &dacBuf_CH2[0]) >> 0) & 0xFF; //Source address is dacbuf
	DMA.CH0.SRCADDR1 = (( (uint16_t) &dacBuf_CH2[0]) >> 8) & 0xFF;
	DMA.CH0.SRCADDR2 = 0x00;
	
	DMA.CH0.DESTADDR0 = (( (uint16_t) &DACB.CH1DATAH) >> 0) & 0xFF;  //Dest address is high byte of DAC register
	DMA.CH0.DESTADDR1 = (( (uint16_t) &DACB.CH1DATAH) >> 8) & 0xFF;
	DMA.CH0.DESTADDR2 = 0x00;
	
	//Must enable last for REPCNT won't work!
	DMA.CH0.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
		
	DMA.CH1.REPCNT = 0; //Repeat forever!
	DMA.CH1.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm;
	DMA.CH1.CTRLB = 0x00; //Hi interrupt on block complete
	DMA.CH1.ADDRCTRL = DMA_CH_DESTRELOAD_BURST_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_SRCRELOAD_BLOCK_gc | DMA_CH_SRCDIR_INC_gc;   //Dest reloads after each burst, with byte incrementing.  Src reloads at end of block, also incrementing address.
	DMA.CH1.TRIGSRC = DMA_CH_TRIGSRC_EVSYS_CH2_gc;	//Triggered from TCC0 when it hits PER
	DMA.CH1.TRFCNT = dacBuf_len;

	DMA.CH1.SRCADDR0 = (( (uint16_t) &dacBuf_CH1[0]) >> 0) & 0xFF; //Source address is dacbuf
	DMA.CH1.SRCADDR1 = (( (uint16_t) &dacBuf_CH1[0]) >> 8) & 0xFF;
	DMA.CH1.SRCADDR2 = 0x00;
	
	DMA.CH1.DESTADDR0 = (( (uint16_t) &DACB.CH0DATAH) >> 0) & 0xFF;  //Dest address is high byte of DAC register
	DMA.CH1.DESTADDR1 = (( (uint16_t) &DACB.CH0DATAH) >> 8) & 0xFF;
	DMA.CH1.DESTADDR2 = 0x00;
	
	//Must enable last for REPCNT won't work!
	DMA.CH1.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!	
	
	DMA.CH2.CTRLA = 0x00;
	DMA.CH2.CTRLA = DMA_CH_RESET_bm;
		
	DMA.CH2.CTRLA = DMA_STANDARD_CTRLA;
	DMA.CH2.CTRLB = DMA_STANDARD_INTERRUPT;
	DMA.CH2.ADDRCTRL = DMA_CH_SRCRELOAD_BURST_gc | DMA_CH_SRCDIR_INC_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_DESTRELOAD_BLOCK_gc;   //Source reloads after each burst, with byte incrementing.  Dest does not reload, but does increment address.
	DMA.CH2.TRIGSRC = DMA_CH_TRIGSRC_ADCA_CH0_gc;	//Triggered from ADCA channel 0
	DMA.CH2.TRFCNT = DMA_STANDARD_TRANSFER_LENGTH;
		
	DMA.CH2.SRCADDR0 = (( (uint16_t) &ADCA.CH0.RESL) >> 0) & 0xFF; //Source address is ADC
	DMA.CH2.SRCADDR1 = (( (uint16_t) &ADCA.CH0.RESL) >> 8) & 0xFF;
	DMA.CH2.SRCADDR2 = 0x00;
		
	DMA.CH2.DESTADDR0 = (( (uint16_t) &isoBuf[0]) >> 0) & 0xFF;  //Dest address is isoBuf
	DMA.CH2.DESTADDR1 = (( (uint16_t) &isoBuf[0]) >> 8) & 0xFF;
	DMA.CH2.DESTADDR2 = 0x00;
		
	tiny_calibration_synchronise_phase(AIO_DMA_START_PHASE, 200);
	median_TRFCNT = AIO_DMA_MEDIAN_TRFCNT;
	median_TRFCNT_delay = 1; //Wait a few frames before actually setting median_TRFCNT, in case a SOF interrupt was queued during tiny_dma_set_mode_xxx.
	DMA.CH2.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
	
}

void tiny_dma_loop_mode_0(void){
	return;
}

void tiny_dma_set_mode_1(void){
	global_mode = 1;
	
	tiny_dma_flush();
	
	//AUX channel (to keep it tx, therefore always rx)
	DMA.CH0.CTRLA = 0x00;
	DMA.CH0.CTRLA = DMA_CH_RESET_bm;
		
	DMA.CH0.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm; //Do not repeat!
	DMA.CH0.CTRLB = 0x00;  //No int
	DMA.CH0.ADDRCTRL = DMA_CH_SRCDIR_FIXED_gc | DMA_CH_DESTDIR_FIXED_gc;   //Source and address fixed.
	DMA.CH0.TRIGSRC = DMA_CH_TRIGSRC_USARTC0_RXC_gc;
	DMA.CH0.TRFCNT = 0;
	DMA.CH0.REPCNT = 0;
		
	DMA.CH0.SRCADDR0 = (( (uint16_t) &dummy) >> 0) & 0xFF;
	DMA.CH0.SRCADDR1 = (( (uint16_t) &dummy) >> 8) & 0xFF;
	DMA.CH0.SRCADDR2 = 0x00;
		
	DMA.CH0.DESTADDR0 = (( (uint16_t) &USARTC0.DATA) >> 0) & 0xFF;
	DMA.CH0.DESTADDR1 = (( (uint16_t) &USARTC0.DATA) >> 8) & 0xFF;
	DMA.CH0.DESTADDR2 = 0x00;
		
	//Must enable last for REPCNT won't work!
	DMA.CH0.CTRLA |= DMA_CH_REPEAT_bm | DMA_CH_ENABLE_bm;  //Enable!

	USARTC0.DATA = 0x55;
	USARTC0.DATA = 0x55;

	// TX UART waveform
	if(!repeat_forever)
	{
		DMA.CH1.REPCNT = 1; //Do not repeat
		DMA.CH1.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm;
	}
	// Remaining waveforms
	else
	{
		DMA.CH1.REPCNT = 0; //Repeat forever!
		DMA.CH1.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm;
	}
	DMA.CH1.CTRLB = 0x00; //No interrupt for DacBuf!!
	DMA.CH1.ADDRCTRL = DMA_CH_DESTRELOAD_BURST_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_SRCRELOAD_BLOCK_gc | DMA_CH_SRCDIR_INC_gc;   //Dest reloads after each burst, with byte incrementing.  Src reloads at end of block, also incrementing address.
	DMA.CH1.TRIGSRC = DMA_CH_TRIGSRC_EVSYS_CH1_gc;	//Triggered from TCC0 when it hits PER
	DMA.CH1.TRFCNT = auxDacBufLen;

	DMA.CH1.SRCADDR0 = (( (uint16_t) &dacBuf_CH2[0]) >> 0) & 0xFF; //Source address is dacbuf
	DMA.CH1.SRCADDR1 = (( (uint16_t) &dacBuf_CH2[0]) >> 8) & 0xFF;
	DMA.CH1.SRCADDR2 = 0x00;
	
	DMA.CH1.DESTADDR0 = (( (uint16_t) &DACB.CH1DATAH) >> 0) & 0xFF;  //Dest address is high byte of DAC register
	DMA.CH1.DESTADDR1 = (( (uint16_t) &DACB.CH1DATAH) >> 8) & 0xFF;
	DMA.CH1.DESTADDR2 = 0x00;
	
	//Must enable last for REPCNT won't work!
	DMA.CH1.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
	
	DMA.CH3.CTRLA = DMA_STANDARD_CTRLA;
	DMA.CH3.CTRLB = DMA_STANDARD_INTERRUPT;
	DMA.CH3.ADDRCTRL = DMA_CH_SRCRELOAD_BURST_gc | DMA_CH_SRCDIR_INC_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_DESTRELOAD_BLOCK_gc;   //Source reloads after each burst, with byte incrementing.  Dest does not reload, but does increment address.
	DMA.CH3.TRIGSRC = DMA_CH_TRIGSRC_USARTC0_RXC_gc;
	DMA.CH3.TRFCNT = DMA_STANDARD_TRANSFER_LENGTH;
		
	DMA.CH3.SRCADDR0 = (( (uint16_t) &USARTC0.DATA) >> 0) & 0xFF;
	DMA.CH3.SRCADDR1 = (( (uint16_t) &USARTC0.DATA) >> 8) & 0xFF;
	DMA.CH3.SRCADDR2 = 0x00;
		
	DMA.CH3.DESTADDR0 = (( (uint16_t) &isoBuf[PACKET_SIZE]) >> 0) & 0xFF;  //Dest address is isoBuf
	DMA.CH3.DESTADDR1 = (( (uint16_t) &isoBuf[PACKET_SIZE]) >> 8) & 0xFF;
	DMA.CH3.DESTADDR2 = 0x00;
	
	DMA.CH2.CTRLA = DMA_STANDARD_CTRLA;
	DMA.CH2.CTRLB = DMA_STANDARD_INTERRUPT;
	DMA.CH2.ADDRCTRL = DMA_CH_SRCRELOAD_BURST_gc | DMA_CH_SRCDIR_INC_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_DESTRELOAD_BLOCK_gc;   //Source reloads after each burst, with byte incrementing.  Dest does not reload, but does increment address.
	DMA.CH2.TRIGSRC = DMA_CH_TRIGSRC_ADCA_CH0_gc;	//Triggered from ADCA channel 0
	DMA.CH2.TRFCNT = DMA_STANDARD_TRANSFER_LENGTH;
	
	DMA.CH2.SRCADDR0 = (( (uint16_t) &ADCA.CH0.RESL) >> 0) & 0xFF; //Source address is ADC
	DMA.CH2.SRCADDR1 = (( (uint16_t) &ADCA.CH0.RESL) >> 8) & 0xFF;
	DMA.CH2.SRCADDR2 = 0x00;
	
	DMA.CH2.DESTADDR0 = (( (uint16_t) &isoBuf[0]) >> 0) & 0xFF;  //Dest address is isoBuf
	DMA.CH2.DESTADDR1 = (( (uint16_t) &isoBuf[0]) >> 8) & 0xFF;
	DMA.CH2.DESTADDR2 = 0x00;
	
	tiny_calibration_synchronise_phase(AIO_DMA_START_PHASE, 200);
	median_TRFCNT = AIO_DMA_MEDIAN_TRFCNT;
	median_TRFCNT_delay = 1; //Wait a few frames before actually setting median_TRFCNT, in case a SOF interrupt was queued during tiny_dma_set_mode_xxx.
	DMA.CH3.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
	DMA.CH2.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!	
}

void tiny_dma_loop_mode_1(void){
	return;
}

void tiny_dma_set_mode_2(void){
	
	global_mode = 2;
	
	tiny_dma_flush();
	
	// TX UART waveform
	if(!repeat_forever)
	{
		DMA.CH0.REPCNT = 1; //Do not repeat
		DMA.CH0.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm;
	}
	// Remaining waveforms
	else
	{
		DMA.CH0.REPCNT = 0; //Repeat forever!
		DMA.CH0.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm;
	}
	DMA.CH0.CTRLB = 0x00; //No interrupt for DacBuf!!
	DMA.CH0.ADDRCTRL = DMA_CH_DESTRELOAD_BURST_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_SRCRELOAD_BLOCK_gc | DMA_CH_SRCDIR_INC_gc;   //Dest reloads after each burst, with byte incrementing.  Src reloads at end of block, also incrementing address.
	DMA.CH0.TRIGSRC = DMA_CH_TRIGSRC_EVSYS_CH1_gc;	//Triggered from TCC0 when it hits PER
	DMA.CH0.TRFCNT = auxDacBufLen;

	DMA.CH0.SRCADDR0 = (( (uint16_t) &dacBuf_CH2[0]) >> 0) & 0xFF; //Source address is dacbuf
	DMA.CH0.SRCADDR1 = (( (uint16_t) &dacBuf_CH2[0]) >> 8) & 0xFF;
	DMA.CH0.SRCADDR2 = 0x00;
	
	DMA.CH0.DESTADDR0 = (( (uint16_t) &DACB.CH1DATAH) >> 0) & 0xFF;  //Dest address is high byte of DAC register
	DMA.CH0.DESTADDR1 = (( (uint16_t) &DACB.CH1DATAH) >> 8) & 0xFF;
	DMA.CH0.DESTADDR2 = 0x00;
	
	//Must enable last for REPCNT won't work!
	DMA.CH0.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
	
	DMA.CH1.REPCNT = 0; //Repeat forever!
	DMA.CH1.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm;
	DMA.CH1.CTRLB = 0x00; //Hi interrupt on block complete
	DMA.CH1.ADDRCTRL = DMA_CH_DESTRELOAD_BURST_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_SRCRELOAD_BLOCK_gc | DMA_CH_SRCDIR_INC_gc;   //Dest reloads after each burst, with byte incrementing.  Src reloads at end of block, also incrementing address.
	DMA.CH1.TRIGSRC = DMA_CH_TRIGSRC_EVSYS_CH2_gc;	//Triggered from TCC0 when it hits PER
	DMA.CH1.TRFCNT = dacBuf_len;

	DMA.CH1.SRCADDR0 = (( (uint16_t) &dacBuf_CH1[0]) >> 0) & 0xFF; //Source address is dacbuf
	DMA.CH1.SRCADDR1 = (( (uint16_t) &dacBuf_CH1[0]) >> 8) & 0xFF;
	DMA.CH1.SRCADDR2 = 0x00;
	
	DMA.CH1.DESTADDR0 = (( (uint16_t) &DACB.CH0DATAH) >> 0) & 0xFF;  //Dest address is high byte of DAC register
	DMA.CH1.DESTADDR1 = (( (uint16_t) &DACB.CH0DATAH) >> 8) & 0xFF;
	DMA.CH1.DESTADDR2 = 0x00;
	
	//Must enable last for REPCNT won't work!
	DMA.CH1.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
	
	DMA.CH2.CTRLA = 0x00;
	DMA.CH2.CTRLA = DMA_CH_RESET_bm;
	
	DMA.CH2.CTRLA = DMA_STANDARD_CTRLA;
	DMA.CH2.CTRLB = DMA_STANDARD_INTERRUPT;
	DMA.CH2.ADDRCTRL = DMA_CH_SRCRELOAD_BURST_gc | DMA_CH_SRCDIR_INC_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_DESTRELOAD_BLOCK_gc;   //Source reloads after each burst, with byte incrementing.  Dest does not reload, but does increment address.
	DMA.CH2.TRIGSRC = DMA_CH_TRIGSRC_ADCA_CH0_gc;	//Triggered from ADCA channel 0
	DMA.CH2.TRFCNT = DMA_STANDARD_TRANSFER_LENGTH;
	
	DMA.CH2.SRCADDR0 = (( (uint16_t) &ADCA.CH0.RESL) >> 0) & 0xFF; //Source address is ADC
	DMA.CH2.SRCADDR1 = (( (uint16_t) &ADCA.CH0.RESL) >> 8) & 0xFF;
	DMA.CH2.SRCADDR2 = 0x00;
	
	DMA.CH2.DESTADDR0 = (( (uint16_t) &isoBuf[0]) >> 0) & 0xFF;  //Dest address is isoBuf
	DMA.CH2.DESTADDR1 = (( (uint16_t) &isoBuf[0]) >> 8) & 0xFF;
	DMA.CH2.DESTADDR2 = 0x00;
	
				
	DMA.CH3.CTRLA = DMA_STANDARD_CTRLA;
	DMA.CH3.CTRLB = DMA_STANDARD_INTERRUPT;
	DMA.CH3.ADDRCTRL = DMA_CH_SRCRELOAD_BURST_gc | DMA_CH_SRCDIR_INC_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_DESTRELOAD_BLOCK_gc;   //Source reloads after each burst, with byte incrementing.  Dest does not reload, but does increment address.
	DMA.CH3.TRIGSRC = DMA_CH_TRIGSRC_ADCA_CH0_gc;	//Triggered from ADCA channel 0
	DMA.CH3.TRFCNT = DMA_STANDARD_TRANSFER_LENGTH;
				
	DMA.CH3.SRCADDR0 = (( (uint16_t) &ADCA.CH2.RESL) >> 0) & 0xFF; //Source address is ADC
	DMA.CH3.SRCADDR1 = (( (uint16_t) &ADCA.CH2.RESL) >> 8) & 0xFF;
	DMA.CH3.SRCADDR2 = 0x00;
				
	DMA.CH3.DESTADDR0 = (( (uint16_t) &isoBuf[PACKET_SIZE]) >> 0) & 0xFF;  //Dest address is isoBuf
	DMA.CH3.DESTADDR1 = (( (uint16_t) &isoBuf[PACKET_SIZE]) >> 8) & 0xFF;
	DMA.CH3.DESTADDR2 = 0x00;
				
	//Must enable last for REPCNT won't work!

	tiny_calibration_synchronise_phase(AIO_DMA_START_PHASE, 200);
	median_TRFCNT = AIO_DMA_MEDIAN_TRFCNT;
	median_TRFCNT_delay = 1; //Wait a few frames before actually setting median_TRFCNT, in case a SOF interrupt was queued during tiny_dma_set_mode_xxx.
	DMA.CH2.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
	DMA.CH3.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
	
}

void tiny_dma_loop_mode_2(void){
	return;
}



void tiny_dma_set_mode_3(void){
	global_mode = 3;
	tiny_dma_flush();	

	// TX UART waveform
	if(!repeat_forever)
	{
		DMA.CH1.REPCNT = 1; //Do not repeat
		DMA.CH1.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm;
	}
	// Remaining waveforms
	else
	{
		DMA.CH1.REPCNT = 0; //Repeat forever!
		DMA.CH1.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm;
	}
	DMA.CH1.CTRLB = 0x00; //No interrupt for DacBuf!!
	DMA.CH1.ADDRCTRL = DMA_CH_DESTRELOAD_BURST_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_SRCRELOAD_BLOCK_gc | DMA_CH_SRCDIR_INC_gc;   //Dest reloads after each burst, with byte incrementing.  Src reloads at end of block, also incrementing address.
	DMA.CH1.TRIGSRC = DMA_CH_TRIGSRC_EVSYS_CH1_gc;	//Triggered from TCC0 when it hits PER
	DMA.CH1.TRFCNT = auxDacBufLen;

	DMA.CH1.SRCADDR0 = (( (uint16_t) &dacBuf_CH2[0]) >> 0) & 0xFF; //Source address is dacbuf
	DMA.CH1.SRCADDR1 = (( (uint16_t) &dacBuf_CH2[0]) >> 8) & 0xFF;
	DMA.CH1.SRCADDR2 = 0x00;
		
	DMA.CH1.DESTADDR0 = (( (uint16_t) &DACB.CH1DATAH) >> 0) & 0xFF;  //Dest address is high byte of DAC register
	DMA.CH1.DESTADDR1 = (( (uint16_t) &DACB.CH1DATAH) >> 8) & 0xFF;
	DMA.CH1.DESTADDR2 = 0x00;
		
	//Must enable last for REPCNT won't work!
	DMA.CH1.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!

	DMA.CH0.REPCNT = 0; //Repeat forever!
	DMA.CH0.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm;
	DMA.CH0.CTRLB = 0x00; //Hi interrupt on block complete
	DMA.CH0.ADDRCTRL = DMA_CH_DESTRELOAD_BURST_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_SRCRELOAD_BLOCK_gc | DMA_CH_SRCDIR_INC_gc;   //Dest reloads after each burst, with byte incrementing.  Src reloads at end of block, also incrementing address.
	DMA.CH0.TRIGSRC = DMA_CH_TRIGSRC_EVSYS_CH2_gc;	//Triggered from TCC0 when it hits PER
	DMA.CH0.TRFCNT = dacBuf_len;

	DMA.CH0.SRCADDR0 = (( (uint16_t) &dacBuf_CH1[0]) >> 0) & 0xFF; //Source address is dacbuf
	DMA.CH0.SRCADDR1 = (( (uint16_t) &dacBuf_CH1[0]) >> 8) & 0xFF;
	DMA.CH0.SRCADDR2 = 0x00;
		
	DMA.CH0.DESTADDR0 = (( (uint16_t) &DACB.CH0DATAH) >> 0) & 0xFF;  //Dest address is high byte of DAC register
	DMA.CH0.DESTADDR1 = (( (uint16_t) &DACB.CH0DATAH) >> 8) & 0xFF;
	DMA.CH0.DESTADDR2 = 0x00;
		
	//Must enable last for REPCNT won't work!
	DMA.CH0.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!

	
	//AUX channel (to keep it tx, therefore always rx)
	DMA.CH3.CTRLA = 0x00;
	DMA.CH3.CTRLA = DMA_CH_RESET_bm;
	
	DMA.CH3.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm; //Do not repeat!
	DMA.CH3.CTRLB = 0x00;  //No int
	DMA.CH3.ADDRCTRL = DMA_CH_SRCDIR_FIXED_gc | DMA_CH_DESTDIR_FIXED_gc;   //Source and address fixed.
	DMA.CH3.TRIGSRC = DMA_CH_TRIGSRC_USARTC0_RXC_gc;
	DMA.CH3.TRFCNT = 0;
	DMA.CH3.REPCNT = 0;
	
	DMA.CH3.SRCADDR0 = (( (uint16_t) &dummy) >> 0) & 0xFF;
	DMA.CH3.SRCADDR1 = (( (uint16_t) &dummy) >> 8) & 0xFF;
	DMA.CH3.SRCADDR2 = 0x00;
	
	DMA.CH3.DESTADDR0 = (( (uint16_t) &USARTC0.DATA) >> 0) & 0xFF;
	DMA.CH3.DESTADDR1 = (( (uint16_t) &USARTC0.DATA) >> 8) & 0xFF;
	DMA.CH3.DESTADDR2 = 0x00;
	
	//Must enable last for REPCNT won't work!
	DMA.CH3.CTRLA |= DMA_CH_REPEAT_bm | DMA_CH_ENABLE_bm;  //Enable!
	
	USARTC0.DATA = 0x55;
		
	//Actual data being transferred
	DMA.CH2.CTRLA = 0x00;
	DMA.CH2.CTRLA = DMA_CH_RESET_bm;
		
	DMA.CH2.CTRLA = DMA_STANDARD_CTRLA;
	DMA.CH2.CTRLB = DMA_STANDARD_INTERRUPT;
	DMA.CH2.ADDRCTRL = DMA_CH_SRCRELOAD_BURST_gc | DMA_CH_SRCDIR_INC_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_DESTRELOAD_BLOCK_gc;   //Source reloads after each burst, with byte incrementing.  Dest does not reload, but does increment address.
	DMA.CH2.TRIGSRC = DMA_CH_TRIGSRC_USARTC0_RXC_gc;
	DMA.CH2.TRFCNT = DMA_STANDARD_TRANSFER_LENGTH;
		
	DMA.CH2.SRCADDR0 = (( (uint16_t) &USARTC0.DATA) >> 0) & 0xFF; //Source address is ADC
	DMA.CH2.SRCADDR1 = (( (uint16_t) &USARTC0.DATA) >> 8) & 0xFF;
	DMA.CH2.SRCADDR2 = 0x00;
		
	DMA.CH2.DESTADDR0 = (( (uint16_t) &isoBuf[0]) >> 0) & 0xFF;  //Dest address is isoBuf
	DMA.CH2.DESTADDR1 = (( (uint16_t) &isoBuf[0]) >> 8) & 0xFF;
	DMA.CH2.DESTADDR2 = 0x00;
		
	tiny_calibration_synchronise_phase(AIO_DMA_START_PHASE, 200);
	median_TRFCNT = AIO_DMA_MEDIAN_TRFCNT;
	median_TRFCNT_delay = 1; //Wait a few frames before actually setting median_TRFCNT, in case a SOF interrupt was queued during tiny_dma_set_mode_xxx.

	//Must enable last for REPCNT won't work!
	DMA.CH2.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
}

void tiny_dma_loop_mode_3(void){
	return;
}

void tiny_dma_set_mode_4(void){
	
	global_mode = 4;
	
	tiny_dma_flush();
	
	//AUX channel (to keep it tx, therefore always rx)
	DMA.CH0.CTRLA = 0x00;
	DMA.CH0.CTRLA = DMA_CH_RESET_bm;

	DMA.CH0.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm; //Do not repeat!
	DMA.CH0.CTRLB = 0x00;  //No int
	DMA.CH0.ADDRCTRL = DMA_CH_SRCDIR_FIXED_gc | DMA_CH_DESTDIR_FIXED_gc;   //Source and address fixed.
	DMA.CH0.TRIGSRC = DMA_CH_TRIGSRC_USARTC0_RXC_gc;
	DMA.CH0.TRFCNT = 0;
	DMA.CH0.REPCNT = 0;
	
	DMA.CH0.SRCADDR0 = (( (uint16_t) &dummy) >> 0) & 0xFF;
	DMA.CH0.SRCADDR1 = (( (uint16_t) &dummy) >> 8) & 0xFF;
	DMA.CH0.SRCADDR2 = 0x00;
	
	DMA.CH0.DESTADDR0 = (( (uint16_t) &USARTC0.DATA) >> 0) & 0xFF;
	DMA.CH0.DESTADDR1 = (( (uint16_t) &USARTC0.DATA) >> 8) & 0xFF;
	DMA.CH0.DESTADDR2 = 0x00;
	
	//Must enable last for REPCNT won't work!
	DMA.CH0.CTRLA |= DMA_CH_REPEAT_bm | DMA_CH_ENABLE_bm;  //Enable!
	
	USARTC0.DATA = 0x55;
	
	// TX UART waveform
	if(!repeat_forever)
	{
		DMA.CH1.REPCNT = 1; //Do not repeat
		DMA.CH1.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm;
	}
	// Remaining waveforms
	else
	{
		DMA.CH1.REPCNT = 0; //Repeat forever!
		DMA.CH1.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm;
	}
	DMA.CH1.CTRLB = 0x00; //No interrupt for DacBuf!!
	DMA.CH1.ADDRCTRL = DMA_CH_DESTRELOAD_BURST_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_SRCRELOAD_BLOCK_gc | DMA_CH_SRCDIR_INC_gc;   //Dest reloads after each burst, with byte incrementing.  Src reloads at end of block, also incrementing address.
	DMA.CH1.TRIGSRC = DMA_CH_TRIGSRC_EVSYS_CH1_gc;	//Triggered from TCC0 when it hits PER
	DMA.CH1.TRFCNT = auxDacBufLen;

	DMA.CH1.SRCADDR0 = (( (uint16_t) &dacBuf_CH2[0]) >> 0) & 0xFF; //Source address is dacbuf
	DMA.CH1.SRCADDR1 = (( (uint16_t) &dacBuf_CH2[0]) >> 8) & 0xFF;
	DMA.CH1.SRCADDR2 = 0x00;
	
	DMA.CH1.DESTADDR0 = (( (uint16_t) &DACB.CH1DATAH) >> 0) & 0xFF;  //Dest address is high byte of DAC register
	DMA.CH1.DESTADDR1 = (( (uint16_t) &DACB.CH1DATAH) >> 8) & 0xFF;
	DMA.CH1.DESTADDR2 = 0x00;
	
	//Must enable last for REPCNT won't work!
	DMA.CH1.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
	
	//Actual data being transferred
	DMA.CH2.CTRLA = DMA_STANDARD_CTRLA;
	DMA.CH2.CTRLB = DMA_STANDARD_INTERRUPT;
	DMA.CH2.ADDRCTRL = DMA_CH_SRCRELOAD_BURST_gc | DMA_CH_SRCDIR_INC_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_DESTRELOAD_BLOCK_gc;   //Source reloads after each burst, with byte incrementing.  Dest does not reload, but does increment address.
	DMA.CH2.TRIGSRC = DMA_CH_TRIGSRC_USARTC0_RXC_gc;
	DMA.CH2.TRFCNT = DMA_STANDARD_TRANSFER_LENGTH;
		
	DMA.CH2.SRCADDR0 = (( (uint16_t) &USARTC0.DATA) >> 0) & 0xFF; //Source address is ADC
	DMA.CH2.SRCADDR1 = (( (uint16_t) &USARTC0.DATA) >> 8) & 0xFF;
	DMA.CH2.SRCADDR2 = 0x00;
		
	DMA.CH2.DESTADDR0 = (( (uint16_t) &isoBuf[0]) >> 0) & 0xFF;  //Dest address is isoBuf
	DMA.CH2.DESTADDR1 = (( (uint16_t) &isoBuf[0]) >> 8) & 0xFF;
	DMA.CH2.DESTADDR2 = 0x00;
		
		
	DMA.CH3.CTRLA = DMA_STANDARD_CTRLA;
	DMA.CH3.CTRLB = DMA_STANDARD_INTERRUPT;
	DMA.CH3.ADDRCTRL = DMA_CH_SRCRELOAD_BURST_gc | DMA_CH_SRCDIR_INC_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_DESTRELOAD_BLOCK_gc;   //Source reloads after each burst, with byte incrementing.  Dest does not reload, but does increment address.
	DMA.CH3.TRIGSRC = DMA_CH_TRIGSRC_SPIC_gc;
	DMA.CH3.TRFCNT = DMA_STANDARD_TRANSFER_LENGTH;
		
	DMA.CH3.SRCADDR0 = (( (uint16_t) &SPIC.DATA) >> 0) & 0xFF; //Source address is ADC
	DMA.CH3.SRCADDR1 = (( (uint16_t) &SPIC.DATA) >> 8) & 0xFF;
	DMA.CH3.SRCADDR2 = 0x00;
		
	DMA.CH3.DESTADDR0 = (( (uint16_t) &isoBuf[PACKET_SIZE]) >> 0) & 0xFF;  //Dest address is isoBuf
	DMA.CH3.DESTADDR1 = (( (uint16_t) &isoBuf[PACKET_SIZE]) >> 8) & 0xFF;
	DMA.CH3.DESTADDR2 = 0x00;
		
	tiny_calibration_synchronise_phase(AIO_DMA_START_PHASE, 200);
	median_TRFCNT = AIO_DMA_MEDIAN_TRFCNT;
	median_TRFCNT_delay = 1; //Wait a few frames before actually setting median_TRFCNT, in case a SOF interrupt was queued during tiny_dma_set_mode_xxx.
	DMA.CH2.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
	DMA.CH3.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!

	// Hack: manually trigger a transfer to ensure zero phase difference.
	DMA.CH2.CTRLA |= DMA_CH_TRFREQ_bm;
}

void tiny_dma_loop_mode_4(void){
return;
}
	
	
void tiny_dma_set_mode_5(void){
	while(1); //Deliberate Crash!  Mode 5 should be invalid.
}

void tiny_dma_set_mode_6(void){
		
	global_mode = 6;
	
	tiny_dma_flush();
	
	DMA.CH0.REPCNT = 0; //Repeat forever!
	DMA.CH0.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm;
	DMA.CH0.CTRLB = 0x00; //Hi interrupt on block complete
	DMA.CH0.ADDRCTRL = DMA_CH_DESTRELOAD_BURST_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_SRCRELOAD_BLOCK_gc | DMA_CH_SRCDIR_INC_gc;   //Dest reloads after each burst, with byte incrementing.  Src reloads at end of block, also incrementing address.
	DMA.CH0.TRIGSRC = DMA_CH_TRIGSRC_EVSYS_CH2_gc;	//Triggered from TCC0 when it hits PER
	DMA.CH0.TRFCNT = dacBuf_len;

	DMA.CH0.SRCADDR0 = (( (uint16_t) &dacBuf_CH1[0]) >> 0) & 0xFF; //Source address is dacbuf
	DMA.CH0.SRCADDR1 = (( (uint16_t) &dacBuf_CH1[0]) >> 8) & 0xFF;
	DMA.CH0.SRCADDR2 = 0x00;
	
	DMA.CH0.DESTADDR0 = (( (uint16_t) &DACB.CH0DATAH) >> 0) & 0xFF;  //Dest address is high byte of DAC register
	DMA.CH0.DESTADDR1 = (( (uint16_t) &DACB.CH0DATAH) >> 8) & 0xFF;
	DMA.CH0.DESTADDR2 = 0x00;
	
	//Must enable last for REPCNT won't work!
	DMA.CH0.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
	
	// TX UART waveform
	if(!repeat_forever)
	{
		DMA.CH1.REPCNT = 1; //Do not repeat
		DMA.CH1.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm;
	}
	// Remaining waveforms
	else
	{
		DMA.CH1.REPCNT = 0; //Repeat forever!
		DMA.CH1.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm;
	}
	DMA.CH1.CTRLB = 0x00; //No interrupt for DacBuf!!
	DMA.CH1.ADDRCTRL = DMA_CH_DESTRELOAD_BURST_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_SRCRELOAD_BLOCK_gc | DMA_CH_SRCDIR_INC_gc;   //Dest reloads after each burst, with byte incrementing.  Src reloads at end of block, also incrementing address.
	DMA.CH1.TRIGSRC = DMA_CH_TRIGSRC_EVSYS_CH1_gc;	//Triggered from TCC0 when it hits PER
	DMA.CH1.TRFCNT = auxDacBufLen;

	DMA.CH1.SRCADDR0 = (( (uint16_t) &dacBuf_CH2[0]) >> 0) & 0xFF; //Source address is dacbuf
	DMA.CH1.SRCADDR1 = (( (uint16_t) &dacBuf_CH2[0]) >> 8) & 0xFF;
	DMA.CH1.SRCADDR2 = 0x00;
	
	DMA.CH1.DESTADDR0 = (( (uint16_t) &DACB.CH1DATAH) >> 0) & 0xFF;  //Dest address is high byte of DAC register
	DMA.CH1.DESTADDR1 = (( (uint16_t) &DACB.CH1DATAH) >> 8) & 0xFF;
	DMA.CH1.DESTADDR2 = 0x00;
	
	//Must enable last for REPCNT won't work!
	DMA.CH1.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
	
	DMA.CH2.CTRLA = 0x00;
	DMA.CH2.CTRLA = DMA_CH_RESET_bm;
		
	DMA.CH2.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm;
	DMA.CH2.CTRLB = 0x00; //No interrupt!
	DMA.CH2.ADDRCTRL = DMA_CH_SRCRELOAD_BURST_gc | DMA_CH_SRCDIR_INC_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_DESTRELOAD_BLOCK_gc;   //Source reloads after each burst, with byte incrementing.  Dest does not reload, but does increment address.
	DMA.CH2.TRIGSRC = DMA_CH_TRIGSRC_ADCA_CH0_gc;	//Triggered from ADCA channel 0
	DMA.CH2.TRFCNT = BUFFER_SIZE;
		
	DMA.CH2.SRCADDR0 = (( (uint16_t) &ADCA.CH0.RESL) >> 0) & 0xFF; //Source address is ADC
	DMA.CH2.SRCADDR1 = (( (uint16_t) &ADCA.CH0.RESL) >> 8) & 0xFF;
	DMA.CH2.SRCADDR2 = 0x00;
		
	DMA.CH2.DESTADDR0 = (( (uint16_t) &isoBuf[0]) >> 0) & 0xFF;  //Dest address is isoBuf
	DMA.CH2.DESTADDR1 = (( (uint16_t) &isoBuf[0]) >> 8) & 0xFF;
	DMA.CH2.DESTADDR2 = 0x00;
		
	tiny_calibration_synchronise_phase(500, 200);
	median_TRFCNT = (unsigned short)(PACKET_SIZE * 8UL / 15);  //467us into a half at SOF
	median_TRFCNT_delay = 1; //Wait a few frames before actually setting median_TRFCNT, in case a SOF interrupt was queued during tiny_dma_set_mode_xxx.
	DMA.CH2.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!	
	
	
}

void tiny_dma_loop_mode_6(void){
	return;
}

void tiny_dma_set_mode_7(void){
				
		global_mode = 7;
		
		tiny_dma_flush();
		
		DMA.CH0.REPCNT = 0; //Repeat forever!
		DMA.CH0.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm;
		DMA.CH0.CTRLB = 0x00; //Hi interrupt on block complete
		DMA.CH0.ADDRCTRL = DMA_CH_DESTRELOAD_BURST_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_SRCRELOAD_BLOCK_gc | DMA_CH_SRCDIR_INC_gc;   //Dest reloads after each burst, with byte incrementing.  Src reloads at end of block, also incrementing address.
		DMA.CH0.TRIGSRC = DMA_CH_TRIGSRC_EVSYS_CH2_gc;	//Triggered from TCC0 when it hits PER
		DMA.CH0.TRFCNT = dacBuf_len;

		DMA.CH0.SRCADDR0 = (( (uint16_t) &dacBuf_CH1[0]) >> 0) & 0xFF; //Source address is dacbuf
		DMA.CH0.SRCADDR1 = (( (uint16_t) &dacBuf_CH1[0]) >> 8) & 0xFF;
		DMA.CH0.SRCADDR2 = 0x00;
			
		DMA.CH0.DESTADDR0 = (( (uint16_t) &DACB.CH0DATAH) >> 0) & 0xFF;  //Dest address is high byte of DAC register
		DMA.CH0.DESTADDR1 = (( (uint16_t) &DACB.CH0DATAH) >> 8) & 0xFF;
		DMA.CH0.DESTADDR2 = 0x00;
			
		//Must enable last for REPCNT won't work!
		DMA.CH0.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!
		
		// TX UART waveform
		if(!repeat_forever)
		{
			DMA.CH1.REPCNT = 1; //Do not repeat
			DMA.CH1.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm;
		}
		// Remaining waveforms
		else
		{
			DMA.CH1.REPCNT = 0; //Repeat forever!
			DMA.CH1.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm;
		}
		DMA.CH1.CTRLB = 0x00; //No interrupt for DacBuf!!
		DMA.CH1.ADDRCTRL = DMA_CH_DESTRELOAD_BURST_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_SRCRELOAD_BLOCK_gc | DMA_CH_SRCDIR_INC_gc;   //Dest reloads after each burst, with byte incrementing.  Src reloads at end of block, also incrementing address.
		DMA.CH1.TRIGSRC = DMA_CH_TRIGSRC_EVSYS_CH1_gc;	//Triggered from TCC0 when it hits PER
		DMA.CH1.TRFCNT = auxDacBufLen;

		DMA.CH1.SRCADDR0 = (( (uint16_t) &dacBuf_CH2[0]) >> 0) & 0xFF; //Source address is dacbuf
		DMA.CH1.SRCADDR1 = (( (uint16_t) &dacBuf_CH2[0]) >> 8) & 0xFF;
		DMA.CH1.SRCADDR2 = 0x00;
		
		DMA.CH1.DESTADDR0 = (( (uint16_t) &DACB.CH1DATAH) >> 0) & 0xFF;  //Dest address is high byte of DAC register
		DMA.CH1.DESTADDR1 = (( (uint16_t) &DACB.CH1DATAH) >> 8) & 0xFF;
		DMA.CH1.DESTADDR2 = 0x00;
		
		//Must enable last for REPCNT won't work!
		DMA.CH1.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!	
		
		DMA.CH2.CTRLA = 0x00;
		DMA.CH2.CTRLA = DMA_CH_RESET_bm;
				
		DMA.CH2.CTRLA = DMA_CH_BURSTLEN_2BYTE_gc | DMA_CH_SINGLE_bm | DMA_CH_REPEAT_bm; //Do not repeat!
		DMA.CH2.CTRLB = 0x00; //No interrupt!
		DMA.CH2.ADDRCTRL = DMA_CH_SRCRELOAD_BURST_gc | DMA_CH_SRCDIR_INC_gc | DMA_CH_DESTDIR_INC_gc | DMA_CH_DESTRELOAD_BLOCK_gc;   //Source reloads after each burst, with byte incrementing.  Dest does not reload, but does increment address.
		DMA.CH2.TRIGSRC = DMA_CH_TRIGSRC_ADCA_CH0_gc;	//Triggered from ADCA channel 0
		DMA.CH2.TRFCNT = BUFFER_SIZE;
				
		DMA.CH2.SRCADDR0 = (( (uint16_t) &ADCA.CH0.RESL) >> 0) & 0xFF; //Source address is ADC
		DMA.CH2.SRCADDR1 = (( (uint16_t) &ADCA.CH0.RESL) >> 8) & 0xFF;
		DMA.CH2.SRCADDR2 = 0x00;
				
		DMA.CH2.DESTADDR0 = (( (uint16_t) &isoBuf[0]) >> 0) & 0xFF;  //Dest address is isoBuf
		DMA.CH2.DESTADDR1 = (( (uint16_t) &isoBuf[0]) >> 8) & 0xFF;
		DMA.CH2.DESTADDR2 = 0x00;
				
		tiny_calibration_synchronise_phase(500, 200);
		median_TRFCNT = (unsigned short)(PACKET_SIZE * 8UL / 15);  //467us into a half at SOF
		median_TRFCNT_delay = 1; //Wait a few frames before actually setting median_TRFCNT, in case a SOF interrupt was queued during tiny_dma_set_mode_xxx.
		DMA.CH2.CTRLA |= DMA_CH_ENABLE_bm;  //Enable!	
		
}

void tiny_dma_loop_mode_7(void){
}

ISR(DMA_CH2_vect){
	DMA.INTFLAGS = 0x04;
	//dma_ch0_ran++;
	//uds.dma_ch0_cntL = dma_ch0_ran & 0xff;
	//uds.dma_ch0_cntH = (dma_ch0_ran >> 8) & 0xff;

	if(tiny_dma_acq_repeats()){
		//The repeating regimes leave this interrupt off; tiny_adc_queue_gain
		//arms it for the wrap, where frame buffer 0 begins.
		DMA.CH2.CTRLB = 0x00;
		if(adc_gain_pending) tiny_adc_switch_now(0, tiny_dma_acq_block_bytes());
		return;
	}
	#if defined(AIO_INTERFACE) || defined(SINGLE_ENDPOINT_INTERFACE)
	DMA.CH2.CTRLA = 0x00;
	DMA.CH2.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm; //Do not repeat!
	DMA.CH2.TRFCNT = HALFPACKET_SIZE;

	short ptr = usb_state ? 0 : PACKET_SIZE;

	DMA.CH2.DESTADDR0 = (( (uint16_t) &isoBuf[ptr]) >> 0) & 0xFF;  //Dest address is isoBuf
	DMA.CH2.DESTADDR1 = (( (uint16_t) &isoBuf[ptr]) >> 8) & 0xFF;

	DMA.CH2.CTRLA |= DMA_CH_ENABLE_bm;
	//Tag the buffer this block fills and switch a queued gain; after the
	//re-arm, so the block starts as soon as it did before.  In mode 2 the
	//switch waits for channel 3's interrupt, which runs next: made here, it
	//would hold channel 3 un-armed while it waits for the ADC, and channel 3
	//would miss a conversion.
	unsigned char b = usb_state ? 0 : 1;
	acq_set_tag(b, adc_gain_code);
	if(adc_gain_pending && global_mode != 2) tiny_adc_switch_now(b, HALFPACKET_SIZE);
	#endif
}

ISR(DMA_CH3_vect){
	DMA.INTFLAGS = 0x08;
	//dma_ch1_ran++;
	//uds.dma_ch1_cntL = dma_ch1_ran & 0xff;
	//uds.dma_ch1_cntH = (dma_ch1_ran >> 8) & 0xff;

	#if defined(AIO_INTERFACE) || defined(SINGLE_ENDPOINT_INTERFACE)
	#ifdef AIO_INTERFACE
	if(active_transport == TRANSPORT_ISO6) return;
	#endif
	DMA.CH3.CTRLA = 0x00;
	DMA.CH3.CTRLA = DMA_CH_BURSTLEN_1BYTE_gc | DMA_CH_SINGLE_bm; //Do not repeat!
	DMA.CH3.TRFCNT = HALFPACKET_SIZE;

	short ptr = usb_state ? HALFPACKET_SIZE : PACKET_SIZE + HALFPACKET_SIZE;

	DMA.CH3.DESTADDR0 = (( (uint16_t) &isoBuf[ptr]) >> 0) & 0xFF;  //Dest address is isoBuf
	DMA.CH3.DESTADDR1 = (( (uint16_t) &isoBuf[ptr]) >> 8) & 0xFF;

	DMA.CH3.CTRLA |= DMA_CH_ENABLE_bm;
	//Mode 2's gain switch, now both channels are re-armed (see DMA_CH2_vect).
	if(adc_gain_pending && global_mode == 2) tiny_adc_switch_now(usb_state ? 0 : 1, HALFPACKET_SIZE);
	#endif
}
