#pragma once
#include "drivers/bus_register.hh"
#include "drivers/i2c_config_struct.hh"
#include <bit>
#include <cstdint>
#include <optional>

// I2C master on an i.MX8MN I2C, over NXP's fsl_i2c, with the API of mdrivlib's drivers/i2c.hh (STM32): device
// addresses are 8-bit (the 7-bit address shifted left), as the STM32 HAL takes them.
//
// The plain transfers are blocking (polled). After enable_IT(), the _IT ones are interrupt-driven, as on the STM32:
// they start the transfer and return. is_ready() says when it's done, and had_error() whether it failed. (Before
// enable_IT(), they block like the others.) A blocking transfer fails while an _IT one is in flight.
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
	// Re-initializes the controller (an _IT transfer in flight is dropped), keeping enable_IT()'s setting
	Error reset(const I2CConfig &defs);

	// Initialized, and no _IT transfer in flight
	bool is_ready() const {
		return initialized && !in_flight;
	}
	bool probe(uint16_t dev_address);

	// If a target is stuck mid-byte holding SDA low (noise made it miss a clock), clocks SCL until it lets go, then
	// sends a STOP, with the pads as GPIOs (I2CConfig's SCL_gpio and SDA_gpio: without them, does nothing). Then call
	// reset(), which gives the pads back to the I2C. (As the STM32 driver's)
	void clear_bus(const I2CConfig &defs);

	// If the bus is stuck busy with no transfer of ours in flight, resets the controller, which releases it. Returns
	// whether it did. (As the STM32 driver's)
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

	// The data must stay valid until is_ready()
	Error mem_read_IT(uint16_t dev_address, uint16_t mem_address, uint32_t memadd_size, uint8_t *data, uint16_t size) {
		return transfer_IT(true, dev_address, mem_address, memadd_size, data, size);
	}
	Error mem_write_IT(uint16_t dev_address, uint16_t mem_address, uint32_t memadd_size, uint8_t *data, uint16_t size) {
		return transfer_IT(false, dev_address, mem_address, memadd_size, data, size);
	}
	Error read_IT(uint16_t dev_address, uint8_t *data, uint16_t size) {
		return transfer_IT(true, dev_address, 0, 0, data, size);
	}
	Error write_IT(uint16_t dev_address, uint8_t *data, uint16_t size) {
		return transfer_IT(false, dev_address, 0, 0, data, size);
	}

	// Makes the _IT transfers interrupt-driven: registers the I2C's interrupt (on this core), at this priority
	void enable_IT(uint8_t pri1 = 2, uint8_t pri2 = 2);
	// Back to blocking _IT transfers (one in flight is aborted)
	void disable_IT();

private:
	bool initialized = false;
	bool it_enabled = false;
	uint8_t it_pri1 = 2;
	uint8_t it_pri2 = 2;
	uint32_t instance = 0;
	volatile bool in_flight = false;
	volatile uint32_t last_error = 0;

	Error transfer(bool read, uint16_t dev_address, uint32_t subaddr, uint32_t subaddr_size, uint8_t *data, uint16_t size);
	Error
	transfer_IT(bool read, uint16_t dev_address, uint32_t subaddr, uint32_t subaddr_size, uint8_t *data, uint16_t size);
	void transfer_done(uint32_t status);
	void abort_IT();
	friend struct I2CPeriphIRQ;
};

} // namespace mdrivlib
