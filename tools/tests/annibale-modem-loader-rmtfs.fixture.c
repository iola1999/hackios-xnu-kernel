    assert(rmtfs_diag.requests == 7 && rmtfs_diag.vectors == 6);
    assert(rmtfs_diag.req[0].part == 0 && rmtfs_diag.req[0].message == QMI_RMTFS_OPEN);
    assert(rmtfs_diag.vec[0].source == RMTFS_DIAG_UFS);
    assert(rmtfs_diag.vec[1].source == RMTFS_DIAG_ZERO);
    assert(rmtfs_diag.vec[2].source == RMTFS_DIAG_NONE && rmtfs_diag.req[3].result == 1);
    assert(rmtfs_diag.vec[3].source == RMTFS_DIAG_UFS);
    assert(rmtfs_diag.vec[4].source == RMTFS_DIAG_SHADOW_WRITE);
    assert(rmtfs_diag.vec[5].source == RMTFS_DIAG_SHADOW_READ);

    /* A same-length repeated vector and a shifted overlapping vector have distinct output. */
    svc_send_error = EAGAIN;
    svc_rmtfs_rx(NULL, 0u, 0x33u, req, rn);
    svc_send_error = 0;
    assert(rmtfs_diag.req[7].result == 0 && rmtfs_diag.req[7].send_error == EAGAIN);
    uint32_t shifted[3] = {3u, 0xcf203000u, 2u};
    memcpy(iov + 1, shifted, 12u);
    tp = 0;
    svc_tlv_put_u32(tlvs, sizeof(tlvs), &tp, 0x01u, rmt_cid);
    svc_tlv_put_u8(tlvs, sizeof(tlvs), &tp, 0x02u, 0u);
    svc_tlv_put(tlvs, sizeof(tlvs), &tp, 0x03u, iov, sizeof(iov));
    rn = annibale_qmi_encode_msg(req, sizeof(req), 0x00u, 25u, QMI_RMTFS_RW_IOVEC, tlvs, (uint16_t)tp);
    svc_rmtfs_rx(NULL, 0u, 0x33u, req, rn);
    assert(rmtfs_diag.requests == 9 && rmtfs_diag.vectors == 8 && !rmtfs_diag.capped);
    assert(rmtfs_diag_waiting_for_card() && modem_uim_valid_card_status(
        (const uint8_t[]){0x10, 9, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0}, 12u, true));
    rmtfs_diag_first_card(0x32u);
    assert(rmtfs_diag.closed && rmtfs_diag.pending && rmtfs_diag.vectors == 8);
    for (unsigned i = 0; i < rmtfs_diag.vectors; i++) assert(rmtfs_diag.vec[i].start == 0);
    svc_rmtfs_rx(NULL, 0u, 0x33u, req, rn);
    assert(rmtfs_diag.requests == 9 && rmtfs_diag.card_message == 0x32u && !rmtfs_diag_waiting_for_card());
    rmtfs_diag_report(0);
    assert(!modem_lock && !rmtfs_diag.pending);
    rmtfs_diag_report(0);

    rmtfs_diag_reset();
    modem_mpss_discovery_arg = 0;
    svc_rmtfs_rx(NULL, 0u, 0x33u, req, rn);
    rmtfs_diag_report(0);
    assert(!rmtfs_diag_waiting_for_card() && !rmtfs_diag.closed && rmtfs_diag.requests == 0);
    modem_mpss_discovery_arg = 1;
    for (unsigned i = 0; i <= RMTFS_DIAG_LIMIT; i++) {
        svc_rmtfs_rx(NULL, 0u, 0x33u, req, rn);
    }
    assert(rmtfs_diag.capped && rmtfs_diag.requests == RMTFS_DIAG_LIMIT && rmtfs_diag.vectors == RMTFS_DIAG_LIMIT);
    rmtfs_diag_first_card(0x2fu);
    rmtfs_diag_report(1);
    rmtfs_diag_reset();
    rmtfs_diag_first_card(0x2fu);
    rmtfs_diag_reset();
    rmtfs_diag_report(2);
    assert(!rmtfs_diag.pending && rmtfs_diag.requests == 0);
