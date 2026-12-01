#pragma once
#include "drivers/cache.hh"
#include "drivers/interrupt.hh"
#include "drivers/interrupt_control.hh"
#include "fsl_clock.h"
#include "fsl_sdma.h"
#include <atomic>
#include <cstdint>
#include <functional>

// TDM audio on an i.MX8MN SAI, with SDMA moving the samples between the SAI FIFOs and two double buffers
// (in and out), as on MP1/MP2: the callback runs every block_frames frames, with the input block that just
// arrived and the output block to fill.
//
// The SAI is the clock master: it outputs MCLK, BCLK and the frame sync. The transmitter generates the clocks,
// the receiver is synchronous to it (so only TX BCLK and TX frame sync go to pins).
// Frame format: as on MetaModule MP1's PCM3168 (target/stm32mp1/drivers/sai_tdm.cc): 32-bit slots, MSB first,
// a one-BCLK frame sync pulse (active high) one BCLK before slot 0, TX data changes on BCLK falling edges and RX
// data is sampled on rising edges. num_outs slots out, num_ins slots in (the rest of the frame is masked).
// Each sample is a 32-bit word: 24-bit codec samples are in bits 31:8.
//
// The callback runs in the SDMA interrupt: when the receive DMA finishes block b (0 or 1), the callback gets
// input block b and fills output block b. The transmit DMA plays output block b after it finishes block 1-b,
// so the callback has about one block's time (less the TX FIFO's lead) to run.
//
// Memory: the SDMA buffer descriptors and channel contexts are in .noncachable (the app's MMU setup must map it
// non-cacheable, see templates/mmu_ca53.cc). The audio buffers are cacheable: the driver invalidates the input
// block before the callback and cleans the output block after it.
//
// Clocks: AUDIO_PLL1 = 393.216 MHz, the SAI root = AUDIO_PLL1 / 16 = 24.576 MHz, MCLK = BCLK = 12.288 MHz (both
// divided by 2 in the SAI). With 8 32-bit slots that's a 48 kHz frame rate. (44.1kHz rates would need AUDIO_PLL2 at 361.2672 MHz; not done.)

namespace mdrivlib
{

struct SaiTdmConf {
	uint32_t SaiNum = 5;			 // SAI instance (2, 3, 5, 6, 7)
	uint32_t SdmaNum = 2;			 // SDMA instance (2 or 3 for the audio SAIs)
	uint32_t tx_dma_event = 9;		 // SDMA event numbers (reference manual, SDMA event mapping)
	uint32_t rx_dma_event = 8;		 //
	uint32_t tx_dma_channel = 1;	 // SDMA channels to use (1-31)
	uint32_t rx_dma_channel = 2;	 //
	uint32_t dma_priority = 6;		 // SDMA channel priority (1-7)
	uint32_t irq_priority1 = 0;		 // GIC priority of the SDMA interrupt (0 = highest)
	uint32_t tx_data_line = 0;		 // SAI data line for TX (0-3)
	uint32_t rx_data_line = 0;		 // SAI data line for RX (0-3)
	uint32_t num_outs = 8;			 // TX slots per frame
	uint32_t num_ins = 6;			 // RX slots per frame (<= num_outs, the frame size)
	uint32_t block_frames = 32;		 // frames per callback
	uint32_t frames_per_dma_req = 2; // frames moved per DMA request (the TX FIFO holds up to 2x this)
	void (*init_pins)() = nullptr;	 // pin mux for MCLK, BCLK, FS, TX data, RX data
};

template<SaiTdmConf Conf>
class SaiTdm {
	static_assert(Conf.SaiNum == 2 || Conf.SaiNum == 3 || (Conf.SaiNum >= 5 && Conf.SaiNum <= 7));
	static_assert(Conf.SdmaNum == 2 || Conf.SdmaNum == 3);
	static_assert(Conf.num_ins <= Conf.num_outs, "The frame size is num_outs slots");
	static_assert(Conf.block_frames % Conf.frames_per_dma_req == 0);

	static constexpr uint32_t OutBlockWords = Conf.block_frames * Conf.num_outs;
	static constexpr uint32_t InBlockWords = Conf.block_frames * Conf.num_ins;
	static constexpr uint32_t OutBlockBytes = OutBlockWords * 4;
	static constexpr uint32_t InBlockBytes = InBlockWords * 4;
	static_assert(OutBlockBytes % SystemCache::CacheLineBytes == 0, "Blocks must be whole cache lines");
	static_assert(InBlockBytes % SystemCache::CacheLineBytes == 0, "Blocks must be whole cache lines");
	static_assert(OutBlockBytes <= 0xFFFF && InBlockBytes <= 0xFFFF, "SDMA BD count is 16 bits");

public:
	// Called with the block (0 or 1) to process: in_block(block) has just been received, fill out_block(block)
	using Callback = std::function<void(uint32_t block)>;

	struct Stats {
		std::atomic<uint32_t> blocks = 0;	 // callbacks
		std::atomic<uint32_t> late = 0;		 // RX interrupts that found both RX blocks done (a callback was late)
		std::atomic<uint32_t> sai_errors = 0; // TX underruns / RX overruns seen by the SAI
	};
	Stats stats;

	SaiTdm() = default;

	int32_t *in_block(uint32_t block) {
		return &in_buf[block][0];
	}
	int32_t *out_block(uint32_t block) {
		return &out_buf[block][0];
	}

	// Sets up clocks, pins, SAI and SDMA. Doesn't start the clocks.
	void init(Callback &&cb) {
		callback = std::move(cb);
		for (auto &b : out_buf)
			for (auto &s : b)
				s = 0;
		SystemCache::clean_dcache_by_range(out_buf, sizeof out_buf);

		init_clocks();
		if (Conf.init_pins)
			Conf.init_pins();
		init_sai();
		init_sdma();
	}

	// Starts MCLK only (the codec may need its system clock before it's configured)
	void start_mclk() {
		sai()->MCR |= I2S_MCR_MOE_MASK;
	}

	// Starts the clocks and the DMA. The callback runs from the next interrupt on.
	void start() {
		next_block = 0;
		InterruptManager::register_isr(irqn(), [this] { isr(); });
		InterruptControl::set_irq_priority(irqn(), Conf.irq_priority1, 0);
		InterruptControl::enable_irq(irqn(), InterruptControl::LevelTriggered);

		start_dma_channel(tx_handle, tx_cfg, tx_bd, Conf.tx_dma_channel);
		start_dma_channel(rx_handle, rx_cfg, rx_bd, Conf.rx_dma_channel);

		auto s = sai();
		// The receiver is synchronous to the transmitter: enable it first, so both start on the same frame
		s->RCSR |= I2S_RCSR_RE_MASK | I2S_RCSR_BCE_MASK | I2S_RCSR_FRDE_MASK;
		s->TCSR |= I2S_TCSR_TE_MASK | I2S_TCSR_BCE_MASK | I2S_TCSR_FRDE_MASK;
	}

	void stop() {
		auto s = sai();
		s->TCSR &= ~(I2S_TCSR_TE_MASK | I2S_TCSR_FRDE_MASK);
		s->RCSR &= ~(I2S_RCSR_RE_MASK | I2S_RCSR_FRDE_MASK);
		SDMA_StopTransfer(&tx_handle);
		SDMA_StopTransfer(&rx_handle);
		InterruptControl::disable_irq(irqn());
	}

	static constexpr uint32_t sample_rate() {
		return 12'288'000 / (Conf.num_outs * 32);
	}

private:
	alignas(64) int32_t in_buf[2][InBlockWords]{};
	alignas(64) int32_t out_buf[2][OutBlockWords]{};

	// SDMA reads and writes these: in .noncachable
	struct alignas(64) DmaMem {
		sdma_buffer_descriptor_t tx_bd[2];
		sdma_buffer_descriptor_t rx_bd[2];
		sdma_context_data_t tx_context;
		sdma_context_data_t rx_context;
	};
	static inline DmaMem dma_mem __attribute__((section(".noncachable")));

	sdma_buffer_descriptor_t *tx_bd = dma_mem.tx_bd;
	sdma_buffer_descriptor_t *rx_bd = dma_mem.rx_bd;

	sdma_handle_t tx_handle{};
	sdma_handle_t rx_handle{};
	sdma_transfer_config_t tx_cfg{};
	sdma_transfer_config_t rx_cfg{};

	Callback callback;
	uint32_t next_block = 0;

	static I2S_Type *sai() {
		I2S_Type *const sais[] = I2S_BASE_PTRS;
		return sais[Conf.SaiNum];
	}

	static SDMAARM_Type *sdma() {
		SDMAARM_Type *const sdmas[] = SDMAARM_BASE_PTRS;
		return sdmas[Conf.SdmaNum - 1];
	}

	static IRQn_Type irqn() {
		constexpr IRQn_Type irqs[] = SDMAARM_IRQS;
		return irqs[Conf.SdmaNum - 1];
	}

	void init_clocks() {
		// AUDIO_PLL1: 24MHz * (262 + 9437/65536) / (2 * 2^3) = 393.216 MHz
		const ccm_analog_frac_pll_config_t audio_pll1 = {
			.refSel = kANALOG_PllRefOsc24M, .mainDiv = 262, .dsm = 9437, .preDiv = 2, .postDiv = 3};
		CLOCK_InitAudioPll1(&audio_pll1);

		// SAI root (MCLK1): AUDIO_PLL1 / (2 * 8) = 24.576 MHz
		const clock_root_control_t sai_root = Conf.SaiNum == 2 ? kCLOCK_RootSai2 :
											  Conf.SaiNum == 3 ? kCLOCK_RootSai3 :
											  Conf.SaiNum == 5 ? kCLOCK_RootSai5 :
											  Conf.SaiNum == 6 ? kCLOCK_RootSai6 :
																 kCLOCK_RootSai7;
		const clock_ip_name_t sai_gates[] = SAI_CLOCKS;
		CLOCK_SetRootMux(sai_root, kCLOCK_SaiRootmuxAudioPll1);
		CLOCK_SetRootDivider(sai_root, 2, 8);
		CLOCK_EnableClock(sai_gates[Conf.SaiNum]); // SAI's IPG clock and root

		// AUDIO_AHB (the audio SDMAs' clock, via AUDIO_IPG): SYS_PLL1 / 2 = 400 MHz, as Linux sets it
		CLOCK_SetRootMux(kCLOCK_RootAudioAhb, kCLOCK_AudioAhbRootmuxSysPll1);
		CLOCK_SetRootDivider(kCLOCK_RootAudioAhb, 1, 2);
		CLOCK_EnableRoot(kCLOCK_RootAudioAhb);
	}

	void init_sai() {
		auto s = sai();

		// Disable and reset both sides
		s->TCSR = 0;
		s->RCSR = 0;
		s->TCSR = I2S_TCSR_SR_MASK | I2S_TCSR_FR_MASK;
		s->RCSR = I2S_RCSR_SR_MASK | I2S_RCSR_FR_MASK;
		s->TCSR = 0;
		s->RCSR = 0;

		// MCLK out = MCLK1 / 2 = 12.288 MHz (256fs). MOE is set by start_mclk().
		s->MCR = I2S_MCR_DIVEN(1) | I2S_MCR_DIV(0);

		constexpr uint32_t frame_words = Conf.num_outs;
		constexpr uint32_t fifo_words = 128;
		constexpr uint32_t tx_burst = Conf.frames_per_dma_req * Conf.num_outs;
		constexpr uint32_t rx_burst = Conf.frames_per_dma_req * Conf.num_ins;

		// TX: a DMA request when there's a burst or less in the FIFO (words in FIFO <= TFW). So the FIFO holds 1-2
		// bursts: the output plays at most that much later than the DMA reads it, which leaves the callback the
		// most time. (Linux uses TFW = FIFO size - burst, for the most buffering.)
		static_assert(tx_burst * 2 <= fifo_words);
		s->TCR1 = I2S_TCR1_TFW(tx_burst);
		// TX is the clock master: BCLK = MCLK1 / ((DIV + 1) * 2) = 12.288 MHz. Outputs change on BCLK falling edges.
		// (Not BCLK = MCLK1 with the divider bypassed: a synchronous receiver doesn't follow TX's bypass, it
		// divides by its own RCR2 DIV, at least 2. Measured with the bit counters TBCR/RBCR.)
		s->TCR2 = I2S_TCR2_SYNC(0) | I2S_TCR2_BCP(1) | I2S_TCR2_BCD(1) | I2S_TCR2_MSEL(1) | I2S_TCR2_DIV(0);
		s->TCR3 = I2S_TCR3_TCE(1u << Conf.tx_data_line);
		// Frame: frame_words words, sync is 1 bit wide, active high, one bit early, output. MSB first. Continue
		// after a FIFO error from the same word.
		s->TCR4 = I2S_TCR4_FRSZ(frame_words - 1) | I2S_TCR4_SYWD(0) | I2S_TCR4_MF(1) | I2S_TCR4_FSE(1) |
				  I2S_TCR4_FSP(0) | I2S_TCR4_FSD(1) | I2S_TCR4_FCONT(1);
		s->TCR5 = I2S_TCR5_WNW(31) | I2S_TCR5_W0W(31) | I2S_TCR5_FBT(31);
		s->TMR = 0;

		// RX: synchronous to TX (TX's BCLK and frame sync), with the same clock settings (as Linux's fsl_sai does).
		// A DMA request when there's a burst in the FIFO (words in FIFO > RFW)
		s->RCR1 = I2S_RCR1_RFW(rx_burst - 1);
		s->RCR2 = I2S_RCR2_SYNC(1) | I2S_RCR2_BCP(1) | I2S_RCR2_BCD(1) | I2S_RCR2_MSEL(1) | I2S_RCR2_DIV(0);
		s->RCR3 = I2S_RCR3_RCE(1u << Conf.rx_data_line);
		s->RCR4 = I2S_RCR4_FRSZ(frame_words - 1) | I2S_RCR4_SYWD(0) | I2S_RCR4_MF(1) | I2S_RCR4_FSE(1) |
				  I2S_RCR4_FSP(0) | I2S_RCR4_FSD(1) | I2S_RCR4_FCONT(1);
		s->RCR5 = I2S_RCR5_WNW(31) | I2S_RCR5_W0W(31) | I2S_RCR5_FBT(31);
		// Receive only the first num_ins words of each frame
		s->RMR = ((1u << frame_words) - 1) & ~((1u << Conf.num_ins) - 1);
	}

	void init_sdma() {
		auto dma = sdma();

		sdma_config_t cfg;
		SDMA_GetDefaultConfig(&cfg);
		// The audio SDMAs' ipg and ahb clocks are the same clock (Linux: clk_ratio = 1)
		cfg.ratio = kSDMA_ARMClockFreq;
		SDMA_Init(dma, &cfg);

		SDMA_CreateHandle(&tx_handle, dma, Conf.tx_dma_channel, &dma_mem.tx_context);
		SDMA_CreateHandle(&rx_handle, dma, Conf.rx_dma_channel, &dma_mem.rx_context);
		SDMA_InstallBDMemory(&tx_handle, tx_bd, 2);
		SDMA_InstallBDMemory(&rx_handle, rx_bd, 2);
		SDMA_SetChannelPriority(dma, Conf.tx_dma_channel, Conf.dma_priority);
		SDMA_SetChannelPriority(dma, Conf.rx_dma_channel, Conf.dma_priority);

		auto s = sai();
		const auto tx_fifo = uint32_t(reinterpret_cast<uintptr_t>(&s->TDR[Conf.tx_data_line]));
		const auto rx_fifo = uint32_t(reinterpret_cast<uintptr_t>(&s->RDR[Conf.rx_data_line]));

		// A ring of two BDs for each direction: each moves a block, continues to the next, and the second wraps
		// to the first. Only the RX BDs interrupt.
		for (uint32_t b = 0; b < 2; b++) {
			SDMA_ConfigBufferDescriptor(&tx_bd[b],
										uint32_t(reinterpret_cast<uintptr_t>(out_buf[b])),
										tx_fifo,
										kSDMA_TransferSize4Bytes,
										OutBlockBytes,
										false,
										false,
										b == 1,
										kSDMA_MemoryToPeripheral);
			SDMA_ConfigBufferDescriptor(&rx_bd[b],
										rx_fifo,
										uint32_t(reinterpret_cast<uintptr_t>(in_buf[b])),
										kSDMA_TransferSize4Bytes,
										InBlockBytes,
										false,
										true,
										b == 1,
										kSDMA_PeripheralToMemory);
		}

		SDMA_PrepareTransfer(&tx_cfg,
							 uint32_t(reinterpret_cast<uintptr_t>(out_buf[0])),
							 tx_fifo,
							 4,
							 4,
							 Conf.frames_per_dma_req * Conf.num_outs * 4,
							 OutBlockBytes,
							 Conf.tx_dma_event,
							 kSDMA_PeripheralNormal,
							 kSDMA_MemoryToPeripheral);
		SDMA_PrepareTransfer(&rx_cfg,
							 rx_fifo,
							 uint32_t(reinterpret_cast<uintptr_t>(in_buf[0])),
							 4,
							 4,
							 Conf.frames_per_dma_req * Conf.num_ins * 4,
							 InBlockBytes,
							 Conf.rx_dma_event,
							 kSDMA_PeripheralNormal,
							 kSDMA_PeripheralToMemory);
	}

	void start_dma_channel(sdma_handle_t &h, sdma_transfer_config_t &cfg, sdma_buffer_descriptor_t *, uint32_t ch) {
		SDMA_SubmitTransfer(&h, &cfg); // event mapping, ownership, loads the channel context
		SDMA_StartTransfer(&h);
		SDMA_StartChannelSoftware(sdma(), ch); // HSTART, as Linux does
	}

	static constexpr uint8_t BDDone = kSDMA_BDStatusDone;

	static void rearm(volatile sdma_buffer_descriptor_t &bd, uint32_t bytes) {
		bd.count = bytes;
		bd.status = bd.status | BDDone;
	}


	void isr() {
		auto dma = sdma();
		auto intr = SDMA_GetChannelInterruptStatus(dma);
		SDMA_ClearChannelInterruptStatus(dma, intr);


		if (!(intr & (1u << Conf.rx_dma_channel)))
			return;

		auto s = sai();
		if (s->TCSR & I2S_TCSR_FEF_MASK) {
			s->TCSR |= I2S_TCSR_FEF_MASK;
			stats.sai_errors++;
		}
		if (s->RCSR & I2S_RCSR_FEF_MASK) {
			s->RCSR |= I2S_RCSR_FEF_MASK;
			stats.sai_errors++;
		}

		volatile auto *rxbd = rx_bd;
		volatile auto *txbd = tx_bd;

		// Process every RX block that's done (normally one)
		uint32_t processed = 0;
		while (!(rxbd[next_block].status & BDDone) && processed < 2) {
			auto b = next_block;

			SystemCache::invalidate_dcache_by_range(in_buf[b], InBlockBytes);
			if (callback)
				callback(b);
			SystemCache::clean_dcache_by_range(out_buf[b], OutBlockBytes);

			rearm(txbd[b], OutBlockBytes);
			rearm(rxbd[b], InBlockBytes);

			stats.blocks++;
			next_block = 1 - b;
			processed++;
		}
		if (processed > 1)
			stats.late++;

		// A channel that found its next BD not re-armed (the callback overran) carries on by itself once the BD is
		// re-armed: the channels are host-override (HOSTOVR), so the next SAI DMA request runs the script again.
		// Tested with callbacks overrunning once by 3 blocks, and every block for a second: the stream
		// recovers right after. (Linux's sdma driver restarts a cyclic channel with HSTART if its STOP_STAT bit is
		// clear. Here the TX channel's bit reads clear around BD boundaries while it's running normally, so it
		// can't tell a stopped channel, and HSTARTs based on it aren't needed.)
	}
};

} // namespace mdrivlib

// The STM32-style SAI peripheral for the codec drivers (drivers/codec.hh)
#include "drivers/sai_tdm_periph.hh"
