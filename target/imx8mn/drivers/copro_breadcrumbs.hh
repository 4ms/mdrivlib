#pragma once
#include <cstdint>

// The M7's boot breadcrumbs (IntercoreHW::m7_breadcrumbs), written by its startup and read by the A53s
// (drivers/copro_control.hh), as on the STM32MP2
namespace mdrivlib::CoproBreadcrumbs
{
inline constexpr uint32_t ResetRan = 0xB007C0DE;
inline constexpr uint32_t ReachedMain = 0xB007C0DF;
} // namespace mdrivlib::CoproBreadcrumbs
