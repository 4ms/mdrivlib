#pragma once
#include "drivers/display_timing.hh"
#include "drivers/stm32xx.h"
#include <cstdint>

namespace mdrivlib
{

// The i.MX8MN's LCDIF (eLCDIF): scans a framebuffer out to the MIPI DSI host, in DOTCLK (video) mode. As NXP
// U-Boot's mxsfb.c (mxs_lcd_init()), with a DSI bridge after it.
//
// The framebuffer is 32 bits per pixel: the low three bytes of each word (B, G, R in memory: lv_color_to32()'s
// ARGB8888) go out as 24-bit RGB. It must be in memory the LCDIF can read (not 0x80000000-0x80FFFFFF on the EVK).
// Needs DisplayMix::init() first.
struct Lcdif {
	static void init(uintptr_t framebuffer, const DisplayTiming &t) {
		reset_block();

		// 24-bit words and bus, DOTCLK mode, bus master
		LCDIF->CTRL = LCDIF_CTRL_WORD_LENGTH(3) | LCDIF_CTRL_LCD_DATABUS_WIDTH(3) | LCDIF_CTRL_DOTCLK_MODE_MASK |
					  LCDIF_CTRL_BYPASS_COUNT_MASK | LCDIF_CTRL_MASTER_MASK;
		// Each 32-bit word: the low three bytes are valid. If the FIFO runs dry, pick up at the next frame (as Linux).
		LCDIF->CTRL1 = LCDIF_CTRL1_BYTE_PACKING_FORMAT(0x7) | LCDIF_CTRL1_RECOVER_ON_UNDERFLOW_MASK;
		// (With a DSI bridge: 16 outstanding requests)
		LCDIF->CTRL2 = LCDIF_CTRL2_OUTSTANDING_REQS(4);

		LCDIF->TRANSFER_COUNT = LCDIF_TRANSFER_COUNT_V_COUNT(t.vactive) | LCDIF_TRANSFER_COUNT_H_COUNT(t.hactive);

		// Vertical timing in lines. (Sync polarities: active low, as U-Boot drives the DSI host.)
		LCDIF->VDCTRL0 = LCDIF_VDCTRL0_ENABLE_PRESENT_MASK | LCDIF_VDCTRL0_VSYNC_PERIOD_UNIT_MASK |
						 LCDIF_VDCTRL0_VSYNC_PULSE_WIDTH_UNIT_MASK | LCDIF_VDCTRL0_VSYNC_PULSE_WIDTH(t.vsync_len);
		LCDIF->VDCTRL1 = t.vtotal();
		LCDIF->VDCTRL2 = LCDIF_VDCTRL2_HSYNC_PULSE_WIDTH(t.hsync_len) | LCDIF_VDCTRL2_HSYNC_PERIOD(t.htotal());
		LCDIF->VDCTRL3 = LCDIF_VDCTRL3_HORIZONTAL_WAIT_CNT(t.hback_porch + t.hsync_len) |
						 LCDIF_VDCTRL3_VERTICAL_WAIT_CNT(t.vback_porch + t.vsync_len);
		LCDIF->VDCTRL4 = LCDIF_VDCTRL4_DOTCLK_H_VALID_DATA_CNT(t.hactive);

		set_buffer(framebuffer);
		LCDIF->NEXT_BUF = static_cast<uint32_t>(framebuffer);

		LCDIF->CTRL1_SET = LCDIF_CTRL1_FIFO_CLEAR_MASK;
		LCDIF->VDCTRL4 = LCDIF->VDCTRL4 | LCDIF_VDCTRL4_SYNC_SIGNALS_ON_MASK;
		LCDIF->CTRL1_CLR = LCDIF_CTRL1_FIFO_CLEAR_MASK;

		LCDIF->CTRL_SET = LCDIF_CTRL_RUN_MASK;
	}

	static void set_buffer(uintptr_t framebuffer) {
		LCDIF->CUR_BUF = static_cast<uint32_t>(framebuffer);
	}

	// Takes effect at the next frame
	static void set_next_buffer(uintptr_t framebuffer) {
		LCDIF->NEXT_BUF = static_cast<uint32_t>(framebuffer);
	}

	static bool is_running() {
		return LCDIF->CTRL & LCDIF_CTRL_RUN_MASK;
	}

	// The FIFO ran dry (the bus couldn't keep up): cleared when read
	static bool underflowed() {
		bool u = LCDIF->CTRL1 & LCDIF_CTRL1_UNDERFLOW_IRQ_MASK;
		LCDIF->CTRL1_CLR = LCDIF_CTRL1_UNDERFLOW_IRQ_MASK;
		return u;
	}

private:
	// The MXS block reset (U-Boot's mxs_reset_block())
	static void reset_block() {
		LCDIF->CTRL_CLR = LCDIF_CTRL_SFTRST_MASK;
		wait([] { return !(LCDIF->CTRL & LCDIF_CTRL_SFTRST_MASK); });
		LCDIF->CTRL_CLR = LCDIF_CTRL_CLKGATE_MASK;
		LCDIF->CTRL_SET = LCDIF_CTRL_SFTRST_MASK;
		wait([] { return LCDIF->CTRL & LCDIF_CTRL_CLKGATE_MASK; });
		LCDIF->CTRL_CLR = LCDIF_CTRL_SFTRST_MASK;
		wait([] { return !(LCDIF->CTRL & LCDIF_CTRL_SFTRST_MASK); });
		LCDIF->CTRL_CLR = LCDIF_CTRL_CLKGATE_MASK;
		wait([] { return !(LCDIF->CTRL & LCDIF_CTRL_CLKGATE_MASK); });
	}

	static void wait(auto cond) {
		for (auto start = HAL_GetTick(); !cond();) {
			if (HAL_GetTick() - start > 10)
				return;
		}
	}
};

} // namespace mdrivlib
