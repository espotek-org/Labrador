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
	
	tiny_uart_loop_interrupt(0);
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

//The logic analyser (modes 1, 3 and 4) clocks bytes without a break: each
//byte received has the next one sent, by a DMA channel of the mode and by the
//receive interrupt (USARTC0_RXC_vect below).  The interrupt alone keeps the
//bytes going once they have started, and it used to be on from boot.  So
//after the first logic mode the USART went on clocking bytes in every scope
//mode, one a scope sample, until the board lost power.  Its clock and data
//pins switching in step with the ADC moved every reading by an amount set by
//where in the ADC's cycle the bytes fell: the same for a whole stream and
//different in the next, mostly under a fifth of a step of the 1x range and
//about one step (0.2 V at the input) in a few.  A gain switch holds
//interrupts off for longer than the two bytes the USART has in hand last at
//tier 1000, so the clock stopped for that long and the one or two samples
//beside the switch read without the shift, which showed as samples standing
//off the rest at the boundary (9 and 19 steps at 8x and 16x in the worst
//streams).
//So the interrupt is on only in a logic mode.  tiny_dma_flush, which opens
//every mode's set-up, turns it off, and the bytes stop with the two already
//on their way; the logic modes turn it on again after it.
void tiny_uart_loop_interrupt(unsigned char on){
	USARTC0.CTRLA = on ? USART_RXCINTLVL_HI_gc : USART_RXCINTLVL_OFF_gc;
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

ISR(USARTC0_RXC_vect){
	unsigned char temp = USARTC0.DATA;
	USARTC0.DATA = temp;
}