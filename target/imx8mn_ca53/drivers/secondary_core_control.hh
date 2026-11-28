#pragma once
#include "drivers/smc.hh"
#include "drivers/stm32xx.h"
#include "drivers/system_reg.hh"
#include <cstdint>

namespace mdrivlib
{

// Starts cores 1-3 of the A53 cluster with PSCI (TF-A BL31), and sends SGIs between cores.
struct SecondaryCore {
	static constexpr uint64_t PSCI_VERSION = 0x84000000ULL;
	static constexpr uint64_t PSCI_CPU_ON_AARCH64 = 0xC4000003ULL;
	static constexpr uint64_t PSCI_AFFINITY_INFO_AARCH64 = 0xC4000004ULL;

	static constexpr uint32_t NumCores = 4;

	// PSCI return codes
	enum : int64_t {
		PSCI_SUCCESS = 0,
		PSCI_NOT_SUPPORTED = -1,
		PSCI_INVALID_PARAMS = -2,
		PSCI_DENIED = -3,
		PSCI_ALREADY_ON = -4,
		PSCI_ON_PENDING = -5,
		PSCI_INTERNAL_FAILURE = -6,
	};

	// MPIDR of core n in this cluster (Aff0 = n)
	static uint64_t mpidr_of(uint32_t core) {
		uint64_t mpidr;
		asm volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
		// Keep Aff1-Aff3, set Aff0 (drop the U and MT bits and RES1 bit 31)
		return (mpidr & 0xFF'0000'FF00ULL) | (core & 0xFF);
	}

	// Start core `core` (1-3) at `entry` (normally aux_core_startup from boot/aux_core_startup.s,
	// which calls aux_main(context)). BL31 enters it at EL2 with its MMU and caches off.
	// Returns 0 on success, or a PSCI error code.
	static int64_t start(uint32_t core, void (*entry)(), uint64_t context = 0) {
		if (core == 0 || core >= NumCores)
			return PSCI_INVALID_PARAMS;

		// Anything the new core reads before it turns its caches on must be in memory
		dsb_sy();

		auto ret = smc_call(PSCI_CPU_ON_AARCH64, mpidr_of(core), (uint64_t)entry, context, 0, 0, 0, 0);
		return static_cast<int64_t>(ret.a0);
	}

	// Same as target/stm32mp2_ca35: start core 1
	static int64_t start(void (*entry)(), uint64_t context = 0) {
		return start(1, entry, context);
	}

	// 0 = on, 1 = off, 2 = on pending, or a PSCI error code
	static int64_t affinity_info(uint32_t core) {
		auto ret = smc_call(PSCI_AFFINITY_INFO_AARCH64, mpidr_of(core), 0, 0, 0, 0, 0, 0);
		return static_cast<int64_t>(ret.a0);
	}

	// PSCI version: major in [31:16], minor in [15:0]
	static uint32_t psci_version() {
		return static_cast<uint32_t>(smc_call(PSCI_VERSION, 0, 0, 0, 0, 0, 0, 0).a0);
	}

	// Send a Software Generated Interrupt (0-15) to cores in this cluster.
	// target_list: bit per core (0b0010 = core 1, 0b1110 = cores 1-3)
	static void send_sgi(IRQn_Type sgi_irqn, uint32_t target_list) {
		GIC_SendSGI(sgi_irqn, mpidr_of(0), static_cast<uint16_t>(target_list));
	}
};

} // namespace mdrivlib
