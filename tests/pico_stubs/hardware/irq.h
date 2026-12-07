#pragma once
#include "pico_stub_common.hpp"
inline constexpr int DMA_IRQ_1 = 1;
typedef void (*irq_handler_t)(void);
inline void irq_set_exclusive_handler(int, irq_handler_t) {}
inline void irq_set_enabled(int, bool) {}
