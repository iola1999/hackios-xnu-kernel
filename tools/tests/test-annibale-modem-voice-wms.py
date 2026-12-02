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
handlers = section("annibale_modem_svc.inc", "static void\nmodem_wms_handle_rx(", "static void\nmodem_loc_handle_rx(")
actions = section("annibale_modem.c", "static int\nmodem_voice_action(", "/* ---- Background bringup")
declarations = section("annibale_modem.c", "struct annibale_modem_voice_cmd {", "#define ANNIBALE_MODEM_MAGIC")
ids = section("annibale_modem.c", "#define QMI_WMS_EVENT_REPORT", "#define QMI_UIM_EVENT_REG")

test = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

''' + ids + r'''
enum { SLOT_VOICE, SLOT_WMS };
static struct { uint32_t call_state; } modem_status;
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
''' + declarations + codecs + result + handlers + actions + r'''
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
