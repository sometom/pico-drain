#include "wifi_manager.hpp"
#include "api.h"
#include "config.hpp"

#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"

namespace logger {

bool WifiManager::init() {
    if (cyw43_arch_init_with_country(API_WIFI_COUNTRY) != 0) {
        return false;
    }
    cyw43_arch_enable_sta_mode();
    initialized_ = true;
    state_ = State::Disconnected;
    next_retry_ms_ = 0;
    backoff_ms_ = WIFI_RETRY_BASE_MS;
    return true;
}

bool WifiManager::is_connected() const {
    if (!initialized_) return false;
    return cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA) == CYW43_LINK_UP;
}

void WifiManager::poll() {
    if (!initialized_) return;

    const uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    const int link = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);

    if (link == CYW43_LINK_UP) {
        state_ = State::Connected;
        backoff_ms_ = WIFI_RETRY_BASE_MS;
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, 1);
        return;
    }

    cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, (now_ms / 500) % 2);

    if (state_ == State::Connected) {
        state_ = State::Disconnected;
        next_retry_ms_ = now_ms + 1000;
    }

    if (state_ == State::Connecting) {
        if (link < 0 || (now_ms - attempt_start_ms_) >= WIFI_CONNECT_TIMEOUT_MS) {
            state_ = State::Disconnected;
            next_retry_ms_ = now_ms + backoff_ms_;
            backoff_ms_ = (backoff_ms_ * 2 > WIFI_RETRY_MAX_MS) ? WIFI_RETRY_MAX_MS : (backoff_ms_ * 2);
        }
        return;
    }

    if (now_ms >= next_retry_ms_) {
        const int rc = cyw43_arch_wifi_connect_async(
            API_WIFI_SSID, API_WIFI_PASSWORD, CYW43_AUTH_WPA2_AES_PSK);
        if (rc == 0) {
            state_ = State::Connecting;
            attempt_start_ms_ = now_ms;
        } else {
            next_retry_ms_ = now_ms + backoff_ms_;
        }
    }
}

} // namespace logger
