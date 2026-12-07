static void test_uim_lifecycle(void) {
    uim_server(true, 42);
    /* Seed the published result of a prior UIM read; this test only drives service events. */
    modem_status.sim_state = 2;
    modem_uim_status_txn = 11;
    uim_server(false, 99);
    assert(published_sim == 2 && modem_uim_status_txn == 11);
    uim_server(false, 42);
    assert(!published_sim && !modem_status.sim_state && !modem_uim_status_txn);
    uim_server(true, 42);
    modem_status.sim_state = 1;
    modem_uim_status_txn = 12;
    uim_server(true, 43);
    assert(!published_sim && !modem_status.sim_state && !modem_uim_status_txn);
    assert(qmi_slots[SLOT_UIM].online && qmi_slots[SLOT_UIM].port == 43 &&
        !qmi_slots[SLOT_UIM].queried);
    modem_status.sim_state = 1;
    modem_uim_status_txn = 13;
    qmi_slots[SLOT_UIM].queried = true;
    unsigned published_before_duplicate = published_sim;
    uim_server(true, 43);
    assert(published_sim == published_before_duplicate && modem_status.sim_state == 1);
    assert(modem_uim_status_txn == 13 && qmi_slots[SLOT_UIM].queried);
}

static uint8_t card[] = {
    2,4,0, 0,0,0,0,                      /* Success. */
    0x10,29,0, 0,0, 0xff,0xff, 0xff,0xff, 0xff,0xff, 1,  /* Primary GW selects slot 0/app 0. */
    1,0,0,0,0,1,                        /* One present card, one app. */
    2,7,0,0,0,0,0,0,0,0,0,0,0,0,        /* USIM READY, zero identifier bytes. */
    0x12,2,0, 1,1,                     /* One valid card. */
    0x15,2,0, 1,0,                     /* One idle card. */
};
static uint8_t physical[] = {2,4,0,0,0,0,0, 0x10,11,0,1, 2,0,0,0, 1,0,0,0, 1,0};

static void test_subscription_card_change(void)
{
    uint32_t saved_pdc_port = pdc_port;
    pdc_port = 0;
    modem_nas_trace_arg = 0;
    qmi_slots[SLOT_UIM].port = 43;
    const unsigned notices[] = {0x32, 0x48, QMI_UIM_GET_CARD_STATUS};
    const uint8_t success[] = {2, 4, 0, 0, 0, 0, 0};
    for (unsigned i = 0; i < sizeof(notices) / sizeof(notices[0]); i++) {
        memset(&nas_sub, 0, sizeof(nas_sub));
        qmi_slots[SLOT_UIM].queried = true;
        uim_events.card_txn = 0;
        nas_trace.ready = i + 1;
        sub_poll();
        assert(nas_sub.pending);
        const uint8_t *body = i == 1 ? physical : card;
        size_t len = i == 1 ? sizeof(physical) : sizeof(card);
        uint8_t flags = i == 2 ? QMI_RESPONSE : QMI_INDICATION;
        uint16_t txn = flags == QMI_RESPONSE ? 16 : 0;
        if (flags == QMI_INDICATION) {
            body += sizeof(success);
            len -= sizeof(success);
        }
        uim_events.card_txn = txn;
        uim_rx(0, 44, flags, txn, notices[i], body, len, false);
        assert(!nas_sub.done);
        uim_rx(0, 43, flags, txn, notices[i], body, len, false);
        assert(nas_sub.done && modem_status.sim_state == 2);
        sub_reply(81, 1, NAS_BIND_SUBSCRIPTION, success, sizeof(success));
        assert(nas_sub.message == NAS_BIND_SUBSCRIPTION);
        unsigned sent = sub_sends, closed = closes;
        sub_poll();
        assert(sub_sends == sent && closes == closed + 1);
        sub_poll();
        assert(sub_sends == sent);
    }
    pdc_port = saved_pdc_port;
}

static void test_subscription_nas_port_reuse(void)
{
    uint32_t saved_pdc_port = pdc_port;
    pdc_port = 0;
    memset(&nas_sub, 0, sizeof(nas_sub));
    qmi_slots[SLOT_UIM].queried = true;
    uim_events.card_txn = 0;
    nas_trace.ready = 1;
    sub_poll();
    assert(nas_sub.pending && nas_sub.port == 81);
    advertise(true, QRTR_NODE_MPSS, 81);
    advertise(false, QRTR_NODE_MPSS, 82);
    assert(!nas_sub.done);

    /* Removal and re-advertisement may both precede the next worker iteration. */
    advertise(false, QRTR_NODE_MPSS, 81);
    advertise(true, QRTR_NODE_MPSS, 81);
    const uint8_t success[] = {2, 4, 0, 0, 0, 0, 0};
    sub_reply(81, 1, NAS_BIND_SUBSCRIPTION, success, sizeof(success));
    assert(nas_sub.done && nas_sub.message == NAS_BIND_SUBSCRIPTION);
    unsigned sent = sub_sends, closed = closes;
    sub_poll();
    assert(sub_sends == sent && closes == closed + 1);
    lck_mtx_lock(&modem_lock);
    modem_nas_trace_dms_lost();
    lck_mtx_unlock(&modem_lock);
    assert(!nas_trace.ready && !modem_observation.ready_interval);
    pdc_port = saved_pdc_port;
}

static void test_uim_loc_status_lifecycle(void)
{
    modem_nas_trace_arg = modem_pin_verify_arg = modem_wds_manual_arg = 0;
    modem_uim_extended_arg = modem_bb_arg = 0;
    modem_no_wds_arg = 1;
    qmi_slots[SLOT_UIM].qrtr_port = &uim_sends;
    unsigned pin_before = pin_sends, wds_before = wds_sends;

    const uint8_t present[] = {
        2,4,0, 0,0,0,0,
        0x10,29,0, 0,0, 0xff,0xff, 0xff,0xff, 0xff,0xff, 1,
        1,0,0,0,0,1,
        2,2,0,0,0,0,0,0,1,3,10,0,0,0,
    };
    uim_server(true, 73);
    uim_rx(0, 73, 2, send_uim(0x2f), 0x2f, present, sizeof(present), false);
    assert(strstr(published_loc, "uim_card=1 uim_err=0 "));
    uim_server(true, 73);
    uim_server(false, 74);
    assert(strstr(published_loc, "uim_card=1 uim_err=0 "));
    uim_server(false, 73);
    assert(strstr(published_loc, "uim_card=255 uim_err=255 ") && "UIM withdrawal must forget the old card");

    uim_server(true, 74);
    uim_rx(0, 74, 2, send_uim(0x2f), 0x2f, present, sizeof(present), false);
    uim_server(true, 75);
    assert(strstr(published_loc, "uim_card=255 uim_err=255 ") && "UIM replacement must forget the old card");

    uim_rx(0, 75, 2, send_uim(0x2f), 0x2f, present, sizeof(present), false);
    modem_ssr_forget_clients();
    assert(strstr(published_loc, "uim_card=255 uim_err=255 ") && "SSR must forget the old card");

    const uint8_t absent[] = {
        2,4,0, 0,0,0,0,
        0x10,15,0, 0xff,0xff, 0xff,0xff, 0xff,0xff, 0xff,0xff, 1,
        0,0,0,0,0,0,
    };
    uim_server(true, 76);
    uim_rx(0, 76, 2, send_uim(0x2f), 0x2f, absent, sizeof(absent), false);
    assert(strstr(published_loc, "uim_card=0 uim_err=0 ") && "New UIM result must replace the unknown state");
    assert(pin_sends == pin_before && wds_sends == wds_before);
    puts("PASS: UIM diagnostic status follows endpoint and MPSS session lifetimes");
}

static void report_card(void)
{
    uim_rx(0, 43, 2, send_uim(0x2f), 0x2f, card, sizeof(card), false);
}

static void report_physical(void)
{
    uim_rx(0, 43, 2, send_uim(0x47), 0x47, physical, sizeof(physical), false);
}

static struct annibale_modem_observation snapshot(void)
{
    struct annibale_modem_observation read = {0};
    unsigned nas_before = sends, uim_before = uim_sends;
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_OBSERVATION, (caddr_t)&read, FREAD, NULL) == 0);
    assert(sends == nas_before && uim_sends == uim_before);
    return read;
}

static void poll_services(void);

static void test_uim_duplicate_announcement_reply(void)
{
    modem_nas_trace_arg = 1;
    modem_pin_verify_arg = 0;
    modem_no_wds_arg = modem_bb_arg = modem_uim_extended_arg = 0;
    modem_wds_manual_arg = 1;
    uim_server(false, 43);
    uim_server(true, 43);
    qmi_slots[SLOT_UIM].qrtr_port = &uim_sends;
    wds_refresh = WDS_REFRESH_UIM;
    poll_services();
    static const uint8_t registered[] = {2,4,0,0,0,0,0};
    uim_rx(0, 43, 2, last_uim_event_txn, 0x2e, registered, sizeof(registered), false);
    uim_rx(0, 43, 2, nas_trace.slots_txn, 0x47, physical, sizeof(physical), false);
    uint16_t status_txn = modem_uim_status_txn;
    assert(status_txn && nas_trace.card_txn == status_txn);
    unsigned expected_uim_sends = uim_sends;
    uim_server(true, 43);
    poll_services();
    assert(uim_sends == expected_uim_sends && modem_uim_status_txn == status_txn &&
        nas_trace.card_txn == status_txn && "duplicate announcement let the worker supersede a pending UIM read");
    uim_rx(0, 43, 2, status_txn, 0x2f, card, sizeof(card), false);
    assert(!modem_uim_status_txn && nas_trace.ready);
    assert(wds_refresh == WDS_REFRESH_NAS);

    modem_ssr_forget_clients();
    assert(!modem_uim_status_txn && !nas_trace.card_txn && !qmi_slots[SLOT_UIM].queried);
    uim_server(true, 43);
    poll_services();
    uint16_t recovery_txn = modem_uim_status_txn;
    assert(recovery_txn != 0 && recovery_txn != status_txn && nas_trace.card_txn == recovery_txn);
    uim_rx(0, 43, 2, status_txn, 0x2f, card, sizeof(card), false);
    assert(modem_uim_status_txn == recovery_txn && !nas_trace.ready && wds_refresh == WDS_REFRESH_UIM);
    uim_rx(0, 43, 2, nas_trace.slots_txn, 0x47, physical, sizeof(physical), false);
    uim_rx(0, 43, 2, recovery_txn, 0x2f, card, sizeof(card), false);
    assert(!modem_uim_status_txn && nas_trace.ready && wds_refresh == WDS_REFRESH_NAS);
    puts("PASS: repeated UIM announcement preserves the pending read and SSR still rearms polling");
}

static void test_ready_notice_worker(void)
{
    uint8_t notice[sizeof(card) - 7];
    memcpy(notice, card + 7, sizeof(notice));
    notice[39 - 7] = 0x11;
    for (unsigned manual = 0; manual != 2; manual++) {
        modem_ssr_forget_clients();
        modem_boot_arg = 3;
        modem_nas_trace_arg = 1;
        modem_pin_verify_arg = modem_wds_manual_arg = manual;
        modem_no_wds_arg = !manual;
        modem_pin.status = (struct annibale_modem_pin_status){0};
        qmi_slots[SLOT_DMS].online = false;
        qmi_slots[SLOT_UIM].qrtr_port = &uim_sends;
        unsigned port = 73u + manual;
        uim_server(true, port);
        advertise(true, 0, 17);
        poll_services();
        uim_rx(0, port, 2, nas_trace.slots_txn, 0x47, physical, sizeof(physical), false);
        uim_rx(0, port, 2, nas_trace.card_txn, 0x2f, card, sizeof(card), false);
        uint64_t ready = snapshot().ready_interval;
        assert(ready);
        rx(0, 17, 2, send_qmi(0x24, 0), 0x24, success, sizeof(success), false);
        assert(snapshot().nas_source == ANNIBALE_MODEM_NAS_MATCHED_REPLY);
        if (manual) {
            assert(wds_refresh == WDS_REFRESH_NONE);
        }

        uint16_t old_nas = send_qmi(0x24, 0);
        unsigned pin_before = pin_sends, wds_before = wds_sends;
        unsigned before = uim_sends;
        uim_rx(0, port, 4, 0, 0x32, notice, sizeof(notice), false);
        rx(0, 17, 2, old_nas, 0x24, success, sizeof(success), false);
        assert(!snapshot().ready_interval && snapshot().nas_registration == UINT8_MAX);
        poll_services();
        uint16_t old_card = nas_trace.card_txn;
        assert(old_card && uim_sends == before + 2 && "worker must issue one slot and card query after the notice");
        before = uim_sends;
        uim_rx(0, port, 4, 0, 0x32, notice, sizeof(notice), false);
        poll_services();
        uint16_t new_card = nas_trace.card_txn;
        assert(new_card && new_card != old_card && uim_sends == before + 2);
        uim_rx(0, port, 2, old_card, 0x2f, card, sizeof(card), false);
        assert(!snapshot().ready_interval);
        uim_rx(0, port, 2, new_card, 0x2f, card, sizeof(card), false);
        assert(snapshot().ready_interval > ready && snapshot().nas_registration == UINT8_MAX);
        before = uim_sends;
        poll_services();
        assert(nas_serving_txn && uim_sends == before);
        rx(0, 17, 2, nas_serving_txn, 0x24, success, sizeof(success), false);
        assert(snapshot().nas_source == ANNIBALE_MODEM_NAS_MATCHED_REPLY);
        assert(pin_sends == pin_before && wds_sends == wds_before);
        puts(manual ? "PASS: manual WDS trace confirms READY via worker after repeated card notices" :
            "PASS: standalone trace confirms READY via worker after repeated card notices");
    }
}

static void test_ps_attach_trace(void)
{
    uint8_t packet[sizeof(success)];
    memcpy(packet, success, sizeof(packet));
    packet[11] = 1; /* CS Attached is independent of the following PS Attach. */
    puts("PS ATTACH CASES BEGIN");
    rx(0, 17, 2, send_qmi(0x24, 0), 0x24, packet, sizeof(packet), false);

    packet[12] = 1;
    uint16_t transaction = send_qmi(0x24, 0);
    rx(1, 17, 2, transaction, 0x24, packet, sizeof(packet), false);
    rx(0, 18, 2, transaction, 0x24, packet, sizeof(packet), false);
    rx(0, 17, 2, transaction - 1, 0x24, packet, sizeof(packet), false);
    rx(0, 17, 2, transaction, 0x24, packet, sizeof(packet), true);
    assert(nas_serving_txn == transaction);
    rx(0, 17, 2, transaction, 0x24, packet, sizeof(packet), false);

    packet[12] = 2;
    transaction = send_qmi(0x24, 0);
    rx(0, 17, 4, 0, 0x24, packet + 7, sizeof(packet) - 7, false);
    packet[12] = 1;
    rx(0, 17, 2, transaction, 0x24, packet, sizeof(packet), false);

    packet[12] = 0xff;
    rx(0, 17, 2, send_qmi(0x24, 0), 0x24, packet, sizeof(packet), false);

    packet[12] = 1;
    packet[3] = 1;
    packet[5] = 70;
    rx(0, 17, 2, send_qmi(0x24, 0), 0x24, packet, sizeof(packet), false);
    packet[3] = packet[5] = 0;
    rx(0, 17, 2, send_qmi(0x24, 0), 0x24, packet, sizeof(packet) - 1, false);
    puts("PS ATTACH CASES END");
}

static void test_snapshot(void)
{
    struct annibale_modem_observation snap = {0};
    modem_nas_trace_arg = 0;
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_OBSERVATION, (caddr_t)&snap, FREAD, NULL) == ENOTSUP);
    effective_uid = 501;
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_OBSERVATION, (caddr_t)&snap, FREAD, NULL) == EPERM);
    effective_uid = 0;
    assert(modem_dev_ioctl(0, ANNIBALE_MODEM_IOC_OBSERVATION, (caddr_t)&snap, FWRITE, NULL) == EBADF);

    modem_nas_trace_arg = 1;
    advertise(true, 0, 17);
    uim_server(true, 43);
    modem_ssr_forget_clients();
    uint64_t session = snapshot().mpss_session;
    assert(session > 0);
    snap = snapshot();
    assert(snap.primary_gw == ANNIBALE_MODEM_GW_UNKNOWN && snap.nas_registration == UINT8_MAX);
    card[10] = card[11] = 0;
    card[14] = card[15] = 0xff;
    card[26] = 7;
    report_card();
    snap = snapshot();
    assert(snap.primary_gw == ANNIBALE_MODEM_GW_ASSIGNED && !snap.target_confirmed &&
        !snap.app_state && !snap.ready_interval);
    report_physical();
    card[10] = card[11] = 0xff;
    card[14] = card[15] = 0;
    report_card();
    assert(nas_trace.role == 2 && nas_trace.ready);
    rx(0, 17, 2, send_qmi(0x24, 0), 0x24, success, sizeof(success), false);
    rx(0, 17, 4, 0, 0x24, serving, sizeof(serving), false);
    snap = snapshot();
    assert(!snap.ready_interval && snap.nas_registration == UINT8_MAX && !snap.nas_ticks);
    card[14] = card[15] = 0xff;
    report_card();
    snap = snapshot();
    assert(snap.primary_gw == ANNIBALE_MODEM_GW_UNASSIGNED && snap.uim_ticks != 0);
    assert(snap.pin1_retries == UINT8_MAX && snap.app_state == 0);

    card[10] = card[11] = 0;
    card[14] = card[15] = 0xff;
    card[26] = 2;
    card[32] = 0;
    card[33] = 1;
    card[34] = 0;
    card[48] = 1;
    report_card();
    snap = snapshot();
    assert(!snap.target_confirmed && !snap.pin1_state && snap.pin1_retries == UINT8_MAX);
    card[48] = 0;
    uim_rx(0, 43, 2, send_uim(0x2f), 0x2f, card, sizeof(card) - 5, false);
    assert(!snapshot().target_confirmed);
    report_card();
    snap = snapshot();
    assert(snap.primary_gw == ANNIBALE_MODEM_GW_ASSIGNED && snap.app_state == 2);
    assert(snap.target_confirmed && snap.pin1_state == 1 && snap.pin1_retries == 0 && !snap.ready_interval);
    const struct annibale_modem_observation cached = snapshot();
    assert(!memcmp(&snap, &cached, sizeof(snap)));

    uint16_t early = send_qmi(0x24, 0);
    card[26] = 7;
    card[32] = 1; /* UPIN replaces PIN1. */
    report_card();
    assert(snapshot().ready_interval != 0);
    rx(0, 17, 2, early, 0x24, success, sizeof(success), false);
    snap = snapshot();
    assert(snap.pin1_state == 0 && snap.pin1_retries == UINT8_MAX);
    assert(snap.nas_registration == UINT8_MAX && !snap.nas_ticks);

    uint16_t in_interval = send_qmi(0x24, 0);
    rx(0, 17, 2, in_interval, 0x24, success, sizeof(success), false);
    snap = snapshot();
    assert(snap.nas_registration == 1 && snap.nas_ticks != 0 &&
        snap.nas_source == ANNIBALE_MODEM_NAS_MATCHED_REPLY);
    test_ps_attach_trace();
    rx(0, 17, 4, 0, 0x24, serving, sizeof(serving), false);
    assert(snapshot().nas_source == ANNIBALE_MODEM_NAS_INDICATION);

    const uint8_t failed[] = {2,4,0, 1,0,1,0};
    rx(0, 17, 2, send_qmi(0x24, 0), 0x24, failed, sizeof(failed), false);
    assert(snapshot().nas_registration == UINT8_MAX && !snapshot().nas_ticks);

    /* A same-index READY notice can describe a replacement. Require a new card reply. */
    modem_boot_arg = 3;
    modem_pin_verify_arg = modem_wds_manual_arg = 1;
    modem_no_wds_arg = 0;
    modem_pin.status = (struct annibale_modem_pin_status){0};
    uint64_t old_ready = snapshot().ready_interval;
    const uint8_t searching[] = {2,4,0,0,0,0,0, 1,6,0,2,0,0,0,1,8};
    const uint8_t old_ps_info[39] = {2,4,0,0,0,0,0, 0x4b,29,0, 1,2};
    modem_nas_system_info_arg = 1;
    system_send_error = 0;
    nas_trace.system_info_attempted = false;
    rx(0, 17, 2, send_qmi(0x24, 0), 0x24, searching, sizeof(searching), false);
    uint16_t old_info = nas_trace.system_info_txn;
    assert(old_info);
    uint16_t old_card = send_uim(0x2f);
    uint16_t old_nas = send_qmi(0x24, 0);
    qmi_slots[SLOT_NAS].queried = true;
    uint8_t notice[sizeof(card) - 7];
    memcpy(notice, card + 7, sizeof(notice));
    notice[39 - 7] = 0x11; /* Validity in a STATUS_CHANGE indication. */
    uim_rx(0, 43, 4, 0, 0x32, notice, sizeof(notice), false);
    assert(nas_trace.ready == old_ready && !snapshot().ready_interval && !snapshot().target_confirmed);
    assert(!nas_trace.system_info_txn);
    rx(0, 17, 2, old_info, 0x4d, old_ps_info, sizeof(old_ps_info), false);
    uim_rx(0, 43, 2, old_card, 0x2f, card, sizeof(card), false);
    assert(snapshot().primary_gw == ANNIBALE_MODEM_GW_UNKNOWN);
    rx(0, 17, 2, old_nas, 0x24, success, sizeof(success), false);
    rx(0, 17, 4, 0, 0x24, serving, sizeof(serving), false);
    assert(snapshot().nas_registration == UINT8_MAX);

    uint16_t before_new_ready = send_qmi(0x24, 0);
    uim_rx(0, 43, 4, 0, 0x32, notice, sizeof(notice), false);
    report_card();
    snap = snapshot();
    assert(snap.target_confirmed && snap.ready_interval > old_ready);
    assert(snap.nas_registration == UINT8_MAX && !qmi_slots[SLOT_NAS].queried);
    uint64_t new_ready = snap.ready_interval;
    poll_services();
    uint16_t current_nas = nas_serving_txn;
    assert(current_nas && current_nas != before_new_ready && nas_trace.serving_ready == new_ready);
    rx(0, 17, 2, before_new_ready, 0x24, success, sizeof(success), false);
    assert(nas_serving_txn == current_nas && snapshot().nas_registration == UINT8_MAX);
    rx(0, 17, 2, current_nas, 0x24, success, sizeof(success), false);
    snap = snapshot();
    assert(snap.ready_interval == new_ready && snap.nas_registration == 1 &&
        snap.nas_source == ANNIBALE_MODEM_NAS_MATCHED_REPLY);

    advertise(true, 0, 18);
    rx(0, 17, 2, current_nas, 0x24, success, sizeof(success), false);
    assert(!snapshot().ready_interval && snapshot().nas_registration == UINT8_MAX);
    advertise(true, 0, 17);
    report_card();
    assert(snapshot().ready_interval > new_ready && snapshot().nas_registration == UINT8_MAX);

    uim_rx(0, 43, 2, send_uim(0x2f), 0x2f, failed, sizeof(failed), false);
    assert(!snapshot().target_confirmed && snapshot().primary_gw == ANNIBALE_MODEM_GW_UNKNOWN);
    report_card();
    assert(snapshot().ready_interval > new_ready);
    uint16_t obsolete = send_qmi(0x24, 0);
    modem_ssr_forget_clients();
    rx(0, 17, 2, obsolete, 0x24, success, sizeof(success), false);
    snap = snapshot();
    assert(snap.mpss_session == session + 1 && !snap.ready_interval);
    assert(snap.primary_gw == ANNIBALE_MODEM_GW_UNKNOWN && !snap.uim_ticks);
    assert(snap.nas_registration == UINT8_MAX && !snap.nas_ticks);
    puts("PASS: root-only cached UIM/NAS observation and READY/SSR generation boundaries");
    test_ready_notice_worker();
}

static void test_uim_event_registration(void)
{
    static const uint8_t not_ready[] = {2,4,0,1,0,52,0};
    static const uint8_t success[] = {2,4,0,0,0,0,0};
    static const uint8_t with_mask[] = {2,4,0,0,0,0,0,0x10,4,0,0x11,0,0,0};
    static const uint8_t invalid_mask[] = {2,4,0,0,0,0,0,0x10,1,0,0x11};
    static const uint8_t partial_mask[] = {2,4,0,0,0,0,0,0x10,4,0,0x10,0,0,0};
    static const uint8_t contradictory[] = {2,4,0,0,0,52,0};
    modem_nas_trace_arg = 1;
    modem_pin_verify_arg = 0;
    modem_bb_arg = modem_uim_extended_arg = 0;
    modem_no_wds_arg = 1;
    qmi_slots[SLOT_DMS].online = qmi_slots[SLOT_NAS].online = false;
    uim_server(false, 43);
    uim_server(true, 43);
    qmi_slots[SLOT_UIM].qrtr_port = &uim_sends;

    const unsigned before = uim_event_sends;
    poll_services();
    assert(uim_event_sends == before + 1 && qmi_slots[SLOT_UIM].queried);
    uint16_t registration = last_uim_event_txn;
    const uint16_t card_request = nas_trace.card_txn;
    uim_server(true, 43);
    poll_services();
    assert(uim_event_sends == before + 1 && nas_trace.card_txn == card_request);
    uim_rx(0, 43, 2, registration, 0x2e, not_ready, sizeof(not_ready), false);
    assert(nas_trace.card_txn == card_request);
    ticks += 100;
    poll_services();
    assert(uim_event_sends == before + 2 && "transient UIM registration failure must rearm the event request");
    assert(nas_trace.card_txn == card_request && qmi_slots[SLOT_UIM].queried);
    uim_rx(0, 43, 2, nas_trace.slots_txn, 0x47, physical, sizeof(physical), false);
    card[26] = 2;
    uim_rx(0, 43, 2, card_request, 0x2f, card, sizeof(card), false);
    assert(snapshot().primary_gw == ANNIBALE_MODEM_GW_ASSIGNED && snapshot().app_state == 2);

    registration = last_uim_event_txn;
    uim_rx(0, 43, 2, registration, 0x2e, contradictory, sizeof(contradictory), false);
    uim_rx(0, 43, 2, registration, 0x2e, invalid_mask, sizeof(invalid_mask), false);
    uim_rx(0, 44, 2, registration, 0x2e, success, sizeof(success), false);
    assert(uim_events.txn == registration);
    ticks = uim_events.deadline + 1;
    uim_rx(0, 43, 2, registration, 0x2e, success, sizeof(success), false);
    assert(uim_events.txn == registration);
    poll_services();
    assert(uim_event_sends == before + 3 && last_uim_event_txn != registration);
    uim_rx(0, 43, 2, registration, 0x2e, success, sizeof(success), false);
    assert(uim_events.txn == last_uim_event_txn);
    qmi_slots[SLOT_UIM].queried = false;
    poll_services();
    const uint16_t pending_card = nas_trace.card_txn;
    const uint16_t pending_slots = nas_trace.slots_txn;
    const unsigned sends_before_recovery = uim_sends;
    uim_rx(0, 43, 2, last_uim_event_txn, 0x2e, with_mask, sizeof(with_mask), false);
    assert(!uim_events.txn && !uim_events.attempts_left && uim_events.refresh_attempts_left);
    poll_services();
    assert(uim_sends == sends_before_recovery && nas_trace.card_txn == pending_card);
    uim_rx(0, 43, 2, pending_slots, 0x47, physical, sizeof(physical), false);
    uim_rx(0, 43, 2, pending_card, 0x2f, card, sizeof(card), false);
    assert(snapshot().app_state == 2);
    uim_card_send_error = EBUSY;
    poll_services();
    assert(uim_events.refresh_attempts_left && "failed card send must retain the recovery read");
    const uint16_t recovery_slots = nas_trace.slots_txn;
    uim_card_send_error = 0;
    poll_services();
    assert(uim_event_sends == before + 3 && uim_sends == sends_before_recovery + 3);
    assert(nas_trace.slots_txn == recovery_slots);
    uim_rx(0, 43, 2, recovery_slots, 0x47, physical, sizeof(physical), false);
    card[26] = 7;
    uim_rx(0, 43, 2, nas_trace.card_txn, 0x2f, card, sizeof(card), false);
    assert(snapshot().ready_interval != 0);
    poll_services();
    assert(uim_sends == sends_before_recovery + 3);

    uim_server(true, 44);
    poll_services();
    assert(uim_event_sends == before + 4);
    const unsigned initial_sends = uim_sends;
    uim_rx(0, 44, 2, last_uim_event_txn, 0x2e, success, sizeof(success), false);
    assert(!uim_events.txn && !uim_events.attempts_left && !uim_events.refresh_attempts_left);
    poll_services();
    assert(uim_sends == initial_sends);

    uim_server(true, 45);
    poll_services();
    uim_rx(0, 45, 2, last_uim_event_txn, 0x2e, not_ready, sizeof(not_ready), false);
    ticks += 100;
    poll_services();
    assert(uim_event_sends == before + 6);
    const unsigned partial_sends = uim_sends;
    uim_rx(0, 45, 2, last_uim_event_txn, 0x2e, partial_mask, sizeof(partial_mask), false);
    assert(!uim_events.txn && !uim_events.attempts_left && !uim_events.refresh_attempts_left);
    poll_services();
    assert(uim_sends == partial_sends);

    modem_ssr_forget_clients();
    for (unsigned i = 0; i < 3; i++) {
        poll_services();
        assert(uim_event_sends == before + 7 + i);
        ticks = uim_events.deadline + 1;
    }
    poll_services();
    assert(uim_event_sends == before + 9 && !uim_events.txn);
    puts("PASS: UIM event retry, timeout, endpoint and SSR independently of card status");
}

static void test_mapping_dms_refresh(void);

static void test_mapping_order_worker(void)
{
    modem_nas_trace_arg = 1;
    modem_pin_verify_arg = 0;
    modem_bb_arg = modem_uim_extended_arg = 0;
    modem_no_wds_arg = 1;
    qmi_slots[SLOT_DMS].online = qmi_slots[SLOT_NAS].online = false;
    uim_server(false, qmi_slots[SLOT_UIM].port);
    qmi_slots[SLOT_UIM].qrtr_port = &uim_sends;
    card[10] = card[11] = 0;
    card[14] = card[15] = 0xff;
    card[26] = 7;
    card[48] = 0;

    for (unsigned order = 0; order <= 2; order++) {
        unsigned port = 61u + order;
        uim_server(true, port);
        poll_services();
        uint16_t map_txn = nas_trace.slots_txn;
        uint16_t card_txn = nas_trace.card_txn;
        assert(map_txn != 0 && card_txn != 0 && qmi_slots[SLOT_UIM].queried);
        unsigned before = uim_sends;

        if (order == 0) {
            uim_rx(0, port, 2, map_txn, 0x47, physical, sizeof(physical), false);
            poll_services();
            assert(uim_sends == before && nas_trace.card_txn == card_txn);
            uim_rx(0, port, 2, card_txn, 0x2f, card, sizeof(card), false);
        } else {
            uim_rx(0, port, 2, card_txn, 0x2f, card, sizeof(card), false);
            assert(snapshot().primary_gw == ANNIBALE_MODEM_GW_ASSIGNED && !snapshot().ready_interval);
            if (order == 2) {
                card_txn = send_uim(0x2f);
                before = uim_sends;
            }
            uim_rx(0, port, 2, map_txn, 0x47, physical, sizeof(physical), false);
            assert(!snapshot().ready_interval);
            poll_services();
            if (order == 1) {
                assert(uim_sends == before + 1 && "worker must issue one new card query after confirming the mapping");
                assert(nas_trace.card_txn != 0 && nas_trace.card_txn != card_txn);
                uim_rx(0, port, 2, card_txn, 0x2f, card, sizeof(card), false);
                assert(!snapshot().ready_interval);
                card_txn = nas_trace.card_txn;
            } else {
                assert(uim_sends == before && nas_trace.card_txn == card_txn);
            }
            uim_rx(0, port, 2, card_txn, 0x2f, card, sizeof(card), false);
        }
        assert(snapshot().ready_interval != 0);
        const unsigned settled = uim_sends;
        poll_services();
        assert(uim_sends == settled);
        uim_server(false, port);
    }

    uim_server(true, 64);
    poll_services();
    const uint16_t old_map = nas_trace.slots_txn;
    uim_rx(0, 64, 2, nas_trace.card_txn, 0x2f, card, sizeof(card), false);
    uim_server(false, 64);
    unsigned before = uim_sends;
    uim_rx(0, 64, 2, old_map, 0x47, physical, sizeof(physical), false);
    poll_services();
    assert(uim_sends == before && !nas_trace.have_mapping && !snapshot().ready_interval);
    uim_server(true, 64);
    poll_services();
    before = uim_sends;
    uim_rx(0, 64, 2, old_map, 0x47, physical, sizeof(physical), false);
    poll_services();
    assert(uim_sends == before && !nas_trace.have_mapping && !snapshot().ready_interval);
    uim_server(false, 64);
    uim_server(true, 65);
    poll_services();
    uim_rx(0, 65, 2, nas_trace.card_txn, 0x2f, card, sizeof(card), false);
    uim_rx(0, 65, 2, nas_trace.slots_txn, 0x47, physical, sizeof(physical), false);
    before = uim_sends;
    uim_card_send_error = EBUSY;
    poll_services();
    uim_card_send_error = 0;
    assert(uim_sends == before + 1 && !nas_trace.card_txn);
    poll_services();
    assert(uim_sends == before + 1 && !snapshot().ready_interval);
    puts("PASS: UIM worker joins unordered card and slot replies without stale readiness");
    test_mapping_dms_refresh();
}

static void dms_rx(unsigned, unsigned, uint8_t, uint16_t, uint16_t, const uint8_t *, uint16_t, int);
static uint16_t dms_get_mode(void);

static void test_mapping_dms_refresh(void)
{
    static const uint8_t online[] = {2,4,0,0,0,0,0,1,1,0,0};
    uim_server(false, qmi_slots[SLOT_UIM].port);
    uim_server(true, 71);
    poll_services();
    uim_rx(0, 71, 2, nas_trace.card_txn, 0x2f, card, sizeof(card), false);
    uim_rx(0, 71, 2, nas_trace.slots_txn, 0x47, physical, sizeof(physical), false);
    assert(!snapshot().ready_interval);
    modem_qmi_server_cb((void *)(uintptr_t)SLOT_DMS, true, 2, 1, 0, 0, 106);
    qmi_slots[SLOT_DMS].qrtr_port = &dms_sends;
    dms_rx(0, 106, 2, dms_get_mode(), 0x2d, online, sizeof(online), 0);
    assert(!qmi_slots[SLOT_UIM].queried);
    const unsigned before = uim_sends;
    poll_services();
    assert(uim_sends == before + 2 && nas_trace.card_txn);
    poll_services();
    assert(uim_sends == before + 2);
    uim_rx(0, 71, 2, nas_trace.card_txn, 0x2f, card, sizeof(card), false);
    assert(snapshot().ready_interval != 0);
    puts("PASS: DMS Online reuses the pending mapping refresh without a duplicate card query");
}

static int enrollment_control(int *token, bool write)
{
    struct sysctl_req req = write ? (struct sysctl_req){.newptr = (user_addr_t)(uintptr_t)token, .newlen = sizeof(*token)} :
        (struct sysctl_req){.oldptr = token, .oldlen = sizeof(*token)};
    return modem_enroll_sysctl(NULL, NULL, 0, &req);
}

static void test_primary_gw_enrollment(const uint8_t *mapped, size_t map_len, uint8_t *card, size_t card_len)
{
    enum { USIM_STATE = 41, USIM_AID = 47, USIM_PIN1 = 49 };
    const uint8_t online[] = {2,4,0,0,0,0,0, 1,1,0,0};
    const uint8_t ok[] = {2,4,0,0,0,0,0};
    const uint8_t reject[] = {2,4,0,1,0,48,0};
    const unsigned pin_before = pin_sends, wds_before = wds_sends;
    int token = 1;

    assert(enrollment_control(&token, true) == ENOTSUP);
    modem_enroll_arg = 1;
    modem_bb_arg = 1;
    assert(enrollment_control(&token, false) == ENOTSUP);
    assert(enrollment_control(&token, true) == ENOTSUP);
    modem_bb_arg = 0;
    uint16_t map = send_uim(0x47);
    uim_rx(0, 73, 2, map, 0x47, mapped, map_len, false);
    dms_rx(0, 106, 2, dms_get_mode(), 0x2d, online, sizeof(online), 0);
    card[USIM_PIN1] = 1;
    uim_rx(0, 73, 2, send_uim(0x2f), 0x2f, card, card_len, false);
    assert(enrollment_control(&token, false) == 0 && token == 0 && "a known PIN prompt prevents enrollment");

    card[USIM_PIN1] = 0; /* DETECTED does not yet supply a PIN status. */
    uim_rx(0, 73, 2, send_uim(0x2f), 0x2f, card, card_len, false);
    assert(enrollment_control(&token, false) == 0 && token > 0);
    effective_uid = 501;
    assert(enrollment_control(&token, true) == EPERM);
    assert(enrollment_control(&token, false) == EPERM);
    effective_uid = 0;
    assert(enrollment_control(&token, false) == 0 && token > 0);
    ticks = modem_enroll.deadline;
    assert(enrollment_control(&token, true) == EAGAIN && !modem_enroll.token);

    for (unsigned trial = 0; trial < 10; trial++) {
        /* Only the fixture resets the one-shot latch between boots. */
        modem_enroll.phase = ENROLL_UNUSED;
        uint16_t card_txn = send_uim(0x2f);
        uim_rx(0, 73, 2, card_txn, 0x2f, card, card_len, false);
        assert(enrollment_control(&token, false) == 0 && token > 0);
        unsigned before = uim_sends;
        int stale = token - 1;
        assert(enrollment_control(&stale, true) == EAGAIN && uim_sends == before);

        enroll_send_error = trial == 0 ? EIO : 0;
        assert(enrollment_control(&token, true) == enroll_send_error && uim_sends == before + 1);
        assert(enrollment_control(&token, true) == EALREADY && uim_sends == before + 1);
        uint16_t txn = qmi_slots[SLOT_UIM].next_txn;
        if (trial == 1) {
            uim_rx(0, 73, 2, txn, 0x38, reject, sizeof(reject), false);
        } else if (trial == 2) {
            ticks = modem_enroll.deadline;
            uim_rx(0, 73, 2, txn, 0x38, ok, sizeof(ok), false);
        } else if (trial == 3) {
            uim_server(true, 74);
            uim_rx(0, 74, 2, txn, 0x38, ok, sizeof(ok), false);
            uim_server(true, 73);
            uim_rx(0, 73, 2, send_uim(0x47), 0x47, mapped, map_len, false);
            dms_rx(0, 106, 2, dms_get_mode(), 0x2d, online, sizeof(online), 0);
            ++before; /* The fixture asked for a new mapping after rebind. */
        } else if (trial >= 4) {
            uim_rx(0, 74, 2, txn, 0x38, ok, sizeof(ok), false);
            uim_rx(0, 73, 4, txn, 0x38, ok, sizeof(ok), false);
            uim_rx(0, 73, 2, txn + 1, 0x38, ok, sizeof(ok), false);
            assert(uim_sends == before + 1 && modem_enroll.phase == ENROLL_REPLY);
            uim_rx(0, 73, 2, txn, 0x38, ok, sizeof(ok), false);
            assert(uim_sends == before + 2 && modem_enroll.phase == ENROLL_REREAD && !nas_trace.ready);

            if (trial == 8) {
                /* A late EVENT_REG recovery must not replace the confirming read. */
                uim_events.refresh_attempts_left = UIM_EVENT_ATTEMPTS;
                uim_events.refresh_slots_sent = true;
                uint16_t confirming = modem_enroll.txn;
                lck_mtx_lock(&modem_lock);
                modem_uim_poll_status();
                lck_mtx_unlock(&modem_lock);
                assert(uim_sends == before + 2 && nas_trace.card_txn == confirming);
                assert(uim_events.refresh_attempts_left == UIM_EVENT_ATTEMPTS);
                uim_events.refresh_attempts_left = 0;

                /* Losing NAS must not abandon an in-flight request to the unchanged UIM server. */
                advertise(true, 0, 17);
                advertise(false, 0, 17);
                advertise(true, 0, 17);
                assert(modem_enroll.phase == ENROLL_REREAD && nas_trace.card_txn == confirming);
                assert(nas_trace.observation_card_reply && !snapshot().ready_interval);
            }

            /* The same app can be announced before Get Card Status replies. */
            card[10] = 1;
            card[11] = 0;
            if (trial >= 8) {
                uint64_t deadline = modem_enroll.deadline;
                uim_rx(0, 73, 2, modem_enroll.txn, 0x2f, card, card_len, false);
                assert(modem_enroll.phase == ENROLL_REREAD && !nas_trace.ready && !modem_enroll.txn);
                if (trial == 9) {
                    ticks = deadline;
                    lck_mtx_lock(&modem_lock);
                    modem_enroll_poll();
                    lck_mtx_unlock(&modem_lock);
                    assert(modem_enroll.phase == ENROLL_FINISHED && uim_sends == before + 2);
                    card[10] = card[11] = 0xff;
                    continue;
                }
                lck_mtx_lock(&modem_lock);
                modem_enroll_poll();
                lck_mtx_unlock(&modem_lock);
                assert(uim_sends == before + 3 && modem_enroll.txn && modem_enroll.deadline == deadline);
                ++before;
            }
            card[USIM_STATE] = 7;
            card[USIM_PIN1] = 3;
            if (trial >= 5) {
                uim_rx(0, 73, 4, 0, 0x32, card + 7, card_len - 13, false);
                assert(modem_enroll.phase == ENROLL_REREAD && !nas_trace.ready);
            } else {
                card[USIM_AID] = 0x44; /* Same app index, wrong AID. */
            }
            qmi_slots[SLOT_NAS].queried = true;
            uim_rx(0, 73, 2, modem_enroll.txn, 0x2f, card, card_len, false);
            assert(qmi_slots[SLOT_NAS].queried == (trial == 4));
            assert((nas_trace.ready != 0) == (trial >= 5));
            if (trial >= 5) {
                assert(modem_enroll.phase == ENROLL_CONFIRMED && snapshot().ready_interval != 0);
                uint16_t reread = send_uim(0x2f);
                uim_rx(0, 73, 2, reread, 0x2f, card, card_len, false);
                assert(snapshot().ready_interval != 0);
                ++before;
                if (trial == 5) {
                    card[USIM_AID] = 0x44;
                    reread = send_uim(0x2f);
                    uim_rx(0, 73, 2, reread, 0x2f, card, card_len, false);
                    ++before;
                } else if (trial == 6 || trial == 8) {
                    uim_rx(0, 73, 4, 0, 0x32, card + 7, card_len - 13, false);
                } else {
                    modem_qmi_server_cb((void *)(uintptr_t)SLOT_DMS, false, 2, 1, 0, 0, 106);
                }
                assert(snapshot().ready_interval == 0);
                card[USIM_AID] = 0x22;
                reread = send_uim(0x2f);
                uim_rx(0, 73, 2, reread, 0x2f, card, card_len, false);
                ++before;
                assert(snapshot().ready_interval == 0 && modem_enroll.phase == ENROLL_FINISHED);
                if (trial == 7) {
                    modem_qmi_server_cb((void *)(uintptr_t)SLOT_DMS, true, 2, 1, 0, 0, 106);
                    qmi_slots[SLOT_DMS].qrtr_port = &dms_sends;
                    dms_rx(0, 106, 2, dms_get_mode(), 0x2d, online, sizeof(online), 0);
                }
            }
            card[USIM_AID] = 0x22;
            card[USIM_STATE] = 1;
            card[USIM_PIN1] = 0;
            card[10] = card[11] = 0xff;
            ++before; /* One read, never a second activation. */
        }
        assert(modem_enroll.phase == ENROLL_FINISHED && uim_sends == before + 1);
        assert(enrollment_control(&token, true) == EALREADY);
    }
    /* modem_enroll=2 submits the observed token from the worker, once per boot. */
    modem_enroll_arg = 2;
    modem_enroll.phase = ENROLL_UNUSED;
    uim_rx(0, 73, 2, send_uim(0x2f), 0x2f, card, card_len, false);
    assert(modem_enroll.token > 0);
    unsigned auto_before = uim_sends;
    lck_mtx_lock(&modem_lock);
    modem_enroll_poll();
    modem_enroll_poll();
    lck_mtx_unlock(&modem_lock);
    assert(uim_sends == auto_before + 1 && modem_enroll.phase == ENROLL_REPLY);
    uim_rx(0, 73, 2, qmi_slots[SLOT_UIM].next_txn, 0x38, reject, sizeof(reject), false);
    assert(modem_enroll.phase == ENROLL_FINISHED);
    modem_enroll_arg = 1;
    assert(pin_sends == pin_before && wds_sends == wds_before);
    puts("PASS: primary GW enrollment checks authorization, one shot, matched READY and card changes");
}

static void test_primary_gw_preflight(void)
{
    const uint8_t online[] = {2,4,0,0,0,0,0, 1,1,0,0};
    const uint8_t mapped[] = {
        2,4,0,0,0,0,0, 0x10,21,0, 2,
        2,0,0,0, 1,0,0,0, 1,0,
        1,0,0,0, 1,0,0,0, 2,0,
    };
    uint8_t unbound[] = {
        2,4,0,0,0,0,0,
        0x10,66,0, 0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff, 2,
        1,0,0,0,0,3,
        1,7,0,0,0,0,1,0x11, 0,3,0,0,0,0,0, /* SIM ahead of both USIMs. */
        2,1,0,0,0,0,1,0x22, 0,0,0,0,0,0,0,
        2,7,0,0,0,0,1,0x33, 0,3,0,0,0,0,0,
        2,0,0,0,3,0,
        0x15,3,0, 2,0,0,
    };
    modem_ssr_forget_clients();
    modem_boot_arg = 3;
    modem_nas_trace_arg = modem_no_wds_arg = 1;
    modem_bb_arg = modem_wds_manual_arg = modem_uim_extended_arg = 0;
    uim_server(true, 72);
    qmi_slots[SLOT_UIM].qrtr_port = &uim_sends;
    modem_qmi_server_cb((void *)(uintptr_t)SLOT_DMS, true, 2, 1, 0, 0, 106);
    qmi_slots[SLOT_DMS].qrtr_port = &dms_sends;
    uint16_t map = send_uim(0x47);
    uint16_t before_online = send_uim(0x2f);
    uim_rx(0, 72, 2, map, 0x47, mapped, sizeof(mapped), false);
    dms_rx(0, 106, 2, dms_get_mode(), 0x2d, online, sizeof(online), 0);
    uim_rx(0, 72, 2, before_online, 0x2f, unbound, sizeof(unbound), false);

    uint16_t txn = send_uim(0x2f);
    unsigned sent = uim_sends;
    uim_rx(0, 72, 2, txn + 1, 0x2f, unbound, sizeof(unbound), false);
    uim_rx(0, 73, 2, txn, 0x2f, unbound, sizeof(unbound), false);
    uim_rx(0, 72, 2, txn, 0x2f, unbound, sizeof(unbound), false);
    assert(uim_sends == sent);
    printf("PREFLIGHT expected txn=%u\n", txn);

    unbound[sizeof(unbound) - 2] = 1; /* Busy. */
    uim_rx(0, 72, 2, send_uim(0x2f), 0x2f, unbound, sizeof(unbound), false);
    unbound[sizeof(unbound) - 2] = 0;
    unbound[14] = unbound[15] = 0; /* Secondary GW already owns an application. */
    uim_rx(0, 72, 2, send_uim(0x2f), 0x2f, unbound, sizeof(unbound), false);
    unbound[14] = unbound[15] = 0xff;
    uim_rx(0, 72, 2, send_uim(0x2f), 0x2f, unbound, sizeof(unbound) - 6, false);
    modem_no_wds_arg = 0;
    uim_rx(0, 72, 2, send_uim(0x2f), 0x2f, unbound, sizeof(unbound), false);
    modem_no_wds_arg = 1;
    txn = send_uim(0x2f);
    uim_server(true, 73);
    uim_rx(0, 73, 2, txn, 0x2f, unbound, sizeof(unbound), false);
    puts("PREFLIGHT end");

    /* A valid but unbound USIM reply may arrive before the first or a refreshed slot map. */
    dms_rx(0, 106, 2, dms_get_mode(), 0x2d, online, sizeof(online), 0);
    for (unsigned pass = 0; pass < 2; pass++) {
        qmi_slots[SLOT_UIM].queried = false;
        poll_services();
        map = nas_trace.slots_txn;
        txn = nas_trace.card_txn;
        assert(map && txn);
        uim_rx(0, 73, 2, txn, 0x2f, unbound, sizeof(unbound), false);
        assert(nas_trace.have_mapping == (pass != 0) && !nas_trace.card_txn);
        uim_rx(0, 73, 2, map, 0x47, mapped, sizeof(mapped), false);
        sent = uim_sends;
        poll_services();
        assert(uim_sends == sent + 1 && nas_trace.card_txn && nas_trace.card_txn != txn);
        txn = nas_trace.card_txn;
        uim_rx(0, 73, 2, txn, 0x2f, unbound, sizeof(unbound), false);
        poll_services();
        assert(uim_sends == sent + 1 && !nas_trace.ready && !modem_enroll.token);
        printf("PREFLIGHT reordered txn=%u\n", txn);
    }
    puts("PREFLIGHT reorder end");

    test_primary_gw_enrollment(mapped, sizeof(mapped), unbound, sizeof(unbound));
}
