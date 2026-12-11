#pragma once
#include "drivers/rcc.hh"
#include "drivers/stm32xx.h"

namespace mdrivlib
{

template<typename ConfT>
struct SDMMCTarget {
	static void setup_hal_handle(SD_HandleTypeDef &hsd) {
		RCC->SDMMC12CKSELR = RCC_SDMMC12CLKSOURCE_HSI; //3 = HSI = 64MHz

		// From RefManual: SDMMC_CK frequency = sdmmc_ker_ck / [2 * CLKDIV]
		// And CLKDIV = 0 means no dividing
		uint32_t source_clock = 64'000'000;
		uint32_t clock_div = (ConfT::speed_hz == source_clock) ? 0 : source_clock / (2 * ConfT::speed_hz);
		if (clock_div > 0x3FF)
			clock_div = 0x3FF;

		hsd.Init.ClockEdge = SDMMC_CLOCK_EDGE_RISING;
		hsd.Init.ClockPowerSave = SDMMC_CLOCK_POWER_SAVE_DISABLE;
		hsd.Init.BusWide = ConfT::width ? SDMMC_BUS_WIDE_4B : SDMMC_BUS_WIDE_1B;
		hsd.Init.HardwareFlowControl = SDMMC_HARDWARE_FLOW_CONTROL_ENABLE;
		hsd.Init.ClockDiv = clock_div;
		//MP1: source clk = 64M, base_clock = 32M, clock_div=2 => 16MHz, clock_div=1 => 32MHz
	}

	static bool read(SD_HandleTypeDef *hsd, uint8_t *data, uint32_t block_num, uint32_t numblocks) {
		if (!disable_idma(hsd))
			return false;
		if (HAL_SD_ReadBlocks(hsd, data, block_num, numblocks, 1000) != HAL_OK)
			return false;
		return true;
	}

	static bool write(SD_HandleTypeDef *hsd, uint8_t *data, uint32_t block_num, uint32_t numblocks) {
		if (!disable_idma(hsd))
			return false;
		if (HAL_SD_WriteBlocks(hsd, data, block_num, numblocks, 1000) != HAL_OK)
			return false;
		return true;
	}

	// Disables the IDMA if no data transfer is active (IDMACTRL can't be written while the DPSM is
	// active). Returns true if the IDMA is disabled. Needed before HAL_SD_ReadBlocks/WriteBlocks(),
	// which don't touch IDMACTRL and would transfer the last DMA buffer if the IDMA was left enabled.
	static bool disable_idma(SD_HandleTypeDef *hsd) {
		auto sdmmc = hsd->Instance;
		if ((sdmmc->IDMACTRL & SDMMC_IDMA_IDMAEN) && !(sdmmc->STA & SDMMC_STA_DPSMACT))
			sdmmc->IDMACTRL = SDMMC_DISABLE_IDMA;
		return (sdmmc->IDMACTRL & SDMMC_IDMA_IDMAEN) == 0;
	}

	static bool write_dma(SD_HandleTypeDef *hsd, uint8_t *data, uint32_t block_num, uint32_t numblocks) {
		return HAL_SD_WriteBlocks_DMA(hsd, data, block_num, numblocks) == HAL_OK;
	}

	enum class DmaPoll { Busy, Done, Error };

	// Checks a transfer started by write_dma() and finishes it once all data is sent. Returns Busy until
	// then, and Error on any data error flag. HAL_SD_IRQHandler() isn't used: called from polling instead
	// of from the interrupt, it can take its TXFIFOHE branch while an error flag is set and report success.
	static DmaPoll poll_dma(SD_HandleTypeDef *hsd) {
		auto sdmmc = hsd->Instance;
		const uint32_t sta = sdmmc->STA;

		if (sta & (SDMMC_FLAG_DCRCFAIL | SDMMC_FLAG_DTIMEOUT | SDMMC_FLAG_TXUNDERR | SDMMC_FLAG_IDMATE)) {
			if (sta & SDMMC_FLAG_DCRCFAIL)
				hsd->ErrorCode |= HAL_SD_ERROR_DATA_CRC_FAIL;
			if (sta & SDMMC_FLAG_DTIMEOUT)
				hsd->ErrorCode |= HAL_SD_ERROR_DATA_TIMEOUT;
			if (sta & SDMMC_FLAG_TXUNDERR)
				hsd->ErrorCode |= HAL_SD_ERROR_TX_UNDERRUN;
			if (sta & SDMMC_FLAG_IDMATE)
				hsd->ErrorCode |= HAL_SD_ERROR_DMA;
			return DmaPoll::Error;
		}

		if (!(sta & SDMMC_FLAG_DATAEND))
			return DmaPoll::Busy;

		// Same as HAL_SD_IRQHandler() for a finished DMA write
		__HAL_SD_DISABLE_IT(hsd,
							SDMMC_IT_DATAEND | SDMMC_IT_DCRCFAIL | SDMMC_IT_DTIMEOUT | SDMMC_IT_TXUNDERR |
								SDMMC_IT_RXOVERR | SDMMC_IT_IDMABTC);
		__SDMMC_CMDTRANS_DISABLE(sdmmc);
		sdmmc->DLEN = 0;
		sdmmc->DCTRL = 0;
		sdmmc->IDMACTRL = SDMMC_DISABLE_IDMA;
		__HAL_SD_CLEAR_FLAG(hsd, SDMMC_STATIC_DATA_FLAGS);

		if (hsd->Context & SD_CONTEXT_WRITE_MULTIPLE_BLOCK)
			hsd->ErrorCode |= SDMMC_CmdStopTransfer(sdmmc);

		hsd->State = HAL_SD_STATE_READY;
		hsd->Context = SD_CONTEXT_NONE;

		if (hsd->ErrorCode != HAL_SD_ERROR_NONE || !disable_idma(hsd))
			return DmaPoll::Error;
		return DmaPoll::Done;
	}

	// Stops a transfer started by write_dma(): ends the data transfer with CMD12, waits for the DPSM to stop
	// and disables the IDMA. Returns false if the IDMA is still enabled. HAL_SD_Abort() isn't used because it
	// writes IDMACTRL while the DPSM may be active, so the write is ignored. If the DPSM already stopped,
	// CMD12 is sent only if CMD13 says the card is still receiving, because in the transfer state the card
	// flags CMD12 as an illegal command.
	static bool abort_dma(SD_HandleTypeDef *hsd) {
		auto sdmmc = hsd->Instance;

		__HAL_SD_DISABLE_IT(hsd,
							SDMMC_IT_DATAEND | SDMMC_IT_DCRCFAIL | SDMMC_IT_DTIMEOUT | SDMMC_IT_TXUNDERR |
								SDMMC_IT_RXOVERR | SDMMC_IT_IDMABTC);

		if (sdmmc->STA & SDMMC_STA_DPSMACT) {
			(void)SDMMC_CmdStopTransfer(sdmmc);
		} else {
			// CMDTRANS is still set if the transfer failed to start
			__SDMMC_CMDTRANS_DISABLE(sdmmc);
			auto cardstate = HAL_SD_GetCardState(hsd);
			if (cardstate == HAL_SD_CARD_RECEIVING || cardstate == HAL_SD_CARD_SENDING)
				(void)SDMMC_CmdStopTransfer(sdmmc);
		}

		uint32_t tm = HAL_GetTick();
		while ((sdmmc->STA & SDMMC_STA_DPSMACT) && (HAL_GetTick() - tm) < 100)
			;

		__SDMMC_CMDTRANS_DISABLE(sdmmc);
		sdmmc->DCTRL |= SDMMC_DCTRL_FIFORST;
		bool stopped = disable_idma(hsd);

		__HAL_SD_CLEAR_FLAG(hsd, SDMMC_STATIC_FLAGS);
		hsd->State = HAL_SD_STATE_READY;
		hsd->Context = SD_CONTEXT_NONE;
		return stopped;
	}

	static void reset_peripheral() {
		RCC_Reset::SDMMC1_::set();
		HAL_Delay(1);
		RCC_Reset::SDMMC1_::clear();
	}

	static void config_widebus(SD_HandleTypeDef *) {
		//Do nothing, HAL_SD_Init() calls HAL_SD_ConfigWideBusOperation
	}
};

} // namespace mdrivlib
