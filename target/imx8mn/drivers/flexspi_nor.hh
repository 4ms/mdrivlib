#pragma once
#include <cstdint>

namespace mdrivlib
{

// i.MX8MN FlexSPI with a SPI NOR flash on port A1 (the QSPI_A pins, on the NAND pads), from the M7.
//
// Commands with 4-byte addresses, using the flash's 4-byte opcodes (so whether it's in 3- or 4-byte address mode
// doesn't matter): reads are 1-1-4 (quad output fast read, as Linux reads the EVK's flash), programs and erases are
// 1-1-1. All are IP commands (the CPU moves the data through the FIFOs): no AHB (memory-mapped) reads, so nothing
// to keep coherent after a program or erase.
//
// The opcodes are Micron MT25Q's (the 8MNANOLPD4-EVK has an MT25QU256, 32MB, 1.8V). Most 4-byte-capable SPI NOR
// flashes share them.
//
// The clock is the QSPI clock root (CCM root 87) from SYS_PLL1/2 (400MHz) / root_post_div: the serial clock (SDR).
// Read data is sampled on the internal loopback, which limits the clock to around 100MHz (Linux runs it at 66MHz).
struct FlexSpiNorConfig {
	uint32_t size_bytes = 32 * 1024 * 1024;
	uint32_t root_post_div = 6;	  // 400MHz / 6 = 66MHz
	uint32_t read_dummy_cycles = 8; // quad output fast read (MT25Q's default)
};

class FlexSpiNor {
public:
	static constexpr uint32_t SECTOR = 4096;
	static constexpr uint32_t BLOCK_32K = 32 * 1024;
	static constexpr uint32_t BLOCK_64K = 64 * 1024;
	static constexpr uint32_t PAGE = 256;

	FlexSpiNor(FlexSpiNorConfig const &conf)
		: conf{conf} {
	}

	// Clocks, pins, the controller, and a software reset of the flash. Done by the first call that needs it.
	bool init();

	// JEDEC ID: manufacturer | memory type << 8 | capacity << 16 (MT25QU256: 0x19BB20)
	uint32_t read_id();

	bool read(uint8_t *dst, uint32_t addr, uint32_t size);

	// Programs (NOR: only clears bits), in pages. The area must have been erased.
	bool write(const uint8_t *src, uint32_t addr, uint32_t size);

	// Erases [addr, addr + size): both multiples of SECTOR. Uses 64kB erases where aligned.
	bool erase(uint32_t size, uint32_t addr);

	// Not busy programming or erasing
	bool is_ready();

	uint32_t size_bytes() const {
		return conf.size_bytes;
	}

private:
	FlexSpiNorConfig const conf;
	bool inited = false;

	bool ensure_init();
	bool command(uint32_t seq, uint32_t addr = 0);
	bool read_status(uint8_t &status);
	bool wait_ready(uint32_t timeout_ms);
	bool write_enable();
	bool program_page(const uint8_t *src, uint32_t addr, uint32_t size);
	bool erase_one(uint32_t seq, uint32_t addr, uint32_t timeout_ms);
};

} // namespace mdrivlib
