#include "api.h"
#include "config.hpp"
#include "logger_service.hpp"
#include "pulse_counter.hpp"
#include "rtc_manager.hpp"
#include "runtime_config.hpp"
#include "storage.hpp"

#include "hardware/i2c.h"
#include "pico_stub_common.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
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
    int      g_ds3231_writes  = 0;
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
        ++host_sim::g_ds3231_writes;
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
// Mock API Client Hooks (Simulating Any Server-Agnostic HTTPS Endpoint & SNTP)
// ----------------------------------------------------------------------------
namespace {
struct UploadedRow {
    uint64_t timestamp;
    std::array<uint16_t, 16> counters;
};
std::vector<UploadedRow> g_db_rows;
std::string g_last_push_url;
std::string g_last_auth_token;
bool g_api_online = true;
uint64_t g_network_epoch = 1733501000ULL;
} // namespace

namespace logger {

bool api_get_wifi_timestamp(uint64_t& out_epoch) {
    if (!g_api_online) return false;
    out_epoch = g_network_epoch;
    return true;
}

bool api_upload_records(const MeasurementRecord* records,
                        size_t count,
                        const char* push_url,
                        const char* auth_token) {
    if (!g_api_online) return false;
    g_last_push_url   = push_url ? push_url : "";
    g_last_auth_token = auth_token ? auth_token : "";
    for (size_t i = 0; i < count; ++i) {
        UploadedRow r{};
        r.timestamp = records[i].timestamp;
        r.counters  = records[i].counters;
        g_db_rows.push_back(r);
    }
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

    // Non-destructive peek must report counts without resetting
    std::array<uint16_t, logger::NUM_CHANNELS> peeked{};
    logger::pulse_counter_peek(peeked);
    assert(peeked[0] == 2);
    assert(peeked[1] == 1);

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

static void test_runtime_config_and_url_parser() {
    logger::ParsedUrl u{};
    assert(logger::parse_url("https://my-worker.workers.dev/api/ingest?v=1", u));
    assert(u.use_tls);
    assert(u.port == 443);
    assert(std::strcmp(u.host, "my-worker.workers.dev") == 0);
    assert(std::strcmp(u.path, "/api/ingest?v=1") == 0);

    assert(logger::parse_url("http://192.168.1.50:8080", u));
    assert(!u.use_tls);
    assert(u.port == 8080);
    assert(std::strcmp(u.host, "192.168.1.50") == 0);
    assert(std::strcmp(u.path, "/") == 0);

    assert(!logger::parse_url("ftp://bad.example.com", u));
    assert(!logger::parse_url("https://bad host/path", u));
    assert(!logger::parse_url("https://host:99999/path", u));

    std::memset(g_sim_flash, 0xFF, sizeof(g_sim_flash));
    logger::RuntimeConfig cfg;
    cfg.init();
    assert(!cfg.is_from_flash());
    assert(std::strcmp(cfg.wifi_ssid(), API_WIFI_SSID) == 0);

    assert(cfg.set_wifi("FieldRouter", "secret-pass"));
    assert(cfg.set_api("https://ingest.example.com/hook", "tok_12345"));
    assert(cfg.is_from_flash());

    // Simulate reboot and confirm persistence
    logger::RuntimeConfig rebooted;
    rebooted.init();
    assert(rebooted.is_from_flash());
    assert(std::strcmp(rebooted.wifi_ssid(), "FieldRouter") == 0);
    assert(std::strcmp(rebooted.wifi_password(), "secret-pass") == 0);
    assert(std::strcmp(rebooted.push_url(), "https://ingest.example.com/hook") == 0);
    assert(std::strcmp(rebooted.api_token(), "tok_12345") == 0);
}

static void test_flash_soa_storage_and_wear_leveling() {
    std::memset(g_sim_flash, 0xFF, sizeof(g_sim_flash));

    // Seed runtime config first to prove FlashStorage::clear_all() leaves config intact
    logger::RuntimeConfig cfg;
    cfg.init();
    assert(cfg.set_wifi("FieldNet", "pw123"));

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

    // Verify clear_all wipes measurements without touching the runtime config sector
    std::array<uint16_t, 16> dummy{};
    assert(rebooted.append(1733501000ULL, dummy));
    assert(rebooted.pending_count() == 1);
    rebooted.clear_all();
    assert(rebooted.pending_count() == 0);

    logger::RuntimeConfig cfg_after;
    cfg_after.init();
    assert(cfg_after.is_from_flash());
    assert(std::strcmp(cfg_after.wifi_ssid(), "FieldNet") == 0);
}

static void test_rtc_sync_and_logger_service() {
    std::memset(g_sim_flash, 0xFF, sizeof(g_sim_flash));
    g_db_rows.clear();
    host_sim::g_time_us        = 1000000ULL;
    host_sim::g_ds3231_epoch   = 1733501000ULL;
    host_sim::g_ds3231_osf     = false;
    host_sim::g_ds3231_present = true;
    host_sim::g_ds3231_writes  = 0;

    logger::RuntimeConfig cfg;
    cfg.init();
    assert(cfg.set_api("https://custom.example.org/data", "live-secret"));

    logger::FlashStorage storage;
    storage.init();
    logger::RtcManager rtc;
    rtc.init();
    logger::LoggerService service(rtc, storage, cfg);

    // 1) Online upload within <=2s of DS3231+AON skips unnecessary DS3231 I2C writes
    g_api_online = true;
    g_network_epoch = 1733501001ULL;
    std::array<uint16_t, 16> c1{};
    c1[3] = 7;
    assert(service.upload_data(c1, host_sim::g_time_us));
    assert(host_sim::g_ds3231_writes == 0);
    assert(g_db_rows.size() == 1);
    assert(g_last_push_url == "https://custom.example.org/data");
    assert(g_last_auth_token == "live-secret");

    // 2) Go offline, advance DS3231 by 360s, store offline record directly from DS3231
    g_api_online = false;
    host_sim::g_time_us      += 360ULL * 1000000ULL;
    host_sim::g_ds3231_epoch  = 1733501360ULL;
    std::array<uint16_t, 16> c2{};
    c2[3] = 4;
    service.store_data(c2, host_sim::g_time_us);
    assert(storage.pending_count() == 1);

    // 3) Come back online with >2s delta -> updates DS3231+AON and drains backlog
    g_api_online = true;
    host_sim::g_time_us += 360ULL * 1000000ULL;
    g_network_epoch = 1733501720ULL; // DS3231 still at 1733501360 -> delta > 2s
    std::array<uint16_t, 16> c3{};
    c3[3] = 2;
    assert(service.upload_data(c3, host_sim::g_time_us));
    assert(host_sim::g_ds3231_writes == 1);
    assert(host_sim::g_ds3231_epoch == 1733501720ULL);

    assert(storage.pending_count() == 0);
    assert(g_db_rows.size() == 3);
    assert(g_db_rows[2].timestamp == 1733501360ULL);
}

int main() {
    test_pio_dma_debounce_16ch();
    test_runtime_config_and_url_parser();
    test_flash_soa_storage_and_wear_leveling();
    test_rtc_sync_and_logger_service();
    std::printf("ALL HOST TESTS PASSED (16ch PIO+DMA filter, runtime Flash config, Flash SoA, conditional RTC sync, HTTPS upload)\n");
    return 0;
}
