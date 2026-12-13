/**
 * @file diag.hpp
 * @brief Lightweight crash-breadcrumb registers (RP2350 watchdog scratch[2..3]) and network diagnostic state.
 */
#pragma once

#include "hardware/structs/watchdog.h"
#include "hardware/timer.h"

#include <cstdint>

#ifndef HOST_TEST
extern "C" {
extern uint8_t __StackBottom[];
}
#endif

namespace logger {

enum class BootStage : uint32_t {
    Boot     = 1,
    MainLoop = 2,
    RtcI2c   = 3,
    SntpDns  = 4,
    SntpUdp  = 5,
    HttpDns  = 6,
    HttpTcp  = 7,
    FlashIo  = 8,
    CliCmd   = 9
};

enum class NetStageError : uint8_t {
    NotRun = 0,
    Ok,
    WifiOffline,
    DnsStartErr,
    DnsTimeout,
    DnsNoAddr,
    UdpAllocErr,
    UdpSendErr,
    SntpTimeout,
    BadNtpPacket,
    HttpInvalidUrl,
    HttpSocketErr,
    HttpConnectErr,
    HttpTimeout,
    HttpBadStatus
};

struct CrashBreadcrumb {
    bool     reboot_was_watchdog = false;
    uint32_t wdt_count           = 0;
    uint32_t last_stage          = 0;
    uint32_t last_uptime_s       = 0;
};

struct SntpDiagState {
    NetStageError last_err              = NetStageError::NotRun;
    int           last_lwip_err         = 0;
    uint32_t      attempt_count         = 0;
    uint32_t      success_count         = 0;
    uint32_t      last_attempt_uptime_s = 0;
    uint32_t      last_success_uptime_s = 0;
    uint64_t      last_epoch            = 0;
    char          resolved_ip[40]       = "0.0.0.0";
};

struct HttpDiagState {
    NetStageError last_err              = NetStageError::NotRun;
    int           last_status           = 0;
    int           last_lwip_err         = 0;
    uint32_t      last_attempt_uptime_s = 0;
    char          resolved_ip[40]       = "0.0.0.0";
};

inline CrashBreadcrumb g_boot_breadcrumb{};

inline const char* boot_stage_name(uint32_t stage) {
    switch (static_cast<BootStage>(stage)) {
        case BootStage::Boot:     return "Boot";
        case BootStage::MainLoop: return "MainLoop";
        case BootStage::RtcI2c:   return "RtcI2c";
        case BootStage::SntpDns:  return "SntpDns";
        case BootStage::SntpUdp:  return "SntpUdp";
        case BootStage::HttpDns:  return "HttpDns";
        case BootStage::HttpTcp:  return "HttpTcp";
        case BootStage::FlashIo:  return "FlashIo";
        case BootStage::CliCmd:   return "CliCmd";
        default:                  return "None";
    }
}

inline const char* net_stage_err_name(NetStageError err) {
    switch (err) {
        case NetStageError::NotRun:         return "not_run";
        case NetStageError::Ok:             return "ok";
        case NetStageError::WifiOffline:    return "wifi_offline";
        case NetStageError::DnsStartErr:    return "dns_start_err";
        case NetStageError::DnsTimeout:     return "dns_timeout";
        case NetStageError::DnsNoAddr:      return "dns_no_addr";
        case NetStageError::UdpAllocErr:    return "udp_alloc_err";
        case NetStageError::UdpSendErr:     return "udp_send_err";
        case NetStageError::SntpTimeout:    return "sntp_timeout";
        case NetStageError::BadNtpPacket:   return "bad_ntp_packet";
        case NetStageError::HttpInvalidUrl: return "http_invalid_url";
        case NetStageError::HttpSocketErr:  return "http_socket_err";
        case NetStageError::HttpConnectErr: return "http_connect_err";
        case NetStageError::HttpTimeout:    return "http_timeout";
        case NetStageError::HttpBadStatus:  return "http_bad_status";
    }
    return "unknown";
}

inline void diag_capture_boot_reset(bool wdt_reboot) {
    g_boot_breadcrumb.reboot_was_watchdog = wdt_reboot;
    g_boot_breadcrumb.wdt_count           = watchdog_hw->scratch[1];
    g_boot_breadcrumb.last_stage          = watchdog_hw->scratch[2];
    g_boot_breadcrumb.last_uptime_s       = watchdog_hw->scratch[3];
}

inline const CrashBreadcrumb& diag_crash_breadcrumb() {
    return g_boot_breadcrumb;
}

inline void diag_set_stage(BootStage stage) {
    watchdog_hw->scratch[2] = static_cast<uint32_t>(stage);
    watchdog_hw->scratch[3] = static_cast<uint32_t>(time_us_64() / 1000000ULL);
}

inline uint32_t diag_estimate_stack_free_bytes() {
#ifndef HOST_TEST
    volatile uint8_t stack_marker = 0;
    const uintptr_t cur_sp = reinterpret_cast<uintptr_t>(&stack_marker);
    const uintptr_t bottom = reinterpret_cast<uintptr_t>(__StackBottom);
    return (cur_sp > bottom) ? static_cast<uint32_t>(cur_sp - bottom) : 0u;
#else
    return 4096u;
#endif
}

} // namespace logger
