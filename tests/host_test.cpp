#include "api.h"
#include "config.hpp"
#include "diag.hpp"
#include "error_flags.hpp"
#include "logger_service.hpp"
#include "pin_finder_meta.hpp"
#include "pulse_counter.hpp"
#include "rtc_manager.hpp"
#include "runtime_config.hpp"
#include "serial_cli.hpp"
#include "signal_analyzer.hpp"
#include "storage.hpp"
#include "wifi_manager.hpp"
#include "log.hpp"

#include "hardware/i2c.h"
#include "pico/stdlib.h"
#include "pico_stub_common.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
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
std::vector<uint32_t>    g_batch_error_flags;
std::string g_last_device_id;
uint32_t    g_last_error_flags = 0;
std::string g_last_push_url;
std::string g_last_auth_token;
bool g_api_online = true;
bool g_sntp_online = true;
uint64_t g_network_epoch = 1733501000ULL;
bool g_wifi_connected = true;
int g_wifi_reconnect_calls = 0;
std::deque<int> g_serial_rx_queue;

int host_getchar_stub() {
    if (g_serial_rx_queue.empty()) return PICO_ERROR_TIMEOUT;
    const int ch = g_serial_rx_queue.front();
    g_serial_rx_queue.pop_front();
    return ch;
}
} // namespace

namespace logger {

static SntpDiagState g_stub_sntp_diag{};
static HttpDiagState g_stub_http_diag{};

bool WifiManager::init(const RuntimeConfig* config) {
    config_ = config;
    initialized_ = true;
    return true;
}
void WifiManager::poll() {}
void WifiManager::request_reconnect() { ++g_wifi_reconnect_calls; }
bool WifiManager::is_connected() const { return g_wifi_connected; }
const char* WifiManager::state_name() const { return g_wifi_connected ? "connected" : "disconnected"; }
void WifiManager::get_status(WifiStatusInfo& out) const {
    out = WifiStatusInfo{};
    out.initialized = initialized_;
    out.connected = g_wifi_connected;
    out.state_name = state_name();
    out.link_name = g_wifi_connected ? "UP" : "DOWN";
    out.link_code = g_wifi_connected ? 3 : 0;
    std::snprintf(out.ip_str, sizeof(out.ip_str), "%s", g_wifi_connected ? "192.168.1.42" : "0.0.0.0");
    std::snprintf(out.netmask_str, sizeof(out.netmask_str), "%s", g_wifi_connected ? "255.255.255.0" : "0.0.0.0");
    std::snprintf(out.gw_str, sizeof(out.gw_str), "%s", g_wifi_connected ? "192.168.1.1" : "0.0.0.0");
    std::snprintf(out.dns_str, sizeof(out.dns_str), "%s", g_wifi_connected ? "192.168.1.1" : "0.0.0.0");
}

const SntpDiagState& api_last_sntp_diag() {
    return g_stub_sntp_diag;
}

const HttpDiagState& api_last_http_diag() {
    return g_stub_http_diag;
}

bool api_get_wifi_timestamp(uint64_t& out_epoch) {
    ++g_stub_sntp_diag.attempt_count;
    g_stub_sntp_diag.last_attempt_uptime_s = static_cast<uint32_t>(host_sim::g_time_us / 1000000ULL);
    if (!g_api_online || !g_sntp_online) {
        g_stub_sntp_diag.last_err = NetStageError::SntpTimeout;
        return false;
    }
    out_epoch = g_network_epoch;
    ++g_stub_sntp_diag.success_count;
    g_stub_sntp_diag.last_err = NetStageError::Ok;
    g_stub_sntp_diag.last_success_uptime_s = g_stub_sntp_diag.last_attempt_uptime_s;
    g_stub_sntp_diag.last_epoch = out_epoch;
    std::snprintf(g_stub_sntp_diag.resolved_ip, sizeof(g_stub_sntp_diag.resolved_ip), "129.6.15.28");
    return true;
}

bool api_upload_records(const MeasurementRecord* records,
                        size_t count,
                        const char* device_id,
                        uint32_t error_flags,
                        const char* push_url,
                        const char* auth_token) {
    g_stub_http_diag.last_attempt_uptime_s = static_cast<uint32_t>(host_sim::g_time_us / 1000000ULL);
    if (!g_api_online) {
        g_stub_http_diag.last_err = NetStageError::HttpConnectErr;
        g_stub_http_diag.last_status = 0;
        return false;
    }
    g_last_device_id   = device_id ? device_id : "";
    g_last_error_flags = error_flags;
    g_batch_error_flags.push_back(error_flags);
    g_last_push_url    = push_url ? push_url : "";
    g_last_auth_token  = auth_token ? auth_token : "";
    for (size_t i = 0; i < count; ++i) {
        UploadedRow r{};
        r.timestamp = records[i].timestamp;
        r.counters  = records[i].counters;
        g_db_rows.push_back(r);
    }
    g_stub_http_diag.last_err = NetStageError::Ok;
    g_stub_http_diag.last_status = 200;
    return true;
}

bool api_probe_tcp(const char* /*push_url*/,
                   char* out_ip,
                   size_t ip_cap,
                   int& out_lwip_err,
                   uint32_t& out_rtt_ms) {
    if (out_ip && ip_cap > 0) {
        std::snprintf(out_ip, ip_cap, "%s", g_api_online ? "192.168.1.10" : "0.0.0.0");
    }
    out_lwip_err = g_api_online ? 0 : -14;
    out_rtt_ms = 5;
    return g_api_online;
}

} // namespace logger

// ----------------------------------------------------------------------------
// Unit & Integration Tests
// ----------------------------------------------------------------------------
static void test_pio_dma_debounce_16ch() {
    assert(logger::DMA_BUF_SAMPLES == 32);
    assert(logger::GLITCH_FILTER_MS == 5);
    assert(logger::DEBOUNCE_MS == 80);

    logger::pulse_counter_init();

    uint32_t all_high = 0xFFFFFFFFu;
    uint32_t all_low  = 0u;
    for (uint8_t pin : logger::CHANNEL_GPIOS) {
        all_high |= (1u << pin);
    }
    uint32_t ch0_low = all_high & ~(1u << logger::CHANNEL_GPIOS[0]);

    std::vector<uint32_t> samples;
    // 1) 4 ms EMI glitch across all 16 channels -> must be rejected (< 5 integrator) & counted in glitch_rejects
    samples.insert(samples.end(), 4, all_low);
    samples.insert(samples.end(), 10, all_high);

    // 2) Valid 20 ms tipping-bucket pulse with a 1 ms contact bounce inside (3L + 1H + 16L, then 10H release)
    samples.insert(samples.end(), 3, all_low);
    samples.insert(samples.end(), 1, all_high);
    samples.insert(samples.end(), 16, all_low);
    samples.insert(samples.end(), 10, all_high);

    // 3) Rock-back bounce inside 80 ms dead-time (6L, then 70H) -> must be rejected as bounce
    samples.insert(samples.end(), 6, all_low);
    samples.insert(samples.end(), 70, all_high);

    // 4) Second valid pulse on Ch0 after >= 80 ms dead-time (25 ms low, 10 ms high) -> increments ch 0 only
    samples.insert(samples.end(), 25, ch0_low);
    samples.insert(samples.end(), 10, all_high);

    logger::pulse_counter_process_samples(samples.data(), samples.size());

    // Non-destructive peek must report counts without resetting
    std::array<uint16_t, logger::NUM_CHANNELS> peeked{};
    logger::pulse_counter_peek(peeked);
    assert(peeked[0] == 2);
    assert(peeked[1] == 1);

    logger::PulseHealthInfo health{};
    logger::pulse_counter_get_health(health);
    assert(health.total_glitch_rejects == logger::NUM_CHANNELS);
    assert(health.total_bounce_rejects == logger::NUM_CHANNELS);
    assert(health.max_pulse_ms >= 24);
    assert(health.stuck_mask == 0);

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

    // 5) 5 tips/s (200 ms period, 40 ms LOW + 160 ms HIGH) x 5 tips on Ch0 -> all 5 counted cleanly
    std::vector<uint32_t> rate_samples(80, all_high);
    for (int i = 0; i < 5; ++i) {
        rate_samples.insert(rate_samples.end(), 40, ch0_low);
        rate_samples.insert(rate_samples.end(), 160, all_high);
    }
    logger::pulse_counter_process_samples(rate_samples.data(), rate_samples.size());
    logger::pulse_counter_snapshot_and_reset(counts);
    assert(counts[0] == 5);

    // 6) Reed switch held continuously LOW >= 10 s sets ERR_SWITCH_STUCK_LOW (bit 8) and identifies Ch0
    logger::error_flags_clear_all();
    std::vector<uint32_t> stuck_samples(logger::SWITCH_STUCK_LOW_MS, ch0_low);
    logger::pulse_counter_process_samples(stuck_samples.data(), stuck_samples.size());
    assert((logger::error_flags_get() & logger::ERR_SWITCH_STUCK_LOW) != 0);
    assert(logger::pulse_counter_any_stuck_low());
    logger::pulse_counter_get_health(health);
    assert(health.stuck_mask == 0x0001u);
    assert(health.ch_stuck_sec[0] >= 10);

    // Releasing pin back to HIGH for GLITCH_FILTER_MS (5 ms) clears live stuck-LOW condition
    std::vector<uint32_t> release_samples(logger::GLITCH_FILTER_MS, all_high);
    logger::pulse_counter_process_samples(release_samples.data(), release_samples.size());
    assert(!logger::pulse_counter_any_stuck_low());
    logger::pulse_counter_get_health(health);
    assert(health.stuck_mask == 0);

    // 7) Queue overflow (> 16 snapshots) sets ERR_QUEUE_OVERFLOW and ERR_CHANNEL_SATURATED when clamped
    logger::error_flags_clear_all();
    logger::pulse_counter_init();
    for (size_t i = 0; i < logger::SNAPSHOT_QUEUE_CAPACITY; ++i) {
        logger::IntervalSnapshot s{};
        s.counters[0] = 60000;
        logger::pulse_counter_enqueue_snapshot(s);
    }
    assert((logger::error_flags_get() & logger::ERR_QUEUE_OVERFLOW) == 0);
    logger::IntervalSnapshot overflow_snap{};
    overflow_snap.counters[0] = 10000; // 60000 + 10000 -> clamps to 65535
    logger::pulse_counter_enqueue_snapshot(overflow_snap);
    assert((logger::error_flags_get() & logger::ERR_QUEUE_OVERFLOW) != 0);
    assert((logger::error_flags_get() & logger::ERR_CHANNEL_SATURATED) != 0);
    logger::IntervalSnapshot drained{};
    while (logger::pulse_counter_pop_snapshot(drained)) {}
    logger::error_flags_clear_all();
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
    logger::error_flags_clear_all();
    logger::RuntimeConfig cfg;
    cfg.init();
    assert(!cfg.is_from_flash());
    assert((logger::error_flags_get() & logger::ERR_CONFIG_CRC) == 0);
    assert(cfg.interval_seconds() == logger::DIFF_SECONDS);
    assert(std::strcmp(cfg.device_id(), API_DEVICE_ID) == 0);
    assert(std::strcmp(cfg.wifi_ssid(), API_WIFI_SSID) == 0);

    assert(!cfg.set_device_id("bad id with spaces"));
    assert(!cfg.set_device_id("bad\"quote"));
    assert(!cfg.set_interval_seconds(5));
    assert(!cfg.set_interval_seconds(90000));

    assert(cfg.set_device_id("lys-plot-north-02"));
    assert(cfg.set_interval_seconds(120));
    assert(cfg.set_wifi("FieldRouter", "secret-pass"));
    assert(cfg.set_api("https://ingest.example.com/hook", "tok_12345"));
    assert(cfg.is_from_flash());

    logger::pulse_counter_set_interval_seconds(cfg.interval_seconds());
    assert(logger::pulse_counter_get_interval_seconds() == 120);

    // Simulate reboot and confirm persistence
    logger::RuntimeConfig rebooted;
    rebooted.init();
    assert(rebooted.is_from_flash());
    assert((logger::error_flags_get() & logger::ERR_CONFIG_CRC) == 0);
    assert(std::strcmp(rebooted.device_id(), "lys-plot-north-02") == 0);
    assert(rebooted.interval_seconds() == 120);
    assert(std::strcmp(rebooted.wifi_ssid(), "FieldRouter") == 0);
    assert(std::strcmp(rebooted.wifi_password(), "secret-pass") == 0);
    assert(std::strcmp(rebooted.push_url(), "https://ingest.example.com/hook") == 0);
    assert(std::strcmp(rebooted.api_token(), "tok_12345") == 0);

    // Corrupt a byte in the Flash config sector and confirm ERR_CONFIG_CRC latches
    const uint32_t cfg_offset = PICO_FLASH_SIZE_BYTES - logger::TOTAL_STORAGE_BYTES - logger::CONFIG_STORAGE_BYTES;
    g_sim_flash[cfg_offset + 16] ^= 0x5Au;
    logger::RuntimeConfig corrupted;
    corrupted.init();
    assert(!corrupted.is_from_flash());
    assert((logger::error_flags_get() & logger::ERR_CONFIG_CRC) != 0);
    logger::error_flags_clear_all();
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
    logger::error_flags_clear_all();
    logger::pulse_counter_init();
    g_db_rows.clear();
    g_batch_error_flags.clear();
    host_sim::g_time_us        = 1000000ULL;
    host_sim::g_ds3231_epoch   = 1733501000ULL;
    host_sim::g_ds3231_osf     = false;
    host_sim::g_ds3231_present = true;
    host_sim::g_ds3231_writes  = 0;

    logger::RuntimeConfig cfg;
    cfg.init();
    assert(cfg.set_device_id("lys-plot-north-02"));
    assert(cfg.set_api("https://custom.example.org/data", "live-secret"));

    logger::FlashStorage storage;
    storage.init();
    logger::RtcManager rtc;
    rtc.init();
    logger::LoggerService service(rtc, storage, cfg);

    // 1) Online upload within <=30s of DS3231+AON skips DS3231 I2C writes and reports error_flags=0
    g_api_online = true;
    g_sntp_online = true;
    g_network_epoch = 1733501015ULL;
    std::array<uint16_t, 16> c1{};
    c1[3] = 7;
    assert(service.upload_data(c1, host_sim::g_time_us));
    assert(host_sim::g_ds3231_writes == 0);
    assert(g_db_rows.size() == 1);
    assert(g_last_device_id == "lys-plot-north-02");
    assert(g_last_error_flags == logger::ERR_NONE);
    assert(g_last_push_url == "https://custom.example.org/data");
    assert(g_last_auth_token == "live-secret");

    // 2) Go offline, simulate latched WDT reboot fault + advance DS3231 by 360s
    logger::error_flags_set(logger::ERR_WDT_REBOOT);
    g_api_online = false;
    host_sim::g_time_us      += 360ULL * 1000000ULL;
    host_sim::g_ds3231_epoch  = 1733501360ULL;
    std::array<uint16_t, 16> c2{};
    c2[3] = 4;
    service.store_data(c2, host_sim::g_time_us);
    assert(storage.pending_count() == 1);
    // Failed upload keeps ERR_WDT_REBOOT latched
    assert(!service.upload_data(c2, host_sim::g_time_us));
    assert((logger::error_flags_get() & logger::ERR_WDT_REBOOT) != 0);

    // 3) Come back online with >30s delta -> updates DS3231+AON, reports WDT + SNTP + DRIFT, clears on 2xx
    g_api_online = true;
    g_sntp_online = true;
    host_sim::g_time_us += 360ULL * 1000000ULL;
    g_network_epoch = 1733501720ULL; // DS3231 still at 1733501360 -> delta > 30s
    std::array<uint16_t, 16> c3{};
    c3[3] = 2;
    assert(service.upload_data(c3, host_sim::g_time_us));
    assert(host_sim::g_ds3231_writes == 1);
    assert(host_sim::g_ds3231_epoch == 1733501720ULL);
    // Batch[1] = live upload carrying latched faults; Batch[2] = drained backlog after HTTP 2xx cleared latch
    assert(g_batch_error_flags.size() == 3);
    assert((g_batch_error_flags[1] & logger::ERR_WDT_REBOOT) != 0);
    assert((g_batch_error_flags[1] & logger::ERR_SNTP_FAILED) != 0);
    assert((g_batch_error_flags[1] & logger::ERR_RTC_DRIFT_LARGE) != 0);
    assert(g_batch_error_flags[2] == logger::ERR_NONE);
    assert(logger::error_flags_get() == logger::ERR_NONE);

    assert(storage.pending_count() == 0);
    assert(g_db_rows.size() == 4);
    assert(g_db_rows[3].timestamp == 1733501360ULL);

    // 4) Online LAN without SNTP sets ERR_SNTP_FAILED, uses valid DS3231 epoch, and clears on 2xx
    g_sntp_online = false;
    host_sim::g_ds3231_epoch = 1733502080ULL;
    std::array<uint16_t, 16> c4{};
    c4[0] = 3;
    assert(service.upload_data(c4, host_sim::g_time_us));
    assert(g_db_rows.size() == 5);
    assert(g_db_rows[4].timestamp == 1733502080ULL);
    assert((g_last_error_flags & logger::ERR_SNTP_FAILED) != 0);
    assert(logger::error_flags_get() == logger::ERR_NONE);

    // 5) DS3231 OSF set (dead coin cell) must report ERR_DS3231_OSF BEFORE SNTP clears OSF
    g_sntp_online = true;
    host_sim::g_ds3231_osf = true;
    g_network_epoch = 1733502440ULL;
    std::array<uint16_t, 16> c5{};
    c5[2] = 5;
    assert(service.upload_data(c5, host_sim::g_time_us));
    assert((g_last_error_flags & logger::ERR_DS3231_OSF) != 0);
    assert(!host_sim::g_ds3231_osf); // SNTP sync cleared OSF afterward
    assert(rtc.ds3231_status() == logger::Ds3231Status::Ok);
    assert(service.current_error_flags() == logger::ERR_NONE);

    // 6) Unseeded 1970 clock + unreachable DS3231: ERR_DS3231_I2C re-asserts across uploads until fixed
    g_sntp_online = false;
    host_sim::g_ds3231_present = false;
    host_sim::g_aon_epoch = 360ULL;
    std::array<uint16_t, 16> c6{};
    c6[1] = 9;
    service.store_data(c6, host_sim::g_time_us);
    assert(storage.pending_count() == 1);
    const size_t batch_idx_before_c6 = g_batch_error_flags.size();
    assert(service.upload_data(c6, host_sim::g_time_us));
    assert((g_batch_error_flags[batch_idx_before_c6] & logger::ERR_DS3231_I2C) != 0);
    assert((g_batch_error_flags[batch_idx_before_c6] & logger::ERR_SNTP_FAILED) != 0);
    // Subsequent flush batch still reports ongoing ERR_DS3231_I2C, while one-shot SNTP cleared
    assert((g_last_error_flags & logger::ERR_DS3231_I2C) != 0);
    assert((g_last_error_flags & logger::ERR_SNTP_FAILED) == 0);
    assert(storage.pending_count() == 0);
    assert(g_db_rows.size() == 8);
    assert(g_db_rows[6].timestamp == 360ULL);
    assert(g_db_rows[7].timestamp == 360ULL);
    // Live check still sees DS3231 unreachable even after HTTP 2xx cleared one-shot bits
    assert((service.current_error_flags() & logger::ERR_DS3231_I2C) != 0);

    // Formatting sanity check
    char fmt_buf[128];
    logger::format_error_flags(logger::ERR_DS3231_OSF | logger::ERR_WDT_REBOOT, fmt_buf, sizeof(fmt_buf));
    assert(std::strcmp(fmt_buf, "0x0011 (DS3231_OSF,WDT_REBOOT)") == 0);
    g_sntp_online = true;
    host_sim::g_ds3231_present = true;
}

static void feed_cli(logger::SerialCli& cli, const std::string& input) {
    for (unsigned char ch : input) {
        g_serial_rx_queue.push_back(ch);
    }
    while (!g_serial_rx_queue.empty()) {
        cli.poll();
    }
}

static void test_serial_cli() {
    std::memset(g_sim_flash, 0xFF, sizeof(g_sim_flash));
    logger::error_flags_clear_all();
    logger::pulse_counter_init();
    host_sim::g_ds3231_present = true;
    host_sim::g_ds3231_osf     = false;
    host_sim::g_ds3231_epoch   = 1733501000ULL;
    g_api_online               = true;
    g_sntp_online              = true;
    g_wifi_connected           = true;
    g_wifi_reconnect_calls     = 0;
    g_serial_rx_queue.clear();
    host_sim::g_getchar_hook   = &host_getchar_stub;

    logger::RuntimeConfig cfg;
    cfg.init();
    logger::FlashStorage storage;
    storage.init();
    logger::RtcManager rtc;
    rtc.init();
    logger::WifiManager wifi;
    wifi.init(&cfg);
    logger::LoggerService service(rtc, storage, cfg);
    logger::SerialCli cli(cfg, storage, rtc, wifi, service);

    // Silence stdout into a temp pipe? Keep normal output or capture via freopen?
    // Keeping stdout visible lets us verify output, while asserting exact state transitions.
    logger::set_logs_enabled(false);
    cli.begin();

    // 1) Seed baseline Wi-Fi & API, then verify .cancel in WifiPass & ApiToken preserves prior values
    assert(cfg.set_wifi("OrigSSID", "OrigPass"));
    assert(cfg.set_api("https://orig.example.org/api", "OrigToken"));

    feed_cli(cli, "wifi set\nNewSSID\n.cancel\n");
    assert(std::strcmp(cfg.wifi_ssid(), "OrigSSID") == 0);
    assert(std::strcmp(cfg.wifi_password(), "OrigPass") == 0);

    feed_cli(cli, "api set\nhttps://new.example.org/hook\n.cancel\n");
    assert(std::strcmp(cfg.push_url(), "https://orig.example.org/api") == 0);
    assert(std::strcmp(cfg.api_token(), "OrigToken") == 0);

    // Also verify Ctrl+C cancels interactive prompt cleanly
    feed_cli(cli, "wifi set\nPartial\x03");
    assert(std::strcmp(cfg.wifi_ssid(), "OrigSSID") == 0);

    // 2) Multi-space one-line commands & extra separator spaces between SSID and password
    const int reconn_before = g_wifi_reconnect_calls;
    feed_cli(cli, "wifi  set   FieldNet   pw_clean\n");
    assert(std::strcmp(cfg.wifi_ssid(), "FieldNet") == 0);
    assert(std::strcmp(cfg.wifi_password(), "pw_clean") == 0);
    assert(g_wifi_reconnect_calls == reconn_before + 1);

    // 3) Full-length api set <191-char URL> <127-char token> must not truncate
    std::string max_url = "https://example.org/";
    max_url.append(logger::RuntimeConfig::MAX_URL_LEN - max_url.size(), 'a');
    std::string max_tok(logger::RuntimeConfig::MAX_TOKEN_LEN, 't');
    assert(max_url.size() == logger::RuntimeConfig::MAX_URL_LEN);
    assert(max_tok.size() == logger::RuntimeConfig::MAX_TOKEN_LEN);
    feed_cli(cli, "api  set  " + max_url + "  " + max_tok + "\n");
    assert(std::strcmp(cfg.push_url(), max_url.c_str()) == 0);
    assert(std::strcmp(cfg.api_token(), max_tok.c_str()) == 0);

    // 4) Arrow escape sequences ignored & multi-space commands work
    feed_cli(cli, "\x1b[A\x1b[Ddevice   set   lys-cli-test-09\n");
    assert(std::strcmp(cfg.device_id(), "lys-cli-test-09") == 0);

    feed_cli(cli, "interval   set   180\n");
    assert(cfg.interval_seconds() == 180);
    assert(logger::pulse_counter_get_interval_seconds() == 180);

    feed_cli(cli, "rtc   set   1733600000\n");
    assert(host_sim::g_ds3231_epoch == 1733600000ULL);

    // Test general sync command: forces all clocks (DS3231 + AON) to SNTP even within <30s, plus failure cases
    g_wifi_connected = true;
    g_sntp_online    = true;
    g_network_epoch  = 1733600500ULL;
    feed_cli(cli, "sync\n");
    assert(host_sim::g_ds3231_epoch == 1733600500ULL);
    assert(host_sim::g_aon_epoch == 1733600500ULL);

    g_network_epoch  = 1733600505ULL; // Only 5s drift (< 30s threshold): 'sync' must still update both clocks
    feed_cli(cli, "sync\n");
    assert(host_sim::g_ds3231_epoch == 1733600505ULL);
    assert(host_sim::g_aon_epoch == 1733600505ULL);

    g_sntp_online   = false;
    g_network_epoch = 1733600999ULL;
    feed_cli(cli, "sync\n");
    assert(host_sim::g_ds3231_epoch == 1733600505ULL);

    g_wifi_connected = false;
    g_sntp_online    = true;
    feed_cli(cli, "sync\n? sync\n");
    assert(host_sim::g_ds3231_epoch == 1733600505ULL);
    g_wifi_connected = true;

    // Verify Israel local time (IST/IDT) across winter and 2026 DST boundaries
    char il_buf[32]{};
    // 2026-03-26 23:59:59 UTC -> 2026-03-27 01:59:59 IST
    assert(std::strcmp(logger::format_israel_time(1774569599ULL, il_buf, sizeof(il_buf)),
                       "2026-03-27 01:59:59 IST") == 0);
    // 2026-03-27 00:00:00 UTC -> 2026-03-27 03:00:00 IDT (spring forward)
    assert(std::strcmp(logger::format_israel_time(1774569600ULL, il_buf, sizeof(il_buf)),
                       "2026-03-27 03:00:00 IDT") == 0);
    // 2026-10-24 22:59:59 UTC -> 2026-10-25 01:59:59 IDT
    assert(std::strcmp(logger::format_israel_time(1792882799ULL, il_buf, sizeof(il_buf)),
                       "2026-10-25 01:59:59 IDT") == 0);
    // 2026-10-24 23:00:00 UTC -> 2026-10-25 01:00:00 IST (fall back)
    assert(std::strcmp(logger::format_israel_time(1792882800ULL, il_buf, sizeof(il_buf)),
                       "2026-10-25 01:00:00 IST") == 0);

    // Exercise rtc and unified status/config/debug CLI aliases with Israel time & diagnostics
    feed_cli(cli, "rtc\nstatus\nconfig\ndebug\n? config\n");

    // 5) ? <topic>, logs on/off, data clear CONFIRM, config clear
    feed_cli(cli, "? wifi\n?  api\nhelp   rtc\n");
    feed_cli(cli, "logs  on\n");
    assert(logger::logs_enabled());
    feed_cli(cli, "logs  off\n");
    assert(!logger::logs_enabled());

    std::array<uint16_t, 16> rec{};
    rec[0] = 3;
    assert(storage.append(1733600000ULL, rec));
    assert(storage.pending_count() == 1);
    feed_cli(cli, "data\n");
    feed_cli(cli, "data  clear\n");
    assert(storage.pending_count() == 1);
    feed_cli(cli, "data  clear  CONFIRM\n");
    assert(storage.pending_count() == 0);

    feed_cli(cli, "config  clear\n");
    assert(!cfg.is_from_flash());
    assert(cfg.interval_seconds() == logger::DIFF_SECONDS);

    host_sim::g_getchar_hook = nullptr;
    g_serial_rx_queue.clear();
}

static void test_upload_retry_and_batching() {
    std::memset(g_sim_flash, 0xFF, sizeof(g_sim_flash));
    logger::error_flags_clear_all();
    logger::pulse_counter_init();
    host_sim::g_ds3231_present = true;
    host_sim::g_ds3231_osf     = false;
    host_sim::g_ds3231_epoch   = 1733700000ULL;
    host_sim::g_time_us        = 5000000ULL;
    g_sntp_online              = true;
    g_network_epoch            = 1733700000ULL;
    g_db_rows.clear();
    g_batch_error_flags.clear();

    logger::RuntimeConfig cfg;
    cfg.init();
    logger::FlashStorage storage;
    storage.init();
    logger::RtcManager rtc;
    rtc.init();
    logger::LoggerService service(rtc, storage, cfg);

    // 1) Invalid/unreachable server: single interval upload fails, stores offline,
    //    and leaves backlog_retry_allowed() == false (no 5s infinite retry loop).
    g_api_online = false;
    std::array<uint16_t, 16> c{};
    c[0] = 4;
    assert(!service.upload_data(c, host_sim::g_time_us));
    assert(storage.pending_count() == 1);
    assert(!service.backlog_retry_allowed());

    // Store 2 more offline records (total 3 < 16).
    c[0] = 5;
    service.store_data(c, host_sim::g_time_us);
    c[0] = 6;
    service.store_data(c, host_sim::g_time_us);
    assert(storage.pending_count() == 3);

    // 2) Come back online: flush_pending_storage() pushes all 3 (< 16) in a single batch.
    g_api_online = true;
    const size_t drained_small = service.flush_pending_storage();
    assert(drained_small == 3);
    assert(storage.pending_count() == 0);
    assert(!service.backlog_retry_allowed());
    assert(g_db_rows.size() == 3);

    // 3) Queue 20 (> 16) offline records: first flush drains 16 and keeps backlog_retry_allowed() == true.
    for (uint16_t i = 0; i < 20; ++i) {
        std::array<uint16_t, 16> r{};
        r[1] = static_cast<uint16_t>(i + 1);
        assert(storage.append(1733700100ULL + i * 60ULL, r));
    }
    assert(storage.pending_count() == 20);
    assert(service.flush_pending_storage() == API_BATCH_SIZE);
    assert(storage.pending_count() == 4);
    assert(service.backlog_retry_allowed());

    // 4) If the server drops mid-drain, the next batch fails and stops retrying immediately.
    g_api_online = false;
    assert(service.flush_pending_storage() == 0);
    assert(storage.pending_count() == 4);
    assert(!service.backlog_retry_allowed());

    // 5) Once server returns, the remaining 4 (< 16) drain in one batch.
    g_api_online = true;
    assert(service.flush_pending_storage() == 4);
    assert(storage.pending_count() == 0);
    assert(!service.backlog_retry_allowed());
    assert(g_db_rows.size() == 23);
}

static void test_wifi_clock_seed_breadcrumbs_and_pin_finder() {
    std::memset(g_sim_flash, 0xFF, sizeof(g_sim_flash));
    logger::error_flags_clear_all();
    host_sim::g_ds3231_present = true;
    host_sim::g_ds3231_osf     = true;
    host_sim::g_ds3231_epoch   = 0;
    host_sim::g_aon_epoch      = 120ULL;
    host_sim::g_time_us        = 42000000ULL;

    // 1) Watchdog crash-breadcrumb capture & stage tracking
    watchdog_hw->scratch[1] = 2;
    watchdog_hw->scratch[2] = static_cast<uint32_t>(logger::BootStage::SntpDns);
    watchdog_hw->scratch[3] = 95;
    logger::diag_capture_boot_reset(true);
    const auto& bc = logger::diag_crash_breadcrumb();
    assert(bc.reboot_was_watchdog);
    assert(bc.wdt_count == 2);
    assert(bc.last_stage == static_cast<uint32_t>(logger::BootStage::SntpDns));
    assert(bc.last_uptime_s == 95);
    assert(std::strcmp(logger::boot_stage_name(bc.last_stage), "SntpDns") == 0);
    logger::diag_set_stage(logger::BootStage::MainLoop);
    assert(watchdog_hw->scratch[2] == static_cast<uint32_t>(logger::BootStage::MainLoop));
    assert(watchdog_hw->scratch[3] == 42);

    // 2) seed_clock_from_wifi() seeds DS3231 + AON on Wi-Fi connect and latches ERR_SNTP_FAILED on failure
    logger::RuntimeConfig cfg;
    cfg.init();
    logger::FlashStorage storage;
    storage.init();
    logger::RtcManager rtc;
    rtc.init();
    logger::LoggerService service(rtc, storage, cfg);

    g_api_online = true;
    g_sntp_online = false;
    assert(!service.seed_clock_from_wifi());
    assert((logger::error_flags_get() & logger::ERR_SNTP_FAILED) != 0);

    logger::error_flags_clear_all();
    g_sntp_online = true;
    g_network_epoch = 1774569600ULL;
    assert(service.seed_clock_from_wifi());
    assert(host_sim::g_ds3231_epoch == 1774569600ULL);
    assert(host_sim::g_aon_epoch == 1774569600ULL);
    assert(!host_sim::g_ds3231_osf);

    // 3) Pin finder covers all 26 user header GPIOs (excluding CYW43 GP23,24,25,29) & classifies I2C pairs
    assert(logger::USER_HEADER_GPIOS.size() == 26);
    for (uint8_t g : logger::USER_HEADER_GPIOS) {
        assert(g != 23 && g != 24 && g != 25 && g != 29);
        assert(logger::physical_header_pin(g) >= 1 && logger::physical_header_pin(g) <= 34);
    }
    assert(logger::physical_header_pin(20) == 26);
    assert(logger::physical_header_pin(21) == 27);
    assert(logger::classify_i2c_pair(20, 21) == logger::I2cPairCompat::HardwareI2c0);
    assert(logger::classify_i2c_pair(21, 20) == logger::I2cPairCompat::SwappedI2c0);
    assert(logger::classify_i2c_pair(26, 27) == logger::I2cPairCompat::HardwareI2c1);
    assert(logger::classify_i2c_pair(27, 26) == logger::I2cPairCompat::SwappedI2c1);
    assert(logger::classify_i2c_pair(22, 28) == logger::I2cPairCompat::NonHardware);
    assert(logger::i2c_pair_lysimeter_conflict_mask(20, 21) == 0);
    assert(logger::i2c_pair_lysimeter_conflict_mask(2, 3) == 0x0003u);
}

static void feed_analyzer_and_main(logger::SignalAnalyzer& analyzer,
                                   uint32_t sample_word,
                                   size_t ticks,
                                   std::vector<logger::AnalyzerClickEvent>& events) {
    for (size_t t = 0; t < ticks; ++t) {
        std::array<uint16_t, logger::NUM_CHANNELS> counts{};
        logger::pulse_counter_peek(counts);
        if (analyzer.process_sample_word(sample_word, counts[analyzer.channel()])) {
            logger::pulse_counter_process_samples(&sample_word, 1);
            logger::pulse_counter_peek(counts);
        }
        logger::AnalyzerClickEvent ev{};
        while (analyzer.pop_click_event(ev)) {
            ev.main_count = counts[analyzer.channel()];
            events.push_back(ev);
        }
    }
}

static void test_signal_analyzer() {
    const uint32_t all_high = 0xFFFFFFFFu;
    const uint32_t ch0_low  = all_high & ~(1u << logger::CHANNEL_GPIOS[0]);

    // 1) Pour test on Lysimeter 1 (Ch 0, GP2) @ 10 kHz (1 tick = 0.1 ms = 100 us)
    logger::error_flags_clear_all();
    logger::pulse_counter_init();
    logger::SignalAnalyzer analyzer;
    analyzer.reset(0, logger::PIO_SAMPLE_HZ, logger::SIGNAL_ANALYZER_OVERSAMPLE);
    std::vector<logger::AnalyzerClickEvent> events;

    // Initial idle HIGH (50 ms)
    feed_analyzer_and_main(analyzer, all_high, 500, events);
    // Isolated 0.8 ms EMI spike -> rejected as noise, main counter also rejects
    feed_analyzer_and_main(analyzer, ch0_low, 8, events);
    feed_analyzer_and_main(analyzer, all_high, 600, events);

    // Click #1: noisy closure (2.0ms L + 1.0ms H + 1.0ms L + 1.0ms H + 35.0ms L = 40.0ms span, 6 edges)
    feed_analyzer_and_main(analyzer, ch0_low, 20, events);
    feed_analyzer_and_main(analyzer, all_high, 10, events);
    feed_analyzer_and_main(analyzer, ch0_low, 10, events);
    feed_analyzer_and_main(analyzer, all_high, 10, events);
    feed_analyzer_and_main(analyzer, ch0_low, 350, events);
    // 25 ms HIGH then 3.0 ms rock-back rebound (ends at 40 + 25 + 3 = 68 ms < 80 ms debounce), then 132 ms HIGH
    feed_analyzer_and_main(analyzer, all_high, 250, events);
    feed_analyzer_and_main(analyzer, ch0_low, 30, events);
    feed_analyzer_and_main(analyzer, all_high, 1320, events);

    // Clicks #2..#5: 4 clean 40.0 ms pulses at 200 ms period (5.0 tips/s)
    for (int k = 0; k < 4; ++k) {
        feed_analyzer_and_main(analyzer, ch0_low, 400, events);
        feed_analyzer_and_main(analyzer, all_high, 1600, events);
    }

    analyzer.finish();
    std::array<uint16_t, logger::NUM_CHANNELS> final_counts{};
    logger::pulse_counter_snapshot_and_reset(final_counts);
    logger::PulseHealthInfo health{};
    logger::pulse_counter_get_health(health);
    {
        logger::AnalyzerClickEvent ev{};
        while (analyzer.pop_click_event(ev)) {
            ev.main_count = final_counts[0];
            events.push_back(ev);
        }
    }

    const auto r = analyzer.build_report(final_counts[0], health);
    assert(r.channel == 0);
    assert(r.gpio == logger::CHANNEL_GPIOS[0]);
    assert(r.physical_clicks == 5);
    assert(events.size() == 5);
    assert(events[0].edge_count == 6);
    assert(events[0].bounce_ms_x10 == 50); // 40.0 ms span - 35.0 ms contiguous LOW = 5.0 ms
    assert(r.noise_glitch_events == 1);
    assert(r.max_noise_spike_ms_x10 == 8);
    assert(r.rebound_events == 1);
    assert(r.main_fw_clicks == 5);
    assert(r.rec_simulated_clicks == 5);
    assert(r.max_tip_rate_hz_x10 == 50); // 5.0 tips/s
    assert(!r.warn_no_clicks);
    assert(!r.warn_main_mismatch);
    assert(r.rec_glitch_filter_ms >= 3 && r.rec_glitch_filter_ms <= 15);
    assert(r.rec_debounce_ms >= 80 && r.rec_debounce_ms <= 150);

    // 2) Late rock-back rebound @ 95 ms (40ms tip + 50ms HIGH + 8ms LOW = 98 ms > current 80 ms DEBOUNCE_MS)
    //    Main firmware (DEBOUNCE_MS=80) double-counts it, while analyzer recommends DEBOUNCE_MS >= 120 ms and fixes it!
    logger::error_flags_clear_all();
    logger::pulse_counter_init();
    analyzer.reset(0, logger::PIO_SAMPLE_HZ, logger::SIGNAL_ANALYZER_OVERSAMPLE);
    events.clear();
    feed_analyzer_and_main(analyzer, all_high, 500, events);
    for (int k = 0; k < 3; ++k) {
        feed_analyzer_and_main(analyzer, ch0_low, 400, events);  // 40 ms tip
        feed_analyzer_and_main(analyzer, all_high, 500, events); // 50 ms gap
        feed_analyzer_and_main(analyzer, ch0_low, 80, events);   // 8 ms rock-back @ 90..98 ms
        feed_analyzer_and_main(analyzer, all_high, 2020, events); // total period = 300 ms
    }
    analyzer.finish();
    logger::pulse_counter_snapshot_and_reset(final_counts);
    logger::pulse_counter_get_health(health);
    const auto r2 = analyzer.build_report(final_counts[0], health);
    assert(r2.physical_clicks == 3);
    assert(r2.rebound_events == 3);
    assert(r2.main_fw_clicks == 6); // Current 80 ms dead-time double-counted all 3 late rebounds
    assert(r2.warn_main_mismatch);
    assert(r2.rec_debounce_ms >= 115 && r2.rec_debounce_ms <= 225);
    assert(r2.rec_simulated_clicks == 3); // Recommended DEBOUNCE_MS eliminates all 3 double-counts

    // 3) Empty run with zero clicks -> warns cleanly
    logger::pulse_counter_init();
    analyzer.reset(0, logger::PIO_SAMPLE_HZ, logger::SIGNAL_ANALYZER_OVERSAMPLE);
    events.clear();
    feed_analyzer_and_main(analyzer, all_high, 1000, events);
    analyzer.finish();
    logger::pulse_counter_snapshot_and_reset(final_counts);
    logger::pulse_counter_get_health(health);
    const auto r3 = analyzer.build_report(final_counts[0], health);
    assert(r3.physical_clicks == 0);
    assert(r3.warn_no_clicks);

    // 4) Ground-truth recalibration: 4 ms EMI spike + 18 ms severe rock-back @ 100 ms fool initial clustering
    //    into counting >3 clicks, yet verify(3) solves directly for the exact safe (GLITCH_FILTER_MS, DEBOUNCE_MS) plateau!
    logger::error_flags_clear_all();
    logger::pulse_counter_init();
    analyzer.reset(0, logger::PIO_SAMPLE_HZ, logger::SIGNAL_ANALYZER_OVERSAMPLE);
    events.clear();
    feed_analyzer_and_main(analyzer, all_high, 500, events);
    // Isolated 4 ms EMI spike (> 2 ms threshold)
    feed_analyzer_and_main(analyzer, ch0_low, 40, events);
    feed_analyzer_and_main(analyzer, all_high, 1000, events);
    // 3 real 40 ms tips, each with an 18 ms rock-back pulse 70 ms after tip start (exceeds 12 ms rebound heuristic)
    for (int k = 0; k < 3; ++k) {
        feed_analyzer_and_main(analyzer, ch0_low, 400, events);
        feed_analyzer_and_main(analyzer, all_high, 300, events);
        feed_analyzer_and_main(analyzer, ch0_low, 180, events);
        feed_analyzer_and_main(analyzer, all_high, 2120, events); // 300 ms period
    }
    analyzer.finish();
    assert(analyzer.physical_clicks() == 7); // Initial clustering fooled by 4 ms EMI + 3x 18 ms rock-backs
    const auto solved = analyzer.solve_for_actual_clicks(3);
    assert(solved.found_exact);
    assert(solved.simulated_clicks == 3);
    assert(solved.rec_glitch_filter_ms >= 5 && solved.rec_glitch_filter_ms <= 15);
    assert(solved.rec_debounce_ms >= 90 && solved.rec_debounce_ms <= 220);

    // Impossible target (> max wires closures seen) reports hardware under-count cause
    const auto impossible = analyzer.solve_for_actual_clicks(25);
    assert(!impossible.found_exact);
    assert(impossible.max_achievable < 25);
}

int main() {
    test_pio_dma_debounce_16ch();
    test_runtime_config_and_url_parser();
    test_flash_soa_storage_and_wear_leveling();
    test_rtc_sync_and_logger_service();
    test_serial_cli();
    test_upload_retry_and_batching();
    test_wifi_clock_seed_breadcrumbs_and_pin_finder();
    test_signal_analyzer();
    std::printf("ALL HOST TESTS PASSED (16ch PIO+DMA filter, error_flags bitmap, runtime Flash config, Flash SoA, conditional RTC sync, HTTPS upload, Serial CLI, Debug/PinFinder, SignalAnalyzer)\n");
    return 0;
}
