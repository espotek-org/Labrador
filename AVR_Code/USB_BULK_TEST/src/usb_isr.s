/*
 * usb_isr.s - entry and exit of the two USB interrupts and the power
 * supply's, and the gain switch's register saving, written by hand so that
 * they leave the data bus free every few cycles.
 *
 * The signal generators are DMA channels that move one sample per timer tick
 * (every 48 CPU cycles at 1 MSa/s).  An XMEGA DMA channel holds only one
 * pending trigger, and the CPU has the data bus ahead of the DMA controller,
 * so a long enough stretch of back-to-back CPU bus accesses makes a generator
 * miss a tick and its waveform runs slow.  The prologue and epilogue the
 * compiler writes for an interrupt are exactly such stretches: the
 * transfer-complete one pushed 21 registers on entry with only two other
 * instructions among them, and popped them all on the way out.  On the board,
 * 32 stores in a row cost SG2 a third of a tick each time, and with a NOP
 * after every fourth store the cost was gone.
 *
 * So these vectors save and restore the registers the C calling convention
 * lets a function clobber, with a NOP after at most four bus cycles, and
 * call their handlers (ASF/xmega/drivers/usb/usb_device.c, tiny_timer.c) as
 * ordinary functions.  A handler that uses a call-saved register still saves
 * it in its own prologue, so the C stays free to change; the hot paths
 * (udd_interrupt_tc for the iso6 data endpoints, udd_interrupt_bus_event for
 * SOF) are kept clear of call-saved registers so that prologue stays empty.
 *
 * Cycle counts are the AVRxm ones: PUSH 1, POP 2, CALL 3, RET and RETI 4.
 * IN and OUT on SREG are treated as if they used the bus too.
 */
#include <avr/io.h>

.macro	usb_isr_enter
	; The hardware has just pushed the return address (2 bus cycles), and
	; the vector's JMP took 3 cycles without touching the data bus.
	push	r0
	in	r0, _SFR_IO_ADDR(SREG)
	nop
	push	r0
	push	r1
	clr	r1			; the C calling convention's zero register
	push	r18
	nop
	push	r19
	push	r20
	push	r21
	push	r22
	nop
	push	r23
	push	r24
	push	r25
	push	r26
	nop
	push	r27
	push	r30
	push	r31
	nop
.endm

.macro	usb_isr_leave
	nop				; the handler's RET was 4 bus cycles
	pop	r31
	pop	r30
	nop
	pop	r27
	pop	r26
	nop
	pop	r25
	pop	r24
	nop
	pop	r23
	pop	r22
	nop
	pop	r21
	pop	r20
	nop
	pop	r19
	pop	r18
	nop
	pop	r1
	pop	r0
	nop
	out	_SFR_IO_ADDR(SREG), r0
	pop	r0
	nop
	reti
.endm

	.section .text.usb_isr, "ax", @progbits

	; SOF, suspend, resume, reset and control-endpoint error events.
	.global	USB_BUSEVENT_vect
	.type	USB_BUSEVENT_vect, @function
USB_BUSEVENT_vect:
	usb_isr_enter
	call	udd_interrupt_bus_event
	usb_isr_leave
	.size	USB_BUSEVENT_vect, . - USB_BUSEVENT_vect

	; The power supply's regulating loop (TC_PSU_OVF, tiny_timer.c).
	.global	TCD1_OVF_vect
	.type	TCD1_OVF_vect, @function
TCD1_OVF_vect:
	usb_isr_enter
	call	tiny_psu_loop
	usb_isr_leave
	.size	TCD1_OVF_vect, . - TCD1_OVF_vect

	; The gain switch (tiny_adc.c), called from the acquisition DMA's block
	; interrupts.  The C body saves no call-saved register it doesn't use,
	; but may clobber the call-clobbered ones; saving them here, with gaps,
	; keeps the interrupts' own prologues short (they run every frame, the
	; switch once per gain change).  SREG is saved too, since the callers'
	; inline call declares nothing clobbered.
	.global	tiny_adc_switch_saved
	.type	tiny_adc_switch_saved, @function
tiny_adc_switch_saved:
	push	r0			; the caller's CALL was 2 bus cycles
	in	r0, _SFR_IO_ADDR(SREG)
	nop
	push	r0
	push	r18
	nop
	push	r19
	push	r20
	push	r21
	push	r22
	nop
	push	r23
	push	r24
	push	r25
	push	r26
	nop
	push	r27
	push	r30
	push	r31
	nop
	call	tiny_adc_switch_body
	nop
	pop	r31
	pop	r30
	nop
	pop	r27
	pop	r26
	nop
	pop	r25
	pop	r24
	nop
	pop	r23
	pop	r22
	nop
	pop	r21
	pop	r20
	nop
	pop	r19
	pop	r18
	nop
	pop	r0
	out	_SFR_IO_ADDR(SREG), r0
	pop	r0
	nop
	ret
	.size	tiny_adc_switch_saved, . - tiny_adc_switch_saved

	; Transaction complete on any endpoint, and SETUP packets.
	.global	USB_TRNCOMPL_vect
	.type	USB_TRNCOMPL_vect, @function
USB_TRNCOMPL_vect:
	usb_isr_enter
	call	udd_interrupt_tc
	usb_isr_leave
	.size	USB_TRNCOMPL_vect, . - USB_TRNCOMPL_vect

	; ASF's udd_ep_trans_complet (end of a transfer on a non-control
	; endpoint), as its callers see it.  The C is a large routine with values
	; held across its callback calls, so the compiler saved 15 registers on
	; entry and popped them all, 34 bus cycles, on the way out; on iso6 it
	; runs once a frame for the meta endpoint, and on bulk for every transfer.
	; Here every call-saved register is saved with gaps instead, and the C
	; body (udd_ep_trans_complet_body, OS_task) saves none itself.  The
	; argument, ep in r24, passes straight through.
	.global	udd_ep_trans_complet
	.type	udd_ep_trans_complet, @function
udd_ep_trans_complet:
	push	r2			; the caller's CALL, if any, was 2 bus cycles
	push	r3
	nop
	push	r4
	push	r5
	push	r6
	push	r7
	nop
	push	r8
	push	r9
	push	r10
	push	r11
	nop
	push	r12
	push	r13
	push	r14
	push	r15
	nop
	push	r16
	push	r17
	push	r28
	push	r29
	nop
	call	udd_ep_trans_complet_body
	nop
	pop	r29
	pop	r28
	nop
	pop	r17
	pop	r16
	nop
	pop	r15
	pop	r14
	nop
	pop	r13
	pop	r12
	nop
	pop	r11
	pop	r10
	nop
	pop	r9
	pop	r8
	nop
	pop	r7
	pop	r6
	nop
	pop	r5
	pop	r4
	nop
	pop	r3
	pop	r2
	nop
	ret
	.size	udd_ep_trans_complet, . - udd_ep_trans_complet
