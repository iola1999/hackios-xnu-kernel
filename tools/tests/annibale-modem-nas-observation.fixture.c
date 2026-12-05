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
