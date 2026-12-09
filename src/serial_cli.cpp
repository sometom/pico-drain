#include "serial_cli.hpp"
#include "api.h"
#include "config.hpp"
#include "log.hpp"
#include "pulse_counter.hpp"

#include "hardware/structs/watchdog.h"
#include "hardware/timer.h"
#include "hardware/watchdog.h"
#include "pico/stdlib.h"

#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace logger {

namespace {

char* trim_ws(char* s) {
    while (*s && std::isspace(static_cast<unsigned char>(*s))) ++s;
    size_t len = std::strlen(s);
    while (len > 0 && std::isspace(static_cast<unsigned char>(s[len - 1]))) {
        s[--len] = '\0';
    }
    return s;
}

const char* mask_secret(const char* s) {
    return (s && s[0] != '\0') ? "********" : "<empty>";
}

} // namespace

void SerialCli::enter_prompt(Mode mode, const char* prompt_text) {
    if (mode_ == Mode::Command) {
        prev_logs_ = logs_enabled();
        set_logs_enabled(false);
    }
    mode_ = mode;
    std::printf("%s", prompt_text);
    std::fflush(stdout);
}

void SerialCli::exit_prompt() {
    mode_ = Mode::Command;
    temp_buf_[0] = '\0';
    set_logs_enabled(prev_logs_);
}

void SerialCli::poll() {
    for (int iter = 0; iter < 64; ++iter) {
        const int ch = getchar_timeout_us(0);
        if (ch == PICO_ERROR_TIMEOUT) break;

        if (ch == 0x03) { // Ctrl+C cancels interactive prompt or current line
            line_len_ = 0;
            if (mode_ != Mode::Command) {
                std::printf("^C\nCancelled.\n");
                exit_prompt();
            } else {
                std::printf("^C\n");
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
            line_buf_[line_len_] = '\0';
            line_len_ = 0;
            handle_line(line_buf_);
            continue;
        }

        if (ch == '\b' || ch == 0x7F) {
            if (line_len_ > 0) {
                --line_len_;
                std::printf("\b \b");
                std::fflush(stdout);
            }
            continue;
        }

        if (ch >= 0x20 && ch < 0x7F && line_len_ + 1 < sizeof(line_buf_)) {
            line_buf_[line_len_++] = static_cast<char>(ch);
            if (mode_ == Mode::WifiPass || mode_ == Mode::ApiToken) {
                std::putchar('*');
            } else {
                std::putchar(ch);
            }
            std::fflush(stdout);
        }
    }
}

void SerialCli::handle_line(char* raw_line) {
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
        enter_prompt(Mode::WifiPass, "Enter Wi-Fi Password (leave empty for open network): ");
        return;
    }

    if (mode_ == Mode::WifiPass) {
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
        enter_prompt(Mode::ApiToken, "Enter API Bearer Token (leave empty if none): ");
        return;
    }

    if (mode_ == Mode::ApiToken) {
        char* token = trim_ws(raw_line);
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

    char* cmd = trim_ws(raw_line);
    if (cmd[0] == '\0') return;

    if (std::strcmp(cmd, "help") == 0 || std::strcmp(cmd, "?") == 0) {
        print_help(nullptr);
    } else if (std::strncmp(cmd, "help ", 5) == 0) {
        print_help(trim_ws(cmd + 5));
    } else if (std::strcmp(cmd, "status") == 0) {
        print_status();
    } else if (std::strcmp(cmd, "config") == 0) {
        print_config();
    } else if (std::strcmp(cmd, "config clear") == 0) {
        config_.clear_to_defaults();
        std::printf("Runtime config cleared; reverted to compiled defaults.\n");
        wifi_.request_reconnect();
    } else if (std::strcmp(cmd, "wifi reconnect") == 0) {
        wifi_.request_reconnect();
        std::printf("Wi-Fi reconnect triggered.\n");
    } else if (std::strcmp(cmd, "wifi state") == 0) {
        print_wifi_state();
    } else if (std::strcmp(cmd, "wifi set") == 0) {
        enter_prompt(Mode::WifiSsid, "Enter Wi-Fi SSID (.cancel to abort): ");
    } else if (std::strncmp(cmd, "wifi set ", 9) == 0) {
        char* arg = trim_ws(cmd + 9);
        char* space = std::strchr(arg, ' ');
        if (!space) {
            if (config_.set_wifi(arg, "")) {
                std::printf("Saved open Wi-Fi SSID '%s' to Flash. Reconnecting...\n", config_.wifi_ssid());
                wifi_.request_reconnect();
            } else {
                std::printf("Usage: wifi set <ssid> <password> (or run 'wifi set' interactively)\n");
            }
        } else {
            *space = '\0';
            char* pass = space + 1;
            if (config_.set_wifi(arg, pass)) {
                std::printf("Saved Wi-Fi SSID '%s' to Flash. Reconnecting...\n", config_.wifi_ssid());
                wifi_.request_reconnect();
            } else {
                std::printf("Error: Invalid SSID or password length.\n");
            }
        }
    } else if (std::strcmp(cmd, "api set") == 0) {
        enter_prompt(Mode::ApiUrl, "Enter HTTPS Push URL (.cancel to abort): ");
    } else if (std::strncmp(cmd, "api set ", 8) == 0) {
        char* arg = trim_ws(cmd + 8);
        char* space = std::strchr(arg, ' ');
        const char* token = "";
        if (space) {
            *space = '\0';
            token = trim_ws(space + 1);
        }
        if (config_.set_api(arg, token)) {
            std::printf("Saved Push URL '%s' to Flash.\n", config_.push_url());
        } else {
            std::printf("Error: Invalid URL or token length.\n");
        }
    } else if (std::strcmp(cmd, "data") == 0) {
        print_data(10);
    } else if (std::strcmp(cmd, "data clear CONFIRM") == 0) {
        std::printf("Erasing stored measurements...\n");
        watchdog_update();
        storage_.clear_all();
        std::printf("Flash measurement storage cleared (pending=0).\n");
    } else if (std::strcmp(cmd, "data clear") == 0) {
        std::printf("Confirmation required. Run: data clear CONFIRM\n");
    } else if (std::strncmp(cmd, "data ", 5) == 0) {
        const long n = std::strtol(cmd + 5, nullptr, 10);
        print_data((n > 0 && n <= 32) ? static_cast<size_t>(n) : 10);
    } else if (std::strcmp(cmd, "rtc") == 0) {
        print_rtc();
    } else if (std::strcmp(cmd, "rtc sync") == 0) {
        if (!wifi_.is_connected()) {
            std::printf("Error: Wi-Fi is not connected.\n");
        } else {
            uint64_t epoch = 0;
            if (api_get_wifi_timestamp(epoch)) {
                rtc_.sync_from_network(epoch);
                std::printf("Synced RTC & AON to SNTP epoch=%llu.\n",
                            static_cast<unsigned long long>(epoch));
            } else {
                std::printf("SNTP sync failed.\n");
            }
        }
    } else if (std::strncmp(cmd, "rtc set ", 8) == 0) {
        const uint64_t epoch = std::strtoull(cmd + 8, nullptr, 10);
        if (rtc_.set_manual_epoch(epoch)) {
            std::printf("DS3231 & AON manually set to epoch=%llu.\n",
                        static_cast<unsigned long long>(epoch));
        } else {
            std::printf("Error: Epoch must be >= %llu.\n",
                        static_cast<unsigned long long>(MIN_VALID_EPOCH_SEC));
        }
    } else if (std::strcmp(cmd, "push") == 0) {
        std::array<uint16_t, NUM_CHANNELS> snap{};
        pulse_counter_snapshot_and_reset(snap);
        const uint64_t now_us = time_us_64();
        char counts_buf[96];
        std::printf("Manual snapshot: Ch[0..15]=%s\n",
                    format_counters(snap, counts_buf, sizeof(counts_buf)));
        if (wifi_.is_connected()) {
            const bool ok = service_.upload_data(snap, now_us);
            std::printf("Manual push result: %s\n", ok ? "UPLOADED (2xx)" : "FAILED (saved to Flash)");
        } else {
            service_.store_data(snap, now_us);
            std::printf("Wi-Fi offline: snapshot saved to Flash (pending=%lu).\n",
                        static_cast<unsigned long>(storage_.pending_count()));
        }
    } else if (std::strcmp(cmd, "push backlog") == 0) {
        if (!wifi_.is_connected()) {
            std::printf("Error: Wi-Fi is not connected.\n");
        } else if (storage_.pending_count() == 0) {
            std::printf("No backlog records stored in Flash.\n");
        } else {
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
    } else if (std::strcmp(cmd, "logs on") == 0) {
        set_logs_enabled(true);
        std::printf("Background logs enabled.\n");
    } else if (std::strcmp(cmd, "logs off") == 0) {
        set_logs_enabled(false);
        std::printf("Background logs paused.\n");
    } else {
        std::printf("Unknown command '%s'. Type 'help' for commands.\n", cmd);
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
        if (std::strcmp(topic, "api") == 0 || std::strcmp(topic, "config") == 0) {
            std::printf(
                "=== Help: Server API & Config Commands ===\n"
                "  config                   Show Device ID, SSID, Push URL, host/port/path & masked secrets.\n"
                "  api set                  Interactive prompt for HTTPS Push URL & optional Bearer token.\n"
                "                           Masks token with '*'. Type .cancel or Ctrl+C to abort.\n"
                "  api set <url> [token]    One-line setup; omit [token] if server needs no auth.\n"
                "  config clear             Erase Flash config sector & revert to compiled defaults.\n"
                "Notes:\n"
                "  - Push URL must start with https:// (TLS 1.2) or http:// (max %zu chars).\n"
                "  - Saving Wi-Fi or API config never erases stored lysimeter measurements.\n"
                "Example:\n"
                "  api set https://data.example.org/api/lysimeter my-secret-token\n",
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
        if (std::strcmp(topic, "rtc") == 0) {
            std::printf(
                "=== Help: Clock & RTC Commands ===\n"
                "  rtc                      Show DS3231 (I2C0) epoch & OSF flag and internal AON timer.\n"
                "  rtc sync                 Query SNTP (UDP 123) over Wi-Fi and update clocks if needed.\n"
                "  rtc set <epoch>          Set DS3231 & AON manually (Unix UTC seconds >= %llu).\n"
                "Example:\n"
                "  rtc set 1733501000\n",
                static_cast<unsigned long long>(MIN_VALID_EPOCH_SEC));
            return;
        }
        if (std::strcmp(topic, "push") == 0) {
            std::printf(
                "=== Help: Manual Push & Upload Commands ===\n"
                "  push                     Snapshot & reset live 16-ch counters now and POST immediately.\n"
                "                           If offline or upload fails, saves the snapshot to Flash.\n"
                "  push backlog             Upload all queued Flash records now (up to 16 per HTTPS POST).\n"
                "Note: Automatic intervals push every %lu s; backlog drains every 5 s when online.\n",
                static_cast<unsigned long>(DIFF_SECONDS));
            return;
        }
        if (std::strcmp(topic, "logs") == 0 || std::strcmp(topic, "status") == 0) {
            std::printf(
                "=== Help: Status & Serial Logs ===\n"
                "  status                   Show uptime, Wi-Fi state, Flash queue, Core 1 beat, WDT, live tips.\n"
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
        "  - Type a command and press Enter. Run 'logs off' to pause noisy logs while typing.\n"
        "  - Use 'wifi set' or 'api set' without args for guided prompts (masks secrets).\n"
        "  - Press Ctrl+C (or type .cancel) anytime to abort an interactive prompt.\n"
        "  - Saving Wi-Fi or API settings only updates config Flash; data is preserved.\n\n");
    watchdog_update();

    std::printf(
        "Configuration (saved in Flash across reboots):\n"
        "  config              Show Device ID, SSID, Push URL & masked secrets\n"
        "  wifi set            Guided prompt for Wi-Fi SSID & password (use if SSID has spaces)\n"
        "  wifi set <id> [pw]  One-line Wi-Fi setup; omit [pw] for open network\n"
        "  api set             Guided prompt for HTTPS Push URL & optional Bearer token\n"
        "  api set <url> [tok] One-line server setup (must start with https:// or http://)\n"
        "  config clear        Erase Flash config and revert to compiled defaults\n\n");
    watchdog_update();

    std::printf(
        "Status & Wi-Fi Diagnostics:\n"
        "  status              Uptime, Wi-Fi, Flash queue, Core 1 heartbeat, WDT & live counts\n"
        "  wifi state          Live CYW43 link state/code, IPv4, RSSI (dBm) & retry backoff\n"
        "  wifi reconnect      Force an immediate Wi-Fi reconnect\n\n"
        "Stored Flash Measurements:\n"
        "  data [n]            List oldest queued Flash records (default 10, max 32, e.g. 'data 20')\n"
        "  data clear CONFIRM  Erase all queued Flash measurements (exact CONFIRM required)\n\n");
    watchdog_update();

    std::printf(
        "Clock & RTC (DS3231 + Internal AON):\n"
        "  rtc                 Inspect DS3231 (OSF flag) and internal AON timer\n"
        "  rtc sync            Sync clocks from SNTP now if needed (requires Wi-Fi)\n"
        "  rtc set <epoch>     Set clocks manually (Unix UTC sec, e.g. 'rtc set 1733501000')\n\n"
        "Manual Push & Console Control:\n"
        "  push                Snapshot & reset live counters now and upload (or store if offline)\n"
        "  push backlog        Drain all queued Flash records to server now (16 per batch)\n"
        "  logs on | off       Resume or pause background [TAG] log output\n"
        "  help [topic] | ?    Show this menu, or examples for: wifi, api, data, rtc, push, logs\n");
}

void SerialCli::print_config() const {
    ParsedUrl parsed{};
    const bool valid_url = parse_url(config_.push_url(), parsed);
    std::printf(
        "=== Active Runtime Config (source=%s) ===\n"
        "  Device ID : %s\n"
        "  Wi-Fi SSID: %s\n"
        "  Wi-Fi Pass: %s\n"
        "  Push URL  : %s\n"
        "  Endpoint  : %s host=%s port=%u path=%s\n"
        "  API Token : %s\n",
        config_.is_from_flash() ? "Flash" : "Compiled defaults",
        API_DEVICE_ID,
        config_.wifi_ssid(),
        mask_secret(config_.wifi_password()),
        config_.push_url(),
        valid_url ? (parsed.use_tls ? "HTTPS(TLS)" : "HTTP") : "INVALID",
        valid_url ? parsed.host : "-",
        valid_url ? static_cast<unsigned>(parsed.port) : 0U,
        valid_url ? parsed.path : "-",
        mask_secret(config_.api_token()));
}

void SerialCli::print_wifi_state() const {
    WifiStatusInfo st{};
    wifi_.get_status(st);
    std::printf(
        "=== Wi-Fi State ===\n"
        "  SSID        : %s (%s)\n"
        "  State       : %s\n"
        "  CYW43 Link  : %s (code=%d)\n"
        "  IPv4 Addr   : %s\n",
        config_.wifi_ssid(),
        config_.is_from_flash() ? "Flash" : "default",
        st.state_name,
        st.link_name,
        st.link_code,
        st.ip_str);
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
    const uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    const uint32_t c1_age = now_ms - pulse_counter_core1_heartbeat_ms();
    std::array<uint16_t, NUM_CHANNELS> live{};
    pulse_counter_peek(live);
    char counts_buf[96];

    std::printf(
        "=== Logger Status ===\n"
        "  Uptime       : %llu s\n"
        "  Wi-Fi        : %s (SSID=%s)\n"
        "  Push URL     : %s\n"
        "  Flash Queue  : %lu / %lu pending (tail=%lu)\n"
        "  Core 1 Beat  : %lu ms ago\n"
        "  WDT Resets   : %lu\n"
        "  Live Counts  : %s\n",
        static_cast<unsigned long long>(time_us_64() / 1000000ULL),
        wifi_.state_name(),
        config_.wifi_ssid(),
        config_.push_url(),
        static_cast<unsigned long>(storage_.pending_count()),
        static_cast<unsigned long>(STORAGE_CAPACITY),
        static_cast<unsigned long>(storage_.tail_index()),
        static_cast<unsigned long>(c1_age),
        static_cast<unsigned long>(watchdog_hw->scratch[1]),
        format_counters(live, counts_buf, sizeof(counts_buf)));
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

    StoredRecord recs[32]{};
    char counts_buf[96];
    const size_t n = storage_.peek_batch(recs, (limit > 32) ? 32 : limit);
    for (size_t i = 0; i < n; ++i) {
        std::printf("  slot=%5lu epoch=%llu ch=[%s]\n",
                    static_cast<unsigned long>(recs[i].slot_index),
                    static_cast<unsigned long long>(recs[i].timestamp),
                    format_counters(recs[i].counters, counts_buf, sizeof(counts_buf)));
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
    const uint64_t aon_epoch = rtc_.read_aon_epoch();

    std::printf("=== Clock & RTC Diagnostics ===\n");
    if (ds_ok) {
        std::printf("  DS3231 (I2C0) : epoch=%llu | OSF=%s\n",
                    static_cast<unsigned long long>(ds_epoch),
                    ds_osf ? "SET (battery lost power)" : "ok");
    } else {
        std::printf("  DS3231 (I2C0) : NOT RESPONDING (using internal AON fallback)\n");
    }
    std::printf("  Internal AON  : epoch=%llu\n",
                static_cast<unsigned long long>(aon_epoch));
}

} // namespace logger
