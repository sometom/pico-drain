#include "storage.hpp"
#include "flash_helpers.hpp"

#include "hardware/watchdog.h"

#include <cstring>

namespace logger {

namespace {

inline constexpr uint64_t TS_EMPTY   = 0xFFFFFFFFFFFFFFFFULL;
inline constexpr uint64_t TS_DELETED = 0x0000000000000000ULL;

inline constexpr uint32_t FLASH_STORAGE_OFFSET = PICO_FLASH_SIZE_BYTES - TOTAL_STORAGE_BYTES;
inline constexpr uint32_t TS_ARRAY_OFFSET      = FLASH_STORAGE_OFFSET;
inline constexpr uint32_t CNT_ARRAY_OFFSET     = FLASH_STORAGE_OFFSET + (TS_STORAGE_SECTORS * FLASH_SECTOR_SIZE);

bool is_row_erased(const uint16_t* row) {
    for (size_t i = 0; i < NUM_CHANNELS; ++i) {
        if (row[i] != 0xFFFF) return false;
    }
    return true;
}

} // namespace

const uint64_t* FlashStorage::flash_timestamps() const {
    return reinterpret_cast<const uint64_t*>(flash_read_base() + TS_ARRAY_OFFSET);
}

const uint16_t* FlashStorage::flash_counters_row(uint32_t slot_index) const {
    const uintptr_t addr = flash_read_base() + CNT_ARRAY_OFFSET +
                           (static_cast<uintptr_t>(slot_index) * NUM_CHANNELS * sizeof(uint16_t));
    return reinterpret_cast<const uint16_t*>(addr);
}

void FlashStorage::write_timestamp_slot(uint32_t slot_index, uint64_t value) {
    flash_rmw_page(TS_ARRAY_OFFSET, slot_index * sizeof(uint64_t), &value, sizeof(uint64_t));
}

void FlashStorage::write_counters_slot(uint32_t slot_index, const std::array<uint16_t, NUM_CHANNELS>& counters) {
    constexpr size_t row_bytes = NUM_CHANNELS * sizeof(uint16_t);
    flash_rmw_page(CNT_ARRAY_OFFSET, slot_index * row_bytes, counters.data(), row_bytes);
}

void FlashStorage::init() {
    const uint64_t* ts = flash_timestamps();

    valid_count_ = 0;
    uint32_t first_empty = UINT32_MAX;
    bool saw_non_empty = false;
    bool wrapped_tail_found = false;

    for (uint32_t i = 0; i < STORAGE_CAPACITY; ++i) {
        const uint64_t v = ts[i];
        if (v == TS_EMPTY) {
            if (!is_row_erased(flash_counters_row(i))) {
                write_timestamp_slot(i, TS_DELETED);
                saw_non_empty = true;
                continue;
            }
            if (first_empty == UINT32_MAX) first_empty = i;
            if (saw_non_empty && !wrapped_tail_found) {
                tail_idx_ = i;
                wrapped_tail_found = true;
            }
        } else {
            saw_non_empty = true;
            if (v != TS_DELETED) {
                ++valid_count_;
            }
        }
    }

    if (!saw_non_empty) {
        head_idx_ = 0;
        tail_idx_ = 0;
        return;
    }

    if (!wrapped_tail_found) {
        tail_idx_ = (first_empty != UINT32_MAX) ? first_empty : 0;
    }

    if (valid_count_ == 0) {
        // Reclaim completed chunks while preserving rotating tail_idx_ for wear-leveling
        const uint32_t active_chunk = tail_idx_ / RECORDS_PER_CHUNK;
        for (uint32_t c = 0; c < FLASH_CHUNK_COUNT; ++c) {
            if (c != active_chunk) {
                reclaim_chunk_if_empty(c);
            }
        }
        head_idx_ = tail_idx_;
        return;
    }

    head_idx_ = tail_idx_;
    for (uint32_t step = 0; step < STORAGE_CAPACITY; ++step) {
        const uint32_t idx = (tail_idx_ + step) % STORAGE_CAPACITY;
        if (ts[idx] != TS_EMPTY && ts[idx] != TS_DELETED) {
            head_idx_ = idx;
            break;
        }
    }
}

bool FlashStorage::append(uint64_t timestamp, const std::array<uint16_t, NUM_CHANNELS>& counters) {
    const uint64_t* ts = flash_timestamps();

    if (ts[tail_idx_] != TS_EMPTY) {
        const uint32_t chunk = tail_idx_ / RECORDS_PER_CHUNK;
        reclaim_chunk_if_empty(chunk);
        if (ts[tail_idx_] != TS_EMPTY) {
            return false;
        }
    }

    write_counters_slot(tail_idx_, counters);
    write_timestamp_slot(tail_idx_, (timestamp == TS_EMPTY || timestamp == TS_DELETED) ? 1ULL : timestamp);

    const uint32_t prev_chunk = tail_idx_ / RECORDS_PER_CHUNK;
    tail_idx_ = (tail_idx_ + 1) % STORAGE_CAPACITY;
    const uint32_t next_chunk = tail_idx_ / RECORDS_PER_CHUNK;
    ++valid_count_;

    if (next_chunk != prev_chunk) {
        reclaim_chunk_if_empty(next_chunk);
    }
    return true;
}

size_t FlashStorage::peek_batch(StoredRecord* out_records, size_t max_count) const {
    if (valid_count_ == 0 || max_count == 0 || !out_records) return 0;
    const uint64_t* ts = flash_timestamps();
    size_t found = 0;

    for (uint32_t step = 0; step < STORAGE_CAPACITY && found < max_count; ++step) {
        const uint32_t idx = (head_idx_ + step) % STORAGE_CAPACITY;
        const uint64_t v = ts[idx];
        if (v != TS_EMPTY && v != TS_DELETED) {
            out_records[found].slot_index = idx;
            out_records[found].timestamp  = v;
            const uint16_t* row = flash_counters_row(idx);
            std::memcpy(out_records[found].counters.data(), row, NUM_CHANNELS * sizeof(uint16_t));
            ++found;
        }
    }
    return found;
}

bool FlashStorage::mark_deleted(uint32_t slot_index) {
    if (slot_index >= STORAGE_CAPACITY) return false;
    const uint64_t* ts = flash_timestamps();
    if (ts[slot_index] == TS_EMPTY || ts[slot_index] == TS_DELETED) return false;

    write_timestamp_slot(slot_index, TS_DELETED);
    if (valid_count_ > 0) --valid_count_;

    while (valid_count_ > 0 && (ts[head_idx_] == TS_EMPTY || ts[head_idx_] == TS_DELETED)) {
        head_idx_ = (head_idx_ + 1) % STORAGE_CAPACITY;
    }

    // Reclaim completed old chunks while keeping tail_idx_ rotating forward for wear-leveling
    const uint32_t active_chunk = tail_idx_ / RECORDS_PER_CHUNK;
    const uint32_t slot_chunk   = slot_index / RECORDS_PER_CHUNK;
    if (slot_chunk != active_chunk) {
        reclaim_chunk_if_empty(slot_chunk);
    }

    if (valid_count_ == 0) {
        head_idx_ = tail_idx_;
        for (uint32_t c = 0; c < FLASH_CHUNK_COUNT; ++c) {
            if (c != active_chunk) {
                reclaim_chunk_if_empty(c);
            }
        }
    }
    return true;
}

void FlashStorage::reclaim_chunk_if_empty(uint32_t chunk_index) {
    if (chunk_index >= FLASH_CHUNK_COUNT) return;
    const uint32_t start_idx = chunk_index * RECORDS_PER_CHUNK;
    const uint32_t end_idx   = start_idx + RECORDS_PER_CHUNK;

    const uint64_t* ts = flash_timestamps();
    bool any_non_empty = false;
    for (uint32_t i = start_idx; i < end_idx; ++i) {
        if (ts[i] != TS_EMPTY && ts[i] != TS_DELETED) {
            return;
        }
        if (ts[i] != TS_EMPTY) {
            any_non_empty = true;
        }
    }

    if (!any_non_empty) return;

    flash_safe_erase_sector(TS_ARRAY_OFFSET + (chunk_index * FLASH_SECTOR_SIZE));
    for (uint32_t s = 0; s < 4; ++s) {
        flash_safe_erase_sector(CNT_ARRAY_OFFSET + (((chunk_index * 4) + s) * FLASH_SECTOR_SIZE));
    }
}

void FlashStorage::clear_all() {
    for (uint32_t s = 0; s < TOTAL_STORAGE_SECTORS; ++s) {
        watchdog_update();
        flash_safe_erase_sector(FLASH_STORAGE_OFFSET + (s * FLASH_SECTOR_SIZE));
    }
    head_idx_    = 0;
    tail_idx_    = 0;
    valid_count_ = 0;
}

} // namespace logger
