#pragma once
#include <cstdint>

namespace mdrivlib
{

// A video mode: what a display controller sends, and what a DSI host or HDMI bridge needs to know of it
struct DisplayTiming {
	uint32_t pixel_clock_hz;

	uint32_t hactive;
	uint32_t hfront_porch;
	uint32_t hsync_len;
	uint32_t hback_porch;

	uint32_t vactive;
	uint32_t vfront_porch;
	uint32_t vsync_len;
	uint32_t vback_porch;

	bool hsync_active_high = false;
	bool vsync_active_high = false;

	constexpr uint32_t htotal() const {
		return hactive + hfront_porch + hsync_len + hback_porch;
	}
	constexpr uint32_t vtotal() const {
		return vactive + vfront_porch + vsync_len + vback_porch;
	}
};

// CEA-861 1280x720 at 60Hz (VIC 4)
constexpr DisplayTiming Timing_1280x720_60{
	.pixel_clock_hz = 74'250'000,
	.hactive = 1280,
	.hfront_porch = 110,
	.hsync_len = 40,
	.hback_porch = 220,
	.vactive = 720,
	.vfront_porch = 5,
	.vsync_len = 5,
	.vback_porch = 20,
	.hsync_active_high = true,
	.vsync_active_high = true,
};

// CEA-861 1920x1080 at 60Hz (VIC 16)
constexpr DisplayTiming Timing_1920x1080_60{
	.pixel_clock_hz = 148'500'000,
	.hactive = 1920,
	.hfront_porch = 88,
	.hsync_len = 44,
	.hback_porch = 148,
	.vactive = 1080,
	.vfront_porch = 4,
	.vsync_len = 5,
	.vback_porch = 36,
	.hsync_active_high = true,
	.vsync_active_high = true,
};

} // namespace mdrivlib
