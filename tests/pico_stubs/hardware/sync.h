#pragma once
#include "pico_stub_common.hpp"
using spin_lock_t = volatile uint32_t;
inline spin_lock_t g_stub_locks[8]{};
inline unsigned int spin_lock_claim_unused(bool) { static unsigned int id = 0; return id++ % 8; }
inline spin_lock_t* spin_lock_instance(unsigned int num) { return &g_stub_locks[num % 8]; }
inline uint32_t spin_lock_blocking(spin_lock_t*) { return 0; }
inline void spin_unlock(spin_lock_t*, uint32_t) {}
