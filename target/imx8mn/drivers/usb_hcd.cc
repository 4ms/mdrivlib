#include "drivers/usb_hcd.h"
#include "drivers/cache.hh"
#include "drivers/usb_otg.hh"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>

// See usb_hcd.h. References: the EHCI specification (rev 1.0), the i.MX8MN Reference Manual's USB chapter, and
// Linux's drivers/usb/host/ehci-*.c (ChipIdea is a "TDI" EHCI: the root port has its own transaction translator, so
// full and low speed devices are reached with split transactions, and the port reports their speed).

namespace
{
// Queue head (EHCI 3.6). 48 bytes, aligned to 32: padded to 64.
struct alignas(32) QH {
	volatile uint32_t horiz_link;
	volatile uint32_t ep_char;
	volatile uint32_t ep_caps;
	volatile uint32_t current_qtd;
	// The transfer overlay
	volatile uint32_t next_qtd;
	volatile uint32_t alt_next_qtd;
	volatile uint32_t token;
	volatile uint32_t buffer[5];
	uint32_t pad[4];
};
static_assert(sizeof(QH) == 64);

// Queue element transfer descriptor (EHCI 3.5)
struct alignas(32) QTD {
	volatile uint32_t next_qtd;
	volatile uint32_t alt_next_qtd;
	volatile uint32_t token;
	volatile uint32_t buffer[5];
};
static_assert(sizeof(QTD) == 32);

constexpr uint32_t FrameListSize = 8; // the smallest the controller allows: every entry is the same anyway

// The controller's memory. Not cached (.noncachable). The frame list and the bounce buffers need 4KB alignment.
struct alignas(4096) Pool {
	uint32_t framelist[FrameListSize];
	QH async_head;
	QH qh[HCD_NUM_CHANNELS];
	QTD qtd[HCD_NUM_CHANNELS][HCD_MAX_QTDS];
	// Where an IN transfer's qTDs go on a short packet (their alternate next qTD): never active, so the queue stops
	// there, and the rest of the transfer's qTDs aren't used. (Else the next packets the device sends, e.g. a mass
	// storage device's status, would be taken as more of the data.)
	QTD stop_qtd;
	alignas(4096) uint8_t bounce[HCD_NUM_CHANNELS][HCD_BOUNCE_SIZE];
};
__attribute__((section(".noncachable"))) Pool pool;

// Link pointers
constexpr uint32_t T = 1u;			// terminate
constexpr uint32_t TypeQH = 1u << 1; // horizontal link to a QH

uint32_t qh_link(const QH &qh) {
	return reinterpret_cast<uint32_t>(&qh) | TypeQH;
}

// QH endpoint characteristics
constexpr uint32_t QH_RL_Shift = 28;
constexpr uint32_t QH_C = 1u << 27; // a full or low speed control endpoint
constexpr uint32_t QH_MPS_Shift = 16;
constexpr uint32_t QH_H = 1u << 15;	  // head of the reclamation list
constexpr uint32_t QH_DTC = 1u << 14; // data toggle from the qTD
constexpr uint32_t QH_EPS_Shift = 12; // 0: full, 1: low, 2: high speed
constexpr uint32_t QH_EP_Shift = 8;
// QH endpoint capabilities
constexpr uint32_t QH_Mult_Shift = 30;
constexpr uint32_t QH_Port_Shift = 23;
constexpr uint32_t QH_HubAddr_Shift = 16;
constexpr uint32_t QH_CMask_Shift = 8;

// qTD token
constexpr uint32_t TD_DT = 1u << 31;
constexpr uint32_t TD_Bytes_Shift = 16;
constexpr uint32_t TD_Bytes_Mask = 0x7FFFu << TD_Bytes_Shift;
constexpr uint32_t TD_IOC = 1u << 15;
constexpr uint32_t TD_CErr_Shift = 10;
constexpr uint32_t TD_PID_Shift = 8;
constexpr uint32_t TD_Active = 1u << 7;
constexpr uint32_t TD_Halted = 1u << 6;
constexpr uint32_t TD_BufferErr = 1u << 5;
constexpr uint32_t TD_Babble = 1u << 4;
constexpr uint32_t TD_XactErr = 1u << 3;

enum Pid : uint8_t { PidOut = 0, PidIn = 1, PidSetup = 2 };

// USBCMD's frame list size: FS2 (bit 15) and FS1:0 (bits 3:2). 0b111: 8 entries.
constexpr uint32_t USBCMD_FS_Mask = (1u << 15) | (3u << 2);
constexpr uint32_t USBCMD_FS_8 = (1u << 15) | (3u << 2);

// PORTSC1's write-1-to-clear bits, kept out of read-modify-writes
constexpr uint32_t PortW1C = USB_PORTSC1_CSC_MASK | USB_PORTSC1_PEC_MASK | USB_PORTSC1_OCC_MASK;

constexpr uint32_t Interrupts = USB_USBINTR_UE_MASK | USB_USBINTR_UEE_MASK | USB_USBINTR_PCE_MASK |
								USB_USBINTR_SEE_MASK | USB_USBINTR_TIE0_MASK;

void write_portsc(USB_Type *usb, uint32_t set, uint32_t clear = 0) {
	usb->PORTSC1 = ((usb->PORTSC1 & ~PortW1C) & ~clear) | set;
}

bool wait_for(auto cond, uint32_t timeout_ms) {
	auto start = HAL_GetTick();
	while (!cond()) {
		if (HAL_GetTick() - start > timeout_ms)
			return false;
	}
	return true;
}

// The library's speed (HCD_DEVICE_SPEED_*) -> the QH's EPS field
uint32_t eps(uint8_t speed) {
	return speed == HCD_DEVICE_SPEED_HIGH ? 2 : speed == HCD_DEVICE_SPEED_LOW ? 1 : 0;
}

///// Schedules

bool async_enabled(USB_Type *usb) {
	return usb->USBCMD & USB_USBCMD_ASE_MASK;
}

void link_async(QH &qh) {
	qh.horiz_link = pool.async_head.horiz_link;
	__DSB();
	pool.async_head.horiz_link = qh_link(qh);
	__DSB();
}

// Unlinks a QH, and makes sure the controller isn't still using it (the async advance doorbell)
void unlink_async(USB_Type *usb, QH &qh) {
	auto target = qh_link(qh);
	QH *prev = &pool.async_head;
	while (prev->horiz_link != target) {
		auto next = prev->horiz_link & ~0x1Fu;
		if (next == reinterpret_cast<uint32_t>(&pool.async_head))
			return; // not linked
		prev = reinterpret_cast<QH *>(next);
	}
	prev->horiz_link = qh.horiz_link;
	__DSB();

	if (async_enabled(usb) && !(usb->USBSTS & USB_USBSTS_HCH_MASK)) {
		usb->USBSTS = USB_USBSTS_AAI_MASK;
		usb->USBCMD = usb->USBCMD | USB_USBCMD_IAA_MASK;
		if (!wait_for([=] { return usb->USBSTS & USB_USBSTS_AAI_MASK; }, 10))
			printf("USB host: async advance doorbell timed out\n");
		usb->USBSTS = USB_USBSTS_AAI_MASK;
	}
}

// Interrupt QHs: one chain, which every frame list entry starts
void link_periodic(QH &qh) {
	qh.horiz_link = pool.framelist[0];
	__DSB();
	for (auto &entry : pool.framelist)
		entry = qh_link(qh);
	__DSB();
}

void unlink_periodic(QH &qh) {
	auto target = qh_link(qh);
	if (pool.framelist[0] == target) {
		for (auto &entry : pool.framelist)
			entry = qh.horiz_link;
	} else {
		auto link = pool.framelist[0];
		while (!(link & T)) {
			auto *prev = reinterpret_cast<QH *>(link & ~0x1Fu);
			if (prev->horiz_link == target) {
				prev->horiz_link = qh.horiz_link;
				break;
			}
			link = prev->horiz_link;
		}
	}
	__DSB();
	// The controller may have fetched it for this frame
	HAL_Delay(2);
}

void unlink(HCD_HandleTypeDef *hhcd, uint8_t ch) {
	auto &hc = hhcd->hc[ch];
	if (!hc.is_open)
		return;
	if (hc.ep_type == EP_TYPE_INTR)
		unlink_periodic(pool.qh[ch]);
	else
		unlink_async(hhcd->Instance, pool.qh[ch]);
	hc.is_open = 0;
	hc.busy = 0;
}

///// Transfers

uint32_t num_packets(uint32_t bytes, uint32_t mps) {
	return bytes == 0 ? 1 : (bytes + mps - 1) / mps;
}

// The controller can reach all of DDR, but not the M7's TCMs (or, from here, anything else below DDR)
bool dma_reachable(const void *p) {
	return reinterpret_cast<uintptr_t>(p) >= 0x40000000;
}

uint32_t qtd_len(uint32_t xfer_len, unsigned k) {
	auto start = k * HCD_QTD_MAX_BYTES;
	return xfer_len > start ? std::min<uint32_t>(xfer_len - start, HCD_QTD_MAX_BYTES) : 0;
}

// Whether the pipe's transfer is over: all its qTDs done, or one that halted (an error or stall) or got a short
// packet (IN). count: the bytes moved. token, end: the token and index of the qTD that ended it.
bool transfer_done(const HCD_HCTypeDef &hc, uint8_t ch, uint32_t &count, uint32_t &token, unsigned &end) {
	count = 0;
	token = 0;
	end = 0;
	for (unsigned k = 0; k < hc.num_qtds; k++) {
		token = pool.qtd[ch][k].token;
		end = k;
		if (token & TD_Active)
			return false;
		auto len = qtd_len(hc.xfer_len, k);
		auto remaining = (token & TD_Bytes_Mask) >> TD_Bytes_Shift;
		count += len > remaining ? len - remaining : 0;
		if ((token & TD_Halted) || remaining)
			return true;
	}
	return true;
}

// A qTD halts after three transaction errors in a row on one packet (a CRC error, a timeout: e.g. noise, or a device
// busy for too long). The packets before it are done, so the qTD is started again from that packet, with the data
// toggle it stopped at, a few times before the transfer fails.
constexpr uint8_t MaxXactResumes = 3;

bool resume_after_xact_error(HCD_HandleTypeDef *hhcd, uint8_t ch, uint32_t token, unsigned k) {
	auto &hc = hhcd->hc[ch];
	if (!(token & TD_Halted) || !(token & TD_XactErr) || (token & TD_Babble) || hc.xact_resumes >= MaxXactResumes)
		return false;
	hc.xact_resumes++;

	auto len = qtd_len(hc.xfer_len, k);
	auto remaining = (token & TD_Bytes_Mask) >> TD_Bytes_Shift;
	auto addr = reinterpret_cast<uint32_t>(hc.dma_buff) + k * HCD_QTD_MAX_BYTES + (len - remaining);
	printf("USB host: pipe %u: transaction error at byte %lu of %lu, resuming\n",
		   ch,
		   (unsigned long)(k * HCD_QTD_MAX_BYTES + len - remaining),
		   (unsigned long)hc.xfer_len);

	auto &td = pool.qtd[ch][k];
	td.buffer[0] = addr;
	for (unsigned i = 1; i < 5; i++)
		td.buffer[i] = (addr & ~0xFFFu) + i * 0x1000;
	td.token = (token & (TD_DT | TD_IOC | (3u << TD_PID_Shift))) | (remaining << TD_Bytes_Shift) |
			   (3u << TD_CErr_Shift) | TD_Active;
	__DSB();

	auto &qh = pool.qh[ch];
	qh.next_qtd = reinterpret_cast<uint32_t>(&td);
	qh.alt_next_qtd = T;
	qh.token = 0;
	__DSB();
	return true;
}

void complete(HCD_HandleTypeDef *hhcd, uint8_t ch, uint32_t count, uint32_t token) {
	auto &hc = hhcd->hc[ch];
	hc.busy = 0;

	if (token & TD_Halted) {
		hc.xfer_count = 0;
		if (token & (TD_Babble | TD_XactErr | TD_BufferErr)) {
			hc.state = (token & TD_Babble) ? HC_BBLERR : HC_XACTERR;
			printf("USB host: pipe %u: transfer failed (qTD token %08lx)\n", ch, (unsigned long)token);
			// The library's mass storage class waits out an error on a bulk pipe (until its read or write times out,
			// seconds later), but recovers from a stall: it clears the endpoint's halt (and the data toggles)
			hc.urb_state = hc.ep_type == EP_TYPE_BULK ? URB_STALL : URB_ERROR;
		} else {
			hc.state = HC_STALL;
			hc.urb_state = URB_STALL;
		}

	} else {
		hc.xfer_count = count;
		if (hc.data_pid == PidIn && count) {
			// Drop what the cache holds of the buffer the controller wrote (see SubmitRequest)
			if (hc.dma_buff != pool.bounce[ch])
				mdrivlib::SystemCache::invalidate_dcache_by_range(hc.dma_buff, count);
			// The library asked for it somewhere else (bounced, or it asked again with another buffer)
			if (hc.xfer_buff && hc.xfer_buff != hc.dma_buff)
				std::memcpy(hc.xfer_buff, hc.dma_buff, count);
		}

		// The next data toggle: each packet flips it (control transfers set theirs: see SubmitRequest)
		if (!hc.is_ctrl_data && hc.data_pid != PidSetup) {
			auto flips = num_packets(hc.data_pid == PidIn ? count : hc.xfer_len, hc.max_packet) & 1;
			if (hc.data_pid == PidIn)
				hc.toggle_in ^= flips;
			else
				hc.toggle_out ^= flips;
		}

		hc.state = HC_XFRC;
		hc.urb_state = URB_DONE;
	}

	HAL_HCD_HC_NotifyURBChange_Callback(hhcd, ch, hc.urb_state);
}

void handle_completions(HCD_HandleTypeDef *hhcd) {
	for (uint8_t ch = 0; ch < HCD_NUM_CHANNELS; ch++) {
		auto &hc = hhcd->hc[ch];
		uint32_t count, token;
		unsigned end;
		if (hc.is_open && hc.busy && transfer_done(hc, ch, count, token, end) &&
			!resume_after_xact_error(hhcd, ch, token, end))
			complete(hhcd, ch, count, token);
	}
}

void handle_port_change(HCD_HandleTypeDef *hhcd) {
	auto *usb = hhcd->Instance;
	auto portsc = usb->PORTSC1;

	if (portsc & USB_PORTSC1_CSC_MASK) {
		write_portsc(usb, USB_PORTSC1_CSC_MASK);
		if (portsc & USB_PORTSC1_CCS_MASK) {
			HAL_HCD_Connect_Callback(hhcd);
		} else {
			HAL_HCD_PortDisabled_Callback(hhcd);
			HAL_HCD_Disconnect_Callback(hhcd);
		}
	}

	// (Set only when the port is disabled by an error, not when a reset enables it: see HAL_HCD_ResetPort())
	if (portsc & USB_PORTSC1_PEC_MASK) {
		write_portsc(usb, USB_PORTSC1_PEC_MASK);
		if (!(portsc & USB_PORTSC1_PE_MASK))
			HAL_HCD_PortDisabled_Callback(hhcd);
	}

	if (portsc & USB_PORTSC1_OCC_MASK)
		write_portsc(usb, USB_PORTSC1_OCC_MASK);
}

} // namespace

extern "C" {

HAL_StatusTypeDef HAL_HCD_Init(HCD_HandleTypeDef *hhcd) {
	if (!hhcd || !hhcd->Instance)
		return HAL_ERROR;

	// Clocks, PHY, and the controller's reset, in host mode
	HAL_HCD_MspInit(hhcd);

	auto *usb = hhcd->Instance;

	std::memset(&pool, 0, offsetof(Pool, bounce));
	pool.stop_qtd.next_qtd = T;
	pool.stop_qtd.alt_next_qtd = T;
	for (auto &hc : hhcd->hc)
		hc = {};
	hhcd->ms_ticks = 0;

	// The async schedule's head: always there, never does anything (halted), and marks the end of a pass (H)
	auto &head = pool.async_head;
	head.horiz_link = qh_link(head);
	head.ep_char = QH_H;
	head.next_qtd = T;
	head.alt_next_qtd = T;
	head.token = TD_Halted;

	for (auto &entry : pool.framelist)
		entry = T;
	__DSB();

	usb->ASYNCLISTADDR = reinterpret_cast<uint32_t>(&head);
	usb->PERIODICLISTBASE = reinterpret_cast<uint32_t>(pool.framelist);

	// 8-entry frame list. Interrupt threshold: 1 microframe.
	usb->USBCMD = (usb->USBCMD & ~(USBCMD_FS_Mask | USB_USBCMD_ITC_MASK)) | USBCMD_FS_8 | USB_USBCMD_ITC(1);

	// Port power (VBUS itself is switched elsewhere: see usb_hcd.h)
	write_portsc(usb, USB_PORTSC1_PP_MASK);

	// A 1ms timer for the library (HAL_HCD_SOF_Callback): the controller's GPTIMER0 counts microseconds
	usb->GPTIMER0LD = 1000 - 1;
	usb->GPTIMER0CTRL = USB_GPTIMER0CTRL_GPTRUN_MASK | USB_GPTIMER0CTRL_GPTRST_MASK | USB_GPTIMER0CTRL_GPTMODE_MASK;

	usb->USBSTS = usb->USBSTS; // clear
	usb->USBINTR = Interrupts;

	return HAL_OK;
}

HAL_StatusTypeDef HAL_HCD_DeInit(HCD_HandleTypeDef *hhcd) {
	HAL_HCD_Stop(hhcd);
	hhcd->Instance->USBINTR = 0;
	hhcd->Instance->GPTIMER0CTRL = 0;
	HAL_HCD_MspDeInit(hhcd);
	return HAL_OK;
}

HAL_StatusTypeDef HAL_HCD_Start(HCD_HandleTypeDef *hhcd) {
	auto *usb = hhcd->Instance;
	usb->USBCMD = usb->USBCMD | USB_USBCMD_RS_MASK | USB_USBCMD_ASE_MASK | USB_USBCMD_PSE_MASK;
	wait_for([=] { return (usb->USBSTS & (USB_USBSTS_AS_MASK | USB_USBSTS_PS_MASK)) ==
						  (USB_USBSTS_AS_MASK | USB_USBSTS_PS_MASK); },
			 10);

	// A device already attached doesn't make a connect change: report it
	if (usb->PORTSC1 & USB_PORTSC1_CCS_MASK)
		HAL_HCD_Connect_Callback(hhcd);

	return HAL_OK;
}

HAL_StatusTypeDef HAL_HCD_Stop(HCD_HandleTypeDef *hhcd) {
	auto *usb = hhcd->Instance;
	usb->USBCMD = usb->USBCMD & ~(USB_USBCMD_RS_MASK | USB_USBCMD_ASE_MASK | USB_USBCMD_PSE_MASK);
	wait_for([=] { return usb->USBSTS & USB_USBSTS_HCH_MASK; }, 10);
	for (auto &hc : hhcd->hc) {
		hc.is_open = 0;
		hc.busy = 0;
	}

	// The channels are closed without unlinking their QHs: empty the schedules (the controller has stopped using
	// them), or opening a channel again (after HAL_HCD_Start) would link its QH a second time, into a loop
	for (auto &entry : pool.framelist)
		entry = T;
	pool.async_head.horiz_link = qh_link(pool.async_head);
	__DSB();
	return HAL_OK;
}

// The controller ends the reset by itself (after 50ms), and enables the port if a high speed handshake or a full or
// low speed device follows. (Called from the library's state machine, in the main loop.)
HAL_StatusTypeDef HAL_HCD_ResetPort(HCD_HandleTypeDef *hhcd) {
	auto *usb = hhcd->Instance;

	write_portsc(usb, USB_PORTSC1_PR_MASK, USB_PORTSC1_PE_MASK);
	if (!wait_for([=] { return !(usb->PORTSC1 & USB_PORTSC1_PR_MASK); }, 100)) {
		write_portsc(usb, 0, USB_PORTSC1_PR_MASK);
		wait_for([=] { return !(usb->PORTSC1 & USB_PORTSC1_PR_MASK); }, 10);
	}
	// Let the port settle (and the high speed chirp end) before the library talks to the device
	wait_for([=] { return usb->PORTSC1 & USB_PORTSC1_PE_MASK; }, 20);
	HAL_Delay(10);

	if (usb->PORTSC1 & USB_PORTSC1_PE_MASK)
		HAL_HCD_PortEnabled_Callback(hhcd);
	else
		printf("USB host: port not enabled after reset (PORTSC1 %08lx)\n", (unsigned long)usb->PORTSC1);

	return HAL_OK;
}

void HAL_HCD_IRQHandler(HCD_HandleTypeDef *hhcd) {
	auto *usb = hhcd->Instance;

	auto status = usb->USBSTS & usb->USBINTR;
	usb->USBSTS = status;

	if (status & USB_USBSTS_TI0_MASK) {
		hhcd->ms_ticks = hhcd->ms_ticks + 1;
		HAL_HCD_SOF_Callback(hhcd);
	}

	if (status & USB_USBSTS_PCI_MASK)
		handle_port_change(hhcd);

	if (status & (USB_USBSTS_UI_MASK | USB_USBSTS_UEI_MASK))
		handle_completions(hhcd);

	if (status & USB_USBSTS_SEI_MASK)
		printf("USB host: system error (a DMA access failed)\n");
}

uint32_t HAL_HCD_GetCurrentFrame(HCD_HandleTypeDef *hhcd) {
	return (hhcd->Instance->FRINDEX >> 3) & 0x7FF;
}

uint32_t HAL_HCD_GetCurrentSpeed(HCD_HandleTypeDef *hhcd) {
	// PSPD: 0 full, 1 low, 2 high speed
	switch ((hhcd->Instance->PORTSC1 & USB_PORTSC1_PSPD_MASK) >> USB_PORTSC1_PSPD_SHIFT) {
		case 2:
			return HCD_DEVICE_SPEED_HIGH;
		case 1:
			return HCD_DEVICE_SPEED_LOW;
		default:
			return HCD_DEVICE_SPEED_FULL;
	}
}

HAL_StatusTypeDef HAL_HCD_HC_Init(HCD_HandleTypeDef *hhcd,
								  uint8_t ch_num,
								  uint8_t epnum,
								  uint8_t dev_address,
								  uint8_t speed,
								  uint8_t ep_type,
								  uint16_t mps) {
	// The root port's transaction translator: hub address 0, port 1
	return HAL_HCD_HC_InitTT(hhcd, ch_num, epnum, dev_address, speed, ep_type, mps, 0, 1);
}

HAL_StatusTypeDef HAL_HCD_HC_InitTT(HCD_HandleTypeDef *hhcd,
									uint8_t ch_num,
									uint8_t epnum,
									uint8_t dev_address,
									uint8_t speed,
									uint8_t ep_type,
									uint16_t mps,
									uint8_t tt_hub_addr,
									uint8_t tt_port) {
	if (ch_num >= HCD_NUM_CHANNELS)
		return HAL_ERROR;
	if (ep_type == EP_TYPE_ISOC) {
		printf("USB host: isochronous endpoints aren't supported\n");
		return HAL_ERROR;
	}

	// The library opens a pipe again to change its address or max packet size: take the QH out of the schedule
	// while we change it
	unlink(hhcd, ch_num);

	auto &hc = hhcd->hc[ch_num];
	hc = {};
	hc.ch_num = ch_num;
	hc.ep_num = epnum & 0x7F;
	hc.ep_is_in = (epnum & 0x80) ? 1 : 0;
	hc.dev_addr = dev_address;
	hc.speed = speed;
	hc.ep_type = ep_type;
	hc.max_packet = mps;
	hc.urb_state = URB_IDLE;
	hc.state = HC_IDLE;

	bool high_speed = speed == HCD_DEVICE_SPEED_HIGH;
	bool periodic = ep_type == EP_TYPE_INTR;

	auto &qh = pool.qh[ch_num];
	uint32_t nak_reload = (high_speed && !periodic) ? 4 : 0;
	qh.ep_char = (nak_reload << QH_RL_Shift) | ((ep_type == EP_TYPE_CTRL && !high_speed) ? QH_C : 0) |
				 (uint32_t(mps) << QH_MPS_Shift) | QH_DTC | (eps(speed) << QH_EPS_Shift) |
				 (uint32_t(hc.ep_num) << QH_EP_Shift) | dev_address;

	uint32_t caps = 1u << QH_Mult_Shift;
	if (!high_speed)
		caps |= (uint32_t(tt_port) << QH_Port_Shift) | (uint32_t(tt_hub_addr) << QH_HubAddr_Shift);
	if (periodic) {
		caps |= 0x01; // S-mask: start in microframe 0 of every frame
		if (!high_speed)
			caps |= 0x1Cu << QH_CMask_Shift; // complete-splits in microframes 2-4
	}
	qh.ep_caps = caps;

	qh.current_qtd = 0;
	qh.next_qtd = T;
	qh.alt_next_qtd = T;
	qh.token = 0;
	for (auto &b : qh.buffer)
		b = 0;

	if (periodic)
		link_periodic(qh);
	else
		link_async(qh);

	hc.is_open = 1;
	return HAL_OK;
}

HAL_StatusTypeDef HAL_HCD_HC_Halt(HCD_HandleTypeDef *hhcd, uint8_t ch_num) {
	if (ch_num >= HCD_NUM_CHANNELS)
		return HAL_ERROR;
	unlink(hhcd, ch_num);
	hhcd->hc[ch_num].state = HC_HALTED;
	return HAL_OK;
}

HAL_StatusTypeDef HAL_HCD_HC_SubmitRequest(HCD_HandleTypeDef *hhcd,
										   uint8_t ch_num,
										   uint8_t direction,
										   uint8_t ep_type,
										   uint8_t token,
										   uint8_t *pbuff,
										   uint16_t length,
										   uint8_t do_ping) {
	UNUSED(do_ping); // the controller pings by itself
	if (ch_num >= HCD_NUM_CHANNELS)
		return HAL_ERROR;

	auto &hc = hhcd->hc[ch_num];
	if (!hc.is_open)
		return HAL_ERROR;

	if (hc.busy) {
		// Asking again for the same IN transfer (e.g. polling an interrupt endpoint): the one queued stands
		if (direction == 1 && token == 1 && hc.data_pid == PidIn && !hc.is_ctrl_data) {
			hc.xfer_buff = pbuff;
			return HAL_OK;
		}
		printf("USB host: pipe %u is busy\n", ch_num);
		return HAL_BUSY;
	}

	uint8_t pid = token == 0 ? PidSetup : direction ? PidIn : PidOut;
	bool is_ctrl = ep_type == EP_TYPE_CTRL;

	// Straight to or from the library's buffer, or through the bounce buffer (see usb_hcd.h)
	bool direct = ep_type == EP_TYPE_BULK && length >= HCD_DIRECT_MIN_BYTES && dma_reachable(pbuff);
	if (!direct && length > HCD_BOUNCE_SIZE) {
		printf("USB host: pipe %u: a %u byte transfer from %p is too big\n", ch_num, unsigned(length), (void *)pbuff);
		length = HCD_BOUNCE_SIZE;
	}

	// Control: the setup stage is DATA0, the data and status stages start with DATA1
	uint32_t toggle = is_ctrl ? (pid != PidSetup) : (pid == PidIn ? hc.toggle_in : hc.toggle_out);

	hc.xfer_buff = pbuff;
	hc.dma_buff = direct ? pbuff : pool.bounce[ch_num];
	hc.xfer_len = length;
	hc.xfer_count = 0;
	hc.num_qtds = uint8_t(num_packets(length, HCD_QTD_MAX_BYTES));
	hc.xact_resumes = 0;
	hc.data_pid = pid;
	hc.is_ctrl_data = is_ctrl && pid != PidSetup;
	hc.urb_state = URB_IDLE;
	hc.state = HC_IDLE;

	if (direct) {
		// OUT: the data must be in memory (with a write-through cache, it is already). IN: nothing of the buffer may
		// be left in the cache to be written back over the data (complete() drops what the cache reads meanwhile).
		if (pid == PidIn)
			mdrivlib::SystemCache::clean_and_invalidate_dcache_by_range(pbuff, length);
		else
			mdrivlib::SystemCache::clean_dcache_by_range(pbuff, length);
	} else if (pid != PidIn && length) {
		std::memcpy(hc.dma_buff, pbuff, length);
	}

	// The qTDs: each a whole number of packets, so each one's starting data toggle follows from the one before's
	auto *qtds = pool.qtd[ch_num];
	auto addr = reinterpret_cast<uint32_t>(hc.dma_buff);
	for (unsigned k = 0; k < hc.num_qtds; k++) {
		auto &td = qtds[k];
		auto len = qtd_len(length, k);
		bool last = k + 1 == hc.num_qtds;

		td.next_qtd = last ? T : reinterpret_cast<uint32_t>(&qtds[k + 1]);
		td.alt_next_qtd = pid == PidIn ? reinterpret_cast<uint32_t>(&pool.stop_qtd) : T;
		td.buffer[0] = addr;
		for (unsigned i = 1; i < 5; i++)
			td.buffer[i] = (addr & ~0xFFFu) + i * 0x1000;
		td.token = (toggle ? TD_DT : 0) | (len << TD_Bytes_Shift) | (last ? TD_IOC : 0) | (3u << TD_CErr_Shift) |
				   (uint32_t(pid) << TD_PID_Shift) | TD_Active;

		addr += len;
		toggle ^= num_packets(len, hc.max_packet) & 1;
	}
	__DSB();
	hc.busy = 1;

	// The QH is idle (and maybe halted, after a stall or error): point its overlay at the new qTD
	auto &qh = pool.qh[ch_num];
	qh.next_qtd = reinterpret_cast<uint32_t>(&qtds[0]);
	qh.alt_next_qtd = T;
	qh.token = 0;
	__DSB();

	return HAL_OK;
}

HCD_URBStateTypeDef HAL_HCD_HC_GetURBState(HCD_HandleTypeDef const *hhcd, uint8_t chnum) {
	return hhcd->hc[chnum].urb_state;
}

HCD_HCStateTypeDef HAL_HCD_HC_GetState(HCD_HandleTypeDef const *hhcd, uint8_t chnum) {
	return hhcd->hc[chnum].state;
}

uint32_t HAL_HCD_HC_GetXferCount(HCD_HandleTypeDef const *hhcd, uint8_t chnum) {
	return hhcd->hc[chnum].xfer_count;
}

__attribute__((weak)) void HAL_HCD_MspInit(HCD_HandleTypeDef *) {
	mdrivlib::UsbOtg1::init(mdrivlib::UsbOtg1::Role::Host);
}
__attribute__((weak)) void HAL_HCD_MspDeInit(HCD_HandleTypeDef *) {
	mdrivlib::UsbOtg1::deinit();
}
__attribute__((weak)) void HAL_HCD_SOF_Callback(HCD_HandleTypeDef *) {
}
__attribute__((weak)) void HAL_HCD_Connect_Callback(HCD_HandleTypeDef *) {
}
__attribute__((weak)) void HAL_HCD_Disconnect_Callback(HCD_HandleTypeDef *) {
}
__attribute__((weak)) void HAL_HCD_PortEnabled_Callback(HCD_HandleTypeDef *) {
}
__attribute__((weak)) void HAL_HCD_PortDisabled_Callback(HCD_HandleTypeDef *) {
}
__attribute__((weak)) void HAL_HCD_HC_NotifyURBChange_Callback(HCD_HandleTypeDef *, uint8_t, HCD_URBStateTypeDef) {
}

} // extern "C"
