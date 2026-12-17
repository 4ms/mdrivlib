#pragma once
#include <cstddef>
#include <cstdint>

// GPIO pins for the i.MX8MN (A53s and M7), with the API of mdrivlib's drivers/pin.hh (STM32) where it applies:
// Pin{PinDef, PinMode, ...}, high(), low(), set_to(), read(), is_on(), and FPin.
//
// A pin is a pad (its IOMUXC mux, daisy-chain input and pad control registers) and, for GPIO use, a GPIO bank
// (1-5) and bit. The pad is given as NXP's fsl_iomuxc.h macro for the function, e.g.
//   PinDef{GPIO::_3, PinNum::_21, {IOMUXC_SAI5_RXD0_GPIO3_IO21}}
// (or for a peripheral function, without the GPIO: PinDef{.pad = {IOMUXC_I2C3_SCL_I2C3_SCL}}).
//
// The GPIO banks' clocks must be on (U-Boot leaves them on).

namespace mdrivlib
{

enum class PinPolarity { Normal, Inverted };

enum class PinMode { Input, Output, Alt, Analog };

enum class PinPull { None, Up, Down };

enum class PinSpeed { Low, Medium, High, VeryHigh };

enum class PinOType { PushPull, OpenDrain };

// GPIO bank 1-5 (Unused: the pin isn't used as a GPIO)
enum class GPIO : uint8_t { Unused = 0, _1 = 1, _2, _3, _4, _5 };

// clang-format off
enum class PinNum : uint8_t {
	_0, _1, _2, _3, _4, _5, _6, _7, _8, _9, _10, _11, _12, _13, _14, _15,
	_16, _17, _18, _19, _20, _21, _22, _23, _24, _25, _26, _27, _28, _29, _30, _31,
};
// clang-format on

// For code shared with the STM32 that names an alternate function: not used (the pad's mux mode is in IomuxPad)
enum class PinAF : uint8_t { AFNone = 0 };

// A pad's IOMUXC registers and settings, in the order of NXP's fsl_iomuxc.h macros
struct IomuxPad {
	uint32_t mux_reg = 0;
	uint32_t mux_mode = 0;
	uint32_t input_reg = 0;
	uint32_t input_daisy = 0;
	uint32_t config_reg = 0;
};

// Pad control (IOMUXC SW_PAD_CTL_PAD_*): drive strength, slew rate, open drain, pull, hysteresis
namespace PadCtl
{
constexpr uint32_t DSE(uint32_t x) { // drive strength, 0-7 (see the RM: 6 is NXP's usual setting)
	return x & 0x7;
}
constexpr uint32_t FSEL(uint32_t x) { // slew rate: 0, 1 = slow, 2, 3 = fast
	return (x & 0x3) << 3;
}
constexpr uint32_t ODE = 1u << 5;  // open drain
constexpr uint32_t PUE = 1u << 6;  // pull up (else down), if PE
constexpr uint32_t HYS = 1u << 7;  // Schmitt trigger input
constexpr uint32_t PE = 1u << 8;   // pull enable
constexpr uint32_t SION = 1u << 4; // (in the mux register, not the pad control) input path on: read an output
} // namespace PadCtl

struct PinDef {
	GPIO gpio = GPIO::Unused;
	PinNum pin = PinNum::_0;
	IomuxPad pad{};
	PinAF af = PinAF::AFNone; // unused, for STM32-style code

	constexpr bool is_gpio() const {
		return gpio != GPIO::Unused;
	}
	constexpr bool has_pad() const {
		return pad.mux_reg != 0;
	}
	constexpr uintptr_t gpio_base() const {
		return 0x30200000u + (static_cast<uint32_t>(gpio) - 1) * 0x10000u;
	}
	constexpr uint32_t bit() const {
		return 1u << static_cast<uint32_t>(pin);
	}
};

namespace GPIORegs
{
struct Regs {
	volatile uint32_t DR;
	volatile uint32_t GDIR;
	volatile uint32_t PSR;
	volatile uint32_t ICR1;
	volatile uint32_t ICR2;
	volatile uint32_t IMR;
	volatile uint32_t ISR;
	volatile uint32_t EDGE_SEL;
};
inline Regs &regs(const PinDef &def) {
	return *reinterpret_cast<Regs *>(def.gpio_base());
}
} // namespace GPIORegs

inline void reg32_write(uint32_t addr, uint32_t val) {
	*reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(addr)) = val;
}

// Sets up a pad: mux mode (+ SION), daisy chain, pad control
inline void init_pad(const IomuxPad &pad, uint32_t pad_ctl, bool sion = false) {
	if (pad.mux_reg == 0)
		return;
	reg32_write(pad.mux_reg, (pad.mux_mode & 0x7) | (sion ? PadCtl::SION : 0));
	if (pad.input_reg)
		reg32_write(pad.input_reg, pad.input_daisy);
	if (pad.config_reg)
		reg32_write(pad.config_reg, pad_ctl);
}

constexpr uint32_t pad_ctl(PinPull pull, PinSpeed speed, PinOType otype) {
	uint32_t v = PadCtl::DSE(6) | PadCtl::HYS;
	v |= PadCtl::FSEL(speed == PinSpeed::Low ? 0 : speed == PinSpeed::Medium ? 1 : 2);
	if (otype == PinOType::OpenDrain)
		v |= PadCtl::ODE;
	if (pull == PinPull::Up)
		v |= PadCtl::PE | PadCtl::PUE;
	else if (pull == PinPull::Down)
		v |= PadCtl::PE;
	return v;
}

struct Pin {
	PinDef def{};
	PinPolarity polarity = PinPolarity::Normal;

	Pin() = default;

	Pin(PinDef pindef,
		PinMode mode = PinMode::Input,
		PinPull pull = PinPull::None,
		PinPolarity polarity = PinPolarity::Normal,
		PinSpeed speed = PinSpeed::High,
		PinOType otype = PinOType::PushPull)
		: def{pindef}
		, polarity{polarity} {
		init(mode, pull, speed, otype);
	}

	// Older STM32-style signature: Pin(GPIO, PinNum, mode) is not supported on the i.MX8MN (a pin needs its pad)

	void init(PinMode mode,
			  PinPull pull = PinPull::None,
			  PinSpeed speed = PinSpeed::High,
			  PinOType otype = PinOType::PushPull) {
		// GPIO pads read back as inputs only with SION, so outputs set it too (read() works on them)
		init_pad(def.pad, pad_ctl(pull, speed, otype), def.is_gpio() && mode == PinMode::Output);
		if (!def.is_gpio() || mode == PinMode::Alt)
			return;
		auto &r = GPIORegs::regs(def);
		if (mode == PinMode::Output)
			r.GDIR = r.GDIR | def.bit();
		else
			r.GDIR = r.GDIR & ~def.bit();
	}

	void high() const {
		auto &r = GPIORegs::regs(def);
		r.DR = r.DR | def.bit();
	}
	void low() const {
		auto &r = GPIORegs::regs(def);
		r.DR = r.DR & ~def.bit();
	}
	void set_to(uint32_t v) const {
		if (v)
			high();
		else
			low();
	}
	void toggle() const {
		auto &r = GPIORegs::regs(def);
		r.DR = r.DR ^ def.bit();
	}
	bool read_raw() const {
		return GPIORegs::regs(def).PSR & def.bit();
	}
	uint8_t read() const {
		return read_raw() ? 1 : 0;
	}
	bool is_on() const {
		return read_raw() != (polarity == PinPolarity::Inverted);
	}
	void on() const {
		set_to(polarity == PinPolarity::Normal);
	}
	void off() const {
		set_to(polarity != PinPolarity::Normal);
	}
};

// A pin known at compile time
template<PinDef Def,
		 PinMode Mode = PinMode::Input,
		 PinPolarity Polarity = PinPolarity::Normal,
		 PinPull Pull = PinPull::None>
struct FPin {
	FPin() {
		init();
	}
	// As the STM32 FPin's: the pull, speed and output type given at construction
	FPin(PinPull pull, PinSpeed speed = PinSpeed::High, PinOType otype = PinOType::PushPull) {
		Pin{Def, Mode, pull, Polarity, speed, otype};
	}
	static void init() {
		Pin{Def, Mode, Pull, Polarity};
	}
	static void high() {
		GPIORegs::regs(Def).DR = GPIORegs::regs(Def).DR | Def.bit();
	}
	static void low() {
		GPIORegs::regs(Def).DR = GPIORegs::regs(Def).DR & ~Def.bit();
	}
	static void set_to(uint32_t v) {
		if (v)
			high();
		else
			low();
	}
	static bool read_raw() {
		return GPIORegs::regs(Def).PSR & Def.bit();
	}
	// As the STM32 FPin's: with the polarity (Inverted: true when low)
	static bool read() {
		return is_on();
	}
	static bool is_on() {
		return read_raw() != (Polarity == PinPolarity::Inverted);
	}
	static void on() {
		set_to(Polarity == PinPolarity::Normal);
	}
	static void off() {
		set_to(Polarity != PinPolarity::Normal);
	}
};

} // namespace mdrivlib
