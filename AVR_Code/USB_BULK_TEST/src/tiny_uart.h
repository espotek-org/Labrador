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
void tiny_uart_idle_and_empty(void);
void tiny_spi_setup(void);


#endif /* TINY_UART_H_ */