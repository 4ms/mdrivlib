#pragma once
#include "drivers/stm32xx.h"
#include <cstdint>

namespace mdrivlib
{

// The i.MX8MN's GPC: powers up the PU power domains (display, MIPI, GPU, ...). As Linux's imx_pgc_power_up()
// (drivers/pmdomain/imx/gpcv2.c) and NXP U-Boot's imx8m-power-domain.c: request the power up, wait for the request to
// be taken, keep the domain's PGC from powering it back down, then (if the domain has one) open its bus handshake.
// The domain's clocks must run first.
struct Gpc {
	struct Domain {
		uint32_t pup_req; // bit in GPC_PU_PGC_SW_PUP_REQ
		unsigned pgc;	  // its PGC (GPC_PGC_CTRL(n))
		uint32_t hsk_req; // bits in GPC_PU_PWRHSK, or 0 if it has no bus handshake
		uint32_t hsk_ack;
	};

	static constexpr Domain Mipi{.pup_req = 1u << 0, .pgc = 16, .hsk_req = 0, .hsk_ack = 0};
	static constexpr Domain GpuMix{
		.pup_req = 1u << 7, .pgc = 23, .hsk_req = (1u << 9) | (1u << 11), .hsk_ack = (1u << 27) | (1u << 29)};
	static constexpr Domain DispMix{.pup_req = 1u << 10, .pgc = 26, .hsk_req = 1u << 7, .hsk_ack = 1u << 25};

	static bool power_up(const Domain &d) {
		reg(PupReq) = reg(PupReq) | d.pup_req;
		if (!wait([&] { return !(reg(PupReq) & d.pup_req); }))
			return false;
		reg(pgc_ctrl(d.pgc)) = reg(pgc_ctrl(d.pgc)) & ~PgcCtrlPcr;

		if (d.hsk_req) {
			reg(PwrHsk) = reg(PwrHsk) | d.hsk_req;
			if (!wait([&] { return (reg(PwrHsk) & d.hsk_ack) == d.hsk_ack; }))
				return false;
		}
		return true;
	}

private:
	static constexpr uintptr_t Base = 0x303A0000;
	static constexpr uint32_t PupReq = 0x0F8;
	static constexpr uint32_t PwrHsk = 0x1FC;
	static constexpr uint32_t PgcCtrlPcr = 1u << 0;
	static constexpr uint32_t pgc_ctrl(unsigned n) {
		return 0x800 + n * 0x40;
	}

	static volatile uint32_t &reg(uint32_t offset) {
		return *reinterpret_cast<volatile uint32_t *>(Base + offset);
	}

	static bool wait(auto cond) {
		for (auto start = HAL_GetTick(); !cond();) {
			if (HAL_GetTick() - start > 10)
				return false;
		}
		return true;
	}
};

} // namespace mdrivlib
