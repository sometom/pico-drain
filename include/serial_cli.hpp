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

const char* format_israel_time(uint64_t utc_epoch, char* buf, size_t cap);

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
    ~SerialCli();

    void begin();
    void poll();
    void show_prompt();

private:
    enum class Mode {
        Command,
        DeviceId,
        WifiSsid,
        WifiPass,
        ApiUrl,
        ApiToken
    };

    enum class EscState {
        None,
        Esc,
        Csi
    };

    static void on_pre_log(void* ctx);
    static void on_post_log(void* ctx);

    void handle_line(char* line);
    void print_help(const char* topic = nullptr) const;
    void print_status() const;
    void print_debug() const;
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

    Mode     mode_                     = Mode::Command;
    EscState esc_state_                = EscState::None;
    bool     prev_logs_                = true;
    bool     last_was_cr_              = false;
    bool     line_overflow_            = false;
    bool     prompt_visible_           = false;
    bool     reprint_after_log_        = false;
    char                 line_buf_[512]{};
    size_t               line_len_                 = 0;
    char                 temp_buf_[RuntimeConfig::MAX_URL_LEN + 1]{};
    mutable StoredRecord print_recs_[32]{};
};

} // namespace logger
