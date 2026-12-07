#pragma once
#include "hardware/pio.h"
inline constexpr pio_program_t pulse_sampler_program{};
inline void pulse_sampler_program_init(PIO, uint, uint, float) {}
