#pragma once
#include "drivers/interrupt.hh"
#include "drivers/intercore_hw.hh"
#include "drivers/mu.hh"
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>

// Hardware semaphores for the i.MX8MN, between the A53s and the M7, with the same API as the STM32MP's HSEM
// (target/stm32mp2/drivers/hsem.hh), so MetaModule's shared code (audio, sync_params, the console) uses it
// unchanged.
//
// Built on the SEMA4 (16 gates). A gate knows only which CPU holds it (the A53s are one CPU, the M7 the other:
// their RDC domains), not which core or process. The STM32 HSEM also tells processes apart (lock(processID)),
// and MetaModule uses that between the A53 cores (e.g. SyncParams: the audio on core 0, the GUI on core 1). So
// each CPU also keeps the owning process ID in its own memory (an atomic: the A53 cores are cache-coherent), and
// a lock is taken in two steps: the process ID on this CPU, then the gate.
//
// Interrupts: the STM32 HSEM interrupts a core when a semaphore it watches is unlocked. The SEMA4 only notifies a
// CPU that tried to lock a gate and failed, so instead unlock() sets the other CPU's event flag for the
// semaphore (IntercoreHW, if it enabled that semaphore's interrupt) and raises MU general purpose interrupt 0.
// The other CPU's handler (HWSemaphoreGlobalBase::enable_all_handlers()) calls the semaphores' callbacks.
//
// One-step lock() = lock(0), as on the STM32 (process ID 0).

namespace mdrivlib
{

enum class HWSemaphoreFlag {
	LockFailed = 0,
	LockedOk = 1,
};

inline constexpr uint32_t HSemNumSemaphores = 16;

namespace HSemDetail
{
struct Sema4Regs {
	volatile uint8_t GATE[16];
};
inline Sema4Regs &sema4() {
	return *reinterpret_cast<Sema4Regs *>(0x30AC0000);
}

// SEMA4 gate value when this CPU holds it: its RDC domain + 1 (TF-A puts the A53s in domain 0, the M7 in 1)
inline constexpr uint8_t GateLockedByThisCpu = IntercoreThisCpu + 1;

// The process on this CPU that holds each semaphore: its process ID + 1, or 0 for none (so it's zero-initialized,
// and usable in static constructors)
inline constexpr uint32_t NoOwner = 0;
inline std::array<std::atomic<uint32_t>, HSemNumSemaphores> owner{};

inline void barrier() {
#if defined(CORE_CA53)
	asm volatile("dmb sy" ::: "memory");
#else
	asm volatile("dmb" ::: "memory");
#endif
}
} // namespace HSemDetail

template<uint32_t SemaphoreID>
struct HWSemaphore {
	static_assert(SemaphoreID < HSemNumSemaphores, "i.MX8MN SEMA4 has semaphores 0 to 15");

	HWSemaphore() = delete;

	static HWSemaphoreFlag lock() {
		return lock(0);
	}

	static HWSemaphoreFlag lock(uint32_t processID) {
		using namespace HSemDetail;
		auto &own = owner[SemaphoreID];

		uint32_t expected = NoOwner;
		if (!own.compare_exchange_strong(expected, processID + 1, std::memory_order_acquire)) {
			// Held on this CPU: by us (taking it again succeeds, as on the STM32), or another process
			return expected == processID + 1 ? HWSemaphoreFlag::LockedOk : HWSemaphoreFlag::LockFailed;
		}

		auto &gate = sema4().GATE[SemaphoreID];
		gate = GateLockedByThisCpu;
		if (gate != GateLockedByThisCpu) {
			own.store(NoOwner, std::memory_order_release);
			return HWSemaphoreFlag::LockFailed;
		}

		barrier();
		return HWSemaphoreFlag::LockedOk;
	}

	static void unlock() {
		unlock(0);
	}

	// As on the STM32, an unlock by a process that doesn't hold it does nothing
	static void unlock(uint32_t processID) {
		using namespace HSemDetail;
		auto &own = owner[SemaphoreID];
		if (own.load(std::memory_order_relaxed) != processID + 1)
			return;

		barrier();
		sema4().GATE[SemaphoreID] = 0;
		own.store(NoOwner, std::memory_order_release);

		notify_other_cpu();
	}

	static void unlock_nonrecursive(uint32_t processID) {
		disable_channel_ISR();
		unlock(processID);
		enable_channel_ISR();
	}

	static bool is_locked() {
		return HSemDetail::sema4().GATE[SemaphoreID] != 0;
	}

	// Interrupts (when the other CPU unlocks the semaphore)
	static void enable_channel_ISR() {
		auto &hw = IntercoreHW::get();
		hw.unlock_isr_enabled[IntercoreThisCpu] = hw.unlock_isr_enabled[IntercoreThisCpu] | (1u << SemaphoreID);
	}

	static void disable_channel_ISR() {
		auto &hw = IntercoreHW::get();
		hw.unlock_isr_enabled[IntercoreThisCpu] = hw.unlock_isr_enabled[IntercoreThisCpu] & ~(1u << SemaphoreID);
	}

	static void clear_ISR() {
		IntercoreHW::get().unlock_events[IntercoreThisCpu][SemaphoreID] = 0;
	}

	static bool is_ISR_triggered_and_enabled() {
		auto &hw = IntercoreHW::get();
		return hw.unlock_events[IntercoreThisCpu][SemaphoreID] &&
			   (hw.unlock_isr_enabled[IntercoreThisCpu] & (1u << SemaphoreID));
	}

private:
	static void notify_other_cpu() {
		auto &hw = IntercoreHW::get();
		if (hw.unlock_isr_enabled[IntercoreOtherCpu] & (1u << SemaphoreID)) {
			hw.unlock_events[IntercoreOtherCpu][SemaphoreID] = 1;
			HSemDetail::barrier();
			MU::raise_other(MU::HsemGI);
		}
	}
};

struct HWSemaphoreGlobalBase {
	using CallbackT = std::function<void(void)>;

	// Call once, from the A53s, before starting the M7: unlocks every gate (the M7 must be in reset)
	static void init_peripheral() {
		for (unsigned i = 0; i < HSemNumSemaphores; i++) {
			auto &gate = HSemDetail::sema4().GATE[i];
			if (gate == HSemDetail::GateLockedByThisCpu)
				gate = 0;
		}
		auto &hw = IntercoreHW::get();
		for (auto &e : hw.unlock_events[0])
			e = 0;
		for (auto &e : hw.unlock_events[1])
			e = 0;
		hw.unlock_isr_enabled[0] = 0;
		hw.unlock_isr_enabled[1] = 0;
	}

	template<unsigned SemaphoreID>
	static void register_channel_ISR(CallbackT &&func) {
		static_assert(SemaphoreID < HSemNumSemaphores, "i.MX8MN SEMA4 has semaphores 0 to 15");
		funcs[SemaphoreID] = std::move(func);
	}

	// Handles the MU interrupt for the unlock events (MU general purpose interrupt 0). On the A53s, SPIs go to the
	// core that calls this.
	static void enable_all_handlers(unsigned pri1 = 0, unsigned pri2 = 0) {
		constexpr auto irqn = static_cast<IRQn_Type>(IntercoreThisCpu == 0 ? MU::A53_IRQn : MU::M7_IRQn);
		InterruptManager::register_and_start_isr(irqn, pri1, pri2, [] { handle_mu_irq(); });
		MU::enable_gi(MU::HsemGI);
	}

	// Call from the MU interrupt handler, if the app has its own (enable_all_handlers() registers this)
	static void handle_mu_irq() {
		if (MU::take_gi(MU::HsemGI))
			handle_all();
	}

	static void handle_all() {
		[]<size_t... Is>(std::index_sequence<Is...>) {
			(handle_isr<Is>(), ...);
		}(std::make_index_sequence<HSemNumSemaphores>{});
	}

	template<unsigned SemaphoreID>
	static void handle_isr() {
		if (HWSemaphore<SemaphoreID>::is_ISR_triggered_and_enabled()) {
			HWSemaphore<SemaphoreID>::clear_ISR();
			if (funcs[SemaphoreID])
				funcs[SemaphoreID]();
		}
	}

private:
	static inline std::array<CallbackT, HSemNumSemaphores> funcs;
};

template<uint32_t SemaphoreID>
struct HWSemaphoreCoreHandler {
	using CallbackT = HWSemaphoreGlobalBase::CallbackT;

	static void register_channel_ISR(CallbackT &&func) {
		HWSemaphoreGlobalBase::register_channel_ISR<SemaphoreID>(std::move(func));
	}
	static void enable_channel_ISR() {
		HWSemaphore<SemaphoreID>::enable_channel_ISR();
	}
	static void disable_channel_ISR() {
		HWSemaphore<SemaphoreID>::disable_channel_ISR();
	}
};

} // namespace mdrivlib
