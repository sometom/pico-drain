/**
 * @file lwipopts.h
 * @brief lwIP TCP/IP stack configuration enabling NO_SYS threadsafe background mode, DHCP, DNS, UDP (SNTP), and altcp TLS.
 */
#ifndef _LWIPOPTS_H
#define _LWIPOPTS_H

#define NO_SYS                      1
#define LWIP_SOCKET                 0
#define LWIP_NETCONN                0

#define MEM_LIBC_MALLOC             0
#define MEM_ALIGNMENT               4
#define MEM_SIZE                    16384
#define MEMP_NUM_TCP_SEG            48
#define MEMP_NUM_ARP_QUEUE          10
#define MEMP_NUM_TCP_PCB            8
#define MEMP_NUM_UDP_PCB            6
#define MEMP_NUM_SYS_TIMEOUT        16
#define PBUF_POOL_SIZE              32

#define LWIP_ARP                    1
#define LWIP_ETHERNET               1
#define LWIP_ICMP                   1
#define LWIP_RAW                    1
#define TCP_MSS                     1460
#define TCP_WND                     (12 * TCP_MSS)
#define TCP_SND_BUF                 (8 * TCP_MSS)
#define TCP_SND_QUEUELEN            ((4 * (TCP_SND_BUF) + (TCP_MSS - 1)) / (TCP_MSS))

#define LWIP_NETIF_STATUS_CALLBACK  1
#define LWIP_NETIF_LINK_CALLBACK    1
#define LWIP_NETIF_HOSTNAME         1
#define LWIP_NETIF_TX_SINGLE_PBUF   1

#define DHCP_DOES_ARP_CHECK         0
#define LWIP_DHCP_DOES_ACD_CHECK    0
#define LWIP_DHCP                   1
#define LWIP_DNS                    1
#define DNS_TABLE_SIZE              4
#define DNS_MAX_SERVERS             2

#define LWIP_TCP                    1
#define LWIP_UDP                    1
#define LWIP_TCP_KEEPALIVE          1

#define LWIP_ALTCP                  1
#define LWIP_ALTCP_TLS              1
#define LWIP_ALTCP_TLS_MBEDTLS      1

#endif
