#pragma once
#include "drivers/secondary_core_control.hh"
#include "drivers/stm32xx.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>

// Same API as target/stm32mp2_ca35/drivers/smp.hh: core 0 signals core 1 with SGIs, and they share
// registers. The A53s' caches are coherent (CPUECTLR_EL1.SMPEN, set by BL31), so the registers can be in
// normal cacheable memory.
//
// TODO: the i.MX8MN has 4 cores. This API still pairs core 0 with core 1 (as on MP1 and MP2), so the
// patch player only uses 2 cores. notify() can take a target list to signal cores 2 and 3.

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

	// Cores that SMPThread uses (core 0 and core 1). The cluster has SecondaryCore::NumCores.
	static constexpr uint32_t NumCores = 2;
	static constexpr uint32_t NumRegs = 64;
	static inline std::array<std::atomic<uint32_t>, NumRegs> regs{};

	// SGI target lists: bit per core
	static constexpr uint32_t Core1 = 0b0010;
	static constexpr uint32_t Core2 = 0b0100;
	static constexpr uint32_t Core3 = 0b1000;
	static constexpr uint32_t AllAuxCores = Core1 | Core2 | Core3;

	// The regs[] payload (and the Running flag) must be observed by the other core
	// before it takes the SGI, so a DSB is required here: a write to ICC_SGI1R_EL1 (a system
	// register) is not ordered against earlier memory writes.
	template<uint32_t channel>
	static void notify(uint32_t target_list = Core1) {
		static_assert(channel <= SMPIRQn.size());
		__DSB();
		SecondaryCore::send_sgi(IRQn(channel), target_list);
	}

	static void notify(uint32_t channel, uint32_t target_list = Core1) {
		if (channel <= SMPIRQn.size()) {
			__DSB();
			SecondaryCore::send_sgi(IRQn(channel), target_list);
		}
	}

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
	static constexpr uint32_t StatusReg = 0;
	enum Status { NotRunning = 0, Running = 1 };

	enum : uint32_t { CallFunctionIRQn = Software5_IRQn };

	static inline std::function<void()> thread_func;

	// Moves a function to static storage and notifies the other core via SGI
	// Other Core must respond to the SGI by calling SMPThread::execute();
	static void launch(std::function<void()> &&entry) {
		thread_func = std::move(entry);
		SMPControl::write<StatusReg>(Running);
		SMPControl::notify<CallFunctionIRQn>();
	}

	template<typename Fn>
	static auto run(Fn fn) -> std::invoke_result_t<Fn> {
		using R = std::invoke_result_t<Fn>;

		if constexpr (std::is_void_v<R>) {
			thread_func = std::move(fn);
			SMPControl::write<StatusReg>(Running);
			SMPControl::notify<CallFunctionIRQn>();
			join();
		} else {
			R result{};
			thread_func = [&]() { result = fn(); };
			SMPControl::write<StatusReg>(Running);
			SMPControl::notify<CallFunctionIRQn>();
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

	template<uint32_t command_id>
	static void split_with_command() {
		SMPControl::write<StatusReg>(Running);
		SMPControl::notify<command_id>();
	}

	// Waits until thread completes
	static void join() {
		while (SMPControl::read<StatusReg>() == Running)
			;
	}

	// Aux Core must call this after processing a custom command
	static void signal_done() {
		SMPControl::write<StatusReg>(NotRunning);
		// Drain the store before returning from the ISR, so the waiting core
		// sees NotRunning promptly instead of whenever the buffer happens to drain
		__DSB();
	}

	// Returns true if thread is completed
	static bool is_running() {
		return (SMPControl::read<StatusReg>() == Running);
	}

	static void init() {
		SMPControl::write<StatusReg>(NotRunning);
	}
};
} // namespace mdrivlib
