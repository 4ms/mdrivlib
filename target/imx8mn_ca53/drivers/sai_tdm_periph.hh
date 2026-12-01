#pragma once
#include "drivers/cache.hh"
#include "drivers/interrupt.hh"
#include "drivers/interrupt_control.hh"
#include "drivers/sai_config_struct.hh"
#include "fsl_clock.h"
#include "fsl_sdma.h"
#include <cstdint>

// TDM audio on an i.MX8MN SAI with SDMA, with the API of the STM32MP's SaiTdmPeriph (target/stm32mp*/drivers/
// sai_tdm.hh), for mdrivlib's codec drivers (drivers/codec.hh) and so MetaModule's AudioStream:
// - The app gives a TX and an RX buffer, each two blocks long (set_tx_buffer(), set_rx_buffer()), which the DMA
//   loops over. After the RX DMA fills block 0 (the first half), the "half complete" callback runs; after block 1,
//   the "complete" callback. Each callback processes the block just received, and fills the same block of the TX
//   buffer, which the TX DMA plays after the other one.
// - Samples are 24-bit, right-justified in 32-bit words (as the STM32 SAI's DMA moves them): the SAI sends and
//   receives bit 23 first (FBT), in 32-bit slots.
//
// The rest is as drivers/sai_tdm.hh (the SaiTdm template, which keeps its own buffers): the SAI is the clock
// master, RX is synchronous to TX, the frame format is MP1's PCM3168's. The buffers may be cacheable (they're
// invalidated and cleaned around each callback) or not. The SDMA buffer descriptors and contexts are in
// .noncachable.
//
// Sample rates: 24, 32, 48 and 96 kHz, from AUDIO_PLL1 (393.216 MHz): the SAI root clock is 512fs, MCLK and BCLK
// are 256fs (8 32-bit slots).

namespace mdrivlib
{

class SaiTdmPeriph {
public:
	enum Error { SAI_NO_ERR, SAI_INIT_ERR, SAI_I2C_ERR, SAI_DMA_ERR, SAI_RATE_ERR };

	// Error counters, as the STM32's (see CodecBase::get_sai_errors()): DMA errors, which MetaModule's AudioStream
	// restarts the audio for. (The STM32's are DMA transfer and user/link setting errors.) Reset by start().
	// The SDMA has no equivalent that we've seen happen, so these stay 0.
	uint32_t fe_errors = 0;
	uint32_t te_errors = 0;
	uint32_t dme_errors = 0;

	// Statistics, not errors: SAI FIFO underruns/overruns (TX/RX FEF), interrupts that found both blocks done (a
	// callback ran late), and SDMA event errors (EVTERR: a request arrived while the channel was still running one,
	// which happens in normal operation)
	uint32_t fifo_errors = 0;
	uint32_t late_blocks = 0;
	uint32_t dma_event_errors = 0;

	SaiTdmPeriph(const SaiConfig &def)
		: conf{def}
		, samplerate{def.samplerate} {
	}

	Error init() {
		if (root_divider(samplerate) == 0)
			return SAI_RATE_ERR;
		init_clocks();
		if (conf.init_pins)
			conf.init_pins();
		init_sai();
		init_sdma();
		return SAI_NO_ERR;
	}

	// Starts MCLK only (a codec may need its system clock before it's configured)
	void start_mclk() {
		sai()->MCR |= I2S_MCR_MOE_MASK;
	}

	void set_tx_buffer(uint8_t *buf, uint32_t frames_per_block) {
		tx_buf = buf;
		block_frames = frames_per_block;
	}
	void set_rx_buffer(uint8_t *buf, uint32_t frames_per_block) {
		rx_buf = buf;
		block_frames = frames_per_block;
	}

	// The STM32 API's version that takes the buffer's size in 32-bit words (both blocks)
	void set_tx_buffer_start(uint8_t *buf, uint32_t num_words) {
		set_tx_buffer(buf, num_words / 2 / conf.num_tdm_outs);
	}
	void set_rx_buffer_start(uint8_t *buf, uint32_t num_words) {
		set_rx_buffer(buf, num_words / 2 / conf.num_tdm_ins);
	}

	void set_callbacks(Interrupt::ISRType &&tx_complete_cb, Interrupt::ISRType &&tx_half_complete_cb) {
		complete_cb = std::move(tx_complete_cb);
		half_cb = std::move(tx_half_complete_cb);
	}

	void start() {
		if (!tx_buf || !rx_buf || block_frames == 0)
			return;

		auto s = sai();
		// Empty the FIFOs (a restart after stop())
		s->TCSR |= I2S_TCSR_FR_MASK;
		s->RCSR |= I2S_RCSR_FR_MASK;

		config_bds();
		next_block = 0;
		fe_errors = 0;
		te_errors = 0;
		dme_errors = 0;

		InterruptManager::register_isr(irqn(), [this] { isr(); });
		InterruptControl::set_irq_priority(irqn(), conf.irq_priority1, 0);
		InterruptControl::enable_irq(irqn(), InterruptControl::LevelTriggered);

		start_dma_channel(tx_handle, tx_cfg, conf.tx_dma_channel);
		start_dma_channel(rx_handle, rx_cfg, conf.rx_dma_channel);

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

	void pause() {
		InterruptControl::disable_irq(irqn());
	}
	void resume() {
		InterruptControl::reenable_irq(irqn());
	}

	// Call after stop()
	Error change_samplerate_blocksize(uint32_t sample_rate, uint32_t frames_per_block) {
		auto div = root_divider(sample_rate);
		if (div == 0 || frames_per_block == 0 || out_block_bytes(frames_per_block) > 0xFFFF)
			return SAI_RATE_ERR;
		samplerate = sample_rate;
		block_frames = frames_per_block;
		CLOCK_SetRootDivider(sai_root(), div / 8, 8);
		return SAI_NO_ERR;
	}

	uint32_t get_samplerate() const {
		return samplerate;
	}

private:
	SaiConfig conf;
	uint32_t samplerate;
	uint32_t block_frames = 0;
	uint8_t *tx_buf = nullptr;
	uint8_t *rx_buf = nullptr;
	Interrupt::ISRType complete_cb;
	Interrupt::ISRType half_cb;
	uint32_t next_block = 0;

	// SDMA reads and writes these: in .noncachable. (One SaiTdmPeriph per SDMA channel pair: they're per object.)
	struct alignas(64) DmaMem {
		sdma_buffer_descriptor_t tx_bd[2];
		sdma_buffer_descriptor_t rx_bd[2];
		sdma_context_data_t tx_context;
		sdma_context_data_t rx_context;
	};
	static inline DmaMem dma_mem __attribute__((section(".noncachable")));

	sdma_handle_t tx_handle{};
	sdma_handle_t rx_handle{};
	sdma_transfer_config_t tx_cfg{};
	sdma_transfer_config_t rx_cfg{};

	uint32_t out_block_bytes(uint32_t frames) const {
		return frames * conf.num_tdm_outs * 4;
	}
	uint32_t in_block_bytes(uint32_t frames) const {
		return frames * conf.num_tdm_ins * 4;
	}

	// SAI root = AUDIO_PLL1 / div = 512 fs. 0: not a supported rate.
	static uint32_t root_divider(uint32_t sample_rate) {
		switch (sample_rate) {
			case 96000:
				return 8;
			case 48000:
				return 16;
			case 32000:
				return 24;
			case 24000:
				return 32;
			default:
				return 0;
		}
	}

	I2S_Type *sai() const {
		I2S_Type *const sais[] = I2S_BASE_PTRS;
		return sais[conf.sai_num];
	}

	SDMAARM_Type *sdma() const {
		SDMAARM_Type *const sdmas[] = SDMAARM_BASE_PTRS;
		return sdmas[conf.sdma_num - 1];
	}

	IRQn_Type irqn() const {
		constexpr IRQn_Type irqs[] = SDMAARM_IRQS;
		return irqs[conf.sdma_num - 1];
	}

	clock_root_control_t sai_root() const {
		return conf.sai_num == 2 ? kCLOCK_RootSai2 :
			   conf.sai_num == 3 ? kCLOCK_RootSai3 :
			   conf.sai_num == 5 ? kCLOCK_RootSai5 :
			   conf.sai_num == 6 ? kCLOCK_RootSai6 :
								   kCLOCK_RootSai7;
	}

	void init_clocks() {
		// AUDIO_PLL1: 24MHz * (262 + 9437/65536) / (2 * 2^3) = 393.216 MHz
		const ccm_analog_frac_pll_config_t audio_pll1 = {
			.refSel = kANALOG_PllRefOsc24M, .mainDiv = 262, .dsm = 9437, .preDiv = 2, .postDiv = 3};
		CLOCK_InitAudioPll1(&audio_pll1);

		const clock_ip_name_t sai_gates[] = SAI_CLOCKS;
		CLOCK_SetRootMux(sai_root(), kCLOCK_SaiRootmuxAudioPll1);
		CLOCK_SetRootDivider(sai_root(), root_divider(samplerate) / 8, 8);
		CLOCK_EnableClock(sai_gates[conf.sai_num]);

		// AUDIO_AHB (the audio SDMAs' clock, via AUDIO_IPG): SYS_PLL1 / 2 = 400 MHz, as Linux sets it
		CLOCK_SetRootMux(kCLOCK_RootAudioAhb, kCLOCK_AudioAhbRootmuxSysPll1);
		CLOCK_SetRootDivider(kCLOCK_RootAudioAhb, 1, 2);
		CLOCK_EnableRoot(kCLOCK_RootAudioAhb);
	}

	void init_sai() {
		auto s = sai();

		s->TCSR = 0;
		s->RCSR = 0;
		s->TCSR = I2S_TCSR_SR_MASK | I2S_TCSR_FR_MASK;
		s->RCSR = I2S_RCSR_SR_MASK | I2S_RCSR_FR_MASK;
		s->TCSR = 0;
		s->RCSR = 0;

		// MCLK out = SAI root / 2 = 256fs. MOE is set by start_mclk().
		s->MCR = I2S_MCR_DIVEN(1) | I2S_MCR_DIV(0);

		const uint32_t frame_words = conf.num_tdm_outs;
		const uint32_t tx_burst = conf.frames_per_dma_req * conf.num_tdm_outs;
		const uint32_t rx_burst = conf.frames_per_dma_req * conf.num_tdm_ins;

		// See drivers/sai_tdm.hh for these settings. FBT(23): 24-bit samples, right-justified in the words.
		s->TCR1 = I2S_TCR1_TFW(tx_burst);
		s->TCR2 = I2S_TCR2_SYNC(0) | I2S_TCR2_BCP(1) | I2S_TCR2_BCD(1) | I2S_TCR2_MSEL(1) | I2S_TCR2_DIV(0);
		s->TCR3 = I2S_TCR3_TCE(1u << conf.tx_data_line);
		s->TCR4 = I2S_TCR4_FRSZ(frame_words - 1) | I2S_TCR4_SYWD(0) | I2S_TCR4_MF(1) | I2S_TCR4_FSE(1) |
				  I2S_TCR4_FSP(0) | I2S_TCR4_FSD(1) | I2S_TCR4_FCONT(1);
		s->TCR5 = I2S_TCR5_WNW(31) | I2S_TCR5_W0W(31) | I2S_TCR5_FBT(23);
		s->TMR = 0;

		s->RCR1 = I2S_RCR1_RFW(rx_burst - 1);
		s->RCR2 = I2S_RCR2_SYNC(1) | I2S_RCR2_BCP(1) | I2S_RCR2_BCD(1) | I2S_RCR2_MSEL(1) | I2S_RCR2_DIV(0);
		s->RCR3 = I2S_RCR3_RCE(1u << conf.rx_data_line);
		s->RCR4 = I2S_RCR4_FRSZ(frame_words - 1) | I2S_RCR4_SYWD(0) | I2S_RCR4_MF(1) | I2S_RCR4_FSE(1) |
				  I2S_RCR4_FSP(0) | I2S_RCR4_FSD(1) | I2S_RCR4_FCONT(1);
		s->RCR5 = I2S_RCR5_WNW(31) | I2S_RCR5_W0W(31) | I2S_RCR5_FBT(23);
		s->RMR = ((1u << frame_words) - 1) & ~((1u << conf.num_tdm_ins) - 1);
	}

	void init_sdma() {
		auto dma = sdma();

		sdma_config_t cfg;
		SDMA_GetDefaultConfig(&cfg);
		cfg.ratio = kSDMA_ARMClockFreq;
		SDMA_Init(dma, &cfg);

		SDMA_CreateHandle(&tx_handle, dma, conf.tx_dma_channel, &dma_mem.tx_context);
		SDMA_CreateHandle(&rx_handle, dma, conf.rx_dma_channel, &dma_mem.rx_context);
		SDMA_InstallBDMemory(&tx_handle, dma_mem.tx_bd, 2);
		SDMA_InstallBDMemory(&rx_handle, dma_mem.rx_bd, 2);
		SDMA_SetChannelPriority(dma, conf.tx_dma_channel, conf.dma_priority);
		SDMA_SetChannelPriority(dma, conf.rx_dma_channel, conf.dma_priority);
	}

	uint32_t tx_fifo() const {
		return uint32_t(reinterpret_cast<uintptr_t>(&sai()->TDR[conf.tx_data_line]));
	}
	uint32_t rx_fifo() const {
		return uint32_t(reinterpret_cast<uintptr_t>(&sai()->RDR[conf.rx_data_line]));
	}

	// A ring of two BDs for each direction, over the two halves of the app's buffers. Only the RX BDs interrupt.
	void config_bds() {
		const auto out_bytes = out_block_bytes(block_frames);
		const auto in_bytes = in_block_bytes(block_frames);

		for (uint32_t b = 0; b < 2; b++) {
			SDMA_ConfigBufferDescriptor(&dma_mem.tx_bd[b],
										uint32_t(reinterpret_cast<uintptr_t>(tx_buf + b * out_bytes)),
										tx_fifo(),
										kSDMA_TransferSize4Bytes,
										out_bytes,
										false,
										false,
										b == 1,
										kSDMA_MemoryToPeripheral);
			SDMA_ConfigBufferDescriptor(&dma_mem.rx_bd[b],
										rx_fifo(),
										uint32_t(reinterpret_cast<uintptr_t>(rx_buf + b * in_bytes)),
										kSDMA_TransferSize4Bytes,
										in_bytes,
										false,
										true,
										b == 1,
										kSDMA_PeripheralToMemory);
		}
		SystemCache::clean_dcache_by_range(tx_buf, 2 * out_bytes);
		SystemCache::invalidate_dcache_by_range(rx_buf, 2 * in_bytes);

		SDMA_PrepareTransfer(&tx_cfg,
							 uint32_t(reinterpret_cast<uintptr_t>(tx_buf)),
							 tx_fifo(),
							 4,
							 4,
							 conf.frames_per_dma_req * conf.num_tdm_outs * 4,
							 out_bytes,
							 conf.tx_dma_event,
							 kSDMA_PeripheralNormal,
							 kSDMA_MemoryToPeripheral);
		SDMA_PrepareTransfer(&rx_cfg,
							 rx_fifo(),
							 uint32_t(reinterpret_cast<uintptr_t>(rx_buf)),
							 4,
							 4,
							 conf.frames_per_dma_req * conf.num_tdm_ins * 4,
							 in_bytes,
							 conf.rx_dma_event,
							 kSDMA_PeripheralNormal,
							 kSDMA_PeripheralToMemory);
	}

	void start_dma_channel(sdma_handle_t &h, sdma_transfer_config_t &cfg, uint32_t ch) {
		SDMA_SubmitTransfer(&h, &cfg);
		SDMA_StartTransfer(&h);
		SDMA_StartChannelSoftware(sdma(), ch);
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

		auto err = SDMA_GetErrorStatus(dma);
		if (err & ((1u << conf.tx_dma_channel) | (1u << conf.rx_dma_channel)))
			dma_event_errors++;

		if (!(intr & (1u << conf.rx_dma_channel)))
			return;

		auto s = sai();
		if (s->TCSR & I2S_TCSR_FEF_MASK) {
			s->TCSR |= I2S_TCSR_FEF_MASK;
			fifo_errors++;
		}
		if (s->RCSR & I2S_RCSR_FEF_MASK) {
			s->RCSR |= I2S_RCSR_FEF_MASK;
			fifo_errors++;
		}

		volatile auto *rxbd = dma_mem.rx_bd;
		volatile auto *txbd = dma_mem.tx_bd;
		const auto out_bytes = out_block_bytes(block_frames);
		const auto in_bytes = in_block_bytes(block_frames);

		uint32_t processed = 0;
		while (!(rxbd[next_block].status & BDDone) && processed < 2) {
			auto b = next_block;

			SystemCache::invalidate_dcache_by_range(rx_buf + b * in_bytes, in_bytes);
			if (b == 0) {
				if (half_cb)
					half_cb();
			} else {
				if (complete_cb)
					complete_cb();
			}
			SystemCache::clean_dcache_by_range(tx_buf + b * out_bytes, out_bytes);

			rearm(txbd[b], out_bytes);
			rearm(rxbd[b], in_bytes);

			next_block = 1 - b;
			processed++;
		}
		if (processed > 1)
			late_blocks++;
	}
};

} // namespace mdrivlib
