#!/usr/bin/env python3
"""Exercise the production NAS send, QRTR server and NAS receive dispatch."""
from pathlib import Path
import subprocess
import tempfile

ann = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale"
modem = (ann / "annibale_modem.c").read_text()
codec = (ann / "annibale_qmi.c").read_text()
svc = (ann / "annibale_modem_svc.inc").read_text()
poll = (ann / "annibale_modem_poll.inc").read_text()
ssr = (ann / "annibale_modem_ssr.inc").read_text()


def section(text, first, last):
    start = text.index(first)
    return text[start:text.index(last, start)]


rx = section(modem, "static void\nmodem_qmi_rx_cb(", "static void\nmodem_qmi_server_cb(")
# Only omit the unrelated service branches; retain framing, lock and UIM/NAS dispatch.
rx = (rx[:rx.index("\tcase SLOT_DMS:")] + section(rx, "\tcase SLOT_NAS:", "\tcase SLOT_WDS:")
      + rx[rx.rindex("\t}\n\tmodem_sync_sysctls();"):])
production = (
    section(codec, "static inline void put_16(", "static inline uint32_t get_32(")
    + section(codec, "size_t\nannibale_qmi_encode_msg(", "\nbool\n")
    + section(codec, "bool\nannibale_qmi_nas_parse_serving(", "/* WDS")
    + section(svc, "static bool\nsvc_qmi_read_result(", "static void\nmodem_dms_handle_rx(")
    + '#include "annibale_modem_uim.inc"\n#include "annibale_modem_trace.inc"\n'
    + (ann / "annibale_modem_send.inc").read_text()
    + (ann / "annibale_modem_nas.inc").read_text()
    + section(poll, "static int\nmodem_uim_query_status(", "#define WDS_RESPONSE_SECONDS")
    + "static void modem_wds_refresh_uim(void) { assert(0); }\n"
    + section(poll, "static void\nmodem_uim_apply_status(", "static uint16_t\nmodem_wds_receive(")
    + rx
    + section(modem, "static void\nmodem_qmi_server_cb(", "static void\nmodem_open_qmi_clients(")
    + section(ssr, "static void\nmodem_ssr_forget_clients(", "static void\nmodem_ssr_handle_crash(")
)

preface = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#define strlcpy(dst, src, size) snprintf(dst, size, "%s", src)
enum { SLOT_UIM, SLOT_NAS, SLOT_WDS, SLOT_VOICE, SLOT_WMS, SLOT_COUNT, QRTR_NODE_MPSS = 0 };
''' + section(modem, "enum annibale_modem_state_enum {", "struct annibale_modem_status {") + r'''
enum { QMI_NAS_GET_SERVING_SYSTEM = 0x24, QMI_NAS_GET_SIGNAL_STRENGTH = 0x20,
       QMI_NAS_GET_SIG_INFO = 0x4f, QMI_NAS_SIG_INFO_IND = 0x51,
       QMI_UIM_GET_CARD_STATUS = 0x2f, QMI_UIM_GET_SLOTS_STATUS = 0x47, QMI_WMS_RAW_SEND = 0x20 };
struct qmi_svc_slot { uint32_t node, port; bool online, queried; uint16_t next_txn; void *qrtr_port; };
static struct qmi_svc_slot qmi_slots[SLOT_COUNT];
static struct { unsigned state, sim_state, call_state, reg_state, mcc, mnc, signal_bars; int rsrp_dbm; char operator_name[20], rat[8];
    uint32_t ipv4_addr, ipv4_gw, ipv4_dns1, ipv4_dns2, mtu; } modem_status;
static uint16_t nas_serving_txn, wds_pending_txn;
static uint32_t wds_pkt_handle, modem_bb_arg, dms_retry_at_tick;
static uint8_t dms_retry_count;
static struct { uint8_t uim_card, uim_err; } modem_loc_diag;
static uint8_t rmtfs_callers[1];
static bool loc_rev_done, loc_reg_sent, loc_reg_ok, loc_min_retried, loc_probe_started, loc_probe_stopped;
static uint64_t wds_pending_deadline;
static void annibale_ipa_configure_v4(uint32_t ip, uint32_t gw, uint32_t mask,
    uint32_t dns1, uint32_t dns2, uint32_t mtu) {
    (void)ip; (void)gw; (void)mask; (void)dns1; (void)dns2; (void)mtu;
    assert(0 && "NAS-only fixture must not configure IPA");
}
static bool modem_lock;
static void lck_mtx_lock(bool *lock) { assert(!*lock); *lock = true; }
static void lck_mtx_unlock(bool *lock) { assert(*lock); *lock = false; }
static uint16_t modem_wms_next_txn(uint16_t txn) { (void)txn; assert(0); return 0; }
static void modem_wms_track_send(uint16_t txn) { (void)txn; assert(0); }
static void modem_wms_forget_sends(void) { assert(modem_lock); }
static void modem_uim_change_endpoint(bool was_online)
{
    (void)was_online;
    assert(modem_lock);
    modem_status.sim_state = 0;
}
static uint64_t mach_absolute_time(void)
{
    static uint64_t ticks;
    assert(modem_lock);
    return ++ticks;
}
static unsigned published_reg, published_sim;
static char published_rat[8], published_operator[20];
static void modem_sync_sysctls(void) {
    assert(modem_lock);
    published_reg = modem_status.reg_state;
    published_sim = modem_status.sim_state;
    memcpy(published_rat, modem_status.rat, sizeof(published_rat));
    memcpy(published_operator, modem_status.operator_name, sizeof(published_operator));
}
static unsigned sends, uim_sends;
static int send_error;
static int qrtr_send(void *client, uint32_t node, uint32_t port, const void *data, size_t size) {
    const uint8_t *p = data;
    assert(modem_lock);
    assert(client == &sends || client == &uim_sends);
    const struct qmi_svc_slot *endpoint = &qmi_slots[client == &sends ? SLOT_NAS : SLOT_UIM];
    assert(node == endpoint->node && port == endpoint->port);
    assert(size == 7 && p[0] == 0 && (p[1] | (p[2] << 8)) == endpoint->next_txn);
    ++*(unsigned *)client;
    return client == &sends ? send_error : 0;
}
static const struct { int (*send)(void *, uint32_t, uint32_t, const void *, size_t); } annibale_qrtr = { qrtr_send };
'''

cases = r'''
static const uint8_t serving[] = { 1, 6, 0, 1, 0, 0, 0, 1, 8 };
static const uint8_t success[] = { 2, 4, 0, 0, 0, 0, 0, 1, 6, 0, 1, 0, 0, 0, 1, 8 };
static void rx(uint32_t node, uint32_t port, uint8_t flags, uint16_t txn, uint16_t msg,
               const uint8_t *tlv, uint16_t len, bool trailing) {
    uint8_t frame[64] = {0};
    size_t n = annibale_qmi_encode_msg(frame, sizeof(frame), flags, txn, msg, tlv, len);
    assert(n && n < sizeof(frame));
    modem_qmi_rx_cb((void *)(uintptr_t)SLOT_NAS, node, port, frame, n + trailing);
}
static void advertise(bool arrived, unsigned node, unsigned port) {
    modem_qmi_server_cb((void *)(uintptr_t)SLOT_NAS, arrived, 3, 1, 0, node, port);
}
static uint16_t send_qmi(unsigned msg, int error) {
    send_error = error;
    lck_mtx_lock(&modem_lock);
    assert(modem_qmi_send(SLOT_NAS, msg, NULL, 0) == error);
    lck_mtx_unlock(&modem_lock);
    return qmi_slots[SLOT_NAS].next_txn;
}
static void uim_server(bool arrived, unsigned port) {
    modem_qmi_server_cb((void *)(uintptr_t)SLOT_UIM, arrived, 0x0b, 1, 0, QRTR_NODE_MPSS, port);
}

static void test_uim_lifecycle(void) {
    uim_server(true, 42);
    /* Seed the published result of a prior UIM read; this test only drives service events. */
    modem_status.sim_state = 2;
    modem_uim_status_txn = 11;
    uim_server(false, 99);
    assert(published_sim == 2 && modem_uim_status_txn == 11);
    uim_server(false, 42);
    assert(!published_sim && !modem_status.sim_state && !modem_uim_status_txn);
    uim_server(true, 42);
    modem_status.sim_state = 1;
    modem_uim_status_txn = 12;
    uim_server(true, 43);
    assert(!published_sim && !modem_status.sim_state && !modem_uim_status_txn);
    assert(qmi_slots[SLOT_UIM].online && qmi_slots[SLOT_UIM].port == 43);
    modem_status.sim_state = 1;
    modem_uim_status_txn = 13;
    qmi_slots[SLOT_UIM].queried = true;
    uim_server(true, 43);
    assert(published_sim == 1 && modem_status.sim_state == 1);
    assert(!modem_uim_status_txn && !qmi_slots[SLOT_UIM].queried);
}

static void test_nas(void) {
    test_uim_lifecycle();
    qmi_slots[SLOT_NAS].qrtr_port = &sends;
    advertise(true, 0, 10);
    uint16_t first = send_qmi(0x24, 0), second = send_qmi(0x24, 0);
    send_qmi(0x4f, 0); /* An unrelated NAS request advances the allocator only. */
    rx(0, 10, 2, first, 0x24, success, sizeof(success), false);
    rx(1, 10, 2, second, 0x24, success, sizeof(success), false);
    rx(0, 11, 2, second, 0x24, success, sizeof(success), false);
    rx(0, 10, 0, second, 0x24, success, sizeof(success), false);
    rx(0, 10, 2, second, 0x24, success, sizeof(success), true);
    rx(0, 10, 2, second, 0x25, success, sizeof(success), false);
    assert(!modem_status.reg_state && nas_serving_txn == second);
    send_qmi(0x24, EINVAL); /* Failed send leaves the last transmitted query pending. */
    rx(0, 10, 2, second, 0x24, success, sizeof(success), false);
    assert(modem_status.reg_state == 1 && modem_status.state == MODEM_STATE_REGISTERED && !strcmp(modem_status.rat, "LTE"));
    modem_status.reg_state = 0;
    rx(0, 10, 2, second, 0x24, success, sizeof(success), false);
    assert(!modem_status.reg_state);
    for (unsigned k = 0; k < 4; k++) {
        uint8_t broken[sizeof(success) + 7];
        memcpy(broken, success, sizeof(success));
        uint16_t txn = send_qmi(0x24, 0), n = sizeof(success);
        if (k == 0) broken[3] = 1;
        if (k == 1) { memmove(broken, serving, sizeof(serving)); n = sizeof(serving); }
        if (k == 2) { memcpy(broken + n, success, 7); n += 7; }
        if (k == 3) --n;
        rx(0, 10, 2, txn, 0x24, broken, n, false);
        rx(0, 10, 2, txn, 0x24, success, sizeof(success), false);
        assert(!modem_status.reg_state && !nas_serving_txn);
    }
    uint16_t txn = send_qmi(0x24, 0);
    advertise(false, 1, 10);
    assert(nas_serving_txn == txn);
    advertise(false, 0, 10);
    rx(0, 10, 2, txn, 0x24, success, sizeof(success), false);
    rx(0, 10, 4, 0, 0x24, serving, sizeof(serving), false);
    assert(!modem_status.reg_state && !nas_serving_txn);
    advertise(true, 0, 10);
    txn = send_qmi(0x24, 0);
    advertise(true, 0, 11);
    rx(0, 11, 2, txn, 0x24, success, sizeof(success), false);
    rx(0, 10, 4, 0, 0x24, serving, sizeof(serving), false);
    assert(!modem_status.reg_state && !nas_serving_txn);
    rx(0, 11, 4, 0, 0x24, serving, sizeof(serving), false);
    assert(modem_status.reg_state == 1 && sends == 10);

    txn = send_qmi(0x24, 0);
    qmi_slots[SLOT_NAS].queried = true;
    advertise(true, 0, 11);
    assert(nas_serving_txn == txn && qmi_slots[SLOT_NAS].queried);
    uint8_t searching[sizeof(serving)];
    memcpy(searching, serving, sizeof(searching));
    searching[3] = 2;
    rx(0, 11, 4, 0, 0x24, searching, sizeof(searching) - 1, false);
    assert(nas_serving_txn == txn && modem_status.reg_state == 1);
    rx(0, 11, 4, 0, 0x24, searching, sizeof(searching), false);
    assert(!nas_serving_txn && modem_status.reg_state == 2);
    rx(0, 11, 2, txn, 0x24, success, sizeof(success), false);
    assert(modem_status.reg_state == 2);
    uint16_t later = send_qmi(0x24, 0);
    assert(later != txn && nas_serving_txn == later);
    rx(0, 11, 4, 0, 0x24, searching, sizeof(searching) - 1, false);
    rx(0, 11, 2, later, 0x24, success, sizeof(success), false);
    assert(!nas_serving_txn && modem_status.reg_state == 1 && sends == 12);

    /* Registration belongs to the selected NAS endpoint, not the next one. */
    txn = send_qmi(0x24, 0);
    advertise(false, 1, 11);
    advertise(true, 0, 11);
    assert(modem_status.reg_state == 1 && nas_serving_txn == txn);
    advertise(false, 0, 11);
    assert(!nas_serving_txn && !modem_status.reg_state && modem_status.state == MODEM_STATE_QMI_READY);
    advertise(true, 0, 12);
    rx(0, 11, 2, txn, 0x24, success, sizeof(success), false);
    assert(!modem_status.reg_state);
    txn = send_qmi(0x24, 0);
    rx(0, 12, 2, txn, 0x24, success, sizeof(success), false);
    assert(modem_status.state == MODEM_STATE_REGISTERED);
    searching[3] = 3;
    rx(0, 12, 4, 0, 0x24, searching, sizeof(searching), false);
    assert(modem_status.reg_state == 3 && modem_status.state == MODEM_STATE_QMI_READY);
    const uint8_t named[] = {1, 6, 0, 1, 0, 0, 0, 1, 8, 0x12, 6, 0, 1, 0, 2, 0, 1, 'X'};
    rx(0, 12, 4, 0, 0x24, named, sizeof(named), false);
    const uint8_t signal[] = {1, 2, 0, 170, 8};
    rx(0, 12, 2, 0, 0x20, signal, sizeof(signal), false);
    assert(published_reg == 1 && !strcmp(published_rat, "LTE") && !strcmp(published_operator, "X"));
    assert(modem_status.mcc == 1 && modem_status.mnc == 2 && modem_status.rsrp_dbm == -86);
    advertise(true, 0, 13);
    assert(!modem_status.reg_state && modem_status.state == MODEM_STATE_QMI_READY);
    assert(!published_reg && !strcmp(published_rat, "None") && !published_operator[0]);
    assert(!modem_status.mcc && !modem_status.mnc && !modem_status.signal_bars && modem_status.rsrp_dbm == -140);
    const uint8_t no_optional[] = {1, 5, 0, 1, 0, 0, 0, 0};
    rx(0, 13, 4, 0, 0x24, no_optional, sizeof(no_optional), false);
    assert(published_reg == 1 && !strcmp(published_rat, "None") && !published_operator[0]);
}

static uint16_t send_uim(unsigned message)
{
    lck_mtx_lock(&modem_lock);
    assert(modem_qmi_send(SLOT_UIM, message, NULL, 0) == 0);
    lck_mtx_unlock(&modem_lock);
    return qmi_slots[SLOT_UIM].next_txn;
}

static void uim_rx(uint32_t node, uint32_t port, uint8_t flags, uint16_t txn, uint16_t message,
                   const uint8_t *status, uint16_t length, bool trailing)
{
    uint8_t frame[96] = {0};
    size_t size = annibale_qmi_encode_msg(frame, sizeof(frame), flags, txn, message, status, length);
    assert(size != 0 && size < sizeof(frame));
    modem_qmi_rx_cb((void *)(uintptr_t)SLOT_UIM, node, port, frame, size + trailing);
}

static uint8_t card[] = {
    2,4,0, 0,0,0,0,                      /* Success. */
    0x10,29,0, 0,0, 0xff,0xff, 0xff,0xff, 0xff,0xff, 1,  /* Primary GW selects slot 0/app 0. */
    1,0,0,0,0,1,                        /* One present card, one app. */
    2,7,0,0,0,0,0,0,0,0,0,0,0,0,        /* USIM READY, zero identifier bytes. */
    0x12,2,0, 1,1,                     /* One valid card. */
    0x15,2,0, 1,0,                     /* One idle card. */
};
static uint8_t physical[] = {2,4,0,0,0,0,0, 0x10,11,0,1, 2,0,0,0, 1,0,0,0, 1,0};

static void report_card(void)
{
    uim_rx(0, 43, 2, send_uim(0x2f), 0x2f, card, sizeof(card), false);
}

static void report_physical(void)
{
    uim_rx(0, 43, 2, send_uim(0x47), 0x47, physical, sizeof(physical), false);
}

static void test_trace(void)
{
    qmi_slots[SLOT_UIM].qrtr_port = &uim_sends;
    assert(nas_trace.seq == 0);
    modem_nas_trace_arg = 1;
    modem_bb_arg = 1;
    send_qmi(0x24, 0);
    assert(nas_trace.seq == 0);
    modem_bb_arg = 0;
    uint16_t early = send_qmi(0x24, 0);
    assert(nas_trace.seq == 1 && !nas_trace.ready);
    send_qmi(0x24, EINVAL);
    assert(nas_trace.seq == 1);
    report_physical();

    uint16_t txn = send_uim(0x2f);
    uim_rx(0, 44, 2, txn, 0x2f, card, sizeof(card), false);
    uim_rx(2, 43, 2, txn, 0x2f, card, sizeof(card), false);
    uim_rx(0, 43, 2, txn + 1, 0x2f, card, sizeof(card), false);
    uim_rx(0, 43, 2, txn, 0x2f, card, sizeof(card), true);
    assert(nas_trace.seq == 1 && nas_trace.card_txn == txn);
    uim_rx(0, 43, 2, txn, 0x2f, card, sizeof(card), false);
    uint64_t ready = nas_trace.ready;
    assert(ready == 2);
    rx(0, 13, 2, early, 0x24, success, sizeof(success), false);
    assert(nas_trace.seq == 3 && nas_trace.ready == ready);
    txn = send_qmi(0x24, 0);
    rx(0, 13, 2, txn, 0x24, success, sizeof(success), true);
    rx(0, 99, 2, txn, 0x24, success, sizeof(success), false);
    assert(nas_trace.seq == 4);
    rx(0, 13, 2, txn, 0x24, success, sizeof(success), false);
    assert(nas_trace.seq == 5);
    txn = send_qmi(0x24, 0);
    rx(0, 13, 4, 0, 0x24, serving, sizeof(serving), false);
    rx(0, 13, 2, txn, 0x24, success, sizeof(success), false);
    assert(nas_trace.seq == 7);

    report_physical();
    report_card();
    advertise(true, 0, 13);
    uim_server(true, 43);
    uim_server(false, 44);
    assert(nas_trace.ready == ready && nas_trace.seq == 7);
    report_card(); /* Production UIM re-announcement did not erase the observed interval. */
    card[10] = 0xff; card[11] = 0xff;
    card[14] = 0; card[15] = 0;
    report_card();
    assert(nas_trace.role == 2 && nas_trace.ready > ready);
    ready = nas_trace.ready;
    card[25] = 1; /* A regular SIM in state READY is insufficient. */
    report_card();
    assert(!nas_trace.ready);
    card[25] = 2;
    card[48] = 1; /* Busy. */
    report_card();
    assert(!nas_trace.ready);
    card[48] = 0;
    card[43] = 0; /* Unknown card validity. */
    report_card();
    assert(!nas_trace.ready);
    card[43] = 1;
    report_card();
    assert(nas_trace.ready > ready);
    txn = send_uim(0x2f);
    uim_rx(0, 43, 4, 0, 0x32, card + 7, sizeof(card) - 7, false);
    uim_rx(0, 43, 2, txn, 0x2f, card, sizeof(card), false);
    assert(!nas_trace.ready);
    report_card();
    assert(nas_trace.ready);

    /* A physical change invalidates the interval and any older pending card response. */
    txn = send_uim(0x2f);
    physical[19] = 2;
    report_physical();
    uim_rx(0, 43, 2, txn, 0x2f, card, sizeof(card), false);
    report_card();
    assert(!nas_trace.ready);
    physical[19] = 1;
    report_physical();
    report_card();
    assert(nas_trace.ready);

    txn = send_qmi(0x24, 0);
    advertise(true, 0, 14);
    assert(!nas_trace.ready && !nas_serving_txn);
    rx(0, 13, 2, txn, 0x24, success, sizeof(success), false);
    rx(0, 14, 2, txn, 0x24, success, sizeof(success), false);
    report_card();
    assert(nas_trace.ready);
    uim_server(false, 43);
    assert(!nas_trace.ready && !nas_trace.have_mapping);
    uim_server(true, 43);
    report_physical();
    report_card();
    txn = send_qmi(0x24, 0);
    assert(nas_trace.ready && nas_serving_txn == txn);
    ready = nas_trace.ready;
    modem_ssr_forget_clients();
    assert(!nas_trace.ready && !nas_trace.have_mapping && !nas_serving_txn);
    report_card();
    assert(!nas_trace.ready);
    report_physical();
    report_card();
    assert(nas_trace.ready > ready);
}

int main(void) {
    test_nas();
    test_trace();
    puts("PASS: production NAS send, endpoint callbacks, receive dispatch and MPSS trace");
}
'''

with tempfile.TemporaryDirectory() as directory:
    src = Path(directory) / "nas.c"
    exe = src.with_suffix("")
    src.write_text(preface + production + cases)
    subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-I", str(ann), str(src), "-o", str(exe)], check=True)
    result = subprocess.run([str(exe)], capture_output=True, text=True)
    print(result.stdout, end="")
    if result.returncode != 0:
        print(result.stderr, end="")
        result.check_returncode()
    registration = [line for line in result.stdout.splitlines()
                    if line.startswith("annibale-modem: QMI NAS reg=")]
    assert any(line.startswith("annibale-modem: QMI NAS reg=1 rat=LTE") for line in registration)
    assert any(line.startswith("annibale-modem: QMI NAS reg=3 rat=LTE") for line in registration)
    assert all(not any(field in line for field in ("mcc=", "mnc=", "oper=")) for line in registration), (
        "default NAS registration log includes operator details"
    )
    trace = [dict(field.split("=") for field in line.split()[3:]) for line in result.stdout.splitlines()
             if line.startswith("annibale-modem: NAS trace ")]
    assert [int(event["seq"]) for event in trace] == list(range(1, len(trace) + 1))
    assert [int(event["ticks"]) for event in trace] == list(range(1, len(trace) + 1))
    assert set(trace[0]) == {"seq", "ticks", "event", "ready", "port", "txn", "value"}
    assert trace[0]["event"] == "nas-send" and trace[0]["ready"] == "0"
    assert trace[2]["txn"] == trace[0]["txn"] and trace[2]["ready"] == trace[1]["seq"]
    assert trace[3]["event"] == "nas-send" and trace[4]["event"] == "nas-response"
    assert trace[3]["ready"] == trace[4]["ready"] == trace[1]["seq"]
    assert trace[3]["txn"] == trace[4]["txn"] and trace[4]["value"] == "1"
    assert trace[6]["event"] == "nas-indication" and trace[6]["txn"] == "0"
    assert {"uim-card", "uim-slots", "uim-endpoint", "nas-endpoint", "mpss-ssr"} <= {
        event["event"] for event in trace if event["ready"] != "0"
    }
