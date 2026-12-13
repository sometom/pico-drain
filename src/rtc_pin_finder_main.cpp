/**
 * @file rtc_pin_finder_main.cpp
 * @brief Standalone Pico 2 W utility firmware that scans all 26 user GPIOs (650 SDA/SCL pairs)
 *        across all 7-bit I2C addresses (0x08..0x77) on Enter, highlighting DS3231 (0x68).
 */
#include "config.hpp"
#include "pin_finder_meta.hpp"

#include "hardware/gpio.h"
#include "hardware/timer.h"
#include "pico/stdio_usb.h"
#include "pico/stdlib.h"

#include <array>
#include <cstdio>
#include <cstring>

namespace {

constexpr uint8_t I2C_MIN_ADDR         = 0x08;
constexpr uint8_t I2C_MAX_ADDR         = 0x77;
constexpr uint8_t DS3231_ADDR          = 0x68;
constexpr uint8_t AT24C32_EEPROM_ADDR  = 0x57;
constexpr uint32_t I2C_HALF_CYCLE_US   = 5;    // ~100 kHz open-drain bit-bang
constexpr uint32_t CLOCK_STRETCH_US    = 500;  // Max wait for slave clock stretching
constexpr size_t   MAX_PLAUSIBLE_ACKS  = 24;   // Reject shorted/noisy bus lines

void pin_release_high(uint8_t gpio) {
    gpio_set_dir(gpio, GPIO_IN);
    gpio_pull_up(gpio);
}

void pin_drive_low(uint8_t gpio) {
    gpio_put(gpio, 0);
    gpio_set_dir(gpio, GPIO_OUT);
}

bool scl_release_and_wait(uint8_t scl) {
    pin_release_high(scl);
    const uint64_t start = time_us_64();
    while (!gpio_get(scl)) {
        if ((time_us_64() - start) >= CLOCK_STRETCH_US) {
            return false;
        }
        sleep_us(1);
    }
    return true;
}

void sw_i2c_start(uint8_t sda, uint8_t scl) {
    pin_release_high(sda);
    scl_release_and_wait(scl);
    sleep_us(I2C_HALF_CYCLE_US);
    pin_drive_low(sda);
    sleep_us(I2C_HALF_CYCLE_US);
    pin_drive_low(scl);
    sleep_us(I2C_HALF_CYCLE_US);
}

void sw_i2c_stop(uint8_t sda, uint8_t scl) {
    pin_drive_low(sda);
    sleep_us(I2C_HALF_CYCLE_US);
    scl_release_and_wait(scl);
    sleep_us(I2C_HALF_CYCLE_US);
    pin_release_high(sda);
    sleep_us(I2C_HALF_CYCLE_US * 2);
}

bool sw_i2c_write_byte(uint8_t sda, uint8_t scl, uint8_t byte) {
    for (int bit = 7; bit >= 0; --bit) {
        if ((byte >> bit) & 0x01u) {
            pin_release_high(sda);
        } else {
            pin_drive_low(sda);
        }
        sleep_us(I2C_HALF_CYCLE_US);
        if (!scl_release_and_wait(scl)) {
            return false;
        }
        sleep_us(I2C_HALF_CYCLE_US);
        pin_drive_low(scl);
        sleep_us(I2C_HALF_CYCLE_US);
    }

    // Sample 9th-clock ACK (LOW = ACK, HIGH = NACK)
    pin_release_high(sda);
    sleep_us(I2C_HALF_CYCLE_US);
    if (!scl_release_and_wait(scl)) {
        return false;
    }
    sleep_us(I2C_HALF_CYCLE_US);
    const bool ack = !gpio_get(sda);
    pin_drive_low(scl);
    sleep_us(I2C_HALF_CYCLE_US);
    return ack;
}

uint8_t sw_i2c_read_byte(uint8_t sda, uint8_t scl, bool send_ack) {
    uint8_t val = 0;
    pin_release_high(sda);
    for (int bit = 7; bit >= 0; --bit) {
        sleep_us(I2C_HALF_CYCLE_US);
        scl_release_and_wait(scl);
        sleep_us(I2C_HALF_CYCLE_US);
        if (gpio_get(sda)) {
            val |= static_cast<uint8_t>(1u << bit);
        }
        pin_drive_low(scl);
    }

    if (send_ack) {
        pin_drive_low(sda);
    } else {
        pin_release_high(sda);
    }
    sleep_us(I2C_HALF_CYCLE_US);
    scl_release_and_wait(scl);
    sleep_us(I2C_HALF_CYCLE_US);
    pin_drive_low(scl);
    pin_release_high(sda);
    sleep_us(I2C_HALF_CYCLE_US);
    return val;
}

bool sw_i2c_probe_addr(uint8_t sda, uint8_t scl, uint8_t addr7) {
    sw_i2c_start(sda, scl);
    const bool ack = sw_i2c_write_byte(sda, scl, static_cast<uint8_t>(addr7 << 1));
    sw_i2c_stop(sda, scl);
    return ack;
}

bool sw_i2c_read_regs(uint8_t sda, uint8_t scl, uint8_t addr7, uint8_t start_reg, uint8_t* dst, size_t len) {
    sw_i2c_start(sda, scl);
    if (!sw_i2c_write_byte(sda, scl, static_cast<uint8_t>(addr7 << 1)) ||
        !sw_i2c_write_byte(sda, scl, start_reg)) {
        sw_i2c_stop(sda, scl);
        return false;
    }
    sw_i2c_start(sda, scl); // Repeated START
    if (!sw_i2c_write_byte(sda, scl, static_cast<uint8_t>((addr7 << 1) | 0x01u))) {
        sw_i2c_stop(sda, scl);
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        dst[i] = sw_i2c_read_byte(sda, scl, (i + 1) < len);
    }
    sw_i2c_stop(sda, scl);
    return true;
}

uint8_t bcd_to_dec(uint8_t bcd) {
    return static_cast<uint8_t>(((bcd >> 4) * 10u) + (bcd & 0x0Fu));
}

bool probe_pair_integrity(uint8_t sda, uint8_t scl) {
    pin_release_high(sda);
    pin_release_high(scl);
    sleep_us(20);

    // Recover any wedged slave holding SDA low before starting.
    if (!gpio_get(sda)) {
        for (int pulse = 0; pulse < 9 && !gpio_get(sda); ++pulse) {
            pin_drive_low(scl);
            sleep_us(I2C_HALF_CYCLE_US);
            pin_release_high(scl);
            sleep_us(I2C_HALF_CYCLE_US);
        }
        sw_i2c_stop(sda, scl);
    }

    if (!gpio_get(sda) || !gpio_get(scl)) {
        return false;
    }

    // Driving SCL low must NOT drag SDA low (catches shorted SDA<->SCL wires).
    pin_drive_low(scl);
    sleep_us(15);
    const bool sda_independent = gpio_get(sda);
    pin_release_high(scl);
    sleep_us(15);
    return sda_independent && gpio_get(scl);
}

void inspect_ds3231(uint8_t sda, uint8_t scl) {
    uint8_t time_regs[7]{};
    uint8_t status_reg = 0;
    const bool ok_time = sw_i2c_read_regs(sda, scl, DS3231_ADDR, 0x00, time_regs, sizeof(time_regs));
    const bool ok_stat = sw_i2c_read_regs(sda, scl, DS3231_ADDR, 0x0F, &status_reg, 1);
    if (!ok_time || !ok_stat) {
        std::printf("      -> 0x68 responded to address probe, but register read failed.\n");
        return;
    }
    const uint8_t sec  = bcd_to_dec(time_regs[0] & 0x7Fu);
    const uint8_t min  = bcd_to_dec(time_regs[1] & 0x7Fu);
    const uint8_t hour = bcd_to_dec(time_regs[2] & 0x3Fu);
    const uint8_t day  = bcd_to_dec(time_regs[4] & 0x3Fu);
    const uint8_t mon  = bcd_to_dec(time_regs[5] & 0x1Fu);
    const uint16_t yr  = static_cast<uint16_t>(2000u + bcd_to_dec(time_regs[6]));
    const bool osf     = (status_reg & 0x80u) != 0;
    const bool plausible = (sec < 60 && min < 60 && hour < 24 && day >= 1 && day <= 31 && mon >= 1 && mon <= 12);
    if (plausible) {
        std::printf("      -> Verified DS3231 RTC: %04u-%02u-%02u %02u:%02u:%02u UTC | OSF=%s (status=0x%02X)\n",
                    static_cast<unsigned>(yr),
                    static_cast<unsigned>(mon),
                    static_cast<unsigned>(day),
                    static_cast<unsigned>(hour),
                    static_cast<unsigned>(min),
                    static_cast<unsigned>(sec),
                    osf ? "SET (coin cell lost power)" : "OK (battery good)",
                    static_cast<unsigned>(status_reg));
    } else {
        std::printf("      -> Device at 0x68 returned raw BCD (%04u-%02u-%02u %02u:%02u:%02u), status=0x%02X\n",
                    static_cast<unsigned>(yr),
                    static_cast<unsigned>(mon),
                    static_cast<unsigned>(day),
                    static_cast<unsigned>(hour),
                    static_cast<unsigned>(min),
                    static_cast<unsigned>(sec),
                    static_cast<unsigned>(status_reg));
    }
}

void print_banner() {
    std::printf(
        "\n"
        "========================================================================\n"
        "  Pico 2 W - RTC / I2C Pin Finder (All 26 User Header GPIOs)\n"
        "========================================================================\n"
        "  Scans all 650 (SDA, SCL) pairs across GP0..GP22, GP26..GP28\n"
        "  and probes 7-bit I2C addresses 0x08..0x77, highlighting DS3231 (0x68).\n"
        "  Main firmware expects DS3231 on GP%u (Pin %u, SDA) & GP%u (Pin %u, SCL).\n"
        "\n"
        "  Press ENTER to start scanning...\n",
        static_cast<unsigned>(logger::DS3231_I2C_SDA_PIN),
        static_cast<unsigned>(logger::physical_header_pin(logger::DS3231_I2C_SDA_PIN)),
        static_cast<unsigned>(logger::DS3231_I2C_SCL_PIN),
        static_cast<unsigned>(logger::physical_header_pin(logger::DS3231_I2C_SCL_PIN)));
    std::fflush(stdout);
}

void run_full_scan() {
    const uint32_t t_start_ms = to_ms_since_boot(get_absolute_time());
    std::printf("\n[SCAN] Initializing 26 user GPIOs (internal pull-ups enabled)...\n");

    std::array<bool, logger::USER_HEADER_GPIOS.size()> idle_high{};
    for (size_t i = 0; i < logger::USER_HEADER_GPIOS.size(); ++i) {
        const uint8_t gpio = logger::USER_HEADER_GPIOS[i];
        gpio_init(gpio);
        pin_release_high(gpio);
    }
    sleep_ms(5);

    size_t skipped_low = 0;
    for (size_t i = 0; i < logger::USER_HEADER_GPIOS.size(); ++i) {
        const uint8_t gpio = logger::USER_HEADER_GPIOS[i];
        bool all_low = true;
        for (int s = 0; s < 3; ++s) {
            if (gpio_get(gpio)) {
                all_low = false;
                break;
            }
            sleep_us(100);
        }
        idle_high[i] = !all_low;
        if (all_low) ++skipped_low;
    }

    if (skipped_low > 0) {
        std::printf("[SCAN] Skipping %zu idle-LOW GPIO(s) (held to GND / closed switch):", skipped_low);
        for (size_t i = 0; i < logger::USER_HEADER_GPIOS.size(); ++i) {
            if (!idle_high[i]) {
                const uint8_t g = logger::USER_HEADER_GPIOS[i];
                std::printf(" GP%u(Pin %u)",
                            static_cast<unsigned>(g),
                            static_cast<unsigned>(logger::physical_header_pin(g)));
            }
        }
        std::printf("\n");
    }

    std::printf("[SCAN] Probing all high-idle (SDA, SCL) pairs across 0x%02X..0x%02X...\n",
                static_cast<unsigned>(I2C_MIN_ADDR),
                static_cast<unsigned>(I2C_MAX_ADDR));
    std::fflush(stdout);

    size_t pairs_tested = 0;
    size_t buses_found = 0;
    size_t ds3231_hits = 0;
    size_t noisy_pairs = 0;

    for (size_t i = 0; i < logger::USER_HEADER_GPIOS.size(); ++i) {
        if (!idle_high[i]) continue;
        const uint8_t sda = logger::USER_HEADER_GPIOS[i];

        for (size_t j = 0; j < logger::USER_HEADER_GPIOS.size(); ++j) {
            if (i == j || !idle_high[j]) continue;
            const uint8_t scl = logger::USER_HEADER_GPIOS[j];
            ++pairs_tested;

            if (!probe_pair_integrity(sda, scl)) {
                pin_release_high(sda);
                pin_release_high(scl);
                continue;
            }

            uint8_t found_addrs[112]{};
            size_t found_count = 0;
            bool has_ds3231 = false;
            bool has_eeprom = false;

            for (uint8_t addr = I2C_MIN_ADDR; addr <= I2C_MAX_ADDR; ++addr) {
                if (sw_i2c_probe_addr(sda, scl, addr)) {
                    if (found_count < sizeof(found_addrs)) {
                        found_addrs[found_count++] = addr;
                    }
                    if (addr == DS3231_ADDR) has_ds3231 = true;
                    if (addr == AT24C32_EEPROM_ADDR) has_eeprom = true;
                }
            }

            if (found_count > MAX_PLAUSIBLE_ACKS) {
                ++noisy_pairs;
            } else if (found_count > 0) {
                ++buses_found;
                if (has_ds3231) ++ds3231_hits;

                const auto compat = logger::classify_i2c_pair(sda, scl);
                const uint16_t conflicts = logger::i2c_pair_lysimeter_conflict_mask(sda, scl);

                std::printf("\n  %s SDA=GP%u (Pin %u)  SCL=GP%u (Pin %u)\n",
                            has_ds3231 ? ">>> [DS3231 RTC FOUND!]" : "[I2C Device Found]",
                            static_cast<unsigned>(sda),
                            static_cast<unsigned>(logger::physical_header_pin(sda)),
                            static_cast<unsigned>(scl),
                            static_cast<unsigned>(logger::physical_header_pin(scl)));
                std::printf("      Bus Type : %s\n", logger::i2c_pair_compat_label(compat));
                std::printf("      Addrs    :");
                for (size_t k = 0; k < found_count; ++k) {
                    const uint8_t a = found_addrs[k];
                    if (a == DS3231_ADDR) {
                        std::printf(" 0x%02X [DS3231 RTC]", static_cast<unsigned>(a));
                    } else if (a == AT24C32_EEPROM_ADDR) {
                        std::printf(" 0x%02X [AT24C32 EEPROM]", static_cast<unsigned>(a));
                    } else {
                        std::printf(" 0x%02X", static_cast<unsigned>(a));
                    }
                }
                std::printf("\n");

                if (has_ds3231) {
                    inspect_ds3231(sda, scl);
                    if (sda == logger::DS3231_I2C_SDA_PIN && scl == logger::DS3231_I2C_SCL_PIN) {
                        std::printf("      -> Matches drainage_logger default pins (GP%u/GP%u).\n",
                                    static_cast<unsigned>(logger::DS3231_I2C_SDA_PIN),
                                    static_cast<unsigned>(logger::DS3231_I2C_SCL_PIN));
                    } else if (compat == logger::I2cPairCompat::SwappedI2c0 &&
                               sda == logger::DS3231_I2C_SCL_PIN &&
                               scl == logger::DS3231_I2C_SDA_PIN) {
                        std::printf("      -> NOTE: SDA & SCL wires are SWAPPED on GP20/GP21! Swap Pin 26 and Pin 27.\n");
                    } else {
                        std::printf("      -> Move RTC wires to GP%u (Pin %u, SDA) & GP%u (Pin %u, SCL) for main firmware.\n",
                                    static_cast<unsigned>(logger::DS3231_I2C_SDA_PIN),
                                    static_cast<unsigned>(logger::physical_header_pin(logger::DS3231_I2C_SDA_PIN)),
                                    static_cast<unsigned>(logger::DS3231_I2C_SCL_PIN),
                                    static_cast<unsigned>(logger::physical_header_pin(logger::DS3231_I2C_SCL_PIN)));
                    }
                } else if (has_eeprom) {
                    std::printf("      -> AT24C32 EEPROM detected without 0x68 (check DS3231 chip/power).\n");
                }

                if (conflicts != 0) {
                    std::printf("      WARNING  : Overlaps lysimeter input channel(s):");
                    for (size_t ch = 0; ch < logger::NUM_CHANNELS; ++ch) {
                        if (conflicts & (1u << ch)) {
                            std::printf(" Ch%zu(GP%u)", ch, static_cast<unsigned>(logger::CHANNEL_GPIOS[ch]));
                        }
                    }
                    std::printf("\n");
                }
            }

            pin_release_high(sda);
            pin_release_high(scl);
        }
    }

    const uint32_t elapsed_ms = to_ms_since_boot(get_absolute_time()) - t_start_ms;
    std::printf(
        "\n[DONE] Tested %zu pairs in %lu ms | Active buses: %zu | DS3231 (0x68) matches: %zu",
        pairs_tested,
        static_cast<unsigned long>(elapsed_ms),
        buses_found,
        ds3231_hits);
    if (noisy_pairs > 0) {
        std::printf(" | Rejected noisy pairs: %zu", noisy_pairs);
    }
    std::printf("\n");
    if (ds3231_hits == 0) {
        std::printf(
            "  No DS3231 (0x68) found. Check 3.3V VCC, GND, SDA/SCL continuity, and pull-ups (~4.7k-10k).\n");
    }
    std::printf("\nPress ENTER to scan again...\n");
    std::fflush(stdout);
}

} // namespace

int main() {
    stdio_init_all();

    bool was_usb_connected = false;
    bool skip_next_lf = false;

    while (true) {
        const bool usb_connected = stdio_usb_connected();
        if (usb_connected && !was_usb_connected) {
            sleep_ms(150);
            print_banner();
        }
        was_usb_connected = usb_connected;

        const int ch = getchar_timeout_us(50000);
        if (ch == PICO_ERROR_TIMEOUT) {
            continue;
        }
        if (ch == '\r') {
            skip_next_lf = true;
            run_full_scan();
            continue;
        }
        if (ch == '\n') {
            if (skip_next_lf) {
                skip_next_lf = false;
                continue;
            }
            run_full_scan();
            continue;
        }
        skip_next_lf = false;
    }
}
