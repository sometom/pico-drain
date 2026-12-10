/**
 * @file serial_cli.hpp
 * @brief Non-blocking Core 0 USB CDC interactive configuration and diagnostics command-line interface.
 */
#pragma once

#include "logger_service.hpp"
#include "rtc_manager.hpp"
#include "runtime_config.hpp"
#include "storage.hpp"
#include "wifi_manager.hpp"

#include <cstddef>
#include <cstdint>

namespace logger {

class SerialCli {
public:
    SerialCli(RuntimeConfig& config,
              FlashStorage& storage,
              RtcManager& rtc,
              WifiManager& wifi,
              LoggerService& service)
        : config_(config),
          storage_(storage),
          rtc_(rtc),
          wifi_(wifi),
          service_(service) {}

    void poll();

private:
    enum class Mode {
        Command,
        DeviceId,
        WifiSsid,
        WifiPass,
        ApiUrl,
        ApiToken
    };

    void handle_line(char* line);
    void print_help(const char* topic = nullptr) const;
    void print_status() const;
    void print_config() const;
    void print_wifi_state() const;
    void print_data(size_t limit) const;
    void print_rtc() const;
    void enter_prompt(Mode mode, const char* prompt_text);
    void exit_prompt();

    RuntimeConfig& config_;
    FlashStorage&  storage_;
    RtcManager&    rtc_;
    WifiManager&   wifi_;
    LoggerService& service_;

    Mode   mode_         = Mode::Command;
    bool   prev_logs_    = true;
    bool   last_was_cr_  = false;
    char   line_buf_[256]{};
    size_t line_len_     = 0;
    char   temp_buf_[RuntimeConfig::MAX_URL_LEN + 1]{};
};

} // namespace logger
