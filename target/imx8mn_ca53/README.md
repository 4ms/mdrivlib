# i.MX8M Nano Cortex-A53 target

Support for the NXP i.MX8M Nano (MIMX8MN6) quad Cortex-A53 cluster. Work in progress (MetaModule Pro
port exploration).

Build with `-DIMX8MN -DCORE_CA53 -DCPU_MIMX8MN6DVTJZ_ca53`, and put `mdrivlib`,
`mdrivlib/target/imx8mn_ca53`, the MCUXpresso device headers (`MIMX8MN6_ca53.h`, `fsl_device_registers.h`)
and the CMSIS AArch64 core headers (`core_ca53.h`, `gic_v3.h`) on the include path.
Compile with `-mcpu=cortex-a53`. The Cortex-A53 errata 835769 and 843419 need
`-mfix-cortex-a53-835769` and `-mfix-cortex-a53-843419` (on by default in the Arm GNU aarch64-none-elf
toolchain; check yours with `gcc -Q --help=target | grep fix-cortex`).

## Execution model

The app runs at **non-secure EL1**, under NXP's TF-A (BL31):

- Boot: ROM -> U-Boot SPL (DDR training) -> BL31 -> the app as BL33, entered at EL2 with the MMU off.
  `boot/startup_ca53.s` calls `boot/el2.S` to set up EL2 (GICv3 system registers, timer access,
  VMPIDR, no traps), then erets to EL1.
- Development: a debugger can halt U-Boot (EL2, MMU and caches on) and load the app. The startup code
  cleans the caches and turns EL2's MMU off before using memory.
- Other cores: PSCI `CPU_ON` (`drivers/secondary_core_control.hh`). BL31 enters them at EL2, and
  `boot/aux_core_startup.s` takes them to EL1 and calls `aux_main(context_id)`. Cores 1-3 each have
  their own stack (`_cpu1_stack_end`, `_cpu2_stack_end`, `_cpu3_stack_end`).

Unlike `stm32mp2_ca35` (EL3, secure), there is no EL3 path.

## Differences from stm32mp2_ca35

- **GICv3** (GIC-500) instead of GICv2 (GIC-400): CPU interface through system registers
  (`ICC_IAR1_EL1`/`ICC_EOIR1_EL1` in `boot/vectors.S`), per-core redistributors, SPIs routed by
  affinity (`IROUTER`), SGIs through `ICC_SGI1R_EL1`. Uses CMSIS `gic_v3.h`. Its SGI/PPI pending and
  config functions use the distributor even with affinity routing on, so `drivers/interrupt_control.hh`
  writes those to the redistributor itself.
- **Priorities**: non-secure software sees 4 priority bits. `set_irq_priority(pri1, pri2)` takes
  pri1 = 0-7 and pri2 = 0-1.
- **Core number** is MPIDR.Aff0 (`get_core_id()`); on the MP25 it's Aff3.
- **IRQ numbers** are GIC INTIDs, as in the NXP header (e.g. `UART2_IRQn` = 59). 160 in total.
- **Timer**: CNTFRQ is 8 MHz (set by TF-A).

## Files

Copied unchanged from `stm32mp2_ca35` (generic AArch64): `boot/macros_el.S`, `boot/page_table.hh`,
`boot/esr_decode.cc`, `drivers/cache.hh`, `drivers/smc.hh`.
`drivers/system_reg.hh` is a copy except for `get_core_id()`. `drivers/cycle_counter.cc` uses the PMU cycle
counter (CPU clock cycles).

`templates/` has an MMU setup and linker script for the 8MNANOLPD4-EVK to copy into a project. The linker
script's `.noncachable` section is mapped non-cacheable by the MMU setup, for DMA descriptor tables.

## Peripheral drivers

Built on the NXP MCUXpresso drivers in MetaModule's `lib/mcux-drivers` (put the ones used on the include
path and compile their `.c` files).

- `drivers/pca9450.hh`: PCA9450 PMIC (ii2c).
- `drivers/arm_pll.hh`: ARM PLL (A53 clock).
Shared with the Cortex-M7 (`target/imx8mn_cm7`), in `target/imx8mn` (put it on the include path after this
target): `drivers/sdcard.hh`, `drivers/pin.hh`, `drivers/i2c.hh`, and the inter-core drivers (below).

- `drivers/sdcard.hh` (`target/imx8mn`): SD card on a uSDHC (usdhc), same interface as `drivers/sdcard.hh` (STM32), so
  MetaModule's `SDCardOps`/FatFS use it unchanged. Configured with `drivers/sdcard_conf.hh` (instance,
  card detect and power GPIOs, pin setup). 3.3V signalling, 4-bit, high speed (50 MHz) if the card has
  it. Polled; data by ADMA2 straight to/from the caller's buffer if it's cache-line aligned, else through a
  bounce buffer. The ADMA2 table is in `.noncachable`. On the 8MNANOLPD4-EVK (uSDHC2) with a 16GB SDHC
  card: 22.9 MB/s reading and 21.7 MB/s writing in 1MB transfers, 10.8 MB/s reading in 4kB ones. On the M7,
  buffers in its TCMs always go through the bounce buffer (other masters can't reach the TCMs while it runs).
- `drivers/sai_tdm_periph.hh`: `SaiTdmPeriph`, the STM32 SAI driver's API (two-block DMA buffers given by the app,
  "complete" and "half complete" callbacks, 24-bit samples right-justified) on the same SAI and SDMA setup as
  `sai_tdm.hh`, for `drivers/codec.hh`'s `CodecBase`. 24, 32, 48 and 96 kHz. `drivers/sai_config_struct.hh` is its
  `SaiConfig`.
- `drivers/codec_PCM3168.hh`: the PCM3168, with `drivers/codec_PCM3168.hh`'s (STM32) API. `init()` starts MCLK
  and releases the codec's reset, and looks for it at all four addresses; the first `start()` writes its registers
  once the SAI's clocks run.
- `drivers/pin.hh` (`target/imx8mn`): GPIO pins, given by GPIO bank/bit and NXP's `fsl_iomuxc.h` pad macro.
- `drivers/i2c.hh` (`target/imx8mn`): `I2CPeriph` on fsl_i2c (polled), with the STM32 API (8-bit addresses).
- `drivers/hsem.hh`, `drivers/ipcc.hh`, `drivers/mu.hh`, `drivers/intercore_hw.hh` (`target/imx8mn`): the
  STM32MP's HSEM (`HWSemaphore`, on the SEMA4) and IPCC half-duplex channels between the A53s and the M7, with the
  STM32 API, plus the Messaging Unit. They share a block of uncached memory at the linker symbol `_INTERCORE_HW`.
- `drivers/copro_control.hh`: also loads an M7 image that runs from DDR (`load_and_start_ddr()`).
- `drivers/sai_tdm.hh`: TDM audio on a SAI (master: MCLK, BCLK and frame sync out; RX synchronous to TX),
  with an SDMA ring of two blocks each way (sdma, ROM scripts). The callback runs in the SDMA interrupt
  for each received block, and fills the matching output block. 48 kHz from AUDIO_PLL1 (393.216 MHz).
  Frame format as MP1's PCM3168. Note: a synchronous receiver ignores TX's BCLK divider bypass (TCR2 BYP)
  and divides by its own RCR2 DIV, so BCLK must come from the dividers.

## TODO

- Verify the GIC priority grouping (binary point) on hardware.
- SMPThread (`drivers/smp.hh`) uses `MDRIVLIB_SMP_NUM_CORES` cores (default 2: core 0 and core 1, as on MP1/MP2; up to 4). `MDRIVLIB_SMP_AUX_CORES` picks which physical cores are the aux cores (a mask; default cores 1..N-1). With `MDRIVLIB_SMP_POLL`, the aux cores poll for commands instead of taking SGIs; commands to other cores (`split_with_command(targets)`) still go by SGI.
- Peripheral drivers (UART, GPIO, FlexSPI, LCDIF+DSI, USB).
- SAI: 44.1 kHz rates (AUDIO_PLL2). After an overrun the stream recovers (tested), but whether each input
  slot still lands on its own channel afterwards isn't checked yet (audiotest's loopback mode can, with the
  jumper).
- SD card: UHS-I (SDR50/SDR104: 1.8V signalling via VSELECT, CMD11, tuning) for up to ~90 MB/s; card
  removal while a transfer runs.

## Cortex-M7 (`target/imx8mn_cm7`)

Build with `-DIMX8MN -DCORE_CM7 -DCPU_MIMX8MN6DVTJZ_cm7 -DCPU_MIMX8MN6DVTJZ`, with `target/imx8mn_cm7`,
`target/imx8mn` and `mdrivlib` on the include path, in that order.

- `boot/startup_cm7.cc`: vector table (every IRQ to `IRQ_Dispatch`, so `InterruptManager`'s handlers), and
  `Reset_Handler` for an image that runs in place (from DDR): VTOR, FPU, breadcrumbs in `IntercoreHW`, the app's
  `system_init()`, `.bss`, static constructors, `main()`.
- `drivers/hal_tick.cc`: `HAL_GetTick()`, `HAL_Delay()`, `udelay()`, `mdelay()` from the system counter (the
  A53s' generic timer, 8 MHz).
- `drivers/cache.hh`, `drivers/interrupt_control.hh`, `drivers/interrupt_handler.cc`, `drivers/cycle_counter.cc`
  (DWT).

