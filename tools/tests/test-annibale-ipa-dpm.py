#!/usr/bin/env python3
"""Exercise the DPM Open Port wire format and per-boot transaction state machine."""
from pathlib import Path
import subprocess
import tempfile

source_dir = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale"
HARNESS = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "annibale_ipa_dpm.inc"

static void test_wire_format(void)
{
    uint8_t buf[64];
    size_t n = ipa_dpm_build_open_port(buf, sizeof(buf), 7,
        QMI_DATA_ENDPOINT_TYPE_EMBEDDED, IPA_DPM_INTERFACE_NUMBER,
        IPA_DPM_WAN_TX_EP, IPA_DPM_WAN_RX_EP);
    assert(n == 7 + 20);
    assert(buf[0] == 0x00);                 /* request */
    assert(buf[1] == 7 && buf[2] == 0);     /* txn 7 */
    assert(buf[3] == 0x20 && buf[4] == 0);  /* Open Port 0x0020 */
    assert(buf[5] == 20 && buf[6] == 0);    /* TLV length */
    assert(buf[7] == 0x11);                 /* Hardware Data Ports TLV */
    assert(buf[8] == 17 && buf[9] == 0);
    assert(buf[10] == 1);                   /* one element */
    /* endpoint type 4, interface 1, rx ep 2 (AP TX), tx ep 24 (AP RX), all LE u32. */
    assert(buf[11] == 4 && !buf[12] && !buf[13] && !buf[14]);
    assert(buf[15] == 1 && !buf[16] && !buf[17] && !buf[18]);
    assert(buf[19] == 2 && !buf[20] && !buf[21] && !buf[22]);
    assert(buf[23] == 24 && !buf[24] && !buf[25] && !buf[26]);
    assert(ipa_dpm_build_open_port(buf, 10, 1, 4, 1, 2, 24) == 0);

    uint8_t resp[] = { 0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00 };
    uint16_t result = 1, error = 1;
    assert(ipa_dpm_parse_result(resp, sizeof(resp), &result, &error) == 0);
    assert(result == 0 && error == 0);
    resp[3] = 1; resp[5] = 70;
    assert(ipa_dpm_parse_result(resp, sizeof(resp), &result, &error) == 0);
    assert(result == 1 && error == 70);
    assert(ipa_dpm_parse_result(resp, 3, &result, &error) == EPROTO);
}

static void feed_response(struct ipa_dpm_client *c, uint16_t txn, uint16_t result, uint16_t error)
{
    uint8_t full[14];
    full[0] = 0x02;
    full[1] = txn & 0xff; full[2] = txn >> 8;
    full[3] = 0x20; full[4] = 0;
    full[5] = 7; full[6] = 0;
    full[7] = 0x02; full[8] = 4; full[9] = 0;
    full[10] = result & 0xff; full[11] = result >> 8;
    full[12] = error & 0xff; full[13] = error >> 8;
    assert(ipa_dpm_rx(c, c->node, c->remote_port, full, sizeof(full)) == 1);
}

static void test_state_machine(void)
{
    struct ipa_dpm_client c;
    uint8_t buf[64];
    ipa_dpm_client_init(&c);

    /* No server yet: no request may be built. */
    assert(ipa_dpm_open_port_request(&c, buf, sizeof(buf)) == 0);
    ipa_dpm_server_cb(&c, true, QMI_SVC_DPM, 7, 90);
    assert(!c.server_present && ipa_dpm_open_port_request(&c, buf, sizeof(buf)) == 0);
    ipa_dpm_server_cb(&c, true, QMI_SVC_DPM, 0, 90);
    assert(c.server_present && c.node == 0 && c.remote_port == 90);
    /* A different service does not replace the DPM endpoint. */
    ipa_dpm_server_cb(&c, true, 0x1a, 0, 99);
    assert(c.remote_port == 90);

    size_t n = ipa_dpm_open_port_request(&c, buf, sizeof(buf));
    assert(n != 0 && c.pending_txn == 1);
    /* A second request while one is in flight is refused. */
    assert(ipa_dpm_open_port_request(&c, buf, sizeof(buf)) == 0);

    /* A response from the wrong port or wrong txn does not complete it. */
    uint8_t stray[14] = { 0x02, 2, 0, 0x20, 0, 7, 0, 0x02, 4, 0, 0, 0, 0, 0 };
    assert(ipa_dpm_rx(&c, 0, 91, stray, sizeof(stray)) == 0 && !c.pending_done); /* wrong port */
    assert(ipa_dpm_rx(&c, 0, 90, stray, sizeof(stray)) == 0 && !c.pending_done); /* wrong txn */
    stray[1] = 1;
    assert(ipa_dpm_rx(&c, 7, 90, stray, sizeof(stray)) == 0 && !c.pending_done);
    feed_response(&c, 1, 0, 0);
    assert(c.pending_done && c.opened && c.pending_txn == 0);

    /* Withdrawal clears the endpoint and the open state. */
    ipa_dpm_server_cb(&c, false, QMI_SVC_DPM, 0, 90);
    assert(!c.server_present && !c.opened);
    /* A new boot announces a different port; the client follows it. */
    ipa_dpm_server_cb(&c, true, QMI_SVC_DPM, 0, 92);
    assert(c.server_present && c.remote_port == 92);
    n = ipa_dpm_open_port_request(&c, buf, sizeof(buf));
    assert(n != 0 && c.pending_txn == 2);
    feed_response(&c, 2, 1, 70);
    assert(c.pending_done && !c.opened && c.pending_result == 1 && c.pending_error == 70);

    assert(ipa_dpm_open_port_request(&c, buf, sizeof(buf)) != 0 && c.pending_txn == 3);
    ipa_dpm_server_cb(&c, true, QMI_SVC_DPM, 0, 92);
    assert(c.pending_txn == 3 && !c.pending_done);
    ipa_dpm_server_cb(&c, false, QMI_SVC_DPM, 0, 92);
    assert(c.pending_txn == 0 && c.pending_done && !c.opened);
    ipa_dpm_server_cb(&c, true, QMI_SVC_DPM, 0, 92);
    stray[1] = 3;
    assert(ipa_dpm_rx(&c, 0, 92, stray, sizeof(stray)) == 0 && !c.opened);
    assert(ipa_dpm_open_port_request(&c, buf, sizeof(buf)) != 0 && c.pending_txn == 4);
    uint8_t invalid[] = { 0x02, 4, 0, 0x20, 0, 7, 0, 0x02, 4, 0, 0, 0, 0, 0,
                         0x02, 4, 0, 1, 0, 70, 0 };
    invalid[5] = 14;
    assert(ipa_dpm_rx(&c, 0, 92, invalid, sizeof(invalid)) == 0);
    invalid[5] = 8;
    assert(ipa_dpm_rx(&c, 0, 92, invalid, 15) == 0);
    invalid[5] = 7;
    invalid[12] = 70;
    assert(ipa_dpm_rx(&c, 0, 92, invalid, 14) == 0);
    assert(!c.pending_done && !c.opened && c.pending_txn == 4);
    feed_response(&c, 4, 0, 0);
    assert(c.opened);
}

int main(void)
{
    test_wire_format();
    test_state_machine();
    printf("PASS: DPM Open Port wire format and per-boot transaction matching\n");
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "test.c"
    exe = source.with_suffix("")
    source.write_text(HARNESS)
    subprocess.run(["clang", "-std=c17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(source_dir), str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
