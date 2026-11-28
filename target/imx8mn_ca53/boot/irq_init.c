// GICv3 (GIC-500) setup for the i.MX8MN A53s, at non-secure EL1.
//
// BL31 has done the secure setup: affinity routing is on, and the SPIs are non-secure Group 1.
// From the non-secure side, the group registers read as zero and ignore writes, so GIC_DistInit()'s
// group setup has no effect, and everything else it does is allowed.
#include "fsl_device_registers.h"
#include <stdint.h>

// Number of interrupt IDs the distributor implements (SGIs + PPIs + SPIs)
static unsigned num_irqs(void) {
	return 32U * ((GIC_DistributorInfo() & 0x1FU) + 1U);
}

// The redistributor of the calling core: its SGI/PPI registers have the same layout as the
// distributor's first registers.
static GICDistributor_Type *this_core_sgi_ppi(void) {
	return (GICDistributor_Type *)GIC_GetRdistSGIBase(GIC_GetRdist());
}

// Distributor (SPIs): call once, on core 0, before IRQ_Initialize()
void IRQ_Dist_Initialize(void) {
	// Disables the distributor, then sets every SPI disabled, level-triggered, mid priority,
	// and enables the distributor with ARE_NS and Group 1.
	GIC_DistInit();

	// Clear any SPIs left pending or active (e.g. by U-Boot or a halted debug session)
	unsigned n = num_irqs();
	for (unsigned i = 32; i < n; i += 32) {
		GICDistributor->ICPENDR[i / 32U] = 0xFFFFFFFFU;
		GICDistributor->ICACTIVER[i / 32U] = 0xFFFFFFFFU;
	}
	__DSB();
}

// This core's redistributor and CPU interface: call on every core
int32_t IRQ_Initialize(void) {
	// Wake the redistributor (BL31 usually has), and set every SGI/PPI disabled at mid priority
	GIC_RedistInit();

	// Clear any SGIs/PPIs left pending or active on this core
	GICDistributor_Type *rd = this_core_sgi_ppi();
	rd->ICPENDR[0] = 0xFFFFFFFFU;
	rd->ICACTIVER[0] = 0xFFFFFFFFU;
	__DSB();

	// Interface: priority mask, binary point, enable Group 1
	GIC_CPUInterfaceInit();

	// Drain anything already acknowledged-but-pending from before we started (e.g. a debugger reset
	// us during an ISR): ack and EOI until there's nothing left
	unsigned n = num_irqs();
	for (unsigned tries = 0; tries < n; tries++) {
		uint32_t intid = (uint32_t)GIC_AcknowledgePending() & 0xFFFFFFU;
		if (intid >= 1020U)
			break;
		GIC_EndInterrupt((IRQn_Type)intid);
	}

	// Priority mask: allow all priorities.
	// Binary point 4: group priority is bits [7:5], subpriority [4:0]. See interrupt_control.hh for how
	// priorities look from the non-secure side.
	GIC_SetInterfacePriorityMask(0xFFU);
	GIC_SetBinaryPoint(4);
	__ISB();

	return 0;
}
