#!/usr/bin/env python3
"""Exercise the AWDL driver side of the ifnet ownership and timing contract."""
from pathlib import Path
import subprocess
import tempfile


root = Path(__file__).resolve().parents[2]
source = (root / "xnu/files/bsd/dev/annibale/annibale_net.c").read_text()


def section(start, end):
    offset = source.index(start)
    return source[offset:source.index(end, offset)]


fixture = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int errno_t;
typedef struct ifnet { unsigned *if_snd; } *ifnet_t;
#define IFCQ_IS_EMPTY(queue) (*(queue) == 0)
#ifndef EQFULL
#define EQFULL 106
#endif
typedef struct packet { uint64_t time; unsigned frees; uint8_t data[15]; } *mbuf_t;
enum { ETHER_HDR_LEN = 14, ANNIBALE_NET_FRAME_MAX = 1514, NSEC_PER_SEC = 1000000000,
       MBUF_DONTWAIT, DLT_EN10MB, KEV_DL_LINK_ON, KEV_DL_LINK_OFF };
static unsigned errors, sent, wakeups, taps, count;
static struct ifnet station, peer = { &count };
static ifnet_t net_ifp = &station, awdl_ifp = &peer;
static bool net_link_up, reconnect;
static struct { const char *name; } link = {"test"}, *net_link = &link;
static int net_tx_lock, awdl_tag, advisory;
static uint64_t now = 1, awdl_link_since;
static mbuf_t pending[32];
static void lck_mtx_lock(int *l) { assert(!*l); *l = 1; }
static void lck_mtx_unlock(int *l) { assert(*l); *l = 0; }
static void awdl_clear_nodes(void) {}
static void lx_os_awdl_sync(int role) {}
static void net_link_event(ifnet_t ifp, int event) {}
static uint64_t lx_os_nanoseconds(void) { return now; }
static void annibale_sta_awdl_wake(void) { wakeups++; }
static void mbuf_freem(mbuf_t m) { assert(!m->frees); m->frees++; }
static size_t mbuf_pkthdr_len(mbuf_t m) { return sizeof(m->data); }
static int mbuf_copydata(mbuf_t m, int off, size_t n, void *dst) {
    assert(!off && n == sizeof(m->data)); memcpy(dst, m->data, n); return 0;
}
static int mbuf_tag_allocate(mbuf_t m, int id, int type, size_t n, int how, void **tag) {
    assert(n == sizeof(m->time) && how == MBUF_DONTWAIT); *tag = &m->time; return 0;
}
static int mbuf_tag_find(mbuf_t m, int id, int type, size_t *n, void **tag) {
    *tag = &m->time; *n = sizeof(m->time); return 0;
}
static void ifnet_stat_increment_out(ifnet_t p, unsigned n, unsigned bytes, unsigned err) {
    assert(p == awdl_ifp && bytes == n * 15); errors += err; sent += n;
}
static void bpf_tap_out(ifnet_t p, int type, mbuf_t m, void *h, int len) {
    assert(!m->frees); taps++;
}
static int ifnet_dequeue(ifnet_t p, mbuf_t *m) {
    assert(p == awdl_ifp);
    if (!count) return EAGAIN;
    *m = pending[0]; memmove(pending, pending + 1, --count * sizeof(*pending)); return 0;
}
static void ifnet_purge(ifnet_t p) {
    assert(!net_tx_lock && p == awdl_ifp);
    while (count) mbuf_freem(pending[--count]);
}
""" + section("void\nannibale_net_link_state(", "/* The interface's own thread") + r"""
static int ifnet_enqueue(ifnet_t p, mbuf_t m) {
    assert(p == awdl_ifp && count < 32);
    if (reconnect) {
        reconnect = false;
        annibale_net_link_state(false);
        now++;
        annibale_net_link_state(true);
    }
    if (advisory == ENOBUFS) mbuf_freem(m);
    else pending[count++] = m;
    return advisory;
}
""" + section("static errno_t\nawdl_enqueue(", "/* What has gone through:").replace("__unused ", "") + r"""
int main(void) {
    uint8_t data[15];
    struct packet packets[26] = {0};
    for (int i = 0; i < 26; i++) {
        packets[i].data[12] = 0x86; packets[i].data[13] = 0xdd; packets[i].data[14] = i;
    }
    assert(awdl_enqueue(awdl_ifp, &packets[0]) == ENETDOWN);
    annibale_net_link_state(true);
    assert(!lx_os_awdl_pending());
    for (int i = 1; i <= 18; i++) assert(!awdl_enqueue(awdl_ifp, &packets[i]));
    advisory = EQFULL;
    assert(awdl_enqueue(awdl_ifp, &packets[19]) == EQFULL);
    advisory = ENOBUFS;
    assert(awdl_enqueue(awdl_ifp, &packets[20]) == ENOBUFS);
    advisory = 0;
    awdl_start(awdl_ifp);
    assert(count == 19 && wakeups == 1 && !sent && lx_os_awdl_pending());
    now += 2 * NSEC_PER_SEC - 1;
    for (int i = 1; i <= 19; i++) assert(lx_os_awdl_dequeue(data, sizeof(data)) == 15 && data[14] == i);
    assert(!lx_os_awdl_pending());
    assert(!awdl_enqueue(awdl_ifp, &packets[21]));
    now += 2 * NSEC_PER_SEC;
    assert(!awdl_enqueue(awdl_ifp, &packets[22]));
    assert(lx_os_awdl_dequeue(data, sizeof(data)) == 15 && data[14] == 22);
    reconnect = true;
    assert(!awdl_enqueue(awdl_ifp, &packets[23]));
    assert(!lx_os_awdl_dequeue(data, sizeof(data)));
    assert(!awdl_enqueue(awdl_ifp, &packets[24]));
    annibale_net_link_state(false);
    assert(!count && !lx_os_awdl_dequeue(data, sizeof(data)));
    annibale_net_link_state(true);
    assert(!awdl_enqueue(awdl_ifp, &packets[25]));
    assert(lx_os_awdl_dequeue(data, sizeof(data)) == 15 && data[14] == 25);
    assert(sent == 21 && taps == sent && errors == 3);
    for (int i = 0; i < 26; i++) assert(packets[i].frees == 1);
    puts("AWDL: queue ownership, flow advisory, expiry and link change passed");
}
"""

with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "awdl_queue"
    subprocess.run(["clang", "-Wall", "-Werror", "-x", "c", "-", "-o", str(path)],
                   input=fixture, text=True, check=True)
    subprocess.run([str(path)], check=True)
