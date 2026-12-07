#include "config.hpp"
#include "logger_service.hpp"
#include "pulse_counter.hpp"
#include "rtc_manager.hpp"
#include "storage.hpp"
#include "wifi_manager.hpp"

#include "hardware/structs/watchdog.h"
#include "hardware/watchdog.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"

#include <cstdio>

namespace {
constexpr uint32_t WDT_SCRATCH_MAGIC = 0x4C595331u; // "LYS1"
}

int main() {
    stdio_init_all();

    if (watchdog_hw->scratch[0] != WDT_SCRATCH_MAGIC) {
        watchdog_hw->scratch[0] = WDT_SCRATCH_MAGIC;
        watchdog_hw->scratch[1] = 0;
    }
    if (watchdog_caused_reboot()) {
        watchdog_hw->scratch[1] = watchdog_hw->scratch[1] + 1;
        std::printf("[BOOT] Recovered via hardware watchdog reset (count=%lu)\n",
                    static_cast<unsigned long>(watchdog_hw->scratch[1]));
    }

    logger::FlashStorage storage;
    storage.init();

    logger::RtcManager rtc;
    rtc.init();

    logger::WifiManager wifi;
    wifi.init();

    logger::pulse_counter_init();
    multicore_launch_core1(logger::pulse_counter_core1_entry);

    watchdog_enable(logger::WATCHDOG_TIMEOUT_MS, 1);

    logger::LoggerService service(rtc, storage);
    logger::IntervalSnapshot snap{};
    uint32_t last_backlog_attempt_ms = 0;

    while (true) {
        const uint32_t now_ms = to_ms_since_boot(get_absolute_time());
        const uint32_t c1_beat_ms = logger::pulse_counter_core1_heartbeat_ms();
        if ((now_ms - c1_beat_ms) < logger::CORE1_HEARTBEAT_MAX_MS) {
            watchdog_update();
        }

        wifi.poll();

        while (logger::pulse_counter_pop_snapshot(snap)) {
            watchdog_update();
            wifi.poll();
            if (wifi.is_connected()) {
                service.upload_data(snap.counters, snap.capture_uptime_us);
            } else {
                service.store_data(snap.counters, snap.capture_uptime_us);
            }
        }

        if (wifi.is_connected() && (now_ms - last_backlog_attempt_ms) >= 5000) {
            last_backlog_attempt_ms = now_ms;
            service.flush_rtc_fault_if_pending();
            if (storage.pending_count() > 0) {
                service.flush_pending_storage();
            }
        }

        sleep_ms(20);
    }
}
