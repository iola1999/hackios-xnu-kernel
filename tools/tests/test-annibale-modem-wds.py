#!/usr/bin/env python3
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
ANN = ROOT / "xnu/files/bsd/dev/annibale"
QMI = (ANN / "annibale_qmi.c").read_text()
get16 = QMI[QMI.index("static inline uint16_t get_16("):QMI.index("static inline uint32_t get_32(")]
get32 = QMI[QMI.index("static inline uint32_t get_32("):].splitlines()[0] + "\n"
runtime = QMI[QMI.index("bool\nannibale_qmi_wds_parse_runtime("):]
modem = (ANN / "annibale_modem.c").read_text()
state_enum = modem[modem.index("enum annibale_modem_state_enum {"):modem.index("struct annibale_modem_status {")]
wds_constants = "\n".join(line for line in modem.splitlines() if line.startswith("#define QMI_WDS_"))
wds_start = modem.index("\tcase SLOT_WDS: {")
wds_case = modem[wds_start:modem.index("\tcase SLOT_VOICE:", wds_start)]
server_cb = modem[modem.index("static void\nmodem_qmi_server_cb("):modem.index("static void\nmodem_open_qmi_clients(")]
find_tlv = QMI[QMI.index("const uint8_t *\nannibale_qmi_find_tlv("):QMI.index("bool\nannibale_qmi_check_result(")]
SVC = (ANN / "annibale_modem_svc.inc").read_text()
result_check = SVC[SVC.index("static bool\nsvc_qmi_read_result("):SVC.index("static void\nmodem_dms_handle_rx(")]

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

''' + state_enum + wds_constants + r'''

enum { SLOT_UIM, SLOT_DMS, SLOT_NAS, SLOT_WDS, SLOT_VOICE, SLOT_WMS, SLOT_LOC, SLOT_COUNT };
enum {
    QMI_UIM_EVENT_REG = 1, QMI_UIM_GET_SLOTS_STATUS, QMI_UIM_GET_CARD_STATUS,
    QMI_DMS_GET_OPERATING_MODE, QMI_NAS_GET_SERVING_SYSTEM, QMI_NAS_GET_SIG_INFO,
    QMI_WMS_EVENT_REPORT, QMI_LOC_GET_SUPPORTED_MSGS, QMI_LOC_GET_SUPPORTED_FIELDS,
    QMI_LOC_INFORM_CLIENT_REV, QMI_LOC_START
};
static struct qmi_svc_slot { bool online, queried; uint16_t next_txn; uint32_t node, port; } qmi_slots[SLOT_COUNT];
static struct { uint32_t reg_state, ipv4_addr, ipv4_gw, ipv4_dns1, ipv4_dns2, mtu, state, sim_state, call_state; }
    modem_status = { .reg_state = 1, .state = MODEM_STATE_REGISTERED };
static unsigned sync_count, ipa_count, modem_lock;
static uint32_t ipa_ip, ipa_mask;
static void modem_sync_sysctls(void) { assert(modem_lock == 1); sync_count++; }
static void lck_mtx_lock(unsigned *lock) { assert(*lock == 0); *lock = 1; }
static void lck_mtx_unlock(unsigned *lock) { assert(*lock == 1); *lock = 0; }
static void modem_nas_forget_endpoint(void) { assert(0); }
static void modem_wms_forget_sends(void) { assert(0); }
static void modem_nas_trace_service(unsigned slot, bool arrived, uint32_t node, uint32_t port)
{
    (void)slot; (void)arrived; (void)node; (void)port;
    assert(modem_lock);
}
#define QRTR_NODE_MPSS 0u
static void annibale_ipa_configure_v4(uint32_t ip, uint32_t gw, uint32_t mask,
    uint32_t dns1, uint32_t dns2, uint32_t mtu)
{
    assert(modem_lock == 0);
    assert(gw == modem_status.ipv4_gw && dns1 == modem_status.ipv4_dns1 &&
           dns2 == modem_status.ipv4_dns2 && mtu == modem_status.mtu);
    ipa_count++;
    ipa_ip = ip;
    ipa_mask = mask;
}
static uint16_t modem_uim_extended_txn;
static uint32_t modem_uim_extended_arg, modem_no_wds_arg;
static uint32_t modem_bb_arg, wds_pkt_handle, modem_tick, dms_retry_at_tick, loc_stop_tick;
static uint16_t wds_pending_txn, wds_pending_message;
static uint64_t wds_pending_deadline, now;
static bool wds_data_wanted = true, loc_reg_ok, loc_probe_started;
static const uint8_t loc_start_tlvs[] = { 0 };
static uint16_t sent[16];
static unsigned sent_count, nas_count;

#define NSEC_PER_SEC 1000000000u
static uint64_t mach_absolute_time(void) { return now; }
static void clock_interval_to_deadline(unsigned interval, unsigned scale, uint64_t *deadline)
{
    *deadline = now + (uint64_t)interval * scale;
}

static int modem_qmi_send(unsigned slot, uint16_t message, const void *tlvs, uint16_t len)
{
    if (message == QMI_WDS_START_NET_IF) {
        static const uint8_t expected[] = { 0x19, 1, 0, 4 };
        assert(len == sizeof(expected) && memcmp(tlvs, expected, len) == 0);
    } else if (message == QMI_WDS_GET_RUNTIME_SETTINGS) {
        /* DNS, IPv4 address, gateway and MTU: QmiWdsRequestedSettings bits 4, 8, 9, 13. */
        static const uint8_t expected[] = { 0x10, 4, 0, 0x10, 0x23, 0, 0 };
        assert(len == sizeof(expected) && memcmp(tlvs, expected, len) == 0);
    } else if (message == QMI_WDS_STOP_NET_IF) {
        static const uint8_t expected[] = { 1, 4, 0, 42, 0, 0, 0 };
        assert(len == sizeof(expected) && memcmp(tlvs, expected, len) == 0);
    }
    if (slot == SLOT_NAS) {
        assert(message == QMI_NAS_GET_SERVING_SYSTEM || message == QMI_NAS_GET_SIG_INFO);
        nas_count++;
        return 0;
    }
    assert(slot == SLOT_WDS && sent_count < sizeof(sent) / sizeof(sent[0]));
    qmi_slots[slot].next_txn++;
    sent[sent_count++] = message;
    return 0;
}

''' + get16 + get32 + find_tlv + result_check + runtime + r'''
#include "annibale_modem_poll.inc"

static void receive_wds(uint32_t from_node, uint32_t from_port, uint16_t txn_id,
    uint16_t msg_id, const uint8_t *tlvs, uint16_t tlv_len)
{
    uint8_t qmi_flags = 0x02;
    modem_lock = 1;
    switch (SLOT_WDS) {
''' + wds_case + r'''
    }
    lck_mtx_unlock(&modem_lock);
}

''' + server_cb + r'''

static void check_endpoint(void)
{
    static const uint8_t start_ok[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 42, 0, 0, 0 };
    static const uint8_t settings[] = { 2, 4, 0, 0, 0, 0, 0, 0x1e, 4, 0, 8, 2, 0, 192 };
    void *ctx = (void *)(uintptr_t)SLOT_WDS;
    struct qmi_svc_slot *slot = &qmi_slots[SLOT_WDS];
    /* Cover a new port before DEL_SERVER, and DEL_SERVER with subsequent same-port readvertisement. */
    for (unsigned remove = 0; remove < 2; remove++) {
        unsigned first = 7 + 2 * remove, next = remove ? first : first + 1;
        modem_qmi_server_cb(ctx, true, 1, 1, 1, QRTR_NODE_MPSS, first);
        unsigned previous = ipa_count;
        modem_wds_poll();
        assert(sent_count != 0 && sent[sent_count - 1] == QMI_WDS_START_NET_IF);
        receive_wds(0, first, wds_pending_txn, QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
        modem_wds_poll();
        assert(sent[sent_count - 1] == QMI_WDS_GET_RUNTIME_SETTINGS);
        receive_wds(0, first, wds_pending_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
        assert(ipa_count == previous + 1 && ipa_ip == 0xc0000208 && wds_pkt_handle == 42);
        modem_qmi_server_cb(ctx, true, 1, 1, 1, QRTR_NODE_MPSS, first);
        assert(ipa_count == previous + 1 && wds_pkt_handle == 42);
        slot->queried = false;
        modem_wds_poll();
        uint16_t stale_txn = wds_pending_txn;
        assert(stale_txn != 0 && wds_pending_deadline != 0);
        modem_qmi_server_cb(ctx, !remove, 1, 1, 1, QRTR_NODE_MPSS, next);
        assert(wds_pkt_handle == 0 && wds_pending_txn == 0);
        assert(ipa_ip == 0 && ipa_count == previous + 2 && modem_status.ipv4_addr == 0);
        assert(modem_status.state == MODEM_STATE_REGISTERED && wds_pending_deadline == 0);
        if (remove) {
            assert(!slot->online);
            modem_qmi_server_cb(ctx, true, 1, 1, 1, QRTR_NODE_MPSS, next);
        } else {
            modem_qmi_server_cb(ctx, false, 1, 1, 1, QRTR_NODE_MPSS, first);
        }
        assert(slot->online && slot->port == next && ipa_count == previous + 2);
        wds_data_wanted = false;
        unsigned count = sent_count;
        modem_wds_poll();
        assert(sent_count == count); /* No Stop with the old endpoint's handle. */
        wds_data_wanted = true;
        modem_wds_poll();
        assert(sent_count == count + 1 && sent[count] == QMI_WDS_START_NET_IF);
        receive_wds(0, first, stale_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
        assert(ipa_ip == 0 && ipa_count == previous + 2);
        receive_wds(0, next, wds_pending_txn, QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
        modem_wds_poll();
        uint16_t new_txn = wds_pending_txn;
        assert(new_txn != 0 && new_txn != stale_txn);
        receive_wds(0, first, stale_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
        assert(wds_pending_txn == new_txn && ipa_ip == 0);
        receive_wds(0, next, new_txn, QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
        assert(ipa_ip == 0xc0000208 && ipa_count == previous + 3);
    }
}

static void check_runtime(void)
{
    static const uint8_t result_only[] = { 2, 4, 0, 0, 0, 0, 0 };
    static const uint8_t zero_ip[] = { 2, 4, 0, 0, 0, 0, 0, 0x1e, 4, 0, 0, 0, 0, 0 };
    static const uint8_t wide_ip[] = { 2, 4, 0, 0, 0, 0, 0, 0x1e, 5, 0, 8, 2, 0, 192, 0 };
    static const uint8_t valid[] = {
        2, 4, 0, 0, 0, 0, 0,
        0x1e, 4, 0, 8, 2, 0, 192,
        0x20, 4, 0, 1, 2, 0, 192,
        0x21, 4, 0, 0, 255, 255, 255,
        0x15, 4, 0, 53, 100, 51, 198,
        0x29, 4, 0, 0x78, 5, 0, 0,
    };
    static const uint8_t start_ok[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 42, 0, 0, 0 };
    const struct { const uint8_t *tlvs; uint16_t size; } invalid[] = {
        { result_only, sizeof(result_only) }, { zero_ip, sizeof(zero_ip) }, { wide_ip, sizeof(wide_ip) },
    };
    struct qmi_svc_slot *slot = &qmi_slots[SLOT_WDS];
    *slot = (struct qmi_svc_slot){ .online = true, .port = 7 };
    modem_no_wds_arg = 0;
    wds_data_wanted = true;
    wds_pkt_handle = 0;
    sent_count = 0;
    modem_wds_poll();
    assert(sent[0] == QMI_WDS_START_NET_IF && wds_pending_txn == 1);
    receive_wds(0, 7, 1, QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
    assert(ipa_count == 0 && wds_pkt_handle == 42);
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        slot->queried = false; /* Explicit poll/data_up re-arms the runtime query. */
        modem_wds_poll();
        assert(sent[i + 1] == QMI_WDS_GET_RUNTIME_SETTINGS && wds_pending_txn == i + 2);
        receive_wds(0, 7, wds_pending_txn, QMI_WDS_GET_RUNTIME_SETTINGS, invalid[i].tlvs, invalid[i].size);
        assert(ipa_count == 0 && sync_count == 0 && modem_status.state == MODEM_STATE_REGISTERED);
        assert(wds_pkt_handle == 42 && wds_pending_txn == 0);
    }

    slot->queried = false;
    modem_wds_poll();
    assert(sent[4] == QMI_WDS_GET_RUNTIME_SETTINGS && wds_pending_txn == 5);
    receive_wds(0, 8, 5, QMI_WDS_GET_RUNTIME_SETTINGS, valid, sizeof(valid));
    assert(wds_pending_txn == 5 && ipa_count == 0);
    receive_wds(0, 7, 5, QMI_WDS_GET_RUNTIME_SETTINGS, valid, sizeof(valid));
    assert(ipa_count == 1 && sync_count == 1 && modem_status.state == MODEM_STATE_DATA_CONNECTED);
    assert(modem_status.ipv4_addr == 0xc0000208 && ipa_ip == 0xc0000208 && ipa_mask == 0xffffff00);
    assert(modem_status.ipv4_gw == 0xc0000201 && modem_status.ipv4_dns1 == 0xc6336435);
    assert(modem_status.ipv4_dns2 == 0 && modem_status.mtu == 1400);

    wds_data_wanted = false;
    slot->queried = false; /* data_down retains and uses the Start handle. */
    modem_wds_poll();
    assert(sent[5] == QMI_WDS_STOP_NET_IF && wds_pending_txn == 6);
    receive_wds(0, 7, 6, QMI_WDS_STOP_NET_IF, result_only, sizeof(result_only));
    assert(wds_pkt_handle == 0 && ipa_count == 2 && sync_count == 2 && ipa_ip == 0);
    assert(modem_status.ipv4_addr == 0 && modem_status.ipv4_gw == 0 && modem_status.ipv4_dns1 == 0);
    assert(modem_status.state == MODEM_STATE_REGISTERED);

    wds_data_wanted = true;
    modem_wds_poll();
    assert(sent[6] == QMI_WDS_START_NET_IF && wds_pending_txn == 7);
    receive_wds(0, 7, 7, QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
    modem_wds_poll();
    assert(sent[7] == QMI_WDS_GET_RUNTIME_SETTINGS && wds_pending_txn == 8);
    receive_wds(0, 7, 8, QMI_WDS_GET_RUNTIME_SETTINGS, zero_ip, sizeof(zero_ip));
    assert(ipa_count == 2 && wds_pkt_handle == 42 && wds_pending_txn == 0);
    modem_status.reg_state = 0;
    wds_data_wanted = false;
    slot->queried = false;
    modem_wds_poll();
    assert(sent[8] == QMI_WDS_STOP_NET_IF && wds_pending_txn == 9);
    receive_wds(0, 7, 9, QMI_WDS_STOP_NET_IF, result_only, sizeof(result_only));
    assert(wds_pkt_handle == 0 && ipa_count == 3 && ipa_ip == 0);
    assert(modem_status.state == MODEM_STATE_QMI_READY);
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "endpoint") == 0) {
        check_endpoint();
        puts("PASS: WDS endpoint replacement and withdrawal");
        return 0;
    }
    static const uint8_t start_success[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 42, 0, 0, 0 };
    static const uint8_t start_failure[] = { 2, 4, 0, 1, 0, 14, 0 };
    static const uint8_t settings_success[] = { 2, 4, 0, 0, 0, 0, 0 };

    qmi_slots[SLOT_WDS].online = true;
    modem_qmi_poll_services();
    assert(sent_count == 1 && sent[0] == QMI_WDS_START_NET_IF);
    assert(wds_pending_txn == 1 && wds_pkt_handle == 0);
    modem_wds_receive(0x04, 1, QMI_WDS_START_NET_IF, start_success, sizeof(start_success));
    modem_wds_receive(0x02, 2, QMI_WDS_START_NET_IF, start_success, sizeof(start_success));
    modem_wds_receive(0x02, 1, QMI_WDS_START_NET_IF, settings_success, sizeof(settings_success));
    assert(!modem_wds_receive(0x02, 1, QMI_WDS_GET_RUNTIME_SETTINGS, settings_success, sizeof(settings_success)));
    qmi_slots[SLOT_WDS].queried = false;
    modem_qmi_poll_services();
    assert(sent_count == 1 && wds_pending_txn == 1 && wds_pkt_handle == 0);

    modem_wds_receive(0x02, 1, QMI_WDS_START_NET_IF, start_failure, sizeof(start_failure));
    assert(wds_pending_txn == 0 && wds_pkt_handle == 0);
    modem_qmi_poll_services();
    assert(sent_count == 2 && sent[1] == QMI_WDS_START_NET_IF);

    modem_wds_receive(0x02, 2, QMI_WDS_START_NET_IF, start_success, sizeof(start_success));
    assert(wds_pkt_handle == 42 && wds_pending_txn == 0);
    modem_qmi_poll_services();
    assert(sent_count == 3 && sent[2] == QMI_WDS_GET_RUNTIME_SETTINGS && wds_pending_txn == 3);
    now = wds_pending_deadline;
    modem_qmi_poll_services();
    assert(wds_pkt_handle == 42 && wds_pending_txn == 0 && sent_count == 3);
    modem_qmi_poll_services();
    assert(sent_count == 3);
    qmi_slots[SLOT_WDS].queried = false;
    modem_qmi_poll_services();
    assert(sent_count == 4 && sent[3] == QMI_WDS_GET_RUNTIME_SETTINGS);
    assert(!modem_wds_receive(0x02, 3, QMI_WDS_GET_RUNTIME_SETTINGS, settings_success, sizeof(settings_success)));
    assert(modem_wds_receive(0x02, 4, QMI_WDS_GET_RUNTIME_SETTINGS, settings_success, sizeof(settings_success)) ==
           QMI_WDS_GET_RUNTIME_SETTINGS);
    assert(!modem_wds_receive(0x02, 4, QMI_WDS_GET_RUNTIME_SETTINGS, settings_success, sizeof(settings_success)));

    wds_data_wanted = false;
    qmi_slots[SLOT_WDS].queried = false;
    modem_qmi_poll_services();
    assert(sent_count == 5 && sent[4] == QMI_WDS_STOP_NET_IF && wds_pkt_handle == 42);
    now = wds_pending_deadline;
    modem_qmi_poll_services();
    assert(wds_pending_txn == 5 && wds_pkt_handle == 42 && sent_count == 5);
    wds_data_wanted = true;
    qmi_slots[SLOT_WDS].queried = false;
    modem_qmi_poll_services();
    assert(sent_count == 5);
    assert(modem_wds_receive(0x02, 5, QMI_WDS_STOP_NET_IF, settings_success, sizeof(settings_success)) ==
           QMI_WDS_STOP_NET_IF);
    assert(wds_pkt_handle == 0);

    wds_data_wanted = true;
    qmi_slots[SLOT_WDS].queried = false;
    modem_qmi_poll_services();
    assert(sent_count == 6 && sent[5] == QMI_WDS_START_NET_IF);
    now = wds_pending_deadline;
    qmi_slots[SLOT_WDS].queried = false;
    modem_qmi_poll_services();
    assert(wds_pending_txn == 6 && sent_count == 6);
    wds_data_wanted = false;
    modem_wds_receive(0x02, 6, QMI_WDS_START_NET_IF, start_success, sizeof(start_success));
    modem_qmi_poll_services();
    assert(sent_count == 7 && sent[6] == QMI_WDS_STOP_NET_IF && wds_pkt_handle == 42);
    assert(modem_wds_receive(0x02, 7, QMI_WDS_STOP_NET_IF, settings_success, sizeof(settings_success)) ==
           QMI_WDS_STOP_NET_IF && wds_pkt_handle == 0);

    modem_bb_arg = 1;
    wds_data_wanted = true;
    qmi_slots[SLOT_WDS].queried = false;
    modem_qmi_poll_services();
    assert(sent_count == 7);

    /* Boot-selected WDS suppression survives generic polls and data preference changes. */
    modem_bb_arg = 0;
    modem_no_wds_arg = 1;
    qmi_slots[SLOT_NAS].online = true;
    modem_qmi_poll_services();
    assert(nas_count == 2 && sent_count == 7 && !wds_pending_txn);
    wds_pkt_handle = 42;
    modem_qmi_poll_services();
    assert(sent_count == 7); /* Runtime settings. */
    wds_data_wanted = false;
    qmi_slots[SLOT_WDS].queried = false;
    qmi_slots[SLOT_NAS].queried = false;
    modem_qmi_poll_services();
    assert(nas_count == 4 && sent_count == 7); /* Stop. */
    check_runtime();
    puts("PASS: standalone WDS lifecycle, IPv4 publication and boot suppression");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    source = Path(directory) / "test.c"
    exe = source.with_suffix("")
    source.write_text(HARNESS)
    subprocess.run(["clang", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-I", str(ANN), str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe), *sys.argv[1:]], check=True)
