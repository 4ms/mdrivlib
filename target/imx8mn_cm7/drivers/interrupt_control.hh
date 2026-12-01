#pragma once
#include "drivers/stm32xx.h"

// NVIC control for the i.MX8MN's Cortex-M7. Same API as the other targets (e.g. stm32mp2_cm33).

namespace mdrivlib
{
struct InterruptControl {
	InterruptControl() = delete;

	static void SetVectorTable(uint32_t addr) {
		SCB->VTOR = addr;
	}

	static void set_irq_priority(IRQn_Type irqn, uint32_t pri1, uint32_t pri2) {
		auto pri = NVIC_EncodePriority(NVIC_GetPriorityGrouping(), pri1, pri2);
		NVIC_SetPriority(irqn, pri);
	}

	static void disable_irq(IRQn_Type irqn) {
		NVIC_DisableIRQ(irqn);
	}

	// TriggerType is for API compatibility with the A53s (GIC)
	enum TriggerType { LevelTriggered = 0b01, EdgeTriggered = 0b10 };
	static void enable_irq(IRQn_Type irqn, TriggerType = EdgeTriggered) {
		NVIC_EnableIRQ(irqn);
	}

	static void reenable_irq(IRQn_Type irqn) {
		NVIC_EnableIRQ(irqn);
	}

	static bool is_enabled_irq(IRQn_Type irqn) {
		return NVIC_GetEnableIRQ(irqn);
	}
};
} // namespace mdrivlib
