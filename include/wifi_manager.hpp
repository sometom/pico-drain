/**
 * @file wifi_manager.hpp
 * @brief Non-blocking CYW43439 Wi-Fi connection state machine with exponential retry backoff and RSSI/IP reporting.
 */
#pragma once

#include <cstdint>

namespace logger {

class RuntimeConfig;

struct WifiStatusInfo {
    bool        initialized    = false;
    bool        connected      = false;
    const char* state_name     = "uninitialized";
    const char* link_name      = "unknown";
    int         link_code      = 0;
    int32_t     rssi_dbm       = 0;
    bool        has_rssi       = false;
    char        ip_str[16]     = "0.0.0.0";
    char        netmask_str[16] = "0.0.0.0";
    char        gw_str[16]     = "0.0.0.0";
    char        dns_str[40]    = "0.0.0.0";
    uint32_t    retry_in_ms    = 0;
    uint32_t    backoff_ms     = 0;
};

class WifiManager {
public:
    bool init(const RuntimeConfig* config);
    void poll();
    void request_reconnect();
    bool is_connected() const;
    const char* state_name() const;
    void get_status(WifiStatusInfo& out) const;

private:
    enum class State {
        Disconnected,
        Connecting,
        Connected
    };

    const RuntimeConfig* config_           = nullptr;
    State                state_            = State::Disconnected;
    uint32_t             attempt_start_ms_ = 0;
    uint32_t             next_retry_ms_    = 0;
    uint32_t             backoff_ms_       = 5000;
    bool                 initialized_      = false;
};

} // namespace logger
