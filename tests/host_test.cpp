#include "api.h"
#include "config.hpp"
#include "logger_service.hpp"
#include "pulse_counter.hpp"
#include "rtc_manager.hpp"
#include "storage.hpp"

#include "hardware/i2c.h"
#include "pico_stub_common.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

// ----------------------------------------------------------------------------
// Simulated Flash & Hardware Time/RTC Backing
// ----------------------------------------------------------------------------
alignas(4096) static uint8_t g_sim_flash[PICO_FLASH_SIZE_BYTES];

uint8_t* sim_flash_base() { return g_sim_flash; }

namespace host_sim {
uint64_t g_time_us        = 1000000ULL;
uint64_t g_aon_epoch      = 0;
uint64_t g_ds3231_epoch   = 1733500000ULL;
bool     g_ds3231_present = true;
bool     g_ds3231_osf     = false;
} // namespace host_sim

static uint8_t g_last_i2c_reg = 0;
static uint8_t dec_to_bcd(uint8_t d) { return static_cast<uint8_t>(((d / 10) << 4) | (d % 10)); }
static uint8_t bcd_to_dec(uint8_t b) { return static_cast<uint8_t>(((b >> 4) * 10) + (b & 0x0F)); }

int i2c_write_timeout_us(i2c_inst_t*, uint8_t, const uint8_t* src, size_t len, bool, unsigned int) {
    if (!host_sim::g_ds3231_present) return -1;
    if (len == 1) {
        g_last_i2c_reg = src[0];
        return 1;
    }
    if (len == 8 && src[0] == 0x00) {
        std::tm tm_val{};
        tm_val.tm_sec  = bcd_to_dec(src[1] & 0x7F);
        tm_val.tm_min  = bcd_to_dec(src[2] & 0x7F);
        tm_val.tm_hour = bcd_to_dec(src[3] & 0x3F);
        tm_val.tm_mday = bcd_to_dec(src[5] & 0x3F);
        tm_val.tm_mon  = bcd_to_dec(src[6] & 0x1F) - 1;
        tm_val.tm_year = bcd_to_dec(src[7]) + 100;
        host_sim::g_ds3231_epoch = static_cast<uint64_t>(timegm(&tm_val));
        return 8;
    }
    if (len == 2 && src[0] == 0x0F) {
        if ((src[1] & 0x80) == 0) host_sim::g_ds3231_osf = false;
        return 2;
    }
    return static_cast<int>(len);
}

int i2c_read_timeout_us(i2c_inst_t*, uint8_t, uint8_t* dst, size_t len, bool, unsigned int) {
    if (!host_sim::g_ds3231_present) return -1;
    if (g_last_i2c_reg == 0x00 && len == 7) {
        const time_t t = static_cast<time_t>(host_sim::g_ds3231_epoch);
        std::tm tm_val{};
        gmtime_r(&t, &tm_val);
        dst[0] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_sec));
        dst[1] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_min));
        dst[2] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_hour));
        dst[3] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_wday + 1));
        dst[4] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_mday));
        dst[5] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_mon + 1));
        dst[6] = dec_to_bcd(static_cast<uint8_t>(tm_val.tm_year - 100));
        return 7;
    }
    if (g_last_i2c_reg == 0x0F && len == 1) {
        dst[0] = host_sim::g_ds3231_osf ? 0x80 : 0x00;
        return 1;
    }
    return -1;
}

// ----------------------------------------------------------------------------
// Mock API Client Hooks (Simulating External Cloud Database & NTP)
// ----------------------------------------------------------------------------
namespace {
struct UploadedRow {
    uint64_t timestamp;
    std::array<uint16_t, 16> counters;
};
std::vector<UploadedRow> g_db_rows;
bool g_api_online = true;
uint64_t g_network_epoch = 1733501000ULL;
int g_rtc_fault_alerts_sent = 0;
} // namespace

namespace logger {

bool api_get_wifi_timestamp(uint64_t& out_epoch) {
    if (!g_api_online) return false;
    out_epoch = g_network_epoch;
    return true;
}

bool api_upload_measurement(uint64_t epoch_timestamp, const uint16_t counters[16]) {
    if (!g_api_online) return false;
    UploadedRow r{};
    r.timestamp = epoch_timestamp;
    std::memcpy(r.counters.data(), counters, 16 * sizeof(uint16_t));
    g_db_rows.push_back(r);
    return true;
}

bool api_upload_batch(const uint64_t timestamps[], const uint16_t counters[][16], size_t count) {
    if (!g_api_online) return false;
    for (size_t i = 0; i < count; ++i) {
        UploadedRow r{};
        r.timestamp = timestamps[i];
        std::memcpy(r.counters.data(), counters[i], 16 * sizeof(uint16_t));
        g_db_rows.push_back(r);
    }
    return true;
}

bool api_send_rtc_fault_signal(const RtcFaultReport&) {
    if (!g_api_online) return false;
    ++g_rtc_fault_alerts_sent;
    return true;
}

} // namespace logger

// ----------------------------------------------------------------------------
// Unit & Integration Tests
// ----------------------------------------------------------------------------
static void test_pio_dma_debounce_16ch() {
    logger::pulse_counter_init();

    uint32_t all_high = 0xFFFFFFFFu;
    uint32_t all_low  = 0u;
    for (uint8_t pin : logger::CHANNEL_GPIOS) {
        all_high |= (1u << pin);
    }

    std::vector<uint32_t> samples;
    // 1) 2ms EMI glitch across all 16 channels -> must be rejected (< 3ms)
    samples.insert(samples.end(), 2, all_low);
    samples.insert(samples.end(), 10, all_high);

    // 2) Valid simultaneous pulse on all 16 channels (5ms low, then 15ms high)
    samples.insert(samples.end(), 5, all_low);
    samples.insert(samples.end(), 15, all_high);

    // 3) Bounce within 50ms window (at t+20ms) -> must be rejected
    samples.insert(samples.end(), 5, all_low);
    samples.insert(samples.end(), 35, all_high);

    // 4) Second valid pulse after >50ms -> must increment ch 0 only
    uint32_t ch0_low = all_high & ~(1u << logger::CHANNEL_GPIOS[0]);
    samples.insert(samples.end(), 5, ch0_low);
    samples.insert(samples.end(), 10, all_high);

    logger::pulse_counter_process_samples(samples.data(), samples.size());

    std::array<uint16_t, logger::NUM_CHANNELS> counts{};
    logger::pulse_counter_snapshot_and_reset(counts);
    assert(counts[0] == 2);
    for (size_t ch = 1; ch < logger::NUM_CHANNELS; ++ch) {
        assert(counts[ch] == 1);
    }

    // Verify reset zeroed all counters
    logger::pulse_counter_snapshot_and_reset(counts);
    for (size_t ch = 0; ch < logger::NUM_CHANNELS; ++ch) {
        assert(counts[ch] == 0);
    }
}

static void test_flash_soa_storage_and_wear_leveling() {
    std::memset(g_sim_flash, 0xFF, sizeof(g_sim_flash));
    logger::FlashStorage storage;
    storage.init();
    assert(storage.pending_count() == 0);

    // Store 600 records across chunk boundary (512 -> Chunk 1)
    for (uint32_t i = 0; i < 600; ++i) {
        std::array<uint16_t, 16> arr{};
        arr[0] = static_cast<uint16_t>(i);
        arr[15] = static_cast<uint16_t>(i * 2);
        assert(storage.append(1733500000ULL + i * 360ULL, arr));
    }
    assert(storage.pending_count() == 600);

    // Simulate power loss & reboot
    logger::FlashStorage rebooted;
    rebooted.init();
    assert(rebooted.pending_count() == 600);

    // Drain in batches of 16 and confirm FIFO order + rotating tail wear-leveling
    logger::StoredRecord batch[16]{};
    uint32_t drained = 0;
    while (size_t n = rebooted.peek_batch(batch, 16)) {
        for (size_t k = 0; k < n; ++k) {
            assert(batch[k].timestamp == 1733500000ULL + drained * 360ULL);
            assert(batch[k].counters[0] == static_cast<uint16_t>(drained));
            assert(batch[k].counters[15] == static_cast<uint16_t>(drained * 2));
            assert(rebooted.mark_deleted(batch[k].slot_index));
            ++drained;
        }
    }
    assert(drained == 600);
    assert(rebooted.pending_count() == 0);
    assert(rebooted.tail_index() == 600); // Rotated into Chunk 1 (wear-leveling preserved)
}

static void test_rtc_drift_and_logger_service() {
    std::memset(g_sim_flash, 0xFF, sizeof(g_sim_flash));
    g_db_rows.clear();
    g_rtc_fault_alerts_sent = 0;
    host_sim::g_time_us = 1000000ULL;
    host_sim::g_ds3231_epoch = 1733501000ULL;

    logger::FlashStorage storage;
    storage.init();
    logger::RtcManager rtc;
    rtc.init();
    logger::LoggerService service(rtc, storage);

    // Online upload syncs RAM + DS3231
    g_api_online = true;
    g_network_epoch = 1733501000ULL;
    std::array<uint16_t, 16> c1{};
    c1[3] = 7;
    service.upload_data(c1, host_sim::g_time_us);
    assert(g_db_rows.size() == 1);

    // Go offline, advance 360s, inject huge RTC drift (+900s) -> triggers RTC fault flag
    g_api_online = false;
    host_sim::g_time_us += 360ULL * 1000000ULL;
    host_sim::g_ds3231_epoch = 1733501000ULL + 1260ULL;
    std::array<uint16_t, 16> c2{};
    c2[3] = 4;
    service.store_data(c2, host_sim::g_time_us);
    assert(rtc.has_rtc_fault());
    assert(storage.pending_count() == 1);

    // Come back online -> uploads new record, sends RTC fault signal, and drains stored backlog
    g_api_online = true;
    host_sim::g_time_us += 360ULL * 1000000ULL;
    g_network_epoch = 1733501720ULL;
    std::array<uint16_t, 16> c3{};
    c3[3] = 2;
    service.upload_data(c3, host_sim::g_time_us);

    assert(!rtc.has_rtc_fault());
    assert(g_rtc_fault_alerts_sent == 1);
    assert(storage.pending_count() == 0);
    assert(g_db_rows.size() == 3);
}

int main() {
    test_pio_dma_debounce_16ch();
    test_flash_soa_storage_and_wear_leveling();
    test_rtc_drift_and_logger_service();
    std::printf("ALL HOST TESTS PASSED (16ch PIO+DMA filter, Flash SoA wear-leveling, DS3231 drift alert, batch upload)\n");
    return 0;
}
