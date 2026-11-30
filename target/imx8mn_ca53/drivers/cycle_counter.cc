#include "drivers/cycle_counter.hh"

namespace mdrivlib
{
// The PMU cycle counter (PMCCNTR_EL0): counts CPU clock cycles at EL0 and EL1.
// The counter is per core: init() enables it on the core that calls it (each core that measures must
// construct a CycleCounter, or call init(), first). EL2 leaves the PMU to EL1 (boot/el2.S: MDCR_EL2).
void CycleCounter::init() {
	uint64_t pmcr;
	asm volatile("mrs %0, pmcr_el0" : "=r"(pmcr));
	pmcr = (pmcr & ~(1ULL << 3)) | 1; // D = 0 (count every cycle), E = 1
	asm volatile("msr pmcr_el0, %0" ::"r"(pmcr));
	asm volatile("msr pmccfiltr_el0, xzr");
	asm volatile("msr pmcntenset_el0, %0" ::"r"(1ULL << 31));
	asm volatile("isb");
}

uint32_t CycleCounter::read_cycle_count() {
	uint64_t v;
	asm volatile("mrs %0, pmccntr_el0" : "=r"(v));
	return uint32_t(v);
}
} // namespace mdrivlib
