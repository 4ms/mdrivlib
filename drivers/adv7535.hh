#pragma once
#include "drivers/display_timing.hh"
#include "drivers/i2c.hh"
#include <cstdint>
#include <cstdio>

namespace mdrivlib
{

// Analog Devices ADV7535: a MIPI DSI to HDMI bridge (e.g. NXP's IMX-MIPI-HDMI adapter for the i.MX8M EVKs), set up
// over I2C. It has two I2C maps: the main map, and the CEC/DSI map (its address is set in the main map).
//
// The sequence is NXP U-Boot's drivers/video/adv7535.c (and Linux's adv7533 support in adv7511), with the mode
// programmed into the bridge's own timing generator.
class Adv7535 {
public:
	// Addresses: 7-bit
	Adv7535(I2CPeriph &i2c, uint8_t main_addr = 0x3D, uint8_t cec_addr = 0x3C)
		: i2c{i2c}
		, main{uint8_t(main_addr << 1)}
		, cec{uint8_t(cec_addr << 1)}
		, cec_addr7{cec_addr} {
	}

	// Is it there? (Its revision: 0x14)
	bool probe() {
		uint8_t rev = 0;
		if (!read(main, 0x00, rev))
			return false;
		revision = rev;
		return true;
	}

	uint8_t get_revision() const {
		return revision;
	}

	// A monitor is plugged in (hot plug detect)
	bool hpd() {
		uint8_t v = 0;
		return read(main, 0x42, v) && (v & (1u << 6));
	}

	bool init(const DisplayTiming &t, unsigned dsi_lanes) {
		if (!probe())
			return false;

		bool ok = true;

		// Where the CEC/DSI map answers
		ok &= write(main, 0xE1, uint8_t(cec_addr7 << 1));

		// Power up
		ok &= write(main, 0x41, 0x10);

		uint8_t id_msb = 0, id_lsb = 0;
		read(cec, 0x00, id_msb);
		read(cec, 0x01, id_lsb);
		chip_id = (id_msb << 8) | id_lsb;

		// Fixed registers
		ok &= write(main, 0x16, 0x20);
		ok &= write(main, 0x9A, 0xE0);
		ok &= write(main, 0xBA, 0x70);
		ok &= write(main, 0xDE, 0x82);
		ok &= write(main, 0xE4, 0x40);
		ok &= write(main, 0xE5, 0x80);
		ok &= write(cec, 0x15, 0xD0);
		ok &= write(cec, 0x17, 0xD0);
		ok &= write(cec, 0x24, 0x20);
		ok &= write(cec, 0x57, 0x11);
		ok &= write(cec, 0x05, 0xC8);

		// DSI lanes, and the DSI clock divider (24-bit pixels): 2 lanes /6, 3 lanes /4, 4 lanes /3
		ok &= write(cec, 0x1C, uint8_t(dsi_lanes << 4));
		const uint8_t clock_div = dsi_lanes == 2 ? 6 : dsi_lanes == 3 ? 4 : 3;
		ok &= write(cec, 0x16, uint8_t(clock_div << 3));

		// The internal timing generator, with the mode (12-bit values, split over two registers each)
		ok &= write(cec, 0x27, 0xCB);
		ok &= write12(0x28, t.htotal());
		ok &= write12(0x2A, t.hsync_len);
		ok &= write12(0x2C, t.hfront_porch);
		ok &= write12(0x2E, t.hback_porch);
		ok &= write12(0x30, t.vtotal());
		ok &= write12(0x32, t.vsync_len);
		ok &= write12(0x34, t.vfront_porch);
		ok &= write12(0x36, t.vback_porch);
		// Reset it
		ok &= write(cec, 0x27, 0xCB);
		ok &= write(cec, 0x27, 0x8B);
		ok &= write(cec, 0x27, 0xCB);

		// HDMI (not DVI) output
		ok &= write(main, 0xAF, 0x16);
		// AVI infoframe: RGB, 16:9
		ok &= write(main, 0x55, 0x10);
		ok &= write(main, 0x56, 0x28);
		// General control packet: on, 24-bit color
		ok &= write(main, 0x40, 0x80);
		ok &= write(main, 0x4C, 0x04);
		// Down dither: 8 bits (the default)
		ok &= write(main, 0x49, 0x00);
		ok &= write(main, 0x4A, 0x80);

		// HDMI output on
		ok &= write(cec, 0xBE, 0x3D);
		ok &= write(cec, 0x03, 0x89);

		return ok;
	}

	// Restart the timing generator: its line timing starts over from the DSI stream. (Linux's bridge enable programs
	// it once the DSI host is running.)
	bool restart_timing_generator() {
		return write(cec, 0x27, 0xCB) && write(cec, 0x27, 0x8B) && write(cec, 0x27, 0xCB);
	}

	uint16_t get_chip_id() const {
		return chip_id; // 0x7533
	}

	// For debugging: a register of the main map, or the CEC/DSI map
	bool read_main(uint8_t reg, uint8_t &val) {
		return read(main, reg, val);
	}
	bool read_cec(uint8_t reg, uint8_t &val) {
		return read(cec, reg, val);
	}

private:
	bool read(uint8_t dev, uint8_t reg, uint8_t &val) {
		return i2c.mem_read(dev, reg, 1, &val, 1) == I2CPeriph::I2C_NO_ERR;
	}

	bool write(uint8_t dev, uint8_t reg, uint8_t val) {
		return i2c.mem_write(dev, reg, 1, &val, 1) == I2CPeriph::I2C_NO_ERR;
	}

	// reg: bits 11:4, reg + 1: bits 3:0 (in its upper nibble)
	bool write12(uint8_t reg, uint32_t v) {
		return write(cec, reg, uint8_t((v >> 4) & 0xFF)) && write(cec, reg + 1, uint8_t((v & 0xF) << 4));
	}

	I2CPeriph &i2c;
	uint8_t main; // 8-bit (shifted) addresses
	uint8_t cec;
	uint8_t cec_addr7;
	uint8_t revision = 0;
	uint16_t chip_id = 0;
};

} // namespace mdrivlib
