#pragma once
#include <cstdint>
#include <cstring>

typedef unsigned int uint;

#ifndef PICO_FLASH_SIZE_BYTES
#define PICO_FLASH_SIZE_BYTES (4u * 1024u * 1024u)
#endif
#ifndef XIP_BASE
#define XIP_BASE 0x10000000u
#endif
#ifndef FLASH_SECTOR_SIZE
#define FLASH_SECTOR_SIZE 4096u
#endif
#ifndef FLASH_PAGE_SIZE
#define FLASH_PAGE_SIZE 256u
#endif
#ifndef __not_in_flash_func
#define __not_in_flash_func(fn) fn
#endif

extern uint8_t* sim_flash_base();

// Simulated hardware time & RTC backing for host tests
namespace host_sim {
extern uint64_t g_time_us;
extern uint64_t g_aon_epoch;
extern uint64_t g_ds3231_epoch;
extern bool     g_ds3231_present;
extern bool     g_ds3231_osf;
} // namespace host_sim
