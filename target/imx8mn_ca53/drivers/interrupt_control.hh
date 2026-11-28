#pragma once
#include "drivers/stm32xx.h"
#include "drivers/system_reg.hh"

namespace mdrivlib
{

// GICv3 interrupt control for the i.MX8MN A53s at non-secure EL1. Same API as target/stm32mp2_ca35.
//
// SPIs (IDs 32+) are routed to the core that calls enable_irq(). SGIs and PPIs (IDs 0-31) are per-core:
// enable_irq() enables them on the calling core only, in its redistributor.
//
// Priorities: the GIC-500 implements 5 priority bits, but a non-secure write of priority P is stored as
// 0x80 | (P >> 1), so non-secure software has 4 usable bits: [7:4].
// With binary point 4 (IRQ_Initialize()), pri1 sets bits [7:5] (preemption level, 0-7) and pri2 sets bit [4]
// (subpriority, 0-1).
// TODO: verify the preemption grouping on hardware.
struct InterruptControl {
	InterruptControl() = delete;

	static void set_irq_priority(IRQn_Type irqn, uint32_t pri1, uint32_t pri2) {
		pri1 = pri1 > 0b111 ? 0b111 : pri1;
		pri2 = pri2 > 0b1 ? 0b1 : pri2;
		auto pri = (pri1 << 5) | (pri2 << 4);
		GIC_SetPriority(irqn, pri); // goes to the redistributor for SGIs/PPIs
	}

	static void disable_irq(IRQn_Type irqn) {
		GIC_DisableIRQ(irqn);
	}

	enum TriggerType { LevelTriggered = 0b01, EdgeTriggered = 0b10 };

	static void enable_irq(IRQn_Type irqn, TriggerType trig = EdgeTriggered) {
		GIC_DisableIRQ(irqn);

		uint32_t cfg = (trig == LevelTriggered) ? 0b00 : 0b10;
		if (irqn < 32) {
			// SGIs are always edge-triggered. PPIs: config is in this core's redistributor (GICR_ICFGR1).
			auto *rd = sgi_ppi_regs();
			if (irqn >= 16)
				set_cfg(rd->ICFGR[1], irqn - 16, cfg);
			rd->ICPENDR[0] = 1U << irqn;
		} else {
			set_cfg(GICDistributor->ICFGR[irqn / 16], irqn % 16, cfg);
			GIC_ClearPendingIRQ(irqn);
		}

		// Routes SPIs to this core (IROUTER), and enables (SPIs in the distributor, SGIs/PPIs in this
		// core's redistributor)
		GIC_EnableIRQ(irqn);
	}

	static void reenable_irq(IRQn_Type irqn) {
		GIC_EnableIRQ(irqn);
	}

	static bool is_enabled_irq(IRQn_Type irqn) {
		if (irqn < 32)
			return (sgi_ppi_regs()->ISENABLER[0] >> irqn) & 1;
		return GIC_GetEnableIRQ(irqn);
	}

private:
	static GICDistributor_Type *sgi_ppi_regs() {
		return static_cast<GICDistributor_Type *>(GIC_GetRdistSGIBase(GIC_GetRdist()));
	}

	static void set_cfg(volatile uint32_t &icfgr, uint32_t field, uint32_t cfg) {
		auto shift = field * 2;
		icfgr = (icfgr & ~(0b11U << shift)) | (cfg << shift);
	}
};

} // namespace mdrivlib
