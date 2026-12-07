#pragma once

#include "config.hpp"
#include "rtc_manager.hpp"
#include "storage.hpp"
#include <array>
#include <cstdint>

namespace logger {

class LoggerService {
public:
    LoggerService(RtcManager& rtc, FlashStorage& storage)
        : rtc_(rtc), storage_(storage) {}

    void upload_data(const std::array<uint16_t, NUM_CHANNELS>& arr, uint64_t capture_uptime_us);
    void store_data(const std::array<uint16_t, NUM_CHANNELS>& arr, uint64_t capture_uptime_us);

    void flush_pending_storage();
    void flush_rtc_fault_if_pending();

private:
    RtcManager&   rtc_;
    FlashStorage& storage_;
};

} // namespace logger
