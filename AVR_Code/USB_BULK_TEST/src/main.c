//Include the ASF Licence!

#include <stdio.h>
#include <asf.h>
#include <string.h>

#include "ui.h"
#include "globals.h"
#include "tiny_adc.h"
#include "aio_progress.h"
#include "tiny_dma.h"
#include "tiny_timer.h"
#include "tiny_dac.h"
#include "tiny_uart.h"
#include "tiny_dig.h"
#include "tiny_calibration.h"
#include "tiny_eeprom.h"

volatile bool main_b_vendor_enable = false;

COMPILER_WORD_ALIGNED
volatile unsigned char isoBuf[ISOBUF_SIZE];
#ifdef AIO_INTERFACE
//Tier 750 (the rates of firmware 0x0013 and before) until a stream picks one.
volatile unsigned char acq_tier = ACQ_TIER_750;
volatile unsigned short acq_frame_bytes = 750;
volatile unsigned short acq_half_bytes = 375;
volatile unsigned char iso6_slice_bytes = 125;
#endif
COMPILER_WORD_ALIGNED
volatile unsigned char dacBuf_CH1[DACBUF_SIZE];
volatile unsigned char dacBuf_CH2[DACBUF_SIZE];

volatile unsigned char b1_state = 0;
volatile unsigned char b2_state = 0;
volatile unsigned char usb_state = 0;

volatile uint16_t dacBuf_len = 128;
volatile uint16_t auxDacBufLen = 128;
volatile unsigned char dummy = 0x55;
volatile unsigned char global_mode = 255;
volatile bool repeat_forever = true;

volatile char PSU_target = 0;

volatile unsigned char test_byte = 123;

uint32_t debug_counter;

unsigned char tripleUsbSuccess = 0;

volatile unsigned char firstFrame = 0;
volatile unsigned char tcinit = 0;

volatile unsigned int currentTrfcnt;
volatile unsigned char debugOnNextEnd = 0;

/*
#define CNT_CNT_MAX 256
volatile unsigned short cntCnt[CNT_CNT_MAX];
volatile unsigned short cntCntCnt = 0;
#define DEBUG_DIVISION 0
volatile unsigned char debug_divider = 0;
*/
volatile unsigned int median_TRFCNT = 65535;

volatile char debug_data[8] = "DEBUG123";

volatile unsigned short dma_ch0_ran;
volatile unsigned short dma_ch1_ran;

//The mode last requested (0xa5), 255 before the first; modeChanged asks the
//main loop to build it (tiny_dma_delayed_set, tiny_dma_delayed_rebuild).
volatile unsigned char futureMode = 255;
volatile unsigned char modeChanged = 0;

unified_debug uds;

const unsigned short firmver = FIRMWARE_VERSION_ID;

#ifdef AIO_INTERFACE
	const unsigned char variant = 0x03;
#elif defined(SINGLE_ENDPOINT_INTERFACE)
	const unsigned char variant = 0x02;
#else
	const unsigned char variant = 0x01;
#endif

#ifdef AIO_INTERFACE
volatile unsigned char active_transport = TRANSPORT_NONE;

//Frame validation, shared by all transports.  aio_seq advances every SOF
//while a transport streams, so frames the device had to skip appear as
//sequence gaps at the host.  The checksum is the low byte of the CRC-16
//(polynomial 0x1021, start 0) of the payload the host receives that frame,
//computed by the CRC unit (see aio_crc_run); if the ADC/DMA loop overwrites a
//buffer while it is still on the wire, the host sees a mismatch and can
//discard the frame.  The iso6 host also aligns its six streams by it.
//
//Bulk carries the header in-stream right after each payload (magic 0xEB 0x57).
//The iso interfaces carry it on a dedicated 8-byte iso meta endpoint (magic
//0xEB 0x58) with lag-1 semantics: the meta packet sent in frame N describes
//the payload of frame N-1, because N-1's payload is the last one whose bytes
//were stable for a full frame when the checksum was computed.
#define AIO_HDR_MAGIC0       0xEB
#define AIO_HDR_MAGIC1_BULK  0x57
#define AIO_HDR_MAGIC1_META  0x58
//A bulk frame is whole 64-byte packets (never a short packet): its head
//goes straight from the half being sent, its tail from bulk_tail, a copy of
//the rest of the payload followed by the 9-byte header, 8 diagnostic bytes
//and padding.  The tail sits in isoBuf just past the tier's two frames
//(the frames of tiers 500 and 750 leave room for a long one):
//  tier   frame  head  tail  stride  packets
//  500     500   192   384    576      9
//  750     750   320   448    768     12   (the framing of 0x000D-0x0013)
//  1000   1000   960    64   1024     16
//The copy is what lets a frame go out late: at ~SOF+800us the ADC starts
//rewriting the half from byte 0 (first channel) and the middle (second
//channel) at once.  The tail is copied before that, and in tiers 500 and
//750 the head ends before the middle, so only the first channel's writer
//can meet bytes still on the wire, and it starts behind them.  In tier
//1000 there is no room for a long copy, so the first half of the frame
//must be on the wire by then (bulk_late_limit_us), and the USB module,
//at a packet every ~53us, then stays ahead of both writers.  Behind a USB
//2.0 hub's transaction translator, full-speed bulk moves about 12.5 packets
//a millisecond, so tier 1000 needs a direct connection.
static volatile unsigned short bulk_head_len = 320;
static volatile unsigned short bulk_tail_len = 448;
static volatile unsigned short bulk_late_limit_us = 700;
#define bulk_tail (&isoBuf[2 * PACKET_SIZE])
COMPILER_WORD_ALIGNED
static volatile unsigned char iso_meta_buf[8];
static volatile unsigned char *bulk_payload_ptr;
//Padded payload segments (both always multiples of 64 so no packet in the
//stream is ever short).  Segment 2, when present, always starts at
//isoBuf[0] (rolling-window wrap in modes 6/7).
static volatile unsigned short bulk_seg1_len;
static volatile unsigned short bulk_seg2_len;
static volatile unsigned short aio_seq = 0;
static volatile unsigned char bulk_busy = 0;
//A frame became ready while the previous one was still draining.
static volatile unsigned char bulk_pending = 0;
static volatile unsigned char meta_busy = 0;
static volatile unsigned short meta_prev_seq;
static volatile unsigned char meta_prev_csum0;
static volatile unsigned char meta_prev_csum1;
static volatile unsigned char meta_prev_counts;
static volatile unsigned char meta_prev_tags;
static volatile unsigned char meta_prev_marker = 0;
volatile unsigned char aio_dbg[10];
//The tier's frame in passes of aio_crc_run, five bytes each (100, 150 or
//200); a half-buffer is half as many.
static volatile unsigned char crc_frame_passes = 750 / 5;

//The frame checksum goes through the XMEGA's CRC unit by its I/O interface:
//CRC-16, polynomial 0x1021, started from 0, and the host is sent the low
//byte.  It was the XOR of the bytes up to firmware 0x0011.  An XOR takes two
//values on a quiet input, because an even number of equal bytes cancels and
//what is left is whether an odd or an even number of samples had the other
//of two neighbouring values.  The iso6 host aligns its six streams by this
//checksum and had one bit a frame to do it with on a quiet input; a CRC of
//the same bytes takes all 256 values as soon as two frames differ at all.
//
//aio_crc_run feeds the unit a run of bytes.  It is written out in assembly
//so that its timing is the same in every build: 4 cycles a byte (read 2,
//write to the unit 2) and 3 to close the pass, 23 cycles for five bytes,
//where the XOR loop took 7 cycles a byte.  Those five bytes are 20 bus
//cycles in a row, which is why a pass is not longer: a generator's DMA
//channel can wait out about 24 (see BUS_GAP in globals.h).
static void aio_crc_run(volatile unsigned char *p, unsigned char passes)
{
	unsigned char t;
	__asm__ __volatile__ (
		"1:\n\t"
		"ld %[t], %a[p]+\n\t" "sts %[din], %[t]\n\t"
		"ld %[t], %a[p]+\n\t" "sts %[din], %[t]\n\t"
		"ld %[t], %a[p]+\n\t" "sts %[din], %[t]\n\t"
		"ld %[t], %a[p]+\n\t" "sts %[din], %[t]\n\t"
		"ld %[t], %a[p]+\n\t" "sts %[din], %[t]\n\t"
		"dec %[n]\n\t"
		"brne 1b\n\t"
		: [p] "+e" (p), [n] "+r" (passes), [t] "=&r" (t)
		: [din] "i" (&CRC.DATAIN)
		: "memory"
	);
}

static unsigned char aio_frame_csum(unsigned char state)
{
	//Checksum of the payload the host would receive for double-buffer half
	//`state`, over its bytes in the order the host receives them:
	// - iso6 in modes <5 sends two half-buffers (one per analog channel),
	//   the first channel's on endpoints 1-3 and the second's on 4-6
	// - everything else sends one contiguous PACKET_SIZE half
	//The meta packets carry the checksum of BOTH halves; whichever half a
	//frame was armed from, the host can match it, and a frame overwritten
	//mid-flight by the ADC/DMA loop matches neither.
	//The sizes are read once: they are volatile (set per tier).
	const unsigned short frame = PACKET_SIZE, half = HALFPACKET_SIZE;
	const unsigned char passes = crc_frame_passes;
	unsigned char c;
	CRC.CTRL = CRC_RESET_RESET0_gc;
	CRC.CTRL = CRC_SOURCE_IO_gc;
	if((active_transport == TRANSPORT_ISO6) && (global_mode < 5)){
		aio_crc_run(&isoBuf[state * half], passes >> 1);
		aio_crc_run(&isoBuf[frame + state * half], passes >> 1);
	}
	else{
		aio_crc_run(&isoBuf[state * frame], passes);
	}
	c = CRC.CHECKSUM0;
	CRC.STATUS = CRC_BUSY_bm;
	return c;
}
#endif

//The EEPROM page that holds the bootloader-request flag (byte 0), read and
//written in place by eeprom_safe_read() and eeprom_safe_write().
volatile unsigned char eeprom_flag_page[EEPROM_PAGE_SIZE];

void jump_to_bootloader(){
	void(* start_bootloader)(void) = (void (*)(void))((BOOT_SECTION_START + ATMEL_DFU_OFFSET)>>1);
	EIND = BOOT_SECTION_START>>17;
	start_bootloader();
}

int main(void){	
	eeprom_safe_read();
	//Enter the bootloader only on the exact flag value written by vendor
	//request 0xa7.  A DFU chip erase leaves EEPROM at 0xff, which the old
	//truthiness check treated as "bootloader requested" - that is why every
	//firmware update used to need two launches (the first boot jumped
	//straight back into the bootloader while scrubbing the byte).
	if(1 == eeprom_flag_page[0]){
			unsigned char clear_tries;
			//Verify the flag really cleared before entering the bootloader;
			//jumping with the write uncommitted leaves the flag set, so the
			//next app boot bounces straight back into the bootloader (the
			//old "have to launch twice" bug).
			for(clear_tries = 0; clear_tries < 3; clear_tries++){
				eeprom_flag_page[0] = 0;
				eeprom_safe_write();
				eeprom_safe_read();
				if(0 == eeprom_flag_page[0]){
					break;
				}
			}
			jump_to_bootloader();
	}
	
	irq_initialize_vectors();
	cpu_irq_enable();
//	sysclk_init();	
	tiny_calibration_init();
		
	board_init();
	udc_start();
	tiny_dac_setup();
	tiny_dma_setup();
	tiny_adc_setup(0);
	tiny_adc_pid_setup();
	tiny_adc_ch1setup(12);
	tiny_timer_setup();
	tiny_uart_setup();
	tiny_spi_setup();
	tiny_dig_setup();
			
	//USARTC0.DATA = 0x55;
	//asm("nop");
	


	strcpy(uds.header, "debug123");
	
	while (true) {
			asm("nop");
			asm("nop");
			asm("nop");
			asm("nop");
			asm("nop");
			asm("nop");
			asm("nop");
			asm("nop");
			asm("nop");
			asm("nop");
			asm("nop");
			asm("nop");
			asm("nop");
			asm("nop");
			if(modeChanged){
				//Clear the flag BEFORE applying: tiny_dma_set_mode_X waits up
				//to 1ms for its start phase, and a SET_INTERFACE arriving in
				//that time asks for the mode to be built again (the DMA phase
				//depends on the transport).  Clearing after the switch would
				//swallow that and leave the acquisition phase built for the
				//wrong transport.  The flag and the mode are taken together,
				//so a request between the two cannot be half seen.
				unsigned char mode;
				irqflags_t flags = cpu_irq_save();
				modeChanged = 0;
				mode = futureMode;
				cpu_irq_restore(flags);
				switch(mode){
					case 0:
					tiny_dma_set_mode_0();
					break;
					case 1:
					tiny_dma_set_mode_1();
					break;
					case 2:
					tiny_dma_set_mode_2();
					break;
					case 3:
					tiny_dma_set_mode_3();
					break;
					case 4:
					tiny_dma_set_mode_4();
					break;
					case 5:
					tiny_dma_set_mode_5();
					break;
					case 6:
					tiny_dma_set_mode_6();
					break;
					case 7:
					tiny_dma_set_mode_7();
					break;
				}
				tiny_adc_dma_rebuilt();
			}
	}
}

//CALLBACKS:
void main_suspend_action(void)
{
	return;
}

void main_resume_action(void)
{
	return;
}

#ifdef AIO_INTERFACE
static void main_aio_bulk_send(void);

//A frame that missed its SOF may still be sent until bulk_late_limit_us
//into the frame (see bulk_tail): in tiers 500 and 750 its head must start on
//the wire before the ADC starts rewriting the half at ~SOF+800us, leaving
//the host 100us to start pulling (700us); in tier 1000 the first 8 packets
//must be out by then, about 420us at full rate (300us).

//Microseconds since the last SOF: the SOF servo holds TC_CALI (24000
//counts per frame) at 12000 when each SOF arrives.
static unsigned short aio_us_since_sof(void)
{
	unsigned short cnt = TC_CALI.CNT;
	return ((cnt >= 12000) ? (cnt - 12000) : (cnt + 12000)) / 24;
}

static void main_aio_bulk_kick(void)
{
	//Called at every SOF, when a new frame is ready.  If the previous
	//frame is still draining (a slow link, such as a full-speed device
	//behind a USB 2.0 hub's transaction translator), don't skip this one:
	//bulk_tail_callback sends it as soon as the pipe is free.  Skipping
	//turned any lateness into losing every other frame.
	aio_seq++;
	if (bulk_busy) {
		bulk_pending = 1;
		return;
	}
	main_aio_bulk_send();
}

// The existing CRC work spans many sample periods but less than a DMA
// block. It separates the two reads without a delay loop or a new interrupt.
static inline unsigned char aio_progress(unsigned short before2, unsigned short before3)
{
    const unsigned short after2 = DMA.CH2.TRFCNT;
    const unsigned short after3 = DMA.CH3.TRFCNT;
    return aio_dma_status(global_mode, before2, before3, after2, after3);
}

static void main_aio_bulk_send(void)
{
	//Send the newest complete frame, numbered with the current aio_seq.
	unsigned short i;
	unsigned char csum;
	unsigned char sent_buffer;
	bulk_pending = 0;
	if (global_mode >= 5) {
		//Modes 6/7 run the DMA as a free-running circular buffer that is
		//not phase-locked to the USB frame, so the fixed halves tear
		//(measured ~50% checksum failures).  Bulk has no fixed framing:
		//send a rolling window of the PACKET_SIZE bytes the DMA just
		//finished writing, which is stable for the next full frame.  The
		//Modes 6/7 run the DMA as one free-running 2000-byte circular
		//buffer.  The calibration servo phase-locks the write position at
		//SOF (median TRFCNT 533: 467 bytes into a half), so the half the
		//writer is NOT currently in is safe for another 533us: the
		//transmitter, starting by then, stays ahead of the writer
		//re-entering that half (a byte a microsecond).
		unsigned short written = BUFFER_SIZE - DMA.CH2.TRFCNT;
		unsigned char safe_half;
		if (written > BUFFER_SIZE) written = 0; //TRFCNT mid-reload
		safe_half = (written < PACKET_SIZE) ? 1 : 0;
		sent_buffer = safe_half;
		bulk_payload_ptr = &isoBuf[safe_half * PACKET_SIZE];
		bulk_seg1_len = bulk_head_len;
		bulk_seg2_len = 0;
	} else {
		//Modes 0-4: the SOF handler toggles usb_state BEFORE this kick
		//runs, and the DMA re-arm ISR (firing just before SOF at servo
		//lock) has already pointed the ADC writer at the post-toggle
		//usb_state half - confirmed by the DMA snapshot in the header:
		//the writer sits in the usb_state half on ~100% of frames.
		//Transmit the OTHER half (the one the writer just finished),
		//matching the pre-toggle arming parity of the iso transports,
		//which measure 100% clean under load.  Transmitting usb_state's
		//half means racing the writer through the very bytes being
		//sent; a quiet DC input masks that from the checksum (new bytes
		//== old bytes), which is how it survived testing.
		unsigned char tx_half = usb_state ^ 1;
		sent_buffer = tx_half;
		bulk_payload_ptr = &isoBuf[tx_half * PACKET_SIZE];
		bulk_seg1_len = bulk_head_len;
		bulk_seg2_len = 0;
	}
	//Start the head on the wire first, then build the tail behind it: the
	//head takes at least 5 packet times, and its completion callback (at
	//this same interrupt level) only runs after this function returns.
	bulk_busy = 1;
	if (!udd_ep_run(UDI_AIO_EP_BULK_IN, false, (uint8_t *)bulk_payload_ptr, bulk_seg1_len, bulk_payload_callback)) {
		bulk_busy = 0;
		return;
	}
	const unsigned short before2 = DMA.CH2.TRFCNT;
	const unsigned short before3 = DMA.CH3.TRFCNT;
	//The tail: the rest of the payload, copied before the ADC comes back
	//to it, then the header.  The checksum covers exactly the bytes sent,
	//in the order they are read here: the tail's first, because their copy
	//cannot wait, then the head's.  The host sums a bulk frame in that
	//order.  The sizes and pointers are read once: reloading the volatile
	//tier sizes on every byte made this copy too slow for the SOF interrupt
	//at tiers 750 and 1000.
	CRC.CTRL = CRC_RESET_RESET0_gc;
	CRC.CTRL = CRC_SOURCE_IO_gc;
	{
		const unsigned short frame = PACKET_SIZE, head = bulk_head_len;
		volatile unsigned char *src = bulk_payload_ptr;
		volatile unsigned char *dst = bulk_tail;
		volatile unsigned char *from = src + head;
		for (i = frame - head; i; i--) {
			unsigned char b = *from++;
			*dst++ = b;
			CRC.DATAIN = b;
		}
		for (i = head; i; i--) {
			CRC.DATAIN = *src++;
		}
	}
	csum = CRC.CHECKSUM0;
	CRC.STATUS = CRC_BUSY_bm;
	volatile unsigned char *bulk_hdr = &bulk_tail[PACKET_SIZE - bulk_head_len];
	bulk_hdr[0] = AIO_HDR_MAGIC0;
	bulk_hdr[1] = AIO_HDR_MAGIC1_BULK | aio_progress(before2, before3);
	bulk_hdr[2] = aio_seq & 0xff;
	bulk_hdr[3] = (aio_seq >> 8) & 0xff;
	BUS_GAP();
	bulk_hdr[4] = PACKET_SIZE & 0xff;
	bulk_hdr[5] = (PACKET_SIZE >> 8) & 0xff;
	bulk_hdr[6] = csum;
	BUS_GAP();
	//The gain tag of the buffer being sent and the counts that go with it
	//(see tiny_adc.h), read together so a switch cannot fall between them.
	{
		irqflags_t flags = cpu_irq_save();
		bulk_hdr[7] = acq_switch_n1 | (acq_switch_n2 << 4);
		bulk_hdr[8] = sent_buffer ? acq_tag[1] : acq_tag[0];
		cpu_irq_restore(flags);
	}
	//Diagnostic snapshot of the acquisition DMA state at kick time, in
	//otherwise-unused pad bytes.  The host can correlate checksum failures
	//with where the ADC write pointer actually was relative to the half
	//being transmitted.
	bulk_hdr[9] = DMA.CH2.DESTADDR0;
	BUS_GAP();
	bulk_hdr[10] = DMA.CH2.DESTADDR1;
	bulk_hdr[11] = DMA.CH2.TRFCNTL;
	bulk_hdr[12] = DMA.CH2.TRFCNTH;
	BUS_GAP();
	bulk_hdr[13] = DMA.CH3.DESTADDR0;
	bulk_hdr[14] = DMA.CH3.DESTADDR1;
	BUS_GAP();
	bulk_hdr[15] = DMA.CH3.TRFCNTL;
	bulk_hdr[16] = DMA.CH3.TRFCNTH;
	BUS_GAP();
}

static void main_aio_meta_fill_and_arm(udd_ep_id_t meta_ep)
{
	//Arm the meta endpoint with the header describing the frame currently
	//on the wire (latched at this frame's SOF); it transmits next frame,
	//giving the lag-1 semantics the host expects.  The buffer is only
	//written here, never while a transfer is pending.
	iso_meta_buf[0] = AIO_HDR_MAGIC0;
	iso_meta_buf[1] = meta_prev_marker;
	iso_meta_buf[2] = meta_prev_seq & 0xff;
	BUS_GAP();
	iso_meta_buf[3] = (meta_prev_seq >> 8) & 0xff;
	iso_meta_buf[4] = meta_prev_csum0;
	BUS_GAP();
	iso_meta_buf[5] = meta_prev_csum1;
	iso_meta_buf[6] = meta_prev_tags;
	BUS_GAP();
	iso_meta_buf[7] = meta_prev_counts;
	meta_busy = 1;
	if (!udd_ep_run(meta_ep, false, (uint8_t *)iso_meta_buf, sizeof(iso_meta_buf), meta_callback)) {
		meta_busy = 0;
		aio_dbg[1] |= 0x80;
	}
}

static void main_aio_meta_kick(udd_ep_id_t meta_ep)
{
	//Latch this frame's header; the meta endpoint re-arms itself from its
	//completion callback (once per frame).  Arming from here is only the
	//backstop for a broken chain (failed re-arm, first frame after enable).
	aio_seq++;
	meta_prev_seq = aio_seq;
	const unsigned short before2 = DMA.CH2.TRFCNT;
	const unsigned short before3 = DMA.CH3.TRFCNT;
	meta_prev_csum0 = aio_frame_csum(0);
	meta_prev_csum1 = aio_frame_csum(1);
	{
		//Read together, so a switch cannot fall between them.
		irqflags_t flags = cpu_irq_save();
		meta_prev_counts = acq_switch_n1 | (acq_switch_n2 << 4);
		meta_prev_tags = acq_tag[0] | (acq_tag[1] << 4);
		cpu_irq_restore(flags);
	}
	// Keep the observation with the two CRCs until the lagged meta goes out.
	// A zero marker means no frame has been latched since SET_INTERFACE.
	meta_prev_marker = AIO_HDR_MAGIC1_META | aio_progress(before2, before3);
	if (!meta_busy) {
		main_aio_meta_fill_and_arm(meta_ep);
	}
}

void bulk_tail_callback(udd_ep_status_t status, iram_size_t nb_transfered, udd_ep_id_t ep)
{
	aio_dbg[4]++;
	bulk_busy = 0;
	if (status == UDD_EP_TRANSFER_OK && bulk_pending) {
		if (aio_us_since_sof() < bulk_late_limit_us) {
			main_aio_bulk_send();
		} else {
			//Too late: the ADC would overwrite this frame on the wire.
			//Drop it; the next SOF sends a fresh one.
			bulk_pending = 0;
		}
	}
}

void bulk_payload_callback(udd_ep_status_t status, iram_size_t nb_transfered, udd_ep_id_t ep)
{
	aio_dbg[5]++;
	if (status != UDD_EP_TRANSFER_OK) {
		bulk_busy = 0;
		return;
	}
	if (bulk_seg2_len) {
		unsigned short len = bulk_seg2_len;
		bulk_seg2_len = 0;
		if (!udd_ep_run(UDI_AIO_EP_BULK_IN, false, (uint8_t *)&isoBuf[0], len, bulk_payload_callback)) {
			bulk_busy = 0;
		}
		return;
	}
	if (!udd_ep_run(UDI_AIO_EP_BULK_IN, false, (uint8_t *)bulk_tail, bulk_tail_len, bulk_tail_callback)) {
		bulk_busy = 0;
	}
}

void meta_callback(udd_ep_status_t status, iram_size_t nb_transfered, udd_ep_id_t ep)
{
	aio_dbg[3]++;
	meta_busy = 0;
	if (status != UDD_EP_TRANSFER_OK) {
		return;
	}
	//Immediately re-arm for the next frame with the currently latched
	//header.  Waiting for the next SOF instead would lose every other
	//frame when the host polls this endpoint late in the frame.
	if (meta_prev_marker) {
		main_aio_meta_fill_and_arm(ep);
	}
}
#endif

#ifdef AIO_INTERFACE
//The repeating regimes have no interrupt as each frame buffer begins, so the
//buffer the ADC is writing is tagged here with the gain it is being written
//at, except the buffer a gain switch began (tiny_adc_switch_body), whose tag
//stands until the writer has moved on.  SOF is phase-locked about half a
//frame away from the buffer boundaries; interrupts are off for the few
//cycles all the same, so a switch cannot land between the read and the write.
static inline void main_acq_tag_upkeep(void)
{
	if(!tiny_dma_acq_repeats()) return;
	irqflags_t flags = cpu_irq_save();
	unsigned char w = (DMA.CH2.TRFCNT < tiny_dma_acq_half_bytes()) ? 1 : 0;
	if(w != acq_switched_buffer){
		acq_switched_buffer = ACQ_NO_SWITCH;
		acq_set_tag(w, adc_gain_code);
	}
	cpu_irq_restore(flags);
}
#endif

void main_sof_action(void)
{
	#ifdef SINGLE_ENDPOINT_INTERFACE
	switch(global_mode){
		case 0:
		tiny_dma_loop_mode_0();
		break;
		case 1:
		tiny_dma_loop_mode_1();
		break;
		case 2:
		tiny_dma_loop_mode_2();
		break;
		case 3:
		tiny_dma_loop_mode_3();
		break;
		case 4:
		tiny_dma_loop_mode_4();
		break;
		case 6:
		tiny_dma_loop_mode_6();
		break;
		case 7:
		tiny_dma_loop_mode_7();
		break;
		default:
		break;
	}
	#endif

	uds.trfcntL0 = DMA.CH2.TRFCNTL;
	uds.trfcntH0 = DMA.CH2.TRFCNTH;	
	BUS_GAP();
	uds.trfcntL1 = DMA.CH3.TRFCNTL;
	uds.trfcntH1 = DMA.CH3.TRFCNTH;
	BUS_GAP();
	uds.counterL = TC_CALI.CNTL;
	uds.counterH = TC_CALI.CNTH;
	BUS_GAP();
	if((DMA.CH2.TRFCNT > 325) && (DMA.CH2.TRFCNT < 425)){
		currentTrfcnt = DMA.CH2.TRFCNT;
		asm("nop");
	}
	if(firstFrame){
		tiny_calibration_first_sof();
		firstFrame = 0;
		tcinit = 1;
		return;
	}
	else{
		if(tcinit){
			if(calibration_values_found == 0x03){
				tiny_calibration_maintain();
				tiny_calibration_layer2();
			} else tiny_calibration_find_values();
			/*if(debug_divider == DEBUG_DIVISION){
				debug_divider = 0;
				cntCnt[cntCntCnt] = DMA.CH2.TRFCNT;
				if(cntCntCnt == (CNT_CNT_MAX - 1)){
					cntCntCnt = 0;
				}
				else cntCntCnt++;
			}
			else debug_divider++;*/
		}
	}
	
	if(debugOnNextEnd){
		currentTrfcnt = DMA.CH2.TRFCNT;
		debugOnNextEnd = 0;
	}
	#if defined(AIO_INTERFACE)
		//iso6, and iso1 in modes 6 and 7, send the half the DMA has finished,
		//found from where it is now.  iso1 in modes 0-2 alternates: the
		//acquisition DMA's block interrupt starts each block in the half
		//usb_state does not name, so the two stay in step.  In modes 6 and 7
		//the DMA runs free over both halves and nothing ties it to usb_state:
		//alternating sent the half being written in about half of all
		//sessions, and every frame of such a session was torn (bulk picks its
		//half from the DMA in these modes for the same reason).
		if((active_transport == TRANSPORT_ISO6) || ((active_transport == TRANSPORT_ISO1) && (global_mode >= 5))){
			if(global_mode < 5){
				usb_state = (DMA.CH2.TRFCNT < HALFPACKET_SIZE) ? 1 : 0;
			}
			else{
				usb_state = (DMA.CH2.TRFCNT < PACKET_SIZE) ? 1 : 0;
			}
		}
		else{
			usb_state = !usb_state;
		}
		main_acq_tag_upkeep();
		if(main_b_vendor_enable){
			switch(active_transport){
				case TRANSPORT_BULK:
					main_aio_bulk_kick();
					break;
				case TRANSPORT_ISO6:
					main_aio_meta_kick(UDI_AIO_EP_ISO6_META);
					break;
				case TRANSPORT_ISO1:
					main_aio_meta_kick(UDI_AIO_EP_ISO1_META);
					break;
			}
		}
	#elif !defined(SINGLE_ENDPOINT_INTERFACE)
		if(global_mode < 5){
			usb_state = (DMA.CH2.TRFCNT < HALFPACKET_SIZE) ? 1 : 0;
		}
		else{
			usb_state = (DMA.CH2.TRFCNT < PACKET_SIZE) ? 1 : 0;
		}
	#else
		usb_state = !usb_state;
	#endif

	return;
}

bool main_vendor_enable(void)
{
#ifdef AIO_INTERFACE
	//Classic entry point (vendor request 0xaa): re-arm whatever transport
	//the host has selected via SET_INTERFACE.
	return main_aio_rearm();
#else
	main_b_vendor_enable = true;
	firstFrame = 1;
	udd_ep_run(0x81, false, (uint8_t *)&isoBuf[0], 125, iso_callback);
	#ifndef SINGLE_ENDPOINT_INTERFACE
	udd_ep_run(0x82, false, (uint8_t *)&isoBuf[125], 125, iso_callback);
	udd_ep_run(0x83, false, (uint8_t *)&isoBuf[250], 125, iso_callback);
	udd_ep_run(0x84, false, (uint8_t *)&isoBuf[375], 125, iso_callback);
	udd_ep_run(0x85, false, (uint8_t *)&isoBuf[500], 125, iso_callback);
	udd_ep_run(0x86, false, (uint8_t *)&isoBuf[625], 125, iso_callback);
	#endif
	return true;
#endif
}

void main_vendor_disable(void)
{
	main_b_vendor_enable = false;
}

#ifdef AIO_INTERFACE
static void main_aio_arm_endpoints(void)
{
	unsigned char i;
	aio_seq = 0;
	meta_prev_marker = 0;
	meta_busy = 0;
	aio_dbg[1] = 0;
	aio_dbg[2] = 0;
	aio_dbg[3] = 0;
	aio_dbg[4] = 0;
	aio_dbg[5] = 0;
	switch(active_transport){
		case TRANSPORT_ISO6:
			//Buffer 0's slices; after this the transfer-complete interrupt
			//re-arms each endpoint itself (udd_interrupt_tc, usb_device.c),
			//with the same layout.
			for(i = 0; i < 6; i++){
				unsigned short start = (i % 3) * iso6_slice_bytes;
				if(i > 2) start += (global_mode < 5) ? PACKET_SIZE : HALFPACKET_SIZE;
				udd_ep_abort(0x81 + i); //clear any stale job
				if(!udd_ep_run(0x81 + i, false, (uint8_t *)&isoBuf[start], iso6_slice_bytes, iso_callback)){
					aio_dbg[1] |= (1 << i);
				}
			}
			udd_ep_abort(UDI_AIO_EP_ISO6_META);
			break;
		case TRANSPORT_ISO1:
			udd_ep_abort(UDI_AIO_EP_ISO1_IN);
			if(!udd_ep_run(UDI_AIO_EP_ISO1_IN, false, (uint8_t *)&isoBuf[0], PACKET_SIZE, iso_callback)){
				aio_dbg[1] |= 0x01;
			}
			udd_ep_abort(UDI_AIO_EP_ISO1_META);
			break;
		case TRANSPORT_BULK:
			//Frames are queued from the SOF handler once the pipe is idle.
			udd_ep_abort(UDI_AIO_EP_BULK_IN);
			bulk_busy = 0;
			bulk_pending = 0;
			break;
	}
}

//Alternate setting 1, 2 or 3 of a transport interface: tier 500, 750 or
//1000 (see globals.h and bulk_tail).  Runs in the USB interrupt before the
//stream starts; the acquisition is rebuilt for the new sizes right after
//(tiny_dma_apply_transport), so the first frames of a stream can be torn.
static void main_aio_set_tier(uint8_t alt)
{
	switch(alt){
		case 1:
			acq_tier = ACQ_TIER_500;
			acq_frame_bytes = 500;
			crc_frame_passes = 500 / 5;
			iso6_slice_bytes = 84;
			bulk_head_len = 192;
			bulk_tail_len = 384;
			bulk_late_limit_us = 700;
			break;
		case 2:
			acq_tier = ACQ_TIER_750;
			acq_frame_bytes = 750;
			crc_frame_passes = 750 / 5;
			iso6_slice_bytes = 125;
			bulk_head_len = 320;
			bulk_tail_len = 448;
			bulk_late_limit_us = 700;
			break;
		case 3:
			acq_tier = ACQ_TIER_1000;
			acq_frame_bytes = 1000;
			crc_frame_passes = 1000 / 5;
			iso6_slice_bytes = 168;
			bulk_head_len = 960;
			bulk_tail_len = 64;
			bulk_late_limit_us = 300;
			break;
	}
	acq_half_bytes = acq_frame_bytes / 2;
	tiny_adc_tier_changed();
	tiny_uart_set_rate();
}

bool main_aio_iface_enable(uint8_t iface, uint8_t alt)
{
	switch(iface){
		case UDI_AIO_IFACE_ISO6: active_transport = TRANSPORT_ISO6; break;
		case UDI_AIO_IFACE_ISO1: active_transport = TRANSPORT_ISO1; break;
		case UDI_AIO_IFACE_BULK: active_transport = TRANSPORT_BULK; break;
		default: return false;
	}
	main_aio_set_tier(alt);
	//The DMA regime (repeat vs. single-shot, block length, priority) depends
	//on the transport, so rebuild the current acquisition mode under it.
	tiny_dma_apply_transport();
	main_b_vendor_enable = true;
	firstFrame = 1;
	main_aio_arm_endpoints();
	return true;
}

void main_aio_iface_disable(uint8_t iface)
{
	//Ignore stale disables from an interface that is not the active one
	//(the host may bounce alternate settings while switching transports).
	switch(iface){
		case UDI_AIO_IFACE_ISO6: if(active_transport != TRANSPORT_ISO6) return; break;
		case UDI_AIO_IFACE_ISO1: if(active_transport != TRANSPORT_ISO1) return; break;
		case UDI_AIO_IFACE_BULK: if(active_transport != TRANSPORT_BULK) return; break;
		default: return;
	}
	active_transport = TRANSPORT_NONE;
	main_b_vendor_enable = false;
	bulk_busy = 0;
	bulk_pending = 0;
}

bool main_aio_rearm(void)
{
	if(active_transport == TRANSPORT_NONE){
		return false;
	}
	firstFrame = 1;
	main_aio_arm_endpoints();
	return true;
}
#endif

bool main_setup_out_received(void)
{
	return 1;
}

bool main_setup_in_received(void)
{
	return true;
}

void iso_callback(udd_ep_status_t status, iram_size_t nb_transfered, udd_ep_id_t ep){
	#if defined(AIO_INTERFACE)
		aio_dbg[2]++;
		if (status != UDD_EP_TRANSFER_OK) {
			//Aborted (endpoint freed on an alt-setting change): do NOT
			//re-arm, or the job is left busy forever and the next
			//SET_INTERFACE cannot start the stream.
			return;
		}
		//iso6 data endpoints never get here with a completed transfer: once
		//armed they are re-armed by the transfer-complete interrupt itself
		//(usb_device.c), and their job only ends when it is aborted.
		if(active_transport == TRANSPORT_ISO1){
			udd_ep_run(UDI_AIO_EP_ISO1_IN, false, (uint8_t *)&isoBuf[usb_state * PACKET_SIZE], PACKET_SIZE, iso_callback);
		}
		return;
	#elif !defined(SINGLE_ENDPOINT_INTERFACE)
		unsigned short offset = (ep - 0x81) * 125;
		if (global_mode < 5){
			if(ep > 0x83) offset += 375; //Shift from range [375, 750]  to [750, 1125]  Don't do this in modes 6 and 7 because they use 750 byte long sub-buffers.
			udd_ep_run(ep, false, (uint8_t *)&isoBuf[usb_state * HALFPACKET_SIZE + offset], 125, iso_callback);
		}
		else{
			udd_ep_run(ep, false, (uint8_t *)&isoBuf[usb_state * PACKET_SIZE + offset], 125, iso_callback);
		}
		return;
	#else
		udd_ep_run(0x81, false, (uint8_t *)&isoBuf[usb_state * PACKET_SIZE], PACKET_SIZE, iso_callback);
	#endif
}
