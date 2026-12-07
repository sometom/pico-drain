#pragma once

#include "config.hpp"
#include <array>
#include <cstddef>
#include <cstdint>

namespace logger {

struct StoredRecord {
    uint32_t slot_index;
    uint64_t timestamp;
    std::array<uint16_t, NUM_CHANNELS> counters;
};

/**
 * Minimal-footprint persistent Flash Storage using two separate SoA arrays:
 *   1) uint64_t timestamps[STORAGE_CAPACITY]
 *   2) uint16_t counters[STORAGE_CAPACITY][NUM_CHANNELS]
 *
 * Reads use RP2350 uncached XIP alias (XIP_NOCACHE_NOALLOC_BASE) so storage
 * scans never pollute the 16 KB instruction cache or observe stale lines.
 */
class FlashStorage {
public:
    void init();

    bool append(uint64_t timestamp, const std::array<uint16_t, NUM_CHANNELS>& counters);
    bool peek_oldest(StoredRecord& out_record) const;
    size_t peek_batch(StoredRecord* out_records, size_t max_count) const;
    bool mark_deleted(uint32_t slot_index);

    uint32_t pending_count() const { return valid_count_; }
    uint32_t tail_index() const { return tail_idx_; }
    bool is_full() const { return valid_count_ >= STORAGE_CAPACITY; }

private:
    const uint64_t* flash_timestamps() const;
    const uint16_t* flash_counters_row(uint32_t slot_index) const;

    void write_timestamp_slot(uint32_t slot_index, uint64_t value);
    void write_counters_slot(uint32_t slot_index, const std::array<uint16_t, NUM_CHANNELS>& counters);
    void reclaim_chunk_if_empty(uint32_t chunk_index);
    void erase_sector(uint32_t flash_offset);

    uint32_t head_idx_    = 0;
    uint32_t tail_idx_    = 0;
    uint32_t valid_count_ = 0;
};

} // namespace logger
