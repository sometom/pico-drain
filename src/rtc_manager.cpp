#include "rtc_manager.hpp"
#include "config.hpp"

#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "hardware/timer.h"
#include "pico/aon_timer.h"
#include "pico/stdlib.h"

#include <ctime>

namespace logger {

namespace {

#if USE_EXTERNAL_DS3231_RTC
uint8_t bcd_to_dec(uint8_t b) { return static_cast<uint8_t>(((b >> 4) * 10) + (b & 0x0F)); }
uint8_t dec_to_bcd(uint8_t d) { return static_cast<uint8_t>(((d / 10) << 4) | (d % 10)); }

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

    std::tm tm_val{};
    tm_val.tm_sec  = bcd_to_dec(buf[0] & 0x7F);
    tm_val.tm_min  = bcd_to_dec(buf[1] & 0x7F);
    tm_val.tm_hour = bcd_to_dec(buf[2] & 0x3F);
    tm_val.tm_mday = bcd_to_dec(buf[4] & 0x3F);
    tm_val.tm_mon  = bcd_to_dec(buf[5] & 0x1F) - 1;
    tm_val.tm_year = bcd_to_dec(buf[6]) + 100;

    const time_t t = timegm(&tm_val);
    if (t < 0) return false;
    out_epoch = static_cast<uint64_t>(t);
    return true;
}

bool ds3231_write_epoch(uint64_t epoch) {
    const time_t t = static_cast<time_t>(epoch);
    std::tm tm_val{};
    gmtime_r(&t, &tm_val);

    uint8_t buf[8];
    buf[0] = 0x00;
    buf[1] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_sec));
    buf[2] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_min));
    buf[3] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_hour));
    buf[4] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_wday + 1));
    buf[5] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_mday));
    buf[6] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_mon + 1));
    buf[7] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_year - 100));

    if (i2c_write_timeout_us(i2c0, DS3231_I2C_ADDR, buf, 8, false, 5000) != 8) return false;

    // Clear Oscillator Stop Flag (OSF bit 7 in status register 0x0F)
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

    // Clock up to 9 pulses if slave held SDA low during a brownout reset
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

void RtcManager::init() {
    recover_i2c_bus();

    if (!aon_timer_is_running()) {
        struct timespec ts{0, 0};
        aon_timer_start(&ts);
    }

    const uint64_t boot_epoch = read_hw_epoch();
    if (boot_epoch >= MIN_VALID_EPOCH_SEC) {
        struct timespec ts{static_cast<time_t>(boot_epoch), 0};
        aon_timer_set_time(&ts);
        last_timestamp_ram_    = boot_epoch;
        last_sample_uptime_us_ = time_us_64();
        has_last_timestamp_    = true;
    }
}

uint64_t RtcManager::read_hw_epoch() const {
#if USE_EXTERNAL_DS3231_RTC
    uint64_t ds_epoch = 0;
    bool osf = false;
    if (ds3231_read_epoch(ds_epoch, osf) && !osf && ds_epoch >= MIN_VALID_EPOCH_SEC) {
        return ds_epoch;
    }
    // Retry once after I2C bus recovery on transient failure
    if (!ds3231_read_epoch(ds_epoch, osf)) {
        recover_i2c_bus();
        if (ds3231_read_epoch(ds_epoch, osf) && !osf && ds_epoch >= MIN_VALID_EPOCH_SEC) {
            return ds_epoch;
        }
    }
#endif
    struct timespec ts{};
    aon_timer_get_time(&ts);
    return static_cast<uint64_t>(ts.tv_sec);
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

void RtcManager::sync_from_network(uint64_t network_epoch) {
    if (network_epoch < MIN_VALID_EPOCH_SEC) return;

    write_hw_epoch(network_epoch);
    last_timestamp_ram_    = network_epoch;
    last_sample_uptime_us_ = time_us_64();
    has_last_timestamp_    = true;
}

uint64_t RtcManager::sample_rtc_checked() {
    const uint64_t now_us = time_us_64();
    const uint64_t rtc_ts = read_hw_epoch();

    if (has_last_timestamp_) {
        const uint64_t elapsed_s   = (now_us - last_sample_uptime_us_) / 1000000ULL;
        const uint64_t expected_ts = last_timestamp_ram_ + elapsed_s;
        const int64_t  drift_s     = static_cast<int64_t>(rtc_ts) - static_cast<int64_t>(expected_ts);
        const int64_t  abs_drift_s = (drift_s < 0) ? -drift_s : drift_s;

        if (rtc_ts < last_timestamp_ram_ || rtc_ts < MIN_VALID_EPOCH_SEC || abs_drift_s > RTC_FAULT_THRESHOLD_SEC) {
            rtc_fault_pending_ = true;
            fault_report_ = RtcFaultReport{
                last_timestamp_ram_,
                expected_ts,
                rtc_ts,
                drift_s
            };
            last_timestamp_ram_    = expected_ts;
            last_sample_uptime_us_ = now_us;
            return expected_ts;
        }
    }

    last_timestamp_ram_    = rtc_ts;
    last_sample_uptime_us_ = now_us;
    has_last_timestamp_    = true;
    return rtc_ts;
}

} // namespace logger
