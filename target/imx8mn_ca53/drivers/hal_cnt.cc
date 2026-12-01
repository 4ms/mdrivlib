// Generic-timer (CNTPCT) timebase for the A53: provides HAL_GetTick(), udelay() and mdelay().
// The counter frequency (CNTFRQ_EL0) is set by TF-A: 8 MHz on the i.MX8MN.
// It's read on first use, so these work in C++ static constructors.
// From target/stm32mp2_ca35/drivers/hal_cnt.cc, without the ST HAL hooks.
#include "drivers/system_reg.hh"
#include <cstdint>

using namespace mdrivlib;

static uint32_t cntfreq_kHz;
static uint32_t cntfreq_MHz;

static void read_counter_freq() {
	auto cntfreq_Hz = read_cntfreq();
	cntfreq_kHz = cntfreq_Hz / 1000;
	cntfreq_MHz = cntfreq_Hz / 1000000;
}

static uint32_t ticks_per_ms() {
	if (cntfreq_kHz == 0) [[unlikely]]
		read_counter_freq();
	return cntfreq_kHz;
}

static uint32_t ticks_per_us() {
	if (cntfreq_MHz == 0) [[unlikely]]
		read_counter_freq();
	return cntfreq_MHz;
}

extern "C" void udelay(unsigned int us) {
	auto now = read_cntpct();
	while ((read_cntpct() - now) < (uint64_t(us) * ticks_per_us()))
		;
}

extern "C" void mdelay(unsigned int ms) {
	auto now = read_cntpct();
	while ((read_cntpct() - now) < (uint64_t(ms) * ticks_per_ms()))
		;
}

extern "C" uint32_t HAL_GetTick(void) {
	return read_cntpct() / ticks_per_ms();
}

extern "C" void HAL_Delay(uint32_t ms) {
	mdelay(ms);
}
