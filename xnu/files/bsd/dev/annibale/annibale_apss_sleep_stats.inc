SYSCTL_DECL(_kern_annibale);

/* MiCode qcom_stats.c reads APSS sleep_stats as item 631 in global SMEM. */
#define SMEM_APSS_SLEEP_STATS 631u
struct apss_sleep_stats {
	uint32_t type, count;
	uint64_t entered, exited, accumulated;
};

/* The item as it was between two updates by the firmware; 0, or an errno (ENOENT: no such item). */
static int
apss_sleep_stats_read(uint16_t host0, uint16_t host1, uint32_t item, struct apss_sleep_stats *stats)
{
	struct apss_sleep_stats second;
	uint32_t size = 0;

	lck_mtx_lock(&annibale_smem_alloc_lock);
	uint32_t at = smem_item_in_partition(host0, host1, item, &size);
	lck_mtx_unlock(&annibale_smem_alloc_lock);
	if (at == 0) {
		return ENOENT;
	}
	if (size < sizeof(*stats)) {
		return EIO;
	}
	for (unsigned i = 0; i < 3; i++) {
		if (!smem_peek(at, stats, sizeof(*stats))) {
			return EIO;
		}
		__builtin_arm_dmb(0xf);
		if (!smem_peek(at, &second, sizeof(second))) {
			return EIO;
		}
		if (memcmp(stats, &second, sizeof(second)) == 0) {
			return 0;
		}
	}
	return EAGAIN;
}

static bool
apss_sleep_stats_mapped(void)
{
	lck_mtx_lock(&aadsp_lock);
	bool mapped = smem_mapped_at_init;
	lck_mtx_unlock(&aadsp_lock);
	return mapped;
}

static int
apss_sleep_stats_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	struct apss_sleep_stats stats;
	char text[144];
	int error;

	if (!apss_sleep_stats_mapped()) {
		return ENXIO;
	}
	error = apss_sleep_stats_read(SMEM_GLOBAL, SMEM_GLOBAL, SMEM_APSS_SLEEP_STATS, &stats);
	if (error == ENOENT) {
		return SYSCTL_OUT(req, "unavailable", sizeof("unavailable"));
	}
	if (error != 0) {
		return error;
	}
	int length = snprintf(text, sizeof(text), "type=%#x count=%u entered=%llu exited=%llu accumulated=%llu",
	    stats.type, stats.count, stats.entered, stats.exited, stats.accumulated);
	return SYSCTL_OUT(req, text, MIN((size_t)length + 1, sizeof(text)));
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, apss_sleep_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, apss_sleep_stats_sysctl, "A", "Raw APSS sleep statistics from global SMEM");

/*
 * kern.annibale.subsystem_sleep: how often and how long the other processors on the chip have slept
 * since boot, from their own items (qcom_stats.c's subsystems[]: item number and SMEM host). A
 * subsystem still asleep (entered > exited) has its live sleep duration added using CNTVCT_EL0.
 * Primary subsystems report errors explicitly; optional SoC items (soccp/gpu/display/wpss/slpi)
 * are omitted when ENOENT on this board.
 */
static uint64_t
apss_sleep_effective_ticks(const struct apss_sleep_stats *stats, uint64_t cntvct)
{
	uint64_t total = stats->accumulated;

	if (stats->entered > stats->exited && cntvct > stats->entered) {
		total += cntvct - stats->entered;
	}
	return total;
}

static int
subsystem_sleep_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	static const struct {
		const char *name;
		uint16_t host;
		uint32_t item;
		bool optional;
	} subsystems[] = {
		{ "modem", 1, 605, false },
		{ "adsp", 2, 606, false },
		{ "adsp_island", 2, 613, false },
		{ "cdsp", 5, 607, false },
		{ "soccp", 19, 607, true },
		{ "gpu", 0, 609, true },
		{ "display", 0, 610, true },
		{ "wpss", 13, 605, true },
		{ "slpi", 3, 608, true },
		{ "slpi_island", 3, 613, true },
	};
	char text[512];
	int length = 0;
	uint64_t now, cntvct;

	if (!apss_sleep_stats_mapped()) {
		return ENXIO;
	}
	cntvct = __builtin_arm_rsr64("CNTVCT_EL0");
	for (unsigned i = 0; i < sizeof(subsystems) / sizeof(subsystems[0]); i++) {
		struct apss_sleep_stats stats;
		int error = apss_sleep_stats_read(SMEM_US, subsystems[i].host, subsystems[i].item, &stats);

		if (error != 0) {
			if (subsystems[i].optional && error == ENOENT) {
				continue;
			}
			length += scnprintf(text + length, sizeof(text) - (size_t)length, "%s=error%d ", subsystems[i].name, error);
			continue;
		}
		uint64_t ticks = apss_sleep_effective_ticks(&stats, cntvct);
		length += scnprintf(text + length, sizeof(text) - (size_t)length, "%s=%u/%llums%s ", subsystems[i].name,
		    stats.count, ticks / 19200u, stats.entered > stats.exited ? "+asleep" : "");
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	length += scnprintf(text + length, sizeof(text) - (size_t)length, "uptime=%llums", now / NSEC_PER_MSEC);
	return SYSCTL_OUT(req, text, (size_t)length + 1);
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, subsystem_sleep, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, subsystem_sleep_sysctl, "A", "Times and time the modem, ADSP and CDSP slept since boot");
