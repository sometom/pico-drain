#include "runtime_config.hpp"
#include "api.h"
#include "config.hpp"
#include "error_flags.hpp"
#include "flash_helpers.hpp"

#include <cstddef>
#include <cstdlib>
#include <cstring>

namespace logger {

namespace {

inline constexpr uint32_t CONFIG_MAGIC        = 0x4C595343u; // "LYSC"
inline constexpr uint32_t CONFIG_VERSION      = 2u;
inline constexpr uint32_t CONFIG_FLASH_OFFSET = PICO_FLASH_SIZE_BYTES - TOTAL_STORAGE_BYTES - CONFIG_STORAGE_BYTES;

struct PersistedConfig {
    uint32_t magic;
    uint32_t version;
    uint32_t interval_seconds;
    char     device_id[RuntimeConfig::MAX_DEVICE_ID_LEN + 1];
    char     wifi_ssid[RuntimeConfig::MAX_SSID_LEN + 1];
    char     wifi_password[RuntimeConfig::MAX_PASS_LEN + 1];
    char     push_url[RuntimeConfig::MAX_URL_LEN + 1];
    char     api_token[RuntimeConfig::MAX_TOKEN_LEN + 1];
    uint32_t crc32;
};

static_assert(sizeof(PersistedConfig) <= (2U * FLASH_PAGE_SIZE), "PersistedConfig exceeds 512 bytes");

uint32_t compute_crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = static_cast<uint32_t>(-(static_cast<int32_t>(crc & 1u)));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

void copy_cstr(char* dst, size_t dst_cap, const char* src) {
    if (!dst || dst_cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    const size_t n = std::strlen(src);
    const size_t copy_len = (n < dst_cap - 1) ? n : (dst_cap - 1);
    std::memcpy(dst, src, copy_len);
    dst[copy_len] = '\0';
}

bool is_valid_device_id(const char* id) {
    if (!id || id[0] == '\0') return false;
    const size_t len = std::strlen(id);
    if (len > RuntimeConfig::MAX_DEVICE_ID_LEN) return false;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char ch = static_cast<unsigned char>(id[i]);
        if (ch <= 0x20 || ch >= 0x7F || ch == '"' || ch == '\\') return false;
    }
    return true;
}

} // namespace

bool parse_url(const char* url, ParsedUrl& out) {
    if (!url || url[0] == '\0') return false;
    const size_t len = std::strlen(url);
    if (len > RuntimeConfig::MAX_URL_LEN) return false;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char ch = static_cast<unsigned char>(url[i]);
        if (ch <= 0x20 || ch == 0x7F) return false;
    }

    const char* rest = nullptr;
    if (std::strncmp(url, "https://", 8) == 0) {
        out.use_tls = true;
        out.port    = 443;
        rest        = url + 8;
    } else if (std::strncmp(url, "http://", 7) == 0) {
        out.use_tls = false;
        out.port    = 80;
        rest        = url + 7;
    } else {
        return false;
    }

    const char* slash = std::strchr(rest, '/');
    const char* qmark = std::strchr(rest, '?');
    const char* auth_end = nullptr;
    if (slash && qmark) {
        auth_end = (slash < qmark) ? slash : qmark;
    } else if (slash) {
        auth_end = slash;
    } else if (qmark) {
        auth_end = qmark;
    } else {
        auth_end = url + len;
    }

    const size_t auth_len = static_cast<size_t>(auth_end - rest);
    if (auth_len == 0) return false;

    const char* colon = static_cast<const char*>(std::memchr(rest, ':', auth_len));
    size_t host_len = auth_len;
    if (colon) {
        host_len = static_cast<size_t>(colon - rest);
        const char* port_str = colon + 1;
        const size_t port_len = static_cast<size_t>(auth_end - port_str);
        if (port_len == 0 || port_len > 5) return false;
        uint32_t port_val = 0;
        for (size_t i = 0; i < port_len; ++i) {
            if (port_str[i] < '0' || port_str[i] > '9') return false;
            port_val = port_val * 10u + static_cast<uint32_t>(port_str[i] - '0');
        }
        if (port_val == 0 || port_val > 65535u) return false;
        out.port = static_cast<uint16_t>(port_val);
    }

    if (host_len == 0 || host_len >= sizeof(out.host)) return false;
    std::memcpy(out.host, rest, host_len);
    out.host[host_len] = '\0';

    if (auth_end[0] == '\0') {
        std::strcpy(out.path, "/");
    } else if (auth_end[0] == '?') {
        if (std::strlen(auth_end) + 1 >= sizeof(out.path)) return false;
        out.path[0] = '/';
        std::strcpy(out.path + 1, auth_end);
    } else {
        if (std::strlen(auth_end) >= sizeof(out.path)) return false;
        std::strcpy(out.path, auth_end);
    }
    return true;
}

void RuntimeConfig::load_defaults() {
    interval_seconds_ = DIFF_SECONDS;
    copy_cstr(device_id_, sizeof(device_id_), API_DEVICE_ID);
    copy_cstr(wifi_ssid_, sizeof(wifi_ssid_), API_WIFI_SSID);
    copy_cstr(wifi_password_, sizeof(wifi_password_), API_WIFI_PASSWORD);
    copy_cstr(push_url_, sizeof(push_url_), API_PUSH_URL);
    copy_cstr(api_token_, sizeof(api_token_), API_AUTH_TOKEN);
    from_flash_ = false;
}

void RuntimeConfig::init() {
    load_defaults();

    static PersistedConfig stored{};
    std::memset(&stored, 0, sizeof(stored));
    std::memcpy(&stored,
                reinterpret_cast<const void*>(flash_read_base() + CONFIG_FLASH_OFFSET),
                sizeof(PersistedConfig));

    if (stored.magic == 0xFFFFFFFFu) {
        return;
    }

    if (stored.magic != CONFIG_MAGIC || stored.version != CONFIG_VERSION) {
        error_flags_set(ERR_CONFIG_CRC);
        return;
    }

    const uint32_t expected_crc = compute_crc32(
        reinterpret_cast<const uint8_t*>(&stored),
        offsetof(PersistedConfig, crc32));
    if (stored.crc32 != expected_crc) {
        error_flags_set(ERR_CONFIG_CRC);
        return;
    }

    stored.device_id[MAX_DEVICE_ID_LEN] = '\0';
    stored.wifi_ssid[MAX_SSID_LEN]      = '\0';
    stored.wifi_password[MAX_PASS_LEN]  = '\0';
    stored.push_url[MAX_URL_LEN]        = '\0';
    stored.api_token[MAX_TOKEN_LEN]     = '\0';

    static ParsedUrl parsed{};
    parsed = ParsedUrl{};
    if (!is_valid_device_id(stored.device_id) ||
        stored.interval_seconds < MIN_INTERVAL_SEC ||
        stored.interval_seconds > MAX_INTERVAL_SEC ||
        stored.wifi_ssid[0] == '\0' ||
        !parse_url(stored.push_url, parsed)) {
        error_flags_set(ERR_CONFIG_CRC);
        return;
    }

    interval_seconds_ = stored.interval_seconds;
    copy_cstr(device_id_, sizeof(device_id_), stored.device_id);
    copy_cstr(wifi_ssid_, sizeof(wifi_ssid_), stored.wifi_ssid);
    copy_cstr(wifi_password_, sizeof(wifi_password_), stored.wifi_password);
    copy_cstr(push_url_, sizeof(push_url_), stored.push_url);
    copy_cstr(api_token_, sizeof(api_token_), stored.api_token);
    from_flash_ = true;
}

bool RuntimeConfig::save_to_flash() {
    static PersistedConfig rec{};
    std::memset(&rec, 0, sizeof(rec));
    rec.magic            = CONFIG_MAGIC;
    rec.version          = CONFIG_VERSION;
    rec.interval_seconds = interval_seconds_;
    copy_cstr(rec.device_id, sizeof(rec.device_id), device_id_);
    copy_cstr(rec.wifi_ssid, sizeof(rec.wifi_ssid), wifi_ssid_);
    copy_cstr(rec.wifi_password, sizeof(rec.wifi_password), wifi_password_);
    copy_cstr(rec.push_url, sizeof(rec.push_url), push_url_);
    copy_cstr(rec.api_token, sizeof(rec.api_token), api_token_);
    rec.crc32 = compute_crc32(
        reinterpret_cast<const uint8_t*>(&rec),
        offsetof(PersistedConfig, crc32));

    static uint8_t prog_buf[2U * FLASH_PAGE_SIZE];
    std::memset(prog_buf, 0xFF, sizeof(prog_buf));
    std::memcpy(prog_buf, &rec, sizeof(PersistedConfig));

    flash_safe_erase_sector(CONFIG_FLASH_OFFSET);
    flash_safe_program(CONFIG_FLASH_OFFSET, prog_buf, sizeof(prog_buf));

    from_flash_ = true;
    return true;
}

bool RuntimeConfig::set_device_id(const char* device_id) {
    if (!is_valid_device_id(device_id)) return false;
    copy_cstr(device_id_, sizeof(device_id_), device_id);
    return save_to_flash();
}

bool RuntimeConfig::set_interval_seconds(uint32_t interval_sec) {
    if (interval_sec < MIN_INTERVAL_SEC || interval_sec > MAX_INTERVAL_SEC) return false;
    interval_seconds_ = interval_sec;
    return save_to_flash();
}

bool RuntimeConfig::set_wifi(const char* ssid, const char* password) {
    if (!ssid || ssid[0] == '\0' || std::strlen(ssid) > MAX_SSID_LEN) return false;
    if (password && std::strlen(password) > MAX_PASS_LEN) return false;

    copy_cstr(wifi_ssid_, sizeof(wifi_ssid_), ssid);
    copy_cstr(wifi_password_, sizeof(wifi_password_), password ? password : "");
    return save_to_flash();
}

bool RuntimeConfig::set_api(const char* push_url, const char* auth_token) {
    ParsedUrl parsed{};
    if (!parse_url(push_url, parsed)) return false;
    if (auth_token && std::strlen(auth_token) > MAX_TOKEN_LEN) return false;

    copy_cstr(push_url_, sizeof(push_url_), push_url);
    copy_cstr(api_token_, sizeof(api_token_), auth_token ? auth_token : "");
    return save_to_flash();
}

bool RuntimeConfig::clear_to_defaults() {
    flash_safe_erase_sector(CONFIG_FLASH_OFFSET);
    load_defaults();
    return true;
}

} // namespace logger
