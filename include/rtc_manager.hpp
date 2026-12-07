#pragma once

#include "api.h"
#include <cstdint>

namespace logger {

class RtcManager {
public:
    void init();

    // Called whenever Wi-Fi/NTP provides an authoritative epoch timestamp.
    void sync_from_network(uint64_t network_epoch);

    // Samples the RTC when offline, compares against last RAM timestamp,
    // and flags an RTC fault if divergence exceeds RTC_FAULT_THRESHOLD_SEC.
    uint64_t sample_rtc_checked();

    bool has_rtc_fault() const { return rtc_fault_pending_; }
    RtcFaultReport get_rtc_fault() const { return fault_report_; }
    void clear_rtc_fault() { rtc_fault_pending_ = false; }

private:
    void recover_i2c_bus() const;
    uint64_t read_hw_epoch() const;
    void write_hw_epoch(uint64_t epoch) const;

    uint64_t last_timestamp_ram_    = 0;
    uint64_t last_sample_uptime_us_ = 0;
    bool     has_last_timestamp_    = false;
    bool     rtc_fault_pending_     = false;
    RtcFaultReport fault_report_{};
};

} // namespace logger
