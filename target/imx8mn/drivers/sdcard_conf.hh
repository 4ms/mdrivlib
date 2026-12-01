#pragma once
#include <concepts>
#include <cstdint>

// SD card configuration for the i.MX8MN uSDHC (see drivers/sdcard.hh).
// Same names as mdrivlib's drivers/sdcard_conf.hh where they mean the same thing, so code written for that
// (e.g. MetaModule's SDCardOps) builds with this one.

namespace mdrivlib
{

// A GPIO, by port (GPIO1-5) and pin (0-31). Port 0 = none.
struct SDCardGPIOPin {
	uint8_t port = 0;
	uint8_t pin = 0;
};

struct DefaultSDCardConf {
	// uSDHC instance: 1-3 (the 8MNANOLPD4-EVK's microSD slot is uSDHC2)
	static constexpr uint32_t SDPeriphNum = 2;

	// Highest SD bus clock to use. The card runs at up to 25 MHz (default speed), or up to 50 MHz if it
	// switches to high speed (SDR25). 0 = as fast as the card allows.
	static constexpr uint32_t speed_hz = 0;

	enum Width { Single, Wide4 };
	static constexpr Width width = Wide4;

	using GPIOPin = SDCardGPIOPin;

	// How card presence is detected:
	// None: no detect signal: a card is present if it responds to initialization.
	//       While no card is present, initialization is retried at most every redetect_interval_ms.
	// GPIOLow: if CardDetectPin is read as low, the card is present
	// GPIOHigh: if CardDetectPin is read as high, the card is present
	// (DAT3 detection isn't supported.)
	enum class CardDetect { None, GPIOLow, GPIOHigh };
	static constexpr CardDetect card_detect = CardDetect::None;
	static constexpr GPIOPin CardDetectPin{};
	static constexpr uint32_t redetect_interval_ms = 500;
	// CardDetect::None: after a card answered but never finished powering up (ACMD41 stayed busy),
	// wait this long after that attempt before the next one.
	static constexpr uint32_t stuck_card_redetect_ms = 5000;

	// Output that switches the card's power on (high) and off (low), or none.
	// Each card initialization power-cycles the card with it: that's the only way to get a card out of
	// 1.8V signalling (e.g. if a bootloader left it in a UHS mode).
	static constexpr GPIOPin PowerPin{};
	static constexpr uint32_t power_off_ms = 15; // off time for a power cycle
	static constexpr uint32_t power_on_ms = 5;	 // time for the supply to come up

	// Called once, before anything else: set up the pin mux and pad settings (CLK, CMD, DATA0-3, and the
	// detect and power GPIOs) for the board.
	static void init_pins() {
	}
};

template<typename T>
concept SDCardConfC = requires(T) { requires std::derived_from<T, DefaultSDCardConf>; };

} // namespace mdrivlib
