#include "serial_cli.hpp"
#include "api.h"
#include "config.hpp"
#include "diag.hpp"
#include "error_flags.hpp"
#include "log.hpp"
#include "pulse_counter.hpp"

#include "hardware/structs/watchdog.h"
#include "hardware/timer.h"
#include "hardware/watchdog.h"
#include "pico/stdlib.h"

#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace logger {

namespace {

char* skip_ws(char* s) {
    while (*s && std::isspace(static_cast<unsigned char>(*s))) ++s;
    return s;
}

char* trim_ws(char* s) {
    s = skip_ws(s);
    size_t len = std::strlen(s);
    while (len > 0 && std::isspace(static_cast<unsigned char>(s[len - 1]))) {
        s[--len] = '\0';
    }
    return s;
}

char* next_token(char*& cursor) {
    char* tok = skip_ws(cursor);
    if (*tok == '\0') {
        cursor = tok;
        return nullptr;
    }
    char* p = tok;
    while (*p && !std::isspace(static_cast<unsigned char>(*p))) ++p;
    if (*p != '\0') {
        *p = '\0';
        cursor = p + 1;
    } else {
        cursor = p;
    }
    return tok;
}

bool is_cancel_keyword(const char* s) {
    if (!s) return false;
    while (*s && std::isspace(static_cast<unsigned char>(*s))) ++s;
    if (std::strncmp(s, ".cancel", 7) != 0) return false;
    s += 7;
    while (*s) {
        if (!std::isspace(static_cast<unsigned char>(*s))) return false;
        ++s;
    }
    return true;
}

bool parse_strict_u64(const char* arg, uint64_t& out) {
    if (!arg || arg[0] == '\0') return false;
    for (const char* p = arg; *p; ++p) {
        if (!std::isdigit(static_cast<unsigned char>(*p))) return false;
    }
    char* endptr = nullptr;
    errno = 0;
    const unsigned long long val = std::strtoull(arg, &endptr, 10);
    if (errno == ERANGE || !endptr || *endptr != '\0') return false;
    out = static_cast<uint64_t>(val);
    return true;
}

const char* mask_secret(const char* s) {
    return (s && s[0] != '\0') ? "********" : "<empty>";
}

int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= (m <= 2);
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? static_cast<unsigned>(-3) : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

void civil_from_days(int64_t z, int& out_y, unsigned& out_m, unsigned& out_d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t y = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    out_d = doy - (153 * mp + 2) / 5 + 1;
    out_m = mp + (mp < 10 ? 3 : static_cast<unsigned>(-9));
    out_y = static_cast<int>(y + (out_m <= 2));
}

int weekday_sun0(int64_t days_since_epoch) {
    const int64_t w = (days_since_epoch + 4) % 7;
    return static_cast<int>(w < 0 ? w + 7 : w);
}

bool is_israel_dst_utc(uint64_t utc_epoch) {
    const int64_t utc_days = static_cast<int64_t>(utc_epoch / 86400ULL);
    int year = 0;
    unsigned month = 0, day = 0;
    civil_from_days(utc_days, year, month, day);
    if (year < 2013) return false;

    // Israel DST: starts 02:00 IST (00:00 UTC) Friday before last Sunday of March;
    // ends 02:00 IDT (23:00 UTC Saturday) before last Sunday of October.
    const int64_t mar31_days = days_from_civil(year, 3, 31);
    const int start_day_mar = (31 - weekday_sun0(mar31_days)) - 2;
    const int64_t dst_start_utc =
        days_from_civil(year, 3, static_cast<unsigned>(start_day_mar)) * 86400LL;

    const int64_t oct31_days = days_from_civil(year, 10, 31);
    const int last_sun_oct = 31 - weekday_sun0(oct31_days);
    const int64_t dst_end_utc =
        days_from_civil(year, 10, static_cast<unsigned>(last_sun_oct)) * 86400LL - 3600LL;

    const int64_t t = static_cast<int64_t>(utc_epoch);
    return t >= dst_start_utc && t < dst_end_utc;
}

} // namespace

const char* format_israel_time(uint64_t utc_epoch, char* buf, size_t cap) {
    if (!buf || cap == 0) return "";
    const bool dst = is_israel_dst_utc(utc_epoch);
    const uint64_t local_epoch = utc_epoch + (dst ? 10800ULL : 7200ULL);
    const int64_t local_days = static_cast<int64_t>(local_epoch / 86400ULL);
    const uint32_t rem = static_cast<uint32_t>(local_epoch % 86400ULL);

    int y = 0;
    unsigned m = 0, d = 0;
    civil_from_days(local_days, y, m, d);
    const unsigned hh = static_cast<unsigned>(rem / 3600U);
    const unsigned mm = static_cast<unsigned>((rem % 3600U) / 60U);
    const unsigned ss = static_cast<unsigned>(rem % 60U);

    std::snprintf(buf, cap, "%04d-%02u-%02u %02u:%02u:%02u %s",
                  y, m, d, hh, mm, ss, dst ? "IDT" : "IST");
    return buf;
}

SerialCli::~SerialCli() {
    if (g_log_hook_ctx == this) {
        g_pre_log_hook  = nullptr;
        g_post_log_hook = nullptr;
        g_log_hook_ctx  = nullptr;
    }
}

void SerialCli::begin() {
    g_log_hook_ctx  = this;
    g_pre_log_hook  = &SerialCli::on_pre_log;
    g_post_log_hook = &SerialCli::on_post_log;
    show_prompt();
}

void SerialCli::on_pre_log(void* ctx) {
    auto* self = static_cast<SerialCli*>(ctx);
    if (!self || !self->prompt_visible_) return;
    std::putchar('\n');
    std::fflush(stdout);
    self->prompt_visible_    = false;
    self->reprint_after_log_ = true;
}

void SerialCli::on_post_log(void* ctx) {
    auto* self = static_cast<SerialCli*>(ctx);
    if (!self || !self->reprint_after_log_) return;
    self->reprint_after_log_ = false;
    self->show_prompt();
}

void SerialCli::show_prompt() {
    if (mode_ != Mode::Command || prompt_visible_) return;
    std::printf("> ");
    for (size_t i = 0; i < line_len_; ++i) {
        std::putchar(line_buf_[i]);
    }
    std::fflush(stdout);
    prompt_visible_ = true;
}

void SerialCli::enter_prompt(Mode mode, const char* prompt_text) {
    if (mode_ == Mode::Command) {
        prev_logs_ = logs_enabled();
        set_logs_enabled(false);
    }
    mode_           = mode;
    prompt_visible_ = false;
    std::printf("%s", prompt_text);
    std::fflush(stdout);
}

void SerialCli::exit_prompt() {
    mode_        = Mode::Command;
    temp_buf_[0] = '\0';
    set_logs_enabled(prev_logs_);
    show_prompt();
}

void SerialCli::poll() {
    for (int iter = 0; iter < 64; ++iter) {
        const int ch = getchar_timeout_us(0);
        if (ch == PICO_ERROR_TIMEOUT) break;

        if (esc_state_ == EscState::Esc) {
            esc_state_ = (ch == '[') ? EscState::Csi : EscState::None;
            continue;
        }
        if (esc_state_ == EscState::Csi) {
            if (ch >= 0x40 && ch <= 0x7E) {
                esc_state_ = EscState::None;
            }
            continue;
        }
        if (ch == 0x1B) {
            esc_state_ = EscState::Esc;
            continue;
        }

        if (ch == 0x03) { // Ctrl+C cancels interactive prompt or current line
            line_len_      = 0;
            line_overflow_ = false;
            prompt_visible_ = false;
            if (mode_ != Mode::Command) {
                std::printf("^C\nCancelled.\n");
                exit_prompt();
            } else {
                std::printf("^C\n");
                show_prompt();
            }
            std::fflush(stdout);
            last_was_cr_ = false;
            continue;
        }

        if (ch == '\n' && last_was_cr_) {
            last_was_cr_ = false;
            continue;
        }
        last_was_cr_ = (ch == '\r');

        if (ch == '\r' || ch == '\n') {
            std::putchar('\n');
            std::fflush(stdout);
            prompt_visible_ = false;
            if (line_overflow_) {
                line_len_      = 0;
                line_overflow_ = false;
                std::printf("Error: Input line too long (max %zu chars).\n", sizeof(line_buf_) - 1);
                if (mode_ != Mode::Command) {
                    exit_prompt();
                } else {
                    show_prompt();
                }
                continue;
            }
            line_buf_[line_len_] = '\0';
            line_len_ = 0;
            handle_line(line_buf_);
            if (mode_ == Mode::Command) {
                show_prompt();
            }
            continue;
        }

        if (ch == '\b' || ch == 0x7F) {
            if (line_overflow_) {
                line_overflow_ = false;
                continue;
            }
            if (line_len_ > 0) {
                --line_len_;
                std::printf("\b \b");
                std::fflush(stdout);
            }
            continue;
        }

        if (ch >= 0x20 && ch < 0x7F) {
            if (line_len_ + 1 < sizeof(line_buf_)) {
                line_buf_[line_len_++] = static_cast<char>(ch);
                if (mode_ == Mode::WifiPass || mode_ == Mode::ApiToken) {
                    std::putchar('*');
                } else {
                    std::putchar(ch);
                }
                std::fflush(stdout);
            } else {
                line_overflow_ = true;
            }
        }
    }
}

void SerialCli::handle_line(char* raw_line) {
    if (mode_ == Mode::DeviceId) {
        char* id = trim_ws(raw_line);
        if (id[0] == '\0' || std::strcmp(id, ".cancel") == 0) {
            std::printf("Device ID setup cancelled.\n");
            exit_prompt();
            return;
        }
        if (config_.set_device_id(id)) {
            std::printf("Saved Device ID '%s' to Flash.\n", config_.device_id());
        } else {
            std::printf("Error: Invalid Device ID (1..%zu non-space printable chars, no quotes).\n",
                        RuntimeConfig::MAX_DEVICE_ID_LEN);
        }
        exit_prompt();
        return;
    }

    if (mode_ == Mode::WifiSsid) {
        char* ssid = trim_ws(raw_line);
        if (ssid[0] == '\0' || std::strcmp(ssid, ".cancel") == 0) {
            std::printf("Wi-Fi setup cancelled.\n");
            exit_prompt();
            return;
        }
        if (std::strlen(ssid) > RuntimeConfig::MAX_SSID_LEN) {
            std::printf("Error: SSID exceeds %zu characters.\n", RuntimeConfig::MAX_SSID_LEN);
            exit_prompt();
            return;
        }
        std::snprintf(temp_buf_, sizeof(temp_buf_), "%s", ssid);
        enter_prompt(Mode::WifiPass, "Enter Wi-Fi Password (leave empty for open network, .cancel to abort): ");
        return;
    }

    if (mode_ == Mode::WifiPass) {
        if (is_cancel_keyword(raw_line)) {
            std::printf("Wi-Fi setup cancelled.\n");
            exit_prompt();
            return;
        }
        if (std::strlen(raw_line) > RuntimeConfig::MAX_PASS_LEN) {
            std::printf("Error: Password exceeds %zu characters.\n", RuntimeConfig::MAX_PASS_LEN);
            exit_prompt();
            return;
        }
        if (config_.set_wifi(temp_buf_, raw_line)) {
            std::printf("Saved Wi-Fi SSID '%s' to Flash. Reconnecting...\n", config_.wifi_ssid());
            wifi_.request_reconnect();
        } else {
            std::printf("Error: Failed to save Wi-Fi credentials.\n");
        }
        exit_prompt();
        return;
    }

    if (mode_ == Mode::ApiUrl) {
        char* url = trim_ws(raw_line);
        if (url[0] == '\0' || std::strcmp(url, ".cancel") == 0) {
            std::printf("API setup cancelled.\n");
            exit_prompt();
            return;
        }
        ParsedUrl parsed{};
        if (!parse_url(url, parsed)) {
            std::printf("Error: Invalid URL (must start with https:// or http://, max %zu chars).\n",
                        RuntimeConfig::MAX_URL_LEN);
            exit_prompt();
            return;
        }
        std::snprintf(temp_buf_, sizeof(temp_buf_), "%s", url);
        enter_prompt(Mode::ApiToken, "Enter API Bearer Token (leave empty if none, .cancel to abort): ");
        return;
    }

    if (mode_ == Mode::ApiToken) {
        char* token = trim_ws(raw_line);
        if (std::strcmp(token, ".cancel") == 0) {
            std::printf("API setup cancelled.\n");
            exit_prompt();
            return;
        }
        if (std::strlen(token) > RuntimeConfig::MAX_TOKEN_LEN) {
            std::printf("Error: Token exceeds %zu characters.\n", RuntimeConfig::MAX_TOKEN_LEN);
            exit_prompt();
            return;
        }
        if (config_.set_api(temp_buf_, token)) {
            std::printf("Saved Push URL '%s' to Flash.\n", config_.push_url());
        } else {
            std::printf("Error: Failed to save API config.\n");
        }
        exit_prompt();
        return;
    }

    char* trimmed = trim_ws(raw_line);
    if (trimmed[0] == '\0') return;

    char* cursor = trimmed;
    char* verb = next_token(cursor);
    if (!verb) return;

    if (std::strcmp(verb, "help") == 0 || std::strcmp(verb, "?") == 0) {
        char* topic = next_token(cursor);
        print_help(topic);
    } else if (std::strcmp(verb, "status") == 0 || std::strcmp(verb, "debug") == 0) {
        if (next_token(cursor)) {
            std::printf("Error: Usage '%s'.\n", verb);
        } else {
            print_status();
        }
    } else if (std::strcmp(verb, "config") == 0) {
        char* sub = next_token(cursor);
        if (!sub) {
            print_status();
        } else if (std::strcmp(sub, "clear") == 0 && !next_token(cursor)) {
            config_.clear_to_defaults();
            pulse_counter_set_interval_seconds(config_.interval_seconds());
            std::printf("Runtime config cleared; reverted to compiled defaults.\n");
            wifi_.request_reconnect();
        } else {
            std::printf("Error: Usage 'config' or 'config clear'.\n");
        }
    } else if (std::strcmp(verb, "device") == 0) {
        char* sub = next_token(cursor);
        if (sub && std::strcmp(sub, "set") == 0) {
            char* id = skip_ws(cursor);
            if (id[0] == '\0') {
                enter_prompt(Mode::DeviceId, "Enter Device ID (.cancel to abort): ");
            } else if (config_.set_device_id(id)) {
                std::printf("Saved Device ID '%s' to Flash.\n", config_.device_id());
            } else {
                std::printf("Error: Invalid Device ID (1..%zu non-space printable chars, no quotes).\n",
                            RuntimeConfig::MAX_DEVICE_ID_LEN);
            }
        } else {
            std::printf("Error: Usage 'device set [id]'.\n");
        }
    } else if (std::strcmp(verb, "interval") == 0) {
        char* sub = next_token(cursor);
        if (sub && std::strcmp(sub, "set") == 0) {
            char* arg = next_token(cursor);
            uint64_t val = 0;
            if (!arg || next_token(cursor) || !parse_strict_u64(arg, val) ||
                val < RuntimeConfig::MIN_INTERVAL_SEC || val > RuntimeConfig::MAX_INTERVAL_SEC) {
                std::printf("Error: Interval must be %lu..%lu seconds (e.g. 'interval set 360').\n",
                            static_cast<unsigned long>(RuntimeConfig::MIN_INTERVAL_SEC),
                            static_cast<unsigned long>(RuntimeConfig::MAX_INTERVAL_SEC));
            } else if (config_.set_interval_seconds(static_cast<uint32_t>(val))) {
                pulse_counter_set_interval_seconds(config_.interval_seconds());
                std::printf("Saved interval %lu s to Flash and updated Core 1 timer.\n",
                            static_cast<unsigned long>(config_.interval_seconds()));
            } else {
                std::printf("Error: Failed to save interval.\n");
            }
        } else {
            std::printf("Error: Usage 'interval set <sec>'.\n");
        }
    } else if (std::strcmp(verb, "wifi") == 0) {
        char* sub = next_token(cursor);
        if (sub && std::strcmp(sub, "reconnect") == 0 && !next_token(cursor)) {
            wifi_.request_reconnect();
            std::printf("Wi-Fi reconnect triggered.\n");
        } else if (sub && std::strcmp(sub, "state") == 0 && !next_token(cursor)) {
            print_wifi_state();
        } else if (sub && std::strcmp(sub, "set") == 0) {
            char* ssid = next_token(cursor);
            if (!ssid) {
                enter_prompt(Mode::WifiSsid, "Enter Wi-Fi SSID (.cancel to abort): ");
            } else {
                char* pass = skip_ws(cursor);
                if (pass[0] == '\0') {
                    if (config_.set_wifi(ssid, "")) {
                        std::printf("Saved open Wi-Fi SSID '%s' to Flash. Reconnecting...\n",
                                    config_.wifi_ssid());
                        wifi_.request_reconnect();
                    } else {
                        std::printf("Usage: wifi set <ssid> <password> (or run 'wifi set' interactively)\n");
                    }
                } else if (config_.set_wifi(ssid, pass)) {
                    std::printf("Saved Wi-Fi SSID '%s' to Flash. Reconnecting...\n", config_.wifi_ssid());
                    wifi_.request_reconnect();
                } else {
                    std::printf("Error: Invalid SSID or password length.\n");
                }
            }
        } else {
            std::printf("Error: Usage 'wifi set [<ssid> [pass]]', 'wifi state', or 'wifi reconnect'.\n");
        }
    } else if (std::strcmp(verb, "api") == 0) {
        char* sub = next_token(cursor);
        if (sub && std::strcmp(sub, "set") == 0) {
            char* url = next_token(cursor);
            if (!url) {
                enter_prompt(Mode::ApiUrl, "Enter Push URL (https:// or http://, .cancel to abort): ");
            } else {
                char* token = skip_ws(cursor);
                if (config_.set_api(url, token)) {
                    std::printf("Saved Push URL '%s' to Flash.\n", config_.push_url());
                } else {
                    std::printf("Error: Invalid URL or token length.\n");
                }
            }
        } else {
            std::printf("Error: Usage 'api set [<url> [token]]'.\n");
        }
    } else if (std::strcmp(verb, "data") == 0) {
        char* sub = next_token(cursor);
        if (!sub) {
            print_data(10);
        } else if (std::strcmp(sub, "clear") == 0) {
            char* confirm = next_token(cursor);
            if (confirm && std::strcmp(confirm, "CONFIRM") == 0 && !next_token(cursor)) {
                std::printf("Erasing stored measurements (CLI paused until done)...\n");
                std::fflush(stdout);
                watchdog_update();
                storage_.clear_all();
                std::printf("Flash measurement storage cleared (pending=0).\n");
            } else {
                std::printf("Confirmation required. Run: data clear CONFIRM\n");
            }
        } else {
            uint64_t n = 0;
            if (next_token(cursor) || !parse_strict_u64(sub, n) || n < 1 || n > 32) {
                std::printf("Error: Usage 'data [1..32]' or 'data clear CONFIRM'.\n");
            } else {
                print_data(static_cast<size_t>(n));
            }
        }
    } else if (std::strcmp(verb, "sync") == 0) {
        if (next_token(cursor)) {
            std::printf("Error: Usage 'sync'.\n");
        } else if (!wifi_.is_connected()) {
            std::printf("Clock sync FAILED: Wi-Fi is not connected.\n");
        } else {
            std::printf("Syncing all clocks to SNTP (%s:%u; CLI paused until done)...\n",
                        API_NTP_SERVER_HOST,
                        static_cast<unsigned>(API_NTP_SERVER_PORT));
            std::fflush(stdout);
            uint64_t epoch = 0;
            if (!api_get_wifi_timestamp(epoch)) {
                std::printf("Clock sync FAILED: SNTP query failed (check internet / UDP %u).\n",
                            static_cast<unsigned>(API_NTP_SERVER_PORT));
            } else {
                rtc_.sync_from_network(epoch, true);
                uint64_t ds_epoch = 0;
                bool ds_osf = false;
                const bool ds_ok = rtc_.read_ds3231_raw(ds_epoch, ds_osf);
                const uint64_t aon_epoch = rtc_.read_aon_epoch();
                char il_buf[32];
                format_israel_time(epoch, il_buf, sizeof(il_buf));
                if (ds_ok && !ds_osf) {
                    std::printf("Sync SUCCESS: all clocks synced to SNTP epoch=%llu (%s) (DS3231=%llu, AON=%llu).\n",
                                static_cast<unsigned long long>(epoch),
                                il_buf,
                                static_cast<unsigned long long>(ds_epoch),
                                static_cast<unsigned long long>(aon_epoch));
                } else if (ds_ok && ds_osf) {
                    std::printf("Sync PARTIAL: SNTP epoch=%llu (%s) synced AON=%llu, but DS3231 write failed (OSF still set).\n",
                                static_cast<unsigned long long>(epoch),
                                il_buf,
                                static_cast<unsigned long long>(aon_epoch));
                } else {
                    std::printf("Sync PARTIAL (AON only): SNTP epoch=%llu (%s) (AON=%llu; DS3231 not responding on I2C0).\n",
                                static_cast<unsigned long long>(epoch),
                                il_buf,
                                static_cast<unsigned long long>(aon_epoch));
                }
            }
        }
    } else if (std::strcmp(verb, "rtc") == 0) {
        char* sub = next_token(cursor);
        if (!sub) {
            print_rtc();
        } else if (std::strcmp(sub, "sync") == 0) {
            std::printf("Moved: use 'sync' to sync all clocks to SNTP.\n");
        } else if (std::strcmp(sub, "set") == 0) {
            char* arg = next_token(cursor);
            uint64_t epoch = 0;
            if (!arg || next_token(cursor) || !parse_strict_u64(arg, epoch) ||
                !rtc_.set_manual_epoch(epoch)) {
                std::printf("Error: Epoch must be a positive integer > 0 (e.g. 'rtc set 1733501000').\n");
            } else {
                char il_buf[32];
                std::printf("DS3231 & AON manually set to epoch=%llu (%s).\n",
                            static_cast<unsigned long long>(epoch),
                            format_israel_time(epoch, il_buf, sizeof(il_buf)));
            }
        } else {
            std::printf("Error: Usage 'rtc' or 'rtc set <epoch>' (use 'sync' to sync all clocks to SNTP).\n");
        }
    } else if (std::strcmp(verb, "push") == 0) {
        char* sub = next_token(cursor);
        if (!sub) {
            std::array<uint16_t, NUM_CHANNELS> snap{};
            pulse_counter_snapshot_and_reset(snap);
            const uint64_t now_us = time_us_64();
            char counts_buf[96];
            std::printf("Manual snapshot: Ch[0..15]=%s\n",
                        format_counters(snap, counts_buf, sizeof(counts_buf)));
            const uint32_t pending_before = storage_.pending_count();
            if (wifi_.is_connected()) {
                std::printf("Uploading snapshot (CLI paused until done)...\n");
                std::fflush(stdout);
                const bool ok = service_.upload_data(snap, now_us);
                const bool saved = (storage_.pending_count() > pending_before);
                std::printf("Manual push result: %s\n",
                            ok ? "UPLOADED (2xx)" : (saved ? "FAILED (saved to Flash)" : "FAILED (Flash full)"));
            } else {
                service_.store_data(snap, now_us);
                const bool saved = (storage_.pending_count() > pending_before);
                std::printf("%s (pending=%lu).\n",
                            saved ? "Wi-Fi offline: snapshot saved to Flash"
                                  : "Wi-Fi offline: Flash full, snapshot dropped",
                            static_cast<unsigned long>(storage_.pending_count()));
            }
        } else if (std::strcmp(sub, "backlog") == 0 && !next_token(cursor)) {
            if (!wifi_.is_connected()) {
                std::printf("Error: Wi-Fi is not connected.\n");
            } else if (storage_.pending_count() == 0) {
                std::printf("No backlog records stored in Flash.\n");
            } else {
                std::printf("Draining %lu queued record(s) (CLI paused until done)...\n",
                            static_cast<unsigned long>(storage_.pending_count()));
                std::fflush(stdout);
                size_t total = 0;
                while (storage_.pending_count() > 0) {
                    watchdog_update();
                    const size_t n = service_.flush_pending_storage();
                    if (n == 0) break;
                    total += n;
                }
                std::printf("Drained %zu record(s); remaining=%lu.\n",
                            total, static_cast<unsigned long>(storage_.pending_count()));
            }
        } else {
            std::printf("Error: Usage 'push' or 'push backlog'.\n");
        }
    } else if (std::strcmp(verb, "logs") == 0) {
        char* sub = next_token(cursor);
        if (sub && std::strcmp(sub, "on") == 0 && !next_token(cursor)) {
            set_logs_enabled(true);
            std::printf("Background logs enabled.\n");
        } else if (sub && std::strcmp(sub, "off") == 0 && !next_token(cursor)) {
            set_logs_enabled(false);
            std::printf("Background logs paused.\n");
        } else {
            std::printf("Error: Usage 'logs on' or 'logs off'.\n");
        }
    } else {
        std::printf("Unknown command '%s'. Type 'help' for commands.\n", verb);
    }
    std::fflush(stdout);
}

void SerialCli::print_help(const char* topic) const {
    if (topic && topic[0] != '\0') {
        if (std::strcmp(topic, "wifi") == 0) {
            std::printf(
                "=== Help: Wi-Fi Commands ===\n"
                "  wifi set                 Interactive prompt (recommended if SSID/pass has spaces).\n"
                "                           Masks password with '*'. Type .cancel or Ctrl+C to abort.\n"
                "  wifi set <ssid> <pass>   One-line WPA/WPA2 setup (no spaces in SSID).\n"
                "  wifi set <ssid>          One-line open network setup (empty password).\n"
                "  wifi state               Live CYW43 link state/code, IPv4, RSSI, retry timer.\n"
                "  wifi reconnect           Force an immediate disconnect/reconnect cycle.\n"
                "Example:\n"
                "  wifi set                 (then enter SSID and password when prompted)\n"
                "  wifi set FieldNet mypass123\n");
            return;
        }
        if (std::strcmp(topic, "api") == 0 ||
            std::strcmp(topic, "device") == 0 ||
            std::strcmp(topic, "interval") == 0) {
            std::printf(
                "=== Help: Device, Interval, Server API & Config ===\n"
                "  status | config | debug  Show full device config, diagnostics, network & GPIO report.\n"
                "  device set [id]          Set unique logger ID (1..%zu non-space chars, saved in Flash).\n"
                "  interval set <sec>       Set reporting interval (%lu..%lu s, default %lu s).\n"
                "  api set                  Interactive prompt for Push URL & optional Bearer token.\n"
                "                           Masks token with '*'. Type .cancel or Ctrl+C to abort.\n"
                "  api set <url> [token]    One-line setup; omit [token] if server needs no auth.\n"
                "  config clear             Erase Flash config sector & revert to compiled defaults.\n"
                "Notes:\n"
                "  - Push URL must start with https:// (TLS 1.2) or http:// (max %zu chars).\n"
                "  - Saving any setting never erases stored lysimeter measurements.\n"
                "Examples:\n"
                "  device set lys-plot-01\n"
                "  interval set 360\n"
                "  api set https://data.example.org/api/lysimeter my-secret-token\n",
                RuntimeConfig::MAX_DEVICE_ID_LEN,
                static_cast<unsigned long>(RuntimeConfig::MIN_INTERVAL_SEC),
                static_cast<unsigned long>(RuntimeConfig::MAX_INTERVAL_SEC),
                static_cast<unsigned long>(DIFF_SECONDS),
                RuntimeConfig::MAX_URL_LEN);
            return;
        }
        if (std::strcmp(topic, "data") == 0) {
            std::printf(
                "=== Help: Flash Measurement Queue ===\n"
                "  data                     Show the 10 oldest queued records waiting in Flash.\n"
                "  data <n>                 Show up to <n> oldest records (1..32). Example: data 25\n"
                "  data clear CONFIRM       Erase all queued measurements (keeps Wi-Fi/API config).\n"
                "Notes:\n"
                "  - Flash holds up to %lu intervals (~53 days at 6-min intervals).\n"
                "  - Records are cleared automatically after an HTTP 2xx upload.\n",
                static_cast<unsigned long>(STORAGE_CAPACITY));
            return;
        }
        if (std::strcmp(topic, "rtc") == 0 || std::strcmp(topic, "sync") == 0) {
            std::printf(
                "=== Help: Clock & Sync Commands ===\n"
                "  sync                     Query SNTP (UDP 123) over Wi-Fi and sync all clocks (DS3231 + AON).\n"
                "  rtc                      Show DS3231 status (0=OK,1=OSF,2=Unreach,3=Dis) & AON.\n"
                "  rtc set <epoch>          Set DS3231 & AON manually (Unix UTC seconds > 0).\n"
                "Example:\n"
                "  sync\n"
                "  rtc set 1733501000\n");
            return;
        }
        if (std::strcmp(topic, "push") == 0) {
            std::printf(
                "=== Help: Manual Push & Upload Commands ===\n"
                "  push                     Snapshot & reset live 16-ch counters now and POST immediately.\n"
                "                           If offline or upload fails, saves the snapshot to Flash.\n"
                "  push backlog             Upload all queued Flash records now (up to 16 per HTTPS POST).\n"
                "Note: Automatic intervals push every %lu s; backlog drains every 5 s when online.\n",
                static_cast<unsigned long>(config_.interval_seconds()));
            return;
        }
        if (std::strcmp(topic, "logs") == 0 ||
            std::strcmp(topic, "status") == 0 ||
            std::strcmp(topic, "debug") == 0 ||
            std::strcmp(topic, "config") == 0) {
            std::printf(
                "=== Help: Unified Status / Config / Debug & Serial Logs ===\n"
                "  status (or debug/config) Show all device config, WDT breadcrumbs, IP/GW/DNS, SNTP/TCP probes, I2C0 & GPIOs.\n"
                "  config clear             Erase Flash config sector & revert to compiled defaults.\n"
                "  logs off                 Pause background [TAG] log lines while typing commands.\n"
                "  logs on                  Resume background [TAG] log lines.\n"
                "Note: Interactive prompts (wifi set / api set) auto-pause logs until finished.\n");
            return;
        }
        std::printf("Unknown help topic '%s'. Showing all commands:\n\n", topic);
    }

    std::printf(
        "=== Lysimeter Logger USB Serial Console (115200 baud) ===\n"
        "How to use:\n"
        "  - Type a command at the '>' prompt and press Enter. Run 'logs off' to pause noisy logs.\n"
        "  - Use 'wifi set' or 'api set' without args for guided prompts (masks secrets).\n"
        "  - Press Ctrl+C (or type .cancel) anytime to abort an interactive prompt.\n"
        "  - Saving Wi-Fi or API settings only updates config Flash; data is preserved.\n\n");
    watchdog_update();

    std::printf(
        "Configuration (saved in Flash across reboots):\n"
        "  device set [id]     Set unique board Device ID (prompted if [id] omitted)\n"
        "  interval set <sec>  Set reporting interval in seconds (10..86400, default 360)\n"
        "  wifi set            Guided prompt for Wi-Fi SSID & password (use if SSID has spaces)\n"
        "  wifi set <id> [pw]  One-line Wi-Fi setup; omit [pw] for open network\n"
        "  api set             Guided prompt for Push URL & optional Bearer token\n"
        "  api set <url> [tok] One-line server setup (must start with https:// or http://)\n"
        "  config clear        Erase Flash config and revert to compiled defaults\n\n");
    watchdog_update();

    std::printf(
        "Diagnostics & Wi-Fi State:\n"
        "  status              Full report: config, WDT breadcrumb, IP/GW/DNS, SNTP/TCP probes, I2C & GPIOs\n"
        "                      (aliases: 'debug' or 'config')\n"
        "  wifi state          Live CYW43 link state/code, IPv4, RSSI (dBm) & retry backoff\n"
        "  wifi reconnect      Force an immediate Wi-Fi reconnect\n\n"
        "Stored Flash Measurements:\n"
        "  data [n]            List oldest queued Flash records (default 10, max 32, e.g. 'data 20')\n"
        "  data clear CONFIRM  Erase all queued Flash measurements (exact CONFIRM required)\n\n");
    watchdog_update();

    std::printf(
        "Clock & RTC (DS3231 + Internal AON):\n"
        "  sync                Sync all clocks (DS3231 + AON) to SNTP now (requires Wi-Fi)\n"
        "  rtc                 Inspect DS3231 (OSF flag) and internal AON timer\n"
        "  rtc set <epoch>     Set clocks manually (Unix UTC sec, e.g. 'rtc set 1733501000')\n\n"
        "Manual Push & Console Control:\n"
        "  push                Snapshot & reset live counters now and upload (or store if offline)\n"
        "  push backlog        Drain all queued Flash records to server now (16 per batch)\n"
        "  logs on | off       Resume or pause background [TAG] log output\n"
        "  help | ? [topic]    Show this menu, or examples for: wifi, api, data, sync, rtc, push, logs\n");
}

void SerialCli::print_wifi_state() const {
    WifiStatusInfo st{};
    wifi_.get_status(st);
    std::printf(
        "=== Wi-Fi State ===\n"
        "  SSID        : %s (%s)\n"
        "  State       : %s\n"
        "  CYW43 Link  : %s (code=%d)\n"
        "  IP / Mask   : %s / %s\n"
        "  GW / DNS    : %s / %s\n",
        config_.wifi_ssid(),
        config_.is_from_flash() ? "Flash" : "default",
        st.state_name,
        st.link_name,
        st.link_code,
        st.ip_str,
        st.netmask_str,
        st.gw_str,
        st.dns_str);
    if (st.has_rssi) {
        std::printf("  Signal RSSI : %ld dBm\n", static_cast<long>(st.rssi_dbm));
    }
    if (!st.connected) {
        std::printf("  Retry / Back: next_in=%lu ms | backoff=%lu ms\n",
                    static_cast<unsigned long>(st.retry_in_ms),
                    static_cast<unsigned long>(st.backoff_ms));
    }
}

void SerialCli::print_status() const {
    watchdog_update();
    const uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    const uint64_t uptime_s = time_us_64() / 1000000ULL;
    const int32_t c1_age_signed = static_cast<int32_t>(now_ms - pulse_counter_core1_heartbeat_ms());
    const uint32_t c1_age = (c1_age_signed > 0) ? static_cast<uint32_t>(c1_age_signed) : 0u;
    const auto& bc = diag_crash_breadcrumb();

    ParsedUrl parsed{};
    const bool valid_url = parse_url(config_.push_url(), parsed);

    std::printf("=== Logger Status, Config & Diagnostics ===\n");
    std::printf("  Reset Cause  : %s (WDT resets=%lu, magic=0x%08lX)\n",
                bc.reboot_was_watchdog ? "WATCHDOG_REBOOT" : "POWER_ON_OR_NORMAL",
                static_cast<unsigned long>(bc.wdt_count),
                static_cast<unsigned long>(watchdog_hw->scratch[0]));
    if (bc.last_stage != 0) {
        std::printf("  Prior Stage  : %s @ %lu s\n",
                    boot_stage_name(bc.last_stage),
                    static_cast<unsigned long>(bc.last_uptime_s));
    } else {
        std::printf("  Prior Stage  : none\n");
    }
    std::printf("  Uptime / C1  : %llu s | Core1 beat %lu ms ago | Core0 stack free~%lu B\n",
                static_cast<unsigned long long>(uptime_s),
                static_cast<unsigned long>(c1_age),
                static_cast<unsigned long>(diag_estimate_stack_free_bytes()));
    std::printf("  Device / Int : id=%s | interval=%lu s (next in %lu s) | source=%s\n",
                config_.device_id(),
                static_cast<unsigned long>(config_.interval_seconds()),
                static_cast<unsigned long>(pulse_counter_next_snapshot_in_seconds()),
                config_.is_from_flash() ? "Flash" : "Compiled defaults");

    const uint64_t active_epoch = rtc_.sample_epoch();
    char active_il[32];
    std::printf("  Israel Time  : %s (epoch=%llu)\n",
                format_israel_time(active_epoch, active_il, sizeof(active_il)),
                static_cast<unsigned long long>(active_epoch));

    WifiStatusInfo wst{};
    wifi_.get_status(wst);
    std::printf("  Wi-Fi        : %s | link=%s (%d) | SSID=%s | Pass=%s\n",
                wst.state_name,
                wst.link_name,
                wst.link_code,
                config_.wifi_ssid(),
                mask_secret(config_.wifi_password()));
    std::printf("  IP / GW / DNS: %s / %s | GW=%s | DNS=%s",
                wst.ip_str, wst.netmask_str, wst.gw_str, wst.dns_str);
    if (wst.has_rssi) {
        std::printf(" | RSSI=%ld dBm\n", static_cast<long>(wst.rssi_dbm));
    } else if (!wst.connected) {
        std::printf(" | retry_in=%lu ms (backoff=%lu ms)\n",
                    static_cast<unsigned long>(wst.retry_in_ms),
                    static_cast<unsigned long>(wst.backoff_ms));
    } else {
        std::printf("\n");
    }

    std::printf("  Push URL     : %s | Token=%s\n",
                config_.push_url(),
                mask_secret(config_.api_token()));
    std::printf("  Endpoint     : %s host=%s port=%u path=%s\n",
                valid_url ? (parsed.use_tls ? "HTTPS(TLS)" : "HTTP") : "INVALID",
                valid_url ? parsed.host : "-",
                valid_url ? static_cast<unsigned>(parsed.port) : 0U,
                valid_url ? parsed.path : "-");

    const uint64_t aon_epoch = rtc_.read_aon_epoch();
    uint64_t ds_epoch = 0;
    bool ds_osf = false;
    const bool ds_ok = rtc_.read_ds3231_raw(ds_epoch, ds_osf);
    const Ds3231Status ds_st = rtc_.ds3231_status();
    char aon_il[32];
    char ds_il[32];
    std::printf("  Internal AON : epoch=%llu (%s)\n",
                static_cast<unsigned long long>(aon_epoch),
                format_israel_time(aon_epoch, aon_il, sizeof(aon_il)));
    if (ds_ok) {
        std::printf("  DS3231 (I2C0): epoch=%llu (%s) | OSF=%s | status=%u\n",
                    static_cast<unsigned long long>(ds_epoch),
                    format_israel_time(ds_epoch, ds_il, sizeof(ds_il)),
                    ds_osf ? "SET" : "ok",
                    static_cast<unsigned>(ds_st));
    } else {
        std::printf("  DS3231 (I2C0): UNREACHABLE (status=%u)\n", static_cast<unsigned>(ds_st));
    }

    bool sda_high = false;
    bool scl_high = false;
    rtc_.sample_i2c_pin_levels(sda_high, scl_high);
    const bool ack_ok = rtc_.probe_ds3231_ack();
    std::printf("  I2C0 Pins    : SDA=GP%u SCL=GP%u (addr=0x%02X) | idle: SDA=%s SCL=%s | ACK=%s\n",
                static_cast<unsigned>(DS3231_I2C_SDA_PIN),
                static_cast<unsigned>(DS3231_I2C_SCL_PIN),
                static_cast<unsigned>(DS3231_I2C_ADDR),
                sda_high ? "HIGH" : "LOW!",
                scl_high ? "HIGH" : "LOW!",
                ack_ok ? "OK" : "NACK");

    const auto& sntp = api_last_sntp_diag();
    const auto& http = api_last_http_diag();
    std::printf("  SNTP History : %s:%u | tries=%lu ok=%lu | err=%s (lwip=%d) | ip=%s | last=@%lus ok=@%lus\n",
                API_NTP_SERVER_HOST,
                static_cast<unsigned>(API_NTP_SERVER_PORT),
                static_cast<unsigned long>(sntp.attempt_count),
                static_cast<unsigned long>(sntp.success_count),
                net_stage_err_name(sntp.last_err),
                sntp.last_lwip_err,
                sntp.resolved_ip,
                static_cast<unsigned long>(sntp.last_attempt_uptime_s),
                static_cast<unsigned long>(sntp.last_success_uptime_s));
    std::printf("  HTTP History : err=%s status=%d lwip=%d | ip=%s | last=@%lus\n",
                net_stage_err_name(http.last_err),
                http.last_status,
                http.last_lwip_err,
                http.resolved_ip,
                static_cast<unsigned long>(http.last_attempt_uptime_s));

    if (wst.connected) {
        std::printf("  Live Probes  : running SNTP & Push TCP checks (CLI paused until done)...\n");
        std::fflush(stdout);
        watchdog_update();

        const bool was_logs = logs_enabled();
        set_logs_enabled(false);

        uint64_t live_epoch = 0;
        const bool sntp_ok = api_get_wifi_timestamp(live_epoch);
        watchdog_update();
        char tcp_ip[40]{};
        int tcp_err = 0;
        uint32_t tcp_rtt = 0;
        const bool tcp_ok = api_probe_tcp(config_.push_url(), tcp_ip, sizeof(tcp_ip), tcp_err, tcp_rtt);

        set_logs_enabled(was_logs);

        if (sntp_ok) {
            char live_il[32];
            const auto& sntp_after = api_last_sntp_diag();
            std::printf("    Live SNTP  : OK epoch=%llu (%s) via %s\n",
                        static_cast<unsigned long long>(live_epoch),
                        format_israel_time(live_epoch, live_il, sizeof(live_il)),
                        sntp_after.resolved_ip);
        } else {
            const auto& sntp_after = api_last_sntp_diag();
            std::printf("    Live SNTP  : FAILED err=%s (lwip=%d, ip=%s)\n",
                        net_stage_err_name(sntp_after.last_err),
                        sntp_after.last_lwip_err,
                        sntp_after.resolved_ip);
        }

        if (tcp_ok) {
            std::printf("    Live TCP   : OK (%s, rtt=%lu ms)\n",
                        tcp_ip, static_cast<unsigned long>(tcp_rtt));
        } else {
            std::printf("    Live TCP   : FAILED (ip=%s, lwip=%d%s)\n",
                        tcp_ip,
                        tcp_err,
                        (tcp_err == 0) ? "; SYN timeout - check server/port/firewall" : "");
        }
    } else {
        std::printf("  Live Probes  : skipped (Wi-Fi disconnected)\n");
    }

    const uint16_t raw_low = pulse_counter_raw_low_mask();
    PulseHealthInfo phealth{};
    pulse_counter_get_health(phealth);
    char pin_str[40]{};
    for (size_t ch = 0; ch < NUM_CHANNELS; ++ch) {
        pin_str[ch] = (raw_low & (1u << ch)) ? 'L' : 'H';
    }
    pin_str[NUM_CHANNELS] = '\0';

    char stuck_str[128]{};
    if (phealth.stuck_mask == 0) {
        std::snprintf(stuck_str, sizeof(stuck_str), "none");
    } else {
        size_t pos = 0;
        for (size_t ch = 0; ch < NUM_CHANNELS && pos + 16 < sizeof(stuck_str); ++ch) {
            if (phealth.stuck_mask & (1u << ch)) {
                const int n = std::snprintf(stuck_str + pos, sizeof(stuck_str) - pos,
                                            "%sCh%zu(%us)",
                                            (pos > 0) ? "," : "",
                                            ch,
                                            static_cast<unsigned>(phealth.ch_stuck_sec[ch]));
                if (n > 0) pos += static_cast<size_t>(n);
            }
        }
    }

    char counts_buf[96];
    char flags_buf[128];
    std::array<uint16_t, NUM_CHANNELS> live{};
    pulse_counter_peek(live);
    const uint32_t flags = service_.current_error_flags();
    std::printf("  Queues       : RAM=%zu/%zu | Flash=%lu/%lu (tail=%lu)\n",
                pulse_counter_queue_depth(),
                SNAPSHOT_QUEUE_CAPACITY,
                static_cast<unsigned long>(storage_.pending_count()),
                static_cast<unsigned long>(STORAGE_CAPACITY),
                static_cast<unsigned long>(storage_.tail_index()));
    std::printf("  Error Flags  : %s\n", format_error_flags(flags, flags_buf, sizeof(flags_buf)));
    std::printf("  Channels H/L : [0..15]=%s (stuck=%s)\n", pin_str, stuck_str);
    std::printf("  Pulse Health : leaky(0..%u) dma=%zu ms deadtime=%lu ms | glitches=%lu bounces=%lu max_pulse=%u ms\n",
                static_cast<unsigned>(GLITCH_FILTER_MS),
                DMA_BUF_SAMPLES,
                static_cast<unsigned long>(DEBOUNCE_MS),
                static_cast<unsigned long>(phealth.total_glitch_rejects),
                static_cast<unsigned long>(phealth.total_bounce_rejects),
                static_cast<unsigned>(phealth.max_pulse_ms));
    std::printf("  Live Counts  : %s\n", format_counters(live, counts_buf, sizeof(counts_buf)));
}

void SerialCli::print_data(size_t limit) const {
    const uint32_t pending = storage_.pending_count();
    std::printf("=== Flash Records (pending=%lu / %lu, tail=%lu) ===\n",
                static_cast<unsigned long>(pending),
                static_cast<unsigned long>(STORAGE_CAPACITY),
                static_cast<unsigned long>(storage_.tail_index()));
    if (pending == 0) {
        std::printf("  <empty>\n");
        return;
    }

    char counts_buf[96];
    char il_buf[32];
    const size_t n = storage_.peek_batch(print_recs_, (limit > 32) ? 32 : limit);
    for (size_t i = 0; i < n; ++i) {
        std::printf("  slot=%5lu epoch=%llu (%s) ch=[%s]\n",
                    static_cast<unsigned long>(print_recs_[i].slot_index),
                    static_cast<unsigned long long>(print_recs_[i].timestamp),
                    format_israel_time(print_recs_[i].timestamp, il_buf, sizeof(il_buf)),
                    format_counters(print_recs_[i].counters, counts_buf, sizeof(counts_buf)));
    }
    if (pending > n) {
        std::printf("  ... (%lu more queued; run 'data 32' to show more)\n",
                    static_cast<unsigned long>(pending - n));
    }
}

void SerialCli::print_rtc() const {
    uint64_t ds_epoch = 0;
    bool ds_osf = false;
    const bool ds_ok = rtc_.read_ds3231_raw(ds_epoch, ds_osf);
    const Ds3231Status ds_st = rtc_.ds3231_status();
    const uint64_t aon_epoch = rtc_.read_aon_epoch();
    char ds_il[32];
    char aon_il[32];

    std::printf("=== Clock & RTC Diagnostics ===\n");
    if (ds_ok) {
        std::printf("  DS3231 (I2C0) : epoch=%llu (%s) | OSF=%s | status=%u\n",
                    static_cast<unsigned long long>(ds_epoch),
                    format_israel_time(ds_epoch, ds_il, sizeof(ds_il)),
                    ds_osf ? "SET (battery lost power)" : "ok",
                    static_cast<unsigned>(ds_st));
    } else {
        std::printf("  DS3231 (I2C0) : NOT RESPONDING (using AON fallback | status=%u)\n",
                    static_cast<unsigned>(ds_st));
    }
    std::printf("  Internal AON  : epoch=%llu (%s)\n",
                static_cast<unsigned long long>(aon_epoch),
                format_israel_time(aon_epoch, aon_il, sizeof(aon_il)));
}

} // namespace logger
