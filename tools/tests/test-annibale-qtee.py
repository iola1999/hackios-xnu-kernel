#!/usr/bin/env python3
"""Host unit tests for SM8750 QTEE listeners, UFS RPMB/QUERY whitelist, and qteels_v01 QMI framing."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
ANN = ROOT / "xnu/files/bsd/dev/annibale"


def section(file: str, start: str, end: str) -> str:
    source = (ANN / file).read_text()
    offset = source.index(start)
    return source[offset:source.index(end, offset)]


rpmb_wl = section("annibale_ufshc_rpmb.inc", "#define UPIU_QUERY_REQUEST", "static int\nhc_wait_slot_done(")
rpmb_io = section("annibale_ufshc_rpmb.inc", "int\nufshc_rpmb_get_info(", "#endif /* _ANNIBALE_UFSHC_RPMB_INC_")
hc_refusal_src = section("annibale_ufshc_rw.inc", "static const char *\nhc_refusal(", "static bool\nufshc_permitted(")
qtee_fs_src = (ANN / "annibale_qtee_fs.inc").read_text()
qtee_persist_src = (ANN / "annibale_qtee_persist.inc").read_text()
qtee_time_src = section("annibale_qtee.c", "/* ---- TIME listener", "static bool qtee_dyn_region_map_info")
qmi_codec_src = (
    section("annibale_qmi.c", "static inline void put_16(", "static inline uint32_t get_32(")
    + section("annibale_qmi.c", "size_t\nannibale_qmi_encode_msg(", "bool\nannibale_qmi_check_result(")
)
tlv_helpers = section("annibale_modem_svc.inc", "static bool\nsvc_tlv_put(", "static int\nsvc_qmi_send_resp(")
qteels_src = (ANN / "annibale_modem_qteels.inc").read_text()

# Strip kernel-only headers/includes from qteels for host compilation.
qteels_host = qteels_src.replace('#include "annibale_qtee.h"\n', "")
qteels_host = qteels_host.replace("static LCK_GRP_DECLARE(svc_qteels_lck_grp, \"annibale-qteels\");\n", "")
qteels_host = qteels_host.replace("static LCK_MTX_DECLARE(svc_qteels_lock, &svc_qteels_lck_grp);\n", "")

TEST_C = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef __unused
#define __unused __attribute__((unused))
#endif

/* Minimal XNU stubs for host compilation */
typedef int lck_mtx_t;
typedef int wait_result_t;
typedef void *thread_t;
#define THREAD_NULL NULL
#define KERN_SUCCESS 0
#define PZERO 0
#define Z_WAITOK 0
#define Z_ZERO 1

static int svc_qteels_lock;
static void lck_mtx_lock(int *m) { (void)m; }
static void lck_mtx_unlock(int *m) { (void)m; }
static void wakeup(void *e) { (void)e; }
static int msleep(void *c, int *m, int p, const char *w, void *t) { (void)c; (void)m; (void)p; (void)w; (void)t; return 0; }
static int kernel_thread_start(void (*fn)(void *, wait_result_t), void *a, thread_t *t) { (void)fn; (void)a; *t = NULL; return KERN_SUCCESS; }
static void thread_deallocate(thread_t t) { (void)t; }

static void *kalloc_data(size_t sz, int flags) {
    return (flags & Z_ZERO) ? calloc(1, sz ? sz : 1) : malloc(sz ? sz : 1);
}
static void kfree_data(void *p, size_t sz) { (void)sz; free(p); }
#define ANNIBALE_FP_HOST_TEST 1
static uint32_t crc32(uint32_t crc, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xedb88320u & (-(crc & 1u)));
    }
    return ~crc;
}

typedef uint64_t clock_sec_t;
typedef uint32_t clock_nsec_t;
static clock_sec_t mock_sec = 1797100800ULL; /* 2026-12-13 00:00:00 UTC */
static clock_nsec_t mock_nsec = 123000000u;
static void clock_get_calendar_nanotime(clock_sec_t *s, clock_nsec_t *ns) {
    *s = mock_sec;
    *ns = mock_nsec;
}

static int annibale_ufs_part_read(const char *part, uint64_t off, void *buf, uint64_t len) {
    (void)part; (void)off; (void)buf; (void)len;
    return ENXIO;
}

/* UFS whitelist constants */
#define UTRD_CT_MASK    0xf0000000u
#define UTRD_CT_UFS     (1u << 28)
#define UTRD_DD_MASK    (3u << 25)
#define UTRD_DD_NONE    (0u << 25)
#define UTRD_DD_OUT     (1u << 25)
#define UTRD_DD_IN      (2u << 25)
#define UPIU_COMMAND    0x01
#define UPIU_FLAG_READ  0x40
#define UPIU_FLAG_WRITE 0x20
#define LUN_WELL_KNOWN  0x80
#define BLOCK           4096u
#define UTRD_INT        (1u << 24)
#define OCS_SUCCESS     0
#define UPIU_RESPONSE   0x21
#define UCD_RESPONSE    512

static uint32_t hc_slot_buffer = 256u << 10;

static bool hc_write_enabled = false;
static uint8_t hc_write_lun = 0;
static bool hc_write_inside(uint8_t lun, uint64_t lba, uint64_t blocks) {
    (void)lun; (void)lba; (void)blocks;
    return false;
}
static const char *hc_refusal_rpmb_or_query(const uint8_t *upiu, uint32_t dw0);
''' + hc_refusal_src + "\n" + rpmb_wl + r'''

/* Exercise the real RPMB commands and whitelist, mocking only the controller. */
#define FlushPoC_DcacheRegion(addr, len) ((void)0)
#ifndef __DECONST
#define __DECONST(type, ptr) ((type)(uintptr_t)(ptr))
#endif
struct hc_cmd { uint8_t upiu[32]; uint32_t dw0; };
struct hc_slot { uint32_t number, utrd[8]; uint8_t ucd[1024], data[256u << 10]; };
static struct hc_slot slot;
static bool hc_usable = true, hc_in = true, hc_dead, hc_closed;
static int hc_lock;
static uint8_t mock_rw = 64;
static uint32_t mock_rpmb_spo_calls, mock_rpmb_spi_calls, mock_spi_len;

static int ufshc_query_read_desc(uint8_t idn, uint8_t idx, uint8_t *out, uint16_t len, uint16_t *actual) {
    (void)idx;
    *actual = len;
    if (idn == UFS_DESC_IDN_DEVICE) { out[16] = 4; out[17] = 0x10; }
    if (idn == UFS_DESC_IDN_GEOMETRY) out[23] = mock_rw;
    if (idn == UFS_DESC_IDN_UNIT) out[19] = 0x70;
    return 0;
}
static int ufshc_rpmb_request_sense(void) { return 0; }
static struct hc_slot *hc_take(bool wait) { (void)wait; return &slot; }
static void hc_give(struct hc_slot *s) { (void)s; }
static int hc_ring(struct hc_slot *s) { (void)s; return 0; }
static int hc_wait_slot_done(struct hc_slot *s, const char *what) { (void)s; (void)what; return 0; }
#define hc_say printf
static int hc_place(struct hc_slot *s, const struct hc_cmd *c, uint32_t len) {
    assert(len <= hc_slot_buffer);
    assert(hc_refusal(c->upiu, c->dw0, 1u, false) == NULL);
    if (c->upiu[16] == 0xa2) {
        mock_rpmb_spi_calls++;
        mock_spi_len = len;
        memset(s->data, 0x5a, len);
    } else {
        assert(c->upiu[16] == 0xb5);
        mock_rpmb_spo_calls++;
    }
    s->ucd[UCD_RESPONSE] = UPIU_RESPONSE;
    return 0;
}
''' + rpmb_io + "\n" + qtee_fs_src + "\n" + qtee_persist_src + "\n" + qtee_time_src + r'''

/* Mock QRTR & QTEE for qteels_v01 wire test */
struct annibale_qrtr_port { int dummy; };
static struct annibale_qrtr_port mock_port;
static uint8_t last_tx_pkt[1500];
static size_t last_tx_len;
static uint32_t last_tx_node, last_tx_port;
static uint32_t pub_svc, pub_ver, pub_inst;

static struct annibale_qrtr_port *mock_qrtr_open(
    void (*rx)(void *, uint32_t, uint32_t, const void *, size_t), void *ctx, void *ev) {
    (void)rx; (void)ctx; (void)ev;
    return &mock_port;
}
static int mock_qrtr_send(struct annibale_qrtr_port *p, uint32_t n, uint32_t port, const void *d, size_t l) {
    (void)p;
    last_tx_node = n;
    last_tx_port = port;
    last_tx_len = l;
    memcpy(last_tx_pkt, d, l);
    return 0;
}
static struct {
    struct annibale_qrtr_port *(*open)(void (*)(void *, uint32_t, uint32_t, const void *, size_t), void *, void *);
    int (*send)(struct annibale_qrtr_port *, uint32_t, uint32_t, const void *, size_t);
} annibale_qrtr = { .open = mock_qrtr_open, .send = mock_qrtr_send };

static int annibale_qrtr_publish(struct annibale_qrtr_port *p, uint32_t s, uint32_t v, uint32_t i) {
    (void)p; pub_svc = s; pub_ver = v; pub_inst = i; return 0;
}

static bool mock_qtee_ok = true;
static int annibale_qtee_init(void) { return 0; }
static bool annibale_qtee_ready(void) { return mock_qtee_ok; }
static int annibale_qtee_pfm_check(bool is_secure, const uint8_t *req, size_t req_len,
    uint8_t *resp_out, size_t resp_cap, size_t *resp_len_out) {
    (void)is_secure;
    assert(req_len <= resp_cap);
    for (size_t i = 0; i < req_len; i++) resp_out[i] = (uint8_t)(req[i] ^ 0xa5u);
    *resp_len_out = req_len;
    return 0;
}

''' + qmi_codec_src + "\n" + tlv_helpers + r'''
static int svc_qmi_send_resp(struct annibale_qrtr_port *port, uint32_t to_node, uint32_t to_port,
    uint16_t txn_id, uint16_t msg_id, const void *tlvs, size_t tlv_len) {
    uint8_t pkt[1024];
    size_t n = annibale_qmi_encode_msg(pkt, sizeof(pkt), 0x02u, txn_id, msg_id, tlvs, (uint16_t)tlv_len);
    assert(n > 0);
    return annibale_qrtr.send(port, to_node, to_port, pkt, n);
}
''' + qteels_host + r'''

static void test_ufs_whitelist(void) {
    uint8_t upiu[32];

    /* 1. READ(10) on RPMB W-LUN 0xC4 MUST stay refused */
    memset(upiu, 0, sizeof(upiu));
    upiu[0] = UPIU_COMMAND; upiu[1] = UPIU_FLAG_READ; upiu[2] = 0xc4;
    upiu[15] = 0; upiu[14] = 0x10; /* 4096 */
    upiu[16] = 0x28; upiu[24] = 1;
    assert(hc_refusal(upiu, UTRD_CT_UFS | UTRD_DD_IN, 1u, false) != NULL);

    /* 2. Zeroed QUERY REQUEST MUST stay refused */
    memset(upiu, 0, sizeof(upiu));
    upiu[0] = 0x16;
    assert(hc_refusal(upiu, UTRD_CT_UFS | UTRD_DD_NONE, 1u, false) != NULL);

    /* 3. Standard READ DESCRIPTOR for Device(0), Geometry(7), RPMB Unit(2, 0xC4) MUST pass */
    memset(upiu, 0, sizeof(upiu));
    upiu[0] = 0x16; upiu[5] = 0x01; upiu[12] = 0x01; upiu[13] = 0x02; upiu[14] = 0xc4; upiu[19] = 35;
    assert(hc_refusal(upiu, UTRD_CT_UFS | UTRD_DD_NONE, 1u, false) == NULL);

    /* Write descriptor or non-RPMB unit descriptor MUST be refused */
    upiu[5] = 0x81;
    assert(hc_refusal(upiu, UTRD_CT_UFS | UTRD_DD_NONE, 1u, false) != NULL);
    upiu[5] = 0x01; upiu[14] = 0x00;
    assert(hc_refusal(upiu, UTRD_CT_UFS | UTRD_DD_NONE, 1u, false) != NULL);

    /* 4. RPMB SPO (0xB5) and SPI (0xA2) with 0xEC 0x00 0x01 MUST pass */
    memset(upiu, 0, sizeof(upiu));
    upiu[0] = UPIU_COMMAND; upiu[1] = UPIU_FLAG_WRITE; upiu[2] = 0xc4;
    upiu[14] = 0x02; /* 512 */
    upiu[16] = 0xb5; upiu[17] = 0xec; upiu[18] = 0x00; upiu[19] = 0x01; upiu[24] = 0x02;
    assert(hc_refusal(upiu, UTRD_CT_UFS | UTRD_DD_OUT, 1u, false) == NULL);

    upiu[1] = UPIU_FLAG_READ; upiu[16] = 0xa2;
    assert(hc_refusal(upiu, UTRD_CT_UFS | UTRD_DD_IN, 1u, false) == NULL);

    /* Wrong protocol byte MUST be refused */
    upiu[17] = 0x00;
    assert(hc_refusal(upiu, UTRD_CT_UFS | UTRD_DD_IN, 1u, false) != NULL);
}

static void test_rpmb_listener(void) {
    uint8_t buf[32768];
    memset(buf, 0, sizeof(buf));
    /* RPMB_INIT v2 */
    qtee_wr_u32(buf + 0, 257u);
    qtee_wr_u32(buf + 4, 2u);
    qtee_listener_dispatch_rpmb(buf, sizeof(buf));
    assert(qtee_rd_u32(buf + 0) == 257u);
    assert(qtee_rd_u32(buf + 4) == 2u);
    assert((int32_t)qtee_rd_u32(buf + 8) == 0);
    assert(qtee_rd_u32(buf + 12) == 28672u);
    assert(qtee_rd_u32(buf + 16) == 63u); /* clamped to (32768-20)/512 */
    assert(qtee_rd_u32(buf + 20) == 9u);  /* UFS */

    /* RPMB_READ 2 blocks */
    memset(buf, 0, sizeof(buf));
    qtee_wr_u32(buf + 0, 258u);
    qtee_wr_u32(buf + 4, 2u);
    qtee_wr_u32(buf + 12, 64u);
    memset(buf + 64, 0x33, 512u);
    qtee_listener_dispatch_rpmb(buf, sizeof(buf));
    assert((int32_t)qtee_rd_u32(buf + 4) == 0);
    assert(qtee_rd_u32(buf + 8) == 1024u);
    assert(qtee_rd_u32(buf + 12) == 20u);
    assert(buf[20] == 0x5a && buf[20 + 1023] == 0x5a);
    assert(mock_rpmb_spo_calls == 1u && mock_rpmb_spi_calls == 1u);
}

static void test_rpmb_large_read(uint8_t rw) {
    uint8_t buf[65536] = {0};
    /* QTEE can send RPMB_READ without RPMB_INIT. Only the 64-frame part needs two requests. */
    qtee_rpmb_inited = false;
    mock_rw = rw;
    mock_rpmb_spo_calls = mock_rpmb_spi_calls = 0;
    qtee_wr_u32(buf, 258u);
    qtee_wr_u32(buf + 4, 82u);
    qtee_wr_u32(buf + 12, 64u);
    buf[64 + 507] = rw == 64 ? 64 : 82;
    buf[64 + 511] = 4;
    if (rw == 64) {
        buf[64 + 512 + 505] = 64;
        buf[64 + 512 + 507] = 18;
        buf[64 + 512 + 511] = 4;
    }
    qtee_listener_dispatch_rpmb(buf, sizeof(buf));
    assert(qtee_rd_u32(buf + 4) == 0);
    assert(qtee_rd_u32(buf + 8) == 41984u);
    if (rw == 64) {
        assert(mock_rpmb_spo_calls == 2 && mock_rpmb_spi_calls == 2 && mock_spi_len == 18 * 512u);
        assert(ufshc_rpmb_spi(buf, 65 * 512u) == EINVAL);
    } else {
        assert(mock_rpmb_spo_calls == 1 && mock_rpmb_spi_calls == 1 && mock_spi_len == 41984u);
    }
    assert(buf[20] == 0x5a && buf[20 + 41983] == 0x5a && buf[20 + 41984] == 0);

    qtee_wr_u32(buf, 257u);
    qtee_wr_u32(buf + 4, 2u);
    qtee_listener_dispatch_rpmb(buf, sizeof(buf));
    assert(qtee_rd_u32(buf + 16) == (rw == 64 ? 64u : 127u));
    hc_slot_buffer = 4096u;
    assert(ufshc_rpmb_spi(buf, 9 * 512u) == EINVAL);
    assert(ufshc_rpmb_spo(buf, 9 * 512u) == EINVAL);
    hc_slot_buffer = sizeof(slot.data);
}

static void test_fs_and_time_listeners(void) {
    uint8_t buf[32768];
    const uint8_t sample[] = "PFM-LICENSE-DATA";

    qtee_vfs_seed_from_persist();

    /* Create file via normalized /mnt/vendor/persist path, read back via /persist alias */
    memset(buf, 0, sizeof(buf));
    qtee_wr_u32(buf, 514u);
    strcpy((char *)(buf + 4), "/mnt/vendor/persist/data/pfm/licenses/test.pfm.inst");
    qtee_wr_u32(buf + 0x104, QTEE_LINUX_O_CREAT | QTEE_LINUX_O_RDWR);
    qtee_listener_dispatch_fs(buf, sizeof(buf));
    int32_t fd = (int32_t)qtee_rd_u32(buf + 4);
    assert(fd >= 1);

    /* Write */
    memset(buf, 0, sizeof(buf));
    qtee_wr_u32(buf, 520u);
    qtee_wr_u32(buf + 4, (uint32_t)fd);
    memcpy(buf + 8, sample, sizeof(sample) - 1);
    qtee_wr_u32(buf + QTEE_FS_MAX_IO + 8u, (uint32_t)(sizeof(sample) - 1));
    qtee_listener_dispatch_fs(buf, sizeof(buf));
    assert((int32_t)qtee_rd_u32(buf + 4) == (int32_t)(sizeof(sample) - 1));

    /* fstat */
    memset(buf, 0, sizeof(buf));
    qtee_wr_u32(buf, 526u);
    qtee_wr_u32(buf + 4, (uint32_t)fd);
    qtee_listener_dispatch_fs(buf, sizeof(buf));
    assert((int32_t)qtee_rd_u32(buf + 100) == 0);
    assert(qtee_rd_u64(buf + 48) == sizeof(sample) - 1);

    /* close */
    memset(buf, 0, sizeof(buf));
    qtee_wr_u32(buf, 521u);
    qtee_wr_u32(buf + 4, (uint32_t)fd);
    qtee_listener_dispatch_fs(buf, sizeof(buf));
    assert((int32_t)qtee_rd_u32(buf + 4) == 0);

    /* opendir + readdir on /persist/data/pfm/licenses */
    memset(buf, 0, sizeof(buf));
    qtee_wr_u32(buf, 537u);
    strcpy((char *)(buf + 4), "/persist/data/pfm/licenses");
    qtee_listener_dispatch_fs(buf, sizeof(buf));
    assert((int32_t)qtee_rd_u32(buf + 12) == 0);
    uint64_t dh = qtee_rd_u64(buf + 4);
    assert(dh != 0);

    memset(buf, 0, sizeof(buf));
    qtee_wr_u32(buf, 538u);
    qtee_wr_u64(buf + 4, dh);
    qtee_listener_dispatch_fs(buf, sizeof(buf));
    assert((int32_t)qtee_rd_u32(buf + 279) == 0);
    assert(qtee_rd_u64(buf + 4) != 0);
    assert(buf[22] == 8u);
    assert(strcmp((char *)(buf + 23), "test.pfm.inst") == 0);

    /* Next readdir returns EOF (d_ino == 0, ret == 0) */
    memset(buf, 0, sizeof(buf));
    qtee_wr_u32(buf, 538u);
    qtee_wr_u64(buf + 4, dh);
    qtee_listener_dispatch_fs(buf, sizeof(buf));
    assert((int32_t)qtee_rd_u32(buf + 279) == 0);
    assert(qtee_rd_u64(buf + 4) == 0);

    /* TIME 0x303 getsystime & 0x304 gettimems */
    memset(buf, 0, sizeof(buf));
    qtee_wr_u32(buf, 0x303u);
    qtee_listener_dispatch_time(buf, sizeof(buf));
    assert((int32_t)qtee_rd_u32(buf + 40) == 0);
    assert((int32_t)qtee_rd_u32(buf + 24) == 126); /* 2026 - 1900 */
    assert((int32_t)qtee_rd_u32(buf + 20) == 11);  /* December */

    memset(buf, 0, sizeof(buf));
    qtee_wr_u32(buf, 0x304u);
    qtee_listener_dispatch_time(buf, sizeof(buf));
    assert(qtee_rd_u64(buf + 4) == mock_sec * 1000ULL + 123ULL);

    /* QFS4008 aline_mlut maps into /persist/fingerprint/aline_mlut while raw fpdump stays blocked */
    qtee_ovl_dirty = false;
    memset(buf, 0, sizeof(buf));
    qtee_wr_u32(buf, 514u);
    strcpy((char *)(buf + 4), "/data/vendor/fpdump/qfs4008/aline_mlut/aline_bin.dat");
    qtee_wr_u32(buf + 0x104, QTEE_LINUX_O_CREAT | QTEE_LINUX_O_RDWR);
    qtee_listener_dispatch_fs(buf, sizeof(buf));
    int32_t mlut_fd = (int32_t)qtee_rd_u32(buf + 4);
    assert(mlut_fd >= 1);
    assert(qtee_vfs_find("/persist/fingerprint/aline_mlut/aline_bin.dat") >= 0);
    assert(qtee_ovl_dirty);
    memset(buf, 0, sizeof(buf));
    qtee_wr_u32(buf, 521u);
    qtee_wr_u32(buf + 4, (uint32_t)mlut_fd);
    qtee_listener_dispatch_fs(buf, sizeof(buf));

    memset(buf, 0, sizeof(buf));
    qtee_wr_u32(buf, 514u);
    strcpy((char *)(buf + 4), "/data/vendor/fpdump/qfs4008/raw_frame.bin");
    qtee_wr_u32(buf + 0x104, QTEE_LINUX_O_CREAT | QTEE_LINUX_O_RDWR);
    qtee_listener_dispatch_fs(buf, sizeof(buf));
    assert((int32_t)qtee_rd_u32(buf + 4) == -1);
}

static void test_qteels_wire(void) {
    svc_qteels_start();
    assert(pub_svc == 1059u && pub_ver == 1u && pub_inst == 0u);

    /* Build a full-size 1024-byte QTEELS REQ (msg 0x0020) */
    uint8_t req_tlvs[1200];
    size_t pos = 0;
    uint8_t payload[1024];
    for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)(i & 0xffu);

    assert(svc_tlv_put_u32(req_tlvs, sizeof(req_tlvs), &pos, 0x01u, 7u));
    assert(svc_tlv_put_u16(req_tlvs, sizeof(req_tlvs), &pos, 0x02u, 0x1234u));
    assert(svc_tlv_put_u8(req_tlvs, sizeof(req_tlvs), &pos, 0x03u, 1u));
    req_tlvs[pos + 0] = 0x04u;
    req_tlvs[pos + 1] = (uint8_t)(1026u & 0xffu);
    req_tlvs[pos + 2] = (uint8_t)(1026u >> 8);
    req_tlvs[pos + 3] = (uint8_t)(1024u & 0xffu);
    req_tlvs[pos + 4] = (uint8_t)(1024u >> 8);
    memcpy(req_tlvs + pos + 5u, payload, 1024u);
    pos += 5u + 1024u;
    assert(pos == 1045u); /* Exact max_msg_len from ssgtzd! */

    uint8_t pkt[1280];
    size_t plen = annibale_qmi_encode_msg(pkt, sizeof(pkt), 0x00u, 9u, 0x0020u, req_tlvs, (uint16_t)pos);
    assert(plen == 1052u);

    svc_qteels_rx(NULL, 1u, 42u, pkt, plen);
    /* Immediate QMI RESP must have flags=0x02, txn=9, msg=0x0020, TLV 0x02=(0,0), TLV 0x10=0 */
    assert(last_tx_node == 1u && last_tx_port == 42u);
    assert(last_tx_pkt[0] == 0x02u && last_tx_pkt[1] == 9u && last_tx_pkt[3] == 0x20u);
    uint16_t rl = 0;
    const uint8_t *rv = annibale_qmi_find_tlv(last_tx_pkt + 7, last_tx_len - 7, 0x10u, &rl);
    assert(rv != NULL && rl == 4u && qtee_rd_u32(rv) == 0u);
    assert(svc_qteels_q_count == 1u);

    /* Send max-size 1024-byte QMI IND 0x0020 */
    uint8_t resp[1024];
    size_t rlen = 0;
    assert(annibale_qtee_pfm_check(true, payload, 1024u, resp, sizeof(resp), &rlen) == 0);
    assert(rlen == 1024u);
    assert(svc_qteels_send_ind(1u, 42u, 0u, 0x1234u, 1u, resp, rlen) == 0);
    assert(last_tx_pkt[0] == 0x04u && last_tx_pkt[3] == 0x20u);
    assert(last_tx_len == 7u + 1045u); /* Exact 1045B max IND payload! */
    const uint8_t *dv = annibale_qmi_find_tlv(last_tx_pkt + 7, last_tx_len - 7, 0x04u, &rl);
    assert(dv != NULL && rl == 1026u && qtee_rd_u16(dv) == 1024u && dv[2] == (0x00u ^ 0xa5u));
}

int main(void) {
    test_ufs_whitelist();
    test_rpmb_listener();
    test_rpmb_large_read(248); /* Issue #20 */
    test_rpmb_large_read(64);
    test_fs_and_time_listeners();
    test_qteels_wire();
    printf("PASS: test-annibale-qtee\n");
    return 0;
}
'''


def main() -> None:
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "test_qtee.c"
        exe = Path(td) / "test_qtee"
        src.write_text(TEST_C)
        subprocess.run(
            ["clang", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-O2", str(src), "-o", str(exe)],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
