#!/usr/bin/env python3
"""Exercise the production NAS send, QRTR server and NAS receive dispatch."""
from pathlib import Path
import subprocess
import tempfile

ann = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale"
modem = (ann / "annibale_modem.c").read_text()
codec = (ann / "annibale_qmi.c").read_text()


def section(text, first, last):
    start = text.index(first)
    return text[start:text.index(last, start)]


rx = section(modem, "static void\nmodem_qmi_rx_cb(", "static void\nmodem_qmi_server_cb(")
# Only omit the unrelated service branches; retain framing, lock and NAS dispatch.
rx = (rx[:rx.index("\tcase SLOT_UIM:")] + section(rx, "\tcase SLOT_NAS:", "\tcase SLOT_WDS:")
      + rx[rx.rindex("\t}\n\tmodem_sync_sysctls();"):])
production = (
    section(codec, "static inline void put_16(", "static inline uint32_t get_32(")
    + section(codec, "size_t\nannibale_qmi_encode_msg(", "\nbool\n")
    + section(codec, "bool\nannibale_qmi_nas_parse_serving(", "/* WDS")
    + section(modem, "static int\nmodem_qmi_send(", '#include "annibale_modem_nas.inc"')
    + (ann / "annibale_modem_nas.inc").read_text()
    + rx
    + section(modem, "static void\nmodem_qmi_server_cb(", "static void\nmodem_open_qmi_clients(")
)

preface = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define strlcpy(dst, src, size) snprintf(dst, size, "%s", src)
enum { SLOT_UIM, SLOT_NAS, SLOT_WDS, SLOT_VOICE, SLOT_WMS, SLOT_COUNT, QRTR_NODE_MPSS = 0 };
''' + section(modem, "enum annibale_modem_state_enum {", "struct annibale_modem_status {") + r'''
enum { QMI_NAS_GET_SERVING_SYSTEM = 0x24, QMI_NAS_GET_SIGNAL_STRENGTH = 0x20,
       QMI_NAS_GET_SIG_INFO = 0x4f, QMI_NAS_SIG_INFO_IND = 0x51 };
struct qmi_svc_slot { uint32_t node, port; bool online, queried; uint16_t next_txn; void *qrtr_port; };
static struct qmi_svc_slot qmi_slots[SLOT_COUNT];
static struct { unsigned state, sim_state, call_state, reg_state, mcc, mnc, signal_bars; int rsrp_dbm; char operator_name[20], rat[8];
    uint32_t ipv4_addr, ipv4_gw, ipv4_dns1, ipv4_dns2, mtu; } modem_status;
static uint16_t nas_serving_txn, modem_uim_extended_txn, wds_pending_txn;
static uint32_t wds_pkt_handle;
static uint64_t wds_pending_deadline;
static void annibale_ipa_configure_v4(uint32_t ip, uint32_t gw, uint32_t mask,
    uint32_t dns1, uint32_t dns2, uint32_t mtu) {
    (void)ip; (void)gw; (void)mask; (void)dns1; (void)dns2; (void)mtu;
    assert(0 && "NAS-only fixture must not configure IPA");
}
static bool modem_lock;
static void lck_mtx_lock(bool *lock) { assert(!*lock); *lock = true; }
static void lck_mtx_unlock(bool *lock) { assert(*lock); *lock = false; }
static unsigned published_reg, published_sim;
static char published_rat[8], published_operator[20];
static void modem_sync_sysctls(void) {
    assert(modem_lock);
    published_reg = modem_status.reg_state;
    published_sim = modem_status.sim_state;
    memcpy(published_rat, modem_status.rat, sizeof(published_rat));
    memcpy(published_operator, modem_status.operator_name, sizeof(published_operator));
}
static unsigned sends;
static int send_error;
static int qrtr_send(void *client, uint32_t node, uint32_t port, const void *data, size_t size) {
    const uint8_t *p = data;
    assert(modem_lock && client == qmi_slots[SLOT_NAS].qrtr_port);
    assert(node == qmi_slots[SLOT_NAS].node && port == qmi_slots[SLOT_NAS].port);
    assert(size == 7 && p[0] == 0 && (p[1] | (p[2] << 8)) == qmi_slots[SLOT_NAS].next_txn);
    sends++;
    return send_error;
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
    modem_uim_extended_txn = 11;
    uim_server(false, 99);
    assert(published_sim == 2 && modem_uim_extended_txn == 11);
    uim_server(false, 42);
    assert(!published_sim && !modem_status.sim_state && !modem_uim_extended_txn);
    uim_server(true, 42);
    modem_status.sim_state = 1;
    modem_uim_extended_txn = 12;
    uim_server(true, 43);
    assert(!published_sim && !modem_status.sim_state && !modem_uim_extended_txn);
    assert(qmi_slots[SLOT_UIM].online && qmi_slots[SLOT_UIM].port == 43);
    modem_status.sim_state = 1;
    modem_uim_extended_txn = 13;
    qmi_slots[SLOT_UIM].queried = true;
    uim_server(true, 43);
    assert(published_sim == 1 && modem_status.sim_state == 1);
    assert(!modem_uim_extended_txn && !qmi_slots[SLOT_UIM].queried);
}

int main(void) {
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
    puts("PASS: production NAS send, endpoint callbacks and receive dispatch");
}
'''

with tempfile.TemporaryDirectory() as directory:
    src = Path(directory) / "nas.c"
    exe = src.with_suffix("")
    src.write_text(preface + production + cases)
    subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    str(src), "-o", str(exe)], check=True)
    result = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
    print(result.stdout, end="")
    registration = [line for line in result.stdout.splitlines()
                    if line.startswith("annibale-modem: QMI NAS reg=")]
    assert any(line.startswith("annibale-modem: QMI NAS reg=1 rat=LTE") for line in registration)
    assert any(line.startswith("annibale-modem: QMI NAS reg=3 rat=LTE") for line in registration)
    assert all(not any(field in line for field in ("mcc=", "mnc=", "oper=")) for line in registration), (
        "default NAS registration log includes operator details"
    )
