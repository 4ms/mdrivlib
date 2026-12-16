#pragma once
#include "drivers/bus_register.hh"
#include "drivers/i2c_config_struct.hh"
#include <bit>
#include <cstdint>
#include <optional>

// I2C master on an i.MX8MN I2C, over NXP's fsl_i2c (polled), with the API of mdrivlib's drivers/i2c.hh (STM32):
// device addresses are 8-bit (the 7-bit address shifted left), as the STM32 HAL takes them.
//
// The _IT versions block like the others (there are no interrupt-driven transfers yet).
//
// Clock: the I2C's root clock is set to the 24 MHz oscillator, and its gate turned on, by init().

#ifndef I2C_MEMADD_SIZE_8BIT
#define I2C_MEMADD_SIZE_8BIT 1u
#define I2C_MEMADD_SIZE_16BIT 2u
#endif

namespace mdrivlib
{

class I2CPeriph {
public:
	enum Error { I2C_NO_ERR, I2C_INIT_ERR, I2C_ALREADY_INIT, I2C_XMIT_ERR };

	I2CPeriph() = default;
	I2CPeriph(const I2CConfig &defs) {
		init(defs);
	}

	Error init(const I2CConfig &defs);
	void deinit();
	Error reset(const I2CConfig &defs) {
		deinit();
		return init(defs);
	}

	bool is_ready() {
		return initialized;
	}
	bool probe(uint16_t dev_address);

	// If the bus is stuck busy (no transfer of ours is in flight: they're blocking), resets the controller, which
	// releases it. Returns whether it did. (As the STM32 driver's)
	bool clear_stuck_busy();

	uint32_t get_error() const {
		return last_error;
	}
	bool had_error() const {
		return last_error != 0;
	}
	void clear_error() {
		last_error = 0;
	}

	template<typename Reg>
	requires std::derived_from<Reg, BusReg::WriteAccess>
	Error write_reg(uint16_t dev_address, Reg data) {
		auto d = std::bit_cast<uint8_t>(data);
		return mem_write(dev_address, Reg::Address, 1, &d, 1);
	}

	template<typename Reg>
	requires std::derived_from<Reg, BusReg::ReadAccess>
	std::optional<Reg> read_reg(uint16_t dev_address) {
		uint8_t data = 0;
		if (mem_read(dev_address, Reg::Address, 1, &data, 1) == I2C_NO_ERR)
			return Reg::make(data);
		return std::nullopt;
	}

	Error mem_read(uint16_t dev_address, uint16_t mem_address, uint32_t memadd_size, uint8_t *data, uint16_t size);
	Error mem_write(uint16_t dev_address, uint16_t mem_address, uint32_t memadd_size, uint8_t *data, uint16_t size);
	Error read(uint16_t dev_address, uint8_t *data, uint16_t size);
	Error write(uint16_t dev_address, uint8_t *data, uint16_t size);

	Error mem_read_IT(uint16_t dev_address, uint16_t mem_address, uint32_t memadd_size, uint8_t *data, uint16_t size) {
		return mem_read(dev_address, mem_address, memadd_size, data, size);
	}
	Error mem_write_IT(uint16_t dev_address, uint16_t mem_address, uint32_t memadd_size, uint8_t *data, uint16_t size) {
		return mem_write(dev_address, mem_address, memadd_size, data, size);
	}
	Error read_IT(uint16_t dev_address, uint8_t *data, uint16_t size) {
		return read(dev_address, data, size);
	}
	Error write_IT(uint16_t dev_address, uint8_t *data, uint16_t size) {
		return write(dev_address, data, size);
	}

	void enable_IT(uint8_t = 2, uint8_t = 2) {
	}
	void disable_IT() {
	}

private:
	bool initialized = false;
	uint32_t instance = 0;
	uint32_t last_error = 0;

	Error transfer(bool read, uint16_t dev_address, uint32_t subaddr, uint32_t subaddr_size, uint8_t *data, uint16_t size);
};

} // namespace mdrivlib
