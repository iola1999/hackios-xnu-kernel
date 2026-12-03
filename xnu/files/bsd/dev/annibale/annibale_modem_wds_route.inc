/*
 * QRTR events and control ioctls update the request under modem_lock.
 * The modem worker owns the installed address. Ifnet calls may invoke callbacks.
 */
struct in_ifaddr;
extern int annibale_ipa_add_test_route(uint32_t, uint32_t, struct in_ifaddr **);
extern void annibale_ipa_remove_test_route(struct in_ifaddr *);

static struct {
	uint64_t generation;
	uint32_t destination, source;
} wds_route_request;

static struct in_ifaddr *wds_test_address;
static uint64_t wds_test_generation;

static bool
modem_wds_route_clear(void)
{
	if (wds_route_request.destination == 0) {
		return false;
	}
	wds_route_request.destination = wds_route_request.source = 0;
	wds_route_request.generation++;
	return true;
}

static void
modem_wds_route_set_source(uint32_t source)
{
	if (wds_route_request.destination != 0 && wds_route_request.source != source) {
		wds_route_request.source = source;
		wds_route_request.generation++;
	}
}

static void
modem_wds_route_remove(void)
{
	if (wds_test_address != NULL) {
		annibale_ipa_remove_test_route(wds_test_address);
		wds_test_address = NULL;
		printf("annibale-modem: WDS test route released generation=%llu\n",
		    (unsigned long long)wds_test_generation);
	}
}

static void
modem_wds_route_reconcile(void)
{
	lck_mtx_lock(&modem_lock);
	const typeof(wds_route_request) request = wds_route_request;
	const uint32_t handle = wds_pkt_handle;
	const uint32_t port = qmi_slots[SLOT_WDS].port;
	lck_mtx_unlock(&modem_lock);

	if (request.generation == wds_test_generation) {
		return;
	}
	modem_wds_route_remove();
	wds_test_generation = request.generation;
	if (request.source == 0 || handle == 0) {
		return;
	}

	int error = annibale_ipa_add_test_route(request.source, request.destination, &wds_test_address);
	lck_mtx_lock(&modem_lock);
	bool current = request.generation == wds_route_request.generation && handle == wds_pkt_handle &&
	    qmi_slots[SLOT_WDS].online && qmi_slots[SLOT_WDS].node == QRTR_NODE_MPSS &&
	    qmi_slots[SLOT_WDS].port == port;
	if (current) {
		printf("annibale-modem: WDS test route generation=%llu error=%d\n",
		    (unsigned long long)request.generation, error);
	}
	lck_mtx_unlock(&modem_lock);
	if (!current) {
		modem_wds_route_remove();
	}
}

static int modem_wds_request(bool);
static int
modem_wds_route_start(uint32_t destination)
{
	const uint32_t host = ntohl(destination);
	if (modem_wds_manual_arg != 1 || modem_no_wds_arg == 1 || modem_bb_arg != 0) {
		return ENOTSUP;
	}
	if (host >> 24 == 0 || host >> 24 == 127 || host >> 28 >= 14 || host >> 16 == 0xa9feu) {
		return EINVAL;
	}
	if (wds_pkt_handle != 0 || wds_pending_txn != 0 || wds_data_wanted) {
		return EBUSY;
	}
	int error = modem_wds_request(true);
	if (error == 0) {
		wds_route_request.destination = destination;
		wds_route_request.source = 0;
		wds_route_request.generation++;
	}
	return error;
}
