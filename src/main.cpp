#include "config.hpp"
#include "diag.hpp"
#include "error_flags.hpp"
#include "log.hpp"
#include "logger_service.hpp"
#include "pulse_counter.hpp"
#include "rtc_manager.hpp"
#include "runtime_config.hpp"
#include "serial_cli.hpp"
#include "storage.hpp"
#include "wifi_manager.hpp"

#include "hardware/structs/watchdog.h"
#include "hardware/watchdog.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"

namespace {
constexpr uint32_t WDT_SCRATCH_MAGIC = 0x4C595331u; // "LYS1"
}

int main() {
    // Non-blocking USB CDC init: outdoor deployments must never stall waiting for a laptop.
    stdio_init_all();

    if (watchdog_hw->scratch[0] != WDT_SCRATCH_MAGIC) {
        watchdog_hw->scratch[0] = WDT_SCRATCH_MAGIC;
        watchdog_hw->scratch[1] = 0;
        watchdog_hw->scratch[2] = 0;
        watchdog_hw->scratch[3] = 0;
    }
    const bool wdt_reboot = watchdog_caused_reboot();
    if (wdt_reboot) {
        watchdog_hw->scratch[1] = watchdog_hw->scratch[1] + 1;
        logger::error_flags_set(logger::ERR_WDT_REBOOT);
    }
    logger::diag_capture_boot_reset(wdt_reboot);
    logger::diag_set_stage(logger::BootStage::Boot);
    if (wdt_reboot) {
        const auto& bc = logger::diag_crash_breadcrumb();
        logger::log_line("BOOT", "Recovered via hardware watchdog reset (count=%lu, last=%s @ %lu s)",
                         static_cast<unsigned long>(bc.wdt_count),
                         logger::boot_stage_name(bc.last_stage),
                         static_cast<unsigned long>(bc.last_uptime_s));
    }
    static logger::RuntimeConfig config;
    config.init();
    logger::log_line("BOOT", "Lysimeter logger starting (%zu ch, interval=%lu s, debounce=%lu ms)",
                     logger::NUM_CHANNELS,
                     static_cast<unsigned long>(config.interval_seconds()),
                     static_cast<unsigned long>(logger::DEBOUNCE_MS));
    logger::log_line("CONFIG", "Loaded %s (ID=%s, SSID=%s, URL=%s)",
                     config.is_from_flash() ? "Flash config" : "compiled defaults",
                     config.device_id(),
                     config.wifi_ssid(),
                     config.push_url());

    static logger::FlashStorage storage;
    storage.init();
    logger::log_line("STORAGE", "Flash SoA ready (pending=%lu/%lu, tail=%lu)",
                     static_cast<unsigned long>(storage.pending_count()),
                     static_cast<unsigned long>(logger::STORAGE_CAPACITY),
                     static_cast<unsigned long>(storage.tail_index()));

    static logger::RtcManager rtc;
    rtc.init();

    static logger::WifiManager wifi;
    wifi.init(&config);

    logger::pulse_counter_init();
    logger::pulse_counter_set_interval_seconds(config.interval_seconds());
    multicore_launch_core1(logger::pulse_counter_core1_entry);

    watchdog_enable(logger::WATCHDOG_TIMEOUT_MS, 1);
    logger::log_line("BOOT", "Core 1 PIO+DMA active; watchdog armed (%lu ms). Type 'help' for USB CLI.",
                     static_cast<unsigned long>(logger::WATCHDOG_TIMEOUT_MS));

    static logger::LoggerService service(rtc, storage, config);
    static logger::SerialCli cli(config, storage, rtc, wifi, service);
    cli.begin();
    static logger::IntervalSnapshot snap{};
    uint32_t last_backlog_attempt_ms = 0;
    bool c1_stall_logged = false;
    bool prev_online = false;

    while (true) {
        const uint32_t now_ms = to_ms_since_boot(get_absolute_time());
        const uint32_t c1_beat_ms = logger::pulse_counter_core1_heartbeat_ms();
        const int32_t beat_age_ms = static_cast<int32_t>(now_ms - c1_beat_ms);
        if (beat_age_ms < static_cast<int32_t>(logger::CORE1_HEARTBEAT_MAX_MS)) {
            watchdog_update();
            c1_stall_logged = false;
        } else if (!c1_stall_logged) {
            c1_stall_logged = true;
            logger::log_line("WDT", "Core 1 heartbeat stalled (%ld ms); holding watchdog feed",
                             static_cast<long>(beat_age_ms));
        }

        logger::diag_set_stage(logger::BootStage::MainLoop);
        cli.poll();
        wifi.poll();

        bool attempted_upload_this_tick = false;
        while (logger::pulse_counter_pop_snapshot(snap)) {
            watchdog_update();
            wifi.poll();
            const bool online = wifi.is_connected();
            char counts_buf[96];
            logger::log_line(
                "INTERVAL",
                "Route=%s | Ch[0..15]=%s",
                online ? "online" : "offline",
                logger::format_counters(snap.counters, counts_buf, sizeof(counts_buf)));
            if (online) {
                service.upload_data(snap.counters, snap.capture_uptime_us);
                attempted_upload_this_tick = true;
                last_backlog_attempt_ms = to_ms_since_boot(get_absolute_time());
            } else {
                service.store_data(snap.counters, snap.capture_uptime_us);
            }
        }

        const bool online_now = wifi.is_connected();
        if (online_now && !prev_online) {
            if (!attempted_upload_this_tick) {
                service.seed_clock_from_wifi();
                if (storage.pending_count() > 0) {
                    service.flush_pending_storage();
                }
            }
            last_backlog_attempt_ms = to_ms_since_boot(get_absolute_time());
        } else if (online_now && service.backlog_retry_allowed() &&
                   (now_ms - last_backlog_attempt_ms) >= 5000) {
            if (storage.pending_count() > 0) {
                service.flush_pending_storage();
            }
            last_backlog_attempt_ms = to_ms_since_boot(get_absolute_time());
        }
        prev_online = online_now;

        sleep_ms(20);
    }
}
