#pragma once
#include "drivers/secondary_core_control.hh"
#include "drivers/stm32xx.h"
#include <array>
#include <bit>
#include <atomic>
#include <cstdint>
#include <functional>

// Same API as target/stm32mp2_ca35/drivers/smp.hh: core 0 signals the other cores with SGIs, and they
// share registers. The A53s' caches are coherent (CPUECTLR_EL1.SMPEN, set by BL31), so the registers can
// be in normal cacheable memory.
//
// SMPControl::NumCores is how many cores SMPThread uses: core 0 and NumCores-1 "aux" cores. It's
// MDRIVLIB_SMP_NUM_CORES, 2 by default (core 0 and core 1, as on MP1 and MP2), up to 4. Which cores are the aux
// cores is MDRIVLIB_SMP_AUX_CORES, a bit mask of physical cores (bit n = core n), cores 1..NumCores-1 by default.
// (E.g. 0b1100 with 3 cores: the aux cores are 2 and 3, and core 1 is free for something else.)
// aux_core(n) is the physical core of aux core n (n = 1..NumCores-1), aux_index() the reverse.
//
// split_with_command() signals all the aux cores (or the cores given), and join() waits for all the cores it
// signalled. Each core has its own status, so they can finish in any order. launch()/run() use core 1 only.
//
// With MDRIVLIB_SMP_POLL defined, notify() doesn't send SGIs to the aux cores: it sets the channel's bit in each
// one's pending word, and they must poll it (take_pending()) and run the channel's handler themselves. That avoids
// the interrupt's latency, for aux cores that do nothing else. Other cores (not aux cores) still get SGIs.

#ifndef MDRIVLIB_SMP_NUM_CORES
#define MDRIVLIB_SMP_NUM_CORES 2
#endif

#ifndef MDRIVLIB_SMP_AUX_CORES
#define MDRIVLIB_SMP_AUX_CORES (((1u << MDRIVLIB_SMP_NUM_CORES) - 1) & ~1u)
#endif

namespace mdrivlib
{

struct SMPControl {

	static constexpr std::array<IRQn_Type, 5> SMPIRQn{Software1_IRQn, Software2_IRQn, Software3_IRQn, Software4_IRQn, Software5_IRQn};

	static constexpr auto IRQn(uint32_t channel) {
		if (channel <= SMPIRQn.size())
			return SMPIRQn[channel - 1];
		else
			return IRQn_Type(0);
	}

	// Cores that SMPThread uses (core 0, and aux cores 1..NumCores-1). The cluster has SecondaryCore::NumCores.
	static constexpr uint32_t NumCores = MDRIVLIB_SMP_NUM_CORES;
	static_assert(NumCores >= 1 && NumCores <= SecondaryCore::NumCores);

	// Enough for a module list per aux core (see MetaModule's multicore_play.hh)
	static constexpr uint32_t NumRegs = 256;
	static inline std::array<std::atomic<uint32_t>, NumRegs> regs{};

	// SGI target lists: bit per core
	static constexpr uint32_t Core1 = 0b0010;
	static constexpr uint32_t Core2 = 0b0100;
	static constexpr uint32_t Core3 = 0b1000;
	static constexpr uint32_t AllAuxCores = Core1 | Core2 | Core3;
	// The aux cores SMPThread uses (physical cores)
	static constexpr uint32_t UsedAuxCores = MDRIVLIB_SMP_AUX_CORES;
	static_assert((UsedAuxCores & 1) == 0 && (UsedAuxCores & ~AllAuxCores) == 0, "Aux cores are cores 1-3");
	static_assert(std::popcount(UsedAuxCores) == NumCores - 1, "MDRIVLIB_SMP_AUX_CORES must have NumCores-1 cores");

	// The physical core of aux core n (1..NumCores-1)
	static constexpr uint32_t aux_core(uint32_t n) {
		for (uint32_t core = 1; core < SecondaryCore::NumCores; core++) {
			if ((UsedAuxCores & (1u << core)) && --n == 0)
				return core;
		}
		return 0;
	}

	// Which aux core (1..NumCores-1) a physical core is, or 0 if it's not one
	static constexpr uint32_t aux_index(uint32_t core) {
		for (uint32_t n = 1; n < NumCores; n++) {
			if (aux_core(n) == core)
				return n;
		}
		return 0;
	}

	// The regs[] payload (and the Running flag) must be observed by the other core
	// before it takes the SGI, so a DSB is required here: a write to ICC_SGI1R_EL1 (a system
	// register) is not ordered against earlier memory writes.
	template<uint32_t channel>
	static void notify(uint32_t target_list = Core1) {
		static_assert(channel <= SMPIRQn.size());
		notify(channel, target_list);
	}

	static void notify(uint32_t channel, uint32_t target_list = Core1) {
		if (channel <= SMPIRQn.size()) {
#ifdef MDRIVLIB_SMP_POLL
			for (auto core = 1u; core < SecondaryCore::NumCores; core++) {
				if (target_list & UsedAuxCores & (1u << core))
					pending[core].fetch_or(1u << channel, std::memory_order_release);
			}
			target_list &= ~UsedAuxCores;
#endif
			if (target_list) {
				__DSB();
				SecondaryCore::send_sgi(IRQn(channel), target_list);
			}
		}
	}

#ifdef MDRIVLIB_SMP_POLL
	// Each aux core's pending channels (bit n = channel n), by physical core
	static inline std::array<std::atomic<uint32_t>, SecondaryCore::NumCores> pending{};

	// An aux core takes its pending channels, clearing them
	static uint32_t take_pending(uint32_t core) {
		if (pending[core].load(std::memory_order_relaxed) == 0)
			return 0;
		return pending[core].exchange(0, std::memory_order_acquire);
	}
#endif

	template<uint32_t reg_num = 0>
	static void write(uint32_t value) {
		if constexpr (reg_num < NumRegs)
			regs[reg_num].store(value, std::memory_order_release);
	}

	static void write(uint32_t reg_num, uint32_t value) {
		if (reg_num >= NumRegs)
			return;
		regs[reg_num].store(value, std::memory_order_release);
	}

	template<uint32_t reg_num = 0>
	static uint32_t read() {
		if constexpr (reg_num < NumRegs)
			return regs[reg_num].load(std::memory_order_acquire);
		else
			return 0;
	}

	static uint32_t read(uint32_t reg_num) {
		return reg_num < NumRegs ? regs[reg_num].load(std::memory_order_acquire) : 0;
	}
};

struct SMPThread {
	enum Status { NotRunning = 0, Running = 1 };

	enum : uint32_t { CallFunctionIRQn = Software5_IRQn };

	// Each core's status, by physical core (index 0 is unused)
	static inline std::array<std::atomic<uint32_t>, SecondaryCore::NumCores> status{};

	static inline std::function<void()> thread_func;

	// Moves a function to static storage and notifies core 1 via SGI
	// Core 1 must respond to the SGI by calling SMPThread::execute();
	static void launch(std::function<void()> &&entry) {
		thread_func = std::move(entry);
		set_running(SMPControl::Core1);
		SMPControl::notify<CallFunctionIRQn>(SMPControl::Core1);
	}

	template<typename Fn>
	static auto run(Fn fn) -> std::invoke_result_t<Fn> {
		using R = std::invoke_result_t<Fn>;

		if constexpr (std::is_void_v<R>) {
			thread_func = std::move(fn);
			set_running(SMPControl::Core1);
			SMPControl::notify<CallFunctionIRQn>(SMPControl::Core1);
			join();
		} else {
			R result{};
			thread_func = [&]() { result = fn(); };
			set_running(SMPControl::Core1);
			SMPControl::notify<CallFunctionIRQn>(SMPControl::Core1);
			join();
			return result;
		}
	}

	// Called by the "other" core to respond to receiving an SGI
	static void execute() {
		if (thread_func)
			thread_func();
		signal_done();
	}

	// Signals all the aux cores (or the cores in target_list) with command_id. Each must call signal_done() when
	// it's finished.
	template<uint32_t command_id>
	static void split_with_command(uint32_t target_list = SMPControl::UsedAuxCores) {
		set_running(target_list);
		SMPControl::notify<command_id>(target_list);
	}

	// Waits until all the cores signalled are done
	static void join() {
		for (auto core = 1u; core < SecondaryCore::NumCores; core++) {
			while (status[core].load(std::memory_order_acquire) == Running)
				;
		}
	}

	// Aux Core must call this after processing a custom command
	static void signal_done() {
		auto core = get_core_id();
		if (core > 0 && core < SecondaryCore::NumCores)
			status[core].store(NotRunning, std::memory_order_release);
		// Drain the store before returning from the ISR, so the waiting core
		// sees NotRunning promptly instead of whenever the buffer happens to drain
		__DSB();
	}

	// Returns true if any aux core is still running
	static bool is_running() {
		for (auto core = 1u; core < SecondaryCore::NumCores; core++) {
			if (status[core].load(std::memory_order_acquire) == Running)
				return true;
		}
		return false;
	}

	static void init() {
		for (auto &s : status)
			s.store(NotRunning, std::memory_order_relaxed);
	}

private:
	static void set_running(uint32_t target_list) {
		for (auto core = 1u; core < SecondaryCore::NumCores; core++) {
			if (target_list & (1u << core))
				status[core].store(Running, std::memory_order_relaxed);
		}
	}
};
} // namespace mdrivlib
