#pragma once

#include <cstddef>
#include <cstdint>

/**
 * ============================================================================
 *  API & NETWORK CONFIGURATION (EDIT THIS FILE WITH YOUR CREDENTIALS & APIs)
 * ============================================================================
 * Default values point to a dummy Wi-Fi network and local dummy DB server so
 * the firmware compiles and can be tested out of the box.
 */

// 1. Wi-Fi Configuration (Dummy defaults — replace for field deployment)
#define API_WIFI_SSID              "DUMMY_FIELD_WIFI"
#define API_WIFI_PASSWORD          "dummy_wifi_password"
#define API_WIFI_COUNTRY           CYW43_COUNTRY_WORLDWIDE
#define API_DEVICE_ID              "lysimeter-pico2w-01"

// 2. Cloud Server / REST API Configuration (Dummy DB server defaults)
#define API_SERVER_HOST            "127.0.0.1"
#define API_SERVER_PORT            8080
#define API_UPLOAD_PATH            "/api/v1/drainage/upload"
#define API_BATCH_UPLOAD_PATH      "/api/v1/drainage/upload-batch"
#define API_TIME_PATH              "/api/v1/time"
#define API_RTC_FAULT_PATH         "/api/v1/alerts/rtc-fault"
#define API_AUTH_TOKEN             "DUMMY_BEARER_TOKEN"
#define API_HTTP_TIMEOUT_MS        10000
#define API_BATCH_SIZE             16

// 3. Network Time (SNTP + HTTP JSON fallback) Configuration
#define API_NTP_SERVER_HOST        "pool.ntp.org"
#define API_NTP_SERVER_PORT        123
#define API_NTP_TIMEOUT_MS         5000
#define API_USE_HTTP_TIME_FALLBACK 1

namespace logger {

struct RtcFaultReport {
    uint64_t last_ram_timestamp;
    uint64_t expected_timestamp;
    uint64_t observed_rtc_timestamp;
    int64_t  drift_seconds;
};

bool api_get_wifi_timestamp(uint64_t& out_epoch);
bool api_upload_measurement(uint64_t epoch_timestamp, const uint16_t counters[16]);
bool api_upload_batch(const uint64_t timestamps[], const uint16_t counters[][16], size_t count);
bool api_send_rtc_fault_signal(const RtcFaultReport& report);

} // namespace logger
