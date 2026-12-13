#include "logger_service.hpp"
#include "api.h"
#include "diag.hpp"
#include "error_flags.hpp"
#include "log.hpp"
#include "pulse_counter.hpp"

#include "hardware/timer.h"
#include "hardware/watchdog.h"

namespace logger {

namespace {

uint32_t ds3231_to_error_flag(Ds3231Status status) {
    if (status == Ds3231Status::OsfSet) return ERR_DS3231_OSF;
    if (status == Ds3231Status::Unreachable) return ERR_DS3231_I2C;
    return ERR_NONE;
}

} // namespace

uint32_t LoggerService::current_error_flags() const {
    uint32_t flags = error_flags_get() | ds3231_to_error_flag(rtc_.ds3231_status());
    if (pulse_counter_any_stuck_low()) {
        flags |= ERR_SWITCH_STUCK_LOW;
    }
    return flags;
}

void LoggerService::store_data(const std::array<uint16_t, NUM_CHANNELS>& arr, uint64_t /*capture_uptime_us*/) {
    /*
     * store_data(arr) Logic:
     * 1. Sample the hardware RTC (DS3231 coin-cell primary if reachable and !OSF,
     *    otherwise RP2350 Always-On Timer) in Linux epoch seconds. Unseeded 1970-era
     *    epochs are preserved here and flagged server-side upon upload.
     * 2. Persist the timestamp (uint64_t) and the 16 channel counts (uint16_t[16])
     *    into two separate Flash arrays (SoA layout, read via uncached XIP alias
     *    and rotated across 25 chunks for wear-leveling) to endure reboots and
     *    multi-day outages at minimum storage size (40 bytes per record).
     */
    diag_set_stage(BootStage::RtcI2c);
    const uint64_t epoch_ts = rtc_.sample_epoch();
    diag_set_stage(BootStage::FlashIo);
    if (storage_.append(epoch_ts, arr)) {
        log_line("STORE", "Saved offline record epoch=%llu (pending=%lu/%lu)",
                 static_cast<unsigned long long>(epoch_ts),
                 static_cast<unsigned long>(storage_.pending_count()),
                 static_cast<unsigned long>(STORAGE_CAPACITY));
    } else {
        log_line("STORE", "Flash storage full; dropped record epoch=%llu",
                 static_cast<unsigned long long>(epoch_ts));
    }
}

bool LoggerService::seed_clock_from_wifi() {
    log_line("TIME", "Seeding clock via SNTP (%s:%u; CLI paused until done)...",
             API_NTP_SERVER_HOST, static_cast<unsigned>(API_NTP_SERVER_PORT));
    uint64_t wifi_epoch = 0;
    if (api_get_wifi_timestamp(wifi_epoch)) {
        diag_set_stage(BootStage::RtcI2c);
        rtc_.sync_from_network(wifi_epoch);
        log_line("TIME", "Clock seed done; CLI ready");
        return true;
    }
    error_flags_set(ERR_SNTP_FAILED);
    log_line("TIME", "Wi-Fi connect SNTP seed failed (%s); using local clock",
             net_stage_err_name(api_last_sntp_diag().last_err));
    return false;
}

bool LoggerService::upload_data(const std::array<uint16_t, NUM_CHANNELS>& arr, uint64_t capture_uptime_us) {
    log_line("UPLOAD", "Running SNTP + HTTP upload (CLI paused until done)...");
    // Latch DS3231 state before SNTP clears OSF so battery/I2C faults survive until HTTP 2xx.
    const uint32_t pre_ds_flag = ds3231_to_error_flag(rtc_.ds3231_status());
    if (pre_ds_flag != ERR_NONE) {
        error_flags_set(pre_ds_flag);
    }

    uint64_t wifi_epoch = 0;
    uint64_t record_epoch = 0;

    if (api_get_wifi_timestamp(wifi_epoch)) {
        const uint64_t now_us = time_us_64();
        const uint64_t age_s = (now_us > capture_uptime_us) ? ((now_us - capture_uptime_us) / 1000000ULL) : 0ULL;
        record_epoch = (wifi_epoch > age_s) ? (wifi_epoch - age_s) : wifi_epoch;
        rtc_.sync_from_network(wifi_epoch);
    } else {
        error_flags_set(ERR_SNTP_FAILED);
        record_epoch = rtc_.sample_epoch();
        log_line("UPLOAD", "SNTP unavailable; using local RTC epoch=%llu",
                 static_cast<unsigned long long>(record_epoch));
    }

    uint32_t flags = error_flags_get();
    if (pulse_counter_any_stuck_low()) {
        flags |= ERR_SWITCH_STUCK_LOW;
    }

    const MeasurementRecord rec{record_epoch, arr};
    if (!api_upload_records(&rec, 1, config_.device_id(), flags,
                            config_.push_url(), config_.api_token())) {
        backlog_retry_allowed_ = false;
        log_line("UPLOAD", "Upload failed for epoch=%llu; storing offline",
                 static_cast<unsigned long long>(record_epoch));
        diag_set_stage(BootStage::FlashIo);
        if (storage_.append(record_epoch, arr)) {
            log_line("STORE", "Saved offline record epoch=%llu (pending=%lu/%lu)",
                     static_cast<unsigned long long>(record_epoch),
                     static_cast<unsigned long>(storage_.pending_count()),
                     static_cast<unsigned long>(STORAGE_CAPACITY));
        } else {
            log_line("STORE", "Flash storage full; dropped record epoch=%llu",
                     static_cast<unsigned long long>(record_epoch));
        }
        return false;
    }

    error_flags_clear_all();
    log_line("UPLOAD", "Uploaded measurement epoch=%llu (error_flags=0x%04lX)",
             static_cast<unsigned long long>(record_epoch),
             static_cast<unsigned long>(flags));

    if (storage_.pending_count() > 0) {
        flush_pending_storage();
    } else {
        backlog_retry_allowed_ = false;
    }
    return true;
}

size_t LoggerService::flush_pending_storage() {
    const size_t count = storage_.peek_batch(batch_recs_, API_BATCH_SIZE);
    if (count == 0) {
        backlog_retry_allowed_ = false;
        return 0;
    }

    log_line("BATCH", "Uploading %zu queued backlog record(s) (CLI paused until done)...", count);
    watchdog_update();
    for (size_t i = 0; i < count; ++i) {
        records_[i] = {batch_recs_[i].timestamp, batch_recs_[i].counters};
    }

    const uint32_t flags = current_error_flags();
    if (api_upload_records(records_, count, config_.device_id(), flags,
                           config_.push_url(), config_.api_token())) {
        error_flags_clear_all();
        diag_set_stage(BootStage::FlashIo);
        for (size_t i = 0; i < count; ++i) {
            storage_.mark_deleted(batch_recs_[i].slot_index);
        }
        backlog_retry_allowed_ = (storage_.pending_count() > 0);
        log_line("BATCH", "Drained %zu backlog record(s) (remaining=%lu)",
                 count, static_cast<unsigned long>(storage_.pending_count()));
        return count;
    }

    backlog_retry_allowed_ = false;
    log_line("BATCH", "Batch upload failed (%zu record(s) kept in Flash)", count);
    return 0;
}

} // namespace logger
