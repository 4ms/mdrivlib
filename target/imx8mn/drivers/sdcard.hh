#pragma once
#include "drivers/cache.hh"
#include "drivers/sdcard_conf.hh"
#include "fsl_usdhc.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <span>

// SD card (SDSC/SDHC/SDXC) on an i.MX8MN uSDHC, over the MCUX usdhc driver (polled, ADMA2).
// Same interface as mdrivlib's drivers/sdcard.hh (the STM32 one), so MetaModule's SDCardOps works with it:
// init(), detect_card(), read(), write(), get_card_num_blocks(), and the async write API (here, the writes are
// synchronous: start_write_dma() returns when the card has the data, and poll() is always Idle).
//
// The card runs at 3.3V signalling, 4-bit, in high speed (50 MHz) if it supports it, else default speed
// (25 MHz). (UHS modes need 1.8V signalling: on the 8MNANOLPD4-EVK the uSDHC2 VSELECT pin switches the
// PMIC's LDO5, which powers the SD pads. Not done yet.)
//
// Requirements:
// - The ADMA2 descriptor table is in section .noncachable, which the app's MMU setup must map as
//   non-cacheable memory (see imx8mn-bringup/mmu.cc and linker.ld). The data itself is DMA'd to and from
//   the caller's buffers, with cache maintenance around each transfer.
// - SYS_PLL1 is running (the uSDHC clock root is set to SYS_PLL1_400M / 2 = 200 MHz).
// - HAL_GetTick() and mdelay() (drivers/hal_cnt.cc).
// - Not thread-safe; transfers block (polled) until done.

extern "C" uint32_t HAL_GetTick(void);
extern "C" void mdelay(unsigned int ms);

namespace mdrivlib
{

namespace SDCardDetail
{
// ADMA2: one 8-byte descriptor for each 65532 bytes. MaxBlocksPerTransfer = 2048 (1MB) needs 17.
constexpr uint32_t MaxBlocksPerTransfer = 2048;
constexpr uint32_t ADMATableWords = 2 * 24;
alignas(64) inline uint32_t adma_table[4][ADMATableWords] __attribute__((section(".noncachable")));

// Bounce buffer for transfers to/from buffers that aren't cache-line aligned
constexpr uint32_t BounceBlocks = 32;
alignas(64) inline uint8_t bounce_buffer[4][BounceBlocks * 512];
} // namespace SDCardDetail

template<SDCardConfC ConfT>
struct SDCard {
	enum class Status { NotInit, NoCard, Mounted } status = Status::NotInit;

	static constexpr uint32_t BlockSize = 512;

	struct CardInfo {
		bool v2 = false;			// SD spec 2.0 or later (answered CMD8)
		bool high_capacity = false; // SDHC/SDXC: block addressing
		bool high_speed = false;	// switched to high speed (SDR25)
		uint32_t bus_clock_hz = 0;	// actual SD clock
		uint32_t num_blocks = 0;
		uint32_t rca = 0;
		uint32_t ocr = 0;
		std::array<uint32_t, 4> cid{}; // cid[3] = bits 127:96
		std::array<uint32_t, 4> csd{}; // csd[3] = bits 127:96
	};
	CardInfo info;

	// Where the last failure happened (for debugging), or "".
	const char *last_error = "";

	SDCard() {
		static_assert(ConfT::SDPeriphNum >= 1 && ConfT::SDPeriphNum <= 3);
		ConfT::init_pins();
		init_gpios();
		init_clock();
		init();
	}

	void init() {
		if (status != Status::NotInit)
			return;

		status = Status::NoCard;
		if (card_maybe_present())
			try_init_card();
	}

	uint32_t get_card_num_blocks() {
		if (!detect_card())
			return 0;
		return info.num_blocks;
	}

	// Returns true if a card is mounted (initialized and responding). If none was, tries to initialize one.
	bool detect_card() {
		switch (status) {
			case Status::NoCard:
				if (card_maybe_present())
					try_init_card();
				break;

			case Status::Mounted:
				// A detect switch reports removal right away, without waiting for a command to fail
				if constexpr (uses_detect_gpio()) {
					if (!detect_pin_says_present()) {
						status = Status::NoCard;
						break;
					}
				}
				if (!read_card_status())
					status = Status::NoCard;
				break;

			case Status::NotInit:
				init();
				break;
		}
		return status == Status::Mounted;
	}

	bool try_mount() {
		return detect_card();
	}

	// Reads buf.size() bytes, starting at block block_num. A size that's not a whole number of blocks reads
	// the last block partially.
	bool read(std::span<uint8_t> buf, uint32_t block_num) {
		if (status != Status::Mounted)
			return false;

		auto dst = buf.data();
		uint32_t bytes = buf.size_bytes();

		while (bytes > 0) {
			uint32_t whole_blocks = bytes / BlockSize;

			if (is_dma_safe(dst) && whole_blocks > 0) {
				// DMA straight into the caller's buffer
				auto n = std::min(whole_blocks, SDCardDetail::MaxBlocksPerTransfer);
				if (!transfer_blocks(false, dst, block_num, n))
					return false;
				dst += n * BlockSize;
				bytes -= n * BlockSize;
				block_num += n;
			} else {
				// Through the bounce buffer
				auto n = std::clamp<uint32_t>(whole_blocks, 1u, SDCardDetail::BounceBlocks);
				auto bounce = bounce_buf();
				if (!transfer_blocks(false, bounce, block_num, n))
					return false;
				auto len = std::min(bytes, n * BlockSize);
				std::memcpy(dst, bounce, len);
				dst += len;
				bytes -= len;
				block_num += n;
			}
		}
		return true;
	}

	// Writes buf.size() bytes, starting at block block_num. A size that's not a whole number of blocks pads
	// the last block with zeros.
	bool write(std::span<const uint8_t> buf, uint32_t block_num) {
		if (status != Status::Mounted)
			return false;

		auto src = buf.data();
		uint32_t bytes = buf.size_bytes();

		while (bytes > 0) {
			uint32_t whole_blocks = bytes / BlockSize;

			if (is_dma_safe(src) && whole_blocks > 0) {
				auto n = std::min(whole_blocks, SDCardDetail::MaxBlocksPerTransfer);
				if (!transfer_blocks(true, const_cast<uint8_t *>(src), block_num, n))
					return false;
				src += n * BlockSize;
				bytes -= n * BlockSize;
				block_num += n;
			} else {
				auto n = std::clamp<uint32_t>(whole_blocks, 1u, SDCardDetail::BounceBlocks);
				auto bounce = bounce_buf();
				auto len = std::min(bytes, n * BlockSize);
				std::memcpy(bounce, src, len);
				std::memset(bounce + len, 0, n * BlockSize - len);
				if (!transfer_blocks(true, bounce, block_num, n))
					return false;
				src += len;
				bytes -= len;
				block_num += n;
			}
		}
		return true;
	}

	// The STM32 driver's async write API (drivers/sdcard.hh). Here a write is done when start_write_dma() returns.
	enum class AsyncState { Idle, Transfer, Programming };
	static constexpr bool HasAsyncWrite = false;

	bool start_write_dma(std::span<const uint8_t> buf, uint32_t block_num) {
		return write(buf, block_num);
	}
	AsyncState poll() {
		return AsyncState::Idle;
	}
	bool buffer_in_use() const {
		return false;
	}
	void wait_idle() {
	}
	bool take_transfer_error() {
		return false;
	}
	bool take_async_error() {
		return false;
	}

	// Card's current state (CMD13), or false if it didn't respond
	bool read_card_status(uint32_t *card_status = nullptr) {
		uint32_t r = 0;
		if (!command(13, info.rca << 16, kCARD_ResponseTypeR1, &r, R1ErrorMask))
			return false;
		if (card_status)
			*card_status = r;
		return true;
	}

private:
	static constexpr uint32_t Inst = ConfT::SDPeriphNum;

	// R1 card status error bits (out of range, address, block length, erase, WP, lock, CRC, illegal command,
	// ECC, CC, general error, CSD overwrite, WP erase skip, AKE sequence)
	static constexpr uint32_t R1ErrorMask = 0xFDF98008;
	static constexpr uint32_t R1CurrentStateShift = 9;
	static constexpr uint32_t R1ReadyForData = 1u << 8;
	static constexpr uint32_t StateTransfer = 4;

	static constexpr uint32_t RootClockHz = 200'000'000;
	static constexpr uint32_t IdentClockHz = 400'000;
	static constexpr uint32_t DefaultSpeedHz = 25'000'000;
	static constexpr uint32_t HighSpeedHz = 50'000'000;

	uint32_t last_init_attempt_tm = 0;
	bool attempted_init = false;
	bool card_stuck = false; // the last init failed with the card still busy (ACMD41)

	static USDHC_Type *base() {
		USDHC_Type *const bases[] = USDHC_BASE_PTRS;
		return bases[Inst];
	}

	static uint32_t *adma_table() {
		return SDCardDetail::adma_table[Inst];
	}

	static uint8_t *bounce_buf() {
		return SDCardDetail::bounce_buffer[Inst];
	}

	// DMA needs 4-byte alignment. Whole cache lines, so that cache maintenance on the buffer doesn't
	// touch anything else. On the M7, not its TCMs: other bus masters can't reach them while it runs (DMA writes
	// to the DTCM, e.g. a buffer on the stack, are lost).
	static bool is_dma_safe(const void *p) {
		auto a = reinterpret_cast<uintptr_t>(p);
#if defined(CORE_CM7)
		if (a < 0x00020000 || (a >= 0x20000000 && a < 0x20020000))
			return false;
#endif
		return (a & (SystemCache::CacheLineBytes - 1)) == 0;
	}

	///////////// Pins and clock

	static GPIO_Type *gpio(uint8_t port) {
		GPIO_Type *const gpios[] = GPIO_BASE_PTRS;
		return gpios[port];
	}

	static constexpr bool uses_detect_gpio() {
		return ConfT::card_detect == DefaultSDCardConf::CardDetect::GPIOLow ||
			   ConfT::card_detect == DefaultSDCardConf::CardDetect::GPIOHigh;
	}

	static constexpr bool has_power_pin() {
		return ConfT::PowerPin.port != 0;
	}

	static void init_gpios() {
		if constexpr (uses_detect_gpio())
			gpio(ConfT::CardDetectPin.port)->GDIR &= ~(1u << ConfT::CardDetectPin.pin);

		if constexpr (has_power_pin()) {
			auto g = gpio(ConfT::PowerPin.port);
			g->DR |= (1u << ConfT::PowerPin.pin);
			g->GDIR |= (1u << ConfT::PowerPin.pin);
		}
	}

	static void set_power(bool on) {
		if constexpr (has_power_pin()) {
			auto g = gpio(ConfT::PowerPin.port);
			if (on)
				g->DR |= (1u << ConfT::PowerPin.pin);
			else
				g->DR &= ~(1u << ConfT::PowerPin.pin);
		}
	}

	static bool detect_pin_says_present() {
		if constexpr (uses_detect_gpio()) {
			bool high = gpio(ConfT::CardDetectPin.port)->PSR & (1u << ConfT::CardDetectPin.pin);
			return (ConfT::card_detect == DefaultSDCardConf::CardDetect::GPIOHigh) ? high : !high;
		} else
			return true;
	}

	// uSDHC clock root = SYS_PLL1_400M / 2. (USDHC_Init() turns on the clock gate.)
	static void init_clock() {
		// CCM roots: USDHC1 = 88, USDHC2 = 89, USDHC3 = 121. Mux 1 = SYS_PLL1_400M.
		constexpr uint32_t Root[4] = {0, 88, 89, 121};
		CCM->ROOT[Root[Inst]].TARGET_ROOT = CCM_TARGET_ROOT_ENABLE_MASK | CCM_TARGET_ROOT_MUX(1) |
											CCM_TARGET_ROOT_PRE_PODF(0) | CCM_TARGET_ROOT_POST_PODF(1);
		// NAND_USDHC_BUS root (the uSDHC's AHB clock): make sure it's on
		constexpr uint32_t NandUsdhcBusRoot = 18;
		CCM->ROOT[NandUsdhcBusRoot].TARGET_ROOT_SET = CCM_TARGET_ROOT_ENABLE_MASK;
	}

	///////////// Card presence

	// Whether a card might be present, so initializing it is worth trying. Rate-limits init attempts,
	// since each failed one takes time.
	bool card_maybe_present() {
		if (!detect_pin_says_present())
			return false;

		auto now = HAL_GetTick();
		auto interval = card_stuck ? ConfT::stuck_card_redetect_ms : ConfT::redetect_interval_ms;
		if (attempted_init && (now - last_init_attempt_tm) < interval)
			return false;
		attempted_init = true;
		last_init_attempt_tm = now;
		return true;
	}

	void try_init_card() {
		if (init_card()) {
			status = Status::Mounted;
			card_stuck = false;
			last_error = "";
		} else {
			status = Status::NoCard;
			// Counted from the end of the attempt
			last_init_attempt_tm = HAL_GetTick();
		}
	}

	///////////// Host controller

	void reset_host() {
		auto b = base();
		USDHC_Reset(b, kUSDHC_ResetAll, 1'000'000);

		// The reset doesn't clear these: a bootloader may have left the controller tuned for a UHS mode
		b->MIX_CTRL &= ~(USDHC_MIX_CTRL_EXE_TUNE_MASK | USDHC_MIX_CTRL_SMP_CLK_SEL_MASK |
						 USDHC_MIX_CTRL_AUTO_TUNE_EN_MASK | USDHC_MIX_CTRL_FBCLK_SEL_MASK | USDHC_MIX_CTRL_DDR_EN_MASK);
		b->AUTOCMD12_ERR_STATUS &=
			~(USDHC_AUTOCMD12_ERR_STATUS_EXECUTE_TUNING_MASK | USDHC_AUTOCMD12_ERR_STATUS_SMP_CLK_SEL_MASK);
		b->TUNING_CTRL &= ~USDHC_TUNING_CTRL_STD_TUNING_EN_MASK;
		b->DLL_CTRL = 0;
		b->STROBE_DLL_CTRL = 0;

		usdhc_config_t config{};
		config.dataTimeout = 0xF;
		config.endianMode = kUSDHC_EndianModeLittle;
		config.readWatermarkLevel = 0x80;
		config.writeWatermarkLevel = 0x80;
		config.readBurstLen = 8;
		config.writeBurstLen = 8;
		USDHC_Init(b, &config);

		UDSHC_SelectVoltage(b, false); // 3.3V signalling (VSELECT low)
		USDHC_SetDataBusWidth(b, kUSDHC_DataBusWidth1Bit);
		info.bus_clock_hz = USDHC_SetSdClock(b, RootClockHz, IdentClockHz);
	}

	// Waits until the controller can send a command (CMD and DAT lines free, e.g. after an R1b busy)
	bool wait_lines_idle(uint32_t timeout_ms = 1000) {
		constexpr uint32_t inhibit = kUSDHC_CommandInhibitFlag | kUSDHC_DataInhibitFlag;
		auto start = HAL_GetTick();
		while (USDHC_GetPresentStatusFlags(base()) & inhibit) {
			if ((HAL_GetTick() - start) > timeout_ms) {
				recover();
				return false;
			}
		}
		return true;
	}

	// After an error: reset the command and data state machines
	void recover() {
		USDHC_Reset(base(), kUSDHC_ResetCommand | kUSDHC_ResetData, 1'000'000);
		USDHC_ClearInterruptStatusFlags(base(), kUSDHC_AllInterruptFlags);
	}

	// Sends a command without data. response gets 1 word, or 4 for R2.
	bool command(uint32_t index,
				 uint32_t arg,
				 usdhc_card_response_type_t response_type,
				 uint32_t *response = nullptr,
				 uint32_t error_flags = 0) {
		usdhc_command_t cmd{};
		cmd.index = index;
		cmd.argument = arg;
		cmd.type = kCARD_CommandTypeNormal;
		cmd.responseType = response_type;
		cmd.responseErrorFlags = error_flags;

		usdhc_transfer_t xfer{.data = nullptr, .command = &cmd};

		if (!wait_lines_idle())
			return false;
		USDHC_ClearInterruptStatusFlags(base(), kUSDHC_AllInterruptFlags);

		if (USDHC_TransferBlocking(base(), nullptr, &xfer) != kStatus_Success) {
			recover();
			return false;
		}

		if (response) {
			auto words = (response_type == kCARD_ResponseTypeR2) ? 4 : 1;
			for (auto i = 0; i < words; i++)
				response[i] = cmd.response[i];
		}
		return true;
	}

	bool app_command(uint32_t index,
					 uint32_t arg,
					 usdhc_card_response_type_t response_type,
					 uint32_t *response = nullptr,
					 uint32_t error_flags = 0) {
		// CMD55: during identification, a v1 card's response can flag the CMD8 before it as illegal, so
		// don't check the error bits
		if (!command(55, info.rca << 16, kCARD_ResponseTypeR1))
			return false;
		return command(index, arg, response_type, response, error_flags);
	}

	// Reads (polled, no DMA) a short data block that a command returns, e.g. CMD6's switch status
	bool read_short_data(uint32_t index, uint32_t arg, uint32_t *dst, uint32_t bytes) {
		usdhc_command_t cmd{};
		cmd.index = index;
		cmd.argument = arg;
		cmd.type = kCARD_CommandTypeNormal;
		cmd.responseType = kCARD_ResponseTypeR1;
		cmd.responseErrorFlags = R1ErrorMask;

		usdhc_data_t data{};
		data.blockSize = bytes;
		data.blockCount = 1;
		data.rxData = dst;
		data.dataType = kUSDHC_TransferDataNormal;

		usdhc_transfer_t xfer{.data = &data, .command = &cmd};

		if (!wait_lines_idle())
			return false;
		USDHC_ClearInterruptStatusFlags(base(), kUSDHC_AllInterruptFlags);

		if (USDHC_TransferBlocking(base(), nullptr, &xfer) != kStatus_Success) {
			recover();
			return false;
		}
		return true;
	}

	bool fail(const char *where) {
		last_error = where;
		return false;
	}

	///////////// Card initialization

	bool init_card() {
		info = {};
		card_stuck = false;

		// Power-cycle the card (back to 3.3V signalling), and reset the controller
		if constexpr (has_power_pin()) {
			set_power(false);
			mdelay(ConfT::power_off_ms);
			set_power(true);
			mdelay(ConfT::power_on_ms);
		}
		reset_host();

		// 80 clocks for the card to start up
		if (!USDHC_SetCardActive(base(), 1'000'000))
			return fail("card active");

		// CMD0: idle
		if (!command(0, 0, kCARD_ResponseTypeNone))
			return fail("CMD0");

		// CMD8: interface condition: 2.7-3.6V, check pattern 0xAA. No response = a v1 card (or no card).
		uint32_t r = 0;
		if (command(8, 0x1AA, kCARD_ResponseTypeR7, &r)) {
			if ((r & 0xFFF) != 0x1AA)
				return fail("CMD8 check pattern");
			info.v2 = true;
		}

		// ACMD41: wait for power-up to finish. Ask for high capacity (HCS) if v2, at 3.2-3.4V.
		constexpr uint32_t OCR_Busy = 1u << 31; // 1 = done
		constexpr uint32_t OCR_CCS = 1u << 30;
		constexpr uint32_t OCR_HCS = 1u << 30;
		constexpr uint32_t OCR_32_34V = (1u << 20) | (1u << 21);
		auto start = HAL_GetTick();
		while (true) {
			if (!app_command(41, (info.v2 ? OCR_HCS : 0) | OCR_32_34V, kCARD_ResponseTypeR3, &info.ocr))
				return fail("ACMD41"); // no card
			if (info.ocr & OCR_Busy)
				break;
			if ((HAL_GetTick() - start) > 1000) {
				card_stuck = true;
				return fail("ACMD41 busy");
			}
			mdelay(2);
		}
		info.high_capacity = info.v2 && (info.ocr & OCR_CCS);

		// CMD2: CID. CMD3: card publishes its RCA.
		if (!command(2, 0, kCARD_ResponseTypeR2, info.cid.data()))
			return fail("CMD2");
		if (!command(3, 0, kCARD_ResponseTypeR6, &r))
			return fail("CMD3");
		info.rca = r >> 16;

		// CMD9: CSD, for the capacity
		if (!command(9, info.rca << 16, kCARD_ResponseTypeR2, info.csd.data()))
			return fail("CMD9");
		info.num_blocks = csd_num_blocks(info.csd);

		// CMD7: select the card (transfer state)
		if (!command(7, info.rca << 16, kCARD_ResponseTypeR1b, &r, R1ErrorMask))
			return fail("CMD7");

		// ACMD6: 4-bit bus
		if constexpr (ConfT::width == DefaultSDCardConf::Wide4) {
			if (!app_command(6, 2, kCARD_ResponseTypeR1, &r, R1ErrorMask))
				return fail("ACMD6");
			USDHC_SetDataBusWidth(base(), kUSDHC_DataBusWidth4Bit);
		}

		// CMD16: block length (SDSC only: it's fixed at 512 for SDHC/SDXC)
		if (!info.high_capacity) {
			if (!command(16, BlockSize, kCARD_ResponseTypeR1, &r, R1ErrorMask))
				return fail("CMD16");
		}

		// High speed (CMD6, if the card has it), then the bus clock
		uint32_t max_hz = DefaultSpeedHz;
		if (ConfT::speed_hz == 0 || ConfT::speed_hz > DefaultSpeedHz) {
			if (info.v2 && switch_to_high_speed()) {
				info.high_speed = true;
				max_hz = HighSpeedHz;
			}
		}
		if (ConfT::speed_hz != 0)
			max_hz = std::min(max_hz, ConfT::speed_hz);
		info.bus_clock_hz = USDHC_SetSdClock(base(), RootClockHz, max_hz);

		if (!wait_card_ready())
			return fail("not ready");

		return true;
	}

	// CMD6 mode 1, function group 1 (access mode) = 1 (high speed / SDR25)
	bool switch_to_high_speed() {
		alignas(4) std::array<uint8_t, 64> status{};
		if (!read_short_data(6, 0x80FF'FFF1, reinterpret_cast<uint32_t *>(status.data()), status.size()))
			return false;
		// The switch status is big-endian (byte 0 = bits 511:504). Group 1's result is bits 379:376.
		// The data port gives it as words in little-endian byte order (kUSDHC_EndianModeLittle).
		uint8_t group1 = status[16] & 0x0F;
		if (group1 != 1)
			return false;
		// The card switches within 8 clocks after the status
		mdelay(1);
		return true;
	}

	static uint32_t csd_bits(const std::array<uint32_t, 4> &csd, unsigned msb, unsigned lsb) {
		uint32_t val = 0;
		for (int bit = msb; bit >= int(lsb); bit--)
			val = (val << 1) | ((csd[bit / 32] >> (bit % 32)) & 1);
		return val;
	}

	static uint32_t csd_num_blocks(const std::array<uint32_t, 4> &csd) {
		auto structure = csd_bits(csd, 127, 126);
		if (structure == 0) {
			// CSD 1.0 (SDSC): (C_SIZE+1) * 2^(C_SIZE_MULT+2) blocks of 2^READ_BL_LEN bytes
			auto read_bl_len = csd_bits(csd, 83, 80);
			auto c_size = csd_bits(csd, 73, 62);
			auto c_size_mult = csd_bits(csd, 49, 47);
			uint64_t bytes = uint64_t(c_size + 1) << (c_size_mult + 2 + read_bl_len);
			return bytes / BlockSize;
		} else {
			// CSD 2.0 (SDHC/SDXC): (C_SIZE+1) * 512kB
			auto c_size = csd_bits(csd, 69, 48);
			return (c_size + 1) * 1024;
		}
	}

	// Waits until the card is in the transfer state, ready for data (e.g. after a write)
	bool wait_card_ready(uint32_t timeout_ms = 1000) {
		auto start = HAL_GetTick();
		while (true) {
			uint32_t r = 0;
			if (!read_card_status(&r))
				return false;
			if (((r >> R1CurrentStateShift) & 0xF) == StateTransfer && (r & R1ReadyForData))
				return true;
			if ((HAL_GetTick() - start) > timeout_ms)
				return false;
		}
	}

	///////////// Data transfer

	// Reads or writes count blocks (count <= MaxBlocksPerTransfer) by DMA. buf must be cache-line aligned.
	bool transfer_blocks(bool is_write, uint8_t *buf, uint32_t block_num, uint32_t count) {
		const uint32_t bytes = count * BlockSize;

		usdhc_data_t data{};
		data.enableAutoCommand12 = count > 1;
		data.blockSize = BlockSize;
		data.blockCount = count;
		data.dataType = kUSDHC_TransferDataNormal;
		if (is_write)
			data.txData = reinterpret_cast<const uint32_t *>(buf);
		else
			data.rxData = reinterpret_cast<uint32_t *>(buf);

		usdhc_command_t cmd{};
		cmd.index = is_write ? (count > 1 ? 25 : 24) : (count > 1 ? 18 : 17);
		cmd.argument = info.high_capacity ? block_num : block_num * BlockSize;
		cmd.type = kCARD_CommandTypeNormal;
		cmd.responseType = kCARD_ResponseTypeR1;
		cmd.responseErrorFlags = R1ErrorMask;

		usdhc_transfer_t xfer{.data = &data, .command = &cmd};

		usdhc_adma_config_t dma{};
		dma.dmaMode = kUSDHC_DmaModeAdma2;
		dma.burstLen = kUSDHC_EnBurstLenForINCR;
		dma.admaTable = adma_table();
		dma.admaTableWords = SDCardDetail::ADMATableWords;

		if (!wait_lines_idle())
			return fail("lines busy");

		// The DMA reads memory: write back what the CPU wrote. Or, it writes memory: drop the cache's copy,
		// so no dirty line gets written back over the DMA's data.
		if (is_write)
			SystemCache::clean_dcache_by_range(buf, bytes);
		else
			SystemCache::invalidate_dcache_by_range(buf, bytes);

		USDHC_ClearInterruptStatusFlags(base(), kUSDHC_AllInterruptFlags);
		auto err = USDHC_TransferBlocking(base(), &dma, &xfer);

		// Drop lines the CPU may have speculatively loaded during the DMA
		if (!is_write)
			SystemCache::invalidate_dcache_by_range(buf, bytes);

		if (err != kStatus_Success) {
			recover();
			if (count > 1)
				command(12, 0, kCARD_ResponseTypeR1b); // stop transmission, in case auto CMD12 didn't happen
			wait_card_ready();
			return fail(is_write ? "write" : "read");
		}

		// After a write, the card is busy programming
		if (is_write && !wait_card_ready())
			return fail("write: not ready");

		return true;
	}
};

} // namespace mdrivlib
