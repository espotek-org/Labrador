/*
 * tiny_timercounter.h
 *
 * Created: 2/07/2015 10:49:59 AM
 *  Author: Esposch
 */ 

#include <asf.h>
#include <stdio.h>

#ifndef TINY_TIMER_H_
#define TINY_TIMER_H_

void tiny_timer_setup(void);
void tiny_psu_loop(void); //the body of the TC_PSU_OVF interrupt (usb_isr.s)
void tiny_spi_setup(void);



#endif /* TINY_TIMERCOUNTER_H_ */