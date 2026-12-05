#!/usr/bin/env python3
"""Host ASan+UBSan tests for the scoped IPv4 ownership helpers in in_addr_owner.inc.

Covers in_ifaddr_create_owned / in_ifaddr_add_owned_host_route / in_ifaddr_remove_owned and the
attach/unlink/claim/delete helpers they call. The kernel network stack (ifnet locks, the address
hash, the route table, refcounts and inctl_ifaddr) is replaced by a small faithful stub so the
ownership logic runs on the host. inctl_ifaddr is defined after the .inc so it can drive the real
in_ifaddr_claim_locked / in_ifaddr_retire_displaced paths.
"""

from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
INC = ROOT / "xnu26/files/bsd/netinet/in_addr_owner.inc"
inc_src = INC.read_text()

for token in ("in_ifaddr_create_owned(", "in_ifaddr_add_owned_host_route(", "in_ifaddr_remove_owned("):
    assert token in inc_src, f"missing {token} in {INC}"

HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/queue.h>
#include <errno.h>

typedef uint32_t in_addr_t;
typedef uint8_t sa_family_t;
struct in_addr { uint32_t s_addr; };
struct sockaddr { uint8_t sa_len; sa_family_t sa_family; char sa_data[14]; };
struct sockaddr_in { uint8_t sin_len; sa_family_t sin_family; uint16_t sin_port; struct in_addr sin_addr; char sin_zero[8]; };
struct rtentry { int marker; };
struct ifreq { int unused; };
struct in_aliasreq { struct sockaddr_in ifra_addr, ifra_mask, ifra_broadaddr; };
struct ifaddr {
    struct sockaddr *ifa_addr, *ifa_dstaddr, *ifa_netmask;
    unsigned int ifa_debug;
    int ifa_refcnt, ifa_lock, ifa_del_waiters;
    void *ifa_del_wc;
};
struct ifnet { unsigned int if_flags; int if_refcount, if_lock; };
struct in_ifaddr {
    struct ifaddr ia_ifa;
    struct sockaddr_in ia_addr, ia_dstaddr, ia_sockmask, ia_broadaddr;
    struct ifnet *ia_ifp;
    TAILQ_ENTRY(in_ifaddr) ia_hash;
    TAILQ_ENTRY(in_ifaddr) ia_link;
    struct rtentry *ia_owned_route;
    bool ia_kernel_owned;
    int ia_hashed;
};

#define SA(p) ((struct sockaddr *)(p))
#define __single
#define AF_INET 2
#define INADDR_ANY ((uint32_t)0)
#define INADDR_BROADCAST ((uint32_t)0xffffffff)
#define IN_MULTICAST(a) (((a) & 0xf0000000) == 0xe0000000)
#define IFF_LOOPBACK 0x1
#define IFF_BROADCAST 0x2
#define IFF_POINTOPOINT 0x4
#define IFD_ATTACHED 0x1
#define IFD_NOTREADY 0x2
#define IFD_DETACHING 0x4
#define SIOCAIFADDR 1
#define SIOCDIFADDR 2
#define PZERO 20
#define LCK_RW_ASSERT_EXCLUSIVE 1
#define IFA_LOCK(ifa) ((void)(ifa))
#define IFA_UNLOCK(ifa) ((void)(ifa))
#define IA_HASH_INIT(ia) ((ia)->ia_hashed = 0)
#define IA_IS_HASHED(ia) ((ia)->ia_hashed)
#define LCK_RW_ASSERT(l, t) ((void)(l))
#define IA_HASH_BUCKET 64
#define INADDR_HASH(a) (&in_iahash_table[(a) % IA_HASH_BUCKET])

static int in_interfaces;
static TAILQ_HEAD(iahead, in_ifaddr) in_ifaddrhead;
static TAILQ_HEAD(iahash_head, in_ifaddr) in_iahash_table[IA_HASH_BUCKET];
static int in_ifaddr_rwlock;
static int rnh_lock_storage;
static int *rnh_lock = &rnh_lock_storage;

static void ifnet_lock_exclusive(struct ifnet *ifp) { (void)ifp; }
static void ifnet_lock_done(struct ifnet *ifp) { (void)ifp; }
static void lck_rw_lock_exclusive(int *l) { (void)l; }
static void lck_rw_done(int *l) { (void)l; }
static void lck_mtx_lock(int *l) { (void)l; }
static void lck_mtx_unlock(int *l) { (void)l; }
static void ifa_addref(struct ifaddr *ifa) { ifa->ifa_refcnt++; }
static void ifa_remref(struct ifaddr *ifa) { ifa->ifa_refcnt--; }
static void if_attach_ifa(struct ifnet *ifp, struct ifaddr *ifa) { (void)ifp; ifa->ifa_debug |= IFD_ATTACHED; ifa_addref(ifa); }
static void if_detach_ifa(struct ifnet *ifp, struct ifaddr *ifa) { (void)ifp; ifa_remref(ifa); }
static int in_domifattach(struct ifnet *ifp) { (void)ifp; return 0; }
static void in_ifscrub(struct ifnet *ifp, struct in_ifaddr *ia, int f) { (void)ifp; (void)ia; (void)f; }
static void in_iahash_remove(struct in_ifaddr *ia) {
    TAILQ_REMOVE(INADDR_HASH(ia->ia_addr.sin_addr.s_addr), ia, ia_hash);
    ia->ia_hashed = 0;
}
static void rt_ifaddr_host_remove_locked(struct ifaddr *ifa, struct rtentry *rt) { (void)ifa; free(rt); }
static int rt_ifaddr_host_add_locked(struct ifaddr *ifa, struct sockaddr_in *t, struct rtentry **out) {
    (void)ifa; (void)t; *out = calloc(1, sizeof(struct rtentry)); return 0;
}
static bool ifnet_get_ioref(struct ifnet *ifp) { if (ifp->if_refcount <= 0) return false; ifp->if_refcount++; return true; }
static void ifnet_decr_iorefcnt(struct ifnet *ifp) { ifp->if_refcount--; }
static void ifnet_reference(struct ifnet *ifp) { ifp->if_refcount++; }
static struct in_ifaddr *tracked[512]; static int ntracked;
static struct in_ifaddr *in_ifaddr_alloc(void) { struct in_ifaddr *ia = calloc(1, sizeof(struct in_ifaddr)); if (ntracked < 512) tracked[ntracked++] = ia; return ia; }
static void cleanup_tracked(void) { for (int i = 0; i < ntracked; i++) free(tracked[i]); ntracked = 0; }
static int msleep(void *wc, int *mtx, int pri, const char *wmesg, void *timo) { (void)wc; (void)mtx; (void)pri; (void)wmesg; (void)timo; return 0; }
static void wakeup(void *wc) { (void)wc; }
static int inctl_ifaddr(struct ifnet *ifp, struct in_ifaddr *ia, int cmd, struct ifreq *req);

int in_ifaddr_create_owned(struct ifnet *ifp, struct in_addr address, struct in_ifaddr **out);
int in_ifaddr_add_owned_host_route(struct in_ifaddr *ia, struct in_addr destination);
int in_ifaddr_remove_owned(struct in_ifaddr *ia);

/* ---- restored ownership helpers ---- */
""" + inc_src + r"""

/* inctl_ifaddr stub drives the real claim/retire helpers defined above. */
static int inctl_ifaddr(struct ifnet *ifp, struct in_ifaddr *ia, int cmd, struct ifreq *req) {
    (void)ifp;
    if (cmd == SIOCAIFADDR) {
        struct in_aliasreq *ar = (struct in_aliasreq *)(void *)req;
        in_addr_t addr = ar->ifra_addr.sin_addr.s_addr;
        struct in_ifaddr *displaced = NULL;
        lck_rw_lock_exclusive(&in_ifaddr_rwlock);
        bool claimed = in_ifaddr_claim_locked(ia, addr, &displaced);
        if (claimed) {
            ia->ia_addr = ar->ifra_addr;
            ia->ia_sockmask = ar->ifra_mask;
            IA_HASH_INIT(ia);
            TAILQ_INSERT_HEAD(INADDR_HASH(addr), ia, ia_hash);
            ia->ia_hashed = 1;
            ia->ia_ifa.ifa_debug |= IFD_ATTACHED;
        }
        lck_rw_done(&in_ifaddr_rwlock);
        in_ifaddr_retire_displaced(displaced);
        return 0;
    }
    if (cmd == SIOCDIFADDR) {
        in_ifaddr_unlink(ifp, ia);
        ifnet_lock_done(ifp);
        ia->ia_ifa.ifa_debug &= ~IFD_ATTACHED;
        return 0;
    }
    return EINVAL;
}

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d %s\n", __func__, __LINE__, #cond); failures++; } } while (0)

static struct ifnet *make_if(unsigned int flags) {
    struct ifnet *ifp = calloc(1, sizeof(*ifp));
    ifp->if_flags = flags;
    ifp->if_refcount = 1;
    return ifp;
}
static struct in_addr ip(uint32_t h) { struct in_addr a; a.s_addr = htonl(h); return a; }

static void test_create_validation(void) {
    struct ifnet *ifp = make_if(IFF_BROADCAST);
    struct in_ifaddr *out = (void *)1;
    CHECK(in_ifaddr_create_owned(ifp, ip(0), &out) == EINVAL && out == NULL);          /* INADDR_ANY */
    CHECK(in_ifaddr_create_owned(ifp, ip(0xffffffff), &out) == EINVAL && out == NULL); /* broadcast */
    CHECK(in_ifaddr_create_owned(ifp, ip(0xe0000001), &out) == EINVAL && out == NULL); /* multicast */
    struct ifnet *lo = make_if(IFF_LOOPBACK);
    CHECK(in_ifaddr_create_owned(lo, ip(0x0a000001), &out) == EINVAL && out == NULL);
    struct ifnet *p2p = make_if(IFF_POINTOPOINT);
    CHECK(in_ifaddr_create_owned(p2p, ip(0x0a000001), &out) == EINVAL && out == NULL);
    struct ifnet *dead = make_if(IFF_BROADCAST); dead->if_refcount = 0;
    CHECK(in_ifaddr_create_owned(dead, ip(0x0a000001), &out) == ENXIO && out == NULL);
    free(ifp); free(lo); free(p2p); free(dead);
}

static void test_create_success(void) {
    struct ifnet *ifp = make_if(IFF_BROADCAST);
    struct in_ifaddr *ia = NULL;
    CHECK(in_ifaddr_create_owned(ifp, ip(0x0a000001), &ia) == 0);
    CHECK(ia != NULL);
    CHECK(ia->ia_kernel_owned == true);
    CHECK(ia->ia_addr.sin_addr.s_addr == htonl(0x0a000001));
    CHECK(ia->ia_sockmask.sin_addr.s_addr == INADDR_BROADCAST);   /* /32, no implicit subnet route */
    CHECK(IA_IS_HASHED(ia));
    CHECK((ia->ia_ifa.ifa_debug & IFD_NOTREADY) == 0);
    CHECK((ia->ia_ifa.ifa_debug & IFD_ATTACHED) == IFD_ATTACHED);
    CHECK(in_ifaddr_remove_owned(ia) == 0);
    CHECK((ia->ia_ifa.ifa_debug & IFD_ATTACHED) == 0);
    free(ifp); cleanup_tracked();
}

static void test_create_conflict(void) {
    struct ifnet *ifp = make_if(IFF_BROADCAST);
    struct in_ifaddr *a = NULL, *b = NULL;
    CHECK(in_ifaddr_create_owned(ifp, ip(0x0a000002), &a) == 0 && a != NULL);
    CHECK(in_ifaddr_create_owned(ifp, ip(0x0a000002), &b) == EADDRINUSE && b == NULL);
    CHECK(in_ifaddr_remove_owned(a) == 0);
    free(ifp); cleanup_tracked();
}

static void test_host_route(void) {
    struct ifnet *ifp = make_if(IFF_BROADCAST);
    struct in_ifaddr *ia = NULL;
    CHECK(in_ifaddr_create_owned(ifp, ip(0x0a000003), &ia) == 0 && ia != NULL);
    CHECK(in_ifaddr_add_owned_host_route(ia, ip(0)) == EINVAL);            /* INADDR_ANY */
    CHECK(in_ifaddr_add_owned_host_route(ia, ip(0xffffffff)) == EINVAL);   /* broadcast */
    CHECK(in_ifaddr_add_owned_host_route(ia, ip(0xe0000002)) == EINVAL);   /* multicast */
    CHECK(in_ifaddr_add_owned_host_route(ia, ip(0x0a000003)) == EINVAL);   /* local address */
    CHECK(in_ifaddr_add_owned_host_route(ia, ip(0x0a000099)) == 0);        /* success */
    CHECK(ia->ia_owned_route != NULL);
    CHECK(in_ifaddr_add_owned_host_route(ia, ip(0x0a000099)) == EALREADY); /* already owned */
    ia->ia_ifa.ifa_debug |= IFD_NOTREADY;
    CHECK(in_ifaddr_add_owned_host_route(ia, ip(0x0a000098)) == EADDRNOTAVAIL);
    ia->ia_ifa.ifa_debug &= ~IFD_NOTREADY;
    ia->ia_kernel_owned = false;
    CHECK(in_ifaddr_add_owned_host_route(ia, ip(0x0a000097)) == EINVAL);   /* not kernel owned */
    ia->ia_kernel_owned = true;
    /* remove_owned must drop the owned host route */
    CHECK(in_ifaddr_remove_owned(ia) == 0);
    CHECK(ia->ia_owned_route == NULL);
    free(ifp); cleanup_tracked();
}

static void test_remove_guards(void) {
    struct ifnet *ifp = make_if(IFF_BROADCAST);
    struct in_ifaddr *ia = NULL;
    CHECK(in_ifaddr_create_owned(ifp, ip(0x0a000004), &ia) == 0 && ia != NULL);
    ia->ia_kernel_owned = false;
    CHECK(in_ifaddr_remove_owned(ia) == EINVAL);                          /* not kernel owned */
    ia->ia_kernel_owned = true;
    ia->ia_ifa.ifa_debug |= IFD_NOTREADY;
    CHECK(in_ifaddr_remove_owned(ia) == EBUSY);                            /* still initializing */
    ia->ia_ifa.ifa_debug &= ~IFD_NOTREADY;
    ia->ia_ifa.ifa_debug &= ~IFD_ATTACHED;
    CHECK(in_ifaddr_remove_owned(ia) == EADDRNOTAVAIL);                    /* not attached */
    ia->ia_ifa.ifa_debug |= IFD_ATTACHED;
    CHECK(in_ifaddr_remove_owned(ia) == 0);
    free(ifp); cleanup_tracked();
}

int main(void) {
    TAILQ_INIT(&in_ifaddrhead);
    for (int i = 0; i < IA_HASH_BUCKET; i++) TAILQ_INIT(&in_iahash_table[i]);
    test_create_validation();
    test_create_success();
    test_create_conflict();
    test_host_route();
    test_remove_guards();
    if (failures) { printf("%d failure(s)\n", failures); return 1; }
    printf("in-addr-owner: all checks passed\n");
    return 0;
}
"""


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="in-addr-owner-") as td:
        src = Path(td) / "test.c"
        exe = Path(td) / "test"
        src.write_text(HARNESS)
        compile_cmd = [
            "clang", "-std=c11", "-g", "-O1", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-o", str(exe), str(src),
        ]
        build = subprocess.run(compile_cmd, capture_output=True, text=True)
        if build.returncode != 0:
            sys.stderr.write(build.stdout + build.stderr)
            print("in-addr-owner: host compile FAILED")
            return 1
        run = subprocess.run([str(exe)], capture_output=True, text=True)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        if run.returncode != 0:
            print("in-addr-owner: host run FAILED")
            return 1
        print("in-addr-owner: PASS")
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
