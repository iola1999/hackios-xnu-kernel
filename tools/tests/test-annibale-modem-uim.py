#!/usr/bin/env python3
"""Host ASan+UBSan unit tests for annibale_modem_uim.inc (P13 multi-slot QMI_UIM decoder)."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
UIM_INC = ROOT / "xnu/files/bsd/dev/annibale/annibale_modem_uim.inc"
MODEM = UIM_INC.with_name("annibale_modem.c")

HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static struct { uint8_t uim_card, uim_err; } modem_loc_diag = { 0xffu, 0xffu };

static const uint8_t *
annibale_qmi_find_tlv(const uint8_t *tlvs, uint16_t tlv_len, uint8_t type, uint16_t *len_out)
{
    size_t at = 0;
    while (at + 3u <= tlv_len) {
        uint8_t t = tlvs[at];
        uint16_t l = (uint16_t)(tlvs[at + 1u] | ((uint16_t)tlvs[at + 2u] << 8));
        at += 3u;
        if (at + l > tlv_len) break;
        if (t == type) {
            if (len_out) *len_out = l;
            return tlvs + at;
        }
        at += l;
    }
    if (len_out) *len_out = 0;
    return NULL;
}

static bool
svc_qmi_read_result(const uint8_t *tlvs, uint16_t tlv_len, uint16_t *res, uint16_t *err)
{
    uint16_t l = 0;
    const uint8_t *v = annibale_qmi_find_tlv(tlvs, tlv_len, 0x02u, &l);
    if (v == NULL || l < 4u) return false;
    *res = (uint16_t)(v[0] | ((uint16_t)v[1] << 8));
    *err = (uint16_t)(v[2] | ((uint16_t)v[3] << 8));
    return true;
}

__UIM_INC__

enum { SLOT_UIM, SLOT_NAS, SLOT_COUNT, QRTR_NODE_MPSS = 0, QMI_UIM_VERIFY_PIN = 0x0026, QMI_UIM_EVENT_REG = 0x002e, QMI_UIM_GET_CONFIGURATION = 0x003a, QMI_UIM_GET_CARD_STATUS = 0x002f };
static struct { uint32_t node, port; bool queried, online; uint16_t next_txn; } qmi_slots[SLOT_COUNT] = {
    [SLOT_UIM] = { 0, 10, true, true, 0 },
};
static struct { uint32_t sim_state; } modem_status;
static uint32_t modem_bb_arg, modem_wds_manual_arg, status_queries;
static uint16_t rmtfs_diag_card_message;
static bool rmtfs_diag_waiting_for_card(void) { return rmtfs_diag_card_message == 0; }
static void rmtfs_diag_first_card(uint16_t message) { rmtfs_diag_card_message = message; }

__QMI_ENCODER__
static int modem_qmi_send(unsigned slot, uint16_t message, const void *tlvs, unsigned size)
{
    assert(slot == SLOT_UIM && message == QMI_UIM_GET_CARD_STATUS);
    uint8_t wire[11];
    uint16_t txn = ++qmi_slots[slot].next_txn;
    size_t n = annibale_qmi_encode_msg(wire, sizeof(wire), 0, txn, message, tlvs, size);
    if (modem_uim_extended_arg == 1) {
        assert(n == 11 && !memcmp(wire + 3, (const uint8_t[]){0x2f,0,4,0,0x10,1,0,1}, 8));
    } else {
        assert(n == 7 && wire[5] == 0 && tlvs == NULL);
    }
    status_queries++;
    return 0;
}
static struct { uint16_t card_txn; } uim_events;

__UIM_QUERY__
static uint16_t nas_serving_txn;
static void modem_wds_refresh_uim(void) { }
static bool modem_pin_wds_ready(void) { return true; }
__UIM_APPLY__

static void modem_nas_trace_uim_rx(bool current, uint8_t flags, uint16_t msg,
    uint16_t txn, const uint8_t *tlvs, uint16_t len)
{
    (void)current; (void)flags; (void)msg; (void)txn; (void)tlvs; (void)len;
}

static void modem_uim_events_card_reply(bool current, uint8_t flags, uint16_t txn)
{
    (void)current; (void)flags; (void)txn;
}

static unsigned subscription_invalidations, pdc_invalidations;
static void modem_nas_subscription_invalidate(const char *reason)
{
    assert(strcmp(reason, "UIM state update") == 0);
    subscription_invalidations++;
}

static void modem_pdc_invalidate(const char *reason)
{
    assert(strcmp(reason, "UIM state update") == 0);
    pdc_invalidations++;
}

static void modem_uim_events_reply(bool current, uint8_t flags, uint16_t txn, const uint8_t *tlvs, uint16_t length)
{
    (void)current; (void)flags; (void)txn; (void)tlvs; (void)length;
    assert(0);
}

static void modem_uim_config_receive(bool current, uint8_t flags, uint16_t txn, const uint8_t *tlvs, uint16_t length)
{
    (void)current; (void)flags; (void)txn; (void)tlvs; (void)length;
    assert(0);
}

static void modem_pin_receive(bool current, uint8_t flags, uint16_t txn, const uint8_t *tlvs, uint16_t length)
{
    (void)current; (void)flags; (void)txn; (void)tlvs; (void)length;
    assert(0);
}

static void deliver_slot_event(uint32_t from_node, uint32_t from_port, uint8_t qmi_flags,
                               uint16_t msg_id, const uint8_t *tlvs, uint16_t tlv_len)
{
    const uint16_t txn_id = uim_events.card_txn;
    const size_t size = (size_t)7 + tlv_len;
    switch (SLOT_UIM) {
__UIM_DISPATCH__
    }
}

int main(void) {
    uint32_t sim = 99u;

    /* 1. Dual-slot GET_CARD_STATUS (0x002f): slot0 absent (0 apps), slot1 present+ready (app_state=7, aid_len=4) */
    uint8_t card_val[9 + 6 + 6 + 18] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, /* 2 slots */
        0, 0, 0, 0, 1, 0,                                  /* slot0: absent, err=1, 0 apps */
        1, 2, 3, 3, 0, 1,                                  /* slot1: present, 1 app */
        2, 7, 0, 0, 0, 0, 4, 0xa0, 0x00, 0x00, 0x01, 0, 2, 3, 10, 2, 3, 10
    };
    uint8_t msg1[7 + 3 + sizeof(card_val)] = { 0x02, 4, 0, 0, 0, 0, 0, 0x10, sizeof(card_val), 0 };
    memcpy(msg1 + 10, card_val, sizeof(card_val));
    modem_uim_handle_rx(0x04u, 0x002fu, msg1, sizeof(msg1), &sim, 0, true);
    assert(sim == 99u);
    modem_uim_handle_rx(0x02u, 0x002fu, msg1, sizeof(msg1), &sim, 0, true);
    assert(sim == 2u && modem_loc_diag.uim_card == 1u && modem_loc_diag.uim_err == 0u);
    msg1[10] = 2; /* Nonempty primary index outside slot 1's application array. */
    msg1[11] = 1;
    modem_uim_handle_rx(0x02u, 0x002fu, msg1, sizeof(msg1), &sim, 0, true);
    memcpy(msg1 + 10, card_val, sizeof(card_val));

    /* 2. Dual-slot with slot0 having 1 app (aid_len=3, state=2) and slot1 having 1 app (aid_len=2, state=3) */
    uint8_t card_val2[9 + 6 + 17 + 6 + 16] = {
        0, 1, 0xff, 0xff, 2, 1, 0xff, 0xff, 2, /* primary slot 1/app 0; secondary is out of range */
        0, 0, 0, 0, 2, 1,
        1, 2, 0, 0, 0, 0, 3, 1, 2, 3, 0, 0, 0, 0, 0, 0, 0,
        1, 4, 0, 0, 0, 1,
        2, 3, 0, 0, 0, 0, 2, 9, 8, 1, 3, 0, 0, 0, 0, 0,
    };
    uint8_t msg2[3 + sizeof(card_val2)] = { 0x10, sizeof(card_val2), 0 };
    memcpy(msg2 + 3, card_val2, sizeof(card_val2));
    modem_uim_handle_rx(0x04u, 0x0032u, msg2, sizeof(msg2), &sim, 0, true);
    assert(sim == 1u && modem_loc_diag.uim_card == 1u && modem_loc_diag.uim_err == 0u);

    /* A detected app can supply no PIN classification until the relevant state is initialized. */
    uint8_t *second_card = msg2 + 3 + 9 + 6 + 17;
    uint8_t *second_app = second_card + 6;
    second_card[1] = 0;
    second_app[1] = 1;
    modem_uim_handle_rx(0x04u, 0x0032u, msg2, sizeof(msg2), &sim, 0, true);
    second_app[9] = 0;
    modem_uim_handle_rx(0x04u, 0x0032u, msg2, sizeof(msg2), &sim, 0, true);
    second_app[1] = 2;
    second_app[10] = 1;
    modem_uim_handle_rx(0x04u, 0x0032u, msg2, sizeof(msg2), &sim, 0, true);
    second_app[1] = 7;
    second_app[10] = 2;
    modem_uim_handle_rx(0x04u, 0x0032u, msg2, sizeof(msg2), &sim, 0, true);
    second_app[1] = 5;
    second_app[10] = 5;
    modem_uim_handle_rx(0x04u, 0x0032u, msg2, sizeof(msg2), &sim, 0, true);

    /* A queued response or indication may reach the callback after DEL_SERVER. */
    qmi_slots[SLOT_UIM].online = false;
    deliver_slot_event(0, 10, 0x02u, 0x002fu, msg1, sizeof(msg1));
    assert(modem_status.sim_state == 0u);
    deliver_slot_event(0, 10, 0x04u, 0x0032u, msg2, sizeof(msg2));
    assert(modem_status.sim_state == 0u);
    assert(subscription_invalidations == 0u);
    qmi_slots[SLOT_UIM].online = true;

    /* 3. GET_SLOTS_STATUS (0x0047): one absent and one present physical slot. */
    uint8_t phys_val[1 + 10 + 10] = {
        2,
        1, 0, 0, 0, 1, 0, 0, 0, 1, 0,
        2, 0, 0, 0, 1, 0, 0, 0, 2, 0,
    };
    uint8_t msg3[7 + 3 + sizeof(phys_val)] = { 0x02, 4, 0, 0, 0, 0, 0, 0x10, sizeof(phys_val), 0 };
    memcpy(msg3 + 10, phys_val, sizeof(phys_val));
    deliver_slot_event(0, 10, 0x02u, 0x0047u, msg3, sizeof(msg3));
    assert(status_queries == 0u);
    deliver_slot_event(0, 11, 0x04u, 0x0048u, msg3 + 7, sizeof(msg3) - 7u);
    assert(status_queries == 0u && subscription_invalidations == 0u && pdc_invalidations == 0u);
    deliver_slot_event(0, 10, 0x04u, 0x0048u, msg3 + 7, sizeof(msg3) - 7u);
    assert(status_queries == 1u && modem_status.sim_state == 0u && subscription_invalidations == 1u &&
        pdc_invalidations == 1u);
    deliver_slot_event(0, 10, 0x04u, 0x0048u, msg3 + 7, sizeof(msg3) - 8u);
    assert(status_queries == 1u);
    modem_bb_arg = 1;
    deliver_slot_event(0, 10, 0x04u, 0x0048u, msg3 + 7, sizeof(msg3) - 7u);
    assert(status_queries == 1u);

    const uint8_t incomplete_card[] = { 0x10, 15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0 };
    modem_uim_handle_rx(0x04u, 0x0032u, incomplete_card, sizeof(incomplete_card), &sim, 0, true);
    assert(sim == 1u);
    const uint8_t removed_card[] = { 0x10, 15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0 };
    modem_uim_handle_rx(0x04u, 0x0032u, removed_card, sizeof(removed_card), &sim, 0, true);
    assert(sim == 0u);

    /* Truncated / malformed inputs under ASan+UBSan. */
    for (uint16_t n = 0; n <= sizeof(msg1); n++) {
        modem_uim_handle_rx(0x02u, 0x002fu, msg1, n, &sim, 0, true);
    }
    for (uint16_t n = 0; n <= sizeof(msg3); n++) {
        modem_uim_handle_rx(0x02u, 0x0047u, msg3, n, &sim, 0, true);
    }

    /* These auxiliary TLVs must not update SIM state by themselves. */
    const uint8_t aux_reply[] = {
        0x02, 4, 0, 0, 0, 0, 0,
        0x11, 3, 0, 2, 1, 1, /* hot-swap: not card validity */
        0x12, 3, 0, 2, 1, 0,
        0x13, 4, 0, 'T', 'E', 'S', 'T', /* opaque extension */
        0x15, 4, 0, 3, 0, 1, 0xff,
    };
    const uint8_t aux_ind[] = {
        0x11, 3, 0, 2, 0, 1,
        0x12, 0, 0, /* present, zero-length extension */
        0x15, 2, 0, 1, 1, /* busy is not defined on indications in this IDL */
    };
    const uint8_t aux_bad[] = {
        0x02, 4, 0, 0, 0, 0, 0,
        0x12, 0, 0,
        0x15, 2, 0, 2, 1, /* count exceeds payload */
    };
    const uint8_t aux_empty[] = { 0x11, 1, 0, 0 };
    const uint8_t aux_truncated[] = { 0x11, 3, 0, 2, 0 };
    const uint8_t aux_duplicate[] = {
        0x02, 4, 0, 0, 0, 0, 0,
        0x15, 2, 0, 1, 0,
        0x15, 2, 0, 1, 1,
    };
    sim = 42;
    modem_uim_handle_rx(0x02u, 0x002fu, aux_reply, sizeof(aux_reply), &sim, 0, true);
    modem_uim_handle_rx(0x04u, 0x0032u, aux_ind, sizeof(aux_ind), &sim, 0, true);
    modem_uim_handle_rx(0x02u, 0x002fu, aux_bad, sizeof(aux_bad), &sim, 0, true);
    modem_uim_handle_rx(0x04u, 0x0032u, aux_empty, sizeof(aux_empty), &sim, 0, true);
    modem_uim_handle_rx(0x04u, 0x0032u, aux_truncated, sizeof(aux_truncated), &sim, 0, true);
    modem_uim_handle_rx(0x02u, 0x002fu, aux_duplicate, sizeof(aux_duplicate), &sim, 0, true);
    assert(sim == 42u && status_queries == 1u);

    puts("EXTENDED CASES");
    /* Field shape only: role counts and synthetic AID length are fixture choices. */
    const uint8_t sample[7 + 3 + 53 + 5] = {
        2,4,0,0,0,0,0, 0x13,53,0,
        4,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
        4,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff, 2,
        1,0,0,0,0,1,
        2,1,0,0,0,0,8, 0xaa,1,2,3,4,5,6,7, 0,0,0,0,0,0,0,
        0,0,0,0,0,0, 0x15,2,0,1,0,
    };
    modem_uim_extended_arg = 1;
    assert(modem_uim_query_status() == 0);
    uint16_t txn = modem_uim_status_txn;
    deliver_slot_event(0, 99, 2, 0x2f, sample, sizeof(sample));
    assert(modem_uim_status_txn == txn);
    modem_uim_handle_rx(2, 0x2f, sample, sizeof(sample), &sim, txn + 1, true);
    assert(modem_uim_status_txn == txn);
    modem_status.sim_state = 99;
    deliver_slot_event(0, 10, 2, 0x2f, sample, sizeof(sample));
    assert(modem_uim_status_txn == 0 && modem_status.sim_state == 99);
    uint8_t dual[sizeof(sample) + sizeof(msg1) - 7];
    memcpy(dual, sample, sizeof(sample));
    memcpy(dual + sizeof(sample), msg1 + 7, sizeof(msg1) - 7);
    assert(modem_uim_query_status() == 0);
    modem_status.sim_state = 99;
    deliver_slot_event(0, 10, 2, 0x2f, dual, sizeof(dual));
    assert(modem_status.sim_state == 99);
    assert(modem_uim_query_status() == 0);
    deliver_slot_event(0, 10, 2, 0x2f, msg1, sizeof(msg1));
    assert(modem_status.sim_state == 2);

    modem_bb_arg = 0;
    assert(modem_uim_query_status() == 0);
    txn = modem_uim_status_txn;
    deliver_slot_event(0, 10, 4, 0x32, msg2, sizeof(msg2) - 1);
    assert(modem_uim_status_txn == txn);
    deliver_slot_event(0, 10, 4, 0x48, msg3 + 7, sizeof(msg3) - 8);
    assert(modem_uim_status_txn == txn);
    uint8_t duplicate_phys[2 * (sizeof(msg3) - 7)];
    memcpy(duplicate_phys, msg3 + 7, sizeof(msg3) - 7);
    memcpy(duplicate_phys + sizeof(msg3) - 7, msg3 + 7, sizeof(msg3) - 7);
    deliver_slot_event(0, 10, 4, 0x48, duplicate_phys, sizeof(duplicate_phys));
    assert(modem_uim_status_txn == txn);
    modem_status.sim_state = 99;
    deliver_slot_event(0, 10, 2, 0x2f, msg1, sizeof(msg1));
    assert(modem_status.sim_state == 2 && modem_uim_status_txn == 0);

    assert(modem_uim_query_status() == 0);
    txn = modem_uim_status_txn;
    deliver_slot_event(0, 10, 4, 0x32, msg2, sizeof(msg2));
    assert(!modem_uim_status_txn && modem_status.sim_state == 1);
    modem_uim_handle_rx(2, 0x2f, msg1, sizeof(msg1), &modem_status.sim_state, txn, true);
    assert(modem_status.sim_state == 1);

    assert(modem_uim_query_status() == 0);
    txn = modem_uim_status_txn;
    const unsigned before = status_queries;
    deliver_slot_event(0, 10, 4, 0x48, msg3 + 7, sizeof(msg3) - 7);
    assert(status_queries == before + 1 && modem_uim_status_txn != 0 && modem_uim_status_txn != txn);
    /* The ordinary poll owns card_txn even when the WDS/extended matcher is unused. */
    modem_uim_extended_arg = 0;
    modem_wds_manual_arg = 0;
    wds_refresh = WDS_REFRESH_NONE;
    rmtfs_diag_card_message = 0;
    assert(modem_uim_query_status() == 0 && modem_uim_status_txn == 0);
    const uint8_t failed[] = {2, 4, 0, 1, 0, 1, 0};
    deliver_slot_event(0, 10, 2, 0x2f, failed, sizeof(failed));
    assert(rmtfs_diag_card_message == 0);
    assert(modem_uim_query_status() == 0);
    deliver_slot_event(0, 10, 2, 0x2f, msg1, sizeof(msg1) - 1u);
    assert(rmtfs_diag_card_message == 0);
    deliver_slot_event(0, 99, 2, 0x2f, msg1, sizeof(msg1));
    assert(rmtfs_diag_card_message == 0);
    deliver_slot_event(0, 10, 2, 0x2f, msg1, sizeof(msg1));
    assert(rmtfs_diag_card_message == 0x2f);
    rmtfs_diag_card_message = 0;
    assert(modem_uim_query_status() == 0);
    deliver_slot_event(0, 10, 4, 0x32, msg2, sizeof(msg2) - 1u);
    assert(rmtfs_diag_card_message == 0);
    deliver_slot_event(0, 10, 4, 0x32, msg2, sizeof(msg2));
    assert(rmtfs_diag_card_message == 0x32);
    deliver_slot_event(0, 10, 2, 0x2f, msg1, sizeof(msg1));
    assert(rmtfs_diag_card_message == 0x32);
    printf("PASS: annibale_modem_uim multi-slot 0x002e/0x002f/0x0032/0x0047 (ASan+UBSan)\n");
    return 0;
}
"""


def main() -> None:
    modem = MODEM.read_text()
    offset = modem.index("\tcase SLOT_UIM: {\n")
    dispatch = modem[offset:modem.index("\tcase SLOT_DMS:", offset)]
    code = HARNESS.replace("__UIM_INC__", UIM_INC.read_text()).replace("__UIM_DISPATCH__", dispatch)
    qmi = UIM_INC.with_name("annibale_qmi.c").read_text()
    put = qmi[qmi.index("static inline void put_16"):].splitlines()[0]
    start = qmi.index("size_t\nannibale_qmi_encode_msg")
    end = qmi.index("const uint8_t *\nannibale_qmi_find_tlv", start)
    poll = UIM_INC.with_name("annibale_modem_poll.inc").read_text()
    query = poll[poll.index("static int\nmodem_uim_query_status"):poll.index("static void\nmodem_uim_events_card_reply")]
    apply = poll[poll.index("static void\nmodem_uim_apply_status"):poll.index("static void\nmodem_wds_log_start_failure")]
    code = code.replace("__QMI_ENCODER__", put + "\n" + qmi[start:end]).replace("__UIM_QUERY__", query)
    code = code.replace("__UIM_APPLY__", apply)
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "test_modem_uim.c"
        exe = Path(td) / "test_modem_uim"
        src.write_text(code)
        subprocess.run(
            ["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "-I", str(UIM_INC.parent), str(src), "-o", str(exe)],
            check=True,
        )
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        if res.returncode != 0:
            print(res.stderr)
            res.check_returncode()
        assert "phys_slot1=(card=2 active=1 logical=2)" in res.stdout
        baseline, extended = res.stdout.split("EXTENDED CASES", 1)
        assert "card_status=absent len=0 extended=present len=53" in extended
        parsed_sample = extended.split("QMI UIM extended status rejected", 1)[0]
        assert "extended status gw_roles=4 1x_roles=4" in parsed_sample
        assert "gw_primary index=unassigned" in parsed_sample
        assert "gw_secondary index=unassigned" in parsed_sample
        assert "card_validity=absent len=0" in extended
        assert "sim_busy slot=0 state=not-busy" in extended
        assert "slots=2 slot0=(card=1 upin=0 err=0 apps=1 app_st=1)" in extended
        assert "slots=2 slot1=(card=0 upin=0 err=0 apps=0 app_st=0)" in extended
        assert "type=2 app_st=1 perso=0 pin1=0 upin=0 upin_replaces=0 effective_pin=unknown" in extended
        assert "extended status rejected" in extended
        lines = baseline.splitlines()
        assert "gw_primary index=unassigned" in res.stdout
        assert "gw_secondary index=invalid" in res.stdout
        for index_state, candidate_state in (("unassigned", "unassigned"), ("invalid", "unselected")):
            assert any(
                line.endswith(f"gw_primary index={index_state}") and
                secondary.endswith("gw_secondary index=unassigned") and
                f"gw_candidate index={candidate_state} slot=1 app=0 type=2 app_st=7" in candidate
                for line, secondary, candidate in zip(lines, lines[1:], lines[2:])
            )
        primary = [line for line in lines if "gw_primary index=valid" in line]
        assert len(primary) == 6
        for line, state, pin in zip(primary, (3, 1, 1, 2, 7, 5),
                                    ("blocked", "unknown", "disabled", "unverified", "verified", "permanent-block")):
            assert f"slot=1 app=0 type=2 app_st={state}" in line and line.endswith(f"effective_pin={pin}")
        for diag in (
            "0x2f idl=legacy card_status=absent len=0 extended=present len=4",
            "0x32 idl=legacy card_status=absent len=0 extended=present len=0",
            "0x2f card_validity slot=0 state=valid",
            "0x2f card_validity slot=1 state=unknown",
            "0x32 card_validity slot=0 state=unknown",
            "0x32 card_validity slot=1 state=valid",
            "0x32 card_validity=empty",
            "0x32 tlv_stream=malformed",
            "0x2f tlv_stream=duplicate type=0x15",
            "0x2f card_validity=absent len=0",
            "0x2f card_validity=malformed len=0",
            "0x2f sim_busy slot=0 state=not-busy",
            "0x2f sim_busy slot=1 state=busy",
            "0x2f sim_busy slot=2 state=invalid-value",
            "0x2f sim_busy=malformed len=2",
        ):
            assert f"QMI UIM aux msg={diag}" in res.stdout, diag
        assert sum("QMI UIM aux msg=0x2f sim_busy slot=0 " in line for line in lines) == 1
        assert "QMI UIM aux msg=0x32 sim_busy" not in res.stdout
        assert "QMI UIM aux msg=0x47" not in res.stdout
        assert "TEST" not in res.stdout
        print(res.stdout.strip().splitlines()[-1])


if __name__ == "__main__":
    main()
