/**
 * @file logger_service.hpp
 * @brief Core 0 upload/offline-storage orchestrator, backlog flushing, and active error_flags aggregation.
 */
#pragma once

#include "api.h"
#include "config.hpp"
#include "rtc_manager.hpp"
#include "runtime_config.hpp"
#include "storage.hpp"
#include <array>
#include <cstddef>
#include <cstdint>

namespace logger {

class LoggerService {
public:
    LoggerService(RtcManager& rtc, FlashStorage& storage, const RuntimeConfig& config)
        : rtc_(rtc), storage_(storage), config_(config) {}

    bool upload_data(const std::array<uint16_t, NUM_CHANNELS>& arr, uint64_t capture_uptime_us);
    void store_data(const std::array<uint16_t, NUM_CHANNELS>& arr, uint64_t capture_uptime_us);
    bool seed_clock_from_wifi();

    size_t flush_pending_storage();
    bool backlog_retry_allowed() const { return backlog_retry_allowed_; }
    uint32_t current_error_flags() const;

private:
    RtcManager&          rtc_;
    FlashStorage&        storage_;
    const RuntimeConfig& config_;
    bool                 backlog_retry_allowed_ = false;
    StoredRecord         batch_recs_[API_BATCH_SIZE]{};
    MeasurementRecord    records_[API_BATCH_SIZE]{};
};

} // namespace logger
