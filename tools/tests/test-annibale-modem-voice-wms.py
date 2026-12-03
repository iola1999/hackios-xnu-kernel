#!/usr/bin/env python3
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
ANN = ROOT / "xnu/files/bsd/dev/annibale"


def section(file, start, end):
    source = (ANN / file).read_text()
    offset = source.index(start)
    return source[offset:source.index(end, offset)]


codecs = section("annibale_qmi.c", "static inline uint16_t get_16(", "static inline uint32_t get_32(") + section(
    "annibale_qmi.c", "const uint8_t *\nannibale_qmi_find_tlv(", "bool\nannibale_qmi_check_result(")
result = section("annibale_modem_svc.inc", "static bool\nsvc_qmi_read_result(", "static void\nmodem_dms_handle_rx(")
handlers = (ANN / "annibale_modem_wms.inc").read_text() + section(
    "annibale_modem_svc.inc", "static void\nmodem_voice_handle_rx(", "static void\nmodem_loc_handle_rx(")
actions = section("annibale_modem.c", "static int\nmodem_voice_action(", "/* ---- Background bringup")
declarations = section("annibale_modem.c", "struct annibale_modem_voice_cmd {", "#define ANNIBALE_MODEM_MAGIC")
ids = section("annibale_modem.c", "#define QMI_WMS_EVENT_REPORT", "#define QMI_UIM_EVENT_REG")

rx = section("annibale_modem.c", "static void\nmodem_qmi_rx_cb(", "static void\nmodem_qmi_server_cb(")
rx = (rx[:rx.index("\tcase SLOT_UIM:")].replace("\tswitch (slot_idx)", "\t(void)txn_id;\n\tswitch (slot_idx)") + rx[rx.index("\tcase SLOT_VOICE:"):rx.index("\tcase SLOT_LOC:")]
      + rx[rx.rindex("\t}\n\tmodem_sync_sysctls();"):])
server = section("annibale_modem.c", "static void\nmodem_qmi_server_cb(", "static void\nmodem_open_qmi_clients(")
encoder = section("annibale_qmi.c", "static inline void put_16(", "static inline uint16_t get_16(") + section(
    "annibale_qmi.c", "size_t\nannibale_qmi_encode_msg(", "const uint8_t *\nannibale_qmi_find_tlv(")
state = section("annibale_modem.c", "enum annibale_modem_state_enum {", "struct annibale_modem_status {")

test = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

''' + ids + state + r'''
enum { SLOT_VOICE, SLOT_WMS, SLOT_UIM, SLOT_NAS, SLOT_WDS, SLOT_COUNT, QRTR_NODE_MPSS = 0 };
static struct { uint32_t node, port; bool online, queried; } qmi_slots[SLOT_COUNT];
static struct { uint32_t call_state, sms_received, sms_sent, sim_state, state, reg_state;
    uint32_t ipv4_addr, ipv4_gw, ipv4_dns1, ipv4_dns2, mtu; } modem_status;
static bool modem_lock;
static uint16_t modem_uim_extended_txn, wds_pending_txn;
static uint32_t wds_pkt_handle;
static uint64_t wds_pending_deadline;
static void lck_mtx_lock(bool *lock) { assert(!*lock); *lock = true; }
static void lck_mtx_unlock(bool *lock) { assert(*lock); *lock = false; }
static void modem_sync_sysctls(void) { assert(modem_lock); }
static void modem_nas_forget_endpoint(void) { assert(0); }
static void modem_nas_trace_service(unsigned slot, bool arrived, uint32_t node, uint32_t port)
{
    (void)slot; (void)arrived; (void)node; (void)port;
    assert(modem_lock);
}
static void annibale_ipa_configure_v4(uint32_t ip, uint32_t gw, uint32_t mask,
    uint32_t dns1, uint32_t dns2, uint32_t mtu) {
    (void)ip; (void)gw; (void)mask; (void)dns1; (void)dns2; (void)mtu;
    assert(0);
}
static int send_status;
static uint16_t sent_wms_size;
static uint8_t sent_wms[8];
static int modem_qmi_send(unsigned slot, uint16_t message, const void *payload, uint16_t size)
{
    if (slot == SLOT_WMS) {
        assert(message == QMI_WMS_RAW_SEND && size >= sizeof(sent_wms));
        sent_wms_size = size;
        memcpy(sent_wms, payload, sizeof(sent_wms));
    }
    return send_status;
}
''' + declarations + codecs + encoder + result + handlers + actions + rx + server + r'''
/* Same-address reuse and duplicate response attribution are outside this test. */
static void voice_wms_rx(unsigned slot, unsigned port, uint8_t flags, uint16_t msg,
                         const uint8_t *tlv, uint16_t len) {
    uint8_t frame[32];
    size_t n = annibale_qmi_encode_msg(frame, sizeof(frame), flags, 1, msg, tlv, len);
    assert(n);
    modem_qmi_rx_cb((void *)(uintptr_t)slot, 0, port, frame, n);
}

static void test_voice_wms_lifecycle(void) {
    static const uint8_t active[] = {1, 8, 0, 1, 1, 3, 0, 0, 0, 0, 0};
    static const uint8_t result[] = {2, 4, 0, 0, 0, 0, 0};
    static const uint8_t etws[] = {0x13, 4, 0, 0, 1, 0, 0};
    static const uint8_t stored[] = {0x10, 5, 0, 1, 2, 0, 0, 0};
    static const uint8_t transfer[] = {0x11, 9, 0, 1, 3, 0, 0, 0, 6, 1, 0, 0};
    static const uint8_t broadcast[] = {0x11, 9, 0, 1, 3, 0, 0, 0, 7, 1, 0, 0};
    static const uint8_t invalid_pdu_length[] = {0x11, 9, 0, 1, 3, 0, 0, 0, 6, 2, 0, 0};
    void *voice = (void *)(uintptr_t)SLOT_VOICE, *wms = (void *)(uintptr_t)SLOT_WMS;
    modem_qmi_server_cb(voice, true, 9, 1, 0, 0, 50);
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, active, sizeof(active));
    assert(modem_status.call_state == 3);
    modem_qmi_server_cb(voice, true, 9, 1, 0, 0, 50);
    modem_qmi_server_cb(voice, false, 9, 1, 0, 0, 49);
    assert(modem_status.call_state == 3);
    modem_qmi_server_cb(voice, false, 9, 1, 0, 0, 50);
    assert(modem_status.call_state == 0);
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, active, sizeof(active));
    assert(modem_status.call_state == 0);
    modem_qmi_server_cb(voice, true, 9, 1, 0, 0, 50);
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, active, sizeof(active));
    assert(modem_status.call_state == 3);
    modem_qmi_server_cb(voice, true, 9, 1, 0, 0, 51);
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, active, sizeof(active));
    assert(modem_status.call_state == 0);

    voice_wms_rx(SLOT_VOICE, 51, 4, QMI_VOICE_ALL_CALL_STATUS_IND, active, sizeof(active));
    modem_qmi_server_cb(voice, false, 9, 1, 0, 0, 50);
    assert(modem_status.call_state == 3);

    modem_qmi_server_cb(wms, true, 5, 1, 0, 0, 60);
    voice_wms_rx(SLOT_WMS, 60, 4, 1, etws, sizeof(etws));
    assert(modem_status.sms_received == 0);
    voice_wms_rx(SLOT_WMS, 60, 4, 1, stored, sizeof(stored) - 1);
    voice_wms_rx(SLOT_WMS, 60, 4, 1, transfer, sizeof(transfer) - 1);
    voice_wms_rx(SLOT_WMS, 60, 4, 1, broadcast, sizeof(broadcast));
    voice_wms_rx(SLOT_WMS, 60, 4, 1, invalid_pdu_length, sizeof(invalid_pdu_length));
    uint8_t padded[7 + sizeof(stored) + 1] = {0};
    size_t n = annibale_qmi_encode_msg(padded, sizeof(padded), 4, 1, 1, stored, sizeof(stored));
    assert(n + 1 == sizeof(padded));
    modem_qmi_rx_cb(wms, 0, 60, padded, sizeof(padded));
    assert(modem_status.sms_received == 0);
    voice_wms_rx(SLOT_WMS, 60, 4, 1, stored, sizeof(stored));
    voice_wms_rx(SLOT_WMS, 60, 2, QMI_WMS_RAW_SEND, result, sizeof(result));
    modem_qmi_server_cb(wms, false, 5, 1, 0, 0, 60);
    voice_wms_rx(SLOT_WMS, 60, 4, 1, stored, sizeof(stored));
    voice_wms_rx(SLOT_WMS, 60, 2, QMI_WMS_RAW_SEND, result, sizeof(result));
    assert(modem_status.sms_received == 1 && modem_status.sms_sent == 1);
    modem_qmi_server_cb(wms, true, 5, 1, 0, 0, 61);
    voice_wms_rx(SLOT_WMS, 60, 4, 1, transfer, sizeof(transfer));
    voice_wms_rx(SLOT_WMS, 60, 2, QMI_WMS_RAW_SEND, result, sizeof(result));
    assert(modem_status.sms_received == 1 && modem_status.sms_sent == 1);
    voice_wms_rx(SLOT_WMS, 61, 4, 1, transfer, sizeof(transfer));
    voice_wms_rx(SLOT_WMS, 61, 2, QMI_WMS_RAW_SEND, result, sizeof(result));
    assert(modem_status.sms_received == 2 && modem_status.sms_sent == 2);
}

int main(void)
{
    const uint8_t success[] = { 2, 4, 0, 0, 0, 0, 0 };
    const uint8_t failure[] = { 2, 4, 0, 1, 0, 14, 0 };
    uint32_t received = 0, sent = 0;

    modem_wms_handle_rx(2, QMI_WMS_RAW_SEND, failure, sizeof(failure), &received, &sent);
    assert(received == 0 && sent == 0);
    modem_wms_handle_rx(2, QMI_WMS_RAW_SEND, NULL, 0, &received, &sent);
    assert(sent == 0);
    modem_wms_handle_rx(2, QMI_WMS_RAW_SEND, success, sizeof(success), &received, &sent);
    assert(sent == 1);

    struct annibale_modem_voice_cmd dial = { .action = 1, .number = "5550100" };
    send_status = ENOTCONN;
    assert(modem_voice_action(&dial) == ENOTCONN && modem_status.call_state == 0);

    dial.action = 2;
    send_status = 0;
    modem_status.call_state = 2;
    assert(modem_voice_action(&dial) == 0 && modem_status.call_state == 2);
    modem_voice_handle_rx(2, QMI_VOICE_ANSWER_CALL, success, sizeof(success), &modem_status.call_state);
    assert(modem_status.call_state == 2);

    const uint8_t overlapping_calls[] = { 1, 15, 0, 2, 1, 9, 0, 1, 4, 0, 0, 2, 3, 0, 2, 4, 0, 0 };
    modem_voice_handle_rx(4, QMI_VOICE_ALL_CALL_STATUS_IND, overlapping_calls, sizeof(overlapping_calls),
                          &modem_status.call_state);
    assert(modem_status.call_state == 3);
    modem_voice_handle_rx(2, QMI_VOICE_END_CALL, failure, sizeof(failure), &modem_status.call_state);
    modem_voice_handle_rx(2, QMI_VOICE_END_CALL, success, sizeof(success), &modem_status.call_state);
    assert(modem_status.call_state == 3);
    const uint8_t ended[] = { 1, 8, 0, 1, 2, 9, 0, 2, 4, 0, 0 };
    modem_voice_handle_rx(2, QMI_VOICE_ALL_CALL_STATUS_IND, ended, sizeof(ended), &modem_status.call_state);
    assert(modem_status.call_state == 3);
    modem_voice_handle_rx(4, QMI_VOICE_ALL_CALL_STATUS_IND, ended, sizeof(ended), &modem_status.call_state);
    assert(modem_status.call_state == 0);
    const uint8_t empty[] = { 1, 1, 0, 0 };
    modem_status.call_state = 8;
    modem_voice_handle_rx(4, QMI_VOICE_ALL_CALL_STATUS_IND, empty, sizeof(empty), &modem_status.call_state);
    assert(modem_status.call_state == 0);

    const struct annibale_modem_sms_cmd sms = { .format = 6, .pdu_len = 2, .pdu = { 0x12, 0x34 } };
    const uint8_t expected[] = { 1, 5, 0, 6, 2, 0, 0x12, 0x34 };
    assert(modem_sms_send(&sms) == 0);
    assert(sent_wms_size == sizeof(expected));
    assert(memcmp(sent_wms, expected, sizeof(expected)) == 0);
    test_voice_wms_lifecycle();
    return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    source = Path(directory) / "test.c"
    exe = source.with_suffix("")
    source.write_text(test)
    subprocess.run(["clang", "-D_DARWIN_C_SOURCE", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                    str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
