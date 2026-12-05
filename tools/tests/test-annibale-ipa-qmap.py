#!/usr/bin/env python3
"""Exercise the production pdp_ip0 QMAP path with in-memory mbuf/ifnet stubs."""
from pathlib import Path
import subprocess
import tempfile

source_dir = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale"
src = (source_dir / "annibale_ipa.c").read_text()
def part(start, end):
    a = src.index(start)
    return src[a:src.index(end, a)]

HARNESS = r'''
#include <assert.h>
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ETHER_ADDR_LEN 6
#define ETHER_HDR_LEN 14
#define ETHERTYPE_IP 0x0800
#define ETHERTYPE_IPV6 0x86dd
#define MBUF_DONTWAIT 0
#define Z_NOWAIT 0
#define Z_WAITOK 0
#define DLT_EN10MB 1
#define bzero(p, n) memset(p, 0, n)
typedef int errno_t;
typedef void *ifnet_t;
struct mbuf { size_t length; uint8_t bytes[2048]; uint8_t *data, *header; };
typedef struct mbuf *mbuf_t;
struct ifnet_stat_increment_param { uint32_t packets_in, bytes_in; };
static pthread_mutex_t ipa_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ipa_wait = PTHREAD_COND_INITIALIZER;
static _Thread_local bool ipa_lock_held;
static pthread_mutex_t test_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t test_wait = PTHREAD_COND_INITIALIZER;
static bool callback_entered, callback_released, detach_waiting;
typedef void *event_t;
#define LCK_SLEEP_DEFAULT 0
#define THREAD_UNINT 0
static void lck_mtx_lock(pthread_mutex_t *lock)
{
    assert(!ipa_lock_held && pthread_mutex_lock(lock) == 0);
    ipa_lock_held = true;
}
static void lck_mtx_unlock(pthread_mutex_t *lock)
{
    assert(ipa_lock_held && pthread_mutex_unlock(lock) == 0);
    ipa_lock_held = false;
}
static void lck_mtx_sleep(pthread_mutex_t *lock, int action, event_t event, int mode)
{
    assert(ipa_lock_held && action == LCK_SLEEP_DEFAULT && event && mode == THREAD_UNINT);
    assert(pthread_mutex_lock(&test_lock) == 0);
    detach_waiting = true;
    assert(pthread_cond_broadcast(&test_wait) == 0);
    assert(pthread_mutex_unlock(&test_lock) == 0);
    assert(pthread_cond_wait(&ipa_wait, lock) == 0);
}
static void thread_wakeup(event_t event)
{ assert(event && ipa_lock_held && pthread_cond_broadcast(&ipa_wait) == 0); }
static void *kalloc_data(size_t size, int flags) { (void)flags; return malloc(size); }
static void kfree_data(void *p, size_t size) { (void)size; free(p); }
static int mbuf_allocpacket(int flags, size_t size, unsigned *chunks, mbuf_t *out)
{
    (void)flags; (void)chunks;
    assert(size <= sizeof((*out)->bytes));
    *out = calloc(1, sizeof(**out));
    assert(*out);
    (*out)->data = (*out)->bytes;
    (*out)->length = size;
    return 0;
}
static void mbuf_freem(mbuf_t p) { free(p); }
static void *mbuf_data(mbuf_t p) { return p->data; }
static size_t mbuf_pkthdr_len(mbuf_t p) { return p->length; }
static void mbuf_pkthdr_setrcvif(mbuf_t p, ifnet_t ifp) { (void)p; assert(ifp); }
static void mbuf_pkthdr_setheader(mbuf_t p, void *h) { p->header = h; }
static void mbuf_pkthdr_adjustlen(mbuf_t p, int delta) { p->length += delta; }
static void mbuf_setdata(mbuf_t p, void *d, size_t size) { p->data = d; assert(p->length == size); }
static int mbuf_copyback(mbuf_t p, size_t off, size_t size, const void *d, int flags)
{ (void)flags; assert(off + size <= p->length); memcpy(p->data + off, d, size); return 0; }
static int mbuf_copydata(mbuf_t p, size_t off, size_t size, void *d)
{ assert(off + size <= p->length); memcpy(d, p->data + off, size); return 0; }
static void bpf_tap_in(ifnet_t i, int t, mbuf_t p, void *h, size_t n)
{ assert(i && t == DLT_EN10MB && h == p->header && n == ETHER_HDR_LEN); }
static void bpf_tap_out(ifnet_t i, int t, mbuf_t p, void *h, size_t n)
{ assert(i && t == DLT_EN10MB && p && !h && !n); }
static void ifnet_stat_increment_out(ifnet_t i, int p, uint32_t n, int err)
{ assert(i && (err ? !p && !n : p == 1 && n)); }
/* RFC 5737 addresses, UDP length 9, IPv4 header checksum 0x4e99 and UDP checksum 0xa1a4. */
static const uint8_t ip[] = {
    0x45, 0, 0, 29, 0, 0, 0x40, 0, 64, 17, 0x4e, 0x99, 192, 0, 2, 1, 198, 51, 100, 2,
    0x10, 0, 0x20, 0, 0, 9, 0xa1, 0xa4, 0x42,
};
static unsigned received, received_arp;
static uint8_t resolved_mac[6];
static void (*after_receive)(void);
static void ifnet_input(ifnet_t ifp, mbuf_t p, struct ifnet_stat_increment_param *stats)
{
    assert(ifp && !ipa_lock_held && p->header[12] == 8);
    if (p->header[13] == 6) {
        static const uint8_t remote[] = {198, 51, 100, 2};
        static const uint8_t handset[] = {192, 0, 2, 1};
        assert(p->length == 28 && p->data[7] == 2);
        assert(!memcmp(p->data + 14, remote, sizeof(remote)));
        assert(!memcmp(p->data + 24, handset, sizeof(handset)));
        assert(!memcmp(p->data + 8, p->header + 6, sizeof(resolved_mac)));
        memcpy(resolved_mac, p->data + 8, sizeof(resolved_mac));
        received_arp++;
        mbuf_freem(p);
        return;
    }
    assert(!p->header[13]);
    assert(p->data == p->header + ETHER_HDR_LEN && p->length == sizeof(ip));
    assert(!memcmp(p->data, ip, sizeof(ip)));
    assert(stats->packets_in == 1 && stats->bytes_in == ETHER_HDR_LEN + sizeof(ip));
    received++;
    mbuf_freem(p);
    if (after_receive) {
        after_receive();
    }
}
''' + part('#define IPA_DEFAULT_MTU', 'static LCK_GRP_DECLARE') + part('static ifnet_t ipa_ifp;', 'SYSCTL_DECL') + r'''
#define IF_MINMTU 72
#define IFF_UP 1
#define IFF_RUNNING 2
#define IFM_ETHER 0x20
#define IFM_AUTO 0
#define IFM_AVALID 1
#define IFM_ACTIVE 2
#define SIOCSIFADDR 1
#define SIOCSIFFLAGS 2
#define SIOCGIFMEDIA32 3
#define SIOCGIFMEDIA64 4
#define SIOCGIFDEVMTU 5
#define SIOCSIFMTU 6
#define SIOCADDMULTI 7
#define SIOCDELMULTI 8
#ifndef USER_ADDR_NULL
typedef uintptr_t user_addr_t;
#define USER_ADDR_NULL 0
#define CAST_USER_ADDR_T(v) ((user_addr_t)(v))
#endif
struct ifmediareq {
    int ifm_active, ifm_current, ifm_mask, ifm_status, ifm_count;
};
struct ifmediareq32 { struct ifmediareq request; uint32_t ifmu_ulist; };
struct ifmediareq64 { struct ifmediareq request; uint64_t ifmu_ulist; };
struct ifreq {
    int ifr_mtu;
    struct { unsigned ifdm_current, ifdm_max, ifdm_min; } ifr_devmtu;
};
static errno_t copyout(const void *data, user_addr_t result, size_t length)
{
    memcpy((void *)result, data, length);
    return 0;
}
#ifndef KEV_DL_LINK_ON
#define KEV_DL_LINK_ON 1
#define KEV_DL_LINK_OFF 2
#endif
static unsigned mtu_now = IPA_DEFAULT_MTU, flags_now, links_on, links_off;
static void (*before_set_mtu)(void), (*during_link_event)(void);
static unsigned mtu_writes, last_link_on_mtu;
static errno_t mtu_error;
static bool event_in_progress;
static errno_t ifnet_set_mtu(ifnet_t ifp, unsigned mtu)
{
    assert(ifp && !ipa_lock_held);
    mtu_writes++;
    if (mtu_error) return mtu_error;
    if (before_set_mtu) before_set_mtu();
    mtu_now = mtu;
    return 0;
}
static unsigned ifnet_mtu(ifnet_t ifp) { assert(ifp && !ipa_lock_held); return mtu_now; }
static unsigned ifnet_flags(ifnet_t ifp) { assert(ifp); return flags_now; }
static void ifnet_set_flags(ifnet_t ifp, unsigned flags, unsigned mask)
{
    assert(ifp && !ipa_lock_held && (flags & ~mask) == 0);
    flags_now = (flags_now & ~mask) | flags;
}
static bool active_media(void);
static void ipa_link_event(ifnet_t ifp, unsigned code)
{
    assert(ifp && !ipa_lock_held && !event_in_progress);
    event_in_progress = true;
    if (code == KEV_DL_LINK_ON) {
        assert(active_media() && !!(flags_now & IFF_RUNNING) == !!(flags_now & IFF_UP));
        last_link_on_mtu = mtu_now;
        links_on++;
    } else {
        assert(code == KEV_DL_LINK_OFF && !(flags_now & IFF_RUNNING) && !active_media());
        links_off++;
    }
    if (during_link_event) during_link_event();
    event_in_progress = false;
}
''' + "\n".join(line for line in src.splitlines() if line.startswith("static char sysctl_cellular_")) + "\n" + part('static void\nipa_format_ip(', 'static void\nipa_link_event(') + part('/* Inject an Ethernet-framed', 'void\nannibale_ipa_init(') + r'''
#include "annibale_ipa_rx_status.inc"
static uint8_t wire[36];
static unsigned transmitted;
static int capture(const uint8_t *frame, size_t size)
{
    assert(!ipa_lock_held && size == sizeof(wire));
    memcpy(wire, frame, size);
    transmitted++;
    return 0;
}
static void change_mux(void)
{
    after_receive = NULL;
    annibale_ipa_set_tx_handler(capture, 8);
}
static int output_ip(void)
{
    mbuf_t m;
    unsigned chunks = 1;
    mbuf_allocpacket(0, ETHER_HDR_LEN + sizeof(ip), &chunks, &m);
    if (received_arp != 0) {
        assert(!memcmp(resolved_mac, ipa_gw_mac, sizeof(resolved_mac)));
        memcpy(m->data, resolved_mac, sizeof(resolved_mac));
    }
    m->data[12] = 8;
    memcpy(m->data + ETHER_HDR_LEN, ip, sizeof(ip));
    return ipa_output(ipa_ifp, m);
}
static void output_arp(const uint8_t target[4])
{
    static const uint8_t request[42] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 0x50, 0x44, 0x50, 0, 0, 8, 6,
        0, 1, 8, 0, 6, 4, 0, 1, 2, 0x50, 0x44, 0x50, 0, 0, 192, 0, 2, 1,
    };
    mbuf_t packet;
    unsigned chunks = 1;
    mbuf_allocpacket(0, sizeof(request), &chunks, &packet);
    memcpy(packet->data, request, sizeof(request));
    memcpy(packet->data + 38, target, 4);
    assert(ipa_output(ipa_ifp, packet) == 0);
}
static void test_rx_v5(void)
{
    enum { header = 8, pad = 3, padded_size = header + sizeof(ip) + pad };
    uint8_t frames[padded_size + sizeof(wire)] = { 0x40, wire[1], 0, sizeof(ip), 0x04 };
    memcpy(frames + header, ip, sizeof(ip));
    const unsigned before = received;

    /* One packet, with the checksum extension excluded from the length. */
    annibale_ipa_rx_qmap(frames, header + sizeof(ip));
    assert(received == before + 1 && "complete v5 checksum frame must deliver the IP packet");

    for (size_t n = 1; n < header + sizeof(ip); n++) {
        uint8_t *truncated = malloc(n);
        assert(truncated);
        memcpy(truncated, frames, n);
        annibale_ipa_rx_qmap(truncated, n);
        free(truncated);
        assert(received == before + 1);
    }

    /* The hardware-valid flag does not change what reaches the BSD stack. */
    frames[5] = 0x80;
    frames[0] |= pad;
    frames[3] += pad;
    memset(frames + header + sizeof(ip), 0xff, pad);
    memcpy(frames + padded_size, wire, sizeof(wire));
    annibale_ipa_rx_qmap(frames, sizeof(frames));
    assert(received == before + 3);
    annibale_ipa_rx_qmap(frames, padded_size - 1);
    assert(received == before + 3);

    frames[1] ^= 1; /* Different MUX with a known frame boundary. */
    annibale_ipa_rx_qmap(frames, sizeof(frames));
    assert(received == before + 4);
    frames[1] ^= 1;

    /* Stop at any extension whose boundary is not supported. */
    const uint8_t unsupported[] = { 0x02, 0x05, 0x06, 0xfe };
    for (size_t i = 0; i < sizeof(unsupported); i++) {
        frames[4] = unsupported[i];
        annibale_ipa_rx_qmap(frames, sizeof(frames));
        assert(received == before + 4);
    }
    frames[4] = 0x04;
    frames[0] |= 0x80; /* The extension is defined for data, not control. */
    annibale_ipa_rx_qmap(frames, sizeof(frames));
    assert(received == before + 4);
    frames[0] = 0x40 | 0x3f; /* Padding exceeds the declared extent. */
    annibale_ipa_rx_qmap(frames, sizeof(frames));
    assert(received == before + 4);
    frames[0] = 0x40;
    frames[3] = 0;
    annibale_ipa_rx_qmap(frames, sizeof(frames));
    assert(received == before + 4);
}
static bool active_media(void)
{
    struct ifmediareq32 media32 = {0};
    struct ifmediareq64 media64 = {0};
    assert(ipa_ioctl(ipa_ifp, SIOCGIFMEDIA32, &media32) == 0);
    assert(ipa_ioctl(ipa_ifp, SIOCGIFMEDIA64, &media64) == 0);
    assert(media32.request.ifm_status == media64.request.ifm_status);
    assert(media64.request.ifm_status & IFM_AVALID);
    return (media64.request.ifm_status & IFM_ACTIVE) != 0;
}
static void assert_offline(void)
{
    assert(!active_media() && !(flags_now & IFF_RUNNING));
}
static void register_before_runtime_mtu_commit(void)
{
    before_set_mtu = NULL;
    annibale_ipa_set_tx_handler(capture, 8);
    assert_offline();
    assert(!strcmp(sysctl_cellular_ipv4, "0.0.0.0") && mtu_now == 1500 && links_on == 1);
}
static void withdraw_provider_during_link_event(void)
{
    during_link_event = NULL;
    annibale_ipa_set_tx_handler(NULL, 0);
}
static void test_wan_rx_status(void)
{
    uint8_t scratch[64];
    struct ipa_wan_rx rx = { 0 };
    unsigned before = received;
    uint8_t buf[32 + sizeof(wire)];
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x01;                 /* IPA_STATUS_PACKET opcode */
    buf[4] = sizeof(wire) - QMAP_HDR_LEN;
    buf[6] = 24;                   /* source endpoint */
    buf[30] = 24;                  /* destination endpoint */
    memcpy(buf + 32, wire, sizeof(wire));

    assert(ipa_wan_rx_feed(&rx, buf, sizeof(buf)) == EPROTONOSUPPORT);
    assert(ipa_wan_rx_init(&rx, 0, scratch, sizeof(scratch), 24, 36) == EPROTONOSUPPORT);
    assert(ipa_wan_rx_init(&rx, IPA_WAN_RX_STATUS_55_QMAP, scratch, sizeof(scratch), 24, 36) == 0);
    assert(ipa_wan_rx_feed(&rx, buf, sizeof(buf)) == 0);
    assert(received == before + 1 && ipa_wan_rx_finish(&rx) == 0);

    /* A frame split across two feeds is reassembled before delivery. */
    before = received;
    assert(ipa_wan_rx_feed(&rx, buf, 41) == 0 && received == before);
    assert(ipa_wan_rx_feed(&rx, buf + 41, sizeof(buf) - 41) == 0);
    assert(received == before + 1 && ipa_wan_rx_finish(&rx) == 0);

    /* Short status and short frame header are rejected; a retained fragment fails finish. */
    before = received;
    assert(ipa_wan_rx_feed(&rx, buf, 31) == EMSGSIZE);
    assert(ipa_wan_rx_feed(&rx, buf, 35) == EMSGSIZE);
    assert(ipa_wan_rx_feed(&rx, buf, sizeof(buf) - 1) == 0 && received == before);
    assert(ipa_wan_rx_finish(&rx) == EMSGSIZE);

    /* A status for another endpoint is rejected, not delivered. */
    before = received;
    buf[30] = 23;
    assert(ipa_wan_rx_feed(&rx, buf, sizeof(buf)) == EPROTO);
    buf[30] = 24;

    /* An empty packet status terminates an aggregate without delivering. */
    before = received;
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x01; buf[6] = 24; buf[30] = 24;
    assert(ipa_wan_rx_feed(&rx, buf, 32) == 0 && received == before);

    /* v5 checksum frame: base header with next-header bit plus the 4-byte extension. */
    before = received;
    uint8_t v5[32 + 8 + sizeof(ip) + 3];
    memset(v5, 0, sizeof(v5));
    v5[0] = 0x01; v5[4] = sizeof(ip) + 3; v5[6] = 24; v5[30] = 24;
    v5[32] = 0x40 | 3; v5[33] = wire[1]; v5[35] = sizeof(ip) + 3;
    v5[36] = 0x04; v5[37] = 0x80;
    memcpy(v5 + 40, ip, sizeof(ip));
    assert(ipa_wan_rx_feed(&rx, v5, sizeof(v5)) == 0);
    assert(received == before + 1 && ipa_wan_rx_finish(&rx) == 0);
}
static int blocking_capture(const uint8_t *frame, size_t size)
{
    assert(!ipa_lock_held && frame && size == sizeof(wire));
    assert(pthread_mutex_lock(&test_lock) == 0);
    assert(!callback_entered);
    callback_entered = true;
    assert(pthread_cond_broadcast(&test_wait) == 0);
    while (!callback_released) {
        assert(pthread_cond_wait(&test_wait, &test_lock) == 0);
    }
    assert(pthread_mutex_unlock(&test_lock) == 0);
    return 0;
}
static void *send_packet(void *unused)
{
    (void)unused;
    assert(output_ip() == 0);
    return NULL;
}
static void *change_handler(void *arg)
{
    bool replace = *(bool *)arg;
    annibale_ipa_set_tx_handler(replace ? capture : NULL, replace ? 9 : 0);
    return NULL;
}
static void test_tx_handler_change(bool replace)
{
    pthread_t sender, changer;
    uint64_t drops = ipa_state.tx_drops;
    unsigned submitted = transmitted;

    callback_entered = callback_released = detach_waiting = false;
    annibale_ipa_set_tx_handler(blocking_capture, 0);
    assert(pthread_create(&sender, NULL, send_packet, NULL) == 0);
    assert(pthread_mutex_lock(&test_lock) == 0);
    while (!callback_entered) {
        assert(pthread_cond_wait(&test_wait, &test_lock) == 0);
    }
    assert(pthread_create(&changer, NULL, change_handler, &replace) == 0);
    while (!detach_waiting) {
        assert(pthread_cond_wait(&test_wait, &test_lock) == 0);
    }
    assert(pthread_mutex_unlock(&test_lock) == 0);

    assert(output_ip() == 0 && ipa_state.tx_drops == drops + 1);

    assert(pthread_mutex_lock(&test_lock) == 0);
    callback_released = true;
    assert(pthread_cond_broadcast(&test_wait) == 0);
    assert(pthread_mutex_unlock(&test_lock) == 0);
    assert(pthread_join(sender, NULL) == 0);
    assert(pthread_join(changer, NULL) == 0);
    assert(output_ip() == 0);
    if (replace) {
        assert(ipa_state.tx_drops == drops + 1 && transmitted == submitted + 1 && wire[1] == 9);
        assert(!memcmp(wire + 4, ip, sizeof(ip)));
    } else {
        assert(ipa_state.tx_drops == drops + 2 && transmitted == submitted);
    }
}
int main(void)
{
    uint8_t aggregate[4 * sizeof(wire)];
    ipa_ifp = &ipa_lock;
    (void)ipa_inited;
    annibale_ipa_configure_v4(0xc0000201, 0xc0000202, 0xffffff00, 0xc6336403, 0xcb007104, 1400);
    assert_offline();
    assert((flags_now & IFF_UP) && mtu_now == 1400 && !links_on && !links_off);
    flags_now &= ~IFF_UP;
    assert(ipa_ioctl(ipa_ifp, SIOCSIFADDR, NULL) == 0);
    assert(flags_now & IFF_UP);
    assert_offline();
    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0);
    assert_offline();
    assert(!strcmp(sysctl_cellular_ipv4, "192.0.2.1"));
    assert(!strcmp(sysctl_cellular_gw, "192.0.2.2"));
    assert(!strcmp(sysctl_cellular_dns, "198.51.100.3,203.0.113.4"));
    annibale_ipa_set_tx_handler(capture, 7);
    assert(active_media() && (flags_now & IFF_RUNNING) && last_link_on_mtu == 1400 && links_on == 1);
    flags_now &= ~IFF_UP; /* The BSD ioctl changes administrative flags before calling ipa_ioctl. */
    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0);
    assert(active_media() && !(flags_now & IFF_RUNNING) && links_on == 1 && !links_off);
    flags_now |= IFF_UP;
    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0);
    assert((flags_now & IFF_RUNNING) && links_on == 1 && !links_off);
    assert(output_ip() == 0 && transmitted == 1);
    assert(wire[0] == 3 && wire[1] == 7 && wire[2] == 0 && wire[3] == 32);
    assert(!memcmp(wire + 4, ip, sizeof(ip)) && !wire[33] && !wire[34] && !wire[35]);
    for (size_t i = 0; i < 4; i++) {
        memcpy(aggregate + i * sizeof(wire), wire, sizeof(wire));
    }
    aggregate[sizeof(wire) + 1] = 8;        /* Valid IPv4 data, different mux. */
    aggregate[2 * sizeof(wire)] |= 0x80;    /* Control bit: never deliver as IP. */
    after_receive = change_mux;
    annibale_ipa_rx_qmap(aggregate, sizeof(aggregate));
    assert(received == 2 && ipa_state.rx_pkts == 2); /* Both MUX 7 frames use the batch snapshot. */
    annibale_ipa_rx_qmap(wire, sizeof(wire)); /* New batch follows MUX 8. */
    assert(received == 2);
    annibale_ipa_set_tx_handler(capture, 0); /* Zero preserves the configured MUX. */
    assert(output_ip() == 0 && transmitted == 2 && wire[1] == 8);
    annibale_ipa_rx_qmap(wire, sizeof(wire) - 1);
    assert(received == 2);
    annibale_ipa_rx_qmap(wire, sizeof(wire));
    assert(received == 3);
    test_rx_v5();
    test_wan_rx_status();
    output_arp((const uint8_t[]){192, 0, 2, 1});
    assert(received_arp == 0 && transmitted == 2);
    output_arp((const uint8_t[]){198, 51, 100, 2});
    assert(received_arp == 1 && transmitted == 2);
    assert(output_ip() == 0 && transmitted == 3);
    assert(!memcmp(wire + 4, ip, sizeof(ip)));
    test_tx_handler_change(true);
    test_tx_handler_change(false);
    assert_offline();
    assert(links_off == 1 && links_on == 1 && (flags_now & IFF_UP));
    assert(!strcmp(sysctl_cellular_ipv4, "192.0.2.1") && mtu_now == 1400);
    assert(ipa_ioctl(ipa_ifp, SIOCSIFADDR, NULL) == 0);
    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0);
    assert_offline();
    assert(output_ip() == 0 && transmitted == 4 && ipa_state.tx_drops == 4);
    annibale_ipa_configure_v4(0, 0, 0, 0, 0, IPA_DEFAULT_MTU);
    assert(!ipa_link_up && mtu_now == 1500 && links_off == 1);
    assert(!strcmp(sysctl_cellular_ipv4, "0.0.0.0"));
    assert(!strcmp(sysctl_cellular_gw, "0.0.0.0"));
    assert(!strcmp(sysctl_cellular_dns, "0.0.0.0"));
    before_set_mtu = register_before_runtime_mtu_commit;
    annibale_ipa_configure_v4(0xc0000201, 0xc0000202, 0xffffff00, 0xc6336403, 0xcb007104, 1300);
    assert(active_media() && last_link_on_mtu == 1300 && links_on == 2 && links_off == 1);

    flags_now &= ~IFF_UP;
    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0);
    annibale_ipa_set_tx_handler(capture, 8);
    assert(active_media() && !(flags_now & (IFF_UP | IFF_RUNNING)) && links_on == 2);
    annibale_ipa_configure_v4(0xc0000201, 0xc0000202, 0xffffff00, 0xc6336403, 0xcb007104, 1250);
    assert(active_media() && (flags_now & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING));
    assert(mtu_now == 1250 && links_on == 2);
    annibale_ipa_set_tx_handler(NULL, 0);
    assert_offline();
    assert((flags_now & IFF_UP) && links_off == 2);

    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0);
    during_link_event = withdraw_provider_during_link_event;
    annibale_ipa_set_tx_handler(capture, 8);
    assert_offline();
    assert(last_link_on_mtu == 1250 && links_on == 3 && links_off == 3);

    struct ifreq set_mtu = { .ifr_mtu = 1320 };
    unsigned writes_before = mtu_writes;
    mtu_error = EIO;
    assert(ipa_ioctl(ipa_ifp, SIOCSIFMTU, &set_mtu) == EIO);
    assert(mtu_writes == writes_before + 1 && mtu_now == 1250 && ipa_state.mtu == 1250);
    mtu_error = 0;
    assert(ipa_ioctl(ipa_ifp, SIOCSIFMTU, &set_mtu) == 0 && mtu_now == 1320);
    assert(mtu_writes == writes_before + 2 && ipa_state.mtu == 1250);
    set_mtu.ifr_mtu = 1501;
    assert(ipa_ioctl(ipa_ifp, SIOCSIFMTU, &set_mtu) == EINVAL && mtu_writes == writes_before + 2);
    assert(ipa_ioctl(ipa_ifp, SIOCSIFFLAGS, NULL) == 0 && mtu_now == 1320);
    assert_offline();
    annibale_ipa_configure_v4(0, 0, 0, 0, 0, IPA_DEFAULT_MTU);
    assert_offline();
    assert((flags_now & IFF_UP) && mtu_now == 1500 && links_on == 3 && links_off == 3);
    return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "test.c"
    exe = source.with_suffix("")
    source.write_text(HARNESS)
    subprocess.run(["clang", "-Wall", "-Wextra", "-Werror", "-pthread", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-I", str(source_dir), str(source), "-o", str(exe)], check=True)
    result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=20)
    if result.returncode:
        print(result.stderr, end="")
        result.check_returncode()
    output = result.stdout
    assert output.splitlines() == [
        "annibale-ipa: pdp_ip0 runtime configured=yes mtu=1400 link=down",
        "annibale-ipa: pdp_ip0 runtime configured=no mtu=1500 link=down",
        "annibale-ipa: pdp_ip0 runtime configured=yes mtu=1300 link=up",
        "annibale-ipa: pdp_ip0 runtime configured=yes mtu=1250 link=up",
        "annibale-ipa: pdp_ip0 runtime configured=no mtu=1500 link=down",
    ], output
    print("PASS: pdp_ip0 carrier ordering, administrative flags and original MTU ioctl")
    print("PASS: MAP v5 ordinary checksum receive and safe rejection of unsupported frames")
