#include "rtc_manager.hpp"
#include "config.hpp"
#include "error_flags.hpp"
#include "log.hpp"

#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "pico/aon_timer.h"
#include "pico/stdlib.h"

#include <ctime>

namespace logger {

namespace {

#if USE_EXTERNAL_DS3231_RTC
uint8_t bcd_to_dec(uint8_t b) { return static_cast<uint8_t>(((b >> 4) * 10) + (b & 0x0F)); }
uint8_t dec_to_bcd(uint8_t d) { return static_cast<uint8_t>(((d / 10) << 4) | (d % 10)); }

// Pure C++17 UTC calendar conversion (portable across newlib-arm-none-eabi and glibc/musl)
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

bool ds3231_read_epoch(uint64_t& out_epoch, bool& out_osf) {
    uint8_t reg = 0x00;
    uint8_t buf[7] = {0};
    if (i2c_write_timeout_us(i2c0, DS3231_I2C_ADDR, &reg, 1, true, 5000) != 1) return false;
    if (i2c_read_timeout_us(i2c0, DS3231_I2C_ADDR, buf, 7, false, 5000) != 7) return false;

    uint8_t status_reg = 0x0F;
    uint8_t status_val = 0;
    if (i2c_write_timeout_us(i2c0, DS3231_I2C_ADDR, &status_reg, 1, true, 5000) == 1 &&
        i2c_read_timeout_us(i2c0, DS3231_I2C_ADDR, &status_val, 1, false, 5000) == 1) {
        out_osf = (status_val & 0x80) != 0;
    } else {
        out_osf = false;
    }

    const unsigned sec  = bcd_to_dec(buf[0] & 0x7F);
    const unsigned min  = bcd_to_dec(buf[1] & 0x7F);
    const unsigned hour = bcd_to_dec(buf[2] & 0x3F);
    const unsigned day  = bcd_to_dec(buf[4] & 0x3F);
    const unsigned mon  = bcd_to_dec(buf[5] & 0x1F);
    const int      year = static_cast<int>(bcd_to_dec(buf[6])) + 2000;

    if (mon < 1 || mon > 12 || day < 1 || day > 31) return false;
    const int64_t days = days_from_civil(year, mon, day);
    const int64_t epoch = days * 86400LL + static_cast<int64_t>(hour) * 3600LL +
                          static_cast<int64_t>(min) * 60LL + static_cast<int64_t>(sec);
    if (epoch < 0) return false;
    out_epoch = static_cast<uint64_t>(epoch);
    return true;
}

bool ds3231_write_epoch(uint64_t epoch) {
    const int64_t days = static_cast<int64_t>(epoch / 86400ULL);
    const uint32_t rem = static_cast<uint32_t>(epoch % 86400ULL);
    const uint8_t hour = static_cast<uint8_t>(rem / 3600U);
    const uint8_t min  = static_cast<uint8_t>((rem % 3600U) / 60U);
    const uint8_t sec  = static_cast<uint8_t>(rem % 60U);

    int year = 0;
    unsigned mon = 0, day = 0;
    civil_from_days(days, year, mon, day);
    const uint8_t wday = static_cast<uint8_t>(((days + 4) % 7 + 7) % 7 + 1); // 1=Sun..7=Sat

    uint8_t buf[8];
    buf[0] = 0x00;
    buf[1] = dec_to_bcd(sec);
    buf[2] = dec_to_bcd(min);
    buf[3] = dec_to_bcd(hour);
    buf[4] = dec_to_bcd(wday);
    buf[5] = dec_to_bcd(static_cast<uint8_t>(day));
    buf[6] = dec_to_bcd(static_cast<uint8_t>(mon));
    buf[7] = dec_to_bcd(static_cast<uint8_t>(year >= 2000 ? (year - 2000) : 0));

    if (i2c_write_timeout_us(i2c0, DS3231_I2C_ADDR, buf, 8, false, 5000) != 8) return false;

    uint8_t status_reg = 0x0F;
    uint8_t status_val = 0;
    if (i2c_write_timeout_us(i2c0, DS3231_I2C_ADDR, &status_reg, 1, true, 5000) == 1 &&
        i2c_read_timeout_us(i2c0, DS3231_I2C_ADDR, &status_val, 1, false, 5000) == 1) {
        uint8_t clear_cmd[2] = {0x0F, static_cast<uint8_t>(status_val & ~0x80)};
        i2c_write_timeout_us(i2c0, DS3231_I2C_ADDR, clear_cmd, 2, false, 5000);
    }
    return true;
}
#endif

uint64_t abs_diff_u64(uint64_t a, uint64_t b) {
    return (a >= b) ? (a - b) : (b - a);
}

} // namespace

void RtcManager::recover_i2c_bus() const {
#if USE_EXTERNAL_DS3231_RTC
    gpio_init(DS3231_I2C_SDA_PIN);
    gpio_init(DS3231_I2C_SCL_PIN);
    gpio_set_dir(DS3231_I2C_SDA_PIN, GPIO_IN);
    gpio_pull_up(DS3231_I2C_SDA_PIN);
    gpio_set_dir(DS3231_I2C_SCL_PIN, GPIO_OUT);
    gpio_put(DS3231_I2C_SCL_PIN, 1);
    sleep_us(10);

    for (int i = 0; i < 9 && !gpio_get(DS3231_I2C_SDA_PIN); ++i) {
        gpio_put(DS3231_I2C_SCL_PIN, 0);
        sleep_us(10);
        gpio_put(DS3231_I2C_SCL_PIN, 1);
        sleep_us(10);
    }

    i2c_init(i2c0, 100 * 1000);
    gpio_set_function(DS3231_I2C_SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(DS3231_I2C_SCL_PIN, GPIO_FUNC_I2C);
    gpio_pull_up(DS3231_I2C_SDA_PIN);
    gpio_pull_up(DS3231_I2C_SCL_PIN);
#endif
}

void RtcManager::init() const {
    recover_i2c_bus();

    if (!aon_timer_is_running()) {
        struct timespec ts{0, 0};
        aon_timer_start(&ts);
    }

    uint64_t ds_epoch = 0;
    bool osf = false;
    if (read_ds3231_raw(ds_epoch, osf) && !osf) {
        struct timespec ts{static_cast<time_t>(ds_epoch), 0};
        aon_timer_set_time(&ts);
        log_line("RTC", "Initialized AON from DS3231 epoch=%llu",
                 static_cast<unsigned long long>(ds_epoch));
    } else {
        const Ds3231Status st = ds3231_status();
        if (st == Ds3231Status::OsfSet) {
            error_flags_set(ERR_DS3231_OSF);
        } else if (st == Ds3231Status::Unreachable) {
            error_flags_set(ERR_DS3231_I2C);
        }
        log_line("RTC", "DS3231 status=%u at boot; awaiting network sync",
                 static_cast<unsigned>(st));
    }
}

Ds3231Status RtcManager::ds3231_status() const {
#if USE_EXTERNAL_DS3231_RTC
    uint64_t epoch = 0;
    bool osf = false;
    if (!read_ds3231_raw(epoch, osf)) {
        return Ds3231Status::Unreachable;
    }
    return osf ? Ds3231Status::OsfSet : Ds3231Status::Ok;
#else
    return Ds3231Status::Disabled;
#endif
}

uint64_t RtcManager::read_hw_epoch() const {
    uint64_t ds_epoch = 0;
    bool osf = false;
    if (read_ds3231_raw(ds_epoch, osf) && !osf) {
        return ds_epoch;
    }
    return read_aon_epoch();
}

bool RtcManager::read_ds3231_raw(uint64_t& out_epoch, bool& out_osf) const {
#if USE_EXTERNAL_DS3231_RTC
    if (ds3231_read_epoch(out_epoch, out_osf)) {
        return true;
    }
    recover_i2c_bus();
    return ds3231_read_epoch(out_epoch, out_osf);
#else
    out_epoch = 0;
    out_osf   = false;
    return false;
#endif
}

uint64_t RtcManager::read_aon_epoch() const {
    struct timespec ts{};
    aon_timer_get_time(&ts);
    return static_cast<uint64_t>(ts.tv_sec);
}

void RtcManager::sample_i2c_pin_levels(bool& out_sda_high, bool& out_scl_high) const {
    out_sda_high = gpio_get(DS3231_I2C_SDA_PIN);
    out_scl_high = gpio_get(DS3231_I2C_SCL_PIN);
}

bool RtcManager::probe_ds3231_ack() const {
#if USE_EXTERNAL_DS3231_RTC
    uint8_t reg = 0x0F;
    uint8_t val = 0;
    return (i2c_write_timeout_us(i2c0, DS3231_I2C_ADDR, &reg, 1, true, 5000) == 1 &&
            i2c_read_timeout_us(i2c0, DS3231_I2C_ADDR, &val, 1, false, 5000) == 1);
#else
    return false;
#endif
}

void RtcManager::write_hw_epoch(uint64_t epoch) const {
    struct timespec ts{static_cast<time_t>(epoch), 0};
    aon_timer_set_time(&ts);
#if USE_EXTERNAL_DS3231_RTC
    if (!ds3231_write_epoch(epoch)) {
        recover_i2c_bus();
        ds3231_write_epoch(epoch);
    }
#endif
}

bool RtcManager::set_manual_epoch(uint64_t epoch) const {
    if (epoch == 0) return false;
    write_hw_epoch(epoch);
    log_line("RTC", "Manually set clocks to epoch=%llu",
             static_cast<unsigned long long>(epoch));
    return true;
}

void RtcManager::sync_from_network(uint64_t network_epoch, bool force) const {
    if (network_epoch == 0) return;

    bool updated = false;
    bool large_drift = false;
    const uint64_t aon_epoch = read_aon_epoch();
    if (abs_diff_u64(aon_epoch, network_epoch) > RTC_SYNC_THRESHOLD_SEC) {
        large_drift = true;
    }
    if (force || abs_diff_u64(aon_epoch, network_epoch) > RTC_SYNC_THRESHOLD_SEC) {
        struct timespec ts{static_cast<time_t>(network_epoch), 0};
        aon_timer_set_time(&ts);
        updated = true;
    }

#if USE_EXTERNAL_DS3231_RTC
    uint64_t ds_epoch = 0;
    bool osf = false;
    const bool ds_ok = ds3231_read_epoch(ds_epoch, osf);
    if (ds_ok && !osf && abs_diff_u64(ds_epoch, network_epoch) > RTC_SYNC_THRESHOLD_SEC) {
        large_drift = true;
    }
    if (force || !ds_ok || osf || abs_diff_u64(ds_epoch, network_epoch) > RTC_SYNC_THRESHOLD_SEC) {
        bool ds_written = ds3231_write_epoch(network_epoch);
        if (!ds_written) {
            recover_i2c_bus();
            ds_written = ds3231_write_epoch(network_epoch);
        }
        if (ds_written) {
            updated = true;
        }
    }
#endif

    if (large_drift) {
        error_flags_set(ERR_RTC_DRIFT_LARGE);
    }

    if (updated) {
        log_line("RTC", "Synced clocks to epoch=%llu",
                 static_cast<unsigned long long>(network_epoch));
    }
}

} // namespace logger
