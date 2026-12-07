/* Included by annibale_battery.c. Collect a bounded power window without writing to the Data volume. */
#define POWER_SAMPLE_COUNT 96
#define POWER_REPORT_SIZE (POWER_SAMPLE_COUNT * 128 + 128)

static LCK_MTX_DECLARE(battery_power_lock, &pmic_glink_lck_grp);
static struct {
	uint64_t start;
	unsigned count;
	struct battery_power_row {
		uint64_t uptime_ms, utc_ms;
		int32_t usb_uv, usb_ua, battery_uv, battery_ua, temp_centi;
		uint8_t soc, shown, external, status;
	} rows[POWER_SAMPLE_COUNT];
} battery_power;
static int battery_power_capture;

static int
battery_power_capture_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	int enable = os_atomic_load(&battery_power_capture, relaxed), changed = 0;
	int error = sysctl_io_number(req, enable, sizeof(enable), &enable, &changed);

	if (error == 0 && changed) {
		if (enable != 0 && enable != 1) {
			return EINVAL;
		}
		lck_mtx_lock(&battery_power_lock);
		if (enable) {
			battery_power.count = 0;
			battery_power.start = mach_absolute_time();
		}
		os_atomic_store(&battery_power_capture, enable, relaxed);
		lck_mtx_unlock(&battery_power_lock);
	}
	return error;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, battery_power_capture, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, battery_power_capture_sysctl, "I", "1: start a fresh in-memory power window, 0: stop");

static int
battery_power_report_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char *text = kalloc_data(POWER_REPORT_SIZE, Z_WAITOK);
	size_t used = 0;

	if (text == NULL) {
		return ENOMEM;
	}
	lck_mtx_lock(&battery_power_lock);
	used += scnprintf(text, POWER_REPORT_SIZE,
	    "active=%d rows=%u limit=%u\nuptime_ms utc_ms usb_uV usb_uA battery_uV battery_uA temp_centiC soc shown ext status\n",
	    os_atomic_load(&battery_power_capture, relaxed), battery_power.count, POWER_SAMPLE_COUNT);
	for (unsigned i = 0; i < battery_power.count; i++) {
		const struct battery_power_row *row = &battery_power.rows[i];

		used += scnprintf(text + used, POWER_REPORT_SIZE - used, "%llu %llu %d %d %d %d %d %u %u %u %u\n",
		    row->uptime_ms, row->utc_ms, row->usb_uv, row->usb_ua, row->battery_uv, row->battery_ua,
		    row->temp_centi, row->soc, row->shown, row->external, row->status);
	}
	lck_mtx_unlock(&battery_power_lock);
	int error = SYSCTL_OUT(req, text, used + 1);

	kfree_data(text, POWER_REPORT_SIZE);
	return error;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, battery_power_report, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, battery_power_report_sysctl, "A", "Most recent in-memory power window; zero USB readings are invalid");

static void
battery_power_sample(uint64_t asked, unsigned soc, const struct annibale_battery_state *state)
{
	uint64_t ns;
	clock_sec_t secs;
	clock_usec_t usecs;

	lck_mtx_lock(&pmic_glink_lock);
	struct mca_answer vbus = pmic_glink_state.mca[MCA_VBUS];
	struct mca_answer ibus = pmic_glink_state.mca[MCA_IBUS];
	lck_mtx_unlock(&pmic_glink_lock);

	lck_mtx_lock(&battery_power_lock);
	if (os_atomic_load(&battery_power_capture, relaxed) && asked >= battery_power.start) {
		struct battery_power_row *row = &battery_power.rows[battery_power.count++];
		bool valid = state->external && vbus.at >= asked && ibus.at >= asked &&
		    vbus.result == 0 && ibus.result == 0 && vbus.value > 0 && ibus.value > 0;

		clock_get_calendar_microtime(&secs, &usecs);
		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		*row = (struct battery_power_row){
			.uptime_ms = ns / NSEC_PER_MSEC, .utc_ms = (uint64_t)secs * 1000 + usecs / 1000,
			.usb_uv = valid ? vbus.value : 0, .usb_ua = valid ? ibus.value : 0,
			.battery_uv = state->voltage_uv, .battery_ua = state->current_ua,
			.temp_centi = state->temperature_hundredths, .soc = soc,
			.shown = state->percent_hundredths / 100, .external = state->external, .status = state->status,
		};
		if (battery_power.count == POWER_SAMPLE_COUNT) {
			os_atomic_store(&battery_power_capture, 0, relaxed);
		}
	}
	lck_mtx_unlock(&battery_power_lock);
}
