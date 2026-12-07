static void
pdc_poll_once(void)
{
    lck_mtx_lock(&modem_lock);
    modem_pdc_poll();
    lck_mtx_unlock(&modem_lock);
    modem_pdc_close(false);
}

static void
pdc_poll(void)
{
    unsigned before = sub_sends;
    pdc_poll_once();
    if (pdc.client != NULL && watch_pdc && !pdc.announced) {
        assert(!pdc.waiting && sub_sends == before);
        sub_server(NULL, true, 0x24, 1, 0, QRTR_NODE_MPSS, pdc_port);
        pdc_poll_once();
    }
}

static void
pdc_reply_message(unsigned port, unsigned kind, unsigned txn, unsigned message, const uint8_t *body, size_t size)
{
    uint8_t buf[64];
    size_t n = annibale_qmi_encode_msg(buf, sizeof(buf), kind, txn, message, body, size);
    assert(n > 0);
    sub_receive(NULL, QRTR_NODE_MPSS, port, buf, n);
}

static void
pdc_reply(unsigned port, unsigned kind, unsigned txn, const uint8_t *body, size_t size)
{
    pdc_reply_message(port, kind, txn, 0x22, body, size);
}

static void
test_pdc(void)
{
    const uint8_t ack[] = {2, 4, 0, 0, 0, 0, 0};
    const uint8_t error[] = {2, 4, 0, 1, 0, 48, 0};
    const uint8_t first[] = {
        1, 2, 0, 0, 0, 0x10, 4, 0, 1, 0, 0, 0,
        0x11, 7, 0, 6, 's', 'e', 'c', 'r', 'e', 't',
    };
    const uint8_t primary_pending[] = {
        1, 2, 0, 0, 0, 0x10, 4, 0, 1, 0, 0, 0,
        0x12, 7, 0, 6, 's', 'e', 'c', 'r', 'e', 't',
    };
    const uint8_t second[] = {
        1, 2, 0, 0, 0, 0x10, 4, 0, 2, 0, 0, 0,
        0x11, 7, 0, 6, 's', 'e', 'c', 'r', 'e', 't',
        0x12, 3, 0, 2, 1, 2,
    };
    const uint8_t bad_id[] = {
        1, 2, 0, 0, 0, 0x10, 4, 0, 2, 0, 0, 0, 0x11, 2, 0, 124, 1,
    };
    const uint8_t request[] = {
        0, 1, 0, 0x22, 0, 21, 0, 1, 4, 0, 1, 0, 0, 0,
        0x10, 4, 0, 1, 0, 0, 0, 0x11, 4, 0, 0, 0, 0, 0,
    };
    const uint8_t info_request[] = {
        0, 3, 0, 0x28, 0, 21, 0, 1, 11, 0, 1, 0, 0, 0,
        6, 's', 'e', 'c', 'r', 'e', 't', 0x10, 4, 0, 3, 0, 0, 0,
    };
    const uint8_t primary_info[] = {
        1, 2, 0, 0, 0, 0x10, 4, 0, 3, 0, 0, 0,
        0x12, 8, 0, 7, 'G', 'e', 'n', 'e', 'r', 'i', 'c',
        0x13, 4, 0, 0x78, 0x56, 0x34, 0x12,
    };
    const uint8_t secondary_info[] = {
        1, 2, 0, 0, 0, 0x10, 4, 0, 4, 0, 0, 0,
        0x12, 11, 0, 10, 'c', 'm', 'c', 'c', 's', 'e', 'c', 'r', 'e', 't',
    };
    unsigned begin = sub_sends, initial_closes = closes;
    modem_no_wds_arg = 0;
    pdc_port = 28;
    pdc_poll();
    assert(sub_sends == begin);
    modem_no_wds_arg = 1;
    pdc_port = 0;
    pdc_poll();
    assert(sub_sends == begin);
    pdc_port = 28;
    modem_status.sim_state = 0;
    pdc_poll();
    assert(sub_sends == begin);
    modem_status.sim_state = 1;
    uim_events.card_txn = 19;
    pdc_poll();
    assert(sub_sends == begin && !pdc.client);
    uim_events.card_txn = 0;
    pdc_poll();
    assert(sub_sends == begin + 1 && sub_size == sizeof(request) &&
        memcmp(sub_request, request, sizeof(request)) == 0);

    pdc_reply(29, 4, 0, first, sizeof(first));
    pdc_reply(28, 2, 2, ack, sizeof(ack));
    assert(!pdc.acked && !pdc.indicated);
    pdc_reply(28, 4, 0, primary_pending, sizeof(primary_pending));
    pdc_poll();
    assert(pdc.indicated && pdc.selected[0].pending_only &&
        !pdc.acked && pdc.waiting && sub_sends == begin + 1);
    pdc_reply(28, 2, 1, ack, sizeof(ack));
    pdc_poll();
    assert(sub_sends == begin + 2 && sub_request[1] == 2 && sub_request[17] == 2 && sub_request[24] == 1);
    pdc_reply(28, 2, 2, ack, sizeof(ack));
    pdc_reply(28, 4, 0, first, sizeof(first));
    pdc_reply(28, 4, 0, bad_id, sizeof(bad_id));
    assert(pdc.acked && !pdc.indicated && pdc.waiting);
    pdc_reply(28, 4, 0, second, sizeof(second));
    assert(pdc.pending && !pdc.selected[1].pending_only);
    pdc_reply(28, 4, 0, second, sizeof(second));
    pdc_poll();
    assert(pdc.waiting && sub_sends == begin + 3 && sub_size == sizeof(info_request) &&
        memcmp(sub_request, info_request, sizeof(info_request)) == 0);
    pdc_reply(28, 2, 3, ack, sizeof(ack));
    pdc_reply_message(28, 4, 0, 0x28, primary_info, sizeof(primary_info) - 1);
    assert(!pdc.acked && !pdc.indicated);
    pdc_reply_message(28, 4, 0, 0x28, primary_info, sizeof(primary_info));
    assert(pdc.indicated && pdc.version_valid && pdc.version == 0x12345678 && !pdc.cmcc);
    pdc_reply_message(28, 2, 3, 0x28, ack, sizeof(ack));
    pdc_poll();
    assert(pdc.waiting && sub_sends == begin + 4 && sub_request[1] == 4 && sub_request[3] == 0x28);
    pdc_reply_message(28, 2, 4, 0x28, ack, sizeof(ack));
    pdc_reply_message(28, 4, 0, 0x28, primary_info, sizeof(primary_info));
    assert(!pdc.indicated);
    pdc_reply_message(28, 4, 0, 0x28, secondary_info, sizeof(secondary_info));
    assert(pdc.indicated && pdc.cmcc && !pdc.version_valid);
    pdc_poll();
    assert(pdc.done && !pdc.client && closes == initial_closes + 1 && sub_sends == begin + 4);
    assert(qmi_slots[SLOT_NAS].next_txn == 37 && modem_status.reg_state == 0);

    memset(&pdc, 0, sizeof(pdc));
    pdc_poll();
    pdc_reply(28, 4, 0, first, sizeof(first));
    assert(pdc.indicated && pdc.selected[0].len != 0);
    ticks += 100;
    pdc_reply(28, 2, 1, ack, sizeof(ack));
    pdc_poll();
    assert(pdc.txn == 2 && pdc.selected[0].len == 0);
    pdc_reply(28, 2, 2, error, sizeof(error));
    pdc_poll();
    assert(pdc.done && !pdc.client && closes == initial_closes + 2);

    memset(&pdc, 0, sizeof(pdc));
    pdc_poll();
    ++mpss_restart_count;
    pdc_reply(28, 2, 1, ack, sizeof(ack));
    pdc_poll();
    assert(pdc.done && !pdc.acked && !pdc.client && closes == initial_closes + 3);

    memset(&pdc, 0, sizeof(pdc));
    pdc_poll();
    if (watch_pdc) {
        sub_server(NULL, false, 0x24, 1, 0, QRTR_NODE_MPSS, 29);
        sub_server(NULL, true, 0x24, 1, 0, QRTR_NODE_MPSS, 28);
    }
    assert(pdc.waiting && !pdc.done);
    pdc_port = 0;
    if (watch_pdc) {
        sub_server(NULL, false, 0x24, 1, 0, QRTR_NODE_MPSS, 28);
    }
    pdc_port = 28;
    if (watch_pdc) {
        sub_server(NULL, true, 0x24, 1, 0, QRTR_NODE_MPSS, 28);
    }
    pdc_reply(28, 4, 0, first, sizeof(first));
    pdc_reply(28, 2, 1, ack, sizeof(ack));
    const unsigned before_reuse_poll = sub_sends;
    pdc_poll();
    assert(pdc.done && !pdc.client && !pdc.acked && !pdc.indicated &&
        sub_sends == before_reuse_poll && closes == initial_closes + 4);

    memset(&pdc, 0, sizeof(pdc));
    pdc_poll_once();
    assert(pdc.client && !pdc.announced && !pdc.waiting && !pdc.done);
    pdc_poll_once();
    assert(pdc.client && !pdc.done && sub_sends == before_reuse_poll);
    ticks += 100;
    pdc_poll_once();
    assert(pdc.done && !pdc.client && sub_sends == before_reuse_poll && closes == initial_closes + 5);

    memset(&pdc, 0, sizeof(pdc));
    pdc_poll_once();
    ticks += 100;
    sub_server(NULL, true, 0x24, 1, 0, QRTR_NODE_MPSS, 28);
    pdc_poll_once();
    assert(pdc.done && !pdc.announced && !pdc.client &&
        sub_sends == before_reuse_poll && closes == initial_closes + 6);
    modem_status.sim_state = 2;
    puts("PASS: PDC selection requires a current acknowledgement and matching indication token");
}
