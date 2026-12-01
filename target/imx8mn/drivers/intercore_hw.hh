#pragma once
#include <cstdint>

// i.MX8MN: what the A53s and the M7 share to emulate the STM32MP's HSEM interrupts and IPCC (see hsem.hh,
// ipcc.hh), and the Messaging Unit (MU) that signals between them.
//
// The block is at _INTERCORE_HW, a linker symbol both cores' linker scripts must define at the same address, in
// memory that both see uncached (the A53s map it non-cacheable, the M7's MPU too). Its contents must be zeroed
// before either core uses it (the A53s do, before starting the M7: IntercoreHW::init()).

namespace mdrivlib
{

struct IntercoreHW {
	// IPCC: one flag per channel. 0: the initiator's turn (it may send), 1: the responder's turn.
	volatile uint32_t ipcc_flags[16];

	// HSEM unlock interrupts: unlock_events[cpu][sem] is set to 1 when the other CPU unlocks semaphore sem
	// while cpu has its interrupt enabled. cpu: 0 = the A53s, 1 = the M7.
	volatile uint8_t unlock_events[2][16];
	// Which semaphores' interrupts each CPU has enabled (bit n = semaphore n)
	volatile uint32_t unlock_isr_enabled[2];

	// The M7's boot breadcrumbs (CoproController::BreadcrumbResetRan, BreadcrumbReachedMain), which its startup
	// writes (target/imx8mn_cm7/boot/startup_cm7.cc)
	volatile uint32_t m7_breadcrumbs[2];

	static IntercoreHW &get();
	static void init();
};

// This CPU's number (0 = A53s, 1 = M7), as the SEMA4 and IntercoreHW see it
#if defined(CORE_CA53)
inline constexpr unsigned IntercoreThisCpu = 0;
#elif defined(CORE_CM7)
inline constexpr unsigned IntercoreThisCpu = 1;
#else
#error "Define CORE_CA53 or CORE_CM7"
#endif
inline constexpr unsigned IntercoreOtherCpu = 1 - IntercoreThisCpu;

} // namespace mdrivlib

extern "C" char _INTERCORE_HW[]; // linker script

inline mdrivlib::IntercoreHW &mdrivlib::IntercoreHW::get() {
	return *reinterpret_cast<IntercoreHW *>(_INTERCORE_HW);
}

inline void mdrivlib::IntercoreHW::init() {
	auto &hw = get();
	for (auto &f : hw.ipcc_flags)
		f = 0;
	for (auto &cpu : hw.unlock_events)
		for (auto &e : cpu)
			e = 0;
	hw.unlock_isr_enabled[0] = 0;
	hw.unlock_isr_enabled[1] = 0;
	hw.m7_breadcrumbs[0] = 0;
	hw.m7_breadcrumbs[1] = 0;
}
