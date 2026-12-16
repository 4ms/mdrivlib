#pragma once
#include "drivers/pin.hh"
#include <cstdint>

// I2C configuration for the i.MX8MN (drivers/i2c.hh)

namespace mdrivlib
{

struct I2CConfig {
	uint32_t I2Cx = 1; // instance, 1-4
	PinDef SCL;
	PinDef SDA;
	uint32_t speed_hz = 100'000;
	unsigned priority1 = 2;
	unsigned priority2 = 0;
	// Pad control for SCL and SDA: NXP's (0x1C3: pull-up on, Schmitt trigger)
	uint32_t pad_ctl = PadCtl::DSE(3) | PadCtl::PUE | PadCtl::HYS | PadCtl::PE;
	// Optional: the same two pads as GPIOs (their GPIO mux mode), for clear_bus() to clock the bus by hand
	PinDef SCL_gpio{};
	PinDef SDA_gpio{};
};

} // namespace mdrivlib
