#include "drivers/i2c.hh"
#include "fsl_clock.h"
#include "fsl_i2c.h"

namespace mdrivlib
{

namespace
{
I2C_Type *base(uint32_t instance) {
	I2C_Type *const bases[] = I2C_BASE_PTRS;
	return bases[instance];
}

constexpr uint32_t ClockHz = 24'000'000;
} // namespace

I2CPeriph::Error I2CPeriph::init(const I2CConfig &defs) {
	if (defs.I2Cx < 1 || defs.I2Cx > 4)
		return I2C_INIT_ERR;
	instance = defs.I2Cx;

	const clock_root_control_t roots[] = {kCLOCK_RootI2c1, kCLOCK_RootI2c1, kCLOCK_RootI2c2, kCLOCK_RootI2c3, kCLOCK_RootI2c4};
	const clock_ip_name_t gates[] = I2C_CLOCKS;
	CLOCK_SetRootMux(roots[instance], kCLOCK_I2cRootmuxOsc24M);
	CLOCK_SetRootDivider(roots[instance], 1, 1);
	CLOCK_EnableClock(gates[instance]);

	// SION: the I2C reads the bus through the pad's input path
	init_pad(defs.SCL.pad, defs.pad_ctl, true);
	init_pad(defs.SDA.pad, defs.pad_ctl, true);

	i2c_master_config_t cfg;
	I2C_MasterGetDefaultConfig(&cfg);
	cfg.baudRate_Bps = defs.speed_hz;
	I2C_MasterInit(base(instance), &cfg, ClockHz);
	initialized = true;
	return I2C_NO_ERR;
}

void I2CPeriph::deinit() {
	if (initialized)
		I2C_MasterDeinit(base(instance));
	initialized = false;
}

I2CPeriph::Error I2CPeriph::transfer(
	bool read, uint16_t dev_address, uint32_t subaddr, uint32_t subaddr_size, uint8_t *data, uint16_t size) {
	if (!initialized)
		return I2C_INIT_ERR;

	i2c_master_transfer_t xfer{};
	xfer.flags = kI2C_TransferDefaultFlag;
	xfer.slaveAddress = dev_address >> 1;
	xfer.direction = read ? kI2C_Read : kI2C_Write;
	xfer.subaddress = subaddr;
	xfer.subaddressSize = subaddr_size;
	xfer.data = data;
	xfer.dataSize = size;
	auto status = I2C_MasterTransferBlocking(base(instance), &xfer);
	if (status != kStatus_Success) {
		last_error = uint32_t(status);
		return I2C_XMIT_ERR;
	}
	return I2C_NO_ERR;
}

bool I2CPeriph::clear_stuck_busy() {
	if (!initialized)
		return false;
	auto i2c = base(instance);
	if (!(i2c->I2SR & I2C_I2SR_IBB_MASK))
		return false;
	i2c->I2CR &= ~I2C_I2CR_IEN_MASK;
	i2c->I2CR |= I2C_I2CR_IEN_MASK;
	return true;
}

bool I2CPeriph::probe(uint16_t dev_address) {
	uint8_t dummy;
	return transfer(true, dev_address, 0, 0, &dummy, 1) == I2C_NO_ERR;
}

I2CPeriph::Error
I2CPeriph::mem_read(uint16_t dev_address, uint16_t mem_address, uint32_t memadd_size, uint8_t *data, uint16_t size) {
	return transfer(true, dev_address, mem_address, memadd_size, data, size);
}

I2CPeriph::Error
I2CPeriph::mem_write(uint16_t dev_address, uint16_t mem_address, uint32_t memadd_size, uint8_t *data, uint16_t size) {
	return transfer(false, dev_address, mem_address, memadd_size, data, size);
}

I2CPeriph::Error I2CPeriph::read(uint16_t dev_address, uint8_t *data, uint16_t size) {
	return transfer(true, dev_address, 0, 0, data, size);
}

I2CPeriph::Error I2CPeriph::write(uint16_t dev_address, uint8_t *data, uint16_t size) {
	return transfer(false, dev_address, 0, 0, data, size);
}

} // namespace mdrivlib
