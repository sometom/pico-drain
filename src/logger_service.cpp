#include "logger_service.hpp"
#include "api.h"

#include "hardware/timer.h"
#include "hardware/watchdog.h"

namespace logger {

void LoggerService::store_data(const std::array<uint16_t, NUM_CHANNELS>& arr, uint64_t /*capture_uptime_us*/) {
    /*
     * store_data(arr) Logic:
     * 1. Sample the local hardware RTC (DS3231 coin-cell primary, AON fallback)
     *    in Linux epoch seconds while comparing it against the last valid
     *    timestamp cached in RAM plus elapsed monotonic uptime.
     * 2. Update the RAM timestamp cache; if the RTC jumped backwards, stalled,
     *    or drifted beyond RTC_FAULT_THRESHOLD_SEC, latch an RTC malfunction flag
     *    so a diagnostic signal is sent to the server as soon as Wi-Fi returns.
     * 3. Persist the timestamp (uint64_t) and the 16 channel counts (uint16_t[16])
     *    into two separate Flash arrays (SoA layout, read via uncached XIP alias
     *    and rotated across 25 chunks for wear-leveling) to endure reboots and
     *    multi-day outages at minimum storage size (40 bytes per record).
     */
    const uint64_t epoch_ts = rtc_.sample_rtc_checked();
    storage_.append(epoch_ts, arr);
}

void LoggerService::upload_data(const std::array<uint16_t, NUM_CHANNELS>& arr, uint64_t capture_uptime_us) {
    uint64_t wifi_epoch = 0;
    if (!api_get_wifi_timestamp(wifi_epoch)) {
        store_data(arr, capture_uptime_us);
        return;
    }

    const uint64_t now_us = time_us_64();
    const uint64_t age_s = (now_us > capture_uptime_us) ? ((now_us - capture_uptime_us) / 1000000ULL) : 0ULL;
    const uint64_t record_epoch = (wifi_epoch > age_s) ? (wifi_epoch - age_s) : wifi_epoch;

    rtc_.sync_from_network(wifi_epoch);

    if (!api_upload_measurement(record_epoch, arr.data())) {
        store_data(arr, capture_uptime_us);
        return;
    }

    flush_rtc_fault_if_pending();
    flush_pending_storage();
}

void LoggerService::flush_rtc_fault_if_pending() {
    if (!rtc_.has_rtc_fault()) return;
    if (api_send_rtc_fault_signal(rtc_.get_rtc_fault())) {
        rtc_.clear_rtc_fault();
    }
}

void LoggerService::flush_pending_storage() {
    StoredRecord batch_recs[API_BATCH_SIZE]{};
    uint64_t timestamps[API_BATCH_SIZE]{};
    uint16_t counters[API_BATCH_SIZE][16]{};

    const size_t count = storage_.peek_batch(batch_recs, API_BATCH_SIZE);
    if (count == 0) return;

    watchdog_update();
    for (size_t i = 0; i < count; ++i) {
        timestamps[i] = batch_recs[i].timestamp;
        for (size_t ch = 0; ch < NUM_CHANNELS; ++ch) {
            counters[i][ch] = batch_recs[i].counters[ch];
        }
    }

    if (api_upload_batch(timestamps, counters, count)) {
        for (size_t i = 0; i < count; ++i) {
            storage_.mark_deleted(batch_recs[i].slot_index);
        }
    }
}

} // namespace logger
