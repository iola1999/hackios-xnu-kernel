#!/usr/bin/env python3
"""Exercise the production NAS send, QRTR server and NAS receive dispatch."""
from pathlib import Path
import subprocess
import tempfile

ann = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale"
modem = (ann / "annibale_modem.c").read_text()
codec = (ann / "annibale_qmi.c").read_text()
svc = (ann / "annibale_modem_svc.inc").read_text()
voice = (ann / "annibale_modem_voice.inc").read_text()
dev = (ann / "annibale_modem_dev.inc").read_text()
poll = (ann / "annibale_modem_poll.inc").read_text()
ssr = (ann / "annibale_modem_ssr.inc").read_text()


def section(text, first, last):
    start = text.index(first)
    return text[start:text.index(last, start)]


rx = section(modem, "static void\nmodem_qmi_rx_cb(", "static void\nmodem_qmi_server_cb(")
# Only omit the unrelated service branches; retain framing, lock and UIM/NAS dispatch.
rx = (rx[:rx.index("\tcase SLOT_DMS:")] + section(rx, "\tcase SLOT_DMS:", "\tcase SLOT_WDS:")
      + rx[rx.rindex("\t}\n\tbool clear_wds_ipv4"):])
production = (
    section(codec, "static inline void put_16(", "static inline uint32_t get_32(")
    + section(codec, "size_t\nannibale_qmi_encode_msg(", "\nbool\n")
    + section(codec, "bool\nannibale_qmi_nas_parse_serving(", "/* WDS")
    + section(svc, "static struct {\n\tuint8_t  dms_mode, uim_card,", '#include "annibale_modem_uim.inc"')
    + section(voice, "static int modem_voice_call_id", "static void\nmodem_voice_handle_rx(")
    + '#include "annibale_modem_uim.inc"\n'
    + """static bool modem_nas_trace_enabled(void);
static int modem_qmi_send(unsigned, uint16_t, const void *, uint16_t);
static int modem_uim_query_status(void);
"""
    + (ann / "annibale_modem_pin.inc").read_text()
    + '#include "annibale_modem_trace.inc"\n'
    + 'static void modem_wds_diag_sent(unsigned slot, uint16_t msg) { (void)slot; (void)msg; }\n'
    + 'static void modem_wds_diag_dms_mode(bool online) { (void)online; }\n'
    + (ann / "annibale_modem_send.inc").read_text()
    + 'static void modem_wds_diag_nas(unsigned node, bool reply, uint8_t reg) { (void)node; (void)reply; (void)reg; }\n'
    + (ann / "annibale_modem_nas.inc").read_text()
    + section(poll, "#define UIM_EVENT_ATTEMPTS", "#define WDS_RESPONSE_SECONDS")
    + section(poll, "#define WDS_RESPONSE_SECONDS", "static void\nmodem_uim_change_endpoint(")
    + section(poll, "static void\nmodem_uim_apply_status(", "static void\nmodem_wds_log_start_failure(")
    + section(poll, "static void\nmodem_wds_poll(", "#endif")
    + '#include "annibale_modem_uim_config.inc"\n'
    + '#include "annibale-modem-nas-subscription.fixture.c"\n'
    + rx
    + 'static void modem_wds_diag_cancel(const char *status) { (void)status; }\n'
    + section(modem, "static void\nmodem_qmi_server_cb(", "static void\nmodem_open_qmi_clients(")
    + section(ssr, "static void\nmodem_ssr_forget_clients(", "static void\nmodem_ssr_handle_crash(")
    + section(dev, "static int\nmodem_dev_ioctl(", "static const struct cdevsw")
)

preface = r'''
#include "annibale-modem-nas-sysctl.fixture.h"
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
static bool modem_wds_route_clear(void) { return false; }
static int modem_wds_route_start(uint32_t destination) { (void)destination; return ENOTSUP; }

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/fcntl.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#define strlcpy(dst, src, size) snprintf(dst, size, "%s", src)
enum { SLOT_UIM, SLOT_NAS, SLOT_WDS, SLOT_VOICE, SLOT_WMS, SLOT_DMS, SLOT_LOC, SLOT_COUNT, QRTR_NODE_MPSS = 0 };
''' + section(modem, "enum annibale_modem_state_enum {", "/* ---- Sysctls") + r'''
enum { QMI_NAS_GET_SERVING_SYSTEM = 0x24, QMI_NAS_GET_SIGNAL_STRENGTH = 0x20,
       QMI_NAS_GET_SYSTEM_INFO = 0x4d, QMI_NAS_GET_SIG_INFO = 0x4f, QMI_NAS_SIG_INFO_IND = 0x51,
       QMI_WDS_START_NET_IF = 0x20, QMI_WDS_STOP_NET_IF = 0x21, QMI_WDS_GET_RUNTIME_SETTINGS = 0x2d,
       QMI_UIM_VERIFY_PIN = 0x26, QMI_UIM_GET_CARD_STATUS = 0x2f, QMI_UIM_GET_SLOTS_STATUS = 0x47,
       QMI_UIM_EVENT_REG = 0x2e, QMI_UIM_GET_CONFIGURATION = 0x3a,
       QMI_WMS_RAW_SEND = 0x20, QMI_WMS_EVENT_REPORT = 0x01,
       QMI_DMS_GET_OPERATING_MODE = 0x2d, QMI_DMS_SET_OPERATING_MODE = 0x2e, QMI_LOC_GET_SUPPORTED_FIELDS = 0x1f,
       QMI_LOC_INFORM_CLIENT_REV = 0x20, QMI_LOC_GET_SUPPORTED_MSGS = 0x1e,
       QMI_LOC_REG_EVENTS = 0x21, QMI_LOC_START = 0x22 };
struct qmi_svc_slot { uint32_t node, port; bool online, queried; uint16_t next_txn; void *qrtr_port; };
static struct qmi_svc_slot qmi_slots[SLOT_COUNT];
static struct annibale_modem_status modem_status;
static uint32_t modem_boot_arg, modem_no_wds_arg, modem_uim_config_arg, modem_wds_manual_arg;
static bool modem_uim_config_attempted;
static uint16_t modem_uim_config_txn;
static bool wds_data_wanted;
struct proc;
static uint16_t nas_serving_txn, wds_pending_txn, wds_pending_message;
static uint32_t wds_pkt_handle, modem_bb_arg, dms_retry_at_tick;
static uint32_t modem_tick, loc_stop_tick, modem_loc_probe_arg;
static const uint8_t loc_start_tlvs[] = {0};
static uint16_t dms_pending_txn, dms_pending_message;
static uint8_t dms_retry_count;
static void modem_format_loc_status(char *out, size_t cap, bool loc_reg, bool loc_fb);
static uint8_t rmtfs_callers[1];
static void rmtfs_diag_reset(void) {}
static bool rmtfs_diag_waiting_for_card(void) { return false; }
static void rmtfs_diag_first_card(uint16_t message) { (void)message; }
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
static void modem_wms_poll_events(void) { assert(!qmi_slots[SLOT_WMS].online); }
static void modem_wms_forget_endpoint(void) { assert(modem_lock); }
static void modem_uim_change_endpoint(bool was_online)
{
    (void)was_online;
    assert(modem_lock);
    modem_status.sim_state = 0;
}
static uint64_t ticks;
#define NSEC_PER_SEC 1000000000u
static void clock_interval_to_deadline(uint32_t sec, uint32_t scale, uint64_t *deadline)
{
    assert(modem_lock && scale == NSEC_PER_SEC);
    *deadline = ticks + sec * 8;
}
static uint64_t mach_absolute_time(void)
{
    assert(modem_lock);
    return ++ticks;
}
static unsigned published_reg, published_sim;
static char published_rat[8], published_operator[20], published_loc[128];
static void modem_sync_sysctls(void) {
    assert(modem_lock);
    published_reg = modem_status.reg_state;
    published_sim = modem_status.sim_state;
    memcpy(published_rat, modem_status.rat, sizeof(published_rat));
    memcpy(published_operator, modem_status.operator_name, sizeof(published_operator));
    modem_format_loc_status(published_loc, sizeof(published_loc), loc_reg_ok, loc_min_retried);
}
static unsigned dms_sends, dms_writes;
static unsigned sends, uim_sends, pin_sends, config_sends, system_sends, wds_sends;
static unsigned uim_event_sends;
static uint16_t last_uim_event_txn;
static int system_send_error;
static int config_send_error, enroll_send_error;
static int uim_card_send_error;
static int pin_send_error;
static unsigned effective_uid;
static unsigned kauth_cred_get(void) { return effective_uid; }
static int suser(unsigned uid, void *acflag)
{
    assert(!modem_lock && acflag == NULL);
    return uid ? EPERM : 0;
}
static int modem_voice_action(const struct annibale_modem_voice_cmd *cmd)
{
    (void)cmd;
    assert(0);
}
static int modem_sms_send(const struct annibale_modem_sms_cmd *cmd)
{
    (void)cmd;
    assert(0);
}
static int send_error;
static int qrtr_send(void *client, uint32_t node, uint32_t port, const void *data, size_t size) {
    const uint8_t *p = data;
    assert(modem_lock);
    if (client == &wds_sends) {
        assert(node == QRTR_NODE_MPSS && port == qmi_slots[SLOT_WDS].port);
        const uint8_t start[] = {0x19, 1, 0, 4};
        assert(p[3] == QMI_WDS_START_NET_IF && size == 11 && !memcmp(p + 7, start, sizeof(start)));
        ++wds_sends;
        return 0;
    }
    if (client == &dms_sends) {
        assert(node == qmi_slots[SLOT_DMS].node && port == qmi_slots[SLOT_DMS].port);
        assert(p[0] == 0 && (p[1] | (p[2] << 8)) == qmi_slots[SLOT_DMS].next_txn);
        if (p[3] == QMI_DMS_GET_OPERATING_MODE) {
            assert(size == 7);
            ++dms_sends;
        } else {
            const uint8_t online[] = {1,1,0,0};
            assert(p[3] == QMI_DMS_SET_OPERATING_MODE && size == 11 && !memcmp(p+7, online, sizeof(online)));
            ++dms_writes;
        }
        return 0;
    }
    assert(client == &sends || client == &uim_sends);
    const struct qmi_svc_slot *endpoint = &qmi_slots[client == &sends ? SLOT_NAS : SLOT_UIM];
    assert(node == endpoint->node && port == endpoint->port);
    assert(p[0] == 0 && (p[1] | (p[2] << 8)) == endpoint->next_txn);
    if (client == &uim_sends && p[3] == 0x38) {
        const uint8_t activate[] = {1,2,0,0,1, 0x10,3,0,1,1,0x22};
        assert(p[4] == 0 && size == 7 + sizeof(activate) && !memcmp(p + 7, activate, sizeof(activate)));
        ++uim_sends;
        return enroll_send_error;
    }
    if (p[3] == QMI_NAS_GET_SYSTEM_INFO && client == &sends) {
        assert(size == 7 && p[4] == 0 && p[5] == 0 && p[6] == 0);
        system_sends++;
        return system_send_error;
    }
    if (p[3] == QMI_UIM_GET_CONFIGURATION && client == &uim_sends) {
        const uint8_t mask[] = {0x10, 4, 0, 5, 0, 0, 0};
        assert(size == 7 + sizeof(mask) && !memcmp(p + 7, mask, sizeof(mask)));
        config_sends++;
        return config_send_error;
    }
    if (p[3] == QMI_UIM_VERIFY_PIN && client == &uim_sends) {
        const uint8_t shape[] = { 1,2,0,0,0, 2,6,0,1,4 };
        assert(size == 21 && memcmp(p + 7, shape, sizeof(shape)) == 0);
        for (unsigned i = 17; i < size; i++) {
            assert(p[i] == ('0' + (i - 16)));
        }
        ++pin_sends;
        return pin_send_error;
    }
    if (client == &uim_sends && p[3] == QMI_UIM_EVENT_REG) {
        const uint8_t events[] = { 1,4,0,0x11,0,0,0 };
        assert(size == 14 && !memcmp(p + 7, events, sizeof(events)));
        ++uim_sends;
        ++uim_event_sends;
        last_uim_event_txn = endpoint->next_txn;
        return 0;
    }
    assert(size == 7);
    ++*(unsigned *)client;
    return client == &sends ? send_error : p[3] == QMI_UIM_GET_CARD_STATUS ? uim_card_send_error : 0;
}
static const struct { int (*send)(void *, uint32_t, uint32_t, const void *, size_t); } annibale_qrtr = { qrtr_send };
'''

cases = r'''
static const uint8_t serving[] = { 1, 6, 0, 1, 0, 0, 0, 1, 8 };
static const uint8_t success[] = { 2, 4, 0, 0, 0, 0, 0, 1, 6, 0, 1, 0, 0, 0, 1, 8 };
static void rx(uint32_t node, uint32_t port, uint8_t flags, uint16_t txn, uint16_t msg,
               const uint8_t *tlv, uint16_t len, bool trailing) {
    uint8_t frame[128] = {0};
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

static void test_uim_lifecycle(void);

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
    int error = message == QMI_UIM_GET_CARD_STATUS ? modem_uim_query_status() :
        modem_qmi_send(SLOT_UIM, message, NULL, 0);
    assert(error == 0);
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

#include "annibale-modem-nas-observation.fixture.c"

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

static struct annibale_modem_pin_status pin_status(void)
{
    struct annibale_modem_pin_status read = {0};
    assert(!modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_PIN_STATUS, (caddr_t)&read, FREAD, NULL));
    return read;
}

static int verify_pin(uint64_t observation, int flags, bool valid)
{
    struct annibale_modem_verify_pin req = {.observation = observation, .length = 4};
    for (unsigned i = 0; i < req.length; i++) {
        req.pin[i] = '1' + i;
    }
    if (!valid) {
        req.pin[0] = 0xff;
    }
    int error = modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_VERIFY_PIN, (caddr_t)&req, flags, NULL);
    const struct annibale_modem_verify_pin empty = {0};
    assert(!memcmp(&req, &empty, sizeof(req)));
    return error;
}

static void report_card_without_validity(uint16_t txn)
{
    uint8_t legacy[sizeof(card) - 5];
    memcpy(legacy, card, 39u);
    memcpy(legacy + 39u, card + 44u, 5u);
    uim_rx(0, 43, 2, txn, 0x2f, legacy, sizeof(legacy), false);
}

static void poll_services(void)
{
    lck_mtx_lock(&modem_lock);
    modem_qmi_poll_services();
    lck_mtx_unlock(&modem_lock);
}

static int request_data(void)
{
    uint32_t on = 1;
    return modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_DATA_CALL, (caddr_t)&on, FREAD, NULL);
}

static void test_pin(void)
{
    assert(sizeof(struct annibale_modem_verify_pin) == 24);
    assert(sizeof(struct annibale_modem_pin_status) == 16);
    unsigned mode = FREAD | FWRITE;
    assert(verify_pin(0, mode, true) == ENOTSUP);
    modem_pin_verify_arg = modem_no_wds_arg = 1;
    modem_boot_arg = 3;
    assert(!pin_sends);
    advertise(true, 0, 14);
    uim_server(true, 43);
    report_physical();
    card[10] = card[11] = 0;
    card[14] = card[15] = 0xff;
    card[26] = 2; /* PIN1 or UPIN required. */
    card[33] = 1; /* PIN1 enabled and unverified. */
    report_card();
    assert(pin_status().state == ANNIBALE_MODEM_PIN_UNAVAILABLE && !pin_sends);
    card[34] = 3; /* Nonzero synthetic retry budget. */
    card[43] = 0; /* Explicit unknown validity. */
    report_card();
    assert(pin_status().state == ANNIBALE_MODEM_PIN_UNAVAILABLE);
    card[43] = 1;
    card[48] = 1;
    report_card();
    assert(pin_status().state == ANNIBALE_MODEM_PIN_UNAVAILABLE);
    card[48] = 0;
    card[32] = 1; /* UPIN replaces PIN1. */
    report_card();
    assert(pin_status().state == ANNIBALE_MODEM_PIN_UNAVAILABLE);
    card[32] = 0;
    report_card_without_validity(send_uim(0x2f));
    struct annibale_modem_pin_status st = pin_status();
    assert(st.state == ANNIBALE_MODEM_PIN_ELIGIBLE && st.retries == 3 && st.observation);
    effective_uid = 1;
    assert(verify_pin(st.observation, mode, true) == EPERM);
    struct annibale_modem_pin_status denied = {0};
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_PIN_STATUS, (caddr_t)&denied, FREAD, NULL) == EPERM);
    effective_uid = 0;
    assert(verify_pin(st.observation, FREAD, true) == EBADF);
    assert(verify_pin(st.observation, mode, false) == EINVAL);
    uint64_t old = st.observation;
    report_card();
    assert(verify_pin(old, mode, true) == EAGAIN);
    assert(!pin_sends && !nas_trace.ready);
    uint8_t two_present[sizeof(physical) + 10u];
    memcpy(two_present, physical, sizeof(physical));
    two_present[8] += 10;
    two_present[10] = 2;
    memset(two_present + sizeof(physical), 0, 10);
    two_present[sizeof(physical)] = 2; /* Second card present, inactive. */
    uim_rx(0, 43, 2, send_uim(0x47), 0x47, two_present, sizeof(two_present), false);
    report_card();
    assert(pin_status().state == ANNIBALE_MODEM_PIN_UNAVAILABLE);
    report_physical();

    for (unsigned scenario = 0; scenario <= 10u; scenario++) {
        bool manual = scenario == 10u;
        if (manual) {
            modem_wds_manual_arg = 1;
            modem_no_wds_arg = 0;
            modem_nas_system_info_arg = 1;
            wds_refresh = WDS_REFRESH_UIM;
            report_physical();
            modem_qmi_server_cb((void *)(uintptr_t)SLOT_WDS, true, 1, 1, 0, QRTR_NODE_MPSS, 24);
            qmi_slots[SLOT_WDS].qrtr_port = &wds_sends;
            assert(request_data() == EAGAIN && !wds_data_wanted && !wds_sends);
        }
        modem_pin = (typeof(modem_pin)){0}; /* Independent test boots. */
        report_card();
        st = pin_status();
        assert(st.observation && st.retries == 3);
        if (scenario == 4u) {
            ticks += 128;
            assert(verify_pin(st.observation, mode, true) == EAGAIN);
            continue;
        }
        unsigned submitted = pin_sends, queried = sends;
        pin_send_error = scenario == 3u ? EIO : 0;
        assert(verify_pin(st.observation, mode, true) == pin_send_error);
        assert(pin_sends == submitted + 1u);
        assert(verify_pin(st.observation, mode, true) == EALREADY);
        if (pin_send_error) {
            assert(pin_status().state == ANNIBALE_MODEM_PIN_UNKNOWN);
            continue;
        }
        const uint8_t accepted[] = {2, 4, 0, 0, 0, 0, 0};
        const uint8_t rejected[] = {2, 4, 0, 1, 0, 1, 0};
        const uint8_t malformed[] = {2, 3, 0, 0, 0, 0, 0};
        uint16_t txn = modem_pin.txn;
        assert(txn && pin_status().state == ANNIBALE_MODEM_PIN_PENDING);
        uim_rx(0, 44, 2, txn, 0x26, accepted, sizeof(accepted), false);
        uim_rx(0, 43, 2, txn + 1, 0x26, accepted, sizeof(accepted), false);
        uim_rx(0, 43, 2, txn, 0x26, accepted, sizeof(accepted), true);
        assert(pin_status().state == ANNIBALE_MODEM_PIN_PENDING);
        if (scenario == 2u) {
            uim_server(false, 43);
            uim_server(true, 43);
            report_physical();
        } else if (scenario == 5u) {
            modem_ssr_forget_clients();
            report_physical();
        }
        if (scenario == 6u) {
            ticks += 128;
        }
        const uint8_t *result = scenario == 1u ? rejected : scenario == 7u ? malformed : accepted;
        uim_rx(0, 43, 2, txn, 0x26, result, sizeof(accepted), false);
        if (scenario != 0u && scenario < 8u) {
            assert(pin_status().state == (scenario == 1u ? ANNIBALE_MODEM_PIN_REJECTED : ANNIBALE_MODEM_PIN_UNKNOWN));
            assert(sends == queried);
            continue;
        }
        assert(pin_status().state == ANNIBALE_MODEM_PIN_ACCEPTED && sends == queried && !nas_trace.ready);
        uint16_t early_card = nas_trace.card_txn;
        assert(early_card);
        card[26] = 4; /* PIN accepted, personalization still initializing. */
        card[33] = 2;
        report_card_without_validity(early_card);
        assert(!nas_trace.ready && sends == queried && !nas_trace.card_txn);
        size_t notice_len = sizeof(card) - 17u;
        unsigned reads_before_ready = uim_sends;
        uim_rx(0, 43, 4, 0, 0x32, card + 7, notice_len, false);
        card[10] = card[11] = 0xff; /* GW is temporarily unassigned. */
        uim_rx(0, 43, 4, 0, 0x32, card + 7, notice_len, false);
        assert(uim_sends == reads_before_ready && !nas_trace.card_txn);
        card[10] = card[11] = 0;
        card[26] = 7;
        uim_rx(0, 43, 4, 0, 0x32, card + 7, notice_len, false);
        uint16_t current_card = nas_trace.card_txn;
        assert(current_card && early_card != current_card && uim_sends == reads_before_ready + 1u);
        assert(!nas_trace.ready && sends == queried);
        uim_rx(0, 43, 4, 0, 0x32, card + 7, notice_len, false);
        assert(nas_trace.card_txn == current_card && uim_sends == reads_before_ready + 1u);
        assert(!nas_trace.ready && sends == queried);
        if (scenario == 8u || scenario == 9u) {
            if (scenario == 8u) {
                card[10] = card[11] = 0xff;
                uim_rx(0, 43, 4, 0, 0x32, card + 7, notice_len, false);
                card[10] = card[11] = 0;
            } else {
                modem_ssr_forget_clients();
            }
            report_card_without_validity(current_card);
            assert(!nas_trace.ready && !nas_trace.card_txn && sends == queried);
            assert(verify_pin(st.observation, mode, true) == EALREADY);
            card[26] = 2;
            card[33] = 1;
            continue;
        }
        uim_rx(0, 43, 2, early_card, 0x2f, card, sizeof(card), false);
        assert(!nas_trace.ready && sends == queried);
        report_card_without_validity(current_card);
        if (manual) {
            assert(nas_trace.ready && wds_refresh == WDS_REFRESH_NAS && !qmi_slots[SLOT_NAS].queried);
            assert(!wds_sends && sends == queried && request_data() == EAGAIN);
            uint8_t searching[sizeof(success)];
            memcpy(searching, success, sizeof(searching));
            searching[10] = 2;
            qmi_slots[SLOT_UIM].queried = true;
            uint64_t ready = nas_trace.ready;
            poll_services();
            uint16_t first_nas = nas_serving_txn;
            assert(first_nas && qmi_slots[SLOT_NAS].queried);
            rx(0, 14, 2, first_nas, 0x24, searching, sizeof(searching), false);
            assert(!nas_serving_txn && modem_status.reg_state == 2 && qmi_slots[SLOT_NAS].queried);
            assert(system_sends == 1u);
            rx(0, 14, 4, 0, 0x24, serving, sizeof(serving), false);
            assert(nas_trace.ready == ready && modem_status.reg_state == 1 && !qmi_slots[SLOT_NAS].queried);
            poll_services();
            uint16_t superseded_nas = nas_serving_txn;
            assert(superseded_nas && superseded_nas != first_nas && qmi_slots[SLOT_NAS].queried);
            rx(0, 14, 4, 0, 0x24, serving, sizeof(serving), false);
            rx(0, 14, 2, superseded_nas, 0x24, success, sizeof(success), false);
            assert(!nas_serving_txn && nas_trace.ready == ready && !qmi_slots[SLOT_NAS].queried);
            assert(wds_refresh == WDS_REFRESH_NAS && request_data() == EAGAIN);
            poll_services();
            assert(nas_serving_txn && nas_serving_txn != superseded_nas);
            assert(request_data() == EAGAIN && !wds_data_wanted && !wds_sends);
        } else {
            assert(nas_trace.ready && sends == queried + 1u && nas_serving_txn != 0);
        }
        rx(0, 14, 2, nas_serving_txn, 0x24, success, sizeof(success), false);
        assert(modem_status.reg_state == 1);
        if (manual) {
            poll_services();
            assert(wds_refresh == WDS_REFRESH_NONE && !wds_data_wanted && !wds_sends);
            uim_rx(0, 43, 4, 0, 0x32, card + 7, notice_len, false);
            assert(nas_trace.ready && wds_refresh == WDS_REFRESH_NONE);
            assert(request_data() == 0 && wds_sends == 1 && wds_pending_message == QMI_WDS_START_NET_IF);
            card[10] = card[11] = 0xff;
            uim_rx(0, 43, 4, 0, 0x32, card + 7, notice_len, false);
            assert(!nas_trace.ready && wds_refresh == WDS_REFRESH_UIM && !wds_data_wanted);
            assert(wds_sends == 1 && request_data() == EAGAIN);
            card[10] = card[11] = 0;
        }
        card[26] = 2;
        card[33] = 1;
    }
    modem_nas_system_info_arg = modem_wds_manual_arg = 0;
    system_sends = 0;
    puts("PASS: one-shot PIN device authorization, eligibility, ACK correlation, READY and NAS");
}

static void test_config(void)
{
    modem_wds_manual_arg = 0;
    const uint8_t cfg[] = {2, 4, 0, 0, 0, 0, 0, 0x10, 1, 0, 1, 0x12, 1, 0, 0, 0xb0, 4, 0, 'h', 'i', 'd', 'e'};
    const uint8_t partial[] = {2, 4, 0, 0, 0, 0, 0, 0x12, 1, 0, 1};
    const uint8_t malformed[] = {2, 4, 0, 0, 0, 0, 0, 0x10, 1, 0, 0, 0x10, 1, 0, 1};
    const uint8_t fail[] = {2, 4, 0, 1, 0, 1, 0};
    const uint8_t odd_flag[] = {2, 4, 0, 0, 0, 0, 0, 0x10, 1, 0, 2};
    uim_server(true, 43);
    qmi_slots[SLOT_UIM].queried = true;
    lck_mtx_lock(&modem_lock);
    modem_uim_config_poll();
    assert(!config_sends && !modem_uim_config_txn);
    modem_uim_config_arg = 1;
    modem_no_wds_arg = 0;
    modem_uim_config_poll();
    assert(!config_sends);
    modem_no_wds_arg = modem_bb_arg = 1;
    modem_uim_config_poll();
    assert(!config_sends);
    modem_bb_arg = 0;
    qmi_slots[SLOT_UIM].queried = false;
    modem_uim_config_poll();
    assert(!config_sends);
    lck_mtx_unlock(&modem_lock);

    for (unsigned i = 0; i < 8; i++) {
        const uint8_t *body = i == 1 ? partial : i == 2 ? malformed : i == 3 ? fail : i == 7 ? odd_flag : cfg;
        uint16_t size = i == 1 ? sizeof(partial) : i == 2 ? sizeof(malformed) : i == 3 ? sizeof(fail) :
            i == 7 ? sizeof(odd_flag) : sizeof(cfg);
        modem_uim_config_attempted = false; /* Independent host boots. */
        modem_wds_manual_arg = i == 0;
        modem_no_wds_arg = i != 0;
        qmi_slots[SLOT_UIM].queried = true;
        config_send_error = i == 6 ? EIO : 0;
        lck_mtx_lock(&modem_lock);
        modem_uim_config_poll();
        modem_uim_config_poll();
        lck_mtx_unlock(&modem_lock);
        assert(config_sends == i + 1 && modem_uim_config_attempted);
        uint16_t txn = modem_uim_config_txn;
        if (i == 6) {
            assert(!txn);
            continue;
        }
        assert(txn);
        uim_rx(1, 43, 2, txn, 0x3a, body, size, false);
        uim_rx(0, 44, 2, txn, 0x3a, body, size, false);
        uim_rx(0, 43, 4, txn, 0x3a, body, size, false);
        uim_rx(0, 43, 2, txn, 0x3a, body, size, true);
        uim_rx(0, 43, 2, txn + 1, 0x3a, body, size, false);
        assert(modem_uim_config_txn == txn);
        if (i == 4) {
            uim_server(false, 43);
            uim_server(true, 43);
        } else if (i == 5) {
            modem_ssr_forget_clients();
        }
        uim_rx(0, 43, 2, txn, 0x3a, body, size, false);
        uim_rx(0, 43, 2, txn, 0x3a, body, size, false);
        assert(!modem_uim_config_txn);
        qmi_slots[SLOT_UIM].queried = true;
        lck_mtx_lock(&modem_lock);
        modem_uim_config_poll();
        lck_mtx_unlock(&modem_lock);
        assert(config_sends == i + 1);
    }
    puts("PASS: read-only UIM GET_CONFIGURATION, one-shot transport and reply matching");
}

static void test_system_info(void)
{
    const uint8_t searching[] = {2,4,0,0,0,0,0, 1,6,0,2,0,0,0,1,8};
    const uint8_t notice[] = {1,6,0,2,0,0,0,1,8};
    const uint8_t classified[83] = {
        2,4,0,0,0,0,0,
        [7] = 0x14, [8] = 3, [10] = 2, [11] = 2,
        [13] = 0x19, [14] = 29,
        [16] = 1, [17] = 3, [32] = 1, [33] = 2, [34] = 15,
        [36] = 's', [37] = 'e', [38] = 'c', [39] = 'r', [40] = 'e', [41] = 't',
        [45] = 0x4a, [46] = 3, [48] = 1, [49] = 3,
        [51] = 0x4b, [52] = 29, [54] = 1, [55] = 2, [70] = 1, [71] = 2, [72] = 7,
    };
    const uint8_t missing[] = {2,4,0,0,0,0,0, 0x4a,3,0,1,1,0};
    const uint8_t duplicate[] = {2,4,0,0,0,0,0, 0x14,3,0,2,2,0, 0x14,3,0,1,1,0};
    const uint8_t wrong_size[] = {2,4,0,0,0,0,0, 0x19,1,0,1};
    const uint8_t denied[] = {2,4,0,1,0,1,0};
    const uint8_t runt[] = {2,4,0,0,0,0,0, 0x4b,29,0,1,2};
    const uint8_t invalid_flags[39] = {2,4,0,0,0,0,0, 0x4b,29,0, 2,2, [26] = 0, [27] = 2, [28] = 29};
    uim_server(true, 43);
    advertise(true, 0, 17);
    report_physical();
    card[26] = 7;
    card[33] = 2;
    report_card();
    assert(nas_trace.ready);
    modem_nas_system_info_arg = 0;
    rx(0, 17, 2, send_qmi(0x24,0), 0x24, searching, sizeof(searching), false);
    assert(!system_sends);
    modem_nas_system_info_arg = 1;
    modem_no_wds_arg = 0;
    rx(0, 17, 2, send_qmi(0x24,0), 0x24, searching, sizeof(searching), false);
    assert(!system_sends);
    modem_no_wds_arg = 1;

    uim_rx(0, 43, 4, 0, 0x32, card + 7, sizeof(card) - 17, false);
    uint16_t early = send_qmi(0x24,0);
    report_card();
    assert(nas_trace.ready && !nas_trace.serving_ready);
    rx(0, 17, 2, early, 0x24, searching, sizeof(searching), false);
    rx(0, 17, 4, 0, 0x24, notice, sizeof(notice), false);
    uint16_t previous_interval = send_qmi(0x24,0);
    uim_rx(0, 43, 4, 0, 0x32, card + 7, sizeof(card) - 17, false);
    report_card();
    rx(0, 17, 2, previous_interval, 0x24, searching, sizeof(searching), false);
    assert(!system_sends);

    card[10] = card[11] = 0xff;
    card[14] = card[15] = 0;
    report_card();
    assert(nas_trace.role == 2);
    rx(0, 17, 2, send_qmi(0x24,0), 0x24, searching, sizeof(searching), false);
    assert(!system_sends);
    card[10] = card[11] = 0;
    card[14] = card[15] = 0xff;

    for (unsigned i = 0; i < 12; i++) {
        nas_trace.system_info_attempted = false; /* Independent fixture boots. */
        advertise(true, 0, 17);
        report_physical();
        report_card();
        assert(nas_trace.ready && nas_trace.role == 1 && !nas_trace.system_info_txn);
        uint16_t call = send_qmi(0x24,0);
        rx(0, 18, 2, call, 0x24, searching, sizeof(searching), false);
        rx(0, 17, 2, call + 1, 0x24, searching, sizeof(searching), false);
        assert(system_sends == i);
        system_send_error = i == 11 ? EIO : 0;
        rx(0, 17, 2, call, 0x24, searching, sizeof(searching), false);
        assert(system_sends == i + 1 && modem_status.reg_state == 2);
        uint16_t read = nas_trace.system_info_txn;
        if (i == 11) {
            assert(!read);
            continue;
        }
        assert(read);
        rx(1, 17, 2, read, 0x4d, classified, sizeof(classified), false);
        rx(0, 18, 2, read, 0x4d, classified, sizeof(classified), false);
        rx(0, 17, 4, read, 0x4d, classified, sizeof(classified), false);
        rx(0, 17, 2, read, 0x4d, classified, sizeof(classified), true);
        rx(0, 17, 2, read + 1, 0x4d, classified, sizeof(classified), false);
        assert(nas_trace.system_info_txn == read);
        switch (i) {
        case 0: rx(0,17,2,read,0x4d,classified,sizeof(classified),false); break;
        case 1: rx(0,17,2,read,0x4d,missing,sizeof(missing),false); break;
        case 2: rx(0,17,2,read,0x4d,duplicate,sizeof(duplicate),false); break;
        case 3: rx(0,17,2,read,0x4d,wrong_size,sizeof(wrong_size),false); break;
        case 4: rx(0,17,2,read,0x4d,denied,sizeof(denied),false); break;
        case 5: rx(0,17,2,read,0x4d,runt,sizeof(runt),false); break;
        case 6: rx(0,17,2,read,0x4d,invalid_flags,sizeof(invalid_flags),false); break;
        case 7: uim_rx(0,43,4,0,0x32,card+7,sizeof(card)-17,false); break;
        case 8: advertise(false,0,17); advertise(true,0,17); break;
        case 9: modem_ssr_forget_clients(); break;
        case 10: ticks += 241; break;
        }
        rx(0,17,2,read,0x4d,classified,sizeof(classified),false);
        assert(!nas_trace.system_info_txn);
        report_physical();
        report_card();
        rx(0,17,2,send_qmi(0x24,0),0x24,searching,sizeof(searching),false);
        assert(system_sends == i + 1);
    }
    puts("PASS: one-shot NAS System Info, current primary READY and reply correlation");
}

static void dms_rx(unsigned node, unsigned port, uint8_t flags, uint16_t txn, uint16_t msg,
    const uint8_t *tlvs, uint16_t len, int bytes)
{
    uint8_t frame[64] = {0};
    size_t n = annibale_qmi_encode_msg(frame, sizeof(frame), flags, txn, msg, tlvs, len);
    assert(n && n < sizeof(frame));
    modem_qmi_rx_cb((void *)(uintptr_t)SLOT_DMS, node, port, frame, bytes < 0 ? n - 1 : n + bytes);
}

static uint16_t dms_get_mode(void)
{
    lck_mtx_lock(&modem_lock);
    assert(modem_qmi_send(SLOT_DMS, QMI_DMS_GET_OPERATING_MODE, NULL, 0) == 0);
    lck_mtx_unlock(&modem_lock);
    return qmi_slots[SLOT_DMS].next_txn;
}

static void test_dms_online(void)
{
    static const uint8_t failure[] = {2,4,0,1,0,48,0,1,1,0,0};
    static const uint8_t online[] = {2,4,0,0,0,0,0,1,1,0,0};
    modem_qmi_server_cb((void *)(uintptr_t)SLOT_DMS, true, 2, 1, 0, 0, 106);
    qmi_slots[SLOT_DMS].qrtr_port = &dms_sends;
    qmi_slots[SLOT_UIM].online = qmi_slots[SLOT_UIM].queried = true;
    uint16_t txn = dms_get_mode();
    dms_rx(0, 106, 2, txn, 0x2d, failure, 7, 0);
    assert(qmi_slots[SLOT_UIM].queried && "failed DMS response consumed UIM requery");
    txn = dms_get_mode();
    dms_rx(0, 106, 2, txn, 0x2d, failure, sizeof(failure), 0);
    assert(qmi_slots[SLOT_UIM].queried && "failed DMS response consumed UIM requery");
    txn = dms_get_mode();
    dms_rx(0, 107, 2, txn, 0x2d, online, sizeof(online), 0);
    dms_rx(1, 106, 2, txn, 0x2d, online, sizeof(online), 0);
    dms_rx(0, 106, 4, txn, 0x2d, online, sizeof(online), 0);
    dms_rx(0, 106, 2, txn + 1, 0x2d, online, sizeof(online), 0);
    dms_rx(0, 106, 2, txn, 0x2d, online, sizeof(online), -1);
    dms_rx(0, 106, 2, txn, 0x2d, online, sizeof(online), 1);
    dms_rx(0, 106, 2, txn, 0x2d, online, sizeof(online) - 1, 0);
    dms_rx(0, 106, 2, txn, 0x2d, online, 7, 0);
    assert(qmi_slots[SLOT_UIM].queried && dms_writes == 0);
    dms_rx(0, 106, 2, txn, 0x2d, online, sizeof(online), 0);
    assert(!qmi_slots[SLOT_UIM].queried);
    qmi_slots[SLOT_UIM].qrtr_port = &uim_sends;
    qmi_slots[SLOT_DMS].queried = true;
    unsigned previous_uim_sends = uim_sends;
    lck_mtx_lock(&modem_lock);
    modem_qmi_poll_services();
    modem_qmi_poll_services();
    lck_mtx_unlock(&modem_lock);
    assert(qmi_slots[SLOT_UIM].queried && uim_sends == previous_uim_sends + 3);
    dms_rx(0, 106, 2, dms_get_mode(), 0x2d, online, sizeof(online), 0);
    assert(qmi_slots[SLOT_UIM].queried);
    txn = dms_get_mode();
    modem_ssr_forget_clients();
    qmi_slots[SLOT_UIM].queried = true;
    dms_rx(0, 106, 2, txn, 0x2d, online, sizeof(online), 0);
    assert(qmi_slots[SLOT_UIM].queried);
    dms_rx(0, 106, 2, dms_get_mode(), 0x2d, online, sizeof(online), 0);
    assert(!qmi_slots[SLOT_UIM].queried && "SSR must allow new UIM requery");
    qmi_slots[SLOT_UIM].queried = true;
    txn = dms_get_mode();
    modem_qmi_server_cb((void *)(uintptr_t)SLOT_DMS, false, 2, 1, 0, 0, 106);
    dms_rx(0, 106, 2, txn, 0x2d, online, sizeof(online), 0);
    assert(qmi_slots[SLOT_UIM].queried);
    modem_qmi_server_cb((void *)(uintptr_t)SLOT_DMS, true, 2, 1, 0, 0, 107);
    dms_rx(0, 107, 2, txn, 0x2d, online, sizeof(online), 0);
    assert(qmi_slots[SLOT_UIM].queried);
    dms_rx(0, 107, 2, dms_get_mode(), 0x2d, online, sizeof(online), 0);
    assert(!qmi_slots[SLOT_UIM].queried);
    modem_qmi_server_cb((void *)(uintptr_t)SLOT_UIM, true, 0xb, 1, 0, 0, 43);
    modem_nas_trace_arg = 1;
    poll_services();
    assert(modem_nas_trace_dms_online() && nas_trace.card_after_dms_online &&
        "replacing UIM must not require a new DMS mode query");
    modem_nas_trace_arg = 0;
    qmi_slots[SLOT_UIM].queried = true;
    dms_rx(0, 107, 2, dms_get_mode(), 0x2d, online, sizeof(online), 0);
    assert(qmi_slots[SLOT_UIM].queried);
    qmi_slots[SLOT_UIM].queried = true;
    static const uint8_t offline[] = {2,4,0,0,0,0,0,1,1,0,5};
    qmi_slots[SLOT_DMS].queried = true;
    txn = dms_get_mode();
    dms_rx(0, 107, 2, txn, 0x2d, offline, sizeof(offline), 0);
    assert(dms_writes == 1);
    txn = qmi_slots[SLOT_DMS].next_txn;
    const unsigned get_count = dms_sends;
    modem_qmi_server_cb((void *)(uintptr_t)SLOT_DMS, true, 2, 1, 0, 0, 107);
    poll_services();
    assert(dms_sends == get_count && dms_pending_txn == txn);
    dms_rx(0, 107, 2, txn, 0x2d, online, sizeof(online), 0);
    assert(qmi_slots[SLOT_DMS].queried);
    dms_rx(0, 107, 2, txn, 0x2e, failure, 7, 0);
    assert(!qmi_slots[SLOT_DMS].queried && dms_retry_at_tick == modem_tick + 80);
    dms_rx(0, 107, 2, dms_get_mode(), 0x2d, online, sizeof(online), 0);
    assert(!qmi_slots[SLOT_UIM].queried && "returning online on the same port must refresh UIM");
    memset(qmi_slots, 0, sizeof(qmi_slots));
    uim_sends = 0;
    memset(&modem_status, 0, sizeof(modem_status));
}

static void test_radio_interface(void)
{
    static const uint8_t unknown[] = {1,6,0,1,0,0,0,1,0x7e};
    static const uint8_t mixed[] = {1,8,0,1,0,0,0,3,0x0c,0x08,0xff};
    static const uint8_t lte_and_td[] = {1,7,0,1,0,0,0,2,0x09,0x08};
    static const uint8_t invalid_td[] = {1,6,0,1,0,0,0,1,0x0b};
    static const uint8_t td[] = {1,6,0,1,0,0,0,1,0x09};
    static const uint8_t umts[] = {1,6,0,1,0,0,0,1,0x05};
    static const uint8_t gsm[] = {1,6,0,1,0,0,0,1,0x04};
    static const uint8_t no_radio[] = {1,6,0,2,0,0,0,1,0};
    static const uint8_t absent[] = {2,4,0,0,0,0,0};
    static const uint8_t empty_list[] = {1,5,0,2,0,0,0,0};
    static const uint8_t legacy_lte[] = {1,2,0,0xa5,8, 0x17,2,0,0x9c,0xff};
    static const uint8_t legacy_none[] = {1,2,0,0xa5,0};
    static const uint8_t legacy_unknown[] = {1,2,0,0xa5,0x7e};
    static const uint8_t modern_lte[] = {0x14,6,0,0xb0,0xf5,0x9c,0xff,0,0};
    static const uint8_t modern_nr_lte[] = {
        0x14,6,0,0xb0,0xf5,0x9c,0xff,0,0, 0x17,4,0,0xa6,0xff,0,0
    };
    static const uint8_t malformed_nr_lte[] = {
        0x14,6,0,0xb0,0xf5,0x9c,0xff,0,0, 0x17,2,0,0xa6,0xff
    };
    static const struct {
        uint16_t message;
        uint8_t flags;
        const uint8_t *payload;
        size_t size;
        const char *expected;
    } cases[] = {
#define RAT(sample, message, flags, text) {message, flags, sample, sizeof(sample), text}
        RAT(unknown,0x24,4,"Unknown"),
        RAT(mixed,0x24,4,"5G"),
        RAT(lte_and_td,0x24,4,"LTE"),
        RAT(invalid_td,0x24,4,"Unknown"),
        RAT(td,0x24,4,"3G"),
        RAT(umts,0x24,4,"3G"),
        RAT(gsm,0x24,4,"GSM"),
        RAT(absent,0x24,4,"GSM"),
        RAT(no_radio,0x24,4,"None"),
        RAT(umts,0x24,4,"3G"),
        RAT(empty_list,0x24,4,"None"),
        RAT(legacy_lte,0x20,2,"None"),
        RAT(absent,0x20,2,"None"),
        RAT(lte_and_td,0x24,4,"LTE"),
        RAT(modern_nr_lte,0x51,4,"LTE"),
        RAT(legacy_unknown,0x20,2,"LTE"),
        RAT(mixed,0x24,4,"5G"),
        RAT(modern_lte,0x4f,2,"5G"),
        RAT(malformed_nr_lte,0x51,4,"5G"),
        RAT(absent,0x51,4,"5G"),
        RAT(unknown,0x24,4,"Unknown"),
        RAT(legacy_none,0x20,2,"Unknown"),
        RAT(modern_nr_lte,0x51,4,"Unknown"),
#undef RAT
    };
    advertise(true, 0, 17);
    unsigned failures = 0;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        rx(0, 17, cases[i].flags, 1, cases[i].message, cases[i].payload, (uint16_t)cases[i].size, false);
        if (strcmp(published_rat, cases[i].expected)) {
            fprintf(stderr, "RAT case %u: expected %s, got %s\n", i, cases[i].expected, published_rat);
            failures++;
        }
    }
    assert(failures == 0);
    rx(0, 17, 2, 1, 0x20, legacy_lte, sizeof(legacy_lte), false);
    assert(modem_status.rsrp_dbm == -91 && modem_status.signal_bars == 3);
    rx(0, 17, 4, 1, 0x51, modern_nr_lte, sizeof(modern_nr_lte), false);
    assert(modem_status.rsrp_dbm == -90 && modem_status.signal_bars == 3);
    rx(0, 17, 4, 1, 0x51, malformed_nr_lte, sizeof(malformed_nr_lte), false);
    assert(modem_status.rsrp_dbm == -100 && modem_status.signal_bars == 2);
    rx(0, 17, 4, 1, 0x51, absent, sizeof(absent), false);
    assert(modem_status.rsrp_dbm == -100 && modem_status.signal_bars == 2);
    advertise(false, 0, 17);
    memset(&modem_status, 0, sizeof(modem_status));
}

int main(void) {
    test_radio_interface();
    test_dms_online();
    test_nas();
    test_trace();
    puts("PASS: production NAS send, endpoint callbacks, receive dispatch and MPSS trace");
    puts("PIN CASES");
    test_pin();
    test_config();
    test_system_info();
    test_uim_duplicate_announcement_reply();
    test_snapshot();
    test_uim_event_registration();
    test_mapping_order_worker();
    test_uim_loc_status_lifecycle();
    test_subscription_probe();
    test_subscription_card_change();
    test_subscription_nas_port_reuse();
    test_primary_gw_preflight();
}
'''

with tempfile.TemporaryDirectory() as directory:
    src = Path(directory) / "nas.c"
    exe = src.with_suffix("")
    src.write_text(preface + production + cases)
    subprocess.run(["clang", "-std=gnu11", "-D_DARWIN_C_SOURCE", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-I", str(ann), "-I", str(ann.parents[1]), "-I", str(Path(__file__).parent),
                    str(src), "-o", str(exe)], check=True)
    result = subprocess.run([str(exe)], capture_output=True, text=True)
    print(result.stdout, end="")
    if result.returncode != 0:
        print(result.stderr, end="")
        result.check_returncode()
    lines = result.stdout.split("PREFLIGHT end\n", 1)[0].splitlines()
    preflight_txn, = [line.split("=")[1] for line in lines if line.startswith("PREFLIGHT expected txn=")]
    assert [line for line in lines if "primary GW preflight txn=" in line] == [
        f"annibale-modem: QMI UIM primary GW preflight txn={preflight_txn} physical=1 logical=1 app=1 state=1"
    ]
    reordered = result.stdout.split("PREFLIGHT end\n", 1)[1].split("PREFLIGHT reorder end\n", 1)[0].splitlines()
    reorder_txns = [line.split("=")[1] for line in reordered if line.startswith("PREFLIGHT reordered txn=")]
    assert len(reorder_txns) == 2
    assert [line for line in reordered if "primary GW preflight txn=" in line] == [
        f"annibale-modem: QMI UIM primary GW preflight txn={txn} physical=1 logical=1 app=1 state=1"
        for txn in reorder_txns
    ]
    system = [line.rsplit("rat=", 1)[1] for line in result.stdout.splitlines()
              if line.startswith("annibale-modem: NAS system info rat=")]
    assert system == [
        "LTE service=2 true_service=2 domain=3 reject_domain=2 reject=15",
        "NR service=1 true_service=3 domain=2 reject_domain=2 reject=7",
        "LTE service=-1 true_service=-1 domain=-1 reject_domain=-1 reject=-1",
        "NR service=1 true_service=1 domain=-1 reject_domain=-1 reject=-1",
        "LTE service=-1 true_service=-1 domain=-1 reject_domain=-1 reject=-1",
        "NR service=-1 true_service=-1 domain=-1 reject_domain=-1 reject=-1",
    ]
    assert sum("event=nas-system-info-response " in line for line in result.stdout.splitlines()) == 3
    assert sum("event=nas-system-info-invalid " in line for line in result.stdout.splitlines()) == 4
    subscription = [line.split(" NAS subscription ", 1)[1] for line in result.stdout.splitlines()
                    if " NAS subscription " in line and " system info rat=" in line]
    assert subscription == [
        "secondary system info rat=LTE service=2 true_service=2 domain=3 reject_domain=2 reject=15",
        "secondary system info rat=NR service=-1 true_service=-1 domain=-1 reject_domain=-1 reject=-1",
        "secondary system info rat=LTE service=2 true_service=2 domain=3 reject_domain=2 reject=15",
        "secondary system info rat=NR service=-1 true_service=-1 domain=-1 reject_domain=-1 reject=-1",
    ]
    selection = [line for line in result.stdout.splitlines() if " selection emergency=" in line]
    assert selection == [
        "annibale-modem: NAS subscription secondary selection emergency=0 mode_mask=80 network=0 "
        "domain=2 restriction=1 disabled_mask=0 usage=-1 voice=-1",
    ]
    cell = [line.split(" NAS subscription ", 1)[1] for line in result.stdout.splitlines()
            if " NAS subscription " in line and (" cell sample=" in line or " invalid cell data" in line)]
    assert cell == ["secondary cell sample=1 lte_serving_in_list=1 nr_pci_valid=1",
                    "secondary NR cell sample=1 nci_populated=1 arfcn_valid=1 rsrq_x10=-165 rsrp_x10=-1142 snr_x10=123",
                    "secondary invalid cell data"]
    radio = [line.split(" NAS subscription ", 1)[1] for line in result.stdout.splitlines()
             if " NAS subscription " in line and any(x in line for x in (
                 " RF sample=", " invalid RF band list", " signal sample=", " invalid signal data"))]
    assert radio == [
        "secondary RF sample=1 legacy_count=1 extended_count=1",
        "secondary RF sample=1 rat=5G band_class=259 channel_valid=1 nr_cell_channel_match=1",
        "secondary signal sample=1 lte_present=1 nr_present=1 lte_rsrp=-114 nr_rsrp=-101",
        "secondary invalid RF band list",
        "secondary invalid signal data",
    ]
    standby = [line for line in result.stdout.splitlines() if line.startswith("annibale-modem: NAS standby ")]
    assert standby == [
        "annibale-modem: NAS standby mode=5 single_active=-1 default_data=0 active_mask_present=1 active_mask=0x2",
        "annibale-modem: NAS standby mode=-1 single_active=-1 default_data=-1 active_mask_present=0 active_mask=0",
        "annibale-modem: NAS standby mode=5 single_active=-1 default_data=0 active_mask_present=1 active_mask=0x2",
    ]
    assert [line for line in result.stdout.splitlines() if line.startswith("annibale-modem: DSD ")] == [
        "annibale-modem: DSD Get Current DDS txn=17 result=0 error=0",
        "annibale-modem: DSD current DDS subscription=2 switch_type=1",
        "annibale-modem: DSD Get Current DDS txn=2 result=0 error=0",
        "annibale-modem: DSD current DDS subscription=2 switch_type=1",
    ]
    assert result.stdout.count("annibale-modem: NAS subscription stopped after DSD endpoint change") == 1
    assert [line for line in result.stdout.splitlines() if "NAS subscription primary reg=" in line] == [
        "annibale-modem: NAS subscription primary reg=1 rat=LTE ps_attach=1 sample=1 ready=11",
        "annibale-modem: NAS subscription primary reg=1 rat=LTE ps_attach=1 sample=2 ready=11",
    ]
    assert "secret" not in result.stdout
    config = [line for line in result.stdout.splitlines() if line.startswith("annibale-modem: UIM config ")]
    assert config == [
        "annibale-modem: UIM config automatic=1 halt=0",
        "annibale-modem: UIM config automatic=missing halt=1",
        *["annibale-modem: UIM config automatic=unknown halt=unknown"] * 3,
        "annibale-modem: UIM config automatic=unknown halt=missing",
    ]
    original_trace = result.stdout.split("PIN CASES", 1)[0]
    registration = [line for line in original_trace.splitlines()
                    if line.startswith("annibale-modem: QMI NAS reg=")]
    assert any(line.startswith("annibale-modem: QMI NAS reg=1 rat=LTE") for line in registration)
    assert any(line.startswith("annibale-modem: QMI NAS reg=3 rat=LTE") for line in registration)
    assert all(not any(field in line for field in ("mcc=", "mnc=", "oper=")) for line in registration), (
        "default NAS registration log includes operator details"
    )
    trace = [dict(field.split("=") for field in line.split()[3:]) for line in original_trace.splitlines()
             if line.startswith("annibale-modem: NAS trace ")]
    assert [int(event["seq"]) for event in trace] == list(range(1, len(trace) + 1))
    ticks = [int(event["ticks"]) for event in trace]
    assert all(before < after for before, after in zip(ticks, ticks[1:]))
    assert set(trace[0]) == {"seq", "ticks", "event", "ready", "port", "txn", "value"}
    assert trace[0]["event"] == "nas-send" and trace[0]["ready"] == "0"
    assert trace[2]["txn"] == trace[0]["txn"] and trace[2]["ready"] == trace[1]["seq"]
    assert "ps_attach" not in trace[2]
    assert trace[3]["event"] == "nas-send" and trace[4]["event"] == "nas-response"
    assert trace[3]["ready"] == trace[4]["ready"] == trace[1]["seq"]
    assert trace[3]["txn"] == trace[4]["txn"] and trace[4]["value"] == "1"
    assert trace[6]["event"] == "nas-indication" and trace[6]["txn"] == "0"
    assert {"uim-card", "uim-slots", "uim-endpoint", "nas-endpoint", "mpss-ssr"} <= {
        event["event"] for event in trace if event["ready"] != "0"
    }

    attach_block = result.stdout.split("PS ATTACH CASES BEGIN\n", 1)[1].split("PS ATTACH CASES END", 1)[0]
    attach_trace = [dict(field.split("=") for field in line.split()[3:]) for line in attach_block.splitlines()
                    if line.startswith("annibale-modem: NAS trace ")]
    assert len({event["ready"] for event in attach_trace} - {"0"}) == 1
    assert [(event["event"], event.get("ps_attach")) for event in attach_trace] == [
        ("nas-send", None), ("nas-response", "0"),
        ("nas-send", None), ("nas-response", "1"),
        ("nas-send", None), ("nas-indication", "2"),
        ("nas-send", None), ("nas-response", None),
        ("nas-send", None), ("nas-rejected", None),
        ("nas-send", None), ("nas-rejected", None),
    ]
    assert all(event["ready"] != "0" and event["port"] == "17" for event in attach_trace)
    assert attach_trace[1]["txn"] == attach_trace[0]["txn"]
    assert attach_trace[3]["txn"] == attach_trace[2]["txn"] and attach_trace[5]["txn"] == "0"
    print("PASS: PS Attach trace accepts current READY replies or indications with a valid enumeration")
