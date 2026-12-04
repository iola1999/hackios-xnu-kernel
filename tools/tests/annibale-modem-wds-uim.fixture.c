static void check_active_uim_loss(bool no_card_reply)
{
    static const uint8_t start_ok[] = { 2, 4, 0, 0, 0, 0, 0, 1, 4, 0, 42, 0, 0, 0 };
    static const uint8_t settings[] = { 2, 4, 0, 0, 0, 0, 0, 0x1e, 4, 0, 8, 2, 0, 192 };
    void *uim = (void *)(uintptr_t)SLOT_UIM;
    void *wds = (void *)(uintptr_t)SLOT_WDS;
    modem_wds_manual_arg = 1;
    wds_data_wanted = false;
    modem_qmi_server_cb(uim, true, 0x0b, 1, 0, QRTR_NODE_MPSS, 4);
    modem_qmi_server_cb(wds, true, 1, 1, 0, QRTR_NODE_MPSS, 7);
    qmi_slots[SLOT_UIM].queried = true;
    qmi_slots[SLOT_NAS].online = qmi_slots[SLOT_NAS].queried = true;
    qmi_slots[SLOT_NAS].port = 5;
    modem_status.sim_state = 2;
    modem_status.reg_state = 1;

    assert(route_start(htonl(0xc6336401u)) == 0);
    route_reply(QMI_WDS_START_NET_IF, start_ok, sizeof(start_ok));
    modem_wds_poll();
    route_reply(QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
    modem_wds_route_reconcile();
    assert(route_live && ipa_ip == 0xc0000208u && modem_status.state == MODEM_STATE_DATA_CONNECTED);
    assert(wds_pkt_handle == 42 && ipa_count == 1);

    qmi_slots[SLOT_WDS].queried = false;
    modem_wds_poll();
    uint16_t old_settings = wds_pending_txn;
    assert(old_settings != 0 && wds_pending_message == QMI_WDS_GET_RUNTIME_SETTINGS);
    if (no_card_reply) {
        static const uint8_t no_card[] = {
            2, 4, 0, 0, 0, 0, 0,
            0x10, 15, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
            1, 0, 0, 0, 0, 0, 0,
        };
        assert(modem_uim_query_status() == 0);
        uint16_t txn = qmi_slots[SLOT_UIM].next_txn;
        assert(modem_uim_status_txn == txn && txn != 0);
        receive_frame(SLOT_UIM, QRTR_NODE_MPSS, 99, 2, txn, QMI_UIM_GET_CARD_STATUS,
            no_card, sizeof(no_card), false);
        receive_frame(SLOT_UIM, QRTR_NODE_MPSS, 4, 2, txn + 1, QMI_UIM_GET_CARD_STATUS,
            no_card, sizeof(no_card), false);
        assert(modem_status.sim_state == 2 && modem_uim_status_txn == txn && ipa_count == 1);
        assert(modem_status.state == MODEM_STATE_DATA_CONNECTED && ipa_ip != 0);
        puts("PASS: wrong UIM endpoint and transaction leave the original IPv4 publication count at 1");
        receive_frame(SLOT_UIM, QRTR_NODE_MPSS, 4, 2, txn, QMI_UIM_GET_CARD_STATUS,
            no_card, sizeof(no_card), false);
        assert(qmi_slots[SLOT_UIM].online && modem_status.sim_state == 0);
    } else {
        modem_qmi_server_cb(uim, false, 0x0b, 1, 0, QRTR_NODE_MPSS, 4);
    }
    assert(!modem_status.ipv4_addr && !ipa_ip && ipa_count == 2);
    assert(modem_status.state != MODEM_STATE_DATA_CONNECTED && modem_status.mtu == 1500);
    modem_wds_route_reconcile();
    assert(!route_live && route_removals == 1 && wds_pkt_handle == 42);
    receive_wds(QRTR_NODE_MPSS, 7, old_settings, QMI_WDS_GET_RUNTIME_SETTINGS, settings, sizeof(settings));
    assert(!ipa_ip && ipa_count == 2);

    modem_wds_poll();
    assert(wds_pending_txn != 0 && sent[sent_count - 1] == QMI_WDS_STOP_NET_IF);
    assert(wds_pkt_handle == 42 && !ipa_ip && !route_live);

    static const uint8_t card_ready[] = {
        2, 4, 0, 0, 0, 0, 0,
        0x10, 29, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 1,
        1, 0, 0, 0, 0, 1,
        2, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    };
    static const uint8_t registered[] = { 2, 4, 0, 0, 0, 0, 0, 1, 6, 0, 1, 0, 0, 0, 1, 8 };
    if (!no_card_reply) {
        modem_qmi_server_cb(uim, true, 0x0b, 1, 0, QRTR_NODE_MPSS, 4);
    }
    assert(modem_uim_query_status() == 0 && modem_uim_status_txn != 0);
    receive_frame(SLOT_UIM, QRTR_NODE_MPSS, 4, 2, modem_uim_status_txn, QMI_UIM_GET_CARD_STATUS,
        card_ready, sizeof(card_ready), false);
    assert(wds_refresh == WDS_REFRESH_NAS);
    assert(modem_qmi_send(SLOT_NAS, QMI_NAS_GET_SERVING_SYSTEM, NULL, 0) == 0 && nas_serving_txn != 0);
    modem_nas_receive(0, 5, 2, nas_serving_txn, QMI_NAS_GET_SERVING_SYSTEM, registered, sizeof(registered));
    assert(wds_refresh == WDS_REFRESH_NONE);
    unsigned sends = sent_count;
    lck_mtx_lock(&modem_lock);
    assert(modem_wds_request(true) == EBUSY);
    lck_mtx_unlock(&modem_lock);
    assert(wds_pkt_handle == 42 && sent_count == sends && !wds_data_wanted && !ipa_ip);
    route_reply(QMI_WDS_STOP_NET_IF, start_ok, 7);
    assert(!wds_pkt_handle);
    lck_mtx_lock(&modem_lock);
    assert(modem_wds_request(true) == 0);
    lck_mtx_unlock(&modem_lock);
    assert(sent_count == sends + 1 && sent[sends] == QMI_WDS_START_NET_IF && !ipa_ip);
    puts(no_card_reply ? "PASS: UIM no-card response withdraws active IPv4 and preserves WDS Stop" :
        "PASS: UIM endpoint loss withdraws active IPv4 and preserves WDS Stop");
}
