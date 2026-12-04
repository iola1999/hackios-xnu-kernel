static uint8_t card[] = {
    2,4,0, 0,0,0,0,                      /* Success. */
    0x10,29,0, 0,0, 0xff,0xff, 0xff,0xff, 0xff,0xff, 1,  /* Primary GW selects slot 0/app 0. */
    1,0,0,0,0,1,                        /* One present card, one app. */
    2,7,0,0,0,0,0,0,0,0,0,0,0,0,        /* USIM READY, zero identifier bytes. */
    0x12,2,0, 1,1,                     /* One valid card. */
    0x15,2,0, 1,0,                     /* One idle card. */
};
static uint8_t physical[] = {2,4,0,0,0,0,0, 0x10,11,0,1, 2,0,0,0, 1,0,0,0, 1,0};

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
    rx(0, 17, 4, 0, 0x24, serving, sizeof(serving), false);
    assert(snapshot().nas_source == ANNIBALE_MODEM_NAS_INDICATION);

    const uint8_t failed[] = {2,4,0, 1,0,1,0};
    rx(0, 17, 2, send_qmi(0x24, 0), 0x24, failed, sizeof(failed), false);
    assert(snapshot().nas_registration == UINT8_MAX && !snapshot().nas_ticks);

    /* A same-index READY notice can describe a replacement. Preserve driver trace
     * behavior, but do not export the old interval or a pre-notice card reply. */
    modem_boot_arg = 3;
    modem_pin_verify_arg = modem_wds_manual_arg = 1;
    modem_no_wds_arg = 0;
    modem_pin.status = (struct annibale_modem_pin_status){0};
    uint64_t old_ready = snapshot().ready_interval;
    uint16_t old_card = send_uim(0x2f);
    uint8_t notice[sizeof(card) - 7];
    memcpy(notice, card + 7, sizeof(notice));
    notice[39 - 7] = 0x11; /* Validity in a STATUS_CHANGE indication. */
    uim_rx(0, 43, 4, 0, 0x32, notice, sizeof(notice), false);
    assert(nas_trace.ready == old_ready && !snapshot().ready_interval && !snapshot().target_confirmed);
    uim_rx(0, 43, 2, old_card, 0x2f, card, sizeof(card), false);
    assert(snapshot().primary_gw == ANNIBALE_MODEM_GW_UNKNOWN);
    report_card();
    assert(snapshot().target_confirmed && !snapshot().ready_interval);
    rx(0, 17, 2, send_qmi(0x24, 0), 0x24, success, sizeof(success), false);
    assert(snapshot().nas_registration == UINT8_MAX);

    uim_rx(0, 43, 2, send_uim(0x2f), 0x2f, failed, sizeof(failed), false);
    assert(!snapshot().target_confirmed && snapshot().primary_gw == ANNIBALE_MODEM_GW_UNKNOWN);
    report_card();
    assert(snapshot().ready_interval > old_ready);
    uint16_t obsolete = send_qmi(0x24, 0);
    modem_ssr_forget_clients();
    rx(0, 17, 2, obsolete, 0x24, success, sizeof(success), false);
    snap = snapshot();
    assert(snap.mpss_session == session + 1 && !snap.ready_interval);
    assert(snap.primary_gw == ANNIBALE_MODEM_GW_UNKNOWN && !snap.uim_ticks);
    assert(snap.nas_registration == UINT8_MAX && !snap.nas_ticks);
    puts("PASS: root-only cached UIM/NAS observation and READY/SSR generation boundaries");
}

static void poll_services(void);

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
