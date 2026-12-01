#pragma once
#include "drivers/intercore_hw.hh"
#include "drivers/mu.hh"
#include "drivers/stm32xx.h"
#include <cstddef>
#include <cstdint>

// The STM32MP's IPCC half-duplex channels for the i.MX8MN (A53s <-> M7), with the API that drivers/
// inter_core_comm.hh uses, so MetaModule's inter-core messages work unchanged.
//
// A half-duplex channel is one flag, which says whose turn it is: 0 = the initiator's (IPCC_<1>), 1 = the
// responder's (IPCC_<2>). Each side changes it only on its own turn, so a plain shared word works (IntercoreHW,
// uncached on both CPUs). Changing it also raises MU general purpose interrupt 1 on the other CPU, for code that
// waits for it (nothing does yet: the users poll).

namespace mdrivlib
{

// N: 1 = the initiator's side of a channel, 2 = the responder's (not which CPU: either can be either)
template<size_t N>
struct IPCC_ {
	static_assert(N == 1 || N == 2, "IPCC has sides 1 (initiator) and 2 (responder)");

	static constexpr uint32_t NumChannels = 16;

	// Clears every channel (the initiator's turn). Call once, from the A53s, before starting the M7.
	static void init_peripheral() {
		for (auto &f : IntercoreHW::get().ipcc_flags)
			f = 0;
	}

	template<uint32_t Chan>
	struct HalfDuplexMode {
		static_assert(Chan < NumChannels);

		static bool is_my_turn() {
			return IntercoreHW::get().ipcc_flags[Chan] == (N == 1 ? 0u : 1u);
		}

		static void notify_other() {
#if defined(CORE_CA53)
			asm volatile("dmb sy" ::: "memory");
#else
			asm volatile("dmb" ::: "memory");
#endif
			IntercoreHW::get().ipcc_flags[Chan] = (N == 1 ? 1u : 0u);
			MU::raise_other(MU::IpccGI);
		}
	};
};

} // namespace mdrivlib
