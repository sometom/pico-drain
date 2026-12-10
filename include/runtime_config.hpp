/**
 * @file runtime_config.hpp
 * @brief URL parser and CRC32-protected Flash runtime configuration store (device ID, interval, Wi-Fi, push URL/token).
 */
#pragma once

#include "config.hpp"
#include <cstddef>
#include <cstdint>

namespace logger {

struct ParsedUrl {
    bool     use_tls = true;
    uint16_t port    = 443;
    char     host[128]{};
    char     path[192]{};
};

bool parse_url(const char* url, ParsedUrl& out);

class RuntimeConfig {
public:
    static constexpr size_t   MAX_DEVICE_ID_LEN = 63;
    static constexpr size_t   MAX_SSID_LEN      = 32;
    static constexpr size_t   MAX_PASS_LEN      = 64;
    static constexpr size_t   MAX_URL_LEN       = 191;
    static constexpr size_t   MAX_TOKEN_LEN     = 127;
    static constexpr uint32_t MIN_INTERVAL_SEC  = 10;
    static constexpr uint32_t MAX_INTERVAL_SEC  = 86400;

    void init();

    bool set_device_id(const char* device_id);
    bool set_interval_seconds(uint32_t interval_sec);
    bool set_wifi(const char* ssid, const char* password);
    bool set_api(const char* push_url, const char* auth_token);
    bool clear_to_defaults();

    const char* device_id() const { return device_id_; }
    uint32_t interval_seconds() const { return interval_seconds_; }
    const char* wifi_ssid() const { return wifi_ssid_; }
    const char* wifi_password() const { return wifi_password_; }
    const char* push_url() const { return push_url_; }
    const char* api_token() const { return api_token_; }
    bool is_from_flash() const { return from_flash_; }

private:
    bool save_to_flash();
    void load_defaults();

    uint32_t interval_seconds_ = DIFF_SECONDS;
    char device_id_[MAX_DEVICE_ID_LEN + 1]{};
    char wifi_ssid_[MAX_SSID_LEN + 1]{};
    char wifi_password_[MAX_PASS_LEN + 1]{};
    char push_url_[MAX_URL_LEN + 1]{};
    char api_token_[MAX_TOKEN_LEN + 1]{};
    bool from_flash_ = false;
};

} // namespace logger
