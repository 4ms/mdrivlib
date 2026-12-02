#pragma once
#include "drivers/gpc.hh"
#include "drivers/stm32xx.h"
#include <cstdint>
#include <cstdio>

namespace mdrivlib
{

// The i.MX8MN's GPU subsystem (GPUMIX: the Vivante GC7000UL at 0x38000000): its clocks and power domain, so the GPU's
// registers can be reached. As Linux (imx8mn.dtsi's gpu node and pgc_gpumix, clk-imx8mn.c):
//   GPU_PLL 1200MHz; GPU_CORE and GPU_SHADER from it; GPU_AXI 800MHz and GPU_AHB 400MHz from SYS_PLL1_800M; the gates
//   (GPU_CORE_ROOT: CCGR79, GPU_BUS_ROOT: CCGR87); then the GPUMIX power domain.
// (Linux runs the core and shader at 600MHz (GPU_PLL / 2), the device tree asks for 400MHz (/ 3). 600MHz may need the
// overdrive voltage.)
struct GpuMix {
	static constexpr uint32_t GpuPllHz = 1'200'000'000;

	static bool init(uint32_t core_div = 3) {
		if (!init_gpu_pll())
			return false;

		set_root(GpuCoreRoot, 1, core_div);	  // GPU_PLL
		set_root(GpuShaderRoot, 1, core_div); // GPU_PLL
		set_root(GpuAxiRoot, 1, 1);			  // SYS_PLL1_800M
		set_root(GpuAhbRoot, 1, 2);			  // SYS_PLL1_800M / 2

		// The gates. A write only changes this domain's setting.
		CCM->CCGR[GpuCoreCcgr].CCGR_SET = 0x3333;
		CCM->CCGR[GpuBusCcgr].CCGR_SET = 0x3333;
		CCM->PLL_CTRL[GpuPllGate].PLL_CTRL = CCM->PLL_CTRL[GpuPllGate].PLL_CTRL | 0x3333;
		__DSB();

		if (!Gpc::power_up(Gpc::GpuMix)) {
			printf("GpuMix: GPUMIX power domain didn't power up\n");
			return false;
		}
		HAL_Delay(1);
		return true;
	}

	static uint32_t core_clock_hz(uint32_t core_div = 3) {
		return GpuPllHz / core_div;
	}

private:
	// CCM clock roots (CCM_TARGET_ROOTn: offset 0x8000 + n * 0x80), gates (CCM_CCGRn), and the PLL output gate
	static constexpr unsigned GpuCoreRoot = 3;	 // 0x8180
	static constexpr unsigned GpuShaderRoot = 4; // 0x8200
	static constexpr unsigned GpuAxiRoot = 24;	 // 0x8c00
	static constexpr unsigned GpuAhbRoot = 25;	 // 0x8c80
	static constexpr unsigned GpuCoreCcgr = 79;	 // 0x44f0
	static constexpr unsigned GpuBusCcgr = 87;	 // 0x4570
	static constexpr unsigned GpuPllGate = 13;	 // CCM_PLL_CTRL13 (fsl_clock.h's kCLOCK_GpuPllGate)

	static void set_root(unsigned n, uint32_t mux, uint32_t div) {
		CCM->ROOT[n].TARGET_ROOT = CCM_TARGET_ROOT_ENABLE_MASK | CCM_TARGET_ROOT_MUX(mux) |
								   CCM_TARGET_ROOT_PRE_PODF(0) | CCM_TARGET_ROOT_POST_PODF(div - 1);
	}

	// The 14xx integer PLL: 24MHz * 300 / 3 / 2^1 = 1200MHz (as Linux runs it)
	static bool init_gpu_pll() {
		constexpr uint32_t MainDiv = 300, PreDiv = 3, PostDiv = 1;
		constexpr uint32_t Div = CCM_ANALOG_GPU_PLL_FDIV_CTL0_PLL_MAIN_DIV(MainDiv) |
								 CCM_ANALOG_GPU_PLL_FDIV_CTL0_PLL_PRE_DIV(PreDiv) |
								 CCM_ANALOG_GPU_PLL_FDIV_CTL0_PLL_POST_DIV(PostDiv);

		auto &gen = CCM_ANALOG->GPU_PLL_GEN_CTRL;
		auto &div = CCM_ANALOG->GPU_PLL_FDIV_CTL0;
		if ((gen & CCM_ANALOG_GPU_PLL_GEN_CTRL_PLL_LOCK_MASK) && !(gen & CCM_ANALOG_GPU_PLL_GEN_CTRL_PLL_BYPASS_MASK) &&
			(gen & CCM_ANALOG_GPU_PLL_GEN_CTRL_PLL_CLKE_MASK) && div == Div)
			return true;

		// Bypass, reset, set the dividers (24MHz reference), out of reset, lock, out of bypass, output on
		gen = gen | CCM_ANALOG_GPU_PLL_GEN_CTRL_PLL_BYPASS_MASK;
		gen = gen & ~CCM_ANALOG_GPU_PLL_GEN_CTRL_PLL_RST_MASK;
		gen = gen & ~CCM_ANALOG_GPU_PLL_GEN_CTRL_PLL_REF_CLK_SEL_MASK;
		div = Div;
		gen = gen | CCM_ANALOG_GPU_PLL_GEN_CTRL_PLL_RST_MASK;
		for (auto start = HAL_GetTick(); !(gen & CCM_ANALOG_GPU_PLL_GEN_CTRL_PLL_LOCK_MASK);) {
			if (HAL_GetTick() - start > 10) {
				printf("GpuMix: GPU_PLL didn't lock (GEN_CTRL %08x)\n", unsigned(gen));
				return false;
			}
		}
		gen = gen & ~CCM_ANALOG_GPU_PLL_GEN_CTRL_PLL_BYPASS_MASK;
		gen = gen | CCM_ANALOG_GPU_PLL_GEN_CTRL_PLL_CLKE_MASK;
		return true;
	}
};

} // namespace mdrivlib
