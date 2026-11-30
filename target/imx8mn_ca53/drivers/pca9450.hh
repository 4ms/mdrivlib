#pragma once
// NXP PCA9450B/C PMIC (8MNANOLPD4 SOM: I2C1, address 0x25), over the MCUX ii2c driver (polled).
//
// Rails on the SOM: BUCK1 = VDD_SOC, BUCK2 (dual phase with BUCK3) = VDD_ARM, BUCK4 = 3V3, BUCK5 = 1V8,
// BUCK6 = NVCC_DRAM. BUCK1-3: 0.6V + 12.5mV * code. BUCK2OUT_DVS0 is the run voltage (DVS1 is for standby).
//
// The I2C pins and clock root must be set up first (see the app's board setup).
#include "fsl_i2c.h"
#include <cstdint>
#include <optional>

namespace mdrivlib
{

class PCA9450 {
public:
	enum Reg : uint8_t {
		DEV_ID = 0x00,
		BUCK123_DVS = 0x0C,
		BUCK1OUT_LIMIT = 0x0D,
		BUCK2OUT_LIMIT = 0x0E,
		BUCK1CTRL = 0x10,
		BUCK1OUT_DVS0 = 0x11,
		BUCK2CTRL = 0x13,
		BUCK2OUT_DVS0 = 0x14,
		BUCK2OUT_DVS1 = 0x15,
	};

	static constexpr uint8_t DefaultAddr = 0x25;

	PCA9450(I2C_Type *i2c, uint32_t i2c_clock_Hz, uint8_t addr = DefaultAddr)
		: i2c{i2c}
		, addr{addr} {
		i2c_master_config_t cfg;
		I2C_MasterGetDefaultConfig(&cfg);
		cfg.baudRate_Bps = 400'000;
		I2C_MasterInit(i2c, &cfg, i2c_clock_Hz);
	}

	std::optional<uint8_t> read(uint8_t reg) {
		uint8_t val = 0;
		if (transfer(kI2C_Read, reg, val) != kStatus_Success)
			return std::nullopt;
		return val;
	}

	bool write(uint8_t reg, uint8_t val) {
		return transfer(kI2C_Write, reg, val) == kStatus_Success;
	}

	// BUCK1-3 voltage code <-> mV
	static constexpr uint32_t buck123_mV(uint8_t code) {
		return 600 + (code & 0x7F) * 25 / 2;
	}
	static constexpr uint8_t buck123_code(uint32_t mV) {
		return mV <= 600 ? 0 : (mV - 600) * 2 / 25;
	}

	std::optional<uint32_t> vdd_arm_mV() {
		auto code = read(BUCK2OUT_DVS0);
		return code ? std::optional{buck123_mV(*code)} : std::nullopt;
	}

	std::optional<uint32_t> vdd_soc_mV() {
		auto code = read(BUCK1OUT_DVS0);
		return code ? std::optional{buck123_mV(*code)} : std::nullopt;
	}

	// Sets VDD_ARM and reads it back. Doesn't wait for the ramp (at most 25mV/us; see BUCK2CTRL).
	// Refuses voltages over BUCK2OUT_LIMIT or outside 0.8V..1.0V (the A53's operating range).
	bool set_vdd_arm_mV(uint32_t mV) {
		if (mV < 800 || mV > 1000)
			return false;
		auto code = buck123_code(mV);
		auto limit = read(BUCK2OUT_LIMIT);
		if (!limit || code > (*limit & 0x7F))
			return false;
		if (!write(BUCK2OUT_DVS0, code))
			return false;
		return read(BUCK2OUT_DVS0) == code;
	}

private:
	I2C_Type *i2c;
	uint8_t addr;

	status_t transfer(i2c_direction_t dir, uint8_t reg, uint8_t &val) {
		i2c_master_transfer_t xfer{};
		xfer.flags = kI2C_TransferDefaultFlag;
		xfer.slaveAddress = addr;
		xfer.direction = dir;
		xfer.subaddress = reg;
		xfer.subaddressSize = 1;
		xfer.data = &val;
		xfer.dataSize = 1;
		return I2C_MasterTransferBlocking(i2c, &xfer);
	}
};

static_assert(PCA9450::buck123_code(1000) == 0x20);
static_assert(PCA9450::buck123_code(850) == 0x14);
static_assert(PCA9450::buck123_mV(0x1C) == 950);

} // namespace mdrivlib
