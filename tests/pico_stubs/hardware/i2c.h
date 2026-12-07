#pragma once
#include "pico_stub_common.hpp"
struct i2c_inst_t { int dummy; };
inline i2c_inst_t g_stub_i2c0{};
#define i2c0 (&g_stub_i2c0)
inline void i2c_init(i2c_inst_t*, unsigned int) {}
int i2c_write_timeout_us(i2c_inst_t*, uint8_t addr, const uint8_t* src, size_t len, bool nostop, unsigned int timeout_us);
int i2c_read_timeout_us(i2c_inst_t*, uint8_t addr, uint8_t* dst, size_t len, bool nostop, unsigned int timeout_us);
