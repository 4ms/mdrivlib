#pragma once
#include "drivers/display_timing.hh"
#include "drivers/stm32xx.h"
#include <cstdint>
#include <cstdio>
#include <span>

namespace mdrivlib
{

// The i.MX8MN's MIPI DSI host (Samsung DSIM), in video mode: it takes the LCDIF's pixels and sends them over 1-4 data
// lanes. As NXP U-Boot's sec_mipi_dsim.c: the main display mode, the DPI config, the D-PHY PLL (from the 24MHz
// DSI_PHY_REF clock), the D-PHY timing, the FIFOs, the clock control, then the transfer is enabled.
//
// 24 bits per pixel, non-burst video mode with sync pulses, no EoT packets: what the ADV7535 bridge takes (U-Boot's
// adv7535.c mode flags). Needs DisplayMix::init() first.
//
// For a panel that needs commands first (e.g. the ILI9881C: drivers/panel_ili9881c_init.hh): init() with
// start_video false, send its init sequence (send_init_seq(), or dcs_write()), then start_video(). The commands go out
// in LP (escape mode), as Linux's samsung-dsim.c sends them with MIPI_DSI_MSG_USE_LPM.
struct MipiDsim {
	struct Status {
		bool pll_stable;
		bool clk_lane_stop;
		uint32_t data_lanes_stop; // bit per lane
		uint32_t raw;
	};

	static bool init(const DisplayTiming &t, unsigned lanes, bool start_video_now = true) {
		bit_clk_khz = uint32_t((uint64_t(t.pixel_clock_hz) * BitsPerPixel / lanes + 999) / 1000);

		if (!calc_pms(bit_clk_khz)) {
			printf("MipiDsim: no PLL setting for %u kHz\n", unsigned(bit_clk_khz));
			return false;
		}

		set_main_mode(t, lanes);
		config_dpi(lanes);
		if (!config_pll(lanes))
			return false;
		config_dphy();
		init_fifo_pointers();
		config_clkctrl(lanes);

		if (start_video_now)
			start_video();
		return true;
	}

	// "Standby" off: the main display's data (the LCDIF's) goes out
	static void start_video() {
		MIPI_DSI->DSI_MDRESOL = MIPI_DSI->DSI_MDRESOL | MDRESOL_MainStandby;
	}

	// One DCS write, in LP: 1 byte is a short write with no parameter, 2 bytes a short write with one parameter,
	// more a long write. Waits until it's sent (or 20ms).
	static bool dcs_write(std::span<const uint8_t> data) {
		if (data.empty() || data.size() > 0xFFFF)
			return false;

		MIPI_DSI->DSI_ESCMODE = MIPI_DSI->DSI_ESCMODE | ESCMODE_CmdLpdt;
		if (!wait_until([] { return !(MIPI_DSI->DSI_FIFOCTRL & FIFOCTRL_FullHSfr); })) {
			printf("MipiDsim: command header FIFO full (FIFOCTRL %08x)\n", unsigned(MIPI_DSI->DSI_FIFOCTRL));
			return false;
		}

		uint32_t header;
		if (data.size() <= 2) {
			uint32_t type = data.size() == 1 ? DcsShortWrite : DcsShortWriteParam;
			uint32_t param = data.size() == 2 ? data[1] : 0;
			header = type | (data[0] << 8) | (param << 16);
		} else {
			// The payload first, in 32-bit words (little-endian), then the header sends the packet
			for (size_t i = 0; i < data.size(); i += 4) {
				uint32_t word = 0;
				for (size_t j = 0; j < 4 && i + j < data.size(); j++)
					word |= uint32_t(data[i + j]) << (8 * j);
				MIPI_DSI->DSI_PAYLOAD = word;
			}
			header = DcsLongWrite | (uint32_t(data.size()) << 8);
		}
		MIPI_DSI->DSI_PKTHDR = header;

		if (!wait_until([] {
				return (MIPI_DSI->DSI_FIFOCTRL & (FIFOCTRL_EmptyHSfr | FIFOCTRL_EmptyLSfr)) ==
					   (FIFOCTRL_EmptyHSfr | FIFOCTRL_EmptyLSfr);
			}))
		{
			printf("MipiDsim: command %02x not sent (FIFOCTRL %08x, INTSRC %08x)\n",
				   unsigned(data[0]),
				   unsigned(MIPI_DSI->DSI_FIFOCTRL),
				   unsigned(MIPI_DSI->DSI_INTSRC));
			return false;
		}
		return true;
	}

	// A panel's init sequence: records of [len][len bytes...] (each one dcs_write()), or [delay_marker][ms].
	// Returns the number of writes that failed.
	static unsigned send_init_seq(std::span<const uint8_t> seq, uint8_t delay_marker = 0xFF) {
		unsigned failed = 0;
		for (size_t i = 0; i + 1 < seq.size();) {
			uint8_t len = seq[i];
			if (len == delay_marker) {
				HAL_Delay(seq[i + 1]);
				i += 2;
				continue;
			}
			if (len == 0 || i + 1 + len > seq.size())
				return failed + 1;
			if (!dcs_write(seq.subspan(i + 1, len)))
				failed++;
			i += 1 + len;
		}
		return failed;
	}

	// The DSI host's error flags (INTSRC bits 0-15, 20, 21): cleared when read
	static uint32_t read_and_clear_errors() {
		auto e = MIPI_DSI->DSI_INTSRC & ErrorFlags;
		MIPI_DSI->DSI_INTSRC = e;
		return e;
	}

	static Status status() {
		auto s = MIPI_DSI->DSI_STATUS;
		return {.pll_stable = bool(s & STATUS_PllStable),
				.clk_lane_stop = bool(s & STATUS_StopStateClk),
				.data_lanes_stop = s & 0xF,
				.raw = s};
	}

	static uint32_t get_bit_clk_khz() {
		return bit_clk_khz;
	}
	static uint32_t get_pms() {
		return pms;
	}

private:
	static constexpr uint32_t BitsPerPixel = 24;
	static constexpr uint32_t PhyRefKhz = 24'000;
	static constexpr uint32_t MaxEscClkKhz = 20'000;
	static constexpr uint32_t PktOverhead = 6; // per horizontal blanking packet

	// Registers' fields (U-Boot's sec_mipi_dsim.c)
	static constexpr uint32_t STATUS_PllStable = 1u << 31;
	static constexpr uint32_t STATUS_StopStateClk = 1u << 8;

	static constexpr uint32_t CLKCTRL_TxRequestHsClk = 1u << 31;
	static constexpr uint32_t CLKCTRL_EscClkEn = 1u << 28;
	static constexpr uint32_t CLKCTRL_ByteClkEn = 1u << 24;
	static constexpr uint32_t clkctrl_lane_esc_clk_en(uint32_t x) {
		return (x & 0x1F) << 19;
	}

	static constexpr uint32_t CONFIG_EotR03 = 1u << 28; // no EoT packets
	static constexpr uint32_t CONFIG_SyncInform = 1u << 27;
	static constexpr uint32_t CONFIG_VideoMode = 1u << 25;
	static constexpr uint32_t CONFIG_HseDisableMode = 1u << 23;
	static constexpr uint32_t config_main_pix_format(uint32_t x) {
		return (x & 0x7) << 12;
	}
	static constexpr uint32_t config_num_of_dat_lane(uint32_t x) {
		return (x & 0x3) << 5;
	}
	static constexpr uint32_t config_lane_en(uint32_t x) {
		return x & 0x1F;
	}

	static constexpr uint32_t MDRESOL_MainStandby = 1u << 31;

	static constexpr uint32_t ESCMODE_CmdLpdt = 1u << 7; // commands in LP
	static constexpr uint32_t FIFOCTRL_EmptyLSfr = 1u << 20; // the command payload FIFO
	static constexpr uint32_t FIFOCTRL_EmptyHSfr = 1u << 22; // the command header FIFO
	static constexpr uint32_t FIFOCTRL_FullHSfr = 1u << 23;
	static constexpr uint32_t ErrorFlags = 0xFFFF | (1u << 20) | (1u << 21); // (and the BTA and LP RX timeouts)

	// MIPI DSI data types
	static constexpr uint32_t DcsShortWrite = 0x05;
	static constexpr uint32_t DcsShortWriteParam = 0x15;
	static constexpr uint32_t DcsLongWrite = 0x39;

	static bool wait_until(auto done, uint32_t timeout_ms = 20) {
		for (auto start = HAL_GetTick(); !done();) {
			if (HAL_GetTick() - start > timeout_ms)
				return done();
		}
		return true;
	}
	static constexpr uint32_t PLLCTRL_PllEn = 1u << 23;

	static constexpr uint32_t FIFOCTRL_NInitAll = 0x1F; // RX, SFR, I80, SUB, MAIN

	static inline uint32_t bit_clk_khz = 0;
	static inline uint32_t pms = 0;

	// Fout = M * Fin / (P * 2^S), with Fin / P in 2-30MHz and the VCO (M * Fin / P) in 1050-2100MHz
	static bool calc_pms(uint32_t fout_khz) {
		uint32_t best_delta = ~0u;
		uint32_t best_p = 0, best_m = 0, best_s = 0;
		for (uint32_t p = 1; p <= 63; p++) {
			auto fpref = PhyRefKhz / p;
			if (fpref < 2'000 || fpref > 30'000)
				continue;
			for (uint32_t s = 0; s <= 5; s++) {
				// M = Fout * P * 2^S / Fin
				uint64_t m = (uint64_t(fout_khz) * p * (1u << s) + PhyRefKhz / 2) / PhyRefKhz;
				if (m < 64 || m > 1023)
					continue;
				uint64_t vco = m * PhyRefKhz / p;
				if (vco < 1'050'000 || vco > 2'100'000)
					continue;
				uint64_t f = vco >> s;
				uint32_t delta = f > fout_khz ? f - fout_khz : fout_khz - f;
				if (delta < best_delta) {
					best_delta = delta;
					best_p = p;
					best_m = uint32_t(m);
					best_s = s;
				}
			}
		}
		if (best_delta == ~0u)
			return false;
		pms = (best_p << 13) | (best_m << 3) | best_s;
		return true;
	}

	static void set_main_mode(const DisplayTiming &t, unsigned lanes) {
		MIPI_DSI->DSI_MDRESOL = (t.vactive << 16) | t.hactive;
		MIPI_DSI->DSI_MVPORCH = (t.vfront_porch << 16) | t.vback_porch; // (CMDALLOW 0)

		// The horizontal blanking in byte counts per lane, less each packet's overhead
		auto wc = [=](uint32_t pixels) {
			uint32_t bytes = (pixels * (BitsPerPixel / 8) + lanes - 1) / lanes;
			return bytes > PktOverhead ? bytes - PktOverhead : pixels;
		};
		MIPI_DSI->DSI_MHPORCH = (wc(t.hfront_porch) << 16) | wc(t.hback_porch);
		MIPI_DSI->DSI_MSYNC = (t.vsync_len << 22) | wc(t.hsync_len);
	}

	static void config_dpi(unsigned lanes) {
		// Video mode (not command mode) input
		MIPI_DSI->DSI_RGB_STATUS = 0;

		uint32_t data_lanes = (1u << lanes) - 1;
		MIPI_DSI->DSI_CONFIG = CONFIG_EotR03 | CONFIG_VideoMode | CONFIG_SyncInform | CONFIG_HseDisableMode |
							   config_main_pix_format(0x7) /* RGB888 */ | config_num_of_dat_lane(lanes - 1) |
							   config_lane_en(0x1 | (data_lanes << 1));
	}

	static bool config_pll(unsigned lanes) {
		MIPI_DSI->DSI_PLLTMR = 0x8000;
		MIPI_DSI->DSI_PLLCTRL = (pms << 1) | PLLCTRL_PllEn; // (PMS is bits 19:1)

		bool stable = false;
		for (auto start = HAL_GetTick(); HAL_GetTick() - start < 100;) {
			if (MIPI_DSI->DSI_STATUS & STATUS_PllStable) {
				stable = true;
				break;
			}
		}
		if (!stable) {
			printf("MipiDsim: PLL not stable (STATUS %08x)\n", unsigned(MIPI_DSI->DSI_STATUS));
			return false;
		}

		// The clock and data lanes go to the stop state
		HAL_Delay(1);
		auto s = status();
		uint32_t data_lanes = (1u << lanes) - 1;
		if (!s.clk_lane_stop || (s.data_lanes_stop & data_lanes) != data_lanes) {
			printf("MipiDsim: lanes not in the stop state (STATUS %08x)\n", unsigned(s.raw));
			return false;
		}
		return true;
	}

	// Entries of U-Boot's dphy_timing[] (which takes the one within 5MHz of the bit clock). TODO: the whole table.
	struct DphyTiming {
		uint32_t bit_clk_mhz;
		uint32_t clk_prepare, clk_zero, clk_post, clk_trail, hs_prepare, hs_zero, hs_trail, lpx, hs_exit;
	};
	static constexpr DphyTiming dphy_timings[] = {
		{890, 7, 38, 13, 8, 8, 13, 11, 6, 11}, // 1080p60 on 4 lanes (Linux programs these too)
		{450, 3, 19, 9, 4, 4, 5, 7, 3, 5},	   // 720p60 on 4 lanes
	};

	static void config_dphy() {
		auto mhz = (bit_clk_khz + 500) / 1000;
		const DphyTiming *t = nullptr;
		for (auto &entry : dphy_timings) {
			if ((mhz > entry.bit_clk_mhz ? mhz - entry.bit_clk_mhz : entry.bit_clk_mhz - mhz) <= 5)
				t = &entry;
		}
		if (!t) {
			printf("MipiDsim: no D-PHY timing for %u MHz\n", unsigned(mhz));
			t = &dphy_timings[0];
		}

		MIPI_DSI->DSI_PHYTIMING = (t->lpx << 8) | t->hs_exit;
		MIPI_DSI->DSI_PHYTIMING1 = (t->clk_prepare << 24) | (t->clk_zero << 16) | (t->clk_post << 8) | t->clk_trail;
		MIPI_DSI->DSI_PHYTIMING2 = (t->hs_prepare << 16) | (t->hs_zero << 8) | t->hs_trail;
		MIPI_DSI->DSI_TIMEOUT = (0xFF << 16) | 0xFF; // BTA, LPDR
	}

	static void init_fifo_pointers() {
		MIPI_DSI->DSI_FIFOCTRL = MIPI_DSI->DSI_FIFOCTRL & ~FIFOCTRL_NInitAll;
		HAL_Delay(1);
		MIPI_DSI->DSI_FIFOCTRL = MIPI_DSI->DSI_FIFOCTRL | FIFOCTRL_NInitAll;
		HAL_Delay(1);
	}

	// HS clock, the escape clock (byte clock / prescaler, at most 20MHz), the byte clock from the D-PHY PLL, and the
	// 1.5Gbps D-PHY
	static void config_clkctrl(unsigned lanes) {
		uint32_t data_lanes = (1u << lanes) - 1;
		uint32_t byte_clk = bit_clk_khz / 8;
		uint32_t esc_prescaler = (byte_clk + MaxEscClkKhz - 1) / MaxEscClkKhz;
		MIPI_DSI->DSI_CLKCTRL = CLKCTRL_TxRequestHsClk | CLKCTRL_EscClkEn | CLKCTRL_ByteClkEn |
								clkctrl_lane_esc_clk_en(0x1 | (data_lanes << 1)) | (esc_prescaler & 0xFFFF);
	}
};

} // namespace mdrivlib
