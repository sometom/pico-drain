#include "wifi_manager.hpp"
#include "api.h"
#include "config.hpp"
#include "log.hpp"
#include "runtime_config.hpp"

#include "lwip/dns.h"
#include "lwip/ip4_addr.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"

#include <cstdio>

namespace logger {

namespace {

const char* cyw43_link_label(int link) {
    switch (link) {
        case CYW43_LINK_DOWN:    return "DOWN";
        case CYW43_LINK_JOIN:    return "JOINING";
        case CYW43_LINK_NOIP:    return "NO_IP (awaiting DHCP)";
        case CYW43_LINK_UP:      return "UP";
        case CYW43_LINK_FAIL:    return "FAIL";
        case CYW43_LINK_NONET:   return "SSID_NOT_FOUND";
        case CYW43_LINK_BADAUTH: return "BAD_AUTH (wrong password)";
        default:                 return "UNKNOWN";
    }
}

} // namespace

bool WifiManager::init(const RuntimeConfig* config) {
    config_ = config;
    if (cyw43_arch_init_with_country(API_WIFI_COUNTRY) != 0) {
        log_line("WIFI", "CYW43 init failed");
        return false;
    }
    cyw43_arch_enable_sta_mode();
    initialized_ = true;
    state_ = State::Disconnected;
    next_retry_ms_ = 0;
    backoff_ms_ = WIFI_RETRY_BASE_MS;
    const char* ssid = config_ ? config_->wifi_ssid() : API_WIFI_SSID;
    log_line("WIFI", "STA initialized (SSID=%s)", ssid);
    return true;
}

bool WifiManager::is_connected() const {
    if (!initialized_) return false;
    return cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA) == CYW43_LINK_UP;
}

const char* WifiManager::state_name() const {
    if (!initialized_) return "uninitialized";
    switch (state_) {
        case State::Connected:    return "connected";
        case State::Connecting:   return "connecting";
        case State::Disconnected: return "disconnected";
    }
    return "unknown";
}

void WifiManager::get_status(WifiStatusInfo& out) const {
    out = WifiStatusInfo{};
    out.initialized = initialized_;
    out.state_name  = state_name();
    out.backoff_ms  = backoff_ms_;

    if (!initialized_) return;

    const uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    out.link_code = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
    out.link_name = cyw43_link_label(out.link_code);
    out.connected = (out.link_code == CYW43_LINK_UP);

    if (out.connected) {
        cyw43_arch_lwip_begin();
        if (netif_default) {
            ip4addr_ntoa_r(netif_ip4_addr(netif_default), out.ip_str, sizeof(out.ip_str));
            ip4addr_ntoa_r(netif_ip4_netmask(netif_default), out.netmask_str, sizeof(out.netmask_str));
            ip4addr_ntoa_r(netif_ip4_gw(netif_default), out.gw_str, sizeof(out.gw_str));
        }
        const ip_addr_t* dns0 = dns_getserver(0);
        if (dns0) {
            ipaddr_ntoa_r(dns0, out.dns_str, sizeof(out.dns_str));
        }
        cyw43_arch_lwip_end();

        int32_t rssi = 0;
        if (cyw43_wifi_get_rssi(&cyw43_state, &rssi) == 0) {
            out.rssi_dbm = rssi;
            out.has_rssi = true;
        }
    } else if (state_ == State::Disconnected && next_retry_ms_ > now_ms) {
        out.retry_in_ms = next_retry_ms_ - now_ms;
    }
}

void WifiManager::request_reconnect() {
    if (!initialized_) return;
    cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
    state_ = State::Disconnected;
    next_retry_ms_ = 0;
    backoff_ms_ = WIFI_RETRY_BASE_MS;
    const char* ssid = config_ ? config_->wifi_ssid() : API_WIFI_SSID;
    log_line("WIFI", "Reconnect requested (SSID=%s)", ssid);
}

void WifiManager::poll() {
    if (!initialized_) return;

    const uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    const int link = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
    const char* ssid = config_ ? config_->wifi_ssid() : API_WIFI_SSID;
    const char* pass = config_ ? config_->wifi_password() : API_WIFI_PASSWORD;

    if (link == CYW43_LINK_UP) {
        if (state_ != State::Connected) {
            log_line("WIFI", "Connected to %s (link up)", ssid);
        }
        state_ = State::Connected;
        backoff_ms_ = WIFI_RETRY_BASE_MS;
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, 1);
        return;
    }

    cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, (now_ms / 500) % 2);

    if (state_ == State::Connected) {
        log_line("WIFI", "Link lost; retrying in 1000 ms");
        state_ = State::Disconnected;
        next_retry_ms_ = now_ms + 1000;
    }

    if (state_ == State::Connecting) {
        if (link < 0 || (now_ms - attempt_start_ms_) >= WIFI_CONNECT_TIMEOUT_MS) {
            log_line("WIFI", "Connect failed (link=%d); retrying in %lu ms",
                     link, static_cast<unsigned long>(backoff_ms_));
            state_ = State::Disconnected;
            next_retry_ms_ = now_ms + backoff_ms_;
            backoff_ms_ = (backoff_ms_ * 2 > WIFI_RETRY_MAX_MS) ? WIFI_RETRY_MAX_MS : (backoff_ms_ * 2);
        }
        return;
    }

    if (now_ms >= next_retry_ms_) {
        const uint32_t auth = (pass && pass[0] != '\0') ? CYW43_AUTH_WPA2_AES_PSK : CYW43_AUTH_OPEN;
        const int rc = cyw43_arch_wifi_connect_async(ssid, pass, auth);
        if (rc == 0) {
            log_line("WIFI", "Connecting to %s...", ssid);
            state_ = State::Connecting;
            attempt_start_ms_ = now_ms;
        } else {
            log_line("WIFI", "Async connect error (%d); retrying in %lu ms",
                     rc, static_cast<unsigned long>(backoff_ms_));
            next_retry_ms_ = now_ms + backoff_ms_;
        }
    }
}

} // namespace logger
