// Startup for the i.MX8MN's Cortex-M7, for an image that runs from DDR (or the TCMs) at the address it's linked to.
//
// The M7 boots from its ITCM: it takes its initial stack pointer and reset vector from ITCM words 0 and 1. So the
// loader (the A53s: drivers/copro_control.hh) copies the image to where it's linked, writes those two words into
// the ITCM, and takes the M7 out of reset. Reset_Handler then points VTOR at the vector table here.
//
// Every external interrupt goes to IRQ_Dispatch (drivers/interrupt_handler.cc), which calls the handler registered
// with mdrivlib's InterruptManager. The fault handlers are weak: the app can define them.
//
// The image's .data is in place (the loader copied the whole image), so only .bss is cleared.
//
// Order: FPU on, VTOR, breadcrumb 0, system_init() (the app's: MPU, caches...), clear .bss, static constructors,
// breadcrumb 1, main().
#include "drivers/copro_breadcrumbs.hh"
#include "drivers/intercore_hw.hh"
#include <array>
#include <cstdint>

extern "C" {
extern uint32_t __bss_start__[];
extern uint32_t __bss_end__[];
extern uint32_t __StackTop[];
extern void (*__preinit_array_start[])();
extern void (*__preinit_array_end[])();
extern void (*__init_array_start[])();
extern void (*__init_array_end[])();

int main();
void IRQ_Dispatch();

__attribute__((weak)) void system_init() {
}

void Reset_Handler();
void __attribute__((weak)) Default_Handler() {
	while (true)
		;
}
void NMI_Handler() __attribute__((weak, alias("Default_Handler")));
void HardFault_Handler() __attribute__((weak, alias("Default_Handler")));
void MemManage_Handler() __attribute__((weak, alias("Default_Handler")));
void BusFault_Handler() __attribute__((weak, alias("Default_Handler")));
void UsageFault_Handler() __attribute__((weak, alias("Default_Handler")));
void SVC_Handler() __attribute__((weak, alias("Default_Handler")));
void DebugMon_Handler() __attribute__((weak, alias("Default_Handler")));
void PendSV_Handler() __attribute__((weak, alias("Default_Handler")));
void SysTick_Handler() __attribute__((weak, alias("Default_Handler")));
}

namespace
{
volatile uint32_t &SCB_CPACR = *reinterpret_cast<volatile uint32_t *>(0xE000ED88);
volatile uint32_t &SCB_VTOR = *reinterpret_cast<volatile uint32_t *>(0xE000ED08);

constexpr unsigned NumIRQs = 128; // MIMX8MN6_cm7: NUMBER_OF_INT_VECTORS 144 = 16 + 128

using Vector = void (*)();

struct VectorTable {
	uint32_t *stack;
	Vector core[15];
	std::array<Vector, NumIRQs> irqs;
};

constexpr std::array<Vector, NumIRQs> all_irq_dispatch() {
	std::array<Vector, NumIRQs> a{};
	for (auto &v : a)
		v = IRQ_Dispatch;
	return a;
}

// VTOR needs the table aligned to its size rounded up to a power of 2
__attribute__((section(".isr_vector"), used)) alignas(1024) const VectorTable vector_table = {
	.stack = __StackTop,
	.core =
		{
			Reset_Handler,
			NMI_Handler,
			HardFault_Handler,
			MemManage_Handler,
			BusFault_Handler,
			UsageFault_Handler,
			nullptr,
			nullptr,
			nullptr,
			nullptr,
			SVC_Handler,
			DebugMon_Handler,
			nullptr,
			PendSV_Handler,
			SysTick_Handler,
		},
	.irqs = all_irq_dispatch(),
};
} // namespace

extern "C" void __attribute__((used, noreturn)) Reset_Handler() {
	// FPU: full access to CP10 and CP11
	SCB_CPACR = SCB_CPACR | (0xFu << 20);
	asm volatile("dsb\n isb" ::: "memory");

	SCB_VTOR = reinterpret_cast<uint32_t>(&vector_table);
	asm volatile("dsb\n isb" ::: "memory");

	auto &hw = mdrivlib::IntercoreHW::get();
	hw.m7_breadcrumbs[0] = mdrivlib::CoproBreadcrumbs::ResetRan;

	system_init();

	for (auto *p = __bss_start__; p < __bss_end__; p++)
		*p = 0;

	for (auto *f = __preinit_array_start; f < __preinit_array_end; f++)
		(*f)();
	for (auto *f = __init_array_start; f < __init_array_end; f++)
		(*f)();

	hw.m7_breadcrumbs[1] = mdrivlib::CoproBreadcrumbs::ReachedMain;
	asm volatile("dsb" ::: "memory");

	main();

	while (true)
		;
}
