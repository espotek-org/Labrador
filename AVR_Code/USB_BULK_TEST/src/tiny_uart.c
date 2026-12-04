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
	
	USARTC0.CTRLA = USART_RXCINTLVL_HI_gc;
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