#pragma once
#include "drivers/rcc.hh"
#include "drivers/sdcard_conf.hh"
#include "drivers/sdcard_target.hh"
#include "drivers/stm32xx.h"
#include <span>

namespace mdrivlib
{

template<SDCardConfC ConfT>
struct SDCard {
	SD_HandleTypeDef hsd{};
	enum class Status { NotInit, NoCard, Mounted } status = Status::NotInit;
	Pin card_det_pin;

	using Target = SDMMCTarget<ConfT>;

	static constexpr uint32_t BlockSize = 512;

	SDCard() {
		Target::setup_hal_handle(hsd);

		//FIXME: handle other SDMMC#
		RCC_Enable::SDMMC1_::set();

		hsd.Instance = SDMMC1;
		HAL_SD_DeInit(&hsd);

		Pin{ConfT::D0, PinMode::Alt, PinPull::Up, PinPolarity::Normal, PinSpeed::VeryHigh};
		Pin{ConfT::D1, PinMode::Alt, PinPull::Up, PinPolarity::Normal, PinSpeed::VeryHigh};
		Pin{ConfT::D2, PinMode::Alt, PinPull::Up, PinPolarity::Normal, PinSpeed::VeryHigh};
		Pin{ConfT::CMD, PinMode::Alt, PinPull::Up, PinPolarity::Normal, PinSpeed::VeryHigh};
		Pin{ConfT::SCLK, PinMode::Alt, PinPull::Up, PinPolarity::Normal, PinSpeed::VeryHigh};

		// With DAT3 card detect, D3 is switched between GPIO and AltFunc by set_status_*()
		if constexpr (ConfT::card_detect != DefaultSDCardConf::CardDetect::DAT3)
			Pin{ConfT::D3, PinMode::Alt, PinPull::Up, PinPolarity::Normal, PinSpeed::VeryHigh};

		if constexpr (uses_detect_gpio())
			card_det_pin.init(ConfT::CardDetectPin, PinMode::Input, ConfT::card_detect_pull);

		init();
	}

	void init() {
		if (status != Status::NotInit)
			return;

		set_status_nocard();
		if (card_maybe_present()) {
			set_status_mounted();
			if (HAL_SD_Init(&hsd) != HAL_OK) {
				set_status_nocard();
				return;
			}
			if constexpr (ConfT::width == DefaultSDCardConf::Wide4)
				Target::config_widebus(&hsd);
		}
	}

	uint32_t get_card_num_blocks() {
		if (!detect_card())
			return 0;

		HAL_SD_CardInfoTypeDef info;
		auto err = HAL_SD_GetCardInfo(&hsd, &info);
		if (err != HAL_OK)
			return 0;

		return info.BlockNbr;
	}

	bool detect_card() {
		switch (status) {
			case Status::NoCard:
				if (card_maybe_present()) {
					set_status_mounted();
					HAL_SD_DeInit(&hsd);
					// HAL_SD_Init() ORs its errors into ErrorCode, and nothing clears it
					if constexpr (ConfT::card_detect == DefaultSDCardConf::CardDetect::None)
						hsd.ErrorCode = HAL_SD_ERROR_NONE;
					if (HAL_SD_Init(&hsd) != HAL_OK) {
						// printf_("Cannot re-mount, err %d\n", (unsigned)HAL_SD_GetError(&hsd));
						if constexpr (ConfT::card_detect == DefaultSDCardConf::CardDetect::None)
							note_failed_init();
						mdrivlib::RCC_Reset::SDMMC1_::set();
						// With no detect signal, a failed init just means no card, and this runs
						// every redetect_interval_ms: don't stall the caller
						if constexpr (ConfT::card_detect != DefaultSDCardConf::CardDetect::None)
							HAL_Delay(100);
						mdrivlib::RCC_Reset::SDMMC1_::clear();
						set_status_nocard();
					} else if constexpr (ConfT::card_detect == DefaultSDCardConf::CardDetect::None) {
						card_stuck = false;
					}
				}
				break;

			case Status::Mounted: {
				// A detect switch reports removal right away, without waiting for a command to fail
				if constexpr (uses_detect_gpio()) {
					if (!card_maybe_present()) {
						set_status_nocard();
						break;
					}
				}
				// No status check while an async write is in progress
				if (async_state != AsyncState::Idle) {
					poll();
					if (async_state != AsyncState::Idle || status != Status::Mounted)
						break;
				}
				hsd.ErrorCode = HAL_SD_ERROR_NONE;
				auto cardstate = HAL_SD_GetCardState(&hsd);
				if (HAL_SD_GetError(&hsd) != HAL_SD_ERROR_NONE || cardstate == HAL_SD_CARD_DISCONNECTED ||
					cardstate == HAL_SD_CARD_ERROR)
					set_status_nocard();
			} break;

			case Status::NotInit:
				init();
				break;
		}
		return (status == Status::Mounted);
	}

	bool try_mount() {
		if (status == Status::Mounted)
			return true;
		if (status == Status::NoCard) {
			if constexpr (ConfT::card_detect == DefaultSDCardConf::CardDetect::DAT3) {
				if (card_det_pin.is_on()) {
					set_status_mounted();
					return true;
				}
			} else {
				return detect_card(); // tries to initialize the card (rate-limited)
			}
		}
		return false;
	}

	void check_status() {
		if (status != Status::Mounted || async_state != AsyncState::Idle)
			return;

		hsd.ErrorCode = HAL_SD_ERROR_NONE;
		auto cardstate = HAL_SD_GetCardState(&hsd);
		if (HAL_SD_GetError(&hsd) != HAL_SD_ERROR_NONE || cardstate == HAL_SD_CARD_DISCONNECTED ||
			cardstate == HAL_SD_CARD_ERROR)
			set_status_nocard();
	}

	bool wait_until_ready() {
		if (status != Status::Mounted)
			return false;

		wait_idle();
		if (status != Status::Mounted)
			return false;

		constexpr uint32_t timeout = 1000;
		uint32_t tm = HAL_GetTick();
		while ((HAL_GetTick() - tm) < timeout) {
			if (HAL_SD_GetCardState(&hsd) == HAL_SD_CARD_TRANSFER)
				return true; //Transfer OK
			if (HAL_SD_GetCardState(&hsd) == HAL_SD_CARD_READY)
				return true; //Card is ready<<<Check this, it's not in ST BSP
		}

		return false;
	}

	// Read from SD card into a generic data structure
	bool read(std::span<uint8_t> buf, uint32_t block_num) {
		// constexpr uint32_t timeout = 2000; //2 seconds
		uint32_t bytes_to_read = buf.size_bytes();
		auto read_ptr = buf.data();

		bool buf_is_aligned = !(reinterpret_cast<uintptr_t>(buf.data()) & 0b11);

		if (buf_is_aligned && (bytes_to_read >= BlockSize)) {
			uint32_t numblocks = bytes_to_read / BlockSize;

			if (!wait_until_ready())
				return false;
			if (!Target::read(&hsd, read_ptr, block_num, numblocks))
				return false;
			if (!wait_until_ready())
				return false;

			uint32_t bytes_read = numblocks * BlockSize;
			if (bytes_to_read == bytes_read)
				return true;

			//setup for reading the remainder
			bytes_to_read -= bytes_read;
			block_num += numblocks;
			read_ptr += bytes_read;
		}

		while (bytes_to_read > 0) {
			alignas(4) uint8_t aligned_data[BlockSize];
			constexpr uint32_t numblocks = 1;

			if (!wait_until_ready())
				return false;
			if (!Target::read(&hsd, aligned_data, block_num, numblocks))
				return false;
			if (!wait_until_ready())
				return false;

			uint32_t bytes_to_copy = std::min(bytes_to_read, BlockSize);
			for (unsigned i = 0; i < bytes_to_copy; i++) {
				*read_ptr++ = aligned_data[i];
			}
			bytes_to_read -= bytes_to_copy;
			block_num++;
		}
		return true;
	}

	bool write(const std::span<const uint8_t> buf, uint32_t block_num) {
		// constexpr uint32_t timeout = 0xFFFFFF;
		uint32_t bytes_to_write = buf.size_bytes();

		// STM32 HAL is not const-correct, so we must perform a const cast
		auto buf_ptr = const_cast<uint8_t *>(buf.data());

		if (bytes_to_write >= BlockSize) {
			uint32_t numblocks = bytes_to_write / BlockSize;
			// if (HAL_SD_WriteBlocks(&hsd, buf_ptr, block_num, numblocks, timeout) != HAL_OK)
			// 	return false;
			if (!wait_until_ready())
				return false;
			if (!Target::write(&hsd, buf_ptr, block_num, numblocks))
				return false;
			if (!wait_until_ready())
				return false;

			uint32_t bytes_written = numblocks * 512;
			if (bytes_to_write == bytes_written)
				return true;

			//setup for writing the remainder (less than a whole block)
			bytes_to_write -= bytes_written;
			block_num += numblocks;
			buf_ptr += bytes_written;
		}

		// Handle writing less than a whole block, by copying and padding
		if (bytes_to_write > 0 && bytes_to_write < 512) {
			alignas(4) uint8_t _data[512];
			uint8_t *dst = _data;
			for (unsigned i = 0; i < 512; i++) {
				if (i < bytes_to_write)
					*dst++ = *buf_ptr++;
				else
					*dst++ = 0;
			}

			constexpr uint32_t numblocks = 1;
			// if (HAL_SD_WriteBlocks(&hsd, _data, block_num, numblocks, timeout) != HAL_OK)
			// 	return false;
			if (!wait_until_ready())
				return false;
			if (!Target::write(&hsd, _data, block_num, numblocks))
				return false;
			if (!wait_until_ready())
				return false;
		}
		return true;
	}

	// Async write: start_write_dma() returns once the transfer has started, then call poll()
	// until it returns Idle. The buffer must not change while buffer_in_use().
	enum class AsyncState { Idle, Transfer, Programming };

	static constexpr bool HasAsyncWrite = requires(SD_HandleTypeDef *h) { Target::poll_dma(h); };

	// Without async DMA on this target: an ordinary write, done when this returns
	bool start_write_dma(std::span<const uint8_t> buf, uint32_t block_num) {
		if constexpr (!HasAsyncWrite)
			return write(buf, block_num);

		const uint32_t numblocks = buf.size_bytes() / BlockSize;
		if (numblocks == 0 || buf.size_bytes() % BlockSize || ((uint32_t)buf.data() & 0b11))
			return false;

		if (!wait_until_ready())
			return false;

		hsd.ErrorCode = HAL_SD_ERROR_NONE;
		if constexpr (HasAsyncWrite) {
			if (!Target::write_dma(&hsd, const_cast<uint8_t *>(buf.data()), block_num, numblocks)) {
				// HAL may have already enabled the IDMA
				async_abort();
				return false;
			}
		}

		async_state = AsyncState::Transfer;
		async_start_tm = HAL_GetTick();
		return true;
	}

	AsyncState poll() {
		if constexpr (HasAsyncWrite)
			return poll_transfer();
		else
			return AsyncState::Idle;
	}

	bool buffer_in_use() const {
		return async_state == AsyncState::Transfer;
	}

	void wait_idle() {
		while (poll() != AsyncState::Idle)
			;
	}

	// The data of the last async write did not reach the card
	bool take_transfer_error() {
		bool err = transfer_error;
		transfer_error = false;
		return err;
	}

	// The card failed to program the data of an async write
	bool take_async_error() {
		bool err = async_error;
		async_error = false;
		return err;
	}

	uint32_t test_rx_speed(uint32_t block_num = 0, uint32_t end_block = 10 * 2048) {
		alignas(4) uint8_t _data[512];

		uint32_t start_tm = HAL_GetTick();
		while (block_num < end_block) {
			if (!Target::read(&hsd, _data, block_num++, 1))
				return 0;
		}
		uint32_t stop_tm = HAL_GetTick();
		return stop_tm - start_tm;
	}

private:
	uint32_t last_init_attempt_tm = 0;
	bool attempted_init = false;
	bool card_stuck = false; // CardDetect::None: the last init failed with the card still busy

	// CardDetect::None: a card that answers but never finishes powering up costs a whole ACMD41
	// timeout (~1 s+) on every attempt, so back off. Counted from the end of the attempt, to give
	// the caller that long to run between attempts.
	void note_failed_init() {
		card_stuck = (hsd.ErrorCode & HAL_SD_ERROR_INVALID_VOLTRANGE) != 0;
		if (card_stuck)
			last_init_attempt_tm = HAL_GetTick();
	}

	static constexpr bool uses_detect_gpio() {
		return ConfT::card_detect == DefaultSDCardConf::CardDetect::GPIOLow ||
			   ConfT::card_detect == DefaultSDCardConf::CardDetect::GPIOHigh;
	}

	// Whether a card might be present, so initializing it is worth trying
	bool card_maybe_present() {
		if constexpr (ConfT::card_detect == DefaultSDCardConf::CardDetect::DAT3) {
			return card_det_pin.is_on();
		} else if constexpr (ConfT::card_detect == DefaultSDCardConf::CardDetect::GPIOLow) {
			return !card_det_pin.read_raw();
		} else if constexpr (ConfT::card_detect == DefaultSDCardConf::CardDetect::GPIOHigh) {
			return card_det_pin.read_raw();
		} else {
			// No detect signal: rate-limit init attempts, since each failed one takes time
			auto now = HAL_GetTick();
			auto interval = card_stuck ? ConfT::stuck_card_redetect_ms : ConfT::redetect_interval_ms;
			if (attempted_init && (now - last_init_attempt_tm) < interval)
				return false;
			attempted_init = true;
			last_init_attempt_tm = now;
			return true;
		}
	}

	AsyncState poll_transfer() {
		if (async_state == AsyncState::Transfer) {
			auto res = Target::poll_dma(&hsd);

			if (res == Target::DmaPoll::Busy) {
				// Card detect (D3) is a data line now, so a removed card ends up here
				if ((HAL_GetTick() - async_start_tm) > AsyncTimeout) {
					async_abort();
					async_transfer_failed();
				}
				return async_state;
			}

			if (res == Target::DmaPoll::Error) {
				async_abort();
				async_transfer_failed();
				return async_state;
			}

			async_state = AsyncState::Programming;
			async_start_tm = HAL_GetTick();
		}

		if (async_state == AsyncState::Programming) {
			// Retry a lost CMD13 response, but not an error in the card status (reading clears it)
			constexpr uint32_t retry_errors = HAL_SD_ERROR_CMD_RSP_TIMEOUT | HAL_SD_ERROR_CMD_CRC_FAIL;
			hsd.ErrorCode = HAL_SD_ERROR_NONE;
			auto cardstate = HAL_SD_GetCardState(&hsd);
			auto error = hsd.ErrorCode;

			if (error == HAL_SD_ERROR_NONE && (cardstate == HAL_SD_CARD_TRANSFER || cardstate == HAL_SD_CARD_READY))
				async_finish(true);
			else if ((error & ~retry_errors) || (HAL_GetTick() - async_start_tm) > AsyncTimeout)
				async_finish(false);
		}

		return async_state;
	}

	static constexpr uint32_t AsyncTimeout = 1000;

	AsyncState async_state = AsyncState::Idle;
	uint32_t async_start_tm = 0;
	bool async_error = false;
	bool transfer_error = false;

	void async_abort() {
		if (!Target::abort_dma(&hsd)) {
			Target::reset_peripheral();
			set_status_nocard();
		}
	}

	void async_transfer_failed() {
		transfer_error = true;
		async_state = AsyncState::Idle;
	}

	void async_finish(bool ok) {
		if (!ok)
			async_error = true;
		async_state = AsyncState::Idle;
	}

	void set_status_mounted() {
		status = Status::Mounted;
		// A programming error from before re-mounting must not fail the next write
		async_error = false;
		if constexpr (ConfT::card_detect == DefaultSDCardConf::CardDetect::DAT3)
			card_det_pin.init(ConfT::D3, PinMode::Alt, PinPull::None, PinPolarity::Normal, PinSpeed::VeryHigh);
	}

	void set_status_nocard() {
		status = Status::NoCard;
		if constexpr (ConfT::card_detect == DefaultSDCardConf::CardDetect::DAT3) {
			//TODO: Check if we need to toggle pin state, we might be able to read the pin
			// even when its in AF mode
			card_det_pin.init(ConfT::D3, PinMode::Input, PinPull::None);
			HAL_Delay(1);
		}
	}
};

} // namespace mdrivlib
