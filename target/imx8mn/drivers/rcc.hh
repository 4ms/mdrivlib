#pragma once

// i.MX8MN: the clock gates that mdrivlib's shared drivers turn on through RCC_Enable (as on the STM32), where the
// i.MX8MN has nothing to do.

namespace mdrivlib::RCC_Enable
{
// drivers/inter_core_comm.hh: the IPCC is emulated in memory (drivers/ipcc.hh)
struct IPCC_ {
	static void set() {
	}
};
} // namespace mdrivlib::RCC_Enable
