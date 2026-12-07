#include "api.h"
#include "config.hpp"

#include "hardware/watchdog.h"
#include "lwip/dns.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace logger {

namespace {

constexpr uint64_t NTP_UNIX_OFFSET = 2208988800ULL;

struct DnsWait {
    volatile bool done = false;
    ip_addr_t addr{};
};

void dns_cb(const char*, const ip_addr_t* ipaddr, void* arg) {
    auto* w = static_cast<DnsWait*>(arg);
    if (ipaddr) {
        w->addr = *ipaddr;
    } else {
        ip_addr_set_zero(&w->addr);
    }
    w->done = true;
}

bool resolve_host(const char* host, ip_addr_t& out_ip, uint32_t timeout_ms) {
    if (ipaddr_aton(host, &out_ip)) {
        return true;
    }
    DnsWait wait{};
    cyw43_arch_lwip_begin();
    const err_t err = dns_gethostbyname(host, &wait.addr, dns_cb, &wait);
    cyw43_arch_lwip_end();

    if (err == ERR_OK) {
        out_ip = wait.addr;
        return true;
    }
    if (err != ERR_INPROGRESS) {
        return false;
    }

    const uint32_t start = to_ms_since_boot(get_absolute_time());
    while (!wait.done && (to_ms_since_boot(get_absolute_time()) - start) < timeout_ms) {
        watchdog_update();
        sleep_ms(20);
    }
    if (!wait.done || ip_addr_isany(&wait.addr)) return false;
    out_ip = wait.addr;
    return true;
}

struct NtpWait {
    volatile bool done = false;
    uint64_t epoch = 0;
};

void ntp_recv_cb(void* arg, struct udp_pcb*, struct pbuf* p, const ip_addr_t*, u16_t) {
    auto* w = static_cast<NtpWait*>(arg);
    if (p && p->tot_len == 48) {
        const uint8_t mode = pbuf_get_at(p, 0) & 0x07;
        if (mode == 4 || mode == 5) {
            uint8_t sec_buf[4] = {0};
            pbuf_copy_partial(p, sec_buf, 4, 40);
            const uint32_t ntp_sec = (static_cast<uint32_t>(sec_buf[0]) << 24) |
                                     (static_cast<uint32_t>(sec_buf[1]) << 16) |
                                     (static_cast<uint32_t>(sec_buf[2]) << 8) |
                                     static_cast<uint32_t>(sec_buf[3]);
            if (ntp_sec > NTP_UNIX_OFFSET) {
                w->epoch = static_cast<uint64_t>(ntp_sec) - NTP_UNIX_OFFSET;
                w->done = true;
            }
        }
    }
    if (p) pbuf_free(p);
}

bool fetch_sntp_epoch(uint64_t& out_epoch) {
    ip_addr_t ntp_ip{};
    if (!resolve_host(API_NTP_SERVER_HOST, ntp_ip, API_NTP_TIMEOUT_MS)) return false;

    NtpWait wait{};
    cyw43_arch_lwip_begin();
    struct udp_pcb* pcb = udp_new_ip_type(IPADDR_TYPE_ANY);
    if (!pcb) {
        cyw43_arch_lwip_end();
        return false;
    }
    udp_recv(pcb, ntp_recv_cb, &wait);
    struct pbuf* p = pbuf_alloc(PBUF_TRANSPORT, 48, PBUF_RAM);
    if (p) {
        std::memset(p->payload, 0, 48);
        static_cast<uint8_t*>(p->payload)[0] = 0x1B;
        udp_sendto(pcb, p, &ntp_ip, API_NTP_SERVER_PORT);
        pbuf_free(p);
    }
    cyw43_arch_lwip_end();

    const uint32_t start = to_ms_since_boot(get_absolute_time());
    while (!wait.done && (to_ms_since_boot(get_absolute_time()) - start) < API_NTP_TIMEOUT_MS) {
        watchdog_update();
        sleep_ms(20);
    }

    cyw43_arch_lwip_begin();
    udp_remove(pcb);
    cyw43_arch_lwip_end();

    if (!wait.done || wait.epoch < MIN_VALID_EPOCH_SEC) return false;
    out_epoch = wait.epoch;
    return true;
}

struct HttpTxState {
    const char* request = nullptr;
    size_t      request_len = 0;
    volatile bool finished = false;
    volatile bool failed   = false;
    int           status_code = 0;
    char          rx_buf[512] = {0};
    size_t        rx_len = 0;
    struct tcp_pcb* pcb = nullptr;
};

err_t http_recv_cb(void* arg, struct tcp_pcb* tpcb, struct pbuf* p, err_t err) {
    auto* st = static_cast<HttpTxState*>(arg);
    if (!p || err != ERR_OK) {
        if (p) pbuf_free(p);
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
    tcp_recved(tpcb, p->tot_len);
    pbuf_free(p);

    if (st->status_code == 0 && std::strncmp(st->rx_buf, "HTTP/1.", 7) == 0) {
        const char* sp = std::strchr(st->rx_buf, ' ');
        if (sp) st->status_code = std::atoi(sp + 1);
    }
    return ERR_OK;
}

void http_err_cb(void* arg, err_t) {
    auto* st = static_cast<HttpTxState*>(arg);
    st->pcb = nullptr;
    st->failed = true;
    st->finished = true;
}

err_t http_connected_cb(void* arg, struct tcp_pcb* tpcb, err_t err) {
    auto* st = static_cast<HttpTxState*>(arg);
    if (err != ERR_OK) {
        st->failed = true;
        st->finished = true;
        return err;
    }
    tcp_write(tpcb, st->request, static_cast<u16_t>(st->request_len), TCP_WRITE_FLAG_COPY);
    tcp_output(tpcb);
    return ERR_OK;
}

bool perform_http_request(const char* raw_request, int& out_status, char* out_body, size_t out_body_sz) {
    ip_addr_t server_ip{};
    if (!resolve_host(API_SERVER_HOST, server_ip, API_HTTP_TIMEOUT_MS)) return false;

    HttpTxState st{};
    st.request = raw_request;
    st.request_len = std::strlen(raw_request);

    cyw43_arch_lwip_begin();
    st.pcb = tcp_new_ip_type(IP_GET_TYPE(&server_ip));
    if (!st.pcb) {
        cyw43_arch_lwip_end();
        return false;
    }
    tcp_arg(st.pcb, &st);
    tcp_recv(st.pcb, http_recv_cb);
    tcp_err(st.pcb, http_err_cb);
    const err_t err = tcp_connect(st.pcb, &server_ip, API_SERVER_PORT, http_connected_cb);
    cyw43_arch_lwip_end();

    if (err != ERR_OK) {
        cyw43_arch_lwip_begin();
        if (st.pcb) tcp_abort(st.pcb);
        cyw43_arch_lwip_end();
        return false;
    }

    const uint32_t start = to_ms_since_boot(get_absolute_time());
    while (!st.finished && (to_ms_since_boot(get_absolute_time()) - start) < API_HTTP_TIMEOUT_MS) {
        watchdog_update();
        if (st.status_code >= 200 && std::strstr(st.rx_buf, "\r\n\r\n") != nullptr) {
            break;
        }
        sleep_ms(20);
    }

    cyw43_arch_lwip_begin();
    if (st.pcb) {
        tcp_arg(st.pcb, nullptr);
        tcp_recv(st.pcb, nullptr);
        tcp_err(st.pcb, nullptr);
        if (tcp_close(st.pcb) != ERR_OK) tcp_abort(st.pcb);
    }
    cyw43_arch_lwip_end();

    if (st.failed || st.status_code == 0) return false;
    out_status = st.status_code;
    if (out_body && out_body_sz > 0) {
        const char* body = std::strstr(st.rx_buf, "\r\n\r\n");
        if (body) {
            std::snprintf(out_body, out_body_sz, "%s", body + 4);
        } else {
            out_body[0] = '\0';
        }
    }
    return true;
}

bool http_post_json(const char* path, const char* json_body) {
    char req[2560];
    const int n = std::snprintf(
        req, sizeof(req),
        "POST %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Content-Type: application/json\r\n"
        "Authorization: Bearer %s\r\n"
        "Connection: close\r\n"
        "Content-Length: %zu\r\n\r\n"
        "%s",
        path, API_SERVER_HOST, API_AUTH_TOKEN, std::strlen(json_body), json_body);

    if (n <= 0 || static_cast<size_t>(n) >= sizeof(req)) return false;

    int status = 0;
    if (!perform_http_request(req, status, nullptr, 0)) return false;
    return status >= 200 && status < 300;
}

} // namespace

bool api_get_wifi_timestamp(uint64_t& out_epoch) {
    if (fetch_sntp_epoch(out_epoch)) {
        return true;
    }

#if API_USE_HTTP_TIME_FALLBACK
    char req[384];
    std::snprintf(
        req, sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Authorization: Bearer %s\r\n"
        "Connection: close\r\n\r\n",
        API_TIME_PATH, API_SERVER_HOST, API_AUTH_TOKEN);

    int status = 0;
    char body[256] = {0};
    if (perform_http_request(req, status, body, sizeof(body)) && status >= 200 && status < 300) {
        const char* p = std::strstr(body, "\"epoch\"");
        if (p) {
            p = std::strchr(p, ':');
            if (p) {
                const uint64_t parsed = std::strtoull(p + 1, nullptr, 10);
                if (parsed >= MIN_VALID_EPOCH_SEC) {
                    out_epoch = parsed;
                    return true;
                }
            }
        }
    }
#endif
    return false;
}

bool api_upload_measurement(uint64_t epoch_timestamp, const uint16_t counters[16]) {
    char body[384];
    int pos = std::snprintf(
        body, sizeof(body),
        "{\"device_id\":\"%s\",\"timestamp\":%llu,\"counters\":[",
        API_DEVICE_ID, static_cast<unsigned long long>(epoch_timestamp));

    for (size_t i = 0; i < 16; ++i) {
        pos += std::snprintf(
            body + pos, sizeof(body) - static_cast<size_t>(pos),
            "%u%s", counters[i], (i < 15) ? "," : "]}");
    }
    return http_post_json(API_UPLOAD_PATH, body);
}

bool api_upload_batch(const uint64_t timestamps[], const uint16_t counters[][16], size_t count) {
    if (count == 0) return true;
    char body[2048];
    int pos = std::snprintf(
        body, sizeof(body),
        "{\"device_id\":\"%s\",\"records\":[",
        API_DEVICE_ID);

    for (size_t r = 0; r < count; ++r) {
        if (pos < 0 || static_cast<size_t>(pos) >= sizeof(body) - 160) return false;
        pos += std::snprintf(
            body + pos, sizeof(body) - static_cast<size_t>(pos),
            "%s{\"timestamp\":%llu,\"counters\":[",
            (r > 0) ? "," : "",
            static_cast<unsigned long long>(timestamps[r]));
        for (size_t c = 0; c < 16; ++c) {
            pos += std::snprintf(
                body + pos, sizeof(body) - static_cast<size_t>(pos),
                "%u%s", counters[r][c], (c < 15) ? "," : "]}");
        }
    }
    pos += std::snprintf(body + pos, sizeof(body) - static_cast<size_t>(pos), "]}");
    if (pos <= 0 || static_cast<size_t>(pos) >= sizeof(body)) return false;

    return http_post_json(API_BATCH_UPLOAD_PATH, body);
}

bool api_send_rtc_fault_signal(const RtcFaultReport& report) {
    char body[384];
    std::snprintf(
        body, sizeof(body),
        "{\"device_id\":\"%s\",\"alert\":\"rtc_malfunction\","
        "\"last_ram_timestamp\":%llu,\"expected_timestamp\":%llu,"
        "\"observed_rtc_timestamp\":%llu,\"drift_seconds\":%lld}",
        API_DEVICE_ID,
        static_cast<unsigned long long>(report.last_ram_timestamp),
        static_cast<unsigned long long>(report.expected_timestamp),
        static_cast<unsigned long long>(report.observed_rtc_timestamp),
        static_cast<long long>(report.drift_seconds));
    return http_post_json(API_RTC_FAULT_PATH, body);
}

} // namespace logger
