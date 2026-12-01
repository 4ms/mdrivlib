#pragma once
#include "drivers/cache.hh"
#include "drivers/copro_breadcrumbs.hh"
#include "drivers/smc.hh"
#include "drivers/system_reg.hh"
#include <cstdint>
#include <cstring>
#include <span>

// Load and start the Cortex-M7 coprocessor from the A53s. Same interface as stm32mp2_ca35's (the M33).
//
// The M7 boots from its ITCM: its vector table is at its address 0, which the A53s see at 0x007E0000 (and its
// DTCM, its 0x20000000, at 0x00800000). So an M7 image is linked to run from 0 and loaded at ITCM_A53.
//
// SRC M7RCR controls it: ENABLE_M7 enables the core, and SW_M7C_NON_SCLR_RST holds it in reset while set. (At
// power-on the M7 is enabled and not held in reset, running whatever is in its TCM.) The SRC is secure-only (a
// non-secure write is an SError), so the A53s ask TF-A, with its SiP service for the M7, as Linux's imx_rproc
// and U-Boot's bootaux do. The TCMs keep their contents through a core reset.
//
// The A53s map the TCMs as Device memory (no caching), so loading the image needs no cache maintenance, but
// it's written a 32-bit word at a time (Device memory doesn't allow unaligned accesses).
//
// An image can also run from DDR (load_and_start_ddr()): the A53s copy it to where it's linked (the M7 sees DDR
// at the same addresses), clean it from their caches, and write its initial stack pointer and reset vector (its
// vector table's first two words) into the ITCM, where the M7 boots from. Its startup then moves VTOR to its own
// vector table (target/imx8mn_cm7/boot/startup_cm7.cc).

namespace mdrivlib
{
struct CoproController {
	static constexpr uintptr_t ITCM_A53 = 0x007E0000; // the M7's ITCM (its 0x00000000-0x0001FFFF)
	static constexpr uintptr_t DTCM_A53 = 0x00800000; // the M7's DTCM (its 0x20000000-0x2001FFFF)
	static constexpr uint32_t ITCM_Size = 128 * 1024;
	static constexpr uint32_t DTCM_Size = 128 * 1024;

	// Where the A53s see an M7 address in its TCMs (or 0 if it's not in them)
	static uintptr_t a53_address(uint32_t m7_addr) {
		if (m7_addr < ITCM_Size)
			return ITCM_A53 + m7_addr;
		if (m7_addr >= 0x20000000 && m7_addr < 0x20000000 + DTCM_Size)
			return DTCM_A53 + (m7_addr - 0x20000000);
		return 0;
	}

	// TF-A's SiP service for the M7 (IMX_SIP_SRC). Returns x0: SMC_UNK (-1) if TF-A doesn't have the function.
	static constexpr uint32_t SipSrc = 0xC2000005;
	enum SipSrcFunction : uint32_t { Start = 0x00, Started = 0x01, Stop = 0x02 };
	static int64_t sip(SipSrcFunction func) {
		return int64_t(smc_call(SipSrc, func, 0, 0, 0, 0, 0, 0).a0);
	}

	// Hold the M7 in reset. Returns false if TF-A can't.
	static bool reset() {
		return sip(Stop) == 0;
	}

	// Is it out of reset?
	static bool is_running() {
		return sip(Started) == 1;
	}

	// Copy the M7 image to load_addr (an A53 address in the TCMs: ITCM_A53 for an image linked at 0)
	static void load_firmware(std::span<const uint8_t> image, uintptr_t load_addr) {
		auto *dst = reinterpret_cast<volatile uint32_t *>(load_addr);
		for (unsigned i = 0; i < image.size(); i += 4) {
			uint32_t word = 0;
			for (unsigned b = 0; b < 4 && i + b < image.size(); b++)
				word |= uint32_t(image[i + b]) << (b * 8);
			dst[i / 4] = word;
		}
		dsb_sy();
	}

	// Start the M7 (the vector table is at its address 0: vector_table_addr is for the same interface as
	// stm32mp2's, and must be ITCM_A53)
	static void start(uintptr_t vector_table_addr = ITCM_A53) {
		(void)vector_table_addr;
		sip(Start);
	}

	// Copies an image linked to run from DDR to its address (the same for the A53s and the M7), and points the
	// M7's boot vectors (ITCM words 0 and 1) at its vector table's. Call with the M7 in reset.
	static void load_firmware_ddr(std::span<const uint8_t> image, uintptr_t addr) {
		std::memcpy(reinterpret_cast<void *>(addr), image.data(), image.size());
		SystemCache::clean_dcache_by_range(reinterpret_cast<void *>(addr), image.size());

		uint32_t sp, pc;
		std::memcpy(&sp, image.data(), 4);
		std::memcpy(&pc, image.data() + 4, 4);
		auto *itcm = reinterpret_cast<volatile uint32_t *>(ITCM_A53);
		itcm[0] = sp;
		itcm[1] = pc;
		dsb_sy();
	}

	// reset(), load_firmware_ddr(), start(). Returns false if it couldn't hold the M7 in reset first.
	static bool load_and_start_ddr(std::span<const uint8_t> image, uintptr_t addr) {
		if (!reset())
			return false;
		load_firmware_ddr(image, addr);
		start();
		return true;
	}

	// reset(), load_firmware(), start(). Returns false if it couldn't hold the M7 in reset first.
	static bool load_and_start(std::span<const uint8_t> image, uintptr_t load_addr = ITCM_A53) {
		if (!reset())
			return false;
		load_firmware(image, load_addr);
		start(load_addr);
		return true;
	}

	// Boot breadcrumbs (as on stm32mp2): BreadcrumbResetRan first thing after reset, BreadcrumbReachedMain in
	// main(). Unlike stm32mp2's, they're not in the vector table: the A53s can't read the TCMs while the M7 runs
	// (every read returns the same stale word). So the M7's firmware writes them in memory both can read:
	// breadcrumbs_addr is where (non-cacheable for the A53s).
	static constexpr uint32_t BreadcrumbResetRan = CoproBreadcrumbs::ResetRan;
	static constexpr uint32_t BreadcrumbReachedMain = CoproBreadcrumbs::ReachedMain;
	static uint32_t read_breadcrumb(uintptr_t breadcrumbs_addr, unsigned num) {
		return *reinterpret_cast<volatile uint32_t *>(breadcrumbs_addr + num * 4);
	}

	// Waits for a breadcrumb. Returns how long it took (us), or -1 if it timed out.
	static int32_t wait_for_breadcrumb(uintptr_t breadcrumbs_addr, unsigned num, uint32_t value, uint32_t timeout_ms) {
		auto freq = read_cntfreq();
		auto start = read_cntpct();
		auto timeout_ticks = freq / 1000 * timeout_ms;
		while (true) {
			auto elapsed = read_cntpct() - start;
			if (read_breadcrumb(breadcrumbs_addr, num) == value)
				return int32_t(elapsed * 1'000'000 / freq);
			if (elapsed > timeout_ticks)
				return -1;
		}
	}
};

using Copro = CoproController;
} // namespace mdrivlib
