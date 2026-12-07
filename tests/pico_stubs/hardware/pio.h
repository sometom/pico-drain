#pragma once
#include "pico_stub_common.hpp"
struct pio_hw_t { volatile uint32_t rxf[4]; };
inline pio_hw_t g_stub_pio0{};
typedef pio_hw_t* PIO;
#define pio0 (&g_stub_pio0)
struct pio_program_t { uint32_t dummy; };
inline uint32_t pio_add_program(PIO, const pio_program_t*) { return 0; }
inline uint32_t pio_get_dreq(PIO, uint32_t, bool) { return 0; }
