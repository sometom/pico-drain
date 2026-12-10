/**
 * @file flash_helpers.hpp
 * @brief Multicore-safe RP2350 Flash erase/program/read-modify-write wrappers and uncached XIP alias read helper.
 */
#pragma once

#include "hardware/flash.h"
#include "hardware/regs/addressmap.h"
#include "pico/flash.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace logger {

#ifdef HOST_TEST
inline uintptr_t flash_read_base() { return reinterpret_cast<uintptr_t>(sim_flash_base()); }
#elif defined(XIP_NOCACHE_NOALLOC_BASE)
inline constexpr uintptr_t flash_read_base() { return XIP_NOCACHE_NOALLOC_BASE; }
#else
inline constexpr uintptr_t flash_read_base() { return XIP_BASE; }
#endif

namespace detail {

struct FlashEraseParam {
    uint32_t offset;
};

struct FlashProgramParam {
    uint32_t offset;
    const uint8_t* data;
    size_t len;
};

inline void flash_erase_cb(void* param) {
    auto* p = static_cast<FlashEraseParam*>(param);
    flash_range_erase(p->offset, FLASH_SECTOR_SIZE);
}

inline void flash_program_cb(void* param) {
    auto* p = static_cast<FlashProgramParam*>(param);
    flash_range_program(p->offset, p->data, p->len);
}

} // namespace detail

inline void flash_safe_erase_sector(uint32_t flash_offset) {
    detail::FlashEraseParam param{flash_offset};
    flash_safe_execute(detail::flash_erase_cb, &param, UINT32_MAX);
}

inline void flash_safe_program(uint32_t flash_offset, const uint8_t* data, size_t len) {
    detail::FlashProgramParam param{flash_offset, data, len};
    flash_safe_execute(detail::flash_program_cb, &param, UINT32_MAX);
}

inline void flash_rmw_page(uint32_t array_offset, uint32_t byte_offset, const void* data, size_t len) {
    const uint32_t page_offset = (byte_offset / FLASH_PAGE_SIZE) * FLASH_PAGE_SIZE;
    const uint32_t in_page_off = byte_offset - page_offset;

    uint8_t page_buf[FLASH_PAGE_SIZE];
    std::memcpy(page_buf, reinterpret_cast<const void*>(flash_read_base() + array_offset + page_offset), FLASH_PAGE_SIZE);
    std::memcpy(page_buf + in_page_off, data, len);

    flash_safe_program(array_offset + page_offset, page_buf, FLASH_PAGE_SIZE);
}

} // namespace logger
