#include "drivers/usb_pcd.h"
#include <cstdio>
#include <cstring>

// See usb_pcd.h. References: the i.MX8MN Reference Manual's USB chapter (the ChipIdea device controller's
// "Device Operational Model"), and Linux's drivers/usb/chipidea/udc.c.

namespace
{
// dQH capabilities
constexpr uint32_t QH_IOS = 1u << 15; // interrupt on setup (endpoint 0 OUT)
constexpr uint32_t QH_MPS_Shift = 16;
constexpr uint32_t QH_ZLT = 1u << 29; // no automatic zero-length packets: the classes send them
constexpr uint32_t QH_MULT_Shift = 30;

// dTD
constexpr uint32_t TD_TERMINATE = 1u;
constexpr uint32_t TD_ACTIVE = 1u << 7;
constexpr uint32_t TD_HALTED = 1u << 6;
constexpr uint32_t TD_BUFFER_ERR = 1u << 5;
constexpr uint32_t TD_TRANSACTION_ERR = 1u << 3;
constexpr uint32_t TD_ERRORS = TD_HALTED | TD_BUFFER_ERR | TD_TRANSACTION_ERR;
constexpr uint32_t TD_IOC = 1u << 15;
constexpr uint32_t TD_BYTES_Shift = 16;
constexpr uint32_t TD_BYTES_Mask = 0x7FFFu << TD_BYTES_Shift;
constexpr uint32_t MaxTransfer = 16 * 1024; // 5 pages of 4KB, the first one partial

// ENDPTCTRL type fields
constexpr uint32_t RXT_Shift = 2;
constexpr uint32_t TXT_Shift = 18;

// ENDPTPRIME/FLUSH/STAT/COMPLETE: OUT endpoints in the low half, IN in the high half
constexpr uint32_t ep_bit(uint8_t num, bool is_in) {
	return is_in ? (1u << (16 + num)) : (1u << num);
}

constexpr unsigned qh_index(uint8_t num, bool is_in) {
	return num * 2 + (is_in ? 1 : 0);
}

constexpr uint32_t Interrupts = USB_USBINTR_UE_MASK | USB_USBINTR_UEE_MASK | USB_USBINTR_PCE_MASK |
								USB_USBINTR_URE_MASK | USB_USBINTR_SLE_MASK | USB_USBINTR_SEE_MASK;

PCD_EPTypeDef &ep_of(PCD_HandleTypeDef *hpcd, uint8_t ep_addr) {
	auto num = ep_addr & 0x7F;
	return (ep_addr & 0x80) ? hpcd->IN_ep[num] : hpcd->OUT_ep[num];
}

void flush(USB_Type *usb, uint32_t bits) {
	do {
		usb->ENDPTFLUSH = bits;
		while (usb->ENDPTFLUSH & bits)
			;
	} while (usb->ENDPTSTAT & bits);
}

void flush_all(PCD_HandleTypeDef *hpcd) {
	flush(hpcd->Instance, 0xFFFFFFFF);
	for (auto &ep : hpcd->IN_ep)
		ep.busy = 0;
	for (auto &ep : hpcd->OUT_ep)
		ep.busy = 0;
}

void start_transfer(PCD_HandleTypeDef *hpcd, PCD_EPTypeDef &ep, uint8_t *buf, uint32_t len) {
	auto *usb = hpcd->Instance;
	auto idx = qh_index(ep.num, ep.is_in);

	// Endpoint 0: one packet at a time (see usb_pcd.h)
	if (ep.num == 0 && len > ep.maxpacket)
		len = ep.maxpacket;
	if (len > MaxTransfer) {
		printf("USB: EP%u %s transfer of %u bytes is too big\n", ep.num, ep.is_in ? "IN" : "OUT", unsigned(len));
		len = MaxTransfer;
	}

	ep.xfer_buff = buf;
	ep.xfer_len = len;
	ep.xfer_count = 0;
	ep.busy = 1;

	auto &td = hpcd->dtd[idx];
	auto addr = reinterpret_cast<uint32_t>(buf);
	td.next_dtd = TD_TERMINATE;
	td.token = (len << TD_BYTES_Shift) | TD_IOC | TD_ACTIVE;
	td.buffer[0] = addr;
	for (unsigned i = 1; i < 5; i++)
		td.buffer[i] = (addr & ~0xFFFu) + i * 0x1000;

	auto &qh = hpcd->dqh[idx];
	qh.next_dtd = reinterpret_cast<uint32_t>(&td);
	qh.token = qh.token & ~(TD_ACTIVE | TD_HALTED);

	__DSB();
	usb->ENDPTPRIME = ep_bit(ep.num, ep.is_in);
}

// Drop an endpoint's queued transfer, so another can replace it
void replace_queued(PCD_HandleTypeDef *hpcd, PCD_EPTypeDef &ep) {
	flush(hpcd->Instance, ep_bit(ep.num, ep.is_in));
	ep.busy = 0;
}

// A transfer is done (or was cut short by a short packet): how much it moved
void finish_transfer(PCD_HandleTypeDef *hpcd, PCD_EPTypeDef &ep) {
	auto &td = hpcd->dtd[qh_index(ep.num, ep.is_in)];
	auto token = td.token;
	auto remaining = (token & TD_BYTES_Mask) >> TD_BYTES_Shift;
	ep.xfer_count = ep.xfer_len > remaining ? ep.xfer_len - remaining : 0;
	ep.busy = 0;
	if (token & TD_ERRORS)
		printf("USB: EP%u %s transfer error (dTD token %08lx)\n",
			   ep.num,
			   ep.is_in ? "IN" : "OUT",
			   (unsigned long)token);
}

void handle_bus_reset(PCD_HandleTypeDef *hpcd) {
	auto *usb = hpcd->Instance;

	usb->ENDPTSETUPSTAT = usb->ENDPTSETUPSTAT;
	usb->ENDPTCOMPLETE = usb->ENDPTCOMPLETE;
	while (usb->ENDPTPRIME)
		;
	flush_all(hpcd);

	usb->DEVICEADDR = 0;
	for (unsigned i = 1; i < PCD_NUM_EP; i++)
		usb->ENDPTCTRL[i] = 0;
	for (auto &ep : hpcd->IN_ep)
		ep.is_stall = 0;
	for (auto &ep : hpcd->OUT_ep)
		ep.is_stall = 0;
	hpcd->suspended = 0;
}

void handle_setup(PCD_HandleTypeDef *hpcd) {
	auto *usb = hpcd->Instance;

	while (usb->ENDPTSETUPSTAT & 1u) {
		usb->ENDPTSETUPSTAT = 1u;

		// The tripwire: if another setup packet arrives while we copy this one, the controller clears SUTW
		auto &qh = hpcd->dqh[qh_index(0, false)];
		do {
			usb->USBCMD = usb->USBCMD | USB_USBCMD_SUTW_MASK;
			hpcd->Setup[0] = qh.setup[0];
			hpcd->Setup[1] = qh.setup[1];
		} while (!(usb->USBCMD & USB_USBCMD_SUTW_MASK));
		usb->USBCMD = usb->USBCMD & ~USB_USBCMD_SUTW_MASK;

		// Whatever endpoint 0 had queued belonged to the last control transfer
		flush(usb, ep_bit(0, false) | ep_bit(0, true));
		hpcd->IN_ep[0].busy = 0;
		hpcd->OUT_ep[0].busy = 0;
		hpcd->IN_ep[0].is_stall = 0;
		hpcd->OUT_ep[0].is_stall = 0;

		HAL_PCD_SetupStageCallback(hpcd);
	}
}

void handle_completions(PCD_HandleTypeDef *hpcd) {
	auto *usb = hpcd->Instance;

	auto complete = usb->ENDPTCOMPLETE;
	usb->ENDPTCOMPLETE = complete;

	for (uint8_t num = 0; num < PCD_NUM_EP; num++) {
		if (complete & ep_bit(num, false)) {
			auto &ep = hpcd->OUT_ep[num];
			if (ep.busy && !(hpcd->dtd[qh_index(num, false)].token & TD_ACTIVE)) {
				finish_transfer(hpcd, ep);
				HAL_PCD_DataOutStageCallback(hpcd, num);
			}
		}
		if (complete & ep_bit(num, true)) {
			auto &ep = hpcd->IN_ep[num];
			if (ep.busy && !(hpcd->dtd[qh_index(num, true)].token & TD_ACTIVE)) {
				finish_transfer(hpcd, ep);
				HAL_PCD_DataInStageCallback(hpcd, num);
			}
		}
	}
}

} // namespace

extern "C" {

HAL_StatusTypeDef HAL_PCD_Init(PCD_HandleTypeDef *hpcd) {
	if (!hpcd || !hpcd->Instance)
		return HAL_ERROR;

	// Clocks, PHY, and the controller's reset, in device mode
	HAL_PCD_MspInit(hpcd);

	auto *usb = hpcd->Instance;

	std::memset(hpcd->dqh, 0, sizeof(hpcd->dqh));
	std::memset(hpcd->dtd, 0, sizeof(hpcd->dtd));
	for (uint8_t i = 0; i < PCD_NUM_EP; i++) {
		hpcd->IN_ep[i] = {.num = i, .is_in = 1, .type = EP_TYPE_BULK};
		hpcd->OUT_ep[i] = {.num = i, .is_in = 0, .type = EP_TYPE_BULK};
	}
	hpcd->IN_ep[0].type = hpcd->OUT_ep[0].type = EP_TYPE_CTRL;
	hpcd->IN_ep[0].maxpacket = hpcd->OUT_ep[0].maxpacket = hpcd->Init.ep0_mps;
	hpcd->suspended = 0;

	// Endpoint 0's queue heads
	hpcd->dqh[qh_index(0, false)].caps = QH_IOS | QH_ZLT | (hpcd->Init.ep0_mps << QH_MPS_Shift);
	hpcd->dqh[qh_index(0, true)].caps = QH_ZLT | (hpcd->Init.ep0_mps << QH_MPS_Shift);
	for (auto &qh : hpcd->dqh)
		qh.next_dtd = TD_TERMINATE;
	__DSB();

	usb->ENDPTLISTADDR = reinterpret_cast<uint32_t>(hpcd->dqh);
	usb->DEVICEADDR = 0;

	// Interrupt as soon as something happens (no interrupt threshold)
	usb->USBCMD = usb->USBCMD & ~USB_USBCMD_ITC_MASK;

	// Full speed only, if asked
	if (hpcd->Init.speed == PCD_SPEED_FULL)
		usb->PORTSC1 = usb->PORTSC1 | USB_PORTSC1_PFSC_MASK;
	else
		usb->PORTSC1 = usb->PORTSC1 & ~USB_PORTSC1_PFSC_MASK;

	usb->USBSTS = usb->USBSTS; // clear
	usb->USBINTR = Interrupts | (hpcd->Init.Sof_enable ? USB_USBINTR_SRE_MASK : 0);

	return HAL_OK;
}

HAL_StatusTypeDef HAL_PCD_DeInit(PCD_HandleTypeDef *hpcd) {
	HAL_PCD_Stop(hpcd);
	hpcd->Instance->USBINTR = 0;
	HAL_PCD_MspDeInit(hpcd);
	return HAL_OK;
}

// Attach: pull up D+
HAL_StatusTypeDef HAL_PCD_Start(PCD_HandleTypeDef *hpcd) {
	auto *usb = hpcd->Instance;
	usb->USBCMD = usb->USBCMD | USB_USBCMD_RS_MASK;
	return HAL_OK;
}

HAL_StatusTypeDef HAL_PCD_Stop(PCD_HandleTypeDef *hpcd) {
	auto *usb = hpcd->Instance;
	usb->USBCMD = usb->USBCMD & ~USB_USBCMD_RS_MASK;
	flush_all(hpcd);
	return HAL_OK;
}

void HAL_PCD_IRQHandler(PCD_HandleTypeDef *hpcd) {
	auto *usb = hpcd->Instance;

	auto status = usb->USBSTS & usb->USBINTR;
	usb->USBSTS = status;

	if (status & USB_USBSTS_URI_MASK) {
		handle_bus_reset(hpcd);
		HAL_PCD_ResetCallback(hpcd);
	}

	if (status & USB_USBSTS_PCI_MASK) {
		auto portsc = usb->PORTSC1;
		if (!(portsc & USB_PORTSC1_PR_MASK)) {
			// The reset (and the high speed handshake) is over
			auto speed = (portsc & USB_PORTSC1_HSP_MASK) ? PCD_SPEED_HIGH : PCD_SPEED_FULL;
			if (speed != hpcd->Init.speed) {
				hpcd->Init.speed = speed;
				HAL_PCD_PortSpeedCallback(hpcd);
			}
		}
		if (hpcd->suspended && !(portsc & USB_PORTSC1_SUSP_MASK)) {
			hpcd->suspended = 0;
			HAL_PCD_ResumeCallback(hpcd);
		}
	}

	if (status & USB_USBSTS_SLI_MASK) {
		if (!hpcd->suspended) {
			hpcd->suspended = 1;
			HAL_PCD_SuspendCallback(hpcd);
		}
	}

	if (status & (USB_USBSTS_UI_MASK | USB_USBSTS_UEI_MASK)) {
		// Completions first: they may finish the last control transfer that a new setup packet follows
		handle_completions(hpcd);
		handle_setup(hpcd);
	}

	if (status & USB_USBSTS_SRI_MASK)
		HAL_PCD_SOFCallback(hpcd);

	if (status & USB_USBSTS_SEI_MASK)
		printf("USB: system error (a DMA access failed)\n");
}

// The address takes effect once the status stage (which we haven't sent yet) is done (USBADRA)
HAL_StatusTypeDef HAL_PCD_SetAddress(PCD_HandleTypeDef *hpcd, uint8_t address) {
	hpcd->Instance->DEVICEADDR = USB_DEVICEADDR_USBADR(address) | USB_DEVICEADDR_USBADRA_MASK;
	return HAL_OK;
}

HAL_StatusTypeDef HAL_PCD_EP_Open(PCD_HandleTypeDef *hpcd, uint8_t ep_addr, uint16_t ep_mps, uint8_t ep_type) {
	auto *usb = hpcd->Instance;
	auto &ep = ep_of(hpcd, ep_addr);
	auto num = ep.num;

	ep.maxpacket = ep_mps;
	ep.type = ep_type;
	ep.is_stall = 0;
	ep.busy = 0;

	if (num == 0) {
		// Always enabled. The queue heads were set up in HAL_PCD_Init(); the max packet size could change.
		hpcd->dqh[qh_index(0, false)].caps = QH_IOS | QH_ZLT | (uint32_t(ep_mps) << QH_MPS_Shift);
		hpcd->dqh[qh_index(0, true)].caps = QH_ZLT | (uint32_t(ep_mps) << QH_MPS_Shift);
		hpcd->IN_ep[0].maxpacket = hpcd->OUT_ep[0].maxpacket = ep_mps;
		return HAL_OK;
	}

	auto &qh = hpcd->dqh[qh_index(num, ep.is_in)];
	uint32_t mult = (ep_type == EP_TYPE_ISOC) ? 1 : 0;
	qh.caps = QH_ZLT | (uint32_t(ep_mps) << QH_MPS_Shift) | (mult << QH_MULT_Shift);
	qh.next_dtd = TD_TERMINATE;
	qh.token = 0;
	__DSB();

	auto ctrl = usb->ENDPTCTRL[num];
	if (ep.is_in) {
		ctrl &= ~(USB_ENDPTCTRL_TXT_MASK | USB_ENDPTCTRL_TXS_MASK);
		ctrl |= (uint32_t(ep_type) << TXT_Shift) | USB_ENDPTCTRL_TXR_MASK | USB_ENDPTCTRL_TXE_MASK;
		// The other direction mustn't be left as a control endpoint (the default type)
		if (!(ctrl & USB_ENDPTCTRL_RXE_MASK))
			ctrl = (ctrl & ~USB_ENDPTCTRL_RXT_MASK) | (EP_TYPE_BULK << RXT_Shift);
	} else {
		ctrl &= ~(USB_ENDPTCTRL_RXT_MASK | USB_ENDPTCTRL_RXS_MASK);
		ctrl |= (uint32_t(ep_type) << RXT_Shift) | USB_ENDPTCTRL_RXR_MASK | USB_ENDPTCTRL_RXE_MASK;
		if (!(ctrl & USB_ENDPTCTRL_TXE_MASK))
			ctrl = (ctrl & ~USB_ENDPTCTRL_TXT_MASK) | (EP_TYPE_BULK << TXT_Shift);
	}
	usb->ENDPTCTRL[num] = ctrl;

	return HAL_OK;
}

HAL_StatusTypeDef HAL_PCD_EP_Close(PCD_HandleTypeDef *hpcd, uint8_t ep_addr) {
	auto *usb = hpcd->Instance;
	auto &ep = ep_of(hpcd, ep_addr);
	if (ep.num == 0)
		return HAL_OK;

	if (ep.is_in)
		usb->ENDPTCTRL[ep.num] = usb->ENDPTCTRL[ep.num] & ~USB_ENDPTCTRL_TXE_MASK;
	else
		usb->ENDPTCTRL[ep.num] = usb->ENDPTCTRL[ep.num] & ~USB_ENDPTCTRL_RXE_MASK;
	flush(usb, ep_bit(ep.num, ep.is_in));
	ep.busy = 0;
	return HAL_OK;
}

HAL_StatusTypeDef HAL_PCD_EP_Receive(PCD_HandleTypeDef *hpcd, uint8_t ep_addr, uint8_t *pBuf, uint32_t len) {
	auto &ep = hpcd->OUT_ep[ep_addr & 0x7F];

	if (ep.busy) {
		// The USB Device Library arms endpoint 0 for a zero-length status packet after every IN data packet
		// (in case the host ends the data stage early): it's still armed from the last one.
		if (ep.num == 0 && len == 0 && ep.xfer_len == 0)
			return HAL_OK;
		// Otherwise, as ST's HAL does (it reprograms the endpoint): the new transfer replaces the queued one
		replace_queued(hpcd, ep);
	}

	start_transfer(hpcd, ep, pBuf, len);
	return HAL_OK;
}

// (Any endpoint number: ST's library sends endpoint 0's IN data with address 0x00)
HAL_StatusTypeDef HAL_PCD_EP_Transmit(PCD_HandleTypeDef *hpcd, uint8_t ep_addr, uint8_t *pBuf, uint32_t len) {
	auto &ep = hpcd->IN_ep[ep_addr & 0x7F];

	// As ST's HAL does (it reprograms the endpoint): a new transfer replaces a queued one. E.g. the MSC class sends a
	// status (CSW) when the host clears the IN endpoint's halt, which the host may never read.
	if (ep.busy)
		replace_queued(hpcd, ep);

	start_transfer(hpcd, ep, pBuf, len);
	return HAL_OK;
}

uint32_t HAL_PCD_EP_GetRxCount(PCD_HandleTypeDef const *hpcd, uint8_t ep_addr) {
	return hpcd->OUT_ep[ep_addr & 0x7F].xfer_count;
}

HAL_StatusTypeDef HAL_PCD_EP_SetStall(PCD_HandleTypeDef *hpcd, uint8_t ep_addr) {
	auto *usb = hpcd->Instance;
	auto &ep = ep_of(hpcd, ep_addr);

	// A stalled endpoint's queued transfer is abandoned (the host clears the halt, and the class queues a new one)
	if (ep.num != 0 && ep.busy)
		replace_queued(hpcd, ep);

	// (Endpoint 0's stall clears itself when the next setup packet arrives)
	if (ep.is_in)
		usb->ENDPTCTRL[ep.num] = usb->ENDPTCTRL[ep.num] | USB_ENDPTCTRL_TXS_MASK;
	else
		usb->ENDPTCTRL[ep.num] = usb->ENDPTCTRL[ep.num] | USB_ENDPTCTRL_RXS_MASK;
	ep.is_stall = 1;
	return HAL_OK;
}

HAL_StatusTypeDef HAL_PCD_EP_ClrStall(PCD_HandleTypeDef *hpcd, uint8_t ep_addr) {
	auto *usb = hpcd->Instance;
	auto &ep = ep_of(hpcd, ep_addr);

	// And reset the data toggle
	if (ep.is_in)
		usb->ENDPTCTRL[ep.num] = (usb->ENDPTCTRL[ep.num] & ~USB_ENDPTCTRL_TXS_MASK) | USB_ENDPTCTRL_TXR_MASK;
	else
		usb->ENDPTCTRL[ep.num] = (usb->ENDPTCTRL[ep.num] & ~USB_ENDPTCTRL_RXS_MASK) | USB_ENDPTCTRL_RXR_MASK;
	ep.is_stall = 0;
	return HAL_OK;
}

HAL_StatusTypeDef HAL_PCD_EP_Flush(PCD_HandleTypeDef *hpcd, uint8_t ep_addr) {
	auto &ep = ep_of(hpcd, ep_addr);
	flush(hpcd->Instance, ep_bit(ep.num, ep.is_in));
	ep.busy = 0;
	return HAL_OK;
}

__attribute__((weak)) void HAL_PCD_MspInit(PCD_HandleTypeDef *) {
}
__attribute__((weak)) void HAL_PCD_MspDeInit(PCD_HandleTypeDef *) {
}
__attribute__((weak)) void HAL_PCD_SetupStageCallback(PCD_HandleTypeDef *) {
}
__attribute__((weak)) void HAL_PCD_DataOutStageCallback(PCD_HandleTypeDef *, uint8_t) {
}
__attribute__((weak)) void HAL_PCD_DataInStageCallback(PCD_HandleTypeDef *, uint8_t) {
}
__attribute__((weak)) void HAL_PCD_SOFCallback(PCD_HandleTypeDef *) {
}
__attribute__((weak)) void HAL_PCD_ResetCallback(PCD_HandleTypeDef *) {
}
__attribute__((weak)) void HAL_PCD_PortSpeedCallback(PCD_HandleTypeDef *) {
}
__attribute__((weak)) void HAL_PCD_SuspendCallback(PCD_HandleTypeDef *) {
}
__attribute__((weak)) void HAL_PCD_ResumeCallback(PCD_HandleTypeDef *) {
}

} // extern "C"
