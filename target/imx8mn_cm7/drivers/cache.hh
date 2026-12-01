#pragma once
#include "drivers/stm32xx.h"
#include <cstdint>

// The Cortex-M7's L1 caches (32kB I, 32kB D), with the same API as the A53s' drivers/cache.hh, so shared drivers
// (e.g. drivers/sdcard.hh) compile unchanged. What's cached is set by the MPU's memory attributes.
// The maintenance functions do nothing while the D-cache is off.

namespace mdrivlib::SystemCache
{

static constexpr uintptr_t CacheLineBytes = 32;
static constexpr uintptr_t CacheLineMask = ~(CacheLineBytes - 1);

inline bool is_dcache_enabled() {
	return SCB->CCR & SCB_CCR_DC_Msk;
}

inline void enable_icache() {
	SCB_EnableICache();
}

inline bool enable_dcache() {
	SCB_EnableDCache();
	return is_dcache_enabled();
}

inline void mem_barrier() {
	__DMB();
}

namespace detail
{
// The SCB functions take whole cache lines: widen the range to them
inline void align(void *addr, uint32_t size, uint32_t &a, int32_t &n) {
	auto start = reinterpret_cast<uintptr_t>(addr) & CacheLineMask;
	auto end = (reinterpret_cast<uintptr_t>(addr) + size + CacheLineBytes - 1) & CacheLineMask;
	a = start;
	n = int32_t(end - start);
}
} // namespace detail

inline void invalidate_dcache() {
	if (is_dcache_enabled())
		SCB_InvalidateDCache();
}

inline void invalidate_dcache_by_range(void *addr, uint32_t size) {
	if (!is_dcache_enabled() || size == 0)
		return;
	uint32_t a;
	int32_t n;
	detail::align(addr, size, a, n);
	SCB_InvalidateDCache_by_Addr(reinterpret_cast<void *>(a), n);
}

template<typename ptr>
inline void invalidate_dcache_by_addr(ptr addr) {
	invalidate_dcache_by_range((void *)addr, 4);
}

inline void clean_dcache_by_range(void *addr, uint32_t size) {
	if (!is_dcache_enabled() || size == 0)
		return;
	uint32_t a;
	int32_t n;
	detail::align(addr, size, a, n);
	SCB_CleanDCache_by_Addr(reinterpret_cast<uint32_t *>(a), n);
}

inline void clean_dcache_by_range(const void *addr, uint32_t size) {
	clean_dcache_by_range(const_cast<void *>(addr), size);
}

template<typename ptr>
inline void clean_dcache_by_addr(ptr addr) {
	clean_dcache_by_range((void *)addr, 4);
}

inline void clean_and_invalidate_dcache_by_range(void *addr, int32_t size) {
	if (!is_dcache_enabled() || size <= 0)
		return;
	uint32_t a;
	int32_t n;
	detail::align(addr, size, a, n);
	SCB_CleanInvalidateDCache_by_Addr(reinterpret_cast<uint32_t *>(a), n);
}

inline void clean_dcache() {
	if (is_dcache_enabled())
		SCB_CleanDCache();
}

} // namespace mdrivlib::SystemCache
