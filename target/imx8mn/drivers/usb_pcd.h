#pragma once
#include "drivers/stm32xx.h"
#include <stdint.h>

// A USB device driver for the i.MX8MN's USB OTG1 (ChipIdea device controller), with the API of ST's HAL PCD: the
// subset the ST USB Device Library's low-level interface (usbd_conf.cc) and its classes use. So MP1's and MP2's
// usbd_conf.cc and USB classes run on it nearly unchanged.
//
// How it differs from ST's HAL (DWC2):
// - The controller does DMA, from queue heads (dQH) and transfer descriptors (dTD) in memory. They're in the handle,
//   so the handle must be in memory the controller can reach and that's not cached (or kept coherent): .dma_nc. Data
//   buffers must be reachable by the controller too (not in the M7's TCMs), and coherent: usbd_conf.cc bounces them.
// - One transfer per endpoint at a time, of up to 16KB.
// - Endpoint 0 moves one packet per transfer, as the DWC2 HAL does: the USB Device Library splits control transfers
//   into packets, and sends the zero-length packets.
// - Setup packets arrive in the queue head (no need to arm endpoint 0 for them).
// - The speed is only known once the bus reset ends: HAL_PCD_PortSpeedCallback() reports it (Init.speed).
//
// clocks, PHY and controller reset: HAL_PCD_MspInit(), which calls mdrivlib::UsbOtg1::init() (drivers/usb_otg.hh).

#ifdef __cplusplus
extern "C" {
#endif

#ifndef UNUSED
#define UNUSED(X) (void)X // (ST's HAL has it, and ST's USB library uses it)
#endif

#ifndef MDRIVLIB_HAL_STATUS_DEFINED
#define MDRIVLIB_HAL_STATUS_DEFINED // (usb_pcd.h and usb_hcd.h both have it)
typedef enum { HAL_OK = 0, HAL_ERROR = 1, HAL_BUSY = 2, HAL_TIMEOUT = 3 } HAL_StatusTypeDef;
#endif

#define PCD_SPEED_HIGH 0U
#define PCD_SPEED_FULL 2U
#define PCD_PHY_UTMI 1U

#define PCD_NUM_EP 8U // the controller's (DCCPARAMS.DEN)

#ifndef EP_TYPE_CTRL
#define EP_TYPE_CTRL 0U
#define EP_TYPE_ISOC 1U
#define EP_TYPE_BULK 2U
#define EP_TYPE_INTR 3U
#endif

typedef struct {
	uint32_t speed;	  // PCD_SPEED_HIGH: allow high speed. After a bus reset: the speed the host chose.
	uint32_t ep0_mps; // endpoint 0's max packet size (64)
	uint32_t Sof_enable;
	uint32_t phy_itface;
} PCD_InitTypeDef;

typedef struct {
	uint8_t num;
	uint8_t is_in;
	uint8_t is_stall;
	uint8_t type;
	uint32_t maxpacket;
	uint8_t *xfer_buff;	 // the current (or last) transfer's buffer
	uint32_t xfer_len;	 // its length
	uint32_t xfer_count; // what was moved
	uint8_t busy;		 // a transfer is queued
} PCD_EPTypeDef;

// ChipIdea endpoint queue head (64 bytes, in an array aligned to 2KB: OUT then IN for each endpoint)
typedef struct {
	volatile uint32_t caps;
	volatile uint32_t current_dtd;
	volatile uint32_t next_dtd;
	volatile uint32_t token;
	volatile uint32_t buffer[5];
	uint32_t reserved;
	volatile uint32_t setup[2];
	uint32_t pad[4];
} PCD_dQH;

// ChipIdea transfer descriptor (32 bytes, aligned to 32)
typedef struct {
	volatile uint32_t next_dtd;
	volatile uint32_t token;
	volatile uint32_t buffer[5];
	uint32_t reserved;
} PCD_dTD;

typedef struct {
	PCD_dQH dqh[PCD_NUM_EP * 2] __attribute__((aligned(2048)));
	PCD_dTD dtd[PCD_NUM_EP * 2] __attribute__((aligned(32)));

	USB_Type *Instance;
	PCD_InitTypeDef Init;
	PCD_EPTypeDef IN_ep[PCD_NUM_EP];
	PCD_EPTypeDef OUT_ep[PCD_NUM_EP];
	uint32_t Setup[12]; // the last setup packet (the first 8 bytes)
	uint8_t suspended;
	void *pData; // the USB Device Library's handle
} PCD_HandleTypeDef;

HAL_StatusTypeDef HAL_PCD_Init(PCD_HandleTypeDef *hpcd);
HAL_StatusTypeDef HAL_PCD_DeInit(PCD_HandleTypeDef *hpcd);
HAL_StatusTypeDef HAL_PCD_Start(PCD_HandleTypeDef *hpcd);
HAL_StatusTypeDef HAL_PCD_Stop(PCD_HandleTypeDef *hpcd);
void HAL_PCD_IRQHandler(PCD_HandleTypeDef *hpcd);

HAL_StatusTypeDef HAL_PCD_SetAddress(PCD_HandleTypeDef *hpcd, uint8_t address);
HAL_StatusTypeDef HAL_PCD_EP_Open(PCD_HandleTypeDef *hpcd, uint8_t ep_addr, uint16_t ep_mps, uint8_t ep_type);
HAL_StatusTypeDef HAL_PCD_EP_Close(PCD_HandleTypeDef *hpcd, uint8_t ep_addr);
HAL_StatusTypeDef HAL_PCD_EP_Receive(PCD_HandleTypeDef *hpcd, uint8_t ep_addr, uint8_t *pBuf, uint32_t len);
HAL_StatusTypeDef HAL_PCD_EP_Transmit(PCD_HandleTypeDef *hpcd, uint8_t ep_addr, uint8_t *pBuf, uint32_t len);
uint32_t HAL_PCD_EP_GetRxCount(PCD_HandleTypeDef const *hpcd, uint8_t ep_addr);
HAL_StatusTypeDef HAL_PCD_EP_SetStall(PCD_HandleTypeDef *hpcd, uint8_t ep_addr);
HAL_StatusTypeDef HAL_PCD_EP_ClrStall(PCD_HandleTypeDef *hpcd, uint8_t ep_addr);
HAL_StatusTypeDef HAL_PCD_EP_Flush(PCD_HandleTypeDef *hpcd, uint8_t ep_addr);

// Callbacks (weak defaults do nothing)
void HAL_PCD_MspInit(PCD_HandleTypeDef *hpcd);
void HAL_PCD_MspDeInit(PCD_HandleTypeDef *hpcd);
void HAL_PCD_SetupStageCallback(PCD_HandleTypeDef *hpcd);
void HAL_PCD_DataOutStageCallback(PCD_HandleTypeDef *hpcd, uint8_t epnum);
void HAL_PCD_DataInStageCallback(PCD_HandleTypeDef *hpcd, uint8_t epnum);
void HAL_PCD_SOFCallback(PCD_HandleTypeDef *hpcd);
void HAL_PCD_ResetCallback(PCD_HandleTypeDef *hpcd);
void HAL_PCD_PortSpeedCallback(PCD_HandleTypeDef *hpcd);
void HAL_PCD_SuspendCallback(PCD_HandleTypeDef *hpcd);
void HAL_PCD_ResumeCallback(PCD_HandleTypeDef *hpcd);

#ifdef __cplusplus
}
#endif
