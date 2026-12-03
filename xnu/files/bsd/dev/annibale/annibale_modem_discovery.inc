/* The MPSS counters capture lengths and event categories from the existing paths. */
static uint32_t modem_mpss_discovery_arg;
static uint64_t mpss_discovery[MPSS_DISCOVERY_COUNTERS];

void
annibale_mpss_discovery_add(enum annibale_mpss_discovery_counter counter, uint32_t amount)
{
	if (modem_mpss_discovery_arg == 1) {
		(void)__atomic_fetch_add(&mpss_discovery[counter], amount, __ATOMIC_RELAXED);
	}
}

static void
modem_mpss_discovery_report(unsigned tick, unsigned restarts)
{
	static uint64_t previous[MPSS_DISCOVERY_COUNTERS];
	static unsigned previous_restarts;
	uint64_t counts[MPSS_DISCOVERY_COUNTERS];

	if (modem_mpss_discovery_arg != 1) {
		return;
	}
	for (unsigned i = 0; i < MPSS_DISCOVERY_COUNTERS; i++) {
		counts[i] = __atomic_load_n(&mpss_discovery[i], __ATOMIC_RELAXED);
	}
	if (previous_restarts == restarts && memcmp(previous, counts, sizeof(counts)) == 0) {
		return;
	}
	memcpy(previous, counts, sizeof(previous));
	previous_restarts = restarts;

	printf("annibale-modem: MPSS discovery tick=%u restarts=%u "
	    "rx_frames=%llu rx_bytes=%llu rx_length=%llu rx_reassembly=%llu rx_nomem=%llu rx_short=%llu rx_resync=%llu "
	    "ns_29=%llu ns_uim=%llu ns_dms=%llu ns_nas=%llu ns_other=%llu "
	    "rmtfs_ufs=%llu rmtfs_zero=%llu rmtfs_shadow=%llu rmtfs_preload=%llu rmtfs_preload_missing=%llu\n",
	    tick, restarts,
	    counts[MPSS_DISCOVERY_RX_FRAMES], counts[MPSS_DISCOVERY_RX_BYTES], counts[MPSS_DISCOVERY_RX_LENGTH],
	    counts[MPSS_DISCOVERY_RX_REASSEMBLY], counts[MPSS_DISCOVERY_RX_NOMEM], counts[MPSS_DISCOVERY_RX_SHORT],
	    counts[MPSS_DISCOVERY_RX_RESYNC], counts[MPSS_DISCOVERY_NS_29], counts[MPSS_DISCOVERY_NS_UIM],
	    counts[MPSS_DISCOVERY_NS_DMS], counts[MPSS_DISCOVERY_NS_NAS], counts[MPSS_DISCOVERY_NS_OTHER],
	    counts[MPSS_DISCOVERY_RMTFS_UFS], counts[MPSS_DISCOVERY_RMTFS_ZERO], counts[MPSS_DISCOVERY_RMTFS_SHADOW],
	    counts[MPSS_DISCOVERY_RMTFS_PRELOAD], counts[MPSS_DISCOVERY_RMTFS_PRELOAD_MISSING]);
}
