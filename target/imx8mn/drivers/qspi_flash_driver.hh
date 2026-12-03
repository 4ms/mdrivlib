#pragma once
// #include "console/pr_dbg.hh"
#include "drivers/flexspi_nor.hh"
#include <cstdint>

// prox version of mdrivlib's drivers/qspi_flash_driver.hh (MP1's QUADSPI NOR flash driver): the same API, on the
// i.MX8MN's FlexSPI (mdrivlib's target/imx8mn/drivers/flexspi_nor.hh). The M7 runs it: only the M7 may use it.
namespace mdrivlib
{

struct QSpiFlash {
	enum ErrorCode { None, Busy, Timeout, Unknown };
	enum UseInterruptFlags { EXECUTE_BACKGROUND, EXECUTE_FOREGROUND };

	static constexpr uint32_t SECTOR = FlexSpiNor::SECTOR;
	static constexpr uint32_t BLOCK_32K = FlexSpiNor::BLOCK_32K;
	static constexpr uint32_t BLOCK_64K = FlexSpiNor::BLOCK_64K;

	QSpiFlash(FlexSpiNorConfig const &conf)
		: nor{conf} {
	}

	bool check_chip_id(uint32_t chip_id, uint32_t chip_id_mask) {
		auto id = nor.read_id();
		if ((id & chip_id_mask) == (chip_id & chip_id_mask))
			return true;
		// pr_err("NOR flash: ID 0x%06x, expected 0x%06x\n", unsigned(id), unsigned(chip_id));
		return false;
	}

	bool read(uint8_t *data, uint32_t addr, uint32_t size, UseInterruptFlags = EXECUTE_FOREGROUND) {
		return nor.read(data, addr, size);
	}

	bool write(const uint8_t *data, uint32_t addr, uint32_t size) {
		return nor.write(data, addr, size);
	}

	bool write_page(const uint8_t *data, uint32_t addr, uint32_t size, UseInterruptFlags = EXECUTE_FOREGROUND) {
		return nor.write(data, addr, size);
	}

	bool erase(uint32_t size, uint32_t addr) {
		return nor.erase(size, addr);
	}

	bool is_ready() {
		return nor.is_ready();
	}

	uint32_t get_chip_size_bytes() const {
		return nor.size_bytes();
	}

private:
	FlexSpiNor nor;
};

} // namespace mdrivlib
