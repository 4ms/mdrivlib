#include "drivers/i2c.hh"
#include "drivers/interrupt.hh"
#include "drivers/pin.hh"
#include "fsl_clock.h"
#include "fsl_i2c.h"
#include <cstring>

namespace mdrivlib
{

namespace
{
I2C_Type *base(uint32_t instance) {
	I2C_Type *const bases[] = I2C_BASE_PTRS;
	return bases[instance];
}

constexpr uint32_t ClockHz = 24'000'000;

IRQn_Type irqn(uint32_t instance) {
	const IRQn_Type irqs[] = I2C_IRQS;
	return irqs[instance];
}

// fsl_i2c's state for the interrupt-driven transfers, one per I2C
i2c_master_handle_t handles[5];

// clear_bus()'s half clock period: a few us on either core (slow is fine: the targets have no minimum)
void bus_clear_half_clock_delay() {
	for (uint32_t i = 0; i < 2000; i++)
		asm volatile("nop");
}
} // namespace

// fsl_i2c's completion callback, in the I2C's interrupt
struct I2CPeriphIRQ {
	static void transfer_callback(I2C_Type *, i2c_master_handle_t *, status_t status, void *periph) {
		static_cast<I2CPeriph *>(periph)->transfer_done(uint32_t(status));
	}
};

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
	if (it_enabled) {
		InterruptControl::disable_irq(irqn(instance));
		abort_IT();
		it_enabled = false;
	}
	if (initialized)
		I2C_MasterDeinit(base(instance));
	initialized = false;
}

I2CPeriph::Error I2CPeriph::reset(const I2CConfig &defs) {
	bool was_it_enabled = it_enabled;
	deinit();
	clear_error();
	auto err = init(defs);
	if (err == I2C_NO_ERR && was_it_enabled)
		enable_IT(it_pri1, it_pri2);
	return err;
}

void I2CPeriph::enable_IT(uint8_t pri1, uint8_t pri2) {
	it_pri1 = pri1;
	it_pri2 = pri2;
	if (!initialized)
		return;

	// (As I2C_MasterTransferCreateHandle(), but without its EnableIRQ(): the interrupt is ours to route)
	auto irq = irqn(instance);
	InterruptControl::disable_irq(irq);
	abort_IT();
	auto &handle = handles[instance];
	std::memset(&handle, 0, sizeof(handle));
	handle.completionCallback = I2CPeriphIRQ::transfer_callback;
	handle.userData = this;

	Interrupt::register_and_start_isr(
		irq, pri1, pri2, [this] { I2C_MasterTransferHandleIRQ(base(instance), &handles[instance]); });
	it_enabled = true;
}

void I2CPeriph::disable_IT() {
	if (!it_enabled)
		return;
	InterruptControl::disable_irq(irqn(instance));
	abort_IT();
	it_enabled = false;
}

// (With the interrupt disabled)
void I2CPeriph::abort_IT() {
	if (!in_flight)
		return;
	I2C_MasterTransferAbort(base(instance), &handles[instance]);
	last_error = uint32_t(kStatus_I2C_Busy);
	in_flight = false;
}

I2CPeriph::Error I2CPeriph::transfer_IT(
	bool read, uint16_t dev_address, uint32_t subaddr, uint32_t subaddr_size, uint8_t *data, uint16_t size) {
	if (!it_enabled)
		return transfer(read, dev_address, subaddr, subaddr_size, data, size);
	if (!initialized)
		return I2C_INIT_ERR;
	if (in_flight)
		return I2C_XMIT_ERR;

	clear_error();
	i2c_master_transfer_t xfer{};
	xfer.flags = kI2C_TransferDefaultFlag;
	xfer.slaveAddress = dev_address >> 1;
	xfer.direction = read ? kI2C_Read : kI2C_Write;
	xfer.subaddress = subaddr;
	xfer.subaddressSize = subaddr_size;
	xfer.data = data;
	xfer.dataSize = size;

	// (Before starting: the interrupt can finish it before the call returns)
	in_flight = true;
	auto status = I2C_MasterTransferNonBlocking(base(instance), &handles[instance], &xfer);
	if (status != kStatus_Success) {
		in_flight = false;
		last_error = uint32_t(status);
		return I2C_XMIT_ERR;
	}
	return I2C_NO_ERR;
}

void I2CPeriph::transfer_done(uint32_t status) {
	if (status != uint32_t(kStatus_Success))
		last_error = status;
	in_flight = false;
}

void I2CPeriph::clear_bus(const I2CConfig &defs) {
	if (!defs.SCL_gpio.is_gpio() || !defs.SDA_gpio.is_gpio())
		return;

	// (Stays enabled: reset() restarts it)
	if (it_enabled) {
		InterruptControl::disable_irq(irqn(instance));
		abort_IT();
	}

	// Open drain, released (high) before they become outputs, so there's no glitch
	Pin scl{defs.SCL_gpio, PinMode::Input, PinPull::Up};
	Pin sda{defs.SDA_gpio, PinMode::Input, PinPull::Up};
	scl.high();
	sda.high();
	scl.init(PinMode::Output, PinPull::Up, PinSpeed::Low, PinOType::OpenDrain);
	bus_clear_half_clock_delay();

	for (unsigned i = 0; i < 9 && !sda.read_raw(); i++) {
		scl.low();
		bus_clear_half_clock_delay();
		scl.high();
		bus_clear_half_clock_delay();
	}

	// STOP: SDA rises while SCL is high
	scl.low();
	bus_clear_half_clock_delay();
	sda.init(PinMode::Output, PinPull::Up, PinSpeed::Low, PinOType::OpenDrain);
	sda.low();
	bus_clear_half_clock_delay();
	scl.high();
	bus_clear_half_clock_delay();
	sda.high();
	bus_clear_half_clock_delay();
}

I2CPeriph::Error I2CPeriph::transfer(
	bool read, uint16_t dev_address, uint32_t subaddr, uint32_t subaddr_size, uint8_t *data, uint16_t size) {
	if (!initialized)
		return I2C_INIT_ERR;
	if (in_flight)
		return I2C_XMIT_ERR;
	clear_error();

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
	if (!initialized || in_flight)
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
