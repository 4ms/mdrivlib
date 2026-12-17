#pragma once
#include "drivers/stm32xx.h"
#include <stdint.h>

// A USB host driver for the i.MX8MN's USB OTG1 (ChipIdea, EHCI host controller with an embedded transaction
// translator), with the API of ST's HAL HCD: the subset the ST USB Host Library's low-level interface (usbh_conf.cc)
// and MP1's UsbHostManager use. So they, and MP1's MIDI and USB drive class drivers, run on it unchanged. (The
// device side is drivers/usb_pcd.h.)
//
// Each of the library's pipes ("host channels") is an EHCI queue head: control and bulk ones in the asynchronous
// schedule, interrupt ones in the periodic schedule (polled every frame). A pipe has one transfer at a time, of up to
// 64KB: a chain of up to HCD_MAX_QTDS transfer descriptors (qTDs) of HCD_QTD_MAX_BYTES each. The controller retries
// NAKs itself, so a transfer stays "idle" (URB_IDLE) until it's done: the library never sees URB_NOTREADY. Data
// toggles are tracked here (hc[].toggle_in/out), as the library expects.
//
// The queue heads, transfer descriptors, and a bounce buffer per pipe are in this driver's own non-cacheable memory
// (section .noncachable), so the handle can be anywhere. A bulk transfer of at least HCD_DIRECT_MIN_BYTES moves
// straight to or from the library's buffer (keeping the caches coherent with it), if the controller can reach it.
// Other transfers go through the pipe's bounce buffer, so their buffers can be anywhere (even where the controller
// can't reach, such as the M7's TCMs): IN data is copied out of the bounce buffer when it arrives.
//
// Clocks, PHY and controller reset: HAL_HCD_MspInit(), which calls mdrivlib::UsbOtg1::init(Role::Host)
// (drivers/usb_otg.hh). VBUS is the caller's.

#ifdef __cplusplus
extern "C" {
#endif

#ifndef MDRIVLIB_HAL_STATUS_DEFINED
#define MDRIVLIB_HAL_STATUS_DEFINED // (usb_pcd.h and usb_hcd.h both have it)
typedef enum { HAL_OK = 0, HAL_ERROR = 1, HAL_BUSY = 2, HAL_TIMEOUT = 3 } HAL_StatusTypeDef;
#endif
#ifndef UNUSED
#define UNUSED(X) (void)X
#endif
#ifndef ENABLE
#define ENABLE 1U
#endif
#ifndef DISABLE
#define DISABLE 0U
#endif

#define HCD_SPEED_HIGH 0U
#define HCD_SPEED_FULL 1U
#define HCD_SPEED_LOW 2U

#define HCD_DEVICE_SPEED_HIGH 0U
#define HCD_DEVICE_SPEED_FULL 1U
#define HCD_DEVICE_SPEED_LOW 2U

// The pipes of all the devices at once (a hub, and the devices behind it, have a share each): 4KB each (the bounce
// buffers)
#define HCD_NUM_CHANNELS 24U

#ifndef EP_TYPE_CTRL
#define EP_TYPE_CTRL 0U
#define EP_TYPE_ISOC 1U
#define EP_TYPE_BULK 2U
#define EP_TYPE_INTR 3U
#endif
#ifndef EP_TYPE_MSK
#define EP_TYPE_MSK 3U // (the host library uses it)
#endif

// Each pipe's bounce buffer: the most a transfer that isn't direct (see above) can move (the library's biggest: a
// configuration descriptor, up to USBH_MAX_SIZE_CONFIGURATION)
#define HCD_BOUNCE_SIZE 4096U

// A transfer's qTDs: each moves at most HCD_QTD_MAX_BYTES (a multiple of every max packet size, and it always fits
// the qTD's five 4KB buffer pages, wherever it starts), so a transfer can be up to 64KB (the library's URB lengths
// are 16 bits)
#define HCD_QTD_MAX_BYTES 16384U
#define HCD_MAX_QTDS 4U

// Bulk transfers at least this long move straight to or from the library's buffer (see above)
#define HCD_DIRECT_MIN_BYTES 512U

typedef enum { URB_IDLE = 0, URB_DONE, URB_NOTREADY, URB_NYET, URB_ERROR, URB_STALL } HCD_URBStateTypeDef;

typedef enum {
	HC_IDLE = 0,
	HC_XFRC,
	HC_HALTED,
	HC_ACK,
	HC_NAK,
	HC_NYET,
	HC_STALL,
	HC_XACTERR,
	HC_BBLERR,
	HC_DATATGLERR
} HCD_HCStateTypeDef;

typedef struct {
	uint32_t Host_channels;
	uint32_t speed;
	uint32_t dma_enable;
	uint32_t ep0_mps;
	uint32_t phy_itface;
	uint32_t Sof_enable;
	uint32_t low_power_enable;
	uint32_t vbus_sensing_enable;
	uint32_t use_dedicated_ep1;
	uint32_t use_external_vbus;
	uint32_t battery_charging_enable;
	uint32_t lpm_enable;
	uint32_t dev_endpoints;
} HCD_InitTypeDef;

typedef struct {
	uint8_t dev_addr;
	uint8_t ch_num;
	uint8_t ep_num; // without the direction bit
	uint8_t ep_is_in;
	uint8_t speed;
	uint8_t ep_type;
	uint16_t max_packet;
	uint8_t toggle_in;
	uint8_t toggle_out;
	uint8_t *xfer_buff; // the library's buffer
	uint8_t *dma_buff;	// where the controller moves the data: the library's buffer, or the pipe's bounce buffer
	uint32_t xfer_len;
	uint8_t num_qtds;	  // the transfer's qTDs
	uint8_t xact_resumes; // how often the transfer was resumed after transaction errors (see usb_hcd.cc)
	uint32_t xfer_count; // what the last transfer moved
	uint8_t is_open;
	uint8_t busy;	   // a transfer is queued
	uint8_t data_pid;  // the transfer's PID: 0 OUT, 1 IN, 2 SETUP
	uint8_t is_ctrl_data; // a control transfer's data or status stage (always DATA1)
	volatile HCD_URBStateTypeDef urb_state;
	volatile HCD_HCStateTypeDef state;
} HCD_HCTypeDef;

typedef struct {
	USB_Type *Instance;
	HCD_InitTypeDef Init;
	HCD_HCTypeDef hc[HCD_NUM_CHANNELS];
	volatile uint32_t ms_ticks; // 1ms timer (the controller's GPTIMER0), for the library's timeouts
	void *pData;				// the USB Host Library's handle
} HCD_HandleTypeDef;

HAL_StatusTypeDef HAL_HCD_Init(HCD_HandleTypeDef *hhcd);
HAL_StatusTypeDef HAL_HCD_DeInit(HCD_HandleTypeDef *hhcd);
HAL_StatusTypeDef HAL_HCD_Start(HCD_HandleTypeDef *hhcd);
HAL_StatusTypeDef HAL_HCD_Stop(HCD_HandleTypeDef *hhcd);
HAL_StatusTypeDef HAL_HCD_ResetPort(HCD_HandleTypeDef *hhcd);
void HAL_HCD_IRQHandler(HCD_HandleTypeDef *hhcd);

uint32_t HAL_HCD_GetCurrentFrame(HCD_HandleTypeDef *hhcd);
uint32_t HAL_HCD_GetCurrentSpeed(HCD_HandleTypeDef *hhcd);

HAL_StatusTypeDef HAL_HCD_HC_Init(HCD_HandleTypeDef *hhcd,
								  uint8_t ch_num,
								  uint8_t epnum,
								  uint8_t dev_address,
								  uint8_t speed,
								  uint8_t ep_type,
								  uint16_t mps);
// HAL_HCD_HC_Init() for a full or low speed device behind a high speed hub: its split transactions go through the
// hub's transaction translator (its address, and the port the device is on), not the root port's
HAL_StatusTypeDef HAL_HCD_HC_InitTT(HCD_HandleTypeDef *hhcd,
									uint8_t ch_num,
									uint8_t epnum,
									uint8_t dev_address,
									uint8_t speed,
									uint8_t ep_type,
									uint16_t mps,
									uint8_t tt_hub_addr,
									uint8_t tt_port);
HAL_StatusTypeDef HAL_HCD_HC_Halt(HCD_HandleTypeDef *hhcd, uint8_t ch_num);
HAL_StatusTypeDef HAL_HCD_HC_SubmitRequest(HCD_HandleTypeDef *hhcd,
										   uint8_t ch_num,
										   uint8_t direction,
										   uint8_t ep_type,
										   uint8_t token,
										   uint8_t *pbuff,
										   uint16_t length,
										   uint8_t do_ping);
HCD_URBStateTypeDef HAL_HCD_HC_GetURBState(HCD_HandleTypeDef const *hhcd, uint8_t chnum);
HCD_HCStateTypeDef HAL_HCD_HC_GetState(HCD_HandleTypeDef const *hhcd, uint8_t chnum);
uint32_t HAL_HCD_HC_GetXferCount(HCD_HandleTypeDef const *hhcd, uint8_t chnum);

// Callbacks (weak defaults do nothing)
void HAL_HCD_MspInit(HCD_HandleTypeDef *hhcd);
void HAL_HCD_MspDeInit(HCD_HandleTypeDef *hhcd);
void HAL_HCD_SOF_Callback(HCD_HandleTypeDef *hhcd); // every 1ms
void HAL_HCD_Connect_Callback(HCD_HandleTypeDef *hhcd);
void HAL_HCD_Disconnect_Callback(HCD_HandleTypeDef *hhcd);
void HAL_HCD_PortEnabled_Callback(HCD_HandleTypeDef *hhcd);
void HAL_HCD_PortDisabled_Callback(HCD_HandleTypeDef *hhcd);
void HAL_HCD_HC_NotifyURBChange_Callback(HCD_HandleTypeDef *hhcd, uint8_t chnum, HCD_URBStateTypeDef urb_state);

#ifdef __cplusplus
}
#endif
