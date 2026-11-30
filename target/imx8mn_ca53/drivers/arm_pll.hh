#pragma once
// A53 cluster clock on the i.MX8MN: the ARM PLL (a 14xx integer PLL in CCM_ANALOG) feeds all four cores
// through the CCM's core mux (ROOT[49], "CORE_SEL", bit 24).
//
// To change the PLL, the cores are moved to a step clock first: ARM_A53_CLK_ROOT (ROOT[0]) from SYS_PLL1_800M,
// the same step clock Linux uses. Then the PLL is reprogrammed and the cores moved back.
//
// The PLL frequency must suit VDD_ARM (Linux's OPPs for this part: 1200 MHz at 0.85V, 1400 MHz at 0.95V,
// 1500 MHz at 1.00V). Raise the voltage before raising the frequency, and lower the frequency before the voltage.
#include "fsl_device_registers.h"
#include <cstdint>

namespace mdrivlib
{

struct ArmPll {
	static constexpr uint32_t RefMHz = 24;

	// ARM_A53_CLK_ROOT mux inputs (RM: CCM, Clock Root Selects)
	enum A53RootSel : uint32_t { Osc24M = 0, ArmPllOut = 1, SysPll2_500M = 2, SysPll2_1000M = 3, SysPll1_800M = 4 };

	static constexpr uint32_t A53Root = 0;
	static constexpr uint32_t CoreSel = 49; // 0x30389880: bit 24 = 0: ARM_A53_CLK_ROOT, 1: ARM PLL

	struct Divs {
		uint32_t main, pre, post;
	};

	// Fout = 24 MHz * main / (pre * 2^post). Returns false for an unsupported frequency.
	static constexpr bool divs_for(uint32_t MHz, Divs &d) {
		// Integer PLL limits: main 64..1023, pre 1..63, post 0..6. Use pre = 3 (8 MHz reference), and the
		// smallest post that puts the VCO in range (1600..3200 MHz).
		for (uint32_t post = 0; post <= 6; post++) {
			uint32_t vco = MHz << post;
			if (vco < 1600 || vco > 3200)
				continue;
			if ((vco % (RefMHz / 3)) != 0)
				continue;
			d = {vco / (RefMHz / 3), 3, post};
			return d.main >= 64 && d.main <= 1023;
		}
		return false;
	}

	static uint32_t get_MHz() {
		auto gen = CCM_ANALOG->ARM_PLL_GEN_CTRL;
		if (gen & CCM_ANALOG_ARM_PLL_GEN_CTRL_PLL_BYPASS_MASK)
			return RefMHz;
		auto div = CCM_ANALOG->ARM_PLL_FDIV_CTL0;
		uint32_t main = (div & CCM_ANALOG_ARM_PLL_FDIV_CTL0_PLL_MAIN_DIV_MASK) >>
						CCM_ANALOG_ARM_PLL_FDIV_CTL0_PLL_MAIN_DIV_SHIFT;
		uint32_t pre = (div & CCM_ANALOG_ARM_PLL_FDIV_CTL0_PLL_PRE_DIV_MASK) >>
					   CCM_ANALOG_ARM_PLL_FDIV_CTL0_PLL_PRE_DIV_SHIFT;
		uint32_t post = (div & CCM_ANALOG_ARM_PLL_FDIV_CTL0_PLL_POST_DIV_MASK) >>
						CCM_ANALOG_ARM_PLL_FDIV_CTL0_PLL_POST_DIV_SHIFT;
		return pre ? (RefMHz * main / pre) >> post : 0;
	}

	// True if the cores run from the ARM PLL (not the step clock)
	static bool cores_on_pll() {
		return CCM->ROOT[CoreSel].TARGET_ROOT & CCM_TARGET_ROOT_MUX(1);
	}

	// Reprogram the ARM PLL. Call from one core; the others keep running (on the step clock meanwhile).
	static bool set_MHz(uint32_t MHz) {
		Divs d{};
		if (!divs_for(MHz, d))
			return false;

		// Step clock: SYS_PLL1_800M, undivided
		CCM->ROOT[A53Root].TARGET_ROOT = CCM_TARGET_ROOT_ENABLE_MASK | CCM_TARGET_ROOT_MUX(SysPll1_800M);
		CCM->ROOT[CoreSel].TARGET_ROOT_CLR = CCM_TARGET_ROOT_MUX(1);
		__asm volatile("dsb sy; isb");

		auto &gen = CCM_ANALOG->ARM_PLL_GEN_CTRL;
		gen |= CCM_ANALOG_ARM_PLL_GEN_CTRL_PLL_BYPASS_MASK | CCM_ANALOG_ARM_PLL_GEN_CTRL_PLL_LOCK_SEL_MASK;
		gen &= ~CCM_ANALOG_ARM_PLL_GEN_CTRL_PLL_RST_MASK; // reset (active low)
		CCM_ANALOG->ARM_PLL_FDIV_CTL0 = CCM_ANALOG_ARM_PLL_FDIV_CTL0_PLL_MAIN_DIV(d.main) |
										CCM_ANALOG_ARM_PLL_FDIV_CTL0_PLL_PRE_DIV(d.pre) |
										CCM_ANALOG_ARM_PLL_FDIV_CTL0_PLL_POST_DIV(d.post);
		gen |= CCM_ANALOG_ARM_PLL_GEN_CTRL_PLL_RST_MASK;

		// Lock takes ~70us. Give up after a long while rather than hang (the cores stay on the step clock).
		for (uint32_t i = 0; !(gen & CCM_ANALOG_ARM_PLL_GEN_CTRL_PLL_LOCK_MASK); i++) {
			if (i > 10'000'000)
				return false;
		}

		gen &= ~CCM_ANALOG_ARM_PLL_GEN_CTRL_PLL_BYPASS_MASK;
		gen |= CCM_ANALOG_ARM_PLL_GEN_CTRL_PLL_CLKE_MASK;
		__asm volatile("dsb sy; isb");

		CCM->ROOT[CoreSel].TARGET_ROOT_SET = CCM_TARGET_ROOT_MUX(1);
		__asm volatile("dsb sy; isb");
		return true;
	}
};

static_assert([] {
	ArmPll::Divs d{};
	return ArmPll::divs_for(1500, d) && d.main == 375 && d.pre == 3 && d.post == 1;
}());
static_assert([] {
	ArmPll::Divs d{};
	return ArmPll::divs_for(1200, d) && d.main == 300 && d.pre == 3 && d.post == 1;
}());

} // namespace mdrivlib
