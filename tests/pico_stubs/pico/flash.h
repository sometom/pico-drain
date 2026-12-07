#pragma once
#include "pico_stub_common.hpp"
inline int flash_safe_execute_core_init() { return 0; }
inline int flash_safe_execute(void (*func)(void*), void* param, uint32_t) {
    func(param);
    return 0;
}
