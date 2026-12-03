#include "drivers/flexspi_nor.hh"
#include "drivers/pin.hh"
#include "fsl_flexspi.h"
#include "fsl_iomuxc.h"

extern "C" uint32_t HAL_GetTick(void);

namespace mdrivlib
{

namespace
{

// LUT sequences (each one is 4 words: up to 8 instructions)
enum Seq : uint32_t {
	SeqRead = 0,
	SeqReadStatus,
	SeqWriteEnable,
	SeqErase4k,
	SeqProgram,
	SeqReadId,
	SeqErase64k,
	SeqErase32k,
	SeqResetEnable,
	SeqReset,
	NumSeqs
};

// SPI NOR opcodes (4-byte address variants)
constexpr uint8_t CmdReadQuadOut4B = 0x6C;
constexpr uint8_t CmdReadStatus = 0x05;
constexpr uint8_t CmdWriteEnable = 0x06;
constexpr uint8_t CmdErase4k4B = 0x21;
constexpr uint8_t CmdErase32k4B = 0x5C;
constexpr uint8_t CmdErase64k4B = 0xDC;
constexpr uint8_t CmdProgram4B = 0x12;
constexpr uint8_t CmdReadId = 0x9F;
constexpr uint8_t CmdResetEnable = 0x66;
constexpr uint8_t CmdReset = 0x99;

constexpr uint8_t StatusBusy = 1u << 0; // WIP

constexpr flexspi_port_t Port = kFLEXSPI_PortA1;

// Timeouts: the MT25Q's maximum times (4kB erase 400ms, 64kB 1s, page program 1.8ms), with margin
constexpr uint32_t Erase4kTimeoutMs = 1000;
constexpr uint32_t Erase64kTimeoutMs = 3000;
constexpr uint32_t ProgramTimeoutMs = 10;

// Largest IP transfer (IPCR1.IDATSZ is 16 bits)
constexpr uint32_t MaxReadChunk = 32 * 1024;

// CCM
constexpr uint32_t QspiRoot = 87;  // QSPI_CLK_ROOT
constexpr uint32_t QspiCcgr = 47;  // CCGR47: QSPI (FlexSPI)
constexpr uint32_t RootMuxSysPll1Div2 = 1;

#define LUT(cmd0, pad0, op0, cmd1, pad1, op1)                                                                          \
	FLEXSPI_LUT_SEQ(kFLEXSPI_Command_##cmd0, kFLEXSPI_##pad0, op0, kFLEXSPI_Command_##cmd1, kFLEXSPI_##pad1, op1)

void init_pins() {
	// As Linux sets them (imx8mn-evk.dts): drive strength 2 with hysteresis (0x82), and SCLK also pulled up (0x1C2)
	constexpr uint32_t PadSclk = 0x1C2;
	constexpr uint32_t PadData = 0x82;
	init_pad({IOMUXC_NAND_ALE_QSPI_A_SCLK}, PadSclk);
	init_pad({IOMUXC_NAND_CE0_B_QSPI_A_SS0_B}, PadData);
	init_pad({IOMUXC_NAND_DATA00_QSPI_A_DATA0}, PadData);
	init_pad({IOMUXC_NAND_DATA01_QSPI_A_DATA1}, PadData);
	init_pad({IOMUXC_NAND_DATA02_QSPI_A_DATA2}, PadData);
	init_pad({IOMUXC_NAND_DATA03_QSPI_A_DATA3}, PadData);
}

} // namespace

bool FlexSpiNor::init() {
	inited = false;

	// The serial clock: gate off while changing the root
	CCM->CCGR[QspiCcgr].CCGR_CLR = 0x3333;
	CCM->ROOT[QspiRoot].TARGET_ROOT = CCM_TARGET_ROOT_ENABLE_MASK | CCM_TARGET_ROOT_MUX(RootMuxSysPll1Div2) |
									  CCM_TARGET_ROOT_PRE_PODF(0) |
									  CCM_TARGET_ROOT_POST_PODF(conf.root_post_div - 1);
	CCM->CCGR[QspiCcgr].CCGR_SET = 0x3333;

	init_pins();

	flexspi_config_t config;
	FLEXSPI_GetDefaultConfig(&config);
	config.rxSampleClock = kFLEXSPI_ReadSampleClkLoopbackInternally;
	config.ahbConfig.enableAHBPrefetch = false;
	FLEXSPI_Init(FLEXSPI, &config);

	flexspi_device_config_t dev{};
	dev.flexspiRootClk = 400'000'000 / conf.root_post_div;
	dev.flashSize = conf.size_bytes / 1024;
	dev.CSIntervalUnit = kFLEXSPI_CsIntervalUnit1SckCycle;
	dev.CSInterval = 2;
	dev.CSHoldTime = 3;
	dev.CSSetupTime = 3;
	dev.dataValidTime = 0;
	dev.columnspace = 0;
	dev.enableWordAddress = false;
	dev.AWRSeqIndex = SeqProgram;
	dev.AWRSeqNumber = 1;
	dev.ARDSeqIndex = SeqRead;
	dev.ARDSeqNumber = 1;
	dev.AHBWriteWaitUnit = kFLEXSPI_AhbWriteWaitUnit2AhbCycle;
	dev.AHBWriteWaitInterval = 0;
	FLEXSPI_SetFlashConfig(FLEXSPI, &dev, Port);

	const uint32_t dummy = conf.read_dummy_cycles;
	// clang-format off
	const uint32_t lut[NumSeqs * 4] = {
		// SeqRead: quad output fast read
		LUT(SDR, 1PAD, CmdReadQuadOut4B, RADDR_SDR, 1PAD, 32), LUT(DUMMY_SDR, 4PAD, dummy, READ_SDR, 4PAD, 4), 0, 0,
		// SeqReadStatus
		LUT(SDR, 1PAD, CmdReadStatus, READ_SDR, 1PAD, 1), 0, 0, 0,
		// SeqWriteEnable
		LUT(SDR, 1PAD, CmdWriteEnable, STOP, 1PAD, 0), 0, 0, 0,
		// SeqErase4k
		LUT(SDR, 1PAD, CmdErase4k4B, RADDR_SDR, 1PAD, 32), 0, 0, 0,
		// SeqProgram
		LUT(SDR, 1PAD, CmdProgram4B, RADDR_SDR, 1PAD, 32), LUT(WRITE_SDR, 1PAD, 4, STOP, 1PAD, 0), 0, 0,
		// SeqReadId
		LUT(SDR, 1PAD, CmdReadId, READ_SDR, 1PAD, 3), 0, 0, 0,
		// SeqErase64k
		LUT(SDR, 1PAD, CmdErase64k4B, RADDR_SDR, 1PAD, 32), 0, 0, 0,
		// SeqErase32k
		LUT(SDR, 1PAD, CmdErase32k4B, RADDR_SDR, 1PAD, 32), 0, 0, 0,
		// SeqResetEnable, SeqReset
		LUT(SDR, 1PAD, CmdResetEnable, STOP, 1PAD, 0), 0, 0, 0,
		LUT(SDR, 1PAD, CmdReset, STOP, 1PAD, 0), 0, 0, 0,
	};
	// clang-format on
	FLEXSPI_UpdateLUT(FLEXSPI, 0, lut, NumSeqs * 4);
	FLEXSPI_SoftwareReset(FLEXSPI);

	inited = true;

	// The flash may be mid-operation, or in a mode a previous user (U-Boot, Linux) left it in: reset it
	// (MT25Q: tSHSL3, the reset recovery time, is 30us; but a reset during an erase can take up to tSE)
	if (!command(SeqResetEnable) || !command(SeqReset)) {
		inited = false;
		return false;
	}
	auto start = HAL_GetTick();
	while (HAL_GetTick() - start < 2) {
	}

	return wait_ready(Erase64kTimeoutMs);
}

bool FlexSpiNor::ensure_init() {
	return inited || init();
}

bool FlexSpiNor::command(uint32_t seq, uint32_t addr) {
	flexspi_transfer_t xfer{};
	xfer.deviceAddress = addr;
	xfer.port = Port;
	xfer.cmdType = kFLEXSPI_Command;
	xfer.SeqNumber = 1;
	xfer.seqIndex = seq;
	return FLEXSPI_TransferBlocking(FLEXSPI, &xfer) == kStatus_Success;
}

bool FlexSpiNor::read_status(uint8_t &status) {
	uint32_t data = 0;
	flexspi_transfer_t xfer{};
	xfer.port = Port;
	xfer.cmdType = kFLEXSPI_Read;
	xfer.SeqNumber = 1;
	xfer.seqIndex = SeqReadStatus;
	xfer.data = &data;
	xfer.dataSize = 1;
	if (FLEXSPI_TransferBlocking(FLEXSPI, &xfer) != kStatus_Success)
		return false;
	status = data & 0xFF;
	return true;
}

bool FlexSpiNor::wait_ready(uint32_t timeout_ms) {
	auto start = HAL_GetTick();
	while (true) {
		uint8_t status = 0;
		if (!read_status(status))
			return false;
		if (!(status & StatusBusy))
			return true;
		if (HAL_GetTick() - start > timeout_ms)
			return false;
	}
}

bool FlexSpiNor::is_ready() {
	if (!ensure_init())
		return false;
	uint8_t status = 0;
	return read_status(status) && !(status & StatusBusy);
}

bool FlexSpiNor::write_enable() {
	return command(SeqWriteEnable);
}

uint32_t FlexSpiNor::read_id() {
	if (!ensure_init())
		return 0;
	uint32_t id = 0;
	flexspi_transfer_t xfer{};
	xfer.port = Port;
	xfer.cmdType = kFLEXSPI_Read;
	xfer.SeqNumber = 1;
	xfer.seqIndex = SeqReadId;
	xfer.data = &id;
	xfer.dataSize = 3;
	if (FLEXSPI_TransferBlocking(FLEXSPI, &xfer) != kStatus_Success)
		return 0;
	return id & 0xFFFFFF;
}

bool FlexSpiNor::read(uint8_t *dst, uint32_t addr, uint32_t size) {
	if (addr + size > conf.size_bytes || !ensure_init())
		return false;

	while (size) {
		auto chunk = size < MaxReadChunk ? size : MaxReadChunk;
		flexspi_transfer_t xfer{};
		xfer.deviceAddress = addr;
		xfer.port = Port;
		xfer.cmdType = kFLEXSPI_Read;
		xfer.SeqNumber = 1;
		xfer.seqIndex = SeqRead;
		xfer.data = reinterpret_cast<uint32_t *>(dst);
		xfer.dataSize = chunk;
		if (FLEXSPI_TransferBlocking(FLEXSPI, &xfer) != kStatus_Success)
			return false;
		dst += chunk;
		addr += chunk;
		size -= chunk;
	}
	return true;
}

bool FlexSpiNor::program_page(const uint8_t *src, uint32_t addr, uint32_t size) {
	if (!write_enable())
		return false;
	flexspi_transfer_t xfer{};
	xfer.deviceAddress = addr;
	xfer.port = Port;
	xfer.cmdType = kFLEXSPI_Write;
	xfer.SeqNumber = 1;
	xfer.seqIndex = SeqProgram;
	xfer.data = reinterpret_cast<uint32_t *>(const_cast<uint8_t *>(src));
	xfer.dataSize = size;
	if (FLEXSPI_TransferBlocking(FLEXSPI, &xfer) != kStatus_Success)
		return false;
	return wait_ready(ProgramTimeoutMs);
}

bool FlexSpiNor::write(const uint8_t *src, uint32_t addr, uint32_t size) {
	if (addr + size > conf.size_bytes || !ensure_init())
		return false;

	while (size) {
		// Up to the end of the page: a program wraps around within its page
		auto chunk = PAGE - (addr % PAGE);
		if (chunk > size)
			chunk = size;
		if (!program_page(src, addr, chunk))
			return false;
		src += chunk;
		addr += chunk;
		size -= chunk;
	}
	return true;
}

bool FlexSpiNor::erase_one(uint32_t seq, uint32_t addr, uint32_t timeout_ms) {
	return write_enable() && command(seq, addr) && wait_ready(timeout_ms);
}

bool FlexSpiNor::erase(uint32_t size, uint32_t addr) {
	if ((addr % SECTOR) || (size % SECTOR) || addr + size > conf.size_bytes || !ensure_init())
		return false;

	while (size) {
		bool ok;
		uint32_t erased;
		if ((addr % BLOCK_64K) == 0 && size >= BLOCK_64K) {
			ok = erase_one(SeqErase64k, addr, Erase64kTimeoutMs);
			erased = BLOCK_64K;
		} else if ((addr % BLOCK_32K) == 0 && size >= BLOCK_32K) {
			ok = erase_one(SeqErase32k, addr, Erase64kTimeoutMs);
			erased = BLOCK_32K;
		} else {
			ok = erase_one(SeqErase4k, addr, Erase4kTimeoutMs);
			erased = SECTOR;
		}
		if (!ok)
			return false;
		addr += erased;
		size -= erased;
	}
	return true;
}

} // namespace mdrivlib
