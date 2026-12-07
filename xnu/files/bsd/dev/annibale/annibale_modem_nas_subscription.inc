#define NAS_REGISTER_INDICATIONS    0x0003u
#define NAS_BIND_SUBSCRIPTION       0x0045u
#define NAS_GET_SUBSCRIPTION_INFO   0x007cu
#define NAS_NETWORK_REJECT          0x0068u
#define NAS_GET_RF_BAND             0x0031u
#define NAS_GET_SELECTION_PREF      0x0034u
#define NAS_GET_CELL_LOCATION       0x0043u
#define NAS_GET_DUAL_STANDBY_PREF    0x005cu
#define DSD_SERVICE                 0x2au
#define DSD_GET_CURRENT_DDS         0x004fu
#define NAS_SUB_RECHECK_SECONDS     20u

/* The modem applies Bind to the source QRTR client. Never bind the status client's port. */
static uint32_t nas_subscription_arg;
static struct {
	struct annibale_qrtr_port *client;
	uint64_t deadline, recheck_at, ready_interval;
	uint32_t port, uim_port, dsd_port, restart;
	uint32_t nr_cell_arfcn;
	unsigned serving_events, reject_events;
	uint16_t message, txn;
	uint8_t role;
	bool pending, done, active, indications, switch_client;
} nas_sub;

static bool
modem_nas_subscription_enabled(void)
{
	return nas_subscription_arg == 1 && modem_boot_arg == 3 && modem_bb_arg == 0 &&
	       modem_no_wds_arg == 1;
}

static bool
modem_subscription_card_current(void)
{
	return modem_nas_trace_dms_online() &&
	       qmi_slots[SLOT_UIM].online && qmi_slots[SLOT_UIM].node == QRTR_NODE_MPSS &&
	       qmi_slots[SLOT_UIM].queried && uim_events.card_txn == 0 &&
	       modem_status.sim_state != 0 && (!modem_enroll_enabled() || modem_observation.ready_interval != 0);
}

static uint64_t
modem_subscription_ready_interval(void)
{
	return modem_status.sim_state == 2 && nas_trace.observation_invalidated_ready == 0 ?
	       nas_trace.ready : 0;
}

static bool
modem_nas_subscription_current(void)
{
	uint32_t node, port;
	return !nas_sub.done && modem_subscription_card_current() &&
	       (nas_sub.ready_interval == 0 || nas_sub.ready_interval == modem_subscription_ready_interval()) &&
	       qmi_slots[SLOT_NAS].online && qmi_slots[SLOT_NAS].node == QRTR_NODE_MPSS &&
	       nas_sub.port == qmi_slots[SLOT_NAS].port &&
	       nas_sub.uim_port == qmi_slots[SLOT_UIM].port &&
	       nas_sub.restart == mpss_restart_count && (!nas_sub.dsd_port ||
	       (annibale_qrtr_mpss_server_find(DSD_SERVICE, &node, &port) && port == nas_sub.dsd_port));
}

static void
modem_nas_subscription_invalidate(const char *reason)
{
	if (nas_sub.port != 0 && !nas_sub.done) {
		nas_sub.done = true;
		printf("annibale-modem: NAS subscription stopped after %s\n", reason);
	}
}

static void
modem_nas_subscription_server(__unused void *arg, bool arrived, uint32_t service,
    __unused uint32_t version, __unused uint32_t instance, uint32_t node, uint32_t port)
{
	if (service != DSD_SERVICE || node != QRTR_NODE_MPSS) {
		return;
	}
	lck_mtx_lock(&modem_lock);
	if (nas_sub.dsd_port != 0 && ((!arrived && port == nas_sub.dsd_port) ||
	    (arrived && !modem_nas_subscription_current()))) {
		modem_nas_subscription_invalidate("DSD endpoint change");
	}
	lck_mtx_unlock(&modem_lock);
}

/* Subscription Info's priority, active and default-data TLVs are optional one-byte fields. */
static int
modem_nas_subscription_flag(const uint8_t *tlvs, uint16_t len, uint8_t tag)
{
	int flag = -1;
	while (len >= 3u) {
		uint16_t size = tlvs[1] | ((uint16_t)tlvs[2] << 8);
		if (size > len - 3u) {
			return -1;
		}
		if (tlvs[0] == tag) {
			if (flag != -1 || size != 1u || tlvs[3] > 1u) {
				return -1;
			}
			flag = tlvs[3];
		}
		tlvs += 3u + size;
		len -= 3u + size;
	}
	return flag;
}

static bool
modem_nas_subscription_standby(const uint8_t *tlvs, uint16_t len)
{
	int mode = -1, active = -1, dds = -1;
	uint64_t mask = 0;
	unsigned seen = 0;
	/* Called only after the response's TLV framing and Result have been checked. */
	for (; len != 0;) {
		unsigned tag = tlvs[0], width = tlvs[1] | ((unsigned)tlvs[2] << 8);
		const uint8_t *value = tlvs + 3;
		if (tag == 0x10 || tag == 0x12 || tag == 0x13 || tag == 0x15) {
			unsigned bit = 1u << (tag - 0x10);
			if ((seen & bit) || width != (tag == 0x15 ? 8u : 1u)) {
				return false;
			}
			seen |= bit;
			switch (tag) {
			case 0x10:
				mode = value[0];
				break;
			case 0x12:
				active = value[0];
				break;
			case 0x13:
				dds = value[0];
				break;
			case 0x15:
				for (unsigned i = 0; i < 8; i++) {
					mask |= (uint64_t)value[i] << (8u * i);
				}
				break;
			}
		}
		tlvs += 3u + width;
		len -= 3u + width;
	}
	printf("annibale-modem: NAS standby mode=%d single_active=%d default_data=%d active_mask_present=%u active_mask=%#llx\n",
	    mode, active, dds, (seen >> 5) & 1u, (unsigned long long)mask);
	return true;
}

static void
modem_dsd_report_current_dds(const uint8_t *tlvs, uint16_t len)
{
	int64_t values[] = {-1, -1};
	/* The caller validated TLV framing. DSD numbers subscriptions from 1. */
	for (; len != 0;) {
		unsigned tag = tlvs[0], width = tlvs[1] | ((unsigned)tlvs[2] << 8);
		if (tag == 0x10u || tag == 0x11u) {
			int64_t *value = &values[tag - 0x10u];
			if (*value != -1 || width != 4u) {
				printf("annibale-modem: DSD invalid current DDS\n");
				return;
			}
			const uint8_t *v = tlvs + 3;
			*value = v[0] | ((uint32_t)v[1] << 8) | ((uint32_t)v[2] << 16) | ((uint32_t)v[3] << 24);
		}
		tlvs += 3u + width;
		len -= 3u + width;
	}
	printf("annibale-modem: DSD current DDS subscription=%lld switch_type=%lld\n",
	    (long long)values[0], (long long)values[1]);
}

static void
modem_nas_subscription_cell(const char *role, const uint8_t *tlvs, uint16_t len)
{
	int lte = -1, nr = -1;
	const uint8_t *nr_info = NULL;
	bool arfcn_present = false;
	uint32_t arfcn = 0;
	nas_sub.nr_cell_arfcn = 0;
	/* The caller validated TLV framing. Do not print PLMN, TAC or cell IDs. */
	for (; len != 0;) {
		unsigned width = tlvs[1] | ((unsigned)tlvs[2] << 8);
		const uint8_t *value = tlvs + 3;
		if (tlvs[0] == 0x13u) {
			if (lte != -1 || width < 19u || width != 19u + 10u * value[18]) {
				goto invalid;
			}
			unsigned pci = value[12] | ((unsigned)value[13] << 8);
			lte = 0;
			for (unsigned off = 19; pci <= 503u && off < width; off += 10u) {
				if ((value[off] | ((unsigned)value[off + 1] << 8)) == pci) {
					lte = 1;
					break;
				}
			}
		} else if (tlvs[0] == 0x2eu) {
			if (arfcn_present || width != 4u) {
				goto invalid;
			}
			arfcn_present = true;
			arfcn = value[0] | ((uint32_t)value[1] << 8) |
			    ((uint32_t)value[2] << 16) | ((uint32_t)value[3] << 24);
		} else if (tlvs[0] == 0x2fu) {
			if (nr_info != NULL || width != 22u) {
				goto invalid;
			}
			nr_info = value;
			nr = (value[14] | ((unsigned)value[15] << 8)) <= 1007u;
		}
		tlvs += 3u + width;
		len -= 3u + width;
	}
	printf("annibale-modem: NAS subscription %s cell sample=%u lte_serving_in_list=%d nr_pci_valid=%d\n",
	    role, nas_sub.recheck_at != 0 ? 2u : 1u, lte, nr);
	if (arfcn <= 3279165u) {
		nas_sub.nr_cell_arfcn = arfcn;
	}
	if (nr_info != NULL) {
		/* A 36-bit NCI field can still be a placeholder. Report presence only. */
		uint64_t nci = 0;
		for (unsigned i = 0; i < 8; i++) {
			nci |= (uint64_t)nr_info[6 + i] << (8u * i);
		}
		int rsrq = (int16_t)(nr_info[16] | (nr_info[17] << 8));
		int rsrp = (int16_t)(nr_info[18] | (nr_info[19] << 8));
		int snr = (int16_t)(nr_info[20] | (nr_info[21] << 8));
		printf("annibale-modem: NAS subscription %s NR cell sample=%u nci_populated=%u arfcn_valid=%u rsrq_x10=%d rsrp_x10=%d snr_x10=%d\n",
		    role, nas_sub.recheck_at != 0 ? 2u : 1u, nci > 0 && nci < 0xfffffffffULL,
		    nas_sub.nr_cell_arfcn != 0, rsrq, rsrp, snr);
	}
	return;
invalid:
	printf("annibale-modem: NAS subscription %s invalid cell data\n", role);
}

static void
modem_nas_subscription_bands(const char *role, const uint8_t *tlvs, uint16_t len)
{
	const uint8_t *lists[2] = {NULL, NULL};
	unsigned sample = nas_sub.recheck_at != 0 ? 2u : 1u;
	for (; len != 0;) {
		unsigned width = tlvs[1] | ((unsigned)tlvs[2] << 8);
		if (tlvs[0] == 0x01u || tlvs[0] == 0x11u) {
			unsigned slot = tlvs[0] == 0x11u;
			const uint8_t *value = tlvs + 3;
			if (lists[slot] != NULL || width == 0 || width != 1u + (slot ? 7u : 5u) * value[0]) {
				printf("annibale-modem: NAS subscription %s invalid RF band list\n", role);
				return;
			}
			lists[slot] = value;
		}
		tlvs += 3u + width;
		len -= 3u + width;
	}
	printf("annibale-modem: NAS subscription %s RF sample=%u legacy_count=%d extended_count=%d\n", role,
	    sample, lists[0] != NULL ? lists[0][0] : -1, lists[1] != NULL ? lists[1][0] : -1);
	/* Prefer the 32-bit channel when that list is present and nonempty. */
	bool extended = lists[1] != NULL && lists[1][0] != 0;
	const uint8_t *list = lists[extended];
	unsigned stride = extended ? 7u : 5u;
	for (unsigned i = 0; list != NULL && i < list[0]; i++) {
		const uint8_t *v = list + 1 + i * stride;
		if (v[0] == 0x08u || v[0] == 0x0cu) {
			unsigned band = v[1] | ((unsigned)v[2] << 8);
			uint32_t channel = v[3] | ((uint32_t)v[4] << 8);
			if (extended) {
				channel |= ((uint32_t)v[5] << 16) | ((uint32_t)v[6] << 24);
			}
			int match = v[0] == 0x0cu && extended && nas_sub.nr_cell_arfcn != 0 ?
			    channel == nas_sub.nr_cell_arfcn : -1;
			printf("annibale-modem: NAS subscription %s RF sample=%u rat=%s band_class=%u channel_valid=%u nr_cell_channel_match=%d\n",
			    role, sample, modem_rat_to_string(v[0]), band, channel != 0 && channel <= 3279165u, match);
		}
	}
}

static void
modem_nas_subscription_signal(const char *role, const uint8_t *tlvs, uint16_t len)
{
	const uint8_t *lte = NULL, *nr = NULL;
	for (; len != 0;) {
		unsigned width = tlvs[1] | ((unsigned)tlvs[2] << 8);
		if (tlvs[0] == 0x14u || tlvs[0] == 0x17u) {
			bool is_nr = tlvs[0] == 0x17u;
			const uint8_t **value = is_nr ? &nr : &lte;
			if (*value != NULL || width != (is_nr ? 4u : 6u)) {
				printf("annibale-modem: NAS subscription %s invalid signal data\n", role);
				return;
			}
			*value = tlvs + 3;
		}
		tlvs += 3u + width;
		len -= 3u + width;
	}
	int lte_rsrp = lte != NULL ? (int16_t)(lte[2] | (lte[3] << 8)) : INT16_MIN;
	int nr_rsrp = nr != NULL ? (int16_t)(nr[0] | (nr[1] << 8)) : INT16_MIN;
	printf("annibale-modem: NAS subscription %s signal sample=%u lte_present=%u nr_present=%u lte_rsrp=%d nr_rsrp=%d\n",
	    role, nas_sub.recheck_at != 0 ? 2u : 1u, lte != NULL, nr != NULL, lte_rsrp, nr_rsrp);
}

static void
modem_nas_subscription_indication(uint16_t id, const uint8_t *tlvs, uint16_t len)
{
	const char *role = nas_sub.role == 0 ? "primary" : "secondary";
	if (id == QMI_NAS_GET_SERVING_SYSTEM) {
		uint8_t reg, rat, ps_attach;
		if (modem_nas_serving_tlvs(tlvs, len, false, &ps_attach) && ps_attach <= 2u &&
		    annibale_qmi_nas_parse_serving(tlvs, len, &reg, &rat, NULL, NULL, NULL, 0)) {
			nas_sub.serving_events++;
			printf("annibale-modem: NAS subscription %s serving indication reg=%u rat=%s ps_attach=%u ready=%llu\n",
			    role, reg, modem_rat_to_string(rat), ps_attach, (unsigned long long)nas_sub.ready_interval);
		}
	} else if (id == NAS_NETWORK_REJECT &&
	    modem_nas_reject_report(nas_sub.role == 0 ? "NAS subscription primary" : "NAS subscription secondary", tlvs, len)) {
		nas_sub.reject_events++;
	}
}

static void
modem_nas_subscription_next(void)
{
	if (nas_sub.role == 0) {
		/* Give the second Bind a new client if the first was subscribed to indications. */
		nas_sub.switch_client = nas_sub.active;
		nas_sub.role = 1;
		nas_sub.message = NAS_BIND_SUBSCRIPTION;
	} else {
		nas_sub.message = NAS_GET_DUAL_STANDBY_PREF;
	}
	nas_sub.active = false;
	nas_sub.indications = false;
	nas_sub.serving_events = 0;
	nas_sub.reject_events = 0;
	nas_sub.recheck_at = 0;
}

static void
modem_nas_subscription_rx(__unused void *arg, uint32_t node, uint32_t port, const void *data, size_t size)
{
	const uint8_t *msg = data;
	if (node != QRTR_NODE_MPSS || size < QMI_HEADER_SIZE ||
	    (msg[0] != QMI_RESPONSE && msg[0] != QMI_INDICATION)) {
		return;
	}
	uint16_t txn = msg[1] | ((uint16_t)msg[2] << 8);
	uint16_t id = msg[3] | ((uint16_t)msg[4] << 8);
	uint16_t len = msg[5] | ((uint16_t)msg[6] << 8);
	if (size != QMI_HEADER_SIZE + (size_t)len) {
		return;
	}
	lck_mtx_lock(&modem_lock);
	if (msg[0] == QMI_INDICATION) {
		if (nas_sub.indications && !nas_sub.done && port == nas_sub.port &&
		    modem_nas_subscription_current()) {
			modem_nas_subscription_indication(id, msg + QMI_HEADER_SIZE, len);
		}
		goto out;
	}
	uint32_t expected_port = nas_sub.dsd_port ? nas_sub.dsd_port : nas_sub.port;
	if (nas_sub.pending && port == expected_port && txn == nas_sub.txn && id == nas_sub.message &&
	    modem_nas_subscription_current() && mach_absolute_time() < nas_sub.deadline) {
		const uint8_t *tlvs = msg + QMI_HEADER_SIZE;
		uint16_t result, error;
		const char *role = nas_sub.role == 0 ? "primary" : "secondary";
		if (!svc_qmi_read_exact_result(tlvs, len, &result, &error)) {
			goto out;
		}
		nas_sub.pending = false;
		if (nas_sub.dsd_port) {
			printf("annibale-modem: DSD Get Current DDS txn=%u result=%u error=%u\n", txn, result, error);
			if (result == 0) {
				modem_dsd_report_current_dds(tlvs, len);
			}
			nas_sub.done = true;
			goto out;
		}
		printf("annibale-modem: NAS subscription %s msg=%#x txn=%u result=%u error=%u\n",
		    role, id, txn, result, error);
		if (id == NAS_BIND_SUBSCRIPTION) {
			if (result == 0) {
				nas_sub.message = NAS_GET_SUBSCRIPTION_INFO;
			} else {
				modem_nas_subscription_next();
			}
		} else if (id == NAS_REGISTER_INDICATIONS) {
			nas_sub.indications = result == 0;
			nas_sub.message = QMI_NAS_GET_SERVING_SYSTEM;
		} else if (id == NAS_GET_SUBSCRIPTION_INFO) {
			if (result == 0) {
				int active = modem_nas_subscription_flag(tlvs, len, 0x11u);
				nas_sub.active = active == 1;
				printf("annibale-modem: NAS subscription %s priority=%d active=%d default_data=%d\n",
				    role, modem_nas_subscription_flag(tlvs, len, 0x10u),
				    active, modem_nas_subscription_flag(tlvs, len, 0x12u));
			}
			nas_sub.message = nas_sub.active ? NAS_REGISTER_INDICATIONS : QMI_NAS_GET_SERVING_SYSTEM;
		} else if (id == QMI_NAS_GET_SERVING_SYSTEM) {
			uint8_t reg, rat, ps_attach;
			if (result == 0) {
				if (modem_nas_serving_tlvs(tlvs, len, true, &ps_attach) && ps_attach <= 2u &&
				    annibale_qmi_nas_parse_serving(tlvs, len, &reg, &rat, NULL, NULL, NULL, 0)) {
					printf("annibale-modem: NAS subscription %s reg=%u rat=%s ps_attach=%u sample=%u ready=%llu\n",
					    role, reg, modem_rat_to_string(rat), ps_attach, nas_sub.recheck_at != 0 ? 2u : 1u,
					    (unsigned long long)nas_sub.ready_interval);
				} else {
					printf("annibale-modem: NAS subscription %s invalid serving data\n", role);
				}
			}
			nas_sub.message = QMI_NAS_GET_SYSTEM_INFO;
		} else if (id == QMI_NAS_GET_SYSTEM_INFO) {
			if (result == 0 &&
			    !modem_nas_system_info_report(nas_sub.role == 0 ? "NAS subscription primary system info" :
			    "NAS subscription secondary system info", tlvs, len)) {
				printf("annibale-modem: NAS subscription %s invalid system info\n", role);
			}
			nas_sub.message = nas_sub.recheck_at != 0 ? NAS_GET_CELL_LOCATION : NAS_GET_SELECTION_PREF;
		} else if (id == NAS_GET_SELECTION_PREF) {
			if (result == 0) {
				modem_nas_selection_report(nas_sub.role == 0 ? "NAS subscription primary" :
				    "NAS subscription secondary", tlvs, len);
			}
			nas_sub.message = NAS_GET_CELL_LOCATION;
		} else if (id == NAS_GET_CELL_LOCATION) {
			nas_sub.nr_cell_arfcn = 0;
			if (result == 0) {
				modem_nas_subscription_cell(role, tlvs, len);
			}
			nas_sub.message = NAS_GET_RF_BAND;
		} else if (id == NAS_GET_RF_BAND) {
			if (result == 0) {
				modem_nas_subscription_bands(role, tlvs, len);
			}
			nas_sub.message = QMI_NAS_GET_SIG_INFO;
		} else if (id == NAS_GET_DUAL_STANDBY_PREF) {
			if (result == 0 && !modem_nas_subscription_standby(tlvs, len)) {
				printf("annibale-modem: NAS standby invalid preference\n");
			}
			uint32_t dsd_node;
			if (annibale_qrtr_mpss_server_find(DSD_SERVICE, &dsd_node, &nas_sub.dsd_port)) {
				nas_sub.message = DSD_GET_CURRENT_DDS;
			} else {
				nas_sub.done = true;
				printf("annibale-modem: DSD Get Current DDS no MPSS service\n");
			}
		} else if (id == QMI_NAS_GET_SIG_INFO) {
			if (result == 0) {
				modem_nas_subscription_signal(role, tlvs, len);
			}
			if (nas_sub.active && nas_sub.recheck_at == 0) {
				clock_interval_to_deadline(NAS_SUB_RECHECK_SECONDS, NSEC_PER_SEC, &nas_sub.recheck_at);
				nas_sub.message = QMI_NAS_GET_SERVING_SYSTEM;
			} else {
				if (nas_sub.indications) {
					printf("annibale-modem: NAS subscription %s recheck serving_events=%u reject_events=%u\n",
					    role, nas_sub.serving_events, nas_sub.reject_events);
				}
				modem_nas_subscription_next();
			}
		}
	}
out:
	lck_mtx_unlock(&modem_lock);
}

static void
modem_nas_subscription_poll(void)
{
	if (!modem_nas_subscription_enabled() || nas_sub.switch_client) {
		return;
	}
	if (nas_sub.done) {
		/* Only a new confirmed interval may start another probe after the old client closes. */
		uint64_t ready = modem_subscription_ready_interval();
		if (nas_sub.client != NULL || ready == 0 || ready == nas_sub.ready_interval ||
		    !modem_subscription_card_current()) {
			return;
		}
		bzero(&nas_sub, sizeof(nas_sub));
	}
	if (nas_sub.client == NULL) {
		if (!qmi_slots[SLOT_NAS].online || qmi_slots[SLOT_NAS].node != QRTR_NODE_MPSS ||
		    !modem_subscription_card_current()) {
			return;
		}
		if (nas_sub.port != 0 && !modem_nas_subscription_current()) {
			nas_sub.done = true;
			return;
		}
		nas_sub.ready_interval = modem_subscription_ready_interval();
		nas_sub.client = annibale_qrtr.open(modem_nas_subscription_rx, modem_nas_subscription_server, NULL);
		if (nas_sub.client == NULL) {
			nas_sub.done = true;
			printf("annibale-modem: NAS subscription no QRTR client\n");
			return;
		}
		if (annibale_qrtr.lookup(nas_sub.client, DSD_SERVICE, 0, 0) != 0) {
			nas_sub.done = true;
			printf("annibale-modem: NAS subscription cannot watch DSD service\n");
			return;
		}
		nas_sub.port = qmi_slots[SLOT_NAS].port;
		nas_sub.uim_port = qmi_slots[SLOT_UIM].port;
		nas_sub.restart = mpss_restart_count;
		nas_sub.message = nas_sub.ready_interval ? NAS_BIND_SUBSCRIPTION : NAS_GET_DUAL_STANDBY_PREF;
		printf("annibale-modem: NAS subscription probe port=%u restart=%u dms_online=1 sim_ready=%u wds=off\n",
		    nas_sub.port, nas_sub.restart, nas_sub.ready_interval != 0);
	}
	if (!modem_nas_subscription_current() ||
	    (nas_sub.pending && mach_absolute_time() >= nas_sub.deadline)) {
		nas_sub.done = true;
		printf("annibale-modem: NAS subscription stopped role=%u msg=%#x txn=%u\n",
		    nas_sub.role, nas_sub.message, nas_sub.txn);
	} else if (!nas_sub.pending && (nas_sub.recheck_at == 0 || mach_absolute_time() >= nas_sub.recheck_at)) {
		const uint8_t binding[] = {1, 1, 0, nas_sub.role};
		const uint8_t indications[] = {0x13, 1, 0, 1, 0x21, 2, 0, 1, 0};
		uint8_t buf[QMI_HEADER_SIZE + sizeof(indications)];
		const uint8_t *tlvs = NULL;
		size_t tlv_len = 0;
		if (nas_sub.message == NAS_BIND_SUBSCRIPTION) {
			tlvs = binding;
			tlv_len = sizeof(binding);
		} else if (nas_sub.message == NAS_REGISTER_INDICATIONS) {
			tlvs = indications;
			tlv_len = sizeof(indications);
		}
		size_t len = annibale_qmi_encode_msg(buf, sizeof(buf), QMI_REQUEST, ++nas_sub.txn,
		    nas_sub.message, tlvs, tlv_len);
		uint32_t port = nas_sub.dsd_port ? nas_sub.dsd_port : nas_sub.port;
		int error = annibale_qrtr.send(nas_sub.client, QRTR_NODE_MPSS, port, buf, len);
		if (error == 0) {
			nas_sub.pending = true;
			clock_interval_to_deadline(5u, NSEC_PER_SEC, &nas_sub.deadline);
		} else {
			nas_sub.done = true;
			printf("annibale-modem: NAS subscription send failed msg=%#x error=%d\n", nas_sub.message, error);
		}
	}
}

/* Close outside modem_lock; QRTR may have a callback waiting for it. */
static void
modem_nas_subscription_close(bool stopping)
{
	if (nas_sub.client == NULL) {
		return;
	}
	lck_mtx_lock(&modem_lock);
	struct annibale_qrtr_port *client = NULL;
	if (nas_sub.done || stopping || nas_sub.switch_client) {
		client = nas_sub.client;
		nas_sub.client = NULL;
		nas_sub.pending = false;
		nas_sub.switch_client = false;
	}
	lck_mtx_unlock(&modem_lock);
	if (client != NULL) {
		annibale_qrtr.close(client);
	}
}
