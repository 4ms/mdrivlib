#pragma once
#include "drivers/debounced_switch.hh"
#include "drivers/pin.hh"
#include "drivers/rotary_fsm.hh"
#include <array>
#include <cstdint>

namespace mdrivlib
{

template<RotaryStepSize StepSize, PinDef PinA, PinDef PinB>
class RotaryEnc {
public:
	RotaryEnc() = default;

	void update() {
		pin_a.update();
		pin_b.update();
		rotary.update(pin_a.is_pressed(), pin_b.is_pressed());
	}

	int32_t read() {
		return rotary.read_position();
	}

private:
	RotaryEncDetails::RotaryFSM<StepSize> rotary;
	DebouncedPin<PinA, PinPolarity::Inverted, 0x0000FFFF, 0xFFFF0000, 0xFFFFFFFF> pin_a;
	DebouncedPin<PinB, PinPolarity::Inverted, 0x0000FFFF, 0xFFFF0000, 0xFFFFFFFF> pin_b;
};

} // namespace mdrivlib
