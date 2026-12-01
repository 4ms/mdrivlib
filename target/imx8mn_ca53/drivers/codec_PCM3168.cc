#include "drivers/codec_PCM3168.hh"
#include "drivers/codec_PCM3168_registers.hh"
#include "util/bitfield.hh"

extern "C" void mdelay(unsigned int ms);

namespace mdrivlib
{

using namespace CodecPCM3168Register;

namespace
{
struct RegisterData {
	uint8_t reg_num;
	uint8_t value;
};

// Same as the STM32 version (drivers/codec_PCM3168.cc)
const RegisterData default_codec_init[] = {
	{ResetControl::Address, bitfield(ResetControl::NoReset, ResetControl::NoResync, ResetControl::Single)},
	{DacControl1::Address, bitfield(DacControl1::I2S_TDM_24bit, DacControl1::SlaveMode)},
	{DacControl2::Address, bitfield(DacControl2::DacAllEnable)},
	{DacSoftMute::Address, bitfield(DacSoftMute::NoDacMuted)},
	{DacAllAtten::Address, bitfield(DacAtten::ZeroDB)},
	{AdcSamplingMode::Address, bitfield(AdcSamplingMode::Single)},
	{AdcControl1::Address, bitfield(AdcControl1::SlaveMode, AdcControl1::I2S_TDM_24bit)},
	{AdcControl2::Address, bitfield(AdcControl2::AdcAllHPFDisabled)},
	{AdcSoftMute::Address, bitfield(AdcSoftMute::NoAdcMuted)},
	{AdcAllAtten::Address, bitfield(AdcAtten::ZeroDB)},
	{AdcInputType::Address, bitfield(AdcInputType::AllAdcDifferential)},
};
} // namespace

CodecPCM3168::CodecPCM3168(I2CPeriph &i2c, const SaiConfig &saidef)
	: CodecBase{saidef}
	, i2c_{i2c}
	, reset_pin_{saidef.reset_pin, PinMode::Output}
	, I2C_address{static_cast<uint8_t>(I2C_BASE_ADDR + ((saidef.bus_address & 0b11) << 1))} {
	reset_pin_.low();
}

CodecPCM3168::Error CodecPCM3168::init() {
	if (sai_.init() != SaiTdmPeriph::SAI_NO_ERR)
		return I2S_INIT_ERR;

	// The codec comes out of reset with its system clock (MCLK) running
	sai_.start_mclk();
	mdelay(10);
	reset_pin_.high();
	mdelay(20);

	// At the configured address, or else any of the four a PCM3168 can have (ADR1:ADR0)
	present = i2c_.probe(I2C_address);
	for (uint8_t adr = 0; adr < 4 && !present; adr++) {
		uint8_t addr = I2C_BASE_ADDR + (adr << 1);
		if (i2c_.probe(addr)) {
			I2C_address = addr;
			present = true;
		}
	}
	configured = false;
	return present ? CODEC_NO_ERR : CODEC_I2C_ERR;
}

void CodecPCM3168::start() {
	sai_.start();
	if (present && !configured) {
		mdelay(10);
		write_all_registers();
		configured = true;
	}
}

void CodecPCM3168::stop() {
	sai_.stop();
}

void CodecPCM3168::pause_irq() {
	sai_.pause();
}

void CodecPCM3168::resume_irq() {
	sai_.resume();
}

CodecPCM3168::Error CodecPCM3168::write_all_registers() {
	// Mode control register reset and resync, now that the clocks run
	write_register(ResetControl::Address, bitfield(ResetControl::Reset, ResetControl::Resync, ResetControl::Single));
	mdelay(10);

	for (auto packet : default_codec_init) {
		if (auto err = write_register(packet.reg_num, packet.value); err != CODEC_NO_ERR)
			return err;
	}
	return CODEC_NO_ERR;
}

CodecPCM3168::Error CodecPCM3168::write_register(uint8_t reg_address, uint8_t reg_value) {
	auto err = i2c_.mem_write(I2C_address, reg_address, I2C_MEMADD_SIZE_8BIT, &reg_value, 1);
	return (err == I2CPeriph::I2C_NO_ERR) ? CODEC_NO_ERR : CODEC_I2C_ERR;
}

} // namespace mdrivlib
