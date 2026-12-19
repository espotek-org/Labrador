/*
 * tiny_uart.c
 *
 * Created: 16/07/2015 6:32:52 PM
 *  Author: Esposch
 */ 

#include "tiny_uart.h"
#include "globals.h"


void tiny_uart_setup(void){
	PR.PRPC &= 0b11101111;
	//PR.PRPE &= 0b11111110;  ???
	
	PORTC.DIR |= 0b10101010;
	PORTC.OUT = 0xff;
	PORTC.PIN2CTRL = PORT_INVEN_bm | PORT_OPC_PULLUP_gc;
	//PORTC.REMAP = 0x10; //Remap USART to [7:4]
	//#ifndef VERO
//		PORTC.REMAP = 0x20; //Swap MOSI and SCK - for small boards only!!!
	//#endif
	
	//No USART interrupt: DMA channels move the logic analyser's bytes (below).
	USARTC0.CTRLA = USART_RXCINTLVL_OFF_gc | USART_TXCINTLVL_OFF_gc | USART_DREINTLVL_OFF_gc;
	USARTC0.CTRLC = USART_CMODE_MSPI_gc | 0b00000100; //LSB received first, UPCHA disabled
	tiny_uart_set_rate();
	USARTC0.BAUDCTRLB = 0x00;// USART_BSCALE0_bm goes to 1.5MHz for some reason;
	USARTC0.CTRLB = USART_RXEN_bm | USART_TXEN_bm;
}


//The logic analyser clocks one bit a sample, half a frame of bytes a channel
//each 1 ms: 2, 3 or 4 Mbit/s in tiers 500, 750 and 1000 (globals.h).  At
//48 MHz, BSEL = fper/(2fbaud) - 1.  The SPI slave (mode 4's CH2) runs off
//this clock.
void tiny_uart_set_rate(void){
	switch(acq_tier){
		case ACQ_TIER_500:  USARTC0.BAUDCTRLA = 11; break;
		case ACQ_TIER_750:  USARTC0.BAUDCTRLA = 7;  break;
		case ACQ_TIER_1000: USARTC0.BAUDCTRLA = 5;  break;
	}
}

//The logic analyser (modes 1, 3 and 4) clocks bytes through this USART
//without a break, a bit a sample, and the SPI slave (mode 4's second channel)
//runs off the same clock.  Two DMA channels of the mode do all of it: one
//writes the next byte to send whenever the data register is empty, which
//keeps two bytes in hand, and one stores each byte received.  They are
//enabled together when the acquisition starts (tiny_calibration_start_at_phase),
//so the first byte clocked is the first stored, by the USART and by the SPI
//slave alike.  tiny_dma_flush, which opens every mode's set-up, stops them,
//and the bytes end with the two in hand: in a scope mode the USART is at
//rest.
//
//A receive interrupt (USARTC0_RXC_vect) used to send each byte received back
//out, beside the DMA, and it kept the bytes going by itself.  So:
//- On from boot, it went on clocking them in every scope mode after the
//  first logic mode, one a scope sample.  The clock and data pins switching
//  in step with the ADC moved every reading by an amount set by where in the
//  ADC's cycle the bytes fell: the same for a whole stream and different in
//  the next, mostly under a fifth of a step of the 1x range and about one
//  step (0.2 V at the input) in a few.  A gain switch holds interrupts off
//  for longer than two bytes last at tier 1000, so the clock stopped and the
//  one or two samples beside the switch read without the shift (9 and 19
//  steps at 8x and 16x in the worst streams).
//- In a logic mode its read of the data register raced the DMA's.  When the
//  interrupt took a byte first the DMA stored the byte before it again: the
//  byte after an edge repeated, in about 0.3 % of frames in modes 1 and 4
//  and, with both generators at 1 MSa/s at tier 750, in 22 % and 32 %.
//- The bytes ran from the mode's set-up, so the first byte stored was
//  whichever was passing when the acquisition started, and in some sessions
//  one logic channel started a byte behind the other.
//
//A logic mode's set-up calls this after tiny_dma_flush.  It waits for the
//transmitter to finish the bytes it still holds, then empties the receiver
//and clears the SPI slave's flag, so that nothing received before this mode
//turns up in its stream and no DMA channel has a request waiting when it is
//enabled.  The transmitter has no flag for being busy, only one for having
//finished (TXCIF), which stays set.  So a byte is sent, which makes it busy
//whatever it was doing, and the flag is cleared while it still is, with
//interrupts off so that nothing comes between the two.  The wait then ends
//when the last byte has left, three byte times later at the most.
void tiny_uart_idle_and_empty(void){
	irqflags_t flags = cpu_irq_save();
	USARTC0.DATA = 0x55;
	USARTC0.STATUS = USART_TXCIF_bm;
	cpu_irq_restore(flags);
	while(!(USARTC0.STATUS & USART_TXCIF_bm));
	//Disabling the receiver empties its buffer and clears its flags.
	USARTC0.CTRLB = USART_TXEN_bm;
	USARTC0.CTRLB = USART_RXEN_bm | USART_TXEN_bm;
	//The SPI slave's flag clears when its status is read and then its data.
	(void) SPIC.STATUS;
	(void) SPIC.DATA;
}

void tiny_spi_setup(void){
	//Power Reduction disable
	PR.PRPC &= 0b11110111;

	//SPI enable
	SPIC.INTCTRL = SPI_INTLVL_OFF_gc;
	//#ifdef VERO
		PORTC.PIN5CTRL = PORT_INVEN_bm | PORT_OPC_PULLUP_gc;
	//#else
	//	PORTC.PIN7CTRL = PORT_INVEN_bm | PORT_OPC_PULLUP_gc;  //Pin5 if not swapped		
	//#endif
	SPIC.CTRL = SPI_DORD_bm | SPI_ENABLE_bm;  //Slave mode
	return;
}

ISR(SPIC_INT_vect){
	asm("nop");
}
