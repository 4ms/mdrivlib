#pragma once
#include "drivers/secondary_core_control.hh"
#include "drivers/stm32xx.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>

// Same API as target/stm32mp2_ca35/drivers/smp.hh: core 0 signals the other cores with SGIs, and they
// share registers. The A53s' caches are coherent (CPUECTLR_EL1.SMPEN, set by BL31), so the registers can
// be in normal cacheable memory.
//
// SMPControl::NumCores is how many cores SMPThread uses: core 0 and cores 1..NumCores-1 (the "aux"
// cores). It's MDRIVLIB_SMP_NUM_CORES, 2 by default (core 0 and core 1, as on MP1 and MP2), up to 4.
// split_with_command() signals all the aux cores, and join() waits for all of them. Each aux core has
// its own status, so they can finish in any order. launch()/run() use core 1 only.
//
// With MDRIVLIB_SMP_POLL defined, notify() doesn't send SGIs: it sets the channel's bit in each target
// core's pending word, and the aux cores must poll it (take_pending()) and run the channel's handler
// themselves. That avoids the interrupt's latency, for aux cores that do nothing else.

#ifndef MDRIVLIB_SMP_NUM_CORES
#define MDRIVLIB_SMP_NUM_CORES 2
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
	// The aux cores SMPThread uses
	static constexpr uint32_t UsedAuxCores = ((1u << NumCores) - 1) & ~1u;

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
			for (auto core = 1u; core < NumCores; core++) {
				if (target_list & (1u << core))
					pending[core].fetch_or(1u << channel, std::memory_order_release);
			}
#else
			__DSB();
			SecondaryCore::send_sgi(IRQn(channel), target_list);
#endif
		}
	}

#ifdef MDRIVLIB_SMP_POLL
	// Each aux core's pending channels (bit n = channel n)
	static inline std::array<std::atomic<uint32_t>, NumCores> pending{};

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

	// Each aux core's status (index 0 is unused)
	static inline std::array<std::atomic<uint32_t>, SMPControl::NumCores> status{};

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

	// Signals all the aux cores with command_id (an SGI). Each must call signal_done() when it's finished.
	template<uint32_t command_id>
	static void split_with_command() {
		set_running(SMPControl::UsedAuxCores);
		SMPControl::notify<command_id>(SMPControl::UsedAuxCores);
	}

	// Waits until all the aux cores are done
	static void join() {
		for (auto core = 1u; core < SMPControl::NumCores; core++) {
			while (status[core].load(std::memory_order_acquire) == Running)
				;
		}
	}

	// Aux Core must call this after processing a custom command
	static void signal_done() {
		auto core = get_core_id();
		if (core > 0 && core < SMPControl::NumCores)
			status[core].store(NotRunning, std::memory_order_release);
		// Drain the store before returning from the ISR, so the waiting core
		// sees NotRunning promptly instead of whenever the buffer happens to drain
		__DSB();
	}

	// Returns true if any aux core is still running
	static bool is_running() {
		for (auto core = 1u; core < SMPControl::NumCores; core++) {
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
		for (auto core = 1u; core < SMPControl::NumCores; core++) {
			if (target_list & (1u << core))
				status[core].store(Running, std::memory_order_relaxed);
		}
	}
};
} // namespace mdrivlib
