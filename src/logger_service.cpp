#include "logger_service.hpp"
#include "api.h"
#include "log.hpp"

#include "hardware/timer.h"
#include "hardware/watchdog.h"

namespace logger {

void LoggerService::store_data(const std::array<uint16_t, NUM_CHANNELS>& arr, uint64_t /*capture_uptime_us*/) {
    /*
     * store_data(arr) Logic:
     * 1. Sample the hardware RTC (DS3231 coin-cell primary, RP2350 Always-On Timer
     *    fallback) in Linux epoch seconds.
     * 2. Persist the timestamp (uint64_t) and the 16 channel counts (uint16_t[16])
     *    into two separate Flash arrays (SoA layout, read via uncached XIP alias
     *    and rotated across 25 chunks for wear-leveling) to endure reboots and
     *    multi-day outages at minimum storage size (40 bytes per record).
     */
    const uint64_t epoch_ts = rtc_.sample_epoch();
    const bool ok = storage_.append(epoch_ts, arr);
    if (ok) {
        log_line("STORE", "Saved offline record epoch=%llu (pending=%lu/%lu)",
                 static_cast<unsigned long long>(epoch_ts),
                 static_cast<unsigned long>(storage_.pending_count()),
                 static_cast<unsigned long>(STORAGE_CAPACITY));
    } else {
        log_line("STORE", "Flash storage full; dropped record epoch=%llu",
                 static_cast<unsigned long long>(epoch_ts));
    }
}

bool LoggerService::upload_data(const std::array<uint16_t, NUM_CHANNELS>& arr, uint64_t capture_uptime_us) {
    uint64_t wifi_epoch = 0;
    if (!api_get_wifi_timestamp(wifi_epoch)) {
        log_line("UPLOAD", "SNTP time unavailable; storing offline");
        store_data(arr, capture_uptime_us);
        return false;
    }

    const uint64_t now_us = time_us_64();
    const uint64_t age_s = (now_us > capture_uptime_us) ? ((now_us - capture_uptime_us) / 1000000ULL) : 0ULL;
    const uint64_t record_epoch = (wifi_epoch > age_s) ? (wifi_epoch - age_s) : wifi_epoch;

    rtc_.sync_from_network(wifi_epoch);

    const MeasurementRecord rec{record_epoch, arr};
    if (!api_upload_records(&rec, 1, config_.push_url(), config_.api_token())) {
        log_line("UPLOAD", "HTTPS upload failed for epoch=%llu; storing offline",
                 static_cast<unsigned long long>(record_epoch));
        store_data(arr, capture_uptime_us);
        return false;
    }

    log_line("UPLOAD", "Uploaded measurement epoch=%llu",
             static_cast<unsigned long long>(record_epoch));

    flush_pending_storage();
    return true;
}

size_t LoggerService::flush_pending_storage() {
    StoredRecord batch_recs[API_BATCH_SIZE]{};
    MeasurementRecord records[API_BATCH_SIZE]{};

    const size_t count = storage_.peek_batch(batch_recs, API_BATCH_SIZE);
    if (count == 0) return 0;

    watchdog_update();
    for (size_t i = 0; i < count; ++i) {
        records[i] = {batch_recs[i].timestamp, batch_recs[i].counters};
    }

    if (api_upload_records(records, count, config_.push_url(), config_.api_token())) {
        for (size_t i = 0; i < count; ++i) {
            storage_.mark_deleted(batch_recs[i].slot_index);
        }
        log_line("BATCH", "Drained %zu backlog record(s) (remaining=%lu)",
                 count, static_cast<unsigned long>(storage_.pending_count()));
        return count;
    }

    log_line("BATCH", "Batch upload failed (%zu record(s) kept in Flash)", count);
    return 0;
}

} // namespace logger
