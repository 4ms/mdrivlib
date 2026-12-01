// HAL timebase for the i.MX8MN's Cortex-M7, from the system counter (SYS_CTR): the counter that drives the A53s'
// generic timer (CNTPCT, 8 MHz). So both CPUs share one timebase, and no SysTick interrupt is needed.
// The M7 reads it through the counter's read frame (SYS_CTR_RD, 0x306A0000).
#include <cstdint>

namespace
{
struct SysCtrRead {
	uint32_t reserved[2];
	volatile uint32_t CNTCV0; // low 32 bits
	volatile uint32_t CNTCV1; // high 24 bits
};
SysCtrRead &sysctr() {
	return *reinterpret_cast<SysCtrRead *>(0x306A0000);
}

// TF-A sets the counter's frequency (CNTFID0) to 8 MHz, the 24 MHz oscillator / 3
constexpr uint32_t CounterHz = 8'000'000;
constexpr uint32_t TicksPerMs = CounterHz / 1000;
constexpr uint32_t TicksPerUs = CounterHz / 1000000;
} // namespace

// Re-reads if the upper half changed
extern "C" uint64_t sysctr_read_counter() {
	uint32_t hi, lo;
	do {
		hi = sysctr().CNTCV1;
		lo = sysctr().CNTCV0;
	} while (hi != sysctr().CNTCV1);
	return (uint64_t(hi) << 32) | lo;
}

extern "C" uint32_t sysctr_counter_freq() {
	return CounterHz;
}

extern "C" uint32_t HAL_GetTick(void) {
	return uint32_t(sysctr_read_counter() / TicksPerMs);
}

extern "C" void udelay(unsigned int us) {
	auto start = sysctr_read_counter();
	while ((sysctr_read_counter() - start) < uint64_t(us) * TicksPerUs)
		;
}

extern "C" void mdelay(unsigned int ms) {
	auto start = sysctr_read_counter();
	while ((sysctr_read_counter() - start) < uint64_t(ms) * TicksPerMs)
		;
}

extern "C" void HAL_Delay(uint32_t ms) {
	mdelay(ms);
}
