/**
 * @file api.h
 * @brief Compile-time network/API defaults, MeasurementRecord payload type, SNTP query, and HTTPS/HTTP upload client declarations.
 */
#pragma once

#include "config.hpp"
#include "diag.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

/**
 * ============================================================================
 *  API & NETWORK DEFAULT CONFIGURATION
 * ============================================================================
 * Default values used at boot if no runtime overrides have been saved via the
 * USB serial console (`wifi set` / `api set`). Replace or override via USB.
 */

// 1. Default Wi-Fi Configuration
#define API_WIFI_SSID              "DUMMY_FIELD_WIFI"
#define API_WIFI_PASSWORD          "dummy_wifi_password"
#define API_WIFI_COUNTRY           CYW43_COUNTRY_WORLDWIDE
#define API_DEVICE_ID              "lysimeter-pico2w-01"

// 2. Default Server-Agnostic HTTPS Push Endpoint
#define API_PUSH_URL               "https://example.com/api/v1/drainage"
#define API_AUTH_TOKEN             "DUMMY_BEARER_TOKEN"
#define API_HTTP_TIMEOUT_MS        15000
#define API_BATCH_SIZE             16

// 3. Network Time (SNTP UDP 123) Configuration
#define API_NTP_SERVER_HOST        "pool.ntp.org"
#define API_NTP_SERVER_PORT        123
#define API_NTP_TIMEOUT_MS         5000

namespace logger {

struct MeasurementRecord {
    uint64_t timestamp;
    std::array<uint16_t, NUM_CHANNELS> counters;
};

bool api_get_wifi_timestamp(uint64_t& out_epoch);
bool api_upload_records(const MeasurementRecord* records,
                        size_t count,
                        const char* device_id,
                        uint32_t error_flags,
                        const char* push_url,
                        const char* auth_token);

const SntpDiagState& api_last_sntp_diag();
const HttpDiagState& api_last_http_diag();
bool api_probe_tcp(const char* push_url,
                   char* out_ip,
                   size_t ip_cap,
                   int& out_lwip_err,
                   uint32_t& out_rtt_ms);

} // namespace logger
