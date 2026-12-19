/*
 * tiny_uart.h
 *
 * Created: 16/07/2015 6:33:02 PM
 *  Author: Esposch
 */ 


#ifndef TINY_UART_H_
#define TINY_UART_H_

#include <asf.h>
#include <stdio.h>

void tiny_uart_setup(void);
void tiny_uart_set_rate(void);
//The receive interrupt that keeps the logic analyser's bytes going: on in the
//logic modes (1, 3 and 4) and off in every other (tiny_uart.c).
void tiny_uart_loop_interrupt(unsigned char on);
void tiny_spi_setup(void);


#endif /* TINY_UART_H_ */