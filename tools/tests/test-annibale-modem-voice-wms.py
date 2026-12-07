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
result = section("annibale_modem_svc.inc", "static bool\nsvc_qmi_read_result(", "static bool\nmodem_dms_handle_rx(")
voice = (ANN / "annibale_modem_voice.inc").read_text()
voice_actions = voice.index("static int\nmodem_voice_send_call_id(")
handlers = (ANN / "annibale_modem_wms.inc").read_text() + voice[:voice_actions]
actions = (voice[voice_actions:]
           + section("annibale_modem.c", "static int\nmodem_sms_send(", "/* ---- Background bringup"))
send = (ANN / "annibale_modem_send.inc").read_text()
device = section("annibale_modem_dev.inc", "static int\nmodem_dev_open(", "static const struct cdevsw modem_cdevsw")
ssr = section("annibale_modem_ssr.inc", "static void\nmodem_ssr_forget_clients(", "static void\nmodem_ssr_handle_crash(")
wds_refresh_decl = section("annibale_modem_uim.inc", "enum modem_wds_refresh {", "enum modem_uim_rx_result {")
wds_request = section("annibale_modem_poll.inc", "static int\nmodem_wds_request(", "#endif")
poll = section("annibale_modem_poll.inc", "static void\nmodem_qmi_poll_services(", "static int\nmodem_wds_request(")

declarations = section("annibale_modem.c", "enum annibale_modem_state_enum {", "/* ---- Sysctls")
ids = section("annibale_modem.c", "#define QMI_DMS_GET_OPERATING_MODE", "/* ---- Public ioctl")

rx = section("annibale_modem.c", "static void\nmodem_qmi_rx_cb(", "static void\nmodem_qmi_server_cb(")
rx = (rx[:rx.index("\tcase SLOT_UIM:")] + rx[rx.index("\tcase SLOT_VOICE:"):rx.index("\tcase SLOT_LOC:")]
      + rx[rx.rindex("\t}\n\tbool clear_wds_ipv4"):])
server = section("annibale_modem.c", "static void\nmodem_qmi_server_cb(", "static void\nmodem_open_qmi_clients(")
encoder = section("annibale_qmi.c", "static inline void put_16(", "static inline uint16_t get_16(") + section(
    "annibale_qmi.c", "size_t\nannibale_qmi_encode_msg(", "const uint8_t *\nannibale_qmi_find_tlv(")

test = r'''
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
#include <sys/annibale_modem_observation.h>
#include <sys/types.h>

''' + ids + declarations + wds_refresh_decl + r'''
#define QMI_LOC_GET_SUPPORTED_MSGS 0x1eu
#define QMI_LOC_GET_SUPPORTED_FIELDS 0x1fu
#define QMI_LOC_INFORM_CLIENT_REV 0x20u
#define QMI_LOC_START 0x22u
#define QMI_LOC_STOP 0x23u
enum { SLOT_VOICE, SLOT_WMS, SLOT_UIM, SLOT_NAS, SLOT_WDS, SLOT_LOC, SLOT_DMS, SLOT_COUNT, QRTR_NODE_MPSS = 0 };
struct qmi_svc_slot { uint32_t node, port; bool online, queried; uint16_t next_txn; void *qrtr_port; };
static struct qmi_svc_slot qmi_slots[SLOT_COUNT];
static struct annibale_modem_status modem_status;
static struct { uint8_t dms_mode, uim_card, uim_err; } modem_loc_diag;
struct proc;
static bool modem_lock;
#define NSEC_PER_SEC 1000000000u
static uint64_t now;
static uint64_t mach_absolute_time(void) { return now; }
static void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
    *deadline = now + (uint64_t)interval * scale;
}
static uint16_t modem_uim_status_txn, wds_pending_txn, nas_serving_txn;
static uint32_t wds_pkt_handle, dms_retry_at_tick, modem_wds_manual_arg, modem_no_wds_arg, modem_bb_arg;
static uint32_t modem_tick, loc_stop_tick, modem_loc_probe_arg;
static uint16_t dms_pending_txn, dms_pending_message;
static uint8_t dms_retry_count, rmtfs_callers[1];
static void rmtfs_diag_reset(void) {}
static bool loc_rev_done, loc_reg_sent, loc_reg_ok, loc_min_retried, loc_probe_started, loc_probe_stopped;
static bool wds_data_wanted;
static const uint8_t loc_start_tlvs[] = { 1 }, loc_stop_tlvs[] = { 1 };
static uint64_t wds_pending_deadline;
static void lck_mtx_lock(bool *lock) { assert(!*lock); *lock = true; }
static void lck_mtx_unlock(bool *lock) { assert(*lock); *lock = false; }
static void modem_sync_sysctls(void) { assert(modem_lock); }
static void modem_nas_forget_endpoint(void) { assert(0); }
static void modem_nas_subscription_invalidate(const char *reason) { (void)reason; }
static void modem_pdc_invalidate(const char *reason) { (void)reason; }
static void modem_wds_refresh_uim(void) { assert(0); }
static bool modem_pin_wds_ready(void) { assert(0); return false; }
static void modem_uim_change_endpoint(bool was_online) { (void)was_online; assert(0); }
static void modem_wds_clear_ipv4(void) { assert(0); }
static void modem_wds_diag_cancel(const char *status) { (void)status; assert(modem_lock); }
static void modem_wds_diag_dms_mode(bool online) { assert(!online); }
static void modem_wds_diag_sent(unsigned slot, uint16_t message) { (void)slot; (void)message; }
static void modem_nas_trace_service(unsigned slot, bool arrived, uint32_t node, uint32_t port)
{
    (void)slot; (void)arrived; (void)node; (void)port;
    assert(modem_lock);
}
static void modem_nas_trace_sent(unsigned slot, uint16_t message, uint16_t txn, int error)
{
    (void)slot; (void)message; (void)txn; (void)error;
    assert(modem_lock);
}
static uint16_t modem_uim_config_txn;
static bool modem_nas_trace_enabled(void) { return false; }
static struct { bool have_mapping; uint16_t card_txn; } nas_trace;
static void modem_pin_invalidate(bool session) { assert(session && modem_lock); }
static int modem_pin_read_status(struct annibale_modem_pin_status *out, bool map, bool pending)
{
    (void)out; (void)map; (void)pending;
    assert(0);
}
static int modem_pin_verify(const struct annibale_modem_verify_pin *req)
{
    (void)req;
    assert(0);
}
static void modem_nas_trace_ssr(void) { assert(0); }
static void modem_observation_read(struct annibale_modem_observation *out) { (void)out; assert(0); }
static unsigned polls;
static void modem_wds_poll(void)
{
    assert(modem_lock);
    polls++;
}
static void modem_uim_poll_status(void) { assert(!qmi_slots[SLOT_UIM].online); }
static void modem_uim_events_reset(void) { assert(modem_lock); }
static void modem_uim_events_poll(void) { assert(!qmi_slots[SLOT_UIM].online); }
static void modem_nas_usage_poll(void) {}
static int modem_qmi_send(unsigned, uint16_t, const void *, uint16_t);
static unsigned effective_uid;
static unsigned kauth_cred_get(void) { return effective_uid; }
static int suser(unsigned uid, unsigned short *acflag)
{
    assert(acflag == NULL && !modem_lock);
    return uid == 0 ? 0 : EPERM;
}
struct uio {
    const char *input;
    char *output;
    size_t remaining;
    size_t offset;
};
static user_ssize_t uio_resid(const struct uio *uio) { return uio->remaining; }
static size_t uio_offset(const struct uio *uio) { return uio->offset; }
static user_ssize_t min(user_ssize_t first, user_ssize_t second) { return first < second ? first : second; }
static int uiomove(caddr_t data, int bytes, struct uio *uio)
{
    assert(!modem_lock && bytes >= 0 && (size_t)bytes <= uio->remaining);
    if (uio->input != NULL) {
        memcpy(data, uio->input + uio->offset, bytes);
    } else {
        memcpy(uio->output + uio->offset, data, bytes);
    }
    uio->remaining -= bytes;
    uio->offset += bytes;
    return 0;
}
static void annibale_ipa_configure_v4(uint32_t ip, uint32_t gw, uint32_t mask,
    uint32_t dns1, uint32_t dns2, uint32_t mtu) {
    (void)ip; (void)gw; (void)mask; (void)dns1; (void)dns2; (void)mtu;
    assert(0);
}
static int send_status;
static unsigned submissions;
static uint8_t sent_voice_id;
static uint16_t sent_voice_message;
static uint16_t sent_wms_txn;
static uint16_t sent_wms_size;
static uint8_t sent_wms[8];
static int qrtr_send(void *ctx, uint32_t node, uint32_t port, const void *data, size_t size)
{
    assert(modem_lock && node == 0 && size >= 7);
    submissions++;
    const uint8_t *wire = data;
    if (ctx == &qmi_slots[SLOT_VOICE] && wire[3] != QMI_VOICE_DIAL_CALL) {
        assert(port == qmi_slots[SLOT_VOICE].port && wire[0] == 0 && size == 11);
        assert(!memcmp(wire + 7, (uint8_t[]){1, 1, 0}, 3));
        sent_voice_message = wire[3] | ((uint16_t)wire[4] << 8);
        sent_voice_id = wire[10];
    }
    if (ctx == &qmi_slots[SLOT_WMS]) {
        assert(port == qmi_slots[SLOT_WMS].port && wire[0] == 0);
        sent_wms_txn = wire[1] | ((uint16_t)wire[2] << 8);
        if (wire[3] == QMI_WMS_EVENT_REPORT) {
            assert(size == 11 && wire[4] == 0 && wire[5] == 4 && wire[6] == 0);
            assert(memcmp(wire + 7, (uint8_t[]){0x10, 1, 0, 1}, 4) == 0);
        }
        if (wire[3] == QMI_WMS_RAW_SEND) {
            assert(size >= 7 + sizeof(sent_wms));
            sent_wms_size = size - 7;
            memcpy(sent_wms, wire + 7, sizeof(sent_wms));
        }
    }
    return send_status;
}
static const struct { int (*send)(void *, uint32_t, uint32_t, const void *, size_t); } annibale_qrtr = { qrtr_send };
''' + codecs + encoder + result + handlers + send + actions + rx + server + ssr + poll + wds_request + device + r'''
static void poll_wms(void)
{
    lck_mtx_lock(&modem_lock);
    modem_qmi_poll_services();
    lck_mtx_unlock(&modem_lock);
}

static void voice_wms_rx(unsigned slot, unsigned port, uint8_t flags, uint16_t msg,
                         const uint8_t *tlv, uint16_t len) {
    uint8_t frame[32];
    size_t n = annibale_qmi_encode_msg(frame, sizeof(frame), flags, 1, msg, tlv, len);
    assert(n);
    modem_qmi_rx_cb((void *)(uintptr_t)slot, 0, port, frame, n);
}

static void voice_text(const char *command, int error, uint16_t message, uint8_t call_id)
{
    const unsigned before = submissions;
    const user_ssize_t count = strlen(command);
    struct uio write = { .input = command, .remaining = count };
    int write_error = modem_dev_write(0, &write, 0);
    if (write_error == EWOULDBLOCK && uio_resid(&write) != count) {
        write_error = 0;
    }
    assert(write_error == error);
    if (message != 0) {
        assert(submissions == before + 1 && sent_voice_message == message && sent_voice_id == call_id);
    } else {
        assert(submissions == before);
    }
}

static void test_voice_text_targets(void)
{
    static const uint8_t incoming[] = {1, 8, 0, 1, 37, 2, 0, 2, 4, 0, 0};
    static const uint8_t active[] = {1, 8, 0, 1, 37, 3, 0, 2, 4, 0, 0};
    static const uint8_t active_with_remote_party[] = {
        1, 8, 0, 1, 37, 3, 0, 2, 4, 0, 0,
        0x10, 7, 0, 1, 37, 0, 3, '5', '5', '5'
    };
    static const uint8_t waiting[] = {1, 8, 0, 1, 37, 7, 0, 2, 4, 0, 0};
    static const uint8_t setup[] = {1, 8, 0, 1, 37, 10, 0, 2, 4, 0, 0};
    static const uint8_t disconnecting[] = {1, 8, 0, 1, 37, 8, 0, 2, 4, 0, 0};
    static const uint8_t ended[] = {1, 8, 0, 1, 37, 9, 0, 2, 4, 0, 0};
    static const uint8_t ended_truncated[] = {1, 8, 0, 1, 37, 9, 0, 2, 4, 0, 0, 0x10, 2, 0, 0};
    static const uint8_t duplicate_call_info[] = {
        1, 8, 0, 1, 13, 2, 0, 2, 4, 0, 0, 1, 8, 0, 1, 37, 3, 0, 2, 4, 0, 0
    };
    static const uint8_t absent_call_info[] = {0x10, 1, 0, 0};
    static const uint8_t malformed_call_info[] = {1, 1, 0, 1};
    static const uint8_t ambiguous[] = {1, 15, 0, 2, 37, 3, 0, 2, 4, 0, 0, 13, 2, 0, 2, 4, 0, 0};
    static const uint8_t next_call[] = {1, 8, 0, 1, 0, 2, 0, 2, 4, 0, 0};
    void *voice = (void *)(uintptr_t)SLOT_VOICE;

    modem_qmi_server_cb(voice, true, 9, 1, 0, 0, 50);
    voice_text("", 0, 0, 0);
    voice_text("unknown", 0, 0, 0);
    voice_text("answer", ENOENT, 0, 0);
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, incoming, sizeof(incoming));
    voice_text("answer\n", 0, QMI_VOICE_ANSWER_CALL, 37);
    send_status = EAGAIN;
    voice_text("answer", EBUSY, QMI_VOICE_ANSWER_CALL, 37);
    voice_text("hangup", EBUSY, QMI_VOICE_END_CALL, 37);
    struct annibale_modem_voice_cmd explicit_answer = { .action = 2, .call_id = 37 };
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_VOICE_CMD, (caddr_t)&explicit_answer, 0, NULL) == EAGAIN);
    assert(sent_voice_message == QMI_VOICE_ANSWER_CALL && sent_voice_id == 37);
    send_status = 0;
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, absent_call_info, sizeof(absent_call_info));
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, malformed_call_info, sizeof(malformed_call_info));
    voice_text("answer", 0, QMI_VOICE_ANSWER_CALL, 37);
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, waiting, sizeof(waiting));
    assert(modem_status.call_state == 7);
    voice_text("answer", 0, QMI_VOICE_ANSWER_CALL, 37);
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, setup, sizeof(setup));
    assert(modem_status.call_state == 10);
    voice_text("answer", ENOENT, 0, 0);
    voice_text("hangup", 0, QMI_VOICE_END_CALL, 37);
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, disconnecting, sizeof(disconnecting));
    assert(modem_status.call_state == 8);
    voice_text("answer", ENOENT, 0, 0);
    voice_text("hangup", 0, QMI_VOICE_END_CALL, 37);
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND,
        active_with_remote_party, sizeof(active_with_remote_party));
    assert(modem_status.call_state == 3);
    voice_text("answer", ENOENT, 0, 0);
    voice_text("hangup", 0, QMI_VOICE_END_CALL, 37);
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, duplicate_call_info, sizeof(duplicate_call_info));
    assert(modem_status.call_state == 3);
    voice_text("answer", ENOENT, 0, 0);
    voice_text("hangup", 0, QMI_VOICE_END_CALL, 37);
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, ended_truncated, sizeof(ended_truncated));
    assert(modem_status.call_state == 3);
    voice_text("hangup", 0, QMI_VOICE_END_CALL, 37);
    send_status = EIO;
    voice_text("hangup", EIO, QMI_VOICE_END_CALL, 37);
    send_status = 0;
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, ended, sizeof(ended));
    voice_text("hangup", ENOENT, 0, 0);

    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, ambiguous, sizeof(ambiguous));
    voice_text("answer", ENOENT, 0, 0);
    voice_text("hangup", ENOENT, 0, 0);
    struct annibale_modem_voice_cmd explicit_end = { .action = 3, .call_id = 37 };
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_VOICE_CMD, (caddr_t)&explicit_end, 0, NULL) == 0);
    assert(sent_voice_message == QMI_VOICE_END_CALL && sent_voice_id == 37);
    explicit_end.call_id = 0;
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_VOICE_CMD, (caddr_t)&explicit_end, 0, NULL) == 0);
    assert(sent_voice_message == QMI_VOICE_END_CALL && sent_voice_id == 1);
    const unsigned before_invalid = submissions;
    assert(modem_voice_action(NULL) == EINVAL);
    explicit_end.action = 1;
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_VOICE_CMD, (caddr_t)&explicit_end, 0, NULL) == EINVAL);
    explicit_end.action = 99;
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_VOICE_CMD, (caddr_t)&explicit_end, 0, NULL) == EINVAL);
    assert(submissions == before_invalid);

    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, incoming, sizeof(incoming));
    modem_qmi_server_cb(voice, true, 9, 1, 0, 0, 50);
    voice_text("answer", 0, QMI_VOICE_ANSWER_CALL, 37);
    modem_qmi_server_cb(voice, true, 9, 1, 0, 0, 51);
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, incoming, sizeof(incoming));
    voice_text("answer", ENOENT, 0, 0);
    voice_wms_rx(SLOT_VOICE, 51, 4, QMI_VOICE_ALL_CALL_STATUS_IND, next_call, sizeof(next_call));
    voice_text("answer", 0, QMI_VOICE_ANSWER_CALL, 0);
    modem_qmi_server_cb(voice, false, 9, 1, 0, 0, 51);
    voice_text("hangup", ENOTCONN, 0, 0);
    modem_qmi_server_cb(voice, true, 9, 1, 0, 0, 51);
    voice_text("answer", ENOENT, 0, 0);
    voice_wms_rx(SLOT_VOICE, 51, 4, QMI_VOICE_ALL_CALL_STATUS_IND, active, sizeof(active));
    modem_ssr_forget_clients();
    voice_text("hangup", ENOENT, 0, 0);
}

static void test_voice_wms_lifecycle(void) {
    static const uint8_t active[] = {1, 8, 0, 1, 1, 3, 0, 0, 0, 0, 0};
    static const uint8_t ended[] = {1, 8, 0, 1, 1, 9, 0, 0, 0, 0, 0};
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
    uint8_t padded_voice[7 + sizeof(ended) + 1] = {0};
    size_t voice_len = annibale_qmi_encode_msg(padded_voice, sizeof(padded_voice), 4, 1,
        QMI_VOICE_ALL_CALL_STATUS_IND, ended, sizeof(ended));
    assert(voice_len + 1 == sizeof(padded_voice));
    modem_qmi_rx_cb(voice, 0, 50, padded_voice, sizeof(padded_voice));
    assert(modem_status.call_state == 3);
    modem_qmi_rx_cb(voice, 0, 50, padded_voice, voice_len);
    assert(modem_status.call_state == 0);
    voice_wms_rx(SLOT_VOICE, 50, 4, QMI_VOICE_ALL_CALL_STATUS_IND, active, sizeof(active));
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
    assert(modem_status.sms_sent == 0);
    modem_qmi_server_cb(wms, false, 5, 1, 0, 0, 60);
    voice_wms_rx(SLOT_WMS, 60, 4, 1, stored, sizeof(stored));
    voice_wms_rx(SLOT_WMS, 60, 2, QMI_WMS_RAW_SEND, result, sizeof(result));
    assert(modem_status.sms_received == 1 && modem_status.sms_sent == 0);
    modem_qmi_server_cb(wms, true, 5, 1, 0, 0, 61);
    voice_wms_rx(SLOT_WMS, 60, 4, 1, transfer, sizeof(transfer));
    voice_wms_rx(SLOT_WMS, 60, 2, QMI_WMS_RAW_SEND, result, sizeof(result));
    assert(modem_status.sms_received == 1 && modem_status.sms_sent == 0);
    voice_wms_rx(SLOT_WMS, 61, 4, 1, transfer, sizeof(transfer));
    voice_wms_rx(SLOT_WMS, 61, 2, QMI_WMS_RAW_SEND, result, sizeof(result));
    assert(modem_status.sms_received == 2 && modem_status.sms_sent == 0);
}

static unsigned send_sms(int error)
{
    struct annibale_modem_sms_cmd sms = { .format = 6, .pdu_len = 2, .pdu = { 0x12, 0x34 } };
    send_status = error;
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_SMS_SEND, (caddr_t)&sms, 0, NULL) == error);
    return sent_wms_txn;
}

static void wms_response(unsigned port, uint16_t txn, uint16_t message, uint8_t flags,
                         const uint8_t *tlvs, uint16_t len)
{
    uint8_t frame[32];
    size_t n = annibale_qmi_encode_msg(frame, sizeof(frame), flags, txn, message, tlvs, len);
    assert(n != 0);
    modem_qmi_rx_cb((void *)(uintptr_t)SLOT_WMS, 0, port, frame, n);
}

static void wms_reply(unsigned port, uint16_t txn, uint16_t message, uint8_t flags, int outcome)
{
    uint8_t result[] = {2, 4, 0, 0, 0, 0, 0};
    if (outcome > 0) {
        result[3] = 1;
        result[5] = outcome;
    }
    wms_response(port, txn, message, flags,
        result, outcome < 0 ? sizeof(result) - 1 : sizeof(result));
}

static void test_raw_send_transactions(void)
{
    void *wms = (void *)(uintptr_t)SLOT_WMS;
    const uint8_t expected[] = { 1, 5, 0, 6, 2, 0, 0x12, 0x34 };
    qmi_slots[SLOT_WMS].qrtr_port = &qmi_slots[SLOT_WMS];
    uint16_t first = send_sms(0);
    assert(first != 0 && sent_wms_size == sizeof(expected));
    assert(memcmp(sent_wms, expected, sizeof(expected)) == 0);
    uint16_t second = send_sms(0);
    uint16_t failed_send = send_sms(ENOTCONN);
    assert(first != second && second != failed_send && modem_status.sms_sent == 0);
    wms_reply(61, failed_send, QMI_WMS_RAW_SEND, 2, 0);
    wms_reply(60, first, QMI_WMS_RAW_SEND, 2, 0);
    wms_reply(61, first, QMI_WMS_EVENT_REPORT, 2, 0);
    wms_reply(61, first, QMI_WMS_RAW_SEND, 4, 0);
    wms_reply(61, first, QMI_WMS_RAW_SEND, 2, -1);
    assert(modem_status.sms_sent == 0);

    static const uint8_t contradictory[] = {2, 4, 0, 0, 0, 14, 0};
    static const uint8_t duplicate_result[] = {2, 4, 0, 0, 0, 0, 0, 2, 4, 0, 1, 0, 14, 0};
    static const uint8_t truncated_id[] = {2, 4, 0, 0, 0, 0, 0, 1, 2, 0, 42};
    wms_response(61, first, QMI_WMS_RAW_SEND, 2, contradictory, sizeof(contradictory));
    wms_response(61, second, QMI_WMS_RAW_SEND, 2, duplicate_result, sizeof(duplicate_result));
    wms_response(61, second, QMI_WMS_RAW_SEND, 2, truncated_id, sizeof(truncated_id));
    assert(modem_status.sms_sent == 0 && modem_wms_has_pending_send(first) && modem_wms_has_pending_send(second));

    wms_reply(61, second, QMI_WMS_RAW_SEND, 2, 0);
    wms_reply(61, second, QMI_WMS_RAW_SEND, 2, 0);
    assert(modem_status.sms_sent == 1);
    modem_qmi_server_cb(wms, true, 5, 1, 0, 0, 61);
    modem_qmi_server_cb(wms, false, 5, 1, 0, 0, 60);
    static const uint8_t with_message_id[] = {2, 4, 0, 0, 0, 0, 0, 1, 2, 0, 42, 0};
    wms_response(61, first, QMI_WMS_RAW_SEND, 2, with_message_id, sizeof(with_message_id));
    assert(modem_status.sms_sent == 2);

    uint16_t rejected = send_sms(0);
    wms_reply(61, rejected, QMI_WMS_RAW_SEND, 2, 14);
    wms_reply(61, rejected, QMI_WMS_RAW_SEND, 2, 0);
    assert(modem_status.sms_sent == 2);
    uint16_t removed = send_sms(0);
    modem_qmi_server_cb(wms, false, 5, 1, 0, 0, 61);
    modem_qmi_server_cb(wms, true, 5, 1, 0, 0, 61);
    wms_reply(61, removed, QMI_WMS_RAW_SEND, 2, 0);
    uint16_t replaced = send_sms(0);
    modem_qmi_server_cb(wms, true, 5, 1, 0, 0, 62);
    wms_reply(61, replaced, QMI_WMS_RAW_SEND, 2, 0);
    wms_reply(62, replaced, QMI_WMS_RAW_SEND, 2, 0);
    uint16_t restarted = send_sms(0);
    modem_ssr_forget_clients();
    wms_reply(62, restarted, QMI_WMS_RAW_SEND, 2, 0);
    assert(modem_status.sms_sent == 2);

    qmi_slots[SLOT_WMS].next_txn = UINT16_MAX;
    assert(send_sms(0) == 1);
    qmi_slots[SLOT_WMS].next_txn = UINT16_MAX;
    assert(send_sms(0) == 2);
    wms_reply(62, 1, QMI_WMS_RAW_SEND, 2, 0);
    wms_reply(62, 2, QMI_WMS_RAW_SEND, 2, 0);
    assert(modem_status.sms_sent == 4);
}

static void test_control_permissions(void)
{
    polls = 0;
    const unsigned before = submissions;
    const u_long controls[] = {ANNIBALE_MODEM_IOC_POLL, ANNIBALE_MODEM_IOC_DATA_CALL,
        ANNIBALE_MODEM_IOC_VOICE_CMD, ANNIBALE_MODEM_IOC_SMS_SEND, ANNIBALE_MODEM_IOC_ROUTE_TEST_START};
    const char *const commands[] = {"poll", "data_up", "data_down", "hangup", "answer", "gps_start", "gps_stop"};
    struct annibale_modem_status readback = {0};
    struct uio read = { .output = (char *)&readback, .remaining = sizeof(readback) };
    uint32_t down = 0;

    modem_status.magic = ANNIBALE_MODEM_MAGIC;
    wds_data_wanted = true;
    qmi_slots[SLOT_WDS].queried = true;
    effective_uid = 501;
    assert(modem_dev_open(0, FREAD, 0, NULL) == 0);
    assert(modem_dev_read(0, &read, 0) == 0 && read.remaining == 0);
    assert(readback.magic == ANNIBALE_MODEM_MAGIC);
    readback.magic = 0;
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_GET_STATUS, (caddr_t)&readback, FREAD, NULL) == 0);
    assert(readback.magic == ANNIBALE_MODEM_MAGIC);

    for (unsigned i = 0; i < sizeof(controls) / sizeof(controls[0]); i++) {
        assert(modem_dev_ioctl(0, controls[i], (caddr_t)&down, FREAD, NULL) == EPERM);
    }
    for (unsigned i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        struct uio write = { .input = commands[i], .remaining = strlen(commands[i]) };
        assert(modem_dev_write(0, &write, 0) == EPERM && write.offset == 0);
    }
    assert(!polls && submissions == before && wds_data_wanted && qmi_slots[SLOT_WDS].queried);
    assert(modem_dev_ioctl(0, _IO('M', 6), NULL, FREAD, NULL) == ENOTTY);
    assert(modem_dev_close(0, FREAD, 0, NULL) == 0);

    effective_uid = 0;
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_POLL, NULL, FREAD, NULL) == 0);
    assert(polls == 1 && !qmi_slots[SLOT_WDS].queried);
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_DATA_CALL, (caddr_t)&down, FREAD, NULL) == 0);
    assert(polls == 2 && !wds_data_wanted);
    static const char up[] = "data_up";
    struct uio write = { .input = up, .remaining = sizeof(up) - 1 };
    assert(modem_dev_write(0, &write, 0) == 0 && write.remaining == 0);
    assert(polls == 3 && wds_data_wanted);
}



static void wms_event_response(uint32_t port, uint16_t txn, const uint8_t *tlvs, uint16_t len)
{
    wms_response(port, txn, QMI_WMS_EVENT_REPORT, 2, tlvs, len);
}

static void announce_wms(bool arrived, uint32_t port)
{
    modem_qmi_server_cb((void *)(uintptr_t)SLOT_WMS, arrived, 5, 1, 0, 0, port);
}

static void test_wms_registration(void)
{
    static const uint8_t success[] = {2, 4, 0, 0, 0, 0, 0};
    static const uint8_t not_ready[] = {2, 4, 0, 1, 0, 52, 0};
    static const uint8_t invalid_argument[] = {2, 4, 0, 1, 0, 48, 0};
    static const uint8_t contradictory[] = {2, 4, 0, 0, 0, 52, 0};
    static const uint8_t duplicate_result[] = {2, 4, 0, 0, 0, 0, 0, 2, 4, 0, 0, 0, 0, 0};
    static const uint8_t bad_tail[] = {2, 4, 0, 0, 0, 0, 0, 0x10, 2, 0, 0};
    const uint32_t baseline_rx = modem_status.sms_received, baseline_tx = modem_status.sms_sent;
    struct qmi_svc_slot *wms = &qmi_slots[SLOT_WMS];
    wms->qrtr_port = wms;
    announce_wms(true, 62);
    unsigned before = submissions;
    modem_bb_arg = 1;
    poll_wms();
    assert(submissions == before && !wms->queried);
    modem_bb_arg = 0;
    poll_wms();
    uint16_t first = sent_wms_txn;
    assert(submissions == before + 1 && first != 0 && !wms->queried);
    assert(modem_wms_next_txn((uint16_t)(first - 1u)) != first);
    announce_wms(true, 62);
    poll_wms();
    assert(submissions == before + 1);
    wms_event_response(62, first, contradictory, sizeof(contradictory));
    wms_event_response(62, first, duplicate_result, sizeof(duplicate_result));
    wms_event_response(62, first, bad_tail, sizeof(bad_tail));
    wms_event_response(62, first, success, sizeof(success) - 1);
    wms_event_response(63, first, success, sizeof(success));
    wms_event_response(62, (uint16_t)(first + 1), success, sizeof(success));
    assert(wms_event_txn == first && !wms->queried);

    wms_event_response(62, first, not_ready, sizeof(not_ready));
    assert(wms_event_txn == 0 && !wms->queried);
    wms_event_response(62, first, success, sizeof(success));
    poll_wms();
    assert(submissions == before + 1 && !wms->queried);
    now = wms_event_deadline;
    poll_wms();
    uint16_t second = sent_wms_txn;
    assert(submissions == before + 2 && second != first);
    wms_event_response(62, first, success, sizeof(success));
    assert(wms_event_txn == second && !wms->queried);
    wms_event_response(62, second, success, sizeof(success));
    announce_wms(true, 62);
    poll_wms();
    assert(wms->queried && submissions == before + 2);

    announce_wms(true, 63);
    poll_wms();
    uint16_t replacement = sent_wms_txn;
    assert(replacement != second && !wms->queried);
    wms_event_response(62, replacement, success, sizeof(success));
    assert(!wms->queried);
    announce_wms(false, 63);
    announce_wms(true, 63);
    poll_wms();
    wms_event_response(63, replacement, success, sizeof(success));
    assert(!wms->queried && sent_wms_txn != replacement);
    wms_event_response(63, sent_wms_txn, invalid_argument, sizeof(invalid_argument));
    announce_wms(true, 63);
    before = submissions;
    now += UINT64_C(100) * NSEC_PER_SEC;
    poll_wms();
    assert(submissions == before && !wms->queried);

    announce_wms(true, 64);
    send_status = EAGAIN;
    poll_wms();
    assert(submissions == before + 1 && wms_event_txn == 0);
    poll_wms();
    assert(submissions == before + 1);
    send_status = 0;
    now = wms_event_deadline;
    poll_wms();
    uint16_t expired = sent_wms_txn;
    assert(submissions == before + 2 && wms_event_txn == expired);
    now = wms_event_deadline;
    wms_event_response(64, expired, success, sizeof(success));
    assert(!wms->queried);
    poll_wms();
    assert(submissions == before + 3 && wms_event_txn != expired);
    now = wms_event_deadline;
    poll_wms();
    poll_wms();
    assert(submissions == before + 3 && wms_event_txn == 0 && !wms->queried);
    assert(modem_status.sms_received == baseline_rx && modem_status.sms_sent == baseline_tx);

    modem_ssr_forget_clients();
    poll_wms();
    assert(submissions == before + 4 && !wms->queried);
    wms_event_response(64, sent_wms_txn, success, sizeof(success));
    assert(wms->queried);
    fprintf(stderr, "WMS registration lifecycle passed\n");
}

static void test_wms_registration_with_raw_send(void)
{
    struct qmi_svc_slot *wms = &qmi_slots[SLOT_WMS];
    const uint32_t before = modem_status.sms_sent;
    announce_wms(true, 65);
    effective_uid = 0;

    wms->next_txn = UINT16_MAX;
    const uint16_t raw_first = send_sms(0);
    assert(raw_first == 1);
    wms->next_txn = UINT16_MAX;
    poll_wms();
    const uint16_t registration = sent_wms_txn;
    assert(registration == 2 && wms_event_txn == registration && !wms->queried);
    wms->next_txn = UINT16_MAX;
    const uint16_t raw_second = send_sms(0);
    assert(raw_second == 3);

    wms_reply(65, registration, QMI_WMS_RAW_SEND, 2, 0);
    wms_reply(65, raw_first, QMI_WMS_EVENT_REPORT, 2, 0);
    assert(modem_status.sms_sent == before && !wms->queried && wms_event_txn == registration);
    wms_reply(65, raw_second, QMI_WMS_RAW_SEND, 2, 0);
    wms_reply(65, registration, QMI_WMS_EVENT_REPORT, 2, 0);
    assert(wms->queried && modem_status.sms_sent == before + 1 &&
        modem_wms_has_pending_send(raw_first) && !modem_wms_has_pending_send(raw_second));
    wms_reply(65, raw_first, QMI_WMS_RAW_SEND, 2, 14);
    wms_reply(65, raw_first, QMI_WMS_RAW_SEND, 2, 0);
    assert(modem_status.sms_sent == before + 1 && !modem_wms_has_pending_send(raw_first));
    fprintf(stderr, "WMS registration and concurrent Raw Send across transaction wrap passed\n");
}

int main(void)
{
    const uint8_t success[] = { 2, 4, 0, 0, 0, 0, 0 };
    const uint8_t failure[] = { 2, 4, 0, 1, 0, 14, 0 };

    struct annibale_modem_voice_cmd dial = { .action = 1, .number = "5550100" };
    qmi_slots[SLOT_VOICE].qrtr_port = &qmi_slots[SLOT_VOICE];
    send_status = ENOTCONN;
    assert(modem_voice_action(&dial) == ENOTCONN && modem_status.call_state == 0);

    dial.action = 2;
    send_status = 0;
    qmi_slots[SLOT_VOICE].online = true;
    modem_status.call_state = 2;
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_VOICE_CMD, (caddr_t)&dial, 0, NULL) == 0 &&
           modem_status.call_state == 2);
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

    test_voice_text_targets();
    test_voice_wms_lifecycle();
    test_raw_send_transactions();
    test_wms_registration();
    test_wms_registration_with_raw_send();
    test_control_permissions();
    return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    source = Path(directory) / "test.c"
    exe = source.with_suffix("")
    source.write_text(test)
    subprocess.run(["clang", "-D_DARWIN_C_SOURCE", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-fsanitize=address,undefined",
                    "-I", str(ANN.parents[1]), str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
