#pragma once
#include "drivers/stm32xx.h"
#include "fsl_clock.h"
#include <cstdint>
#include <cstdio>

namespace mdrivlib
{

// The i.MX8MN's display subsystem (DISPLAY_MIX): its power domains, clocks and resets, so the LCDIF (drivers/lcdif.hh)
// and the MIPI DSI host (drivers/mipi_dsim.hh) can run.
//
// As Linux and NXP U-Boot do (imx8m-power-domain.c, imx8m-blk-ctrl.c, clk-imx8mn.c, and imx8mn.dtsi's clock
// assignments):
//   1. Clocks: VIDEO_PLL1 at 594MHz; DISP_AXI 500MHz, DISP_APB 200MHz, DISP_PIXEL (from VIDEO_PLL1) for the mode,
//      DSI_CORE 266MHz, DSI_PHY_REF 24MHz; and their gates
//   2. The DISPMIX power domain (GPC), then the bus in the block control (BLK_CTRL)
//   3. The MIPI power domain (the DSI PHY), and the LCDIF's and DSI host's resets and clocks in the block control
//
// The block control's registers can only be reached once its clocks run and DISPMIX is powered: before that, an
// access never completes.
struct DisplayMix {
	static constexpr uint32_t VideoPllHz = 594'000'000;

	// pixel_clock_hz must divide VIDEO_PLL1 (594MHz) evenly: e.g. 74.25MHz (720p60), 148.5MHz (1080p60)
	static bool init(uint32_t pixel_clock_hz) {
		auto pixel_div = VideoPllHz / pixel_clock_hz;
		if (pixel_div < 1 || pixel_div > 64 || VideoPllHz % pixel_clock_hz) {
			printf("DisplayMix: can't make a %u Hz pixel clock from VIDEO_PLL1\n", unsigned(pixel_clock_hz));
			return false;
		}

		init_video_pll();

		set_root(DispAxiRoot, 1, 2);	  // SYS_PLL2_1000M / 2 = 500MHz
		set_root(DispApbRoot, 2, 4);	  // SYS_PLL1_800M / 4 = 200MHz
		set_root(DispPixelRoot, 1, pixel_div); // VIDEO_PLL1
		set_root(DsiCoreRoot, 1, 1);	  // SYS_PLL1_266M
		set_root(DsiPhyRefRoot, 0, 1);	  // 24MHz

		// The gates: the display mix's clocks, and its SIM bus. A write only changes this domain's setting.
		CCM->CCGR[DispCcgr].CCGR_SET = 0x3333;
		CCM->CCGR[SimDisplayCcgr].CCGR_SET = 0x3333;
		__DSB();

		if (!power_up_domain(GpcDispmixPupReq, PgcDispmix, GpcDispmixHskReq, GpcDispmixHskAck)) {
			printf("DisplayMix: DISPMIX power domain didn't power up\n");
			return false;
		}

		// The block control's bus
		blk(BlkClkEn) |= BlkBus;
		blk(BlkSftRstn) |= BlkBus;
		delay_us(5);

		// LCDIF and DSI host: hold them in reset, ungate their clocks
		blk(BlkSftRstn) &= ~(BlkLcdif | BlkDsi);
		blk(BlkMipiResetDiv) &= ~BlkMipiDsiPhyReset;
		blk(BlkClkEn) |= BlkLcdif | BlkDsi;

		if (!power_up_domain(GpcMipiPupReq, PgcMipi, 0, 0)) {
			printf("DisplayMix: MIPI power domain didn't power up\n");
			return false;
		}
		delay_us(5);

		// Out of reset
		blk(BlkSftRstn) |= BlkLcdif | BlkDsi;
		blk(BlkMipiResetDiv) |= BlkMipiDsiPhyReset;
		delay_us(5);

		return true;
	}

private:
	// CCM clock roots (CCM_TARGET_ROOTn: offset 0x8000 + n * 0x80) and gates (CCM_CCGRn)
	static constexpr unsigned DispAxiRoot = 20;	 // 0x8a00
	static constexpr unsigned DispApbRoot = 21;	 // 0x8a80
	static constexpr unsigned DispPixelRoot = 74; // 0xa500
	static constexpr unsigned DsiCoreRoot = 118;	 // 0xbb00
	static constexpr unsigned DsiPhyRefRoot = 119; // 0xbb80
	static constexpr unsigned DispCcgr = 93;		 // 0x45d0: DISP_AXI, DISP_APB, DISP_PIXEL roots
	static constexpr unsigned SimDisplayCcgr = 63;

	// GPC
	static constexpr uintptr_t GpcBase = 0x303A0000;
	static constexpr uint32_t GpcPupReq = 0x0F8;
	static constexpr uint32_t GpcPwrHsk = 0x1FC;
	static constexpr uint32_t pgc_ctrl(unsigned n) {
		return 0x800 + n * 0x40;
	}
	static constexpr uint32_t PgcCtrlPcr = 1u << 0;
	static constexpr uint32_t GpcDispmixPupReq = 1u << 10;
	static constexpr uint32_t GpcMipiPupReq = 1u << 0;
	static constexpr unsigned PgcDispmix = 26;
	static constexpr unsigned PgcMipi = 16;
	static constexpr uint32_t GpcDispmixHskReq = 1u << 7;
	static constexpr uint32_t GpcDispmixHskAck = 1u << 25;

	// DISPLAY_BLK_CTRL
	static constexpr uintptr_t BlkBase = 0x32E28000;
	static constexpr uint32_t BlkSftRstn = 0x00;
	static constexpr uint32_t BlkClkEn = 0x04;
	static constexpr uint32_t BlkMipiResetDiv = 0x08;
	static constexpr uint32_t BlkDsi = (1u << 0) | (1u << 1);
	static constexpr uint32_t BlkLcdif = (1u << 4) | (1u << 5);
	static constexpr uint32_t BlkBus = 1u << 8;
	static constexpr uint32_t BlkMipiDsiPhyReset = 1u << 17;

	static volatile uint32_t &gpc(uint32_t offset) {
		return *reinterpret_cast<volatile uint32_t *>(GpcBase + offset);
	}

	static volatile uint32_t &blk(uint32_t offset) {
		return *reinterpret_cast<volatile uint32_t *>(BlkBase + offset);
	}

	static void delay_us(uint32_t us) {
		// (At least: HAL_Delay() has 1ms resolution)
		HAL_Delay(us / 1000 + 1);
	}

	// Root n: source (mux), and divider 1..64 (the post divider)
	static void set_root(unsigned n, uint32_t mux, uint32_t div) {
		CCM->ROOT[n].TARGET_ROOT = CCM_TARGET_ROOT_ENABLE_MASK | CCM_TARGET_ROOT_MUX(mux) |
								   CCM_TARGET_ROOT_PRE_PODF(0) | CCM_TARGET_ROOT_POST_PODF(div - 1);
	}

	// 594MHz = 24MHz * 198 / 2 / 2^2 (as Linux's imx_pll1443x_tbl)
	static void init_video_pll() {
		if (!CLOCK_IsPllBypassed(CCM_ANALOG, kCLOCK_VideoPll1BypassCtrl) &&
			CLOCK_GetPllFreq(kCLOCK_VideoPll1Ctrl) == VideoPllHz)
			return;

		const ccm_analog_frac_pll_config_t config{
			.refSel = kANALOG_PllRefOsc24M, .mainDiv = 198, .dsm = 0, .preDiv = 2, .postDiv = 2};
		CLOCK_SetPllBypass(CCM_ANALOG, kCLOCK_VideoPll1BypassCtrl, false);
		CLOCK_InitFracPll(CCM_ANALOG, &config, kCLOCK_VideoPll1Ctrl);
		CLOCK_EnableAnalogClock(CCM_ANALOG, kCLOCK_VideoPll1Clke);
		for (auto start = HAL_GetTick(); !CLOCK_IsPllLocked(CCM_ANALOG, kCLOCK_VideoPll1Ctrl);) {
			if (HAL_GetTick() - start > 10) {
				printf("DisplayMix: VIDEO_PLL1 didn't lock\n");
				break;
			}
		}
	}

	// As Linux's imx_pgc_power_up(): request it, wait for the request to be taken, keep the PGC from powering it
	// down, then (if it has one) open its bus handshake
	static bool power_up_domain(uint32_t pup_req, unsigned pgc, uint32_t hsk_req, uint32_t hsk_ack) {
		gpc(GpcPupReq) = gpc(GpcPupReq) | pup_req;
		for (auto start = HAL_GetTick(); gpc(GpcPupReq) & pup_req;) {
			if (HAL_GetTick() - start > 10)
				return false;
		}
		gpc(pgc_ctrl(pgc)) = gpc(pgc_ctrl(pgc)) & ~PgcCtrlPcr;

		if (hsk_req) {
			gpc(GpcPwrHsk) = gpc(GpcPwrHsk) | hsk_req;
			for (auto start = HAL_GetTick(); !(gpc(GpcPwrHsk) & hsk_ack);) {
				if (HAL_GetTick() - start > 10)
					return false;
			}
		}
		return true;
	}
};

} // namespace mdrivlib
