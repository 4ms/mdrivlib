#pragma once
#include "drivers/rotary_tables.hh"
#include <cstdint>

// A rotary encoder's quadrature decoder, without the pins (drivers/rotary.hh reads them): update() takes each sample
// of the A and B lines. Usable on any target.

namespace mdrivlib
{

namespace RotaryEncDetails
{

template<RotaryStepSize StepSize>
class RotaryFSM {

public:
	RotaryFSM() = default;

	void update(bool state_a, bool state_b) {
		uint8_t pinstate = state_a ? 0b00 : 0b10;
		pinstate += state_b ? 0b00 : 0b01;
		state_ = RotaryStateTable<StepSize>[state_ & 0xf][pinstate];
		uint8_t motion = state_ & (DIR_CW | DIR_CCW);
		if (motion == DIR_CW)
			position_++;
		if (motion == DIR_CCW)
			position_--;
	}

	int32_t read_position() {
		auto tmp = position_;
		position_ = 0;
		return tmp;
	}

private:
	uint8_t state_{0};
	int32_t position_{0};

	enum RotaryDir : uint8_t {
		DIR_NONE = 0x00,
		DIR_CW = 0x10,
		DIR_CCW = 0x20,
	};
};

} // namespace RotaryEncDetails

} // namespace mdrivlib
