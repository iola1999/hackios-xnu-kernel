#!/usr/bin/env python3
"""Host test of the baseband bridge cores: QMUX <-> QRTR (annibale_bb_qmux.h) and the board side (annibale_bb_board.h).

Also checks where the device tree's /baseband node is made: launchd picks CommCenter's job by that node when it loads the job,
so the node has to exist before process 1, which holds while annibale_bb_start() runs on bsd_init's own thread.
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / "xnu/files/bsd/dev/annibale"
IOKIT = ROOT / "xnu/files/iokit/Kernel"

HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "annibale_bb_qmux.h"
#include "annibale_bb_board.h"
#include "annibale_bb_sahara.h"

/* The modem's services in this test: WDS 1 at 0:40, NAS 3 at 0:41, UIM 0x0b at 0:42. */
static int servers_gone;
static int find_server(void *ctx, uint32_t service, uint32_t *node, uint32_t *port) {
    assert(ctx == (void *)0x1234);
    if (servers_gone) return 0;
    switch (service) {
    case 0x01: *node = 0; *port = 40; return 1;
    case 0x03: *node = 0; *port = 41; return 1;
    case 0x0b: *node = 0; *port = 42; return 1;
    default: return 0;
    }
}

static uint8_t out[4096];

static uint32_t ctl_request(uint8_t *f, uint32_t txn, uint32_t id, const uint8_t *tlvs, uint32_t tlen) {
    uint32_t n = BBQ_HDR + BBQ_CTL_HDR + tlen;
    f[0] = 1; bbq_wr16(f + 1, n - 1); f[3] = 0; f[4] = 0; f[5] = 0;
    f[6] = 0; f[7] = (uint8_t)txn; bbq_wr16(f + 8, id); bbq_wr16(f + 10, tlen);
    memcpy(f + 12, tlvs, tlen);
    return n;
}
static uint32_t get_client(uint8_t *f, uint32_t txn, uint8_t service) {
    uint8_t t[4] = { 0x01, 1, 0, service };
    return ctl_request(f, txn, BBQ_CTL_GET_CLIENT_ID, t, 4);
}
static uint32_t qmi_request(uint8_t *f, uint8_t service, uint8_t cid, uint32_t txn, uint32_t msg, const uint8_t *tlvs, uint32_t tlen) {
    uint32_t n = BBQ_HDR + BBQ_SDU_HDR + tlen;
    f[0] = 1; bbq_wr16(f + 1, n - 1); f[3] = 0; f[4] = service; f[5] = cid;
    f[6] = 0; bbq_wr16(f + 7, txn); bbq_wr16(f + 9, msg); bbq_wr16(f + 11, tlen);
    memcpy(f + 13, tlvs, tlen);
    return n;
}
/* the result TLV of a CTL response in out[] */
static uint32_t ctl_error(void) { assert(out[12] == 0x02 && bbq_rd16(out + 13) == 4); return bbq_rd16(out + 17); }

static void test_qmux(void) {
    struct bbq_bridge b;
    uint8_t f[512];
    struct bbq_result r;
    uint32_t n, vlen;

    bbq_init(&b, find_server, (void *)0x1234);

    /* GetClientId for NAS on qmux1: cid 1, TLV 0x01 {3, 1}, the client tied to 0:41 */
    n = get_client(f, 7, 0x03);
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.channel == 0 && r.slot >= 0 && r.cid == 1 && r.message == BBQ_CTL_GET_CLIENT_ID);
    assert(out[0] == 1 && bbq_rd16(out + 1) + 1 == r.len && out[3] == 0x80 && out[4] == 0 && out[5] == 0);
    assert(out[6] == BBQ_CTL_RESPONSE && out[7] == 7 && bbq_rd16(out + 8) == BBQ_CTL_GET_CLIENT_ID);
    assert(ctl_error() == 0);
    { const uint8_t *v = bbq_tlv(out + 12, bbq_rd16(out + 10), 0x01, &vlen); assert(v && vlen == 2 && v[0] == 3 && v[1] == 1); }
    int nas = r.slot;

    /* a second NAS client on the other channel gets its own id space: cid 1 again; on the same channel cid 2 */
    n = get_client(f, 8, 0x03);
    r = bbq_host(&b, 1, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.cid == 1 && r.slot != nas);
    int nas_q2 = r.slot;
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.cid == 2);
    int nas2 = r.slot;

    /* a service the modem does not have: INVALID_SERVICE_TYPE; a private one (BSP 0xe2) gets a client without a server */
    n = get_client(f, 9, 0x2f);
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.slot < 0 && ctl_error() == BBQ_ERR_INVALID_SERVICE_TYPE);
    n = get_client(f, 10, 0xe2);
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.slot >= 0 && ctl_error() == 0);
    int bsp = r.slot;
    uint8_t bsp_cid = r.cid;
    /* GetClientId without its TLV */
    n = ctl_request(f, 11, BBQ_CTL_GET_CLIENT_ID, 0, 0);
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && ctl_error() == BBQ_ERR_MISSING_ARGUMENT);

    /* a NAS request goes to 0:41 as the frame minus six bytes */
    { uint8_t t[4] = { 0x10, 1, 0, 0x55 };
      n = qmi_request(f, 0x03, 1, 0x1234, 0x0024, t, 4); }
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_FORWARD && r.slot == nas && r.node == 0 && r.port == 41 && r.len == n - 6 && r.message == 0x24);
    /* the same request with a bad length, from the modem's direction, or for an unknown cid: dropped */
    uint32_t dropped = b.dropped;
    f[1]++; r = bbq_host(&b, 0, f, n, out, sizeof out); assert(r.action == BBQ_DROP); f[1]--;
    f[3] = 0x80; r = bbq_host(&b, 0, f, n, out, sizeof out); assert(r.action == BBQ_DROP); f[3] = 0;
    f[5] = 9; r = bbq_host(&b, 0, f, n, out, sizeof out); assert(r.action == BBQ_DROP); f[5] = 1;
    f[6] = 2; r = bbq_host(&b, 0, f, n, out, sizeof out); assert(r.action == BBQ_DROP); f[6] = 0;
    r = bbq_host(&b, 2, f, n, out, sizeof out); assert(r.action == BBQ_DROP);
    assert(b.dropped == dropped + 5);

    /* the answer from 0:41 comes back to qmux1 with the header in front; from anywhere else it is dropped */
    { uint8_t sdu[14] = { 2, 0x34, 0x12, 0x24, 0x00, 7, 0, 0x02, 4, 0, 0, 0, 0, 0 };
      r = bbq_modem(&b, (unsigned)nas, 0, 41, sdu, 14, out, sizeof out);
      assert(r.action == BBQ_REPLY && r.channel == 0 && r.len == 20 && out[0] == 1 && bbq_rd16(out + 1) == 19);
      assert(out[3] == 0x80 && out[4] == 3 && out[5] == 1 && memcmp(out + 6, sdu, 14) == 0);
      r = bbq_modem(&b, (unsigned)nas, 0, 40, sdu, 14, out, sizeof out); assert(r.action == BBQ_DROP);
      r = bbq_modem(&b, (unsigned)nas, 1, 41, sdu, 14, out, sizeof out); assert(r.action == BBQ_DROP);
      r = bbq_modem(&b, (unsigned)bsp, 0, 41, sdu, 14, out, sizeof out); assert(r.action == BBQ_DROP);
      sdu[5] = 8; r = bbq_modem(&b, (unsigned)nas, 0, 41, sdu, 14, out, sizeof out); assert(r.action == BBQ_DROP); sdu[5] = 7;
      sdu[0] = 0; r = bbq_modem(&b, (unsigned)nas, 0, 41, sdu, 14, out, sizeof out); assert(r.action == BBQ_DROP); sdu[0] = 4;
      r = bbq_modem(&b, (unsigned)nas_q2, 0, 41, sdu, 14, out, sizeof out);   /* an indication to the qmux2 client */
      assert(r.action == BBQ_REPLY && r.channel == 1 && out[5] == 1); }

    /* a private request comes back as BBQ_PRIVATE; its "not supported" answer keeps message id and transaction */
    { n = qmi_request(f, 0xe2, bsp_cid, 0x0102, 0xb001, 0, 0);
      r = bbq_host(&b, 0, f, n, out, sizeof out);
      assert(r.action == BBQ_PRIVATE && r.slot == bsp && r.message == 0xb001 && r.len == 7);
      uint32_t m = bbq_private_message(BBQ_RESPONSE, bbq_rd16(f + 7), r.message, r.service, r.cid, BBQ_ERR_NOT_SUPPORTED, 0, 0, out, sizeof out);
      assert(m == 20 && out[4] == 0xe2 && out[5] == bsp_cid && out[6] == BBQ_RESPONSE && bbq_rd16(out + 7) == 0x0102);
      assert(bbq_rd16(out + 9) == 0xb001 && bbq_rd16(out + 11) == 7 && out[13] == 2 && bbq_rd16(out + 16) == 1 && bbq_rd16(out + 18) == BBQ_ERR_NOT_SUPPORTED); }

    /* ReleaseClientId: the NAS client waits for its port to close, takes no more traffic, and its id is not reused until freed */
    { uint8_t t[5] = { 0x01, 2, 0, 0x03, 1 };
      n = ctl_request(f, 12, BBQ_CTL_RELEASE_CLIENT_ID, t, 5); }
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.slot == nas && ctl_error() == 0 && b.client[nas].state == BBQ_CLOSING);
    r = bbq_host(&b, 0, f, n, out, sizeof out);                     /* released twice */
    assert(r.action == BBQ_REPLY && ctl_error() == BBQ_ERR_INVALID_CLIENT_ID);
    assert(bbq_next_closing(&b) == nas);
    { uint8_t t[4] = { 0x10, 1, 0, 0x55 }; uint32_t m = qmi_request(f, 0x03, 1, 1, 0x24, t, 4);
      r = bbq_host(&b, 0, f, m, out, sizeof out); assert(r.action == BBQ_DROP); }
    n = get_client(f, 13, 0x03);
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.cid == 3);                    /* round robin after 2 */
    int nas3 = r.slot;
    bbq_slot_free(&b, (unsigned)nas);
    assert(bbq_next_closing(&b) < 0);

    /* Sync on qmux1 releases qmux1's clients only; the private one is gone at once */
    n = ctl_request(f, 14, BBQ_CTL_SYNC, 0, 0);
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && ctl_error() == 0);
    assert(b.client[nas2].state == BBQ_CLOSING && b.client[nas3].state == BBQ_CLOSING && b.client[bsp].state == BBQ_FREE);
    assert(b.client[nas_q2].state == BBQ_OPEN);
    for (int s; (s = bbq_next_closing(&b)) >= 0;) bbq_slot_free(&b, (unsigned)s);

    /* SetDataFormat echoes the link-layer TLV; the power-save requests are accepted and counted */
    { uint8_t t[9] = { 0x01, 1, 0, 0, 0x10, 2, 0, 0x01, 0x00 };
      n = ctl_request(f, 15, BBQ_CTL_SET_DATA_FORMAT, t, 9); }
    r = bbq_host(&b, 1, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && ctl_error() == 0);
    { const uint8_t *v = bbq_tlv(out + 12, bbq_rd16(out + 10), 0x10, &vlen); assert(v && vlen == 2 && v[0] == 1 && v[1] == 0); }
    { uint8_t t[7] = { 0x01, 4, 0, 1, 0, 0, 0 };
      n = ctl_request(f, 16, 0x0029, t, 7); }
    uint32_t accepted = b.ctl_accepted;
    r = bbq_host(&b, 1, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && ctl_error() == 0 && b.ctl_accepted == accepted + 1 && b.last_ctl == 0x29);

    /* the UIM server goes: its client on qmux2 is revoked by indication, others stay */
    n = get_client(f, 17, 0x0b);
    r = bbq_host(&b, 1, f, n, out, sizeof out);
    int uim = r.slot;
    uint8_t uim_cid = r.cid;
    r = bbq_revoke_next(&b, 0x0b, 0, 42, out, sizeof out);
    assert(r.action == BBQ_REPLY && r.slot == uim && r.channel == 1 && out[6] == BBQ_CTL_INDICATION);
    assert(bbq_rd16(out + 8) == BBQ_CTL_REVOKE_CLIENT_ID);
    { const uint8_t *v = bbq_tlv(out + 12, bbq_rd16(out + 10), 0x01, &vlen); assert(v && vlen == 2 && v[0] == 0x0b && v[1] == uim_cid); }
    r = bbq_revoke_next(&b, 0x0b, 0, 42, out, sizeof out);
    assert(r.action == BBQ_DROP && b.client[uim].state == BBQ_CLOSING && b.client[nas_q2].state == BBQ_OPEN);

    /* the MPSS restarts: every client is released and the host gets CTL Sync */
    n = bbq_restart(&b, out, sizeof out);
    assert(n == 12 && out[6] == BBQ_CTL_INDICATION && bbq_rd16(out + 8) == BBQ_CTL_SYNC && bbq_rd16(out + 10) == 0);
    assert(b.client[nas_q2].state == BBQ_CLOSING);
    for (int s; (s = bbq_next_closing(&b)) >= 0;) bbq_slot_free(&b, (unsigned)s);

    /* 64 clients at most; the 65th is told CLIENT_IDS_EXHAUSTED; with no modem every modem service is absent */
    for (unsigned i = 0; i < BBQ_MAX_CLIENTS; i++) {
        n = get_client(f, i, 0x01);
        r = bbq_host(&b, i & 1, f, n, out, sizeof out);
        assert(r.action == BBQ_REPLY && ctl_error() == 0);
    }
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && ctl_error() == BBQ_ERR_CLIENT_IDS_EXHAUSTED);
    bbq_init(&b, find_server, (void *)0x1234);
    servers_gone = 1;
    n = get_client(f, 1, 0x01);
    r = bbq_host(&b, 0, f, n, out, sizeof out);
    assert(r.action == BBQ_REPLY && ctl_error() == BBQ_ERR_INVALID_SERVICE_TYPE);
    servers_gone = 0;

    /* an answer that does not fit the caller's buffer is dropped, not truncated */
    n = get_client(f, 2, 0x01);
    r = bbq_host(&b, 0, f, n, out, 20);
    assert(r.action == BBQ_DROP && r.slot < 0 && b.client[0].state == BBQ_FREE);
}

static void test_board(void) {
    uint8_t reg[0x60];
    struct bbb_control c;
    uint64_t in[2], o[4];
    uint32_t no;

    assert(BBB_CHANNEL_COUNT == 18);
    assert(bbb_channel_index("qmux1") == BBB_QMUX1 && bbb_channel_index("qmux2") == BBB_QMUX2);
    assert(bbb_channel_index("sahara") == BBB_SAHARA && bbb_channel_index("pbl") == BBB_PBL);
    assert(bbb_channels[bbb_channel_index("boot_logger")].id == 20 && bbb_channel_index("qmux") < 0);

    /* BBUEUR25Loader: 0x60 bytes of PK hash, the first 0x30 compared with zeros -> unfused */
    memset(reg, 0xaa, sizeof reg);
    bbb_read_register(BBB_BHI_OEM_PK_HASH, reg, 0x60);
    for (unsigned i = 0; i < 0x60; i++) assert(reg[i] == 0);
    bbb_read_register(BBB_BHI_MSM_HW_ID, reg, 0x18);
    assert(reg[4] == 0xe1 && reg[5] == 0x30 && reg[6] == 0x1f && reg[7] == 0 && reg[0] == 0 && reg[8] == 0);
    bbb_read_register(BBB_BHI_SERIAL, reg, 4);
    assert(reg[0] == 0x30 && reg[3] == 0x4b);
    bbb_read_register(BBB_BHI_NUM_SEG, reg, 4);
    assert(reg[0] == 0 && reg[3] == 0);

    bbb_control_init(&c);
    no = 1; assert(bbb_control_call(&c, BBB_SEL_GET_PMU_EXTON, 0, 0, o, &no) == BBB_OK && no == 1 && o[0] == 1);
    in[0] = 0; no = 0; assert(bbb_control_call(&c, BBB_SEL_POWER, in, 1, o, &no) == BBB_OK);
    no = 1; assert(bbb_control_call(&c, BBB_SEL_GET_PMU_EXTON, 0, 0, o, &no) == BBB_OK && o[0] == 0);
    no = 0; assert(bbb_control_call(&c, BBB_SEL_POWERCYCLE, 0, 0, o, &no) == BBB_OK && c.powered == 1 && c.resets == 1);
    no = 1; assert(bbb_control_call(&c, BBB_SEL_GET_RESET, 0, 0, o, &no) == BBB_OK && no == 1 && o[0] == 0);
    in[0] = 7; no = 0; assert(bbb_control_call(&c, BBB_SEL_SET_MANAGER_STATE, in, 1, o, &no) == BBB_OK);
    no = 1; assert(bbb_control_call(&c, BBB_SEL_GET_MANAGER_STATE, 0, 0, o, &no) == BBB_OK && o[0] == 7);
    in[0] = 3; no = 0; assert(bbb_control_call(&c, BBB_SEL_SET_BASEBAND_STATE, in, 1, o, &no) == BBB_OK);
    no = 1; assert(bbb_control_call(&c, BBB_SEL_GET_BASEBAND_STATE, 0, 0, o, &no) == BBB_OK && o[0] == 3);
    in[0] = 5; in[1] = 9; no = 0; assert(bbb_control_call(&c, BBB_SEL_SET_PROPERTY, in, 2, o, &no) == BBB_OK);
    no = 1; assert(bbb_control_call(&c, BBB_SEL_GET_PROPERTY, in, 1, o, &no) == BBB_OK && o[0] == 9);
    in[0] = 6; no = 1; assert(bbb_control_call(&c, BBB_SEL_GET_PROPERTY, in, 1, o, &no) == BBB_OK && o[0] == 0);
    in[0] = 2; no = 0; assert(bbb_control_call(&c, BBB_SEL_SET_BUDGET_POLICY, in, 1, o, &no) == BBB_OK);
    no = 1; assert(bbb_control_call(&c, BBB_SEL_GET_BUDGET_POLICY, 0, 0, o, &no) == BBB_OK && o[0] == 2);
    no = 0; assert(bbb_control_call(&c, BBB_SEL_GET_MANAGER_STATE, 0, 0, o, &no) == BBB_BAD_ARGUMENT);
    no = 0; assert(bbb_control_call(&c, BBB_SEL_RESET, 0, 0, o, &no) == BBB_BAD_ARGUMENT);
    no = 0; assert(bbb_control_call(&c, BBB_SEL_RESET_SPMI, in, 1, o, &no) == BBB_UNSUPPORTED && c.last_unsupported == BBB_SEL_RESET_SPMI);
    no = 0; assert(bbb_control_call(&c, BBB_SEL_DEBUG_COMMAND, 0, 0, o, &no) == BBB_UNSUPPORTED && c.unsupported == 2);
    /* self-identify (15): no scalars either way, accepted */
    no = 0; assert(bbb_control_call(&c, BBB_SEL_SELF_IDENTIFY, 0, 0, o, &no) == BBB_OK && no == 0 && c.unsupported == 2);
    /* the report names each unsupported selector below 64 once */
    no = 0; assert(bbb_control_call(&c, BBB_SEL_DEBUG_COMMAND, 0, 0, o, &no) == BBB_UNSUPPORTED && c.unsupported == 3);
    no = 0; assert(bbb_control_call(&c, 70, 0, 0, o, &no) == BBB_UNSUPPORTED && c.last_unsupported == 70);
    assert(c.unsupported_seen == ((1ull << BBB_SEL_RESET_SPMI) | (1ull << BBB_SEL_DEBUG_COMMAND)));
}

/* /baseband as in DeviceTree.v57ap of 23G90: the strings with their zero, class 3 and imeisv 10 as little-endian words */
static void test_device_tree_node(void) {
    static const struct { const char *name; const char *bytes; uint32_t length; } want[] = {
        { "name", "baseband", 9 }, { "device_type", "baseband", 9 }, { "compatible", "baseband,n41", 13 },
        { "class", "\x03\x00\x00\x00", 4 }, { "imeisv", "\x0a\x00\x00\x00", 4 },
    };
    assert(strcmp(BBB_DT_NODE, "baseband") == 0);
    assert(BBB_DT_PROPERTY_COUNT == sizeof want / sizeof want[0]);
    for (unsigned i = 0; i < BBB_DT_PROPERTY_COUNT; i++) {
        const struct bbb_dt_property *p = &bbb_dt_baseband[i];
        assert(strcmp(p->name, want[i].name) == 0 && p->length == want[i].length);
        assert(memcmp(p->value, want[i].bytes, p->length) == 0);
    }
}

/* the host (BBUpdater) side of the Sahara exchange, scripted per docs/analysis/2026-11-30-ro-baseband-sahara.md */
static uint32_t sah_hello_resp(uint8_t *f) {
    bbs_wr32(f + 0, BBS_CMD_HELLO_RESP); bbs_wr32(f + 4, 48u);
    bbs_wr32(f + 8, 2u); bbs_wr32(f + 12, 1u); bbs_wr32(f + 16, 0u); bbs_wr32(f + 20, BBS_MODE_PENDING);
    memset(f + 24, 0, 24); return 48u;
}
static uint32_t sah_done(uint8_t *f) { bbs_wr32(f + 0, BBS_CMD_DONE); bbs_wr32(f + 4, 8u); return 8u; }

static void test_sahara(void) {
    struct bbs_dev d;
    struct bbs_result r;
    uint8_t host[8192];
    uint32_t n, sent, part;

    /* the minimal path: Hello -> HelloResponse -> ReadData(id21) -> segmented payload -> End -> Done -> DoneResponse(Complete) */
    bbs_init(&d);
    assert(d.state == BBS_IDLE && d.image_id == BBS_IMAGE_ID);
    n = bbs_hello(out, sizeof out);
    assert(n == 48 && bbs_rd32(out) == BBS_CMD_HELLO && bbs_rd32(out + 4) == 48);
    assert(bbs_rd32(out + 8) == 2 && bbs_rd32(out + 12) == 1 && bbs_rd32(out + 16) == 0 && bbs_rd32(out + 20) == BBS_MODE_PENDING);
    for (unsigned i = 24; i < 48; i++) assert(out[i] == 0);
    d.state = BBS_WAIT_HELLO_RESP;   /* the bridge marks Hello queued */

    n = sah_hello_resp(host);
    r = bbs_host_write(&d, host, n, out, sizeof out);
    assert(r.action == BBS_SEND && r.len == 20);
    assert(bbs_rd32(out) == BBS_CMD_READ_DATA && bbs_rd32(out + 4) == 20);
    assert(bbs_rd32(out + 8) == BBS_IMAGE_ID && bbs_rd32(out + 12) == 0 && bbs_rd32(out + 16) == BBS_CHUNK);
    assert(d.state == BBS_WAIT_PAYLOAD);

    /* payload arrives in several writes; nothing goes back until the chunk is whole */
    sent = 0;
    while (sent < BBS_CHUNK) {
        part = BBS_CHUNK - sent; if (part > 1000) part = 1000;
        memset(host, 0xA5, part);
        r = bbs_host_write(&d, host, part, out, sizeof out);
        sent += part;
        if (sent < BBS_CHUNK) assert(r.action == BBS_DROP);
    }
    assert(r.action == BBS_SEND && r.len == 16);
    assert(bbs_rd32(out) == BBS_CMD_END_IMAGE && bbs_rd32(out + 4) == 16 && bbs_rd32(out + 8) == BBS_IMAGE_ID && bbs_rd32(out + 12) == 0);
    assert(d.state == BBS_WAIT_DONE && d.bytes_taken == BBS_CHUNK);

    n = sah_done(host);
    r = bbs_host_write(&d, host, n, out, sizeof out);
    assert(r.action == BBS_SEND && r.len == 12);
    assert(bbs_rd32(out) == BBS_CMD_DONE_RESP && bbs_rd32(out + 4) == 12 && bbs_rd32(out + 8) == BBS_MODE_COMPLETE);
    assert(d.state == BBS_COMPLETE);

    /* a single-write payload also ends the image */
    bbs_init(&d); d.state = BBS_WAIT_HELLO_RESP;
    n = sah_hello_resp(host); r = bbs_host_write(&d, host, n, out, sizeof out); assert(r.action == BBS_SEND);
    memset(host, 0x5A, BBS_CHUNK);
    r = bbs_host_write(&d, host, BBS_CHUNK, out, sizeof out);
    assert(r.action == BBS_SEND && bbs_rd32(out) == BBS_CMD_END_IMAGE && d.bytes_taken == BBS_CHUNK);

    /* Maverick (type 165) and Command Mode (Command Ready, type 11) fail closed */
    bbs_init(&d); d.state = BBS_WAIT_HELLO_RESP;
    bbs_wr32(host, 165u); bbs_wr32(host + 4, 240u); memset(host + 8, 0, 232);
    r = bbs_host_write(&d, host, 240u, out, sizeof out);
    assert(r.action == BBS_DROP && d.state == BBS_FAILED);
    bbs_init(&d); d.state = BBS_WAIT_HELLO_RESP;
    bbs_wr32(host, 11u); bbs_wr32(host + 4, 8u);
    r = bbs_host_write(&d, host, 8u, out, sizeof out);
    assert(r.action == BBS_DROP && d.state == BBS_FAILED);

    /* short frames and bad declared lengths fail closed */
    bbs_init(&d); d.state = BBS_WAIT_HELLO_RESP;
    r = bbs_host_write(&d, host, 4u, out, sizeof out);
    assert(r.action == BBS_DROP && d.state == BBS_FAILED);
    bbs_init(&d); d.state = BBS_WAIT_HELLO_RESP;
    bbs_wr32(host, BBS_CMD_HELLO_RESP); bbs_wr32(host + 4, 4u);
    r = bbs_host_write(&d, host, 8u, out, sizeof out);
    assert(r.action == BBS_DROP && d.state == BBS_FAILED);
    bbs_init(&d); d.state = BBS_WAIT_HELLO_RESP;
    bbs_wr32(host, BBS_CMD_HELLO_RESP); bbs_wr32(host + 4, 64u);
    r = bbs_host_write(&d, host, 48u, out, sizeof out);
    assert(r.action == BBS_DROP && d.state == BBS_FAILED);

    /* state misordering: Done before End, HelloResponse while waiting for Done */
    bbs_init(&d); d.state = BBS_WAIT_HELLO_RESP;
    n = sah_done(host); r = bbs_host_write(&d, host, n, out, sizeof out);
    assert(r.action == BBS_DROP && d.state == BBS_FAILED);
    bbs_init(&d); d.state = BBS_WAIT_DONE;
    n = sah_hello_resp(host); r = bbs_host_write(&d, host, n, out, sizeof out);
    assert(r.action == BBS_DROP && d.state == BBS_FAILED);

    /* the builders drop rather than truncate when the output room is too small */
    assert(bbs_hello(out, 8) == 0);
    assert(bbs_read_data(out, 8, BBS_IMAGE_ID, 0, BBS_CHUNK) == 0);
    assert(bbs_end_image(out, 8, BBS_IMAGE_ID, 0) == 0);
    assert(bbs_done_resp(out, 8, BBS_MODE_COMPLETE) == 0);
}

int main(void) {
    test_qmux();
    test_board();
    test_device_tree_node();
    test_sahara();
    puts("bb bridge host test: PASS");
    return 0;
}
'''


def body(path, name):
    """The body of C function `name` in `path`: from its definition line to the first closing brace in column 0."""
    text = path.read_text()
    match = re.search(r"^" + re.escape(name) + r"\(void\)\n\{\n(.*?)^\}", text, re.S | re.M)
    assert match, f"{path.name}: no definition of {name}()"
    return match.group(1)


def check_node_order():
    modem = DEV / "annibale_modem.c"
    init = body(modem, "annibale_modem_init")
    start = init.find("annibale_bb_start();")
    assert start > init.find("if (modem_boot_arg == 0)") >= 0, "annibale_bb_start() must follow the modem=0 return"
    assert start < init.find("kernel_thread_start(modem_worker_thread"), "annibale_bb_start() must precede the worker"
    assert "if (modem_bb_arg != 0)" in init[:start], "annibale_bb_start() only with bb=1"
    assert modem.read_text().count("annibale_bb_start();") == 1, "annibale_bb_start() has one call site"
    # bsd_init -> annibale_audio_init -> annibale_battery_init -> annibale_modem_init, all on bsd_init's thread
    assert "annibale_battery_init();" in body(DEV / "annibale_audio.c", "annibale_audio_init")
    assert "annibale_modem_init();" in body(DEV / "annibale_battery.c", "annibale_battery_init")
    patch = (ROOT / "xnu26/patches/08-bsd%kern%bsd_init.c.patch").read_text()
    assert re.search(r"devfs_kernel_mount\(mounthere\);\n(\+.*\n)*\+\s*annibale_audio_init\(\);", patch)
    stock = next(ROOT.glob("xnu-src/xnu-*/bsd/kern/bsd_init.c"), None)
    if stock is not None:
        text = stock.read_text()
        assert 0 <= text.find("annibale_audio_init();") < text.find("bsd_utaskbootstrap();"), \
            "annibale_audio_init() must run before bsd_init starts process 1"
    # the node comes after the services and only when all of them are there
    bb = body(IOKIT / "AnnibaleBasebandClients.inc", "annibale_bb_start")
    node = bb.find("bb_device_tree_node();")
    assert node > bb.rfind("bb_publish(") > 0 and "if (made == wanted)" in bb[:node]


def check_start_channel(tmp):
    bridge = (IOKIT / "AnnibaleBaseband.cpp").read_text()
    helpers = bridge[bridge.index("static void\nbb_copy_reference"):bridge.index("static void\nbb_finish_read")]
    clients = (IOKIT / "AnnibaleBasebandClients.inc").read_text()
    dispatch = clients[clients.index("IOReturn\nAppleBasebandPCIUserClient::externalMethod"):].split("\n}\n", 1)[0] + "\n}\n"
    source = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include "annibale_bb_board.h"
using IOReturn = int;
using io_user_reference_t = uint64_t;
constexpr unsigned kOSAsyncRef64Count = 8;
using OSAsyncReference64 = io_user_reference_t[kOSAsyncRef64Count];
constexpr uint64_t MACH_PORT_NULL = 0;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnBadArgument = 1,
    kIOReturnExclusiveAccess = 2, kIOReturnUnsupported = 3, kIOReturnIPCError = 4;
struct IOExternalMethodArguments {
    uint64_t asyncWakePort;
    io_user_reference_t *asyncReference;
    uint32_t asyncReferenceCount;
    uint32_t scalarInputCount, scalarOutputCount;
    uint64_t *scalarInput, *scalarOutput;
};
struct IOExternalMethodDispatch {};
struct OSObject {};
struct bb_channel { void *owner; unsigned opens; };
static bb_channel bb_ch[1];
static uint64_t bb_images;
static int bb_lock;
static void IOLockLock(int) {}
static void IOLockUnlock(int) {}
static void IOLog(const char *, ...) {}
static void bb_cancel_reads(uint32_t, void *, bool) {}
static void bb_sahara_open(uint32_t) {}
static uint64_t expected[3];
static unsigned sends, releases;
static bool owned, fail_send;
struct AnnibaleBBAsync {
    static IOReturn send(OSAsyncReference64 copy, IOReturn result, io_user_reference_t *, uint32_t count) {
        assert(owned && result == kIOReturnSuccess && count == 0);
        assert(memcmp(copy, expected, sizeof(expected)) == 0);
        for (unsigned i = 3; i < kOSAsyncRef64Count; i++) assert(copy[i] == 0);
        ++sends;
        return fail_send ? kIOReturnIPCError : kIOReturnSuccess;
    }
};
class AppleBasebandPCIUserClient {
    uint32_t fChannel = 0;
    void closeChannel() {}
    IOReturn write(IOExternalMethodArguments *) { return 0; }
    IOReturn read(IOExternalMethodArguments *) { return 0; }
    IOReturn readRegister(IOExternalMethodArguments *) { return 0; }
    static IOReturn releaseAsyncReference64(OSAsyncReference64 ref) {
        assert(owned && memcmp(ref, expected, sizeof(expected)) == 0);
        owned = false;
        ++releases;
        return kIOReturnSuccess;
    }
public:
    IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *);
};
''' + helpers + dispatch + r'''
int main() {
    AppleBasebandPCIUserClient client;
    IOExternalMethodArguments args{};
    unsigned mig_releases = 0;
    const auto call = [&] {
        IOReturn result = client.externalMethod(BBB_IF_START_CHANNEL, &args, nullptr, nullptr, nullptr);
        if (result != kIOReturnSuccess && args.asyncWakePort != MACH_PORT_NULL) {
            // The MIG error reply destroys the request's wake-port right.
            assert(owned);
            owned = false;
            ++mig_releases;
        }
        return result;
    };
    assert(client.externalMethod(BBB_IF_START_CHANNEL, nullptr, nullptr, nullptr, nullptr)
           == kIOReturnBadArgument);
    assert(call() == kIOReturnSuccess && sends == 0 && releases == 0);
    uint64_t direction = 0;
    args.scalarInputCount = 1;
    args.scalarInput = &direction;
    for (; direction < 2; direction++) {
        uint64_t ref[] = {0x201, 42, 100 + direction};
        memcpy(expected, ref, sizeof(ref));
        args.asyncWakePort = 0x200;
        args.asyncReference = ref;
        args.asyncReferenceCount = 3;
        owned = true;
        assert(call() == kIOReturnSuccess);
        assert(!owned && sends == direction + 1 && releases == sends);
    }

    direction = 1;
    uint64_t ref[] = {0x201, 42, 100 + direction};
    memcpy(expected, ref, sizeof(ref));
    args.asyncReference = ref;
    owned = true;
    fail_send = true;
    assert(call() == kIOReturnIPCError);
    assert(!owned && sends == 3 && releases == 2 && mig_releases == 1);
}
'''
    src = Path(tmp) / "start-channel.cpp"
    exe = Path(tmp) / "start-channel"
    src.write_text(source)
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-I", str(DEV), str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    print("bb selector 7 wake-port ownership: PASS")


def main():
    check_node_order()
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "t.c"
        exe = Path(tmp) / "t"
        src.write_text(HARNESS)
        for std, extra in (("c11", []), ("c++17", ["-x", "c++"])):
            cmd = ["cc", *extra, f"-std={std}", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                   "-fsanitize=address,undefined", "-I", str(DEV), str(src), "-o", str(exe)]
            subprocess.run(cmd, check=True)
            subprocess.run([str(exe)], check=True)
        check_start_channel(tmp)
    return 0


if __name__ == "__main__":
    sys.exit(main())
