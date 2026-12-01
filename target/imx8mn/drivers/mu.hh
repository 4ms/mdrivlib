#pragma once
#include "drivers/intercore_hw.hh"
#include <cstdint>

// i.MX8MN Messaging Unit: side A is the A53s' (0x30AA0000, MU_A53_IRQn), side B the M7's (0x30AB0000,
// MU_M7_IRQn). Each side has 4 transmit and 4 receive registers (TR[n] on one side arrives in RR[n] on the
// other), and 4 general purpose interrupts (setting GIR[n] in its CR raises GIP[n] in the other side's SR).
//
// Uses (see hsem.hh, ipcc.hh):
//   GIR[0]: an HSEM unlock event for the other CPU (IntercoreHW::unlock_events)
//   GIR[1]: an IPCC flag changed (IntercoreHW::ipcc_flags)
//   TR/RR[0..3]: free for the app

namespace mdrivlib
{

struct MU {
	struct Regs {
		volatile uint32_t TR[4];
		volatile uint32_t RR[4];
		volatile uint32_t SR;
		volatile uint32_t CR;
	};

	static constexpr uintptr_t A53SideBase = 0x30AA0000;
	static constexpr uintptr_t M7SideBase = 0x30AB0000;

	// The SoC's IRQ numbers (GIC INTID on the A53s, NVIC on the M7)
	static constexpr unsigned A53_IRQn = 120; // MU_A53_IRQn on the A53s
	static constexpr unsigned M7_IRQn = 97;	  // MU_M7_IRQn on the M7

	// SR and CR bits. The bit for channel/interrupt n counts down from the field's top bit.
	static constexpr uint32_t SR_RF(unsigned n) { // RR[n] full
		return 1u << (27 - n);
	}
	static constexpr uint32_t SR_TE(unsigned n) { // TR[n] empty
		return 1u << (23 - n);
	}
	static constexpr uint32_t SR_GIP(unsigned n) { // general purpose interrupt n pending (write 1 to clear)
		return 1u << (31 - n);
	}
	static constexpr uint32_t CR_RIE(unsigned n) { // interrupt when RR[n] is full
		return 1u << (27 - n);
	}
	static constexpr uint32_t CR_GIE(unsigned n) { // interrupt when GIP[n] is set
		return 1u << (31 - n);
	}
	static constexpr uint32_t CR_GIR(unsigned n) { // raise GIP[n] on the other side (self-clearing)
		return 1u << (19 - n);
	}
	// CR's write-1-to-act bits (GIRn, and MUR: reset the MU), masked off in read-modify-writes
	static constexpr uint32_t CR_ActionBits = 0x000F0020;

	static constexpr uint32_t HsemGI = 0;
	static constexpr uint32_t IpccGI = 1;

	static Regs &this_side() {
		return *reinterpret_cast<Regs *>(IntercoreThisCpu == 0 ? A53SideBase : M7SideBase);
	}

	static void raise_other(unsigned gi) {
		auto &mu = this_side();
		mu.CR = (mu.CR & ~CR_ActionBits) | CR_GIR(gi);
	}

	static void enable_gi(unsigned gi) {
		auto &mu = this_side();
		mu.CR = (mu.CR & ~CR_ActionBits) | CR_GIE(gi);
	}

	static void disable_gi(unsigned gi) {
		auto &mu = this_side();
		mu.CR = mu.CR & ~(CR_ActionBits | CR_GIE(gi));
	}

	// Returns true (and clears it) if GIP[gi] was pending
	static bool take_gi(unsigned gi) {
		auto &mu = this_side();
		if (mu.SR & SR_GIP(gi)) {
			mu.SR = SR_GIP(gi);
			return true;
		}
		return false;
	}
};

} // namespace mdrivlib
