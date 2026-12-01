// Todo: include the specific CMSIS file, e.g. stm32h745xx.h. This avoids needing to include stm32xx_hal.h (and
// hal_conf.h, which includes all _hal.h and _ll.h). If a file needs to include hal, it can do so specificly
#ifndef STM32XX_H_INCLUDE_ONCE
#define STM32XX_H_INCLUDE_ONCE

#if defined(STM32F7)
#include "stm32f7xx.h"

#elif defined(STM32H7)
#include "stm32h7xx.h"

#elif defined(STM32F4)
#include "stm32f4xx.h"

#elif defined(STM32F0)
#include "stm32f0xx.h"

#elif defined(STM32G4)
#include "stm32g4xx_hal.h"

#elif defined(STM32MP13)
#include "stm32mp13xx.h"

#elif defined(STM32MP1)

#if defined(CORE_CM4)
#include "stm32mp1xx.h"
#elif defined(CORE_CA7)
#include "stm32mp1xx.h"
#else
#error "STM32MP1 is #defined, but not CORE_CM4 or CORE_CA7"
#endif

#elif defined(STM32MP2)

#if defined(CORE_CM33) || defined(CORE_CA35)
#include "stm32mp2xx.h"
// stm32mp2xx.h only pulls in the per-module HAL headers (via the hal_conf);
// HAL_Delay & co. are declared in the top-level HAL header:
#if defined(USE_HAL_DRIVER)
#include "stm32mp2xx_hal.h"
#endif
#elif defined(CORE_CM0)
#include "stm32mp2xx.h"
#else
#error "STM32MP2 is #defined, but not CORE_CM33 or CORE_CA35 or CORE_CM0"
#endif

#elif defined(IMX8MN)
// NXP i.MX8M Nano: the MCUXpresso device header for the core (needs CPU_MIMX8MN6xxxxx_ca53 or
// CPU_MIMX8MN6xxxxx, see fsl_device_registers.h). The fallbacks below fill in the STM32 names.
#include "fsl_device_registers.h"
#include <stdint.h>
// The HAL's timebase, which the targets provide (target/imx8mn_ca53/drivers/hal_cnt.cc, imx8mn_cm7/drivers/hal_tick.cc)
#ifdef __cplusplus
extern "C" {
#endif
uint32_t HAL_GetTick(void);
void HAL_Delay(uint32_t ms);
#ifdef __cplusplus
}
#endif

#elif defined(TESTPROJECT)
#include "stubs/stm32/cmsis_periphs.hh"
#else
#error                                                                                                                 \
	"Please #define STM32F0, STM32F4, STM32F7, STM32G4, STM32H7, STM32MP13 or STM32MP1 in a header or Makefile. Other targets are not yet supported."
#endif

// Peripheral names not defined in CMSIS header will be set to nullptr or 0

#ifndef ADC1
#define ADC1 nullptr
#endif
#ifndef ADC2
#define ADC2 nullptr
#endif
#ifndef ADC3
#define ADC3 nullptr
#endif

#ifndef ADC123_COMMON
#define ADC123_COMMON nullptr
#define ADC123_COMMON_BASE 0
#endif
#ifndef ADC12_COMMON
#define ADC12_COMMON nullptr
#define ADC12_COMMON_BASE 0
#endif
#ifndef ADC1_COMMON
#define ADC1_COMMON nullptr
#define ADC1_COMMON_BASE 0
#endif
#ifndef ADC2_COMMON
#define ADC2_COMMON nullptr
#define ADC2_COMMON_BASE 0
#endif
#ifndef ADC3_COMMON
#define ADC3_COMMON nullptr
#define ADC3_COMMON_BASE 0
#endif

#if !defined(ADC_DATAALIGN_LEFT)
enum { ADC_DATAALIGN_LEFT, ADC_DATAALIGN_RIGHT };
#endif

#ifndef DMA1
#define DMA1 nullptr
#endif
#ifndef DMA2
#define DMA2 nullptr
#endif

#ifndef I2C1
#define I2C1 nullptr
#endif
#ifndef I2C2
#define I2C2 nullptr
#define I2C2_EV_IRQn (IRQn_Type)0
#define I2C2_ER_IRQn (IRQn_Type)0
#endif
#ifndef I2C3
#define I2C3 nullptr
#define I2C3_EV_IRQn (IRQn_Type)0
#define I2C3_ER_IRQn (IRQn_Type)0
#endif
#ifndef I2C4
#define I2C4 nullptr
#define I2C4_EV_IRQn (IRQn_Type)0
#define I2C4_ER_IRQn (IRQn_Type)0
#endif
#ifndef I2C5
#define I2C5 nullptr
#define I2C5_EV_IRQn (IRQn_Type)0
#define I2C5_ER_IRQn (IRQn_Type)0
#endif
#ifndef I2C6
#define I2C6 nullptr
#define I2C6_EV_IRQn (IRQn_Type)0
#define I2C6_ER_IRQn (IRQn_Type)0
#endif

#if !defined(SAI) && !defined(SAI1) && defined(__cplusplus)
using SAI_TypeDef = void;
#endif

#ifndef SAI1
#define SAI1 nullptr
#endif
#ifndef SAI2
#define SAI2 nullptr
#endif
#ifndef SAI3
#define SAI3 nullptr
#endif
#ifndef SAI4
#define SAI4 nullptr
#endif

#ifndef TIM1
#define TIM1 nullptr
#endif
#ifndef TIM2
#define TIM2 nullptr
#endif
#ifndef TIM3
#define TIM3 nullptr
#endif
#ifndef TIM4
#define TIM4 nullptr
#endif
#ifndef TIM5
#define TIM5 nullptr
#endif
#ifndef TIM6
#define TIM6 nullptr
#endif
#ifndef TIM7
#define TIM7 nullptr
#endif
#ifndef TIM8
#define TIM8 nullptr
#endif
#ifndef TIM9
#define TIM9 nullptr
#endif
#ifndef TIM10
#define TIM10 nullptr
#endif
#ifndef TIM11
#define TIM11 nullptr
#endif
#ifndef TIM12
#define TIM12 nullptr
#endif
#ifndef TIM13
#define TIM13 nullptr
#endif
#ifndef TIM14
#define TIM14 nullptr
#endif
#ifndef TIM15
#define TIM15 nullptr
#endif
#ifndef TIM16
#define TIM16 nullptr
#endif
#ifndef TIM17
#define TIM17 nullptr
#endif

#ifndef SPI1
#define SPI1 nullptr
#endif
#ifndef SPI2
#define SPI2 nullptr
#endif
#ifndef SPI3
#define SPI3 nullptr
#endif
#ifndef SPI4
#define SPI4 nullptr
#endif
#ifndef SPI5
#define SPI5 nullptr
#endif
#ifndef SPI6
#define SPI6 nullptr
#endif

#ifndef BDMA
#undef HAS_BDMA
#define BDMA 0
#else
#define HAS_BDMA
#endif

#ifndef LL_GPIO_SPEED_FREQ_VERY_HIGH
#define LL_GPIO_SPEED_FREQ_VERY_HIGH LL_GPIO_SPEED_FREQ_HIGH
#endif

#ifndef SAI_SYNCHRONOUS_EXT_SAI3
#define SAI_SYNCHRONOUS_EXT_SAI3 (SAI_SYNCHRONOUS_EXT_SAI2 + 1)
#endif

#ifndef SAI_SYNCHRONOUS_EXT_SAI4
#define SAI_SYNCHRONOUS_EXT_SAI4 (SAI_SYNCHRONOUS_EXT_SAI3 + 1)
#endif

#ifdef STM32MP13
#if defined(__cplusplus)
using QSPI_HandleTypeDef = XSPI_HandleTypeDef;
using QSPI_CommandTypeDef = XSPI_RegularCmdTypeDef;
#endif

#define GPIOJ_BASE 0
#define GPIOK_BASE 0

#endif

#endif //#ifndef STM32XX_H_INCLUDE_ONCE
