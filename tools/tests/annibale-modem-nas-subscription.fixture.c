enum { QMI_REQUEST = 0, QMI_RESPONSE = 2, QMI_INDICATION = 4, QMI_HEADER_SIZE = 7 };
static uint32_t mpss_restart_count;
static unsigned opens, closes, sub_sends;
static uint32_t pdc_port, dsd_port, sent_port;
static size_t sub_size;
static uint8_t sub_request[256];
struct annibale_qrtr_port { unsigned id; };
static struct annibale_qrtr_port sub_client;
static void (*sub_receive)(void *, uint32_t, uint32_t, const void *, size_t);
static void (*sub_server)(void *, bool, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
static bool watch_dsd, watch_pdc;

static struct annibale_qrtr_port *
sub_open(__typeof__(sub_receive) fn, __typeof__(sub_server) server, void *arg)
{
    assert(modem_lock && fn && !arg);
    ++opens;
    sub_receive = fn;
    sub_server = server;
    watch_dsd = false;
    watch_pdc = false;
    return &sub_client;
}

static int
sub_lookup(struct annibale_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance)
{
    assert(modem_lock && port == &sub_client && version == 0 && instance == 0);
    assert(sub_server != NULL && !watch_dsd && !watch_pdc);
    assert(service == 0x2a || service == 0x24);
    watch_dsd = service == 0x2a;
    watch_pdc = service == 0x24;
    return 0;
}

static void
sub_close(struct annibale_qrtr_port *port)
{
    assert(!modem_lock && port == &sub_client);
    ++closes;
}

static int
sub_send(struct annibale_qrtr_port *port, uint32_t node, uint32_t destination, const void *data, size_t len)
{
    assert(modem_lock && port == &sub_client && node == QRTR_NODE_MPSS);
    assert(destination == qmi_slots[SLOT_NAS].port || (pdc_port && destination == pdc_port) ||
        (watch_dsd && dsd_port && destination == dsd_port));
    assert(len <= sizeof(sub_request));
    sent_port = destination;
    memcpy(sub_request, data, len);
    sub_size = len;
    ++sub_sends;
    return 0;
}

static const struct {
    __typeof__(&sub_open) open;
    __typeof__(&sub_close) close;
    __typeof__(&sub_send) send;
    __typeof__(&sub_lookup) lookup;
} sub_qrtr = {sub_open, sub_close, sub_send, sub_lookup};

#define annibale_qrtr sub_qrtr

static uint64_t
annibale_qrtr_mpss_server_find(uint32_t service, uint32_t *node, uint32_t *port)
{
    assert(modem_lock && (service == 0x24u || service == 0x2au));
    *node = QRTR_NODE_MPSS;
    *port = service == 0x24u ? pdc_port : dsd_port;
    return *port != 0;
}

#include "annibale_modem_nas_subscription.inc"
#include "annibale_modem_pdc.inc"
#undef annibale_qrtr
#include "annibale-modem-pdc.fixture.c"

static void
sub_poll(void)
{
    lck_mtx_lock(&modem_lock);
    modem_nas_subscription_poll();
    lck_mtx_unlock(&modem_lock);
    modem_nas_subscription_close(false);
}

static void
sub_deliver(unsigned flags, unsigned port, unsigned txn, unsigned message, const uint8_t *body, size_t size)
{
    uint8_t buf[128];
    size_t n = annibale_qmi_encode_msg(buf, sizeof(buf), flags, txn, message, body, size);
    assert(n > 0);
    sub_receive(NULL, QRTR_NODE_MPSS, port, buf, n);
}

static void
sub_reply(unsigned port, unsigned txn, unsigned message, const uint8_t *body, size_t size)
{
    sub_deliver(QMI_RESPONSE, port, txn, message, body, size);
}

static void
test_subscription_probe(void)
{
    const uint8_t success[] = {2, 4, 0, 0, 0, 0, 0};
    const uint8_t denied[] = {2, 4, 0, 1, 0, 94, 0};
    const uint8_t duplicate[] = {2, 4, 0, 0, 0, 0, 0, 2, 4, 0, 0, 0, 0, 0};
    const uint8_t info[] = {2, 4, 0, 0, 0, 0, 0, 0x11, 1, 0, 1, 0x12, 1, 0, 0};
    const uint8_t serving[] = {2, 4, 0, 0, 0, 0, 0, 1, 6, 0, 1, 0, 1, 0, 1, 8};
    const uint8_t system[45] = {
        2, 4, 0, 0, 0, 0, 0, 0x14, 3, 0, 2, 2, 1, 0x19, 29, 0,
        [16] = 1, [17] = 3, [32] = 1, [33] = 2, [34] = 15,
    };
    const uint8_t selection[] = {
        2, 4, 0, 0, 0, 0, 0, 0x10, 1, 0, 0, 0x11, 2, 0, 0x50, 0,
        0x16, 1, 0, 0, 0x18, 4, 0, 2, 0, 0, 0, 0x1d, 4, 0, 1, 0, 0, 0,
        0x1b, 5, 0, 's', 'e', 'c', 'r', 'e', 0x22, 2, 0, 0, 0,
    };
    const uint8_t cells[] = {
        2, 4, 0, 0, 0, 0, 0,
        0x13, 29, 0, 1, 0x64, 0xf0, 0x00, 0x34, 0x12, 0x78, 0x56, 0x34, 0x12,
        0xa0, 0x06, 0x34, 0x01, 0, 0, 0, 0, 1, 0x34, 0x01, 0, 0, 0, 0, 0, 0, 0, 0,
        0x2e, 4, 0, 0x26, 0xae, 7, 0,
        0x2f, 22, 0, 0x64, 0xf0, 0x00, 0x56, 0x34, 0x12, 0x11, 0x22, 0x33, 0x44, 0x05, 0, 0, 0,
        0x33, 0x02, 0x5b, 0xff, 0x8a, 0xfb, 0x7b, 0,
    };
    const uint8_t bands[] = {
        2, 4, 0, 0, 0, 0, 0,
        1, 6, 0, 1, 0x08, 120, 0, 1, 0,
        0x11, 8, 0, 1, 0x0c, 3, 1, 0x26, 0xae, 7, 0,
    };
    const uint8_t truncated_bands[] = {2, 4, 0, 0, 0, 0, 0, 0x11, 1, 0, 1};
    const uint8_t signal[] = {
        2, 4, 0, 0, 0, 0, 0,
        0x14, 6, 0, 0xaa, 0xf0, 0x8e, 0xff, 0, 0,
        0x17, 4, 0, 0x9b, 0xff, 0x79, 0,
    };
    const uint8_t duplicate_signal[] = {
        2, 4, 0, 0, 0, 0, 0,
        0x17, 4, 0, 0x9b, 0xff, 0x79, 0,
        0x17, 4, 0, 0x8e, 0xff, 0x79, 0,
    };
    const uint8_t standby[] = {
        2, 4, 0, 0, 0, 0, 0, 0x10, 1, 0, 5, 0x13, 1, 0, 0,
        0x15, 8, 0, 2, 0, 0, 0, 0, 0, 0, 0,
    };
    const uint8_t current_dds[] = {
        2, 4, 0, 0, 0, 0, 0, 0x10, 4, 0, 2, 0, 0, 0, 0x11, 4, 0, 1, 0, 0, 0,
    };
    uint8_t invalid_cell[sizeof(cells)];
    memcpy(invalid_cell, cells, sizeof(cells));
    invalid_cell[28] = 2;  /* Advertise two LTE neighbors but supply just one. */
    qmi_slots[SLOT_NAS] = (struct qmi_svc_slot){.online = true, .port = 81, .next_txn = 37};
    qmi_slots[SLOT_DMS] = (struct qmi_svc_slot){.online = true};
    qmi_slots[SLOT_UIM] = (struct qmi_svc_slot){.online = true, .queried = true};
    uim_events.card_txn = 0;
    modem_status.sim_state = 2;
    nas_trace.ready = 11;
    modem_status.reg_state = 0;
    modem_loc_diag.dms_mode = 0;
    modem_boot_arg = 3;
    modem_bb_arg = 0;
    nas_subscription_arg = 1;
    modem_no_wds_arg = 0;
    sub_poll();
    assert(!opens && !sub_sends);
    modem_no_wds_arg = 1;
    sub_poll();
    const uint8_t primary[] = {0, 1, 0, 0x45, 0, 4, 0, 1, 1, 0, 0};
    assert(opens == 1 && sub_sends == 1 && sub_size == sizeof(primary));
    assert(!memcmp(sub_request, primary, sizeof(primary)));
    sub_reply(80, 1, 0x45, success, sizeof(success));
    sub_reply(81, 2, 0x45, success, sizeof(success));
    sub_reply(81, 1, 0x7c, success, sizeof(success));
    sub_reply(81, 1, 0x45, duplicate, sizeof(duplicate));
    sub_poll();
    assert(sub_sends == 1);
    sub_reply(81, 1, 0x45, denied, sizeof(denied));
    sub_poll();
    assert(sub_sends == 2 && sub_size == 11 && sub_request[3] == 0x45 && sub_request[10] == 1);
    sub_reply(81, 2, 0x45, success, sizeof(success));
    sub_poll();
    const uint8_t register_events[] = {0, 4, 0, 3, 0, 9, 0, 0x13, 1, 0, 1, 0x21, 2, 0, 1, 0};
    const uint8_t reject[] = {1, 1, 0, 0x0c, 2, 1, 0, 2, 3, 1, 0, 15};
    assert(sub_sends == 3 && sub_size == 7 && sub_request[3] == 0x7c);
    sub_reply(81, 3, 0x7c, info, sizeof(info));
    sub_poll();
    assert(sub_sends == 4 && sub_size == sizeof(register_events));
    assert(!memcmp(sub_request, register_events, sizeof(register_events)));
    sub_deliver(QMI_INDICATION, 81, 0, 0x68, reject, sizeof(reject));
    assert(nas_sub.reject_events == 0);
    sub_reply(81, 4, 3, success, sizeof(success));
    sub_deliver(QMI_INDICATION, 80, 0, 0x68, reject, sizeof(reject));
    sub_deliver(QMI_INDICATION, 81, 0, 0x68, reject, sizeof(reject) - 1);
    assert(nas_sub.reject_events == 0);
    sub_poll();
    assert(sub_sends == 5 && sub_size == 7 && sub_request[3] == 0x24);
    uint8_t invalid_attach[sizeof(serving)];
    memcpy(invalid_attach, serving, sizeof(invalid_attach));
    invalid_attach[12] = 3;
    sub_deliver(QMI_INDICATION, 81, 0, 0x24, invalid_attach + sizeof(success), sizeof(serving) - sizeof(success));
    assert(nas_sub.serving_events == 0);
    sub_deliver(QMI_INDICATION, 81, 0, 0x24, serving + sizeof(success), sizeof(serving) - sizeof(success));
    sub_deliver(QMI_INDICATION, 81, 0, 0x68, reject, sizeof(reject));
    assert(nas_sub.serving_events == 1 && nas_sub.reject_events == 1 && nas_sub.pending);
    sub_reply(81, 5, 0x24, serving, sizeof(serving));
    sub_poll();
    assert(!closes && sub_sends == 6 && sub_size == 7 && sub_request[3] == 0x4d);
    sub_reply(80, 6, 0x4d, system, sizeof(system));
    sub_reply(81, 5, 0x4d, system, sizeof(system));
    sub_poll();
    assert(!closes && sub_sends == 6);
    sub_reply(81, 6, 0x4d, system, sizeof(system));
    sub_poll();
    assert(!closes && sub_sends == 7 && sub_size == 7 && sub_request[3] == 0x34);
    sub_reply(81, 7, 0x34, selection, sizeof(selection) - 1);
    sub_poll();
    assert(!closes && sub_sends == 7);
    sub_reply(81, 7, 0x34, selection, sizeof(selection));
    sub_poll();
    assert(!closes && sub_sends == 8 && sub_size == 7 && sub_request[3] == 0x43);
    sub_reply(81, 7, 0x43, cells, sizeof(cells));
    sub_poll();
    assert(nas_sub.pending && nas_sub.recheck_at == 0 && sub_sends == 8);
    sub_reply(81, 8, 0x43, cells, sizeof(cells));
    sub_poll();
    assert(!closes && sub_sends == 9 && sub_size == 7 && sub_request[3] == 0x31 && nas_sub.recheck_at == 0);
    sub_reply(81, 9, 0x31, bands, sizeof(bands));
    sub_poll();
    assert(!closes && sub_sends == 10 && sub_size == 7 && sub_request[3] == 0x4f);
    sub_reply(81, 10, 0x4f, signal, sizeof(signal));
    sub_poll();
    assert(!closes && sub_sends == 10 && nas_sub.recheck_at > ticks);
    ticks = nas_sub.recheck_at;
    sub_poll();
    assert(opens == 1 && sub_sends == 11 && sub_size == 7 && sub_request[3] == 0x24);
    sub_reply(81, 11, 0x24, serving, sizeof(serving));
    sub_poll();
    assert(!closes && sub_sends == 12 && sub_size == 7 && sub_request[3] == 0x4d);
    sub_reply(81, 12, 0x4d, system, sizeof(system));
    sub_poll();
    assert(!closes && sub_sends == 13 && sub_size == 7 && sub_request[3] == 0x43);
    sub_reply(81, 13, 0x43, invalid_cell, sizeof(invalid_cell));
    sub_poll();
    assert(!closes && sub_sends == 14 && sub_size == 7 && sub_request[3] == 0x31 && nas_sub.nr_cell_arfcn == 0);
    sub_reply(81, 14, 0x31, truncated_bands, sizeof(truncated_bands));
    sub_poll();
    assert(!closes && sub_sends == 15 && sub_size == 7 && sub_request[3] == 0x4f);
    sub_reply(81, 15, 0x4f, duplicate_signal, sizeof(duplicate_signal));
    sub_poll();
    assert(!closes && sub_sends == 16 && sub_size == 7 && sub_request[3] == 0x5c);
    sub_reply(80, 16, 0x5c, standby, sizeof(standby));
    sub_reply(81, 15, 0x5c, standby, sizeof(standby));
    sub_reply(81, 16, 0x5c, standby, sizeof(standby) - 1);
    sub_poll();
    assert(!closes && sub_sends == 16 && nas_sub.pending);
    dsd_port = 105;
    sub_reply(81, 16, 0x5c, standby, sizeof(standby));
    sub_poll();
    const uint8_t get_dds[] = {0, 17, 0, 0x4f, 0, 0, 0};
    assert(!closes && sub_sends == 17 && sub_size == sizeof(get_dds));
    assert(!memcmp(sub_request, get_dds, sizeof(get_dds)) && sent_port == 105);
    sub_reply(81, 17, 0x4f, current_dds, sizeof(current_dds));
    sub_reply(105, 17, 0x4f, current_dds, sizeof(current_dds) - 1);
    sub_poll();
    assert(!closes && sub_sends == 17 && nas_sub.pending);
    sub_reply(105, 17, 0x4f, current_dds, sizeof(current_dds));
    sub_poll();
    assert(closes == 1 && sub_sends == 17);
    sub_deliver(QMI_INDICATION, 81, 0, 0x68, reject, sizeof(reject));
    assert(nas_sub.reject_events == 0);
    assert(qmi_slots[SLOT_NAS].next_txn == 37 && modem_status.reg_state == 0);

    const uint8_t duplicate_dds[] = {0x13, 1, 0, 0, 0x13, 1, 0, 1};
    const uint8_t short_mask[] = {0x15, 1, 0, 2};
    assert(!modem_nas_subscription_standby(duplicate_dds, sizeof(duplicate_dds)));
    assert(!modem_nas_subscription_standby(short_mask, sizeof(short_mask)));
    assert(modem_nas_subscription_standby(success, sizeof(success)));

    memset(&nas_sub, 0, sizeof(nas_sub));
    sub_poll();
    ticks += 100;
    sub_reply(81, 1, 0x45, success, sizeof(success));
    sub_poll();
    assert(closes == 2 && sub_sends == 18);

    memset(&nas_sub, 0, sizeof(nas_sub));
    sub_poll();
    qmi_slots[SLOT_UIM].port++;
    sub_reply(81, 1, 0x45, success, sizeof(success));
    sub_poll();
    assert(closes == 3 && sub_sends == 19);

    /* An active primary gets the same wait and second sample before switching clients. */
    memset(&nas_sub, 0, sizeof(nas_sub));
    sub_poll();
    sub_reply(81, 1, NAS_BIND_SUBSCRIPTION, success, sizeof(success));
    sub_poll();
    sub_reply(81, 2, NAS_GET_SUBSCRIPTION_INFO, info, sizeof(info));
    sub_poll();
    assert(sub_request[3] == NAS_REGISTER_INDICATIONS);
    sub_reply(81, 3, NAS_REGISTER_INDICATIONS, success, sizeof(success));
    const uint16_t queries[] = {0x24, 0x4d, 0x34, 0x43, 0x31, 0x4f, 0x24, 0x4d, 0x43, 0x31, 0x4f};
    for (unsigned i = 0; i < sizeof(queries) / sizeof(queries[0]); i++) {
        sub_poll();
        assert(nas_sub.pending && nas_sub.role == 0 && sub_request[3] == queries[i]);
        const uint8_t *body = queries[i] == 0x24 ? serving : denied;
        size_t size = queries[i] == 0x24 ? sizeof(serving) : sizeof(denied);
        sub_reply(81, 4 + i, queries[i], body, size);
        if (i == 5) {
            sub_poll();
            assert(!nas_sub.pending && nas_sub.recheck_at > ticks && nas_sub.role == 0);
            sub_deliver(QMI_INDICATION, 81, 0, 0x68, reject, sizeof(reject));
            assert(nas_sub.reject_events == 1);
            ticks = nas_sub.recheck_at;
        }
    }
    sub_poll();
    assert(closes == 4 && !nas_sub.client && nas_sub.role == 1 && nas_sub.recheck_at == 0);
    sub_poll();
    assert(opens == 5 && nas_sub.pending && sub_request[3] == NAS_BIND_SUBSCRIPTION && sub_request[10] == 1);
    sub_reply(81, 15, NAS_BIND_SUBSCRIPTION, denied, sizeof(denied));
    sub_poll();
    assert(nas_sub.pending && sub_request[3] == NAS_GET_DUAL_STANDBY_PREF);
    sub_reply(81, 16, NAS_GET_DUAL_STANDBY_PREF, denied, sizeof(denied));
    sub_poll();
    assert(nas_sub.pending && nas_sub.message == DSD_GET_CURRENT_DDS);
    sub_server(NULL, false, DSD_SERVICE, 1, 0, QRTR_NODE_MPSS, 106);
    sub_server(NULL, true, DSD_SERVICE, 1, 0, QRTR_NODE_MPSS, 105);
    assert(nas_sub.pending && !nas_sub.done);
    dsd_port = 0;
    sub_server(NULL, false, DSD_SERVICE, 1, 0, QRTR_NODE_MPSS, 105);
    dsd_port = 105;
    sub_server(NULL, true, DSD_SERVICE, 1, 0, QRTR_NODE_MPSS, 105);
    sub_reply(105, 17, DSD_GET_CURRENT_DDS, current_dds, sizeof(current_dds));
    assert(nas_sub.done && nas_sub.pending);
    sub_poll();
    assert(closes == 5 && nas_sub.done && !nas_sub.client);
    puts("PASS: independent NAS client selects subscriptions only with WDS disabled");

    memset(&nas_sub, 0, sizeof(nas_sub));
    /* The SIM cache can report READY before the slot and GW application are confirmed. */
    nas_trace.ready = 0;
    uim_events.card_txn = 44;
    unsigned before = sub_sends;
    sub_poll();
    assert(sub_sends == before);
    uim_events.card_txn = 0;
    sub_poll();
    assert(nas_sub.pending && sub_sends == before + 1 && sub_request[3] == NAS_GET_DUAL_STANDBY_PREF);
    sub_reply(81, 1, NAS_GET_DUAL_STANDBY_PREF, standby, sizeof(standby));
    sub_poll();
    assert(nas_sub.pending && sub_sends == before + 2 && sent_port == 105 && sub_request[3] == 0x4f);
    sub_reply(105, 2, DSD_GET_CURRENT_DDS, current_dds, sizeof(current_dds));
    sub_poll();
    assert(nas_sub.done && !nas_sub.client && sub_sends == before + 2 && modem_status.reg_state == 0);
    nas_trace.ready = 12;
    sub_poll();
    assert(nas_sub.pending && sub_sends == before + 3 && sub_request[3] == NAS_BIND_SUBSCRIPTION);
    nas_trace.ready = 13;
    sub_reply(81, nas_sub.txn, NAS_BIND_SUBSCRIPTION, success, sizeof(success));
    assert(nas_sub.pending && nas_sub.message == NAS_BIND_SUBSCRIPTION);
    sub_poll();
    assert(nas_sub.done && !nas_sub.client && sub_sends == before + 3);
    sub_poll();
    assert(nas_sub.pending && nas_sub.ready_interval == 13 && sub_sends == before + 4);
    assert(sub_request[3] == NAS_BIND_SUBSCRIPTION);
    modem_nas_subscription_close(true);
    puts("PASS: the subscription probe rejects old replies and starts fresh in a new READY interval");
    test_pdc();
}
