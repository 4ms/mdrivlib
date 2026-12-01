#pragma once
#include "drivers/pin.hh"
#include <cstdint>

// SAI (TDM) configuration for the i.MX8MN, for drivers/sai_tdm_periph.hh and the codec drivers (drivers/codec.hh),
// in place of mdrivlib's STM32 drivers/sai_config_struct.hh.

namespace mdrivlib
{

struct SaiConfig {
	uint32_t sai_num = 5;		 // SAI instance (2, 3, 5, 6, 7)
	uint32_t sdma_num = 2;		 // SDMA instance (2 or 3 for the audio SAIs)
	uint32_t tx_dma_event = 9;	 // SDMA event numbers (reference manual, SDMA event mapping)
	uint32_t rx_dma_event = 8;	 //
	uint32_t tx_dma_channel = 1; // SDMA channels (1-31)
	uint32_t rx_dma_channel = 2; //
	uint32_t dma_priority = 6;	 // SDMA channel priority (1-7)
	uint32_t irq_priority1 = 0;	 // GIC priority of the SDMA interrupt (0 = highest)
	uint32_t tx_data_line = 0;	 // SAI data line for TX (0-3)
	uint32_t rx_data_line = 0;	 // SAI data line for RX (0-3)

	uint32_t samplerate = 48000;
	uint32_t num_tdm_ins = 6;  // RX slots used per frame (<= num_tdm_outs)
	uint32_t num_tdm_outs = 8; // TX slots per frame: the frame size (32-bit slots)
	uint32_t frames_per_dma_req = 2;

	void (*init_pins)() = nullptr; // pin mux for MCLK, BCLK, FS, TX data, RX data

	PinDef reset_pin{};		  // codec reset (active low)
	uint32_t bus_address = 0; // codec address pins (e.g. PCM3168 ADR1:ADR0)
};

} // namespace mdrivlib
