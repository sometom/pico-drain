#pragma once
#include "pico_stub_common.hpp"
#define GPIO_IN 0
#define GPIO_OUT 1
#define GPIO_FUNC_I2C 3
inline void gpio_init(unsigned int) {}
inline void gpio_set_dir(unsigned int, bool) {}
inline void gpio_pull_up(unsigned int) {}
inline void gpio_put(unsigned int, bool) {}
inline bool gpio_get(unsigned int) { return true; }
inline void gpio_set_function(unsigned int, int) {}
