#pragma once
#include "drivers/codec.hh"
#include "drivers/i2c.hh"
#include "drivers/pin.hh"
#include <cstdint>

// PCM3168 codec on an i.MX8MN SAI (drivers/sai_tdm_periph.hh), with the API of mdrivlib's drivers/codec_PCM3168.hh.
//
// The order differs from the STM32 version's, as the i.MX8MN player found it works: init() starts MCLK and then
// releases the codec's reset; start() starts the SAI clocks and the DMA and then (the first time) writes the
// codec's registers, which it only takes once BCLK and LRCLK run.

namespace mdrivlib
{

class CodecPCM3168 : public CodecBase {
public:
	CodecPCM3168(I2CPeriph &i2c, const SaiConfig &saidef);

	Error init();
	void start();
	void stop();

	void pause_irq();
	void resume_irq();

	// Whether start() has written the codec's registers
	bool is_configured() const {
		return configured;
	}

	// The codec's 7-bit I2C address (init() looks for it at the configured address, then the other three), or 0
	uint8_t address() const {
		return present ? I2C_address >> 1 : 0;
	}

private:
	I2CPeriph &i2c_;
	Pin reset_pin_;
	uint8_t I2C_address;
	bool present = false;
	bool configured = false;

	Error write_register(uint8_t reg, uint8_t value);
	Error write_all_registers();
};

} // namespace mdrivlib
