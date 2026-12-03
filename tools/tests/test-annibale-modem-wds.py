#!/usr/bin/env python3
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
ANN = ROOT / "xnu/files/bsd/dev/annibale"
QMI = (ANN / "annibale_qmi.c").read_text()
get16 = QMI[QMI.index("static inline uint16_t get_16("):QMI.index("static inline uint32_t get_32(")]
find_tlv = QMI[QMI.index("const uint8_t *\nannibale_qmi_find_tlv("):QMI.index("bool\nannibale_qmi_check_result(")]
SVC = (ANN / "annibale_modem_svc.inc").read_text()
result_check = SVC[SVC.index("static bool\nsvc_qmi_read_result("):SVC.index("static void\nmodem_dms_handle_rx(")]

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { SLOT_UIM, SLOT_DMS, SLOT_NAS, SLOT_WDS, SLOT_VOICE, SLOT_WMS, SLOT_LOC, SLOT_COUNT };
enum {
    QMI_UIM_EVENT_REG = 1, QMI_UIM_GET_SLOTS_STATUS, QMI_UIM_GET_CARD_STATUS,
    QMI_DMS_GET_OPERATING_MODE, QMI_NAS_GET_SERVING_SYSTEM, QMI_NAS_GET_SIG_INFO,
    QMI_WDS_START_NET_IF, QMI_WDS_GET_RUNTIME_SETTINGS, QMI_WDS_STOP_NET_IF,
    QMI_WMS_EVENT_REPORT, QMI_LOC_GET_SUPPORTED_MSGS, QMI_LOC_GET_SUPPORTED_FIELDS,
    QMI_LOC_INFORM_CLIENT_REV, QMI_LOC_START
};
static struct qmi_svc_slot { bool online, queried; uint16_t next_txn; } qmi_slots[SLOT_COUNT];
static struct { uint32_t reg_state; } modem_status = { 1 };
static uint16_t modem_uim_extended_txn;
static uint32_t modem_uim_extended_arg, modem_no_wds_arg;
static uint32_t modem_bb_arg, wds_pkt_handle, modem_tick, dms_retry_at_tick, loc_stop_tick;
static uint16_t wds_pending_txn, wds_pending_message;
static uint64_t wds_pending_deadline, now;
static bool wds_data_wanted = true, loc_reg_ok, loc_probe_started;
static const uint8_t loc_start_tlvs[] = { 0 };
static uint16_t sent[8];
static unsigned sent_count, nas_count;

#define NSEC_PER_SEC 1000000000u
static uint64_t mach_absolute_time(void) { return now; }
static void clock_interval_to_deadline(unsigned interval, unsigned scale, uint64_t *deadline)
{
    *deadline = now + (uint64_t)interval * scale;
}

static int modem_qmi_send(unsigned slot, uint16_t message, const void *tlvs, uint16_t len)
{
    (void)tlvs;
    (void)len;
    if (slot == SLOT_NAS) {
        assert(message == QMI_NAS_GET_SERVING_SYSTEM || message == QMI_NAS_GET_SIG_INFO);
        nas_count++;
        return 0;
    }
    assert(slot == SLOT_WDS && sent_count < 8);
    qmi_slots[slot].next_txn++;
    sent[sent_count++] = message;
    return 0;
}

''' + get16 + find_tlv + result_check + r'''
#include "annibale_modem_poll.inc"

int main(void)
{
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
    puts("PASS: standalone WDS default and boot suppression");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    source = Path(directory) / "test.c"
    exe = source.with_suffix("")
    source.write_text(HARNESS)
    subprocess.run(["clang", "-Wall", "-Wextra", "-Werror", "-I", str(ANN), str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
