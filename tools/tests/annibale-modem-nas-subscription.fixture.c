enum { QMI_REQUEST = 0, QMI_RESPONSE = 2, QMI_INDICATION = 4, QMI_HEADER_SIZE = 7 };
static uint32_t mpss_restart_count;
static unsigned opens, closes, sub_sends;
static uint32_t pdc_port;
static size_t sub_size;
static uint8_t sub_request[256];
struct annibale_qrtr_port { unsigned id; };
static struct annibale_qrtr_port sub_client;
static void (*sub_receive)(void *, uint32_t, uint32_t, const void *, size_t);

static struct annibale_qrtr_port *
sub_open(__typeof__(sub_receive) fn, void *server, void *arg)
{
    assert(modem_lock && fn && !server && !arg);
    ++opens;
    sub_receive = fn;
    return &sub_client;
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
    assert(destination == (pdc_port ? pdc_port : 81));
    assert(len <= sizeof(sub_request));
    memcpy(sub_request, data, len);
    sub_size = len;
    ++sub_sends;
    return 0;
}

static const struct {
    __typeof__(&sub_open) open;
    __typeof__(&sub_close) close;
    __typeof__(&sub_send) send;
} sub_qrtr = {sub_open, sub_close, sub_send};

#define annibale_qrtr sub_qrtr
#include "annibale_modem_nas_subscription.inc"

static int
annibale_qrtr_mpss_server_find(uint32_t service, uint32_t *node, uint32_t *port)
{
    assert(modem_lock && service == 0x24u);
    *node = QRTR_NODE_MPSS;
    *port = pdc_port;
    return pdc_port != 0;
}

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
sub_reply(unsigned port, unsigned txn, unsigned message, const uint8_t *body, size_t size)
{
    uint8_t buf[128];
    size_t n = annibale_qmi_encode_msg(buf, sizeof(buf), 2, txn, message, body, size);
    assert(n > 0);
    sub_receive(NULL, QRTR_NODE_MPSS, port, buf, n);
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
    uint8_t invalid_cell[sizeof(cells)];
    memcpy(invalid_cell, cells, sizeof(cells));
    invalid_cell[28] = 2;  /* Advertise two LTE neighbors but supply just one. */
    qmi_slots[SLOT_NAS] = (struct qmi_svc_slot){.online = true, .port = 81, .next_txn = 37};
    qmi_slots[SLOT_DMS] = (struct qmi_svc_slot){.online = true};
    qmi_slots[SLOT_UIM] = (struct qmi_svc_slot){.online = true, .queried = true};
    uim_events.card_txn = 0;
    modem_status.sim_state = 2;
    modem_status.reg_state = 0;
    modem_loc_diag.dms_mode = 0;
    uim_requeried_online = true;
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
    assert(sub_sends == 3 && sub_size == 7 && sub_request[3] == 0x7c);
    sub_reply(81, 3, 0x7c, info, sizeof(info));
    sub_poll();
    assert(sub_sends == 4 && sub_size == 7 && sub_request[3] == 0x24);
    sub_reply(81, 4, 0x24, serving, sizeof(serving));
    sub_poll();
    assert(!closes && sub_sends == 5 && sub_size == 7 && sub_request[3] == 0x4d);
    sub_reply(80, 5, 0x4d, system, sizeof(system));
    sub_reply(81, 4, 0x4d, system, sizeof(system));
    sub_poll();
    assert(!closes && sub_sends == 5);
    sub_reply(81, 5, 0x4d, system, sizeof(system));
    sub_poll();
    assert(!closes && sub_sends == 6 && sub_size == 7 && sub_request[3] == 0x34);
    sub_reply(81, 6, 0x34, selection, sizeof(selection) - 1);
    sub_poll();
    assert(!closes && sub_sends == 6);
    sub_reply(81, 6, 0x34, selection, sizeof(selection));
    sub_poll();
    assert(!closes && sub_sends == 7 && sub_size == 7 && sub_request[3] == 0x43);
    sub_reply(81, 6, 0x43, cells, sizeof(cells));
    sub_poll();
    assert(nas_sub.pending && nas_sub.recheck_at == 0 && sub_sends == 7);
    sub_reply(81, 7, 0x43, cells, sizeof(cells));
    sub_poll();
    assert(!closes && sub_sends == 8 && sub_size == 7 && sub_request[3] == 0x31 && nas_sub.recheck_at == 0);
    sub_reply(81, 8, 0x31, bands, sizeof(bands));
    sub_poll();
    assert(!closes && sub_sends == 9 && sub_size == 7 && sub_request[3] == 0x4f);
    sub_reply(81, 9, 0x4f, signal, sizeof(signal));
    sub_poll();
    assert(!closes && sub_sends == 9 && nas_sub.recheck_at > ticks);
    ticks = nas_sub.recheck_at;
    sub_poll();
    assert(opens == 1 && sub_sends == 10 && sub_size == 7 && sub_request[3] == 0x24);
    sub_reply(81, 10, 0x24, serving, sizeof(serving));
    sub_poll();
    assert(!closes && sub_sends == 11 && sub_size == 7 && sub_request[3] == 0x4d);
    sub_reply(81, 11, 0x4d, system, sizeof(system));
    sub_poll();
    assert(!closes && sub_sends == 12 && sub_size == 7 && sub_request[3] == 0x43);
    sub_reply(81, 12, 0x43, invalid_cell, sizeof(invalid_cell));
    sub_poll();
    assert(!closes && sub_sends == 13 && sub_size == 7 && sub_request[3] == 0x31 && nas_sub.nr_cell_arfcn == 0);
    sub_reply(81, 13, 0x31, truncated_bands, sizeof(truncated_bands));
    sub_poll();
    assert(!closes && sub_sends == 14 && sub_size == 7 && sub_request[3] == 0x4f);
    sub_reply(81, 14, 0x4f, duplicate_signal, sizeof(duplicate_signal));
    sub_poll();
    assert(closes == 1 && sub_sends == 14);
    assert(qmi_slots[SLOT_NAS].next_txn == 37 && modem_status.reg_state == 0);

    memset(&nas_sub, 0, sizeof(nas_sub));
    sub_poll();
    ticks += 100;
    sub_reply(81, 1, 0x45, success, sizeof(success));
    sub_poll();
    assert(closes == 2 && sub_sends == 15);

    memset(&nas_sub, 0, sizeof(nas_sub));
    sub_poll();
    qmi_slots[SLOT_UIM].port++;
    sub_reply(81, 1, 0x45, success, sizeof(success));
    sub_poll();
    assert(closes == 3 && sub_sends == 16);
    puts("PASS: independent NAS client selects subscriptions only with WDS disabled");
    test_pdc();
}
