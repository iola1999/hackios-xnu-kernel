SYSCTL_DECL(_kern_annibale);

/* MiCode qcom_stats.c reads APSS sleep_stats as item 631 in global SMEM. */
#define SMEM_APSS_SLEEP_STATS 631u
struct apss_sleep_stats {
	uint32_t type, count;
	uint64_t entered, exited, accumulated;
};

static int
apss_sleep_stats_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	struct apss_sleep_stats first, second;
	uint32_t size = 0;
	char text[144];

	lck_mtx_lock(&aadsp_lock);
	bool mapped = smem_mapped_at_init;
	lck_mtx_unlock(&aadsp_lock);
	if (!mapped) {
		return ENXIO;
	}

	lck_mtx_lock(&annibale_smem_alloc_lock);
	uint32_t at = smem_item_in_partition(SMEM_GLOBAL, SMEM_GLOBAL, SMEM_APSS_SLEEP_STATS, &size);
	lck_mtx_unlock(&annibale_smem_alloc_lock);
	if (at == 0) {
		return SYSCTL_OUT(req, "unavailable", sizeof("unavailable"));
	}
	if (size < sizeof(first)) {
		return EIO;
	}

	/* The firmware can update this item while it is being read. */
	for (unsigned i = 0; i < 3; i++) {
		if (!smem_peek(at, &first, sizeof(first))) {
			return EIO;
		}
		__builtin_arm_dmb(0xf);
		if (!smem_peek(at, &second, sizeof(second))) {
			return EIO;
		}
		if (memcmp(&first, &second, sizeof(first)) == 0) {
			int length = snprintf(text, sizeof(text),
			    "type=%#x count=%u entered=%llu exited=%llu accumulated=%llu",
			    first.type, first.count, first.entered, first.exited, first.accumulated);
			return SYSCTL_OUT(req, text, MIN((size_t)length + 1, sizeof(text)));
		}
	}
	return EAGAIN;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, apss_sleep_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, apss_sleep_stats_sysctl, "A", "Raw APSS sleep statistics from global SMEM");
