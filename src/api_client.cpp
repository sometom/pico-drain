#include "api.h"
#include "ca_certs.hpp"
#include "config.hpp"
#include "diag.hpp"
#include "log.hpp"
#include "runtime_config.hpp"

#include "hardware/timer.h"
#include "hardware/watchdog.h"
#include "lwip/altcp.h"
#include "lwip/altcp_tcp.h"
#include "lwip/altcp_tls.h"
#include "lwip/dns.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"
#include "mbedtls/ssl.h"
#include "pico/aon_timer.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

extern "C" time_t logger_mbedtls_time(time_t* t) {
    struct timespec ts{};
    aon_timer_get_time(&ts);
    if (t) *t = ts.tv_sec;
    return ts.tv_sec;
}

namespace logger {

namespace {

constexpr uint64_t NTP_UNIX_OFFSET = 2208988800ULL;

SntpDiagState g_sntp_diag{};
HttpDiagState g_http_diag{};

template <typename Pred>
bool wait_until_or_timeout(Pred&& done, uint32_t timeout_ms) {
    const uint32_t start = to_ms_since_boot(get_absolute_time());
    while (!done() && (to_ms_since_boot(get_absolute_time()) - start) < timeout_ms) {
        watchdog_update();
        sleep_ms(20);
    }
    return done();
}

struct DnsWait {
    std::atomic<uint32_t> active_gen{0};
    volatile uint32_t     done_gen{0};
    ip_addr_t             addr{};
};

DnsWait g_dns_wait{};

void dns_cb(const char*, const ip_addr_t* ipaddr, void* arg) {
    const uint32_t cb_gen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    if (cb_gen == 0 || cb_gen != g_dns_wait.active_gen.load(std::memory_order_acquire)) {
        return; // Late callback from an expired lookup: safely ignore without touching any stack frame.
    }
    if (ipaddr) {
        g_dns_wait.addr = *ipaddr;
    } else {
        ip_addr_set_zero(&g_dns_wait.addr);
    }
    g_dns_wait.done_gen = cb_gen;
}

bool resolve_host(const char* host,
                  ip_addr_t& out_ip,
                  uint32_t timeout_ms,
                  NetStageError& out_err,
                  int& out_lwip_err) {
    out_lwip_err = 0;
    if (ipaddr_aton(host, &out_ip)) {
        return true;
    }

    uint32_t req_gen = g_dns_wait.active_gen.fetch_add(1, std::memory_order_acq_rel) + 1u;
    if (req_gen == 0) {
        req_gen = g_dns_wait.active_gen.fetch_add(1, std::memory_order_acq_rel) + 1u;
    }
    g_dns_wait.done_gen = 0;
    ip_addr_set_zero(&g_dns_wait.addr);

    cyw43_arch_lwip_begin();
    const err_t err = dns_gethostbyname(
        host,
        &g_dns_wait.addr,
        dns_cb,
        reinterpret_cast<void*>(static_cast<uintptr_t>(req_gen)));
    cyw43_arch_lwip_end();

    if (err == ERR_OK) {
        g_dns_wait.active_gen.fetch_add(1, std::memory_order_release);
        out_ip = g_dns_wait.addr;
        return true;
    }
    if (err != ERR_INPROGRESS) {
        g_dns_wait.active_gen.fetch_add(1, std::memory_order_release);
        out_err = NetStageError::DnsStartErr;
        out_lwip_err = static_cast<int>(err);
        log_line("API", "DNS start failed for %s (err=%d)", host, static_cast<int>(err));
        return false;
    }

    wait_until_or_timeout([&]() { return g_dns_wait.done_gen == req_gen; }, timeout_ms);
    if (g_dns_wait.done_gen != req_gen) {
        g_dns_wait.active_gen.fetch_add(1, std::memory_order_release);
        out_err = NetStageError::DnsTimeout;
        log_line("API", "DNS timeout for %s", host);
        return false;
    }
    if (ip_addr_isany(&g_dns_wait.addr)) {
        out_err = NetStageError::DnsNoAddr;
        log_line("API", "DNS returned empty address for %s", host);
        return false;
    }
    out_ip = g_dns_wait.addr;
    return true;
}

struct NtpWait {
    volatile bool done       = false;
    volatile bool bad_packet = false;
    uint64_t      epoch      = 0;
};

void ntp_recv_cb(void* arg, struct udp_pcb*, struct pbuf* p, const ip_addr_t*, u16_t) {
    auto* w = static_cast<NtpWait*>(arg);
    if (p && p->tot_len >= 48) {
        const uint8_t mode    = pbuf_get_at(p, 0) & 0x07;
        const uint8_t stratum = pbuf_get_at(p, 1);
        if ((mode == 4 || mode == 5) && stratum > 0) {
            uint8_t sec_buf[4] = {0};
            pbuf_copy_partial(p, sec_buf, 4, 40);
            const uint32_t ntp_sec = (static_cast<uint32_t>(sec_buf[0]) << 24) |
                                     (static_cast<uint32_t>(sec_buf[1]) << 16) |
                                     (static_cast<uint32_t>(sec_buf[2]) << 8) |
                                     static_cast<uint32_t>(sec_buf[3]);
            if (ntp_sec > NTP_UNIX_OFFSET) {
                w->epoch = static_cast<uint64_t>(ntp_sec) - NTP_UNIX_OFFSET;
                w->done  = true;
            } else {
                w->bad_packet = true;
            }
        } else {
            w->bad_packet = true;
        }
    } else if (p) {
        w->bad_packet = true;
    }
    if (p) pbuf_free(p);
}

struct HttpTxState {
    const char*       request     = nullptr;
    size_t            request_len = 0;
    volatile bool     finished    = false;
    volatile bool     failed      = false;
    volatile int      lwip_err    = 0;
    int               status_code = 0;
    char              rx_buf[512] = {0};
    size_t            rx_len      = 0;
    struct altcp_pcb* pcb         = nullptr;
};

err_t http_recv_cb(void* arg, struct altcp_pcb* pcb, struct pbuf* p, err_t err) {
    auto* st = static_cast<HttpTxState*>(arg);
    if (!p || err != ERR_OK) {
        if (p) pbuf_free(p);
        if (err != ERR_OK) {
            st->failed = true;
            st->lwip_err = static_cast<int>(err);
        }
        st->finished = true;
        return ERR_OK;
    }
    const size_t copy_len = (p->tot_len < sizeof(st->rx_buf) - 1 - st->rx_len)
                          ? p->tot_len
                          : (sizeof(st->rx_buf) - 1 - st->rx_len);
    if (copy_len > 0) {
        pbuf_copy_partial(p, st->rx_buf + st->rx_len, static_cast<u16_t>(copy_len), 0);
        st->rx_len += copy_len;
        st->rx_buf[st->rx_len] = '\0';
    }
    altcp_recved(pcb, p->tot_len);
    pbuf_free(p);

    if (st->status_code == 0 && std::strncmp(st->rx_buf, "HTTP/1.", 7) == 0) {
        const char* sp = std::strchr(st->rx_buf, ' ');
        if (sp) st->status_code = std::atoi(sp + 1);
    }
    return ERR_OK;
}

void http_err_cb(void* arg, err_t err) {
    auto* st = static_cast<HttpTxState*>(arg);
    st->pcb      = nullptr;
    st->lwip_err = static_cast<int>(err);
    st->failed   = true;
    st->finished = true;
}

err_t http_connected_cb(void* arg, struct altcp_pcb* pcb, err_t err) {
    auto* st = static_cast<HttpTxState*>(arg);
    if (err != ERR_OK) {
        st->lwip_err = static_cast<int>(err);
        st->failed   = true;
        st->finished = true;
        return err;
    }
    if (!st->request || st->request_len == 0) {
        st->finished = true;
        return ERR_OK;
    }
    const err_t wr = altcp_write(pcb, st->request, static_cast<u16_t>(st->request_len), TCP_WRITE_FLAG_COPY);
    if (wr != ERR_OK) {
        st->lwip_err = static_cast<int>(wr);
        st->failed   = true;
        st->finished = true;
        return wr;
    }
    altcp_output(pcb);
    return ERR_OK;
}

struct altcp_tls_config* shared_tls_config() {
    static struct altcp_tls_config* s_tls_cfg = nullptr;
    if (!s_tls_cfg) {
        s_tls_cfg = altcp_tls_create_config_client(
            reinterpret_cast<const u8_t*>(ROOT_CA_BUNDLE_PEM),
            sizeof(ROOT_CA_BUNDLE_PEM));
        if (!s_tls_cfg) {
            log_line("API", "Failed to initialize mbedTLS Root CA config");
        }
    }
    return s_tls_cfg;
}

void close_altcp_safely(struct altcp_pcb*& pcb) {
    if (!pcb) return;
    altcp_arg(pcb, nullptr);
    altcp_recv(pcb, nullptr);
    altcp_err(pcb, nullptr);
    if (altcp_close(pcb) != ERR_OK) {
        altcp_abort(pcb);
    }
    pcb = nullptr;
}

bool perform_http_request(const ParsedUrl& url, const char* raw_request, int& out_status,
                          char* out_err_body, size_t out_err_cap) {
    if (out_err_body && out_err_cap > 0) out_err_body[0] = '\0';
    g_http_diag.last_attempt_uptime_s = static_cast<uint32_t>(time_us_64() / 1000000ULL);
    g_http_diag.last_status = 0;
    g_http_diag.last_lwip_err = 0;

    diag_set_stage(BootStage::HttpDns);
    ip_addr_t server_ip{};
    NetStageError dns_err = NetStageError::NotRun;
    int lwip_err = 0;
    if (!resolve_host(url.host, server_ip, API_HTTP_TIMEOUT_MS, dns_err, lwip_err)) {
        g_http_diag.last_err = dns_err;
        g_http_diag.last_lwip_err = lwip_err;
        return false;
    }
    ipaddr_ntoa_r(&server_ip, g_http_diag.resolved_ip, sizeof(g_http_diag.resolved_ip));

    diag_set_stage(BootStage::HttpTcp);
    static HttpTxState st{};
    st = HttpTxState{};
    st.request = raw_request;
    st.request_len = std::strlen(raw_request);

    cyw43_arch_lwip_begin();
    if (url.use_tls) {
        struct altcp_tls_config* tls_cfg = shared_tls_config();
        if (!tls_cfg) {
            cyw43_arch_lwip_end();
            g_http_diag.last_err = NetStageError::HttpSocketErr;
            return false;
        }
        st.pcb = altcp_tls_new(tls_cfg, IP_GET_TYPE(&server_ip));
        if (st.pcb) {
            auto* ssl = static_cast<mbedtls_ssl_context*>(altcp_tls_context(st.pcb));
            if (ssl) {
                mbedtls_ssl_set_hostname(ssl, url.host);
            }
        }
    } else {
        st.pcb = altcp_tcp_new_ip_type(IP_GET_TYPE(&server_ip));
    }

    if (!st.pcb) {
        cyw43_arch_lwip_end();
        g_http_diag.last_err = NetStageError::HttpSocketErr;
        log_line("API", "Failed to allocate %s socket", url.use_tls ? "TLS" : "TCP");
        return false;
    }

    altcp_arg(st.pcb, &st);
    altcp_recv(st.pcb, http_recv_cb);
    altcp_err(st.pcb, http_err_cb);
    const err_t err = altcp_connect(st.pcb, &server_ip, url.port, http_connected_cb);
    if (err != ERR_OK && st.pcb) {
        altcp_arg(st.pcb, nullptr);
        altcp_recv(st.pcb, nullptr);
        altcp_err(st.pcb, nullptr);
        altcp_abort(st.pcb);
        st.pcb = nullptr;
    }
    cyw43_arch_lwip_end();

    if (err != ERR_OK) {
        g_http_diag.last_err = NetStageError::HttpConnectErr;
        g_http_diag.last_lwip_err = static_cast<int>(err);
        log_line("API", "%s connect start failed (%d)", url.use_tls ? "TLS" : "TCP", static_cast<int>(err));
        return false;
    }

    uint32_t err_hdr_seen_ms = 0;
    wait_until_or_timeout(
        [&]() {
            if (st.finished) return true;
            if (st.status_code >= 200 && std::strstr(st.rx_buf, "\r\n\r\n") != nullptr) {
                if (st.status_code < 300) return true;
                if (st.rx_len >= sizeof(st.rx_buf) - 1) return true;
                const uint32_t now_ms = to_ms_since_boot(get_absolute_time());
                if (err_hdr_seen_ms == 0) {
                    err_hdr_seen_ms = now_ms;
                } else if ((now_ms - err_hdr_seen_ms) >= 250) {
                    return true;
                }
            }
            return false;
        },
        API_HTTP_TIMEOUT_MS);

    cyw43_arch_lwip_begin();
    close_altcp_safely(st.pcb);
    cyw43_arch_lwip_end();

    if (st.failed || st.status_code == 0) {
        g_http_diag.last_err = st.failed ? NetStageError::HttpConnectErr : NetStageError::HttpTimeout;
        g_http_diag.last_lwip_err = st.lwip_err;
        log_line("API", "%s request failed (%s:%u)",
                 url.use_tls ? "HTTPS" : "HTTP",
                 url.host,
                 static_cast<unsigned>(url.port));
        return false;
    }
    if (out_err_body && out_err_cap > 1) {
        const char* sep = std::strstr(st.rx_buf, "\r\n\r\n");
        if (sep) {
            const char* body = sep + 4;
            size_t out_pos = 0;
            for (size_t i = 0; body[i] != '\0' && out_pos + 1 < out_err_cap; ++i) {
                const unsigned char ch = static_cast<unsigned char>(body[i]);
                if (ch >= 0x20 && ch < 0x7F) {
                    out_err_body[out_pos++] = static_cast<char>(ch);
                } else if (ch == '\r' || ch == '\n') {
                    out_err_body[out_pos++] = ' ';
                }
            }
            out_err_body[out_pos] = '\0';
        }
    }
    out_status = st.status_code;
    g_http_diag.last_status = out_status;
    g_http_diag.last_err = (out_status >= 200 && out_status < 300)
                             ? NetStageError::Ok
                             : NetStageError::HttpBadStatus;
    return true;
}

} // namespace

const SntpDiagState& api_last_sntp_diag() {
    return g_sntp_diag;
}

const HttpDiagState& api_last_http_diag() {
    return g_http_diag;
}

bool api_get_wifi_timestamp(uint64_t& out_epoch) {
    ++g_sntp_diag.attempt_count;
    g_sntp_diag.last_attempt_uptime_s = static_cast<uint32_t>(time_us_64() / 1000000ULL);
    g_sntp_diag.last_lwip_err = 0;

    diag_set_stage(BootStage::SntpDns);
    ip_addr_t ntp_ip{};
    NetStageError dns_err = NetStageError::NotRun;
    int lwip_err = 0;
    if (!resolve_host(API_NTP_SERVER_HOST, ntp_ip, API_NTP_TIMEOUT_MS, dns_err, lwip_err)) {
        g_sntp_diag.last_err = dns_err;
        g_sntp_diag.last_lwip_err = lwip_err;
        return false;
    }
    ipaddr_ntoa_r(&ntp_ip, g_sntp_diag.resolved_ip, sizeof(g_sntp_diag.resolved_ip));

    diag_set_stage(BootStage::SntpUdp);
    NtpWait wait{};
    cyw43_arch_lwip_begin();
    struct udp_pcb* pcb = udp_new_ip_type(IPADDR_TYPE_ANY);
    if (!pcb) {
        cyw43_arch_lwip_end();
        g_sntp_diag.last_err = NetStageError::UdpAllocErr;
        return false;
    }
    udp_recv(pcb, ntp_recv_cb, &wait);
    struct pbuf* p = pbuf_alloc(PBUF_TRANSPORT, 48, PBUF_RAM);
    err_t send_err = ERR_MEM;
    if (p) {
        std::memset(p->payload, 0, 48);
        static_cast<uint8_t*>(p->payload)[0] = 0x1B;
        send_err = udp_sendto(pcb, p, &ntp_ip, API_NTP_SERVER_PORT);
        pbuf_free(p);
    }
    cyw43_arch_lwip_end();

    if (!p) {
        cyw43_arch_lwip_begin();
        udp_remove(pcb);
        cyw43_arch_lwip_end();
        g_sntp_diag.last_err = NetStageError::UdpAllocErr;
        log_line("TIME", "SNTP pbuf alloc failed");
        return false;
    }
    if (send_err != ERR_OK) {
        cyw43_arch_lwip_begin();
        udp_remove(pcb);
        cyw43_arch_lwip_end();
        g_sntp_diag.last_err = NetStageError::UdpSendErr;
        g_sntp_diag.last_lwip_err = static_cast<int>(send_err);
        log_line("TIME", "SNTP UDP send failed (err=%d)", static_cast<int>(send_err));
        return false;
    }

    wait_until_or_timeout([&]() { return wait.done; }, API_NTP_TIMEOUT_MS);

    cyw43_arch_lwip_begin();
    udp_remove(pcb);
    cyw43_arch_lwip_end();

    if (!wait.done || wait.epoch == 0) {
        g_sntp_diag.last_err = wait.bad_packet ? NetStageError::BadNtpPacket : NetStageError::SntpTimeout;
        log_line("TIME", "SNTP sync failed (%s -> %s)", API_NTP_SERVER_HOST, g_sntp_diag.resolved_ip);
        return false;
    }

    out_epoch = wait.epoch;
    ++g_sntp_diag.success_count;
    g_sntp_diag.last_err = NetStageError::Ok;
    g_sntp_diag.last_success_uptime_s = static_cast<uint32_t>(time_us_64() / 1000000ULL);
    g_sntp_diag.last_epoch = out_epoch;
    log_line("TIME", "SNTP sync epoch=%llu", static_cast<unsigned long long>(out_epoch));
    return true;
}

bool api_upload_records(const MeasurementRecord* records,
                        size_t count,
                        const char* device_id,
                        uint32_t error_flags,
                        const char* push_url,
                        const char* auth_token) {
    if (count == 0 || !records) return true;

    static ParsedUrl url{};
    url = ParsedUrl{};
    if (!parse_url(push_url, url)) {
        g_http_diag.last_err = NetStageError::HttpInvalidUrl;
        log_line("API", "Invalid push URL configured");
        return false;
    }

    const char* active_id = (device_id && device_id[0] != '\0') ? device_id : API_DEVICE_ID;
    static char body[2176];
    int pos = std::snprintf(
        body, sizeof(body),
        "{\"device_id\":\"%s\",\"error_flags\":%lu,\"records\":[",
        active_id,
        static_cast<unsigned long>(error_flags));

    for (size_t r = 0; r < count; ++r) {
        if (pos < 0 || static_cast<size_t>(pos) >= sizeof(body) - 160) return false;
        pos += std::snprintf(
            body + pos, sizeof(body) - static_cast<size_t>(pos),
            "%s{\"timestamp\":%llu,\"counters\":[",
            (r > 0) ? "," : "",
            static_cast<unsigned long long>(records[r].timestamp));
        for (size_t c = 0; c < NUM_CHANNELS; ++c) {
            pos += std::snprintf(
                body + pos, sizeof(body) - static_cast<size_t>(pos),
                "%u%s",
                static_cast<unsigned>(records[r].counters[c]),
                (c + 1 < NUM_CHANNELS) ? "," : "]}");
        }
    }
    pos += std::snprintf(body + pos, sizeof(body) - static_cast<size_t>(pos), "]}");
    if (pos <= 0 || static_cast<size_t>(pos) >= sizeof(body)) return false;

    const bool default_port = (url.use_tls && url.port == 443) || (!url.use_tls && url.port == 80);
    static char host_hdr[144];
    if (default_port) {
        std::snprintf(host_hdr, sizeof(host_hdr), "%s", url.host);
    } else {
        std::snprintf(host_hdr, sizeof(host_hdr), "%s:%u", url.host, static_cast<unsigned>(url.port));
    }

    static char auth_hdr[192];
    auth_hdr[0] = '\0';
    if (auth_token && auth_token[0] != '\0') {
        std::snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s\r\n", auth_token);
    }

    static char req[2688];
    const int n = std::snprintf(
        req, sizeof(req),
        "POST %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Content-Type: application/json\r\n"
        "%s"
        "Connection: close\r\n"
        "Content-Length: %d\r\n\r\n"
        "%s",
        url.path, host_hdr, auth_hdr, pos, body);

    if (n <= 0 || static_cast<size_t>(n) >= sizeof(req)) {
        log_line("API", "HTTP request buffer overflow");
        return false;
    }

    int status = 0;
    static char err_body[160];
    if (!perform_http_request(url, req, status, err_body, sizeof(err_body))) return false;
    if (status < 200 || status >= 300) {
        if (err_body[0] != '\0') {
            log_line("API", "POST %s returned HTTP %d: %s", url.path, status, err_body);
        } else {
            log_line("API", "POST %s returned HTTP %d", url.path, status);
        }
        return false;
    }
    return true;
}

bool api_probe_tcp(const char* push_url,
                   char* out_ip,
                   size_t ip_cap,
                   int& out_lwip_err,
                   uint32_t& out_rtt_ms) {
    if (out_ip && ip_cap > 0) std::snprintf(out_ip, ip_cap, "0.0.0.0");
    out_lwip_err = 0;
    out_rtt_ms = 0;

    static ParsedUrl url{};
    url = ParsedUrl{};
    if (!parse_url(push_url, url)) {
        return false;
    }

    ip_addr_t server_ip{};
    NetStageError dns_err = NetStageError::NotRun;
    if (!resolve_host(url.host, server_ip, 3000, dns_err, out_lwip_err)) {
        return false;
    }
    if (out_ip && ip_cap > 0) {
        ipaddr_ntoa_r(&server_ip, out_ip, static_cast<int>(ip_cap));
    }

    static HttpTxState st{};
    st = HttpTxState{};
    const uint32_t start_ms = to_ms_since_boot(get_absolute_time());

    cyw43_arch_lwip_begin();
    st.pcb = altcp_tcp_new_ip_type(IP_GET_TYPE(&server_ip));
    if (!st.pcb) {
        cyw43_arch_lwip_end();
        return false;
    }
    altcp_arg(st.pcb, &st);
    altcp_err(st.pcb, http_err_cb);
    const err_t err = altcp_connect(st.pcb, &server_ip, url.port, http_connected_cb);
    if (err != ERR_OK && st.pcb) {
        altcp_arg(st.pcb, nullptr);
        altcp_err(st.pcb, nullptr);
        altcp_abort(st.pcb);
        st.pcb = nullptr;
    }
    cyw43_arch_lwip_end();

    if (err != ERR_OK) {
        out_lwip_err = static_cast<int>(err);
        return false;
    }

    wait_until_or_timeout([&]() { return st.finished; }, 3000);
    out_rtt_ms = to_ms_since_boot(get_absolute_time()) - start_ms;
    if (st.failed) out_lwip_err = st.lwip_err;

    cyw43_arch_lwip_begin();
    close_altcp_safely(st.pcb);
    cyw43_arch_lwip_end();

    return st.finished && !st.failed;
}

} // namespace logger
