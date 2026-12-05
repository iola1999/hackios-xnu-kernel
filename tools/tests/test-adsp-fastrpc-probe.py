#!/usr/bin/env python3
"""Host ASan+UBSan tests for annibale_adsp_fastrpc (SMMU, GLINK, root and sensors sessions, apps_std)."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
ANNIBALE_DIR = ROOT / "xnu/files/bsd/dev/annibale"

HARNESS = r"""
#define ADSP_FASTRPC_HOST_TEST 1

#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GLINK_INTENT        5u
#define GLINK_RX_INTENT_REQ 7u
#define GLINK_TX_DATA       9u
#define GLINK_TX_DATA_CONT  12u
#define PAGE_SIZE           4096u
#define MIN(a, b)           ((a) < (b) ? (a) : (b))
#define Z_WAITOK            0
#define Z_ZERO              1
#define bzero(p, n)         memset((p), 0, (n))
#define kalloc_type(T, fl)  ((T *)calloc(1, sizeof(T)))
#define kfree_type(T, p)    free(p)
#ifndef __DECONST
#define __DECONST(type, p)  ((type)(uintptr_t)(const void *)(p))
#endif

typedef int lck_mtx_t;
static lck_mtx_t glink_intent_lock;
static lck_mtx_t glink_rx_lock;
static void lck_mtx_lock(lck_mtx_t *m) { (void)m; }
static void lck_mtx_unlock(lck_mtx_t *m) { (void)m; }
#define kalloc_data(sz, fl) calloc(1, (sz))
#define kfree_data(p, sz)   free(p)

struct glink_remote_intent {
    struct glink_remote_intent *next;
    uint32_t id, size;
    bool free;
};
struct glink_intent_pool {
    struct glink_remote_intent *head;
};
static uint64_t now_us(void) { return 0; }
static void sleep_us(uint32_t us) { (void)us; }
static void glink_poll_rx(void) {}
static uint32_t g_cmd2_req_count = 0;
static uint16_t g_cmd2_last_cmd = 0, g_cmd2_last_p1 = 0;
static uint32_t g_cmd2_last_p2 = 0;
static void glink_send_cmd2(uint16_t cmd, uint16_t p1, uint32_t p2) {
    g_cmd2_last_cmd = cmd;
    g_cmd2_last_p1 = p1;
    g_cmd2_last_p2 = p2;
    if (cmd == GLINK_RX_INTENT_REQ) {
        g_cmd2_req_count++;
    }
}

static uint32_t glink_our_q = 0x1000u;
static uint32_t glink_our_q_size = 0x4000u;
static uint32_t glink_tx_write_pos = 0;
static uint16_t adsp_ipcrtr_our_cid = 4u, adsp_ipcrtr_their_cid = 9u;
static uint16_t glink_pmic_our_cid = 3u, glink_pmic_their_cid = 8u;
static uint16_t glink_gpr_our_cid = 2u, glink_gpr_their_cid = 7u;

static uint32_t g_open_calls = 0;
static uint16_t g_open_cid = 0;
static char g_open_name[32];
static uint32_t g_intent_count = 0;
static uint32_t g_intent_sizes[32];
static uint32_t g_log_count = 0;
static char g_logs[128][320];
static uint8_t g_smem[0x2000];

struct tx_record {
    uint16_t cmd;
    uint16_t cid;
    uint32_t iid;
    uint32_t chunk;
    uint32_t left;
    uint8_t  payload[512];
};
static struct tx_record g_tx_recs[64];
static uint32_t g_tx_rec_count = 0;

/* Virtual SMMU registers (4 KiB GR0 + 4 KiB GR1 + 16 x 4 KiB CBs = 72 KiB, 1-to-1 pages=1? Use pages=2, pg_sz=0x1000) */
static uint32_t g_smmu_regs[0x20000 / 4u];

static void say(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_logs[g_log_count % 128u], sizeof(g_logs[0]), fmt, ap);
    g_log_count++;
    va_end(ap);
}
#define LOG(k) (g_logs[(g_log_count - 1u - (k)) % 128u])
static bool log_since(uint32_t mark, const char *needle) {
    for (uint32_t i = mark; i < g_log_count; i++) {
        if (i + 128u >= g_log_count && strstr(g_logs[i % 128u], needle) != NULL) return true;
    }
    return false;
}

static bool g_smmu_locked;
static uint32_t g_camera_bank = UINT32_MAX;
static void annibale_apps_smmu_lock(void) { assert(!g_smmu_locked); g_smmu_locked = true; }
static void annibale_apps_smmu_unlock(void) { assert(g_smmu_locked); g_smmu_locked = false; }
static bool annibale_camera_smmu_bank_retained(uint32_t bank)
{
    assert(g_smmu_locked);
    return bank == g_camera_bank;
}
static bool adsp_smmu_map(void) { assert(!g_smmu_locked); return true; }
static uint32_t adsp_smmu_rd(uint32_t off) {
    assert(g_smmu_locked);
    assert(off + 4u <= sizeof(g_smmu_regs) && (off & 3u) == 0);
    return g_smmu_regs[off / 4u];
}
static void adsp_smmu_wr(uint32_t off, uint32_t val) {
    assert(g_smmu_locked);
    assert(off + 4u <= sizeof(g_smmu_regs) && (off & 3u) == 0);
    g_smmu_regs[off / 4u] = val;
}

static uint8_t g_heap_mem[0x00c00000u];
static uint8_t g_invoke_mem[0x10000u] __attribute__((aligned(4096)));
static uint8_t g_sns_mem[0x10000u] __attribute__((aligned(4096)));
/* lowdma=0xc772c000 lowdma_mb=128 (s2m boot-args): heap, then the root and sensors staging slots. */
static uint64_t g_lowdma[2] = { 0xc772c000ULL, 128u };
static uint64_t g_fake_heap_pa = 0xcdc00000ULL, g_fake_buf_pa = 0xcdbe0000ULL, g_fake_sns_pa = 0xcdbf0000ULL;
static uint64_t g_now_us_val = 0;

static uint64_t host_now_us(void) { return g_now_us_val; }
static void adsp_fastrpc_cache_clean(uint64_t va, uint32_t size) { (void)va; (void)size; }

#include "adsp-fastrpc.fixture.c"

static int64_t annibale_tz_assign_mem_perms(uint64_t pa, uint64_t sz, const uint32_t *vmids,
    const uint32_t *perms, uint32_t cnt, uint64_t *r1) {
    assert(pa != 0 && sz == 0x00c00000u && vmids != NULL && perms != NULL && cnt >= 1u && cnt <= 2u);
    if (g_tz_call_count < 4u) {
        g_tz_calls[g_tz_call_count].cnt = cnt;
        g_tz_calls[g_tz_call_count].v0 = vmids[0];
        g_tz_calls[g_tz_call_count].v1 = cnt > 1u ? vmids[1] : 0u;
        g_tz_calls[g_tz_call_count].perm = perms[0];
    }
    uint32_t idx = g_tz_call_count++;
    if (idx == g_tz_succeed_on_idx) {
        if (r1) *r1 = 0;
        return 0;
    }
    if (r1) *r1 = 0x56u;
    return -2;
}

static bool glink_q_write(uint32_t q_off, uint32_t q_sz, uint32_t *write_at, const void *buf, uint32_t len) {
    (void)q_off; (void)q_sz; (void)write_at;
    const uint32_t *w = (const uint32_t *)buf;
    uint16_t cmd = (uint16_t)(w[0] & 0xffffu);
    uint16_t cid = (uint16_t)(w[0] >> 16);
    if (cmd == GLINK_INTENT && len == 16u && g_intent_count < 32u) {
        g_intent_sizes[g_intent_count++] = w[2];
    } else if ((cmd == GLINK_TX_DATA || cmd == GLINK_TX_DATA_CONT) && len >= 16u && g_tx_rec_count < 64u) {
        struct tx_record *rec = &g_tx_recs[g_tx_rec_count++];
        rec->cmd = cmd;
        rec->cid = cid;
        rec->iid = w[1];
        rec->chunk = w[2];
        rec->left = w[3];
        assert(rec->chunk <= sizeof(rec->payload));
        assert(16u + rec->chunk == len);
        memcpy(rec->payload, (const uint8_t *)buf + 16u, rec->chunk);
    }
    return true;
}

static void glink_send_open(uint16_t cid, const char *name) {
    g_open_calls++;
    g_open_cid = cid;
    strncpy(g_open_name, name, sizeof(g_open_name) - 1u);
    g_open_name[sizeof(g_open_name) - 1u] = '\0';
}

static bool smem_peek(uint32_t off, void *dst, uint32_t len) {
    assert(off + len <= sizeof(g_smem));
    memcpy(dst, g_smem + off, len);
    return true;
}

#include "annibale_adsp_intents.inc"
#include "annibale_adsp_fastrpc.inc"

static int adsp_apps_std_vfs_stat(const char *local, struct apps_std_stat_wire *st) {
    const struct fs_node *f = fs_find(local);
    g_vfs_calls++;
    if (f == NULL) return ENOENT;
    memset(st, 0, sizeof(*st));
    st->dev = 1u;
    st->ino = f->ino;
    st->mode = f->dir ? 040755u : 0100644u;
    st->nlink = 1u;
    st->size = f->size;
    st->mtime = 1230768000;
    return 0;
}

static void init_mock_smmu(void) {
    memset(g_smmu_regs, 0, sizeof(g_smmu_regs));
    g_smmu_regs[ADSP_SMMU_IDR0 / 4u] = 64u;
    g_smmu_regs[ADSP_SMMU_IDR1 / 4u] = 16u | (0u << 28); /* 16 banks, pages=2, 4 KiB */
    /* handoff-smrs=<0x800 0x02> at slot 0 -> bank 0 */
    g_smmu_regs[ADSP_SMMU_SMR(0) / 4u] = ADSP_SMMU_SMR_VALID | (0x0002u << 16) | 0x0800u;
    g_smmu_regs[ADSP_SMMU_S2CR(0) / 4u] = 0u;
    g_smmu_regs[ADSP_SMMU_CBAR(0x1000u, 0u) / 4u] = ADSP_SMMU_CBAR_S1_BYPASS;
    g_smmu_regs[ADSP_SMMU_CBA2R(0x1000u, 0u) / 4u] = 1u;
    /* audio_reach at slot 1 -> bank 15, plus pre-claimed bank 14 via CBAR */
    g_smmu_regs[ADSP_SMMU_SMR(1) / 4u] = ADSP_SMMU_SMR_VALID | 0x1001u;
    g_smmu_regs[ADSP_SMMU_S2CR(1) / 4u] = 15u;
    g_smmu_regs[ADSP_SMMU_CBAR(0x1000u, 15u) / 4u] = ADSP_SMMU_CBAR_S1_BYPASS;
    g_smmu_regs[ADSP_SMMU_CBA2R(0x1000u, 15u) / 4u] = 1u;
    g_smmu_regs[ADSP_SMMU_CBAR(0x1000u, 14u) / 4u] = 0x20000u;
}

static void feed_adsp_msg(const void *data, uint32_t len) {
    assert(len <= sizeof(g_smem) - 32u);
    memcpy(g_smem + 16u, data, len);
    assert(adsp_fastrpc_rx_chunk(GLINK_TX_DATA, 11u, 0u, sizeof(g_smem), 0u, len, 0u));
}

static uint32_t sbuf_pack_in(uint8_t *dst, uint32_t n_in, const void **in_ptrs, const uint32_t *in_lens,
    uint32_t n_out, const uint32_t *out_lens) {
    uint32_t pos = 0;
    for (uint32_t i = 0; i < n_in; i++) {
        memcpy(dst + pos, &in_lens[i], 4u);
        pos += 4u;
        if (in_lens[i] > 0) {
            pos = (pos + 7u) & ~7u;
            memcpy(dst + pos, in_ptrs[i], in_lens[i]);
            pos += in_lens[i];
        }
    }
    for (uint32_t i = 0; i < n_out; i++) {
        memcpy(dst + pos, &out_lens[i], 4u);
        pos += 4u;
    }
    return pos;
}

static void sbuf_read_out(const uint8_t *src, uint32_t src_len, uint32_t n_out,
    const uint8_t **out_ptrs, uint32_t *out_lens) {
    uint32_t pos = 0;
    for (uint32_t i = 0; i < n_out; i++) {
        assert(pos + 4u <= src_len);
        memcpy(&out_lens[i], src + pos, 4u);
        pos += 4u;
        out_ptrs[i] = NULL;
        if (out_lens[i] > 0) {
            pos = (pos + 7u) & ~7u;
            assert(pos + out_lens[i] <= src_len);
            out_ptrs[i] = src + pos;
            pos += out_lens[i];
        }
    }
}


/* What the receive path does with a next2 reply: queue it.  Nothing is served yet. */
static void stage_next2(struct adsp_fastrpc_sess *s, uint32_t rev_ctx, uint32_t rev_handle, uint32_t rev_sc,
    const uint8_t *inbuf, uint32_t in_len) {
    uint8_t *mem = (uint8_t *)(uintptr_t)s->buf_va;
    assert(s->stage == FASTRPC_STAGE_WAIT_LISTENER_NEXT2);
    assert(in_len <= s->next2_out1_cap);
    uint32_t out0[4] = { rev_ctx, rev_handle, rev_sc, in_len };
    memcpy(mem + s->next2_out0_off, out0, 16u);
    if (in_len > 0) {
        memcpy(mem + s->next2_out1_off, inbuf, in_len);
    }
    struct fastrpc_wire_rsp rsp = { s->inflight_ctx, 0, 0 };
    feed_adsp_msg(&rsp, sizeof(rsp));
}
static void push_next2(struct adsp_fastrpc_sess *s, uint32_t rev_ctx, uint32_t rev_handle, uint32_t rev_sc,
    const uint8_t *inbuf, uint32_t in_len) {
    stage_next2(s, rev_ctx, rev_handle, rev_sc, inbuf, in_len);
    adsp_fastrpc_service();
}
#define push_next2_request(...) push_next2(&adsp_fastrpc_root, __VA_ARGS__)

/* One reverse request through a session's listener; returns its rc, *out points into the reply. */
static uint32_t g_rev_ctx = 0x1000u;
static int32_t rv(struct adsp_fastrpc_sess *s, uint32_t handle, uint32_t method, uint32_t n_in, const void **in,
    const uint32_t *in_lens, uint32_t n_out, const uint32_t *out_lens, const uint8_t **out) {
    uint8_t sbuf[2048];
    uint32_t lens[4];
    assert(n_out <= 4u);
    uint32_t slen = sbuf_pack_in(sbuf, n_in, in, in_lens, n_out, out_lens);
    g_tx_rec_count = 0;
    push_next2(s, ++g_rev_ctx, handle, ADSP_FASTRPC_SCALARS(method, n_in, n_out), sbuf, slen);
    assert(s->prev_rev_ctx == g_rev_ctx && s->stage == FASTRPC_STAGE_WAIT_LISTENER_NEXT2 && g_tx_rec_count == 1u);
    adsp_fastrpc_on_tx_done(g_tx_recs[0].iid, true);
    if (s->prev_rev_rc == 0 && n_out > 0) {
        sbuf_read_out(s->prev_outbufs, s->prev_outbufs_len, n_out, out, lens);
    }
    return s->prev_rev_rc;
}
#define SL(str) ((uint32_t)strlen(str) + 1u)
/* Name methods: primary input { w0, w1 } (prim_len bytes), then the name; getenv has a second output. */
static int32_t rv_name(struct adsp_fastrpc_sess *s, uint32_t method, uint32_t w0, uint32_t w1, uint32_t prim_len,
    const char *name, uint32_t out_len, const uint8_t **out) {
    uint32_t prim[2] = { w0, w1 };
    const void *in[2] = { prim, name };
    uint32_t in_lens[2] = { prim_len, SL(name) }, out_lens[2] = { out_len, 64u };
    uint32_t n_out = out_len == 0 ? 0u : (method == APPS_STD_OP_GETENV ? 2u : 1u);
    return rv(s, ADSP_FASTRPC_REV_APPS_STD, method, 2u, in, in_lens, n_out, out_lens, out);
}
static int32_t rv_fopen(struct adsp_fastrpc_sess *s, const char *env, const char *name, const char *mode, int32_t *fd) {
    uint32_t prim[4] = { env ? SL(env) : SL(name), env ? 2u : SL(mode), SL(name), SL(mode) };
    const void *in[5] = { prim, env ? env : name, env ? ";" : mode, name, mode };
    uint32_t in_lens[5] = { env ? 16u : 8u, prim[0], prim[1], prim[2], prim[3] }, out_len[1] = { 4u };
    const uint8_t *out[1] = { NULL };
    int32_t rc = rv(s, ADSP_FASTRPC_REV_APPS_STD, env ? APPS_STD_OP_FOPEN_WITH_ENV : APPS_STD_OP_FOPEN,
        env ? 5u : 3u, in, in_lens, 1u, out_len, out);
    if (rc == 0) memcpy(fd, out[0], 4u);
    return rc;
}
/* FILE methods: primary input { fd, w1 }; fread also returns the data buffer of w1 bytes. */
static int32_t rv_fd(struct adsp_fastrpc_sess *s, uint32_t method, int32_t fd, uint32_t w1, uint32_t out_len,
    const uint8_t **out) {
    uint32_t prim[2] = { (uint32_t)fd, w1 };
    const void *in[1] = { prim };
    uint32_t in_lens[1] = { method == APPS_STD_OP_FREAD ? 8u : 4u }, out_lens[2] = { out_len, w1 };
    uint32_t n_out = method == APPS_STD_OP_FREAD ? 2u : (out_len ? 1u : 0u);
    return rv(s, ADSP_FASTRPC_REV_APPS_STD, method, 1u, in, in_lens, n_out, out_lens, out);
}
static int32_t rv_dir(struct adsp_fastrpc_sess *s, uint32_t method, uint64_t h, const uint8_t **out) {
    const void *in[1] = { &h };
    uint32_t in_lens[1] = { 8u }, out_lens[1] = { APPS_STD_DIRENT_SIZE };
    return rv(s, ADSP_FASTRPC_REV_APPS_STD, method, 1u, in, in_lens, method == APPS_STD_OP_READDIR ? 1u : 0u,
        out_lens, out);
}

static void fresh(void) { init_mock_smmu(); adsp_fastrpc_reset(); }
static void chan_up(uint32_t iid, uint32_t n) {
    adsp_fastrpc_on_open("fastrpcglink-apps-dsp", 11u);
    adsp_fastrpc_on_open_ack(ADSP_FASTRPC_OUR_CID);
    for (uint32_t i = 0; i < n; i++) adsp_fastrpc_on_intent(11u, iid + i, 512u);
}

/* Drive a session from a sent INIT_ATTACH to the blocking adsp_listener_next2. */
static void bring_to_next2(struct adsp_fastrpc_sess *s, uint32_t mod) {
    static const enum adsp_fastrpc_stage next[4] = { FASTRPC_STAGE_WAIT_REMOTECTL_OPEN,
        FASTRPC_STAGE_WAIT_LISTENER_REGISTER, FASTRPC_STAGE_WAIT_LISTENER_INIT2, FASTRPC_STAGE_WAIT_LISTENER_NEXT2 };
    uint8_t *mem = (uint8_t *)(uintptr_t)s->buf_va;
    uint32_t out0[2] = { mod, 0u };
    assert(s->stage == FASTRPC_STAGE_WAIT_INIT_ROOT && g_tx_rec_count > 0u && g_tx_rec_count < 60u);
    for (uint32_t i = 0; i < 4u; i++) {
        adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);
        if (s->stage == FASTRPC_STAGE_WAIT_REMOTECTL_OPEN) memcpy(mem + s->open_out_off, out0, sizeof(out0));
        struct fastrpc_wire_rsp r = { s->inflight_ctx, 0, 0 };
        feed_adsp_msg(&r, sizeof(r));
        adsp_fastrpc_service();
        assert(s->stage == next[i]);
        struct fastrpc_wire_msg m;
        memcpy(&m, g_tx_recs[g_tx_rec_count - 1u].payload, sizeof(m));
        assert(m.ctx == s->inflight_ctx && (m.ctx & 0xfu) == s->pd && m.client_id == s->client_id);
        assert(m.addr == (ADSP_FASTRPC_SID_HI | s->buf_pa));
    }
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);
    assert(s->mod_handle == mod);
}

int main(void) {
    fs_add(VOL "/persist/sensors/registry/registry", true, NULL, 0);
    fs_add(VOL "/persist/sensors/registry/registry/sm8750_gls6151.json.glsx_platform.config", false, k_gls_cfg,
        sizeof(k_gls_cfg) - 1u);
    fs_add(VOL "/vendor/etc/sensors/config/sensors_list.txt", false, k_sensors_list, sizeof(k_sensors_list) - 1u);
    adsp_fastrpc_test_now_us = host_now_us;

    /* 1. SMMU compute-cb@2 S1 bypass, handoff-smrs & TYPE_TRANS bank avoidance, conflict safety. */
    fresh();
    assert(adsp_fastrpc_smmu_configure());
    assert(adsp_fastrpc_smmu_bank == 13u);
    assert(adsp_fastrpc_smmu_slots[0] == 2 && adsp_fastrpc_smmu_slots[1] == 3);
    assert(g_smmu_regs[ADSP_SMMU_SMR(0) / 4u] == (ADSP_SMMU_SMR_VALID | (0x0002u << 16) | 0x0800u));
    assert(g_smmu_regs[ADSP_SMMU_SMR(1) / 4u] == (ADSP_SMMU_SMR_VALID | 0x1001u));
    assert(g_smmu_regs[ADSP_SMMU_SMR(2) / 4u] == (ADSP_SMMU_SMR_VALID | (0x0080u << 16) | 0x1004u));
    assert(g_smmu_regs[ADSP_SMMU_SMR(3) / 4u] == (ADSP_SMMU_SMR_VALID | (0x0020u << 16) | 0x1044u));
    assert(g_smmu_regs[ADSP_SMMU_S2CR(2) / 4u] == 13u && g_smmu_regs[ADSP_SMMU_S2CR(3) / 4u] == 13u);
    assert(g_smmu_regs[ADSP_SMMU_CBAR(0x1000u, 13u) / 4u] == ADSP_SMMU_CBAR_S1_BYPASS);
    assert(g_smmu_regs[ADSP_SMMU_CBA2R(0x1000u, 13u) / 4u] == 1u);
    adsp_fastrpc_smmu_teardown();
    assert(g_smmu_regs[ADSP_SMMU_SMR(2) / 4u] == 0u && g_smmu_regs[ADSP_SMMU_SMR(3) / 4u] == 0u);
    assert(g_smmu_regs[ADSP_SMMU_CBAR(0x1000u, 13u) / 4u] == 0u);
    assert(g_smmu_regs[ADSP_SMMU_SMR(0) / 4u] == (ADSP_SMMU_SMR_VALID | (0x0002u << 16) | 0x0800u));
    assert(g_smmu_regs[ADSP_SMMU_SMR(1) / 4u] == (ADSP_SMMU_SMR_VALID | 0x1001u));

    /* The last CB belongs to the shared bypass even before AudioReach or PCIe starts. */
    fresh();
    g_smmu_regs[ADSP_SMMU_SMR(1) / 4u] = 0;
    g_smmu_regs[ADSP_SMMU_CBAR(0x1000u, 15u) / 4u] = 0;
    g_smmu_regs[ADSP_SMMU_CBA2R(0x1000u, 15u) / 4u] = 0;
    g_camera_bank = 13u;
    assert(adsp_fastrpc_smmu_configure() && adsp_fastrpc_smmu_bank == 12u);
    adsp_fastrpc_smmu_teardown();
    assert(!g_smmu_locked);
    g_camera_bank = UINT32_MAX;
    fresh();

    /* Conflict with existing overlapping stream rejects safely. */
    g_smmu_regs[ADSP_SMMU_SMR(5) / 4u] = ADSP_SMMU_SMR_VALID | 0x1084u;
    assert(!adsp_fastrpc_smmu_configure());
    g_smmu_regs[ADSP_SMMU_SMR(5) / 4u] = 0u;

    /* Respect first_s1 lower bound, geometry limit, and VMID low-byte CBAR reuse. */
    fresh();
    g_smmu_regs[ADSP_SMMU_IDR1 / 4u] = 16u | (14u << 16) | (0u << 28); /* first_s1=14, banks 14 & 15 already used */
    assert(!adsp_fastrpc_smmu_configure());
    g_smmu_regs[ADSP_SMMU_IDR1 / 4u] = 16u | (7u << 28) | (1u << 31); /* (256+16)*64 KiB > ADSP_APPS_SMMU_SIZE */
    assert(!adsp_fastrpc_smmu_configure());
    fresh();
    g_smmu_regs[ADSP_SMMU_SMR(2) / 4u] = ADSP_SMMU_SMR_VALID | (0x0080u << 16) | 0x1004u;
    g_smmu_regs[ADSP_SMMU_S2CR(2) / 4u] = 13u;
    g_smmu_regs[ADSP_SMMU_SMR(3) / 4u] = ADSP_SMMU_SMR_VALID | (0x0020u << 16) | 0x1044u;
    g_smmu_regs[ADSP_SMMU_S2CR(3) / 4u] = 13u;
    g_smmu_regs[ADSP_SMMU_CBAR(0x1000u, 13u) / 4u] = ADSP_SMMU_CBAR_S1_BYPASS | 0x42u;
    g_smmu_regs[ADSP_SMMU_CBA2R(0x1000u, 13u) / 4u] = 1u;
    assert(adsp_fastrpc_smmu_configure());
    assert(adsp_fastrpc_smmu_bank == 13u && !adsp_fastrpc_smmu_bank_owned);
    adsp_fastrpc_smmu_teardown();
    assert((g_smmu_regs[ADSP_SMMU_CBAR(0x1000u, 13u) / 4u] & ~0xffu) == ADSP_SMMU_CBAR_S1_BYPASS);
    init_mock_smmu();

    /* 2. Stage 1 GLINK open, intents, ring-wrap reassembly, oversize guard. */
    adsp_fastrpc_reset();
    adsp_fastrpc_request_open();
    assert(g_open_calls == 1u && strcmp(g_open_name, "fastrpcglink-apps-dsp") == 0);
    adsp_fastrpc_on_open("unrelated_chan", 99u);
    assert(adsp_fastrpc_their_cid == 0);
    chan_up(0u, 0u);
    assert(adsp_fastrpc_ready && g_intent_count == ADSP_FASTRPC_INTENT_COUNT);
    assert(g_intent_sizes[0] == ADSP_FASTRPC_INTENT_SIZE);
    assert(adsp_glink_our_cid_for(11u) == ADSP_FASTRPC_OUR_CID);
    assert(adsp_glink_our_cid_for(9u) == adsp_ipcrtr_our_cid);
    assert(adsp_glink_our_cid_for(99u) == 0);
    adsp_fastrpc_on_intent_req(11u);
    assert(g_intent_count == 2u * ADSP_FASTRPC_INTENT_COUNT);
    assert(adsp_fastrpc_intents.head == NULL);
    (void)glink_rx_lock;
    (void)glink_take_their_intent;

    uint32_t probe_msg[6] = { 0x11223344u, 0x55667788u, 0x00000003u, 0x01020304u, 0xaabbccddu, 0xdeadbeefu };
    uint8_t raw[24];
    memcpy(raw, probe_msg, sizeof(raw));
    uint32_t q_sz = sizeof(g_smem), r0 = q_sz - 24u;
    for (uint32_t i = 0; i < 12u; i++) g_smem[(r0 + 16u + i) % q_sz] = raw[i];
    assert(adsp_fastrpc_rx_chunk(GLINK_TX_DATA, 11u, 0u, q_sz, r0, 12u, 12u));
    for (uint32_t i = 0; i < 12u; i++) g_smem[(64u + 16u + i) % q_sz] = raw[12u + i];
    assert(adsp_fastrpc_rx_chunk(GLINK_TX_DATA_CONT, 11u, 0u, q_sz, 64u, 12u, 0u));
    assert(adsp_fastrpc_rx_count == 1u && adsp_fastrpc_has_pending());
    assert(adsp_fastrpc_rx_chunk(GLINK_TX_DATA, 11u, 0u, q_sz, 0u, 100u, ADSP_FASTRPC_REASM_MAX));
    assert(adsp_fastrpc_rx_chunk(GLINK_TX_DATA_CONT, 11u, 0u, q_sz, 0u, 100u, 0u));
    assert(adsp_fastrpc_rx_count == 2u);

    /* 3. Missing remote intents trigger throttled GLINK_RX_INTENT_REQ, then root attach + listener. */
    g_cmd2_req_count = 0;
    g_now_us_val = 100000ULL;
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_IDLE);
    assert(g_cmd2_req_count == 1u && g_cmd2_last_cmd == GLINK_RX_INTENT_REQ);
    assert(g_cmd2_last_p1 == ADSP_FASTRPC_OUR_CID && g_cmd2_last_p2 == ADSP_FASTRPC_REMOTE_INTENT_MIN);
    g_now_us_val = 200000ULL;
    adsp_fastrpc_service();
    assert(g_cmd2_req_count == 1u);
    g_now_us_val = 600000ULL;
    adsp_fastrpc_service();
    assert(g_cmd2_req_count == 2u);

    adsp_fastrpc_on_intent(11u, 101u, 512u);
    adsp_fastrpc_on_intent(11u, 102u, 512u);
    g_tx_rec_count = 0;
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_INIT_ROOT);
    assert(g_tx_rec_count == 1u && g_tx_recs[0].chunk == sizeof(struct fastrpc_wire_msg));
    adsp_fastrpc_on_tx_done(g_tx_recs[0].iid, true);

    struct fastrpc_wire_msg init_msg;
    memcpy(&init_msg, g_tx_recs[0].payload, sizeof(init_msg));
    assert(init_msg.client_id == ADSP_FASTRPC_CLIENT_ID);
    assert(init_msg.handle == ADSP_FASTRPC_INIT_HANDLE);
    assert(init_msg.sc == ADSP_FASTRPC_SCALARS(ADSP_FASTRPC_RMID_INIT_ATTACH, 1, 0));
    assert((init_msg.ctx & 0xffu) == ADSP_FASTRPC_ROOT_PD);
    assert((init_msg.addr >> 32) == ADSP_FASTRPC_COMPUTE_SID);
    const struct fastrpc_remote_buf *rpra = (const struct fastrpc_remote_buf *)g_invoke_mem;
    const struct fastrpc_phy_page *pages = (const struct fastrpc_phy_page *)(
        (const struct fastrpc_invoke_buf *)(rpra + 1) + 1);
    assert(rpra[0].len == sizeof(int32_t));
    assert((pages[0].addr >> 32) == ADSP_FASTRPC_COMPUTE_SID);
    int32_t attach_pid = 0;
    memcpy(&attach_pid, g_invoke_mem + (uint32_t)(rpra[0].pv - (ADSP_FASTRPC_SID_HI | g_fake_buf_pa)), sizeof(attach_pid));
    assert(attach_pid == ADSP_FASTRPC_CLIENT_ID);

    /* INIT_ATTACH(root) succeeds -> remotectl_open(adsp_default_listener1 URI) */
    struct fastrpc_wire_rsp rsp = { init_msg.ctx, 0, 0 };
    feed_adsp_msg(&rsp, sizeof(rsp));
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_REMOTECTL_OPEN);
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);

    struct fastrpc_wire_msg open_msg;
    memcpy(&open_msg, g_tx_recs[g_tx_rec_count - 1u].payload, sizeof(open_msg));
    assert(open_msg.handle == ADSP_FASTRPC_REMOTECTL_HANDLE);
    assert(open_msg.sc == ADSP_FASTRPC_SCALARS(ADSP_FASTRPC_REMOTECTL_OPEN, 2, 2));
    assert((open_msg.ctx & 0xffu) == ADSP_FASTRPC_ROOT_PD);
    assert(rpra[0].len == 8u && rpra[1].len == sizeof(ADSP_FASTRPC_LISTENER_MOD));
    assert(rpra[2].len == 8u && rpra[3].len == ADSP_FASTRPC_DLERR_MAX);
    uint32_t open_prim[2] = { 0, 0 };
    memcpy(open_prim, g_invoke_mem + (uint32_t)(rpra[0].pv - (ADSP_FASTRPC_SID_HI | g_fake_buf_pa)), 8u);
    assert(open_prim[0] == sizeof(ADSP_FASTRPC_LISTENER_MOD) && open_prim[1] == ADSP_FASTRPC_DLERR_MAX);
    /* adsp.b09 0xf03bc9c1: the only name under which the listener1 skel is in the static table. */
    assert(strcmp((const char *)(g_invoke_mem +
        (uint32_t)(rpra[1].pv - (ADSP_FASTRPC_SID_HI | g_fake_buf_pa))),
        "file:///libadsp_default_listener1_skel.so?adsp_default_listener1_skel_handle_invoke&_modver=1.0") == 0);
    assert(adsp_fastrpc_root.open_out_off != 0 && adsp_fastrpc_root.open_err_off != 0);
    assert(adsp_fastrpc_root.open_out_off % 8u == 0 && adsp_fastrpc_root.open_err_off >= adsp_fastrpc_root.open_out_off + 8u);

    /* The DSP answers with the module handle in out[0] -> adsp_default_listener_register (mid 2). */
    uint32_t mod_handle_out[2] = { 0xd7u, 0u };
    memcpy(g_invoke_mem + adsp_fastrpc_root.open_out_off, mod_handle_out, sizeof(mod_handle_out));
    rsp.ctx = adsp_fastrpc_root.inflight_ctx;
    rsp.retval = 0;
    feed_adsp_msg(&rsp, sizeof(rsp));
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_LISTENER_REGISTER);
    assert(adsp_fastrpc_root.mod_handle == 0xd7u);
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);
    struct fastrpc_wire_msg reg_msg;
    memcpy(&reg_msg, g_tx_recs[g_tx_rec_count - 1u].payload, sizeof(reg_msg));
    assert(reg_msg.handle == 0xd7u);
    assert(reg_msg.sc == ADSP_FASTRPC_SCALARS(ADSP_FASTRPC_LISTENER_REGISTER, 0, 0));
    /* Zero-scalar invokes still carry the metadata page (Linux fastrpc_get_args()). */
    assert(reg_msg.addr == (ADSP_FASTRPC_SID_HI | g_fake_buf_pa) && reg_msg.size == ADSP_FASTRPC_PAGE_SIZE);

    /* register succeeds -> adsp_listener_init2 -> adsp_listener_next2 */
    rsp.ctx = adsp_fastrpc_root.inflight_ctx;
    rsp.retval = 0;
    feed_adsp_msg(&rsp, sizeof(rsp));
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_LISTENER_INIT2);
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);
    struct fastrpc_wire_msg init2_msg;
    memcpy(&init2_msg, g_tx_recs[g_tx_rec_count - 1u].payload, sizeof(init2_msg));
    assert(init2_msg.handle == ADSP_FASTRPC_LISTENER_HANDLE);
    assert(init2_msg.sc == ADSP_FASTRPC_SCALARS(ADSP_FASTRPC_LISTENER_INIT2, 0, 0));
    /* The root PD answers EBADPARM for handle 3/7 when addr is 0 (adsp.b09 0xf02612e4). */
    assert(init2_msg.addr == (ADSP_FASTRPC_SID_HI | g_fake_buf_pa) && init2_msg.size == ADSP_FASTRPC_PAGE_SIZE);
    {
        const uint32_t *fdlist_crc = (const uint32_t *)g_invoke_mem;
        for (uint32_t i = 0; i < (ADSP_FASTRPC_FDLIST_MAX * 8u + ADSP_FASTRPC_CRCLIST_MAX * 4u + 4u) / 4u; i++) {
            assert(fdlist_crc[i] == 0u);
        }
    }

    rsp.ctx = adsp_fastrpc_root.inflight_ctx;
    rsp.retval = 0;
    feed_adsp_msg(&rsp, sizeof(rsp));
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_LISTENER_NEXT2);
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);
    /* next2 blocks in the DSP until a reverse request exists, so it never times out. */
    g_now_us_val += 2u * ADSP_FASTRPC_CTX_TIMEOUT_US;
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_LISTENER_NEXT2 && adsp_fastrpc_root.inflight_ctx != 0);

    /* 4. Reverse RPC: apps_remotectl open("apps_std") */
    uint8_t sbuf_in[2048];
    const char uri[] = "file:///libapps_std_skel.so?apps_std_skel_handle_invoke";
    uint32_t rc_open_hdr[2] = { sizeof(uri), 64u };
    const void *rc_ptrs[2] = { rc_open_hdr, uri };
    uint32_t rc_lens[2] = { sizeof(rc_open_hdr), sizeof(uri) };
    uint32_t rc_out[2] = { 8u, 64u };
    uint32_t slen = sbuf_pack_in(sbuf_in, 2u, rc_ptrs, rc_lens, 2u, rc_out);
    push_next2_request(0x101u, 0u, ADSP_FASTRPC_SCALARS(0, 2, 2), sbuf_in, slen);
    assert(adsp_fastrpc_root.prev_rev_ctx == 0x101u && adsp_fastrpc_root.prev_rev_rc == 0);
    const uint8_t *out_ptrs[4] = { 0 };
    uint32_t out_lens[4] = { 0 };
    sbuf_read_out(adsp_fastrpc_root.prev_outbufs, adsp_fastrpc_root.prev_outbufs_len, 2u, out_ptrs, out_lens);
    int32_t rev_h = 0, rev_err = -1;
    memcpy(&rev_h, out_ptrs[0], 4u);
    memcpy(&rev_err, out_ptrs[0] + 4u, 4u);
    assert(rev_h == ADSP_FASTRPC_REV_APPS_STD && rev_err == 0);
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);

    /* 5. apps_std fopen + flen + fread + fclose on /vendor/etc/sensors/config/sensors_list.txt */
    struct adsp_fastrpc_sess *R0 = &adsp_fastrpc_root;
    const char sfile[] = "/vendor/etc/sensors/config/sensors_list.txt";
    int32_t fd = 0, bytes_read = 0, b_eof = 0;
    uint64_t fsz = 0;
    assert(rv_fopen(R0, NULL, sfile, "r", &fd) == 0 && fd >= ADSP_FASTRPC_FD_BASE);
    assert(rv_fd(R0, APPS_STD_OP_FLEN, fd, 0u, 8u, out_ptrs) == 0);
    memcpy(&fsz, out_ptrs[0], 8u);
    assert(fsz == sizeof(k_sensors_list) - 1u);
    assert(rv_fd(R0, APPS_STD_OP_FREAD, fd, 64u, 8u, out_ptrs) == 0);
    memcpy(&bytes_read, out_ptrs[0], 4u);
    memcpy(&b_eof, out_ptrs[0] + 4u, 4u);
    assert(bytes_read == (int32_t)(sizeof(k_sensors_list) - 1u) && b_eof == 1);
    assert(memcmp(out_ptrs[1], k_sensors_list, (size_t)bytes_read) == 0);
    assert(rv_fd(R0, APPS_STD_OP_FCLOSE, fd, 0u, 0u, NULL) == 0);

    /* 6. stat on /mnt/vendor/persist/sensors/registry/... and ENOENT logging on missing file. */
    const char reg_cfg[] = "/mnt/vendor/persist/sensors/registry/registry/sm8750_gls6151.json.glsx_platform.config";
    struct apps_std_stat_wire st_wire;
    assert(rv_name(R0, APPS_STD_OP_EXT, APPS_STD_EXT_STAT, SL(reg_cfg), 8u, reg_cfg, 96u, out_ptrs) == 0);
    memcpy(&st_wire, out_ptrs[0], sizeof(st_wire));
    assert(st_wire.size == sizeof(k_gls_cfg) - 1u);
    uint32_t before_missing = adsp_fastrpc_missing_logs;
    assert(rv_fopen(R0, NULL, "/vendor/etc/sensors/config/unknown_sensor_99.json", "r", &fd) == ENOENT);
    assert(adsp_fastrpc_missing_logs == before_missing + 1u);
    assert(strstr(LOG(0), "apps_std fopen '/vendor/etc/sensors/config/unknown_sensor_99.json' -> 2") != NULL);

    /* 6b. apps_std semantics of quic/fastrpc apps_std_imp.c with the Android search list. */
    {
        struct adsp_fastrpc_sess *R = &adsp_fastrpc_root;
        const uint8_t *o[2] = { NULL, NULL };
        int32_t fd2 = -1, got = 0, beof = -1;
        uint32_t mark = g_log_count;

        /* fopen_with_env: "" opens the name as given (outside the trees), then <dir>/adsp/<name>, <dir>/<name>. */
        g_vfs_trace_n = 0;
        assert(rv_fopen(R, "ADSP_LIBRARY_PATH", ".//lowi//lowi_lp.conf", "r", &fd2) == ENOENT);
        assert(g_vfs_trace_n == 4u);
        assert(strcmp(g_vfs_trace[0], VOL "/vendor/lib/rfsa/adsp/adsp/.//lowi//lowi_lp.conf") == 0);
        assert(strcmp(g_vfs_trace[1], VOL "/vendor/lib/rfsa/adsp/.//lowi//lowi_lp.conf") == 0);
        assert(strcmp(g_vfs_trace[2], VOL "/vendor/dsp/adsp/.//lowi//lowi_lp.conf") == 0);
        assert(strcmp(g_vfs_trace[3], VOL "/vendor/dsp/.//lowi//lowi_lp.conf") == 0);
        assert(log_since(mark, "apps_std ADSP_LIBRARY_PATH './/lowi//lowi_lp.conf' -> 2"));
        fs_add(VOL "/vendor/dsp/lowi/lowi_lp.conf", false, "k=1\n", 4u);
        g_vfs_trace_n = 0;
        assert(rv_fopen(R, "ADSP_LIBRARY_PATH", ".//lowi//lowi_lp.conf", "r", &fd2) == 0);
        assert(g_vfs_trace_n == 4u && fd2 >= ADSP_FASTRPC_FD_BASE);
        assert(rv_fd(R, APPS_STD_OP_FCLOSE, fd2, 0u, 0u, NULL) == 0);
        assert(rv_fopen(R, "FOO_PATH", "x", "r", &fd2) == APPS_STD_AEE_EBADPARM);
        /* fopen_with_env_fd (ext 36): ENOENT when the search finds nothing, ENOSYS for an existing file. */
        const char *fdn[2] = { "oemconfig.so", ".//lowi//lowi_lp.conf" };
        for (uint32_t i = 0; i < 2u; i++) {
            uint32_t fp[5] = { APPS_STD_EXT_FOPEN_ENV_FD, SL("ADSP_LIBRARY_PATH"), 2u, SL(fdn[i]), 2u }, fo[1] = { 8u };
            const void *fi[5] = { fp, "ADSP_LIBRARY_PATH", ";", fdn[i], "r" };
            uint32_t fl[5] = { 20u, fp[1], 2u, fp[3], 2u };
            assert(rv(R, ADSP_FASTRPC_REV_APPS_STD, APPS_STD_OP_EXT, 5u, fi, fl, 1u, fo, o) == (i == 0 ? ENOENT : ENOSYS));
        }
        assert(log_since(mark, "fopen_with_env_fd 'oemconfig.so' -> 2") && log_since(mark, "lowi_lp.conf' exists"));
        assert(rv_name(R, APPS_STD_OP_GETENV, SL("ADSP_LIBRARY_PATH"), 64u, 8u, "ADSP_LIBRARY_PATH", 4u, o) == -1);
        assert(rv_fopen(R, NULL, "/mnt/vendor/persist/../../etc/passwd", "r", &fd2) == EACCES);
        assert(rv_fopen(R, NULL, "/vendor/etc/sensors/new.json", "w", &fd2) == EROFS);
        assert(rv_fopen(R, NULL, "/system/etc/hosts", "r", &fd2) == ENOENT);
        assert(rv_fd(R, APPS_STD_OP_FREAD, 5, 16u, 8u, o) == EBADF);

        /* sns_registry_parser's writability probe: fopen "w", fwrite "DIR", fclose; data lands at fclose. */
        const char dirf[] = "/mnt/vendor/persist/sensors/registry/registry/DIR";
        assert(rv_fopen(R, NULL, dirf, "w", &fd2) == 0);
        const struct fs_node *dn = fs_find(VOL "/persist/sensors/registry/registry/DIR");
        assert(dn != NULL && dn->size == 0u);
        uint32_t fw_prim[2] = { (uint32_t)fd2, 3u }, fw_lens[2] = { 8u, 3u }, fw_out[1] = { 8u };
        const void *fw_in[2] = { fw_prim, "DIR" };
        assert(rv(R, ADSP_FASTRPC_REV_APPS_STD, APPS_STD_OP_FWRITE, 2u, fw_in, fw_lens, 1u, fw_out, o) == 0);
        memcpy(&got, o[0], 4u);
        assert(got == 3 && dn->size == 0u);
        assert(rv_fd(R, APPS_STD_OP_FCLOSE, fd2, 0u, 0u, NULL) == 0);
        assert(dn->size == 3u && memcmp(dn->data, "DIR", 3u) == 0);
        assert(rv_name(R, APPS_STD_OP_FILE_EXISTS, SL(dirf), 0u, 4u, dirf, 1u, o) == 0 && o[0][0] == 1u);
        assert(rv_name(R, APPS_STD_OP_FILE_EXISTS, SL("/odm/etc/a.json"), 0u, 4u, "/odm/etc/a.json", 1u, o) == 0 &&
            o[0][0] == 0u);

        /* opendir/readdir/closedir: ino + name per entry, then bEOF = 1. */
        const char regdir[] = "/mnt/vendor/persist/sensors/registry/registry";
        uint64_t dh = 0;
        uint32_t seen = 0;
        bool saw_cfg = false, saw_dir = false;
        assert(rv_name(R, APPS_STD_OP_OPENDIR, SL(regdir), 0u, 4u, regdir, 8u, o) == 0);
        memcpy(&dh, o[0], 8u);
        assert(dh == APPS_STD_DIR_BASE);
        for (beof = 0; beof == 0;) {
            assert(rv_dir(R, APPS_STD_OP_READDIR, dh, o) == 0 && seen < 8u);
            memcpy(&beof, o[0] + 260u, 4u);
            if (beof == 0) {
                saw_cfg |= strcmp((const char *)o[0] + 4u, "sm8750_gls6151.json.glsx_platform.config") == 0;
                saw_dir |= strcmp((const char *)o[0] + 4u, "DIR") == 0;
                seen++;
            }
        }
        assert(seen == 4u && saw_cfg && saw_dir);
        assert(rv_dir(R, APPS_STD_OP_CLOSEDIR, dh, NULL) == 0);
        assert(rv_dir(R, APPS_STD_OP_READDIR, dh, o) == EINVAL);
        assert(rv_name(R, APPS_STD_OP_OPENDIR, SL("/odm/etc/sensors"), 0u, 4u, "/odm/etc/sensors", 8u, o) == ENOENT);
        assert(rv_name(R, APPS_STD_OP_FREMOVE, SL(dirf), 0u, 4u, dirf, 0u, NULL) == 0 && fs_find(dn->path) == NULL);
        assert(rv_name(R, APPS_STD_OP_FREMOVE, SL(sfile), 0u, 4u, sfile, 0u, NULL) == EROFS);
        assert(rv_name(R, APPS_STD_OP_MKDIR, SL(regdir), 0755u, 8u, regdir, 0u, NULL) == EEXIST);

        /* fread reports EOF only when it read less than asked. */
        assert(rv_fopen(R, NULL, sfile, "r", &fd2) == 0);
        assert(rv_fd(R, APPS_STD_OP_FREAD, fd2, (uint32_t)sizeof(k_sensors_list) - 1u, 8u, o) == 0);
        memcpy(&got, o[0], 4u);
        memcpy(&beof, o[0] + 4u, 4u);
        assert(got == (int32_t)sizeof(k_sensors_list) - 1 && beof == 0);
        assert(rv_fd(R, APPS_STD_OP_FREAD, fd2, 16u, 8u, o) == 0);
        memcpy(&got, o[0], 4u);
        memcpy(&beof, o[0] + 4u, 4u);
        assert(got == 0 && beof == 1);
        assert(rv_fd(R, APPS_STD_OP_FCLOSE, fd2, 0u, 0u, NULL) == 0);

        /* Replacement streams use their own position; append streams still write at EOF. */
        {
            const char path[] = "/mnt/vendor/persist/sensors/registry/registry/parsed_file_list.csv";
            const char local[] = VOL "/persist/sensors/registry/registry/parsed_file_list.csv";
            const char env[] = "ADSP_LIBRARY_PATH";
            int32_t first, second;
            uint32_t pos;
            uint32_t prim[2] = { 0, 4u }, ilens[2] = { 8u, 4u }, olens[1] = { 8u };
            const void *in[2] = { prim, "row\n" };
            uint32_t seek[3];
            const void *seek_in[] = { seek };
            const uint32_t seek_len[] = { sizeof(seek) };

            assert(rv_fopen(R, env, path, "w", &first) == 0);
            prim[0] = (uint32_t)first;
            assert(rv(R, ADSP_FASTRPC_REV_APPS_STD, APPS_STD_OP_FWRITE, 2u, in, ilens, 1u, olens, o) == 0);
            assert(rv_fopen(R, env, path, "w", &second) == 0 && second != first);
            prim[0] = (uint32_t)second;
            assert(rv(R, ADSP_FASTRPC_REV_APPS_STD, APPS_STD_OP_FWRITE, 2u, in, ilens, 1u, olens, o) == 0);
            assert(rv_fd(R, APPS_STD_OP_FCLOSE, first, 0u, 0u, NULL) == 0);
            assert(rv_fd(R, APPS_STD_OP_FFLUSH, second, 0u, 0u, NULL) == 0);
            const struct fs_node *csv = fs_find(local);
            assert(csv && csv->size == 4u && memcmp(csv->data, "row\n", 4u) == 0);

            seek[0] = (uint32_t)second; seek[1] = 0; seek[2] = 0; /* rewind would change position */
            assert(rv(R, ADSP_FASTRPC_REV_APPS_STD, APPS_STD_OP_FSEEK, 1u, seek_in, seek_len, 0u, NULL, NULL) == EINVAL);
            assert(rv_fd(R, APPS_STD_OP_FTELL, second, 0u, 4u, o) == 0);
            memcpy(&pos, o[0], 4u);
            assert(pos == 4u);
            assert(rv_fopen(R, env, path, "a", &first) == 0);
            prim[0] = (uint32_t)first; in[1] = "tail";
            assert(rv(R, ADSP_FASTRPC_REV_APPS_STD, APPS_STD_OP_FWRITE, 2u, in, ilens, 1u, olens, o) == 0);
            assert(rv_fd(R, APPS_STD_OP_FCLOSE, first, 0u, 0u, NULL) == 0);
            assert(csv->size == 8u && memcmp(csv->data, "row\ntail", 8u) == 0);

            prim[0] = (uint32_t)second; in[1] = "next";
            assert(rv(R, ADSP_FASTRPC_REV_APPS_STD, APPS_STD_OP_FWRITE, 2u, in, ilens, 1u, olens, o) == 0);
            g_short_write = true;
            assert(rv_fd(R, APPS_STD_OP_FFLUSH, second, 0u, 0u, NULL) == EIO);
            assert(csv->size == 8u && memcmp(csv->data, "row\nneil", 8u) == 0);
            assert(rv_fd(R, APPS_STD_OP_FSYNC, second, 0u, 0u, NULL) == 0);
            assert(rv_fd(R, APPS_STD_OP_FCLOSE, second, 0u, 0u, NULL) == 0);
            assert(csv->size == 8u && memcmp(csv->data, "row\nnext", 8u) == 0);

            assert(rv_fopen(R, env, path, "w", &first) == 0);
            struct adsp_fastrpc_fd *slot = adsp_fastrpc_fd_get(first);
            slot->pos = INT64_MAX - 1u;
            prim[0] = (uint32_t)first;
            assert(rv(R, ADSP_FASTRPC_REV_APPS_STD, APPS_STD_OP_FWRITE, 2u, in, ilens, 1u, olens, o) == EFBIG);
            seek[0] = (uint32_t)first; seek[1] = 2; seek[2] = 1; /* signed seek offset would overflow */
            assert(rv(R, ADSP_FASTRPC_REV_APPS_STD, APPS_STD_OP_FSEEK, 1u, seek_in, seek_len, 0u, NULL, NULL) == EINVAL);
            assert(slot->pos == INT64_MAX - 1u && slot->size == 0u);
            assert(rv_fd(R, APPS_STD_OP_FCLOSE, first, 0u, 0u, NULL) == 0);
        }

        /* Methods without a server here say which handle and method went unanswered. */
        mark = g_log_count;
        assert(rv_name(R, 20u, SL("x"), 0u, 4u, "x", 0u, NULL) == ENOSYS);
        assert(rv_name(R, APPS_STD_OP_EXT, 33u, SL("x"), 8u, "x", 0u, NULL) == ENOSYS);
        assert(rv(R, 0x22u, 3u, 0u, NULL, NULL, 0u, NULL, NULL) == ENOENT);
        assert(log_since(mark, "apps_std handle 0x10 method 20") && log_since(mark, "method 31 (ext 33)"));
        assert(log_since(mark, "reverse handle 0x22 method 3 not served"));
    }

    /* 7. Oversize/malformed reverse-RPC guard + multi-fragment TX test. */
    push_next2_request(0x108u, (uint32_t)rev_h, ADSP_FASTRPC_SCALARS(APPS_STD_OP_FOPEN, 3, 1), sbuf_in, 0u);
    assert(adsp_fastrpc_root.prev_rev_rc == EINVAL);
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);

    adsp_fastrpc_on_intent(11u, 103u, 1500u);
    uint8_t big_tx[1200];
    memset(big_tx, 0x5a, sizeof(big_tx));
    g_tx_rec_count = 0;
    assert(adsp_fastrpc_tx_send(big_tx, sizeof(big_tx)));
    assert(g_tx_rec_count == 3u);
    assert(g_tx_recs[0].cmd == GLINK_TX_DATA && g_tx_recs[0].chunk == 512u && g_tx_recs[0].left == 688u);
    assert(g_tx_recs[1].cmd == GLINK_TX_DATA_CONT && g_tx_recs[1].chunk == 512u && g_tx_recs[1].left == 176u);
    assert(g_tx_recs[2].cmd == GLINK_TX_DATA_CONT && g_tx_recs[2].chunk == 176u && g_tx_recs[2].left == 0u);

    adsp_fastrpc_reset();
    assert(g_smmu_regs[ADSP_SMMU_SMR(2) / 4u] == 0u && !adsp_fastrpc_smmu_ready && !adsp_fastrpc_root.buf_ready);

    /* 8. Exhausting GLINK_RX_INTENT_REQ retries transitions cleanly to FAILED. */
    chan_up(0u, 0u);
    g_cmd2_req_count = 0;
    for (uint32_t i = 0; i <= ADSP_FASTRPC_INTENT_REQ_RETRIES; i++) {
        g_now_us_val += ADSP_FASTRPC_INTENT_REQ_INTERVAL_US;
        adsp_fastrpc_service();
    }
    assert(g_cmd2_req_count == ADSP_FASTRPC_INTENT_REQ_RETRIES);
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_FAILED);
    adsp_fastrpc_reset();

    /* 9. lowdma heap/staging picker respects WiFi ceiling, modem ceiling, 4 MiB alignment, and bounds. */
    uint64_t heap_pa = 0, buf_pa = 0;
    assert(adsp_fastrpc_lowdma_pick(0xc772d000ULL, 128ULL, &heap_pa, &buf_pa));
    assert((heap_pa & 0x3fffffULL) == 0ULL);
    assert(heap_pa >= ((0xc772d000ULL + 0x06000000ULL + 0xfffffULL) & ~0xfffffULL));
    assert(buf_pa >= ((0xc772d000ULL + 0x06000000ULL + 0xfffffULL) & ~0xfffffULL));
    assert(heap_pa + ADSP_FASTRPC_HEAP_SIZE <= 0xcf72d000ULL - 0x0012c000ULL);
    assert(buf_pa + ADSP_FASTRPC_STAGING_SZ <= 0xcf72d000ULL - 0x0012c000ULL);
    assert(buf_pa + ADSP_FASTRPC_STAGING_SZ <= heap_pa || heap_pa + ADSP_FASTRPC_HEAP_SIZE <= buf_pa);
    assert(!adsp_fastrpc_lowdma_pick(0ULL, 128ULL, &heap_pa, &buf_pa));
    assert(!adsp_fastrpc_lowdma_pick(0xc772d000ULL, 95ULL, &heap_pa, &buf_pa));
    assert(!adsp_fastrpc_lowdma_pick(0xc772d000ULL, 1025ULL, &heap_pa, &buf_pa));
    assert(!adsp_fastrpc_lowdma_pick(0xf9000000ULL, 128ULL, &heap_pa, &buf_pa));

    /* 10. adsp_fastrpc_assign_heap tries dual-VMID {0x16,0x25} RWX(7), then RW(6), then single-VMID 0x25/0x16 RWX(7). */
    g_tz_call_count = 0;
    g_tz_succeed_on_idx = 0u;
    assert(adsp_fastrpc_assign_heap(0xcdc00000ULL));
    assert(g_tz_call_count == 1u && g_tz_calls[0].cnt == 2u &&
        g_tz_calls[0].v0 == 0x16u && g_tz_calls[0].v1 == 0x25u && g_tz_calls[0].perm == 7u);

    g_tz_call_count = 0;
    g_tz_succeed_on_idx = 3u;
    assert(adsp_fastrpc_assign_heap(0xcdc00000ULL));
    assert(g_tz_call_count == 4u);
    assert(g_tz_calls[0].cnt == 2u && g_tz_calls[0].v0 == 0x16u && g_tz_calls[0].v1 == 0x25u && g_tz_calls[0].perm == 7u);
    assert(g_tz_calls[1].cnt == 2u && g_tz_calls[1].v0 == 0x16u && g_tz_calls[1].v1 == 0x25u && g_tz_calls[1].perm == 6u);
    assert(g_tz_calls[2].cnt == 1u && g_tz_calls[2].v0 == 0x25u && g_tz_calls[2].perm == 7u);
    assert(g_tz_calls[3].cnt == 1u && g_tz_calls[3].v0 == 0x16u && g_tz_calls[3].perm == 7u);

    g_tz_call_count = 0;
    g_tz_succeed_on_idx = 0xffffffffu;
    assert(!adsp_fastrpc_assign_heap(0xcdc00000ULL));
    assert(g_tz_call_count == 4u);

    /* 11. Root-PD bringup edge cases: remotectl_open handle 0, register failure, deferred TX, timeout. */
    /* Case 11a: remotectl_open answers retval 0, handle 0 and a dlopen error in out[0][1] (the
     * mod_table_open miss seen on device) -> FAILED with code, text and stop reason logged. */
    fresh();
    g_tz_succeed_on_idx = 0u;
    g_tx_rec_count = 0;
    g_now_us_val = 1000ULL;
    chan_up(201u, 3u);
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_INIT_ROOT);
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);
    struct fastrpc_wire_rsp fb_rsp = { .ctx = adsp_fastrpc_root.inflight_ctx, .retval = 0 };
    feed_adsp_msg(&fb_rsp, sizeof(fb_rsp));
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_REMOTECTL_OPEN);
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);
    const char dlerr_text[] = "module not found";
    uint32_t open_fail_out[2] = { 0u, 0x80000406u };
    memcpy(g_invoke_mem + adsp_fastrpc_root.open_out_off, open_fail_out, sizeof(open_fail_out));
    memcpy(g_invoke_mem + adsp_fastrpc_root.open_err_off, dlerr_text, sizeof(dlerr_text));
    uint32_t tx_before_open_fail = g_tx_rec_count;
    fb_rsp = (struct fastrpc_wire_rsp){ .ctx = adsp_fastrpc_root.inflight_ctx, .retval = 0 };
    feed_adsp_msg(&fb_rsp, sizeof(fb_rsp));
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_FAILED);
    assert(adsp_fastrpc_root.mod_handle == 0u);
    assert(g_tx_rec_count == tx_before_open_fail);
    assert(strstr(LOG(1), "handle=0 dlerr=") != NULL);
    assert(strstr(LOG(1), "0x80000406") != NULL);
    assert(strstr(LOG(1), "module not found") != NULL);
    assert(strstr(LOG(0), "bringup stopped at remotectl_open") != NULL);

    /* Case 11a': a non-zero handle with a non-zero dlerr code is still a failed open. */
    fresh();
    g_tx_rec_count = 0;
    chan_up(207u, 2u);
    adsp_fastrpc_service();
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);
    fb_rsp = (struct fastrpc_wire_rsp){ .ctx = adsp_fastrpc_root.inflight_ctx, .retval = 0 };
    feed_adsp_msg(&fb_rsp, sizeof(fb_rsp));
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_REMOTECTL_OPEN);
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);
    open_fail_out[0] = 0x55u;
    memcpy(g_invoke_mem + adsp_fastrpc_root.open_out_off, open_fail_out, sizeof(open_fail_out));
    tx_before_open_fail = g_tx_rec_count;
    fb_rsp = (struct fastrpc_wire_rsp){ .ctx = adsp_fastrpc_root.inflight_ctx, .retval = 0 };
    feed_adsp_msg(&fb_rsp, sizeof(fb_rsp));
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_FAILED && adsp_fastrpc_root.mod_handle == 0u);
    assert(g_tx_rec_count == tx_before_open_fail);

    /* Case 11b: a single busy intent defers remotectl_open without a premature FASTRPC_STAGE_FAILED. */
    fresh();
    g_tx_rec_count = 0;
    g_cmd2_req_count = 0;
    chan_up(205u, 1u);
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_INIT_ROOT);
    /* Intentionally withhold TX_DONE(205u) while the attach reply arrives -> deferred remotectl_open. */
    uint32_t tx_before_busy = g_tx_rec_count;
    fb_rsp = (struct fastrpc_wire_rsp){ .ctx = adsp_fastrpc_root.inflight_ctx, .retval = 0 };
    feed_adsp_msg(&fb_rsp, sizeof(fb_rsp));
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.pending_tx == FASTRPC_TX_REMOTECTL_OPEN);
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_INIT_ROOT);
    assert(g_tx_rec_count == tx_before_busy);
    assert(g_cmd2_last_cmd == GLINK_RX_INTENT_REQ && g_cmd2_last_p2 == sizeof(struct fastrpc_wire_msg));
    /* Arrival of a 40-byte remote intent flushes the deferred remotectl_open with COMPUTE_SID (0x1004). */
    adsp_fastrpc_on_intent(11u, 206u, 40u);
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.pending_tx == FASTRPC_TX_NONE);
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_REMOTECTL_OPEN);
    assert(g_tx_rec_count == tx_before_busy + 1u);
    struct fastrpc_wire_msg wmsg;
    memcpy(&wmsg, g_tx_recs[g_tx_rec_count - 1u].payload, sizeof(wmsg));
    assert(wmsg.client_id == ADSP_FASTRPC_CLIENT_ID);
    assert((wmsg.ctx & 0xffu) == ADSP_FASTRPC_ROOT_PD);
    assert(wmsg.handle == ADSP_FASTRPC_REMOTECTL_HANDLE);
    assert((wmsg.addr >> 32) == ADSP_FASTRPC_COMPUTE_SID);
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);
    adsp_fastrpc_on_tx_done(205u, true);

    /* Case 11c: adsp_default_listener_register failure stops cleanly at FASTRPC_STAGE_FAILED. */
    mod_handle_out[0] = 0x1fu;
    memcpy(g_invoke_mem + adsp_fastrpc_root.open_out_off, mod_handle_out, sizeof(mod_handle_out));
    fb_rsp = (struct fastrpc_wire_rsp){ .ctx = adsp_fastrpc_root.inflight_ctx, .retval = 0 };
    feed_adsp_msg(&fb_rsp, sizeof(fb_rsp));
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_LISTENER_REGISTER);
    assert(adsp_fastrpc_root.mod_handle == 0x1fu);
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);
    uint32_t tx_before_reg_fail = g_tx_rec_count;
    fb_rsp = (struct fastrpc_wire_rsp){ .ctx = adsp_fastrpc_root.inflight_ctx, .retval = (int32_t)0x80000433u };
    feed_adsp_msg(&fb_rsp, sizeof(fb_rsp));
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_FAILED);
    assert(g_tx_rec_count == tx_before_reg_fail);

    /* Case 11c': a register call the DSP never answers ends in a logged FAILED, not a silent stall. */
    fresh();
    g_tx_rec_count = 0;
    g_now_us_val = 5000ULL;
    chan_up(210u, 2u);
    adsp_fastrpc_service();
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);
    fb_rsp = (struct fastrpc_wire_rsp){ .ctx = adsp_fastrpc_root.inflight_ctx, .retval = 0 };
    feed_adsp_msg(&fb_rsp, sizeof(fb_rsp));
    adsp_fastrpc_service();
    adsp_fastrpc_on_tx_done(g_tx_recs[g_tx_rec_count - 1u].iid, true);
    mod_handle_out[0] = 0x2bu;
    mod_handle_out[1] = 0u;
    memcpy(g_invoke_mem + adsp_fastrpc_root.open_out_off, mod_handle_out, sizeof(mod_handle_out));
    fb_rsp = (struct fastrpc_wire_rsp){ .ctx = adsp_fastrpc_root.inflight_ctx, .retval = 0 };
    feed_adsp_msg(&fb_rsp, sizeof(fb_rsp));
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_LISTENER_REGISTER);
    g_now_us_val += ADSP_FASTRPC_CTX_TIMEOUT_US - 1u;
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_LISTENER_REGISTER);
    g_now_us_val += 1u;
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_FAILED && adsp_fastrpc_root.inflight_ctx == 0);
    assert(strstr(LOG(0), "bringup stopped at listener_register: no response") != NULL);

    /* Case 11d: pending deferred TX times out cleanly after ADSP_FASTRPC_CTX_TIMEOUT_US when no intent frees. */
    fresh();
    g_now_us_val = 1000ULL;
    chan_up(220u, 1u);
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.stage == FASTRPC_STAGE_WAIT_INIT_ROOT);
    fb_rsp = (struct fastrpc_wire_rsp){ .ctx = adsp_fastrpc_root.inflight_ctx, .retval = 0 };
    feed_adsp_msg(&fb_rsp, sizeof(fb_rsp));
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.pending_tx == FASTRPC_TX_REMOTECTL_OPEN);
    g_now_us_val += ADSP_FASTRPC_CTX_TIMEOUT_US;
    adsp_fastrpc_service();
    assert(adsp_fastrpc_root.pending_tx == FASTRPC_TX_NONE && adsp_fastrpc_root.stage == FASTRPC_STAGE_FAILED);
    assert(adsp_fastrpc_rx_has_space());

    /* 12. Sensors session (sscrpcd role): waits for SNS_CLIENT and the data volume, attaches PD 2 as a
     * kernel message, retries a refused or unanswered attach, then serves apps_std on its own listener. */
    {
        struct adsp_fastrpc_sess *S = &adsp_fastrpc_sns, *R = &adsp_fastrpc_root;
        struct fastrpc_wire_rsp srsp;
        struct fastrpc_wire_msg m;
        const uint8_t *o[2] = { NULL, NULL };
        int32_t sfd = -1, sns_pid = 0;
        uint32_t mark = g_log_count;

        fresh();
        g_store_ready = false;
        g_now_us_val = 50000000ULL;
        chan_up(301u, 4u);
        g_tx_rec_count = 0;
        adsp_fastrpc_service();
        bring_to_next2(R, 0xd7u);
        g_now_us_val += 5u * ADSP_FASTRPC_SNS_POLL_US;
        adsp_fastrpc_service();
        assert(S->stage == FASTRPC_STAGE_IDLE && S->inflight_ctx == 0 && !S->buf_ready);

        adsp_fastrpc_note_sns_pd(true, 7u, 0x4001u);
        assert(log_since(mark, "sensors PD up (SNS_CLIENT at node 7 port 16385)"));
        adsp_fastrpc_service();
        adsp_fastrpc_service();
        assert(S->stage == FASTRPC_STAGE_IDLE && !S->buf_ready);
        assert(strstr(LOG(0), "sensors session waits for /private/var/annibale") != NULL);
        g_store_ready = true;
        adsp_fastrpc_service();
        assert(S->stage == FASTRPC_STAGE_IDLE);
        g_now_us_val += ADSP_FASTRPC_SNS_POLL_US;
        g_tx_rec_count = 0;
        adsp_fastrpc_service();
        assert(S->stage == FASTRPC_STAGE_WAIT_INIT_ROOT && S->buf_ready && g_tx_rec_count == 1u);
        memcpy(&m, g_tx_recs[0].payload, sizeof(m));
        assert(m.client_id == 0 && (m.ctx & 0xfu) == ADSP_FASTRPC_SENSORS_PD && m.handle == ADSP_FASTRPC_INIT_HANDLE);
        assert(m.sc == ADSP_FASTRPC_SCALARS(ADSP_FASTRPC_RMID_INIT_ATTACH, 1, 0));
        assert(m.addr == (ADSP_FASTRPC_SID_HI | g_fake_sns_pa) && m.ctx != R->inflight_ctx);
        const struct fastrpc_remote_buf *srpra = (const struct fastrpc_remote_buf *)g_sns_mem;
        memcpy(&sns_pid, g_sns_mem + (uint32_t)(srpra[0].pv - (ADSP_FASTRPC_SID_HI | g_fake_sns_pa)), 4u);
        assert(sns_pid == ADSP_FASTRPC_SNS_CLIENT_ID);
        adsp_fastrpc_on_tx_done(g_tx_recs[0].iid, true);

        /* Refused, then unanswered: both are retried after ADSP_FASTRPC_SNS_RETRY_US. */
        mark = g_log_count;
        srsp = (struct fastrpc_wire_rsp){ S->inflight_ctx, (int32_t)0x80000410u, 0 };
        feed_adsp_msg(&srsp, sizeof(srsp));
        adsp_fastrpc_service();
        assert(S->stage == FASTRPC_STAGE_IDLE && S->inflight_ctx == 0);
        assert(log_since(mark, "sensors INIT_ATTACH attempt 1/10: attach refused, retrying"));
        g_now_us_val += ADSP_FASTRPC_SNS_RETRY_US - 1u;
        adsp_fastrpc_service();
        assert(S->stage == FASTRPC_STAGE_IDLE);
        g_now_us_val += 1u;
        g_tx_rec_count = 0;
        adsp_fastrpc_service();
        assert(S->stage == FASTRPC_STAGE_WAIT_INIT_ROOT && S->init_attempts == 2u && g_tx_rec_count == 1u);
        adsp_fastrpc_on_tx_done(g_tx_recs[0].iid, true);
        g_now_us_val += ADSP_FASTRPC_CTX_TIMEOUT_US;
        adsp_fastrpc_service();
        assert(S->stage == FASTRPC_STAGE_IDLE && log_since(mark, "attempt 2/10: no response from DSP, retrying"));
        assert(R->stage == FASTRPC_STAGE_WAIT_LISTENER_NEXT2 && R->inflight_ctx != 0);
        g_now_us_val += ADSP_FASTRPC_SNS_RETRY_US;
        g_tx_rec_count = 0;
        adsp_fastrpc_service();
        assert(S->stage == FASTRPC_STAGE_WAIT_INIT_ROOT && S->init_attempts == 3u);
        bring_to_next2(S, 0x3au);

        /* Both listeners wait in the DSP; each reply goes back to the session that owns the ctx. */
        uint32_t root_prev = R->prev_rev_ctx;
        uint64_t root_ctx = R->inflight_ctx;
        assert(rv_fopen(S, "ADSP_LIBRARY_PATH", reg_cfg, "r", &sfd) == 0 && sfd >= ADSP_FASTRPC_FD_BASE);
        assert(rv_name(S, APPS_STD_OP_EXT, APPS_STD_EXT_STAT, SL(reg_cfg), 8u, reg_cfg, 96u, o) == 0);
        memcpy(&st_wire, o[0], sizeof(st_wire));
        assert(st_wire.size == sizeof(k_gls_cfg) - 1u && st_wire.mtime == 1230768000);
        assert(rv_fd(S, APPS_STD_OP_FCLOSE, sfd, 0u, 0u, NULL) == 0);
        assert(R->prev_rev_ctx == root_prev && R->inflight_ctx == root_ctx);
        assert(rv_name(R, APPS_STD_OP_GETENV, SL("DSP_LIBRARY_PATH"), 64u, 8u, "DSP_LIBRARY_PATH", 4u, o) == -1);
        assert(S->stage == FASTRPC_STAGE_WAIT_LISTENER_NEXT2 && S->prev_rev_ctx == g_rev_ctx - 1u);

        /* 12b. Ten refused attaches stop the sensors session; the root session keeps running. */
        fresh();
        mark = g_log_count;
        adsp_fastrpc_note_sns_pd(false, 7u, 0x4001u);
        assert(log_since(mark, "sensors PD gone"));
        chan_up(401u, 4u);
        g_tx_rec_count = 0;
        adsp_fastrpc_service();
        bring_to_next2(R, 0xd8u);
        adsp_fastrpc_note_sns_pd(true, 7u, 0x4001u);
        for (uint32_t attempt = 1; attempt <= ADSP_FASTRPC_SNS_ATTACH_TRIES; attempt++) {
            g_now_us_val += ADSP_FASTRPC_SNS_RETRY_US;
            g_tx_rec_count = 0;
            adsp_fastrpc_service();
            assert(S->stage == FASTRPC_STAGE_WAIT_INIT_ROOT && S->init_attempts == attempt && g_tx_rec_count == 1u);
            adsp_fastrpc_on_tx_done(g_tx_recs[0].iid, true);
            srsp = (struct fastrpc_wire_rsp){ S->inflight_ctx, (int32_t)0x80000410u, 0 };
            feed_adsp_msg(&srsp, sizeof(srsp));
            adsp_fastrpc_service();
        }
        assert(S->stage == FASTRPC_STAGE_FAILED);
        assert(log_since(mark, "sensors bringup stopped at INIT_ATTACH: attach refused"));
        g_now_us_val += 10u * ADSP_FASTRPC_SNS_RETRY_US;
        g_tx_rec_count = 0;
        adsp_fastrpc_service();
        assert(g_tx_rec_count == 0u && R->stage == FASTRPC_STAGE_WAIT_LISTENER_NEXT2);
        adsp_fastrpc_reset();
    }

    /* 13. Allocation failures: no free of address 0, the failing session stops with a reason, root goes on. */
    {
        struct adsp_fastrpc_sess *S = &adsp_fastrpc_sns, *R = &adsp_fastrpc_root;
        const uint8_t *o[2] = { NULL, NULL };
        uint32_t mark = g_log_count;
        uint64_t hp = 0, bp = 0;

        assert(adsp_fastrpc_lowdma_pick(g_lowdma[0], g_lowdma[1], &hp, &bp) && hp == g_fake_heap_pa && bp == g_fake_buf_pa);
        assert(g_fake_sns_pa == bp + ADSP_FASTRPC_INVOKE_BUF_SZ && g_contig_calls == 0u);
        for (uint32_t c = 0; c < 2u; c++) {
            /* c 0: the sensors slot does not map; c 1: no lowdma window once the root session runs. */
            fresh();
            adsp_fastrpc_note_sns_pd(false, 0u, 0u);
            chan_up(501u + 4u * c, 4u);
            g_tx_rec_count = 0;
            adsp_fastrpc_service();
            bring_to_next2(R, 0xd9u);
            g_map_fail_pa = c == 0 ? g_fake_sns_pa : 1u;
            g_lowdma[0] = c == 0 ? g_lowdma[0] : 0u;
            adsp_fastrpc_note_sns_pd(true, 7u, 0x4001u);
            g_tx_rec_count = 0;
            g_now_us_val += ADSP_FASTRPC_SNS_RETRY_US;
            adsp_fastrpc_service();
            g_now_us_val += 10u * ADSP_FASTRPC_SNS_RETRY_US;
            adsp_fastrpc_service();
            assert(S->stage == FASTRPC_STAGE_FAILED && !S->buf_ready && g_tx_rec_count == 0u && g_contig_calls == 0u);
            assert(rv_name(R, APPS_STD_OP_GETENV, SL("X"), 64u, 8u, "X", 4u, o) == -1);
        }
        assert(log_since(mark, "sensors invoke buffer at pa 0xcdbf0000 could not be mapped"));
        assert(log_since(mark, "sensors invoke buffer needs the loader's lowdma window"));
        assert(log_since(mark, "sensors bringup stopped at idle: no invoke buffer"));

        /* Root without lowdma: both contiguous attempts for the heap fail, then the buffer one; none frees. */
        adsp_fastrpc_heap_ready = false;
        for (uint32_t c = 0; c < 2u; c++) {
            fresh();
            adsp_fastrpc_note_sns_pd(false, 0u, 0u);
            chan_up(520u + c, 1u);
            adsp_fastrpc_service();
            assert(R->stage == FASTRPC_STAGE_FAILED && !R->buf_ready && g_contig_calls == (c == 0 ? 2u : 3u));
            adsp_fastrpc_heap_ready = true;
        }
        assert(log_since(mark, "12582912 B contiguous below 4 GiB not available (kr=3)"));
        assert(log_since(mark, "adsp_mem_heap 12 MiB <4G allocation failed"));
        assert(log_since(mark, "invoke buffer 65536 B allocation failed"));
        g_lowdma[0] = 0xc772c000ULL;
        g_map_fail_pa = 1u;
        adsp_fastrpc_reset();
    }

    /* 14. The receive path only queues and wakes the service thread, with no VFS call; the service
     * pass then answers both sessions' queued requests in arrival order. */
    {
        struct adsp_fastrpc_sess *S = &adsp_fastrpc_sns, *R = &adsp_fastrpc_root, *order[2] = { S, R };
        const char *names[2] = { reg_cfg, sfile };
        uint8_t sb[2][512];
        fresh();
        adsp_fastrpc_note_sns_pd(false, 0u, 0u);
        chan_up(601u, 4u);
        g_tx_rec_count = 0;
        adsp_fastrpc_service();
        bring_to_next2(R, 0xdau);
        adsp_fastrpc_note_sns_pd(true, 7u, 0x4001u);
        g_now_us_val += ADSP_FASTRPC_SNS_RETRY_US;
        g_tx_rec_count = 0;
        adsp_fastrpc_service();
        bring_to_next2(S, 0x3bu);
        uint32_t vfs0 = g_vfs_calls, kicks0 = adsp_fastrpc_test_kicks;
        for (uint32_t i = 0; i < 2u; i++) {
            uint32_t prim[2] = { SL(names[i]), 2u }, lens[3] = { 8u, prim[0], 2u }, outl[1] = { 4u };
            const void *in[3] = { prim, names[i], "r" };
            uint32_t slen = sbuf_pack_in(sb[i], 3u, in, lens, 1u, outl);
            stage_next2(order[i], 0x2000u + i, ADSP_FASTRPC_REV_APPS_STD, ADSP_FASTRPC_SCALARS(APPS_STD_OP_FOPEN, 3, 1),
                sb[i], slen);
        }
        assert(g_vfs_calls == vfs0 && adsp_fastrpc_test_kicks == kicks0 + 2u);
        assert(S->prev_rev_ctx != 0x2000u && R->prev_rev_ctx != 0x2001u);
        g_vfs_trace_n = 0;
        g_tx_rec_count = 0;
        adsp_fastrpc_service();
        assert(g_vfs_trace_n == 2u && strstr(g_vfs_trace[0], VOL "/persist/") != NULL &&
            strstr(g_vfs_trace[1], VOL "/vendor/") != NULL);
        assert(S->prev_rev_ctx == 0x2000u && S->prev_rev_rc == 0 && R->prev_rev_ctx == 0x2001u && R->prev_rev_rc == 0);
        assert(g_tx_rec_count == 2u);
        for (uint32_t i = 0; i < 2u; i++) {
            struct fastrpc_wire_msg m;
            memcpy(&m, g_tx_recs[i].payload, sizeof(m));
            assert((m.ctx & 0xfu) == order[i]->pd && m.sc == ADSP_FASTRPC_SCALARS(ADSP_FASTRPC_LISTENER_NEXT2, 2, 2));
            adsp_fastrpc_on_tx_done(g_tx_recs[i].iid, true);
        }
        adsp_fastrpc_reset();
    }

    puts("PASS: annibale_adsp_fastrpc (SMMU, GLINK, root and sensors sessions, listeners, apps_std)");
    return 0;
}
"""


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="adsp-fastrpc-probe-") as d:
        src = Path(d) / "test.c"
        exe = Path(d) / "test"
        src.write_text(HARNESS)
        subprocess.run([
            "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-I", str(ANNIBALE_DIR), "-I", str(Path(__file__).resolve().parent),
            str(src), "-o", str(exe),
        ], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
