/*
 * annibale_fp_hw.inc - SM8750 QFS4008 power sequencing, TLMM GPIO 164 / 85,
 * and Goodix FOD ultrasonic target area touch notification.
 *
 * Only the individual 4 KiB TLMM pages for GPIO 85 and GPIO 164 are mapped;
 * TZ-reserved pins in qcom,gpios-reserved (36..39, 48..51, 74) are never mapped or read.
 * QUPv3_1 SE4 SPI belongs exclusively to QTEE (fpapp / fingerpr_ann).
 */

#ifndef _ANNIBALE_FP_HW_INC_
#define _ANNIBALE_FP_HW_INC_

#define FP_TLMM_PHYS            0x0f100000UL
#define FP_TLMM_PIN_PHYS(n)     (FP_TLMM_PHYS + 0x1000UL * (n))
#define FP_TLMM_PIN_SIZE        0x1000UL

#define FP_GPIO_IPC             85u     /* QBT_IPC / INTR from QFS4008 */
#define FP_GPIO_1V8_EN          164u    /* 1.8 V sensor supply enable */

#define FP_PIN_CFG_OFF          0UL
#define FP_PIN_IO_OFF           4UL
#define FP_PIN_INTR_CFG_OFF     8UL
#define FP_PIN_INTR_STS_OFF     12UL

#define FP_TLMM_EGPIO_PRESENT   (1u << 11)
#define FP_TLMM_EGPIO_ENABLE    (1u << 12)

/* 40-byte touch event consumed by fingerpr_ann policy_set_touchinfo (0x92dd0). */
struct fp_qfp_touch_event {
	uint32_t touch_id;
	uint32_t slot_id;   /* 1..10 (0 fails range check at 0x92e78) */
	uint32_t state;     /* 1 = DOWN, 2 = MOVE, 0 = UP */
	uint32_t x;         /* panel pixel X */
	uint32_t y;         /* panel pixel Y */
	uint32_t reserved;
	uint32_t minor;     /* touch width in pixels */
	uint32_t major;     /* touch height in pixels */
	uint64_t time_ms;   /* monotonic ms */
} __attribute__((packed));

_Static_assert(sizeof(struct fp_qfp_touch_event) == 40u, "fp_qfp_touch_event must be 40 bytes");

static uint32_t fp_aoi_x0 = ANNIBALE_FP_FOD_X0;
static uint32_t fp_aoi_y0 = ANNIBALE_FP_FOD_Y0;
static uint32_t fp_aoi_x1 = ANNIBALE_FP_FOD_X1;
static uint32_t fp_aoi_y1 = ANNIBALE_FP_FOD_Y1;

static inline bool
fp_point_in_fod_box(uint32_t px, uint32_t py)
{
	return annibale_fp_px_in_fod_box(px, py);
}

static inline void
fp_norm_to_panel_px(uint32_t x_norm, uint32_t y_norm, uint32_t *px_out, uint32_t *py_out)
{
	annibale_fp_norm_to_px(x_norm, y_norm, px_out, py_out);
}

/* Parse fingerpr_ann GetConfigValue("TEAV") "%d,%d,%d,%d,%d" -> (enabled, x0, y0, x1, y1). */
static inline bool
fp_parse_teav_aoi(const char *s)
{
	if (s == NULL) {
		return false;
	}
	uint32_t vals[5] = { 0 };
	const char *p = s;
	for (int i = 0; i < 5; i++) {
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p < '0' || *p > '9') {
			return false;
		}
		uint32_t v = 0;
		while (*p >= '0' && *p <= '9') {
			v = v * 10u + (uint32_t)(*p - '0');
			p++;
		}
		vals[i] = v;
		if (i < 4) {
			while (*p == ' ') {
				p++;
			}
			if (*p != ',') {
				return false;
			}
			p++;
		}
	}
	if (vals[3] > vals[1] + 32u && vals[4] > vals[2] + 32u &&
	    vals[3] <= 4096u && vals[4] <= 4096u) {
		fp_aoi_x0 = vals[1];
		fp_aoi_y0 = vals[2];
		fp_aoi_x1 = vals[3];
		fp_aoi_y1 = vals[4];
		return true;
	}
	return false;
}

static inline void
fp_pack_touch_event(void *dst, uint32_t touch_id, uint32_t state,
    uint32_t raw_px, uint32_t raw_py, uint64_t time_ms)
{
	/*
	 * fingerpr_ann findAOIRegion (0x93960) and findScanCoordinates (0x93e00) map
	 * (x, y) inside TEAV into a 5x3 sub-region grid (1..15) to aim the QFS4008
	 * scan window and select the matching combined BGE basis. Preserve the real
	 * contact centroid while clamping 4 px inside TEAV so edge presses resolve
	 * to the corresponding boundary sub-region instead of 0.
	 */
	uint32_t cx = (fp_aoi_x0 + fp_aoi_x1) / 2u;
	uint32_t cy = (fp_aoi_y0 + fp_aoi_y1) / 2u;
	uint32_t lo_x = fp_aoi_x0 + 4u, hi_x = (fp_aoi_x1 > 4u) ? (fp_aoi_x1 - 4u) : fp_aoi_x1;
	uint32_t lo_y = fp_aoi_y0 + 4u, hi_y = (fp_aoi_y1 > 4u) ? (fp_aoi_y1 - 4u) : fp_aoi_y1;
	uint32_t px = (raw_px == 0 && raw_py == 0) ? cx : raw_px;
	uint32_t py = (raw_px == 0 && raw_py == 0) ? cy : raw_py;
	if (px < lo_x) px = lo_x;
	if (px > hi_x) px = hi_x;
	if (py < lo_y) py = lo_y;
	if (py > hi_y) py = hi_y;

	struct fp_qfp_touch_event ev = {
		.touch_id = touch_id,
		.slot_id  = 1u,
		.state    = state,
		.x        = px,
		.y        = py,
		.reserved = 0u,
		.minor    = 160u,
		.major    = 160u,
		.time_ms  = time_ms,
	};
	memcpy(dst, &ev, sizeof(ev));
}

/* Decoded fingerpr_ann debug_lite ptype=0x05 (plen=163) ultrasonic CSI scan telemetry (0x1e4c50). */
struct fp_dl_csi_metrics {
	bool     valid;
	uint16_t dur_ms;
	uint8_t  aod_pass;
	uint8_t  iq_pass;
	uint32_t iq_x1e5;
	uint8_t  area_pct;
	int8_t   temp_c;
	uint32_t bg_x1e5;
	uint8_t  rej_kind;
	uint8_t  px_mean;
	uint8_t  px_std;
};

static inline bool
fp_parse_dl_csi_pkt(const uint8_t *pkt, size_t plen, struct fp_dl_csi_metrics *out)
{
	if (out == NULL) {
		return false;
	}
	bzero(out, sizeof(*out));
	if (pkt == NULL || plen < 163u || pkt[0] != 0x5fu || pkt[1] != 0x05u) {
		return false;
	}
	uint16_t decl = (uint16_t)pkt[2] | ((uint16_t)pkt[3] << 8);
	if (decl < 163u || decl > plen) {
		return false;
	}
	out->valid    = true;
	out->dur_ms   = (uint16_t)pkt[10] | ((uint16_t)pkt[11] << 8);
	out->aod_pass = pkt[15] & 0x0fu;
	out->iq_pass  = pkt[15] >> 4;
	memcpy(&out->iq_x1e5, pkt + 16, sizeof(uint32_t));
	out->area_pct = pkt[20];
	out->temp_c   = (int8_t)pkt[24];
	memcpy(&out->bg_x1e5, pkt + 44, sizeof(uint32_t));
	out->rej_kind = pkt[80];
	out->px_mean  = pkt[156];
	out->px_std   = pkt[157];
	return true;
}

/*
 * In active display-on mode (FD mode 0), fingerpr_ann csi_enroll_inject (0x15dd48)
 * always emits cont=0 and delegates held-finger retry to HLOS. Keep sampling while
 * the finger stays pressed inside FOD unless sub_code == -29 (0xE3 duplicate region,
 * where the user must lift and shift finger pose).
 */
static inline bool
fp_enroll_should_retry_held(int8_t cap_code, int8_t sub_code, bool fod_down,
    unsigned hold_try, unsigned max_tries)
{
	return fod_down && (hold_try + 1u < max_tries) && (cap_code < 0) && (sub_code != -29);
}

/*
 * Map mid-scan early lifts (< 420 ms total hold with finger already off FOD) to -16
 * (kBKStatusScanTooShort = 78) instead of -3 (kBKStatusCapturePartial = 86), since
 * lifting partway through a ~380 ms ultrasonic superframe burst scans bare air.
 */
static inline int32_t
fp_enroll_effective_code(int8_t cap_code, int8_t sub_code, bool fod_down_after,
    uint64_t hold_ms)
{
	if (cap_code >= 0) {
		return (int32_t)cap_code;
	}
	if (!fod_down_after && hold_ms < 420ULL && sub_code != -29) {
		return -16;
	}
	return (sub_code < 0) ? (int32_t)sub_code : (int32_t)cap_code;
}

/*
 * fingerpr_ann csi_reset_match_status_for_hlos (0x15f4a0) sets mres[0] = -1 both on
 * low-area landing frames (mres[319] == 0) and on genuine mismatches where area_pass==1
 * and IQ >= param(3235) (mres[319] == -123 / 0x85; marginal IQ sets -5).
 */
static inline bool
fp_match_should_retry_held(int32_t match_st, int8_t hlos_code_319, bool fod_down,
    unsigned hold_try, unsigned max_tries)
{
	if (!fod_down || hold_try + 1u >= max_tries || match_st == 1) {
		return false;
	}
	if (match_st == -1 && hlos_code_319 == -123) {
		return false;
	}
	return true;
}

static inline int32_t
fp_match_effective_status(int32_t ta_st, int32_t match_st, int8_t hlos_code_319)
{
	if (ta_st != 0) {
		return 0;
	}
	if (match_st == 1) {
		return 1;
	}
	if (match_st == -1 && hlos_code_319 == -123) {
		return -1;
	}
	return 0;
}

#ifndef ANNIBALE_FP_HOST_TEST

#define FP_LOG_RING_CAP         16384u

static LCK_GRP_DECLARE(fp_log_lck_grp, "annibale-fp-log");
static LCK_SPIN_DECLARE(fp_log_lck, &fp_log_lck_grp);
static char fp_log_ring[FP_LOG_RING_CAP];
static uint32_t fp_log_head;
static uint32_t fp_log_used;

static vm_offset_t fp_gpio85_page;
static vm_offset_t fp_gpio164_page;
static bool fp_initialized;
static uint32_t fp_hw_powered;
static uint32_t fp_panel_state = 1u;
static uint32_t fp_fod_fingers_mask;
static uint32_t fp_fod_down;
static uint32_t fp_fod_px;
static uint32_t fp_fod_py;
static uint64_t fp_fod_down_ms;
static uint32_t fp_fod_seq;
static uint32_t fp_wait_chan;
static uint32_t fp_settle_chan;

static uint64_t
fp_now_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (ns / 1000000ULL) + 1ULL;
}

static void __attribute__((format(printf, 1, 2)))
fp_klog(const char *fmt, ...)
{
	char body[208];
	char line[240];
	va_list ap;

	va_start(ap, fmt);
	(void)vsnprintf(body, sizeof(body), fmt, ap);
	va_end(ap);

	int n = snprintf(line, sizeof(line), "[%llums] %s",
	    (unsigned long long)fp_now_ms(), body);
	if (n <= 0) {
		return;
	}
	size_t len = MIN((size_t)n, sizeof(line) - 1u);
	lck_spin_lock(&fp_log_lck);
	for (size_t i = 0; i < len; i++) {
		fp_log_ring[fp_log_head] = line[i];
		fp_log_head = (fp_log_head + 1u) % FP_LOG_RING_CAP;
		if (fp_log_used < FP_LOG_RING_CAP) {
			fp_log_used++;
		}
	}
	lck_spin_unlock(&fp_log_lck);
	printf("annibale-fp: %s", body);
}

static bool
fp_interactive_command(u_long command, const void *data)
{
	if (command == ANNIBALE_FP_IOC_MATCH) {
		const struct annibale_fp_match_req *req = data;
		return req->wait_finger == 0 || req->wait_finger == 2u;
	}
	return command == ANNIBALE_FP_IOC_ENROLL_BEGIN || (command == ANNIBALE_FP_IOC_ENROLL_STEP &&
	       ((const struct annibale_fp_enroll_step *)data)->wait_finger == 0);
}

static void
fp_log_work_clock(uint32_t kind)
{
	uint32_t mhz[2];
	int32_t tenths[2];
	annibale_cpufreq_stats(mhz, tenths);
	fp_klog("work op=%u end_mhz=%u/%u\n", kind, mhz[0], mhz[1]);
}

SYSCTL_DECL(_kern_annibale);

static int
fp_log_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char *snap = kalloc_data(FP_LOG_RING_CAP + 1u, Z_WAITOK | Z_ZERO);
	if (snap == NULL) {
		return ENOMEM;
	}
	lck_spin_lock(&fp_log_lck);
	uint32_t used = fp_log_used;
	uint32_t start = (fp_log_head + FP_LOG_RING_CAP - used) % FP_LOG_RING_CAP;
	if (req->oldptr != USER_ADDR_NULL && req->oldlen > 0 && used + 1u > req->oldlen) {
		uint32_t trim = (used + 1u) - (uint32_t)req->oldlen;
		start = (start + trim) % FP_LOG_RING_CAP;
		used -= trim;
	}
	for (uint32_t i = 0; i < used; i++) {
		snap[i] = fp_log_ring[(start + i) % FP_LOG_RING_CAP];
	}
	snap[used] = '\0';
	lck_spin_unlock(&fp_log_lck);

	int err = (used == 0) ? SYSCTL_OUT(req, "(empty)", sizeof("(empty)")) :
	    SYSCTL_OUT(req, snap, used + 1u);
	kfree_data(snap, FP_LOG_RING_CAP + 1u);
	return err;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, fp_log, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, fp_log_sysctl, "A", "Touch ID QFS4008 diagnostic ring log");

static inline uint32_t
fp_mmio_rd(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void
fp_mmio_wr(vm_offset_t addr, uint32_t val)
{
	*(volatile uint32_t *)addr = val;
}

static int
fp_hw_map_once(void)
{
	if (fp_gpio85_page == 0) {
		vm_offset_t p85 = ml_io_map(FP_TLMM_PIN_PHYS(FP_GPIO_IPC), FP_TLMM_PIN_SIZE);
		if (p85 == 0) {
			return ENOMEM;
		}
		fp_gpio85_page = p85;
	}
	if (fp_gpio164_page == 0) {
		vm_offset_t p164 = ml_io_map(FP_TLMM_PIN_PHYS(FP_GPIO_1V8_EN), FP_TLMM_PIN_SIZE);
		if (p164 == 0) {
			return ENOMEM;
		}
		fp_gpio164_page = p164;
	}
	return 0;
}

static void
fp_hw_snapshot_gpios(struct annibale_fp_status *st)
{
	if (fp_gpio164_page != 0) {
		st->gpio164_cfg = fp_mmio_rd(fp_gpio164_page + FP_PIN_CFG_OFF);
		st->gpio164_io  = fp_mmio_rd(fp_gpio164_page + FP_PIN_IO_OFF);
	}
	if (fp_gpio85_page != 0) {
		st->gpio85_cfg  = fp_mmio_rd(fp_gpio85_page + FP_PIN_CFG_OFF);
		st->gpio85_io   = fp_mmio_rd(fp_gpio85_page + FP_PIN_IO_OFF);
	}
}

/* Arm TLMM raw falling-edge status latch on GPIO 85 without unmasking a GIC interrupt. */
static void
fp_hw_arm_ipc_latch(void)
{
	if (fp_gpio85_page == 0) {
		return;
	}
	/* Input, func 0, preserve pull, claim APSS TLMM ownership if pad advertises eGPIO. */
	uint32_t cfg = fp_mmio_rd(fp_gpio85_page + FP_PIN_CFG_OFF);
	uint32_t egpio = (cfg & FP_TLMM_EGPIO_PRESENT) ? FP_TLMM_EGPIO_ENABLE : 0u;
	if ((cfg & (0xfu << 2)) != 0 || (cfg & (1u << 9)) != 0 ||
	    (egpio != 0 && (cfg & FP_TLMM_EGPIO_ENABLE) == 0)) {
		fp_mmio_wr(fp_gpio85_page + FP_PIN_CFG_OFF, (cfg & 0x3u) | egpio);
	}
	/* Enable RAW_STATUS_EN (bit 4) + falling edge detect (bits [3:2] = 2 -> 0x08). */
	uint32_t icfg = fp_mmio_rd(fp_gpio85_page + FP_PIN_INTR_CFG_OFF);
	fp_mmio_wr(fp_gpio85_page + FP_PIN_INTR_CFG_OFF, (icfg & ~0x1fu) | 0x18u);
	fp_mmio_wr(fp_gpio85_page + FP_PIN_INTR_STS_OFF, 0u);
}

/*
 * Vendor power-on order (libqc_hal.so QfpTz::openSensor / xiaomi_fp):
 *   1. vreg3v3 ("ldob16", 3300 mV, HPM)
 *   2. 2 ms settle
 *   3. vreg1v8 (TLMM GPIO 164 output high)
 *   4. 5 ms settle + arm GPIO 85 IPC edge latch
 */
static int
fp_hw_power_on(void)
{
	if (os_atomic_load(&fp_hw_powered, acquire) != 0) {
		return 0;
	}
	int err = fp_hw_map_once();
	if (err != 0) {
		return err;
	}
	if (!annibale_rpmh_regulator("ldob16", 3300u, true, ANNIBALE_RPMH_MODE_HPM)) {
		fp_klog("RPMh ldob16 3.3V enable failed\n");
		return EIO;
	}
	delay_for_interval(2, NSEC_PER_MSEC);

	uint32_t cfg164 = fp_mmio_rd(fp_gpio164_page + FP_PIN_CFG_OFF);
	uint32_t egpio164 = (cfg164 & FP_TLMM_EGPIO_PRESENT) ? FP_TLMM_EGPIO_ENABLE : 0u;
	fp_mmio_wr(fp_gpio164_page + FP_PIN_IO_OFF, 2u);
	fp_mmio_wr(fp_gpio164_page + FP_PIN_CFG_OFF, (1u << 9) | egpio164); /* pull=none, func=0, 2mA, OE=1 */
	delay_for_interval(5, NSEC_PER_MSEC);

	fp_hw_arm_ipc_latch();
	os_atomic_store(&fp_hw_powered, 1u, release);
	fp_klog("sensor powered on (ldob16=3.3V gpio164=%#x/%#x gpio85=%#x/%#x)\n",
	    fp_mmio_rd(fp_gpio164_page + FP_PIN_CFG_OFF),
	    fp_mmio_rd(fp_gpio164_page + FP_PIN_IO_OFF),
	    fp_mmio_rd(fp_gpio85_page + FP_PIN_CFG_OFF),
	    fp_mmio_rd(fp_gpio85_page + FP_PIN_IO_OFF));
	return 0;
}

/* Vendor power-off order: vreg1v8 low -> 2 ms -> ldob16 off. */
static void
fp_hw_power_off(void)
{
	if (os_atomic_load(&fp_hw_powered, acquire) == 0) {
		return;
	}
	if (fp_gpio164_page != 0) {
		fp_mmio_wr(fp_gpio164_page + FP_PIN_IO_OFF, 0u);
	}
	delay_for_interval(2, NSEC_PER_MSEC);
	(void)annibale_rpmh_regulator("ldob16", 0u, false, ANNIBALE_RPMH_MODE_NONE);
	os_atomic_store(&fp_hw_powered, 0u, release);
	fp_klog("sensor powered off\n");
}

/* Lockless emergency quiesce from loader_return() after secondary CPUs stop. */
static void
fp_hw_quiesce_raw(void)
{
	if (os_atomic_load(&fp_hw_powered, acquire) != 0 && fp_gpio164_page != 0) {
		fp_mmio_wr(fp_gpio164_page + FP_PIN_IO_OFF, 0u);
		os_atomic_store(&fp_hw_powered, 0u, release);
	}
}

void
annibale_fp_notify_touch(uint32_t type, uint32_t finger, uint32_t x_norm, uint32_t y_norm)
{
	if (!fp_initialized || finger >= 16u || type > ANNIBALE_TOUCH_UP) {
		return;
	}
	uint32_t px = 0, py = 0;
	fp_norm_to_panel_px(x_norm, y_norm, &px, &py);
	bool in_box = (type != ANNIBALE_TOUCH_UP) && fp_point_in_fod_box(px, py);

	uint32_t old_mask = os_atomic_load(&fp_fod_fingers_mask, relaxed);
	uint32_t bit = 1u << finger;
	uint32_t new_mask = in_box ? (old_mask | bit) : (old_mask & ~bit);
	if (new_mask == old_mask && !in_box) {
		return;
	}
	os_atomic_store(&fp_fod_fingers_mask, new_mask, relaxed);
	if (in_box) {
		os_atomic_store(&fp_fod_px, px, relaxed);
		os_atomic_store(&fp_fod_py, py, relaxed);
	}
	uint32_t was_down = os_atomic_load(&fp_fod_down, relaxed);
	uint32_t now_down = (new_mask != 0) ? 1u : 0u;
	if (was_down == 0 && now_down != 0) {
		os_atomic_store(&fp_fod_down_ms, fp_now_ms(), relaxed);
	}
	os_atomic_store(&fp_fod_down, now_down, release);
	if (was_down != now_down) {
		os_atomic_add(&fp_fod_seq, 1u, seq_cst);
		wakeup(&fp_wait_chan);
		if (now_down == 0) {
			wakeup(&fp_settle_chan);
		}
	}
}

/* Wait for Goodix FOD touch down (or up when want_down == false), checking cancel_gen and panel state. */
static int
fp_wait_fod_impl(bool want_down, uint32_t timeout_ms, uint32_t cancel_snap,
    lck_mtx_t *lock, uint32_t *cancel_gen, const bool *stopping)
{
	uint64_t deadline = 0;
	uint32_t bounded_ms = (timeout_ms == 0 || timeout_ms > 60000u) ? 30000u : timeout_ms;
	clock_interval_to_deadline(bounded_ms, NSEC_PER_MSEC, &deadline);

	for (;;) {
		if (*stopping || os_atomic_load(cancel_gen, acquire) != cancel_snap ||
		    os_atomic_load(&fp_panel_state, acquire) == 0) {
			return ECANCELED;
		}
		bool is_down = (os_atomic_load(&fp_fod_down, acquire) != 0);
		if (want_down ? is_down : !is_down) {
			return 0;
		}
		if (mach_absolute_time() >= deadline) {
			return ETIMEDOUT;
		}
		lck_mtx_lock(lock);
		if (os_atomic_load(cancel_gen, acquire) != cancel_snap) {
			lck_mtx_unlock(lock);
			return ECANCELED;
		}
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 25000000L }; /* 25 ms */
		int merr = msleep(&fp_wait_chan, lock, PZERO | PCATCH, "annibale-fp-wait", &ts);
		lck_mtx_unlock(lock);
		if (merr == EINTR || merr == ERESTART) {
			return EINTR;
		}
	}
}

/* Allow the finger pad to flatten on the glass before starting a ~380 ms ultrasonic SBI burst. */
static int
fp_settle_fod_impl(uint32_t settle_ms, uint32_t cancel_snap,
    lck_mtx_t *lock, uint32_t *cancel_gen, const bool *stopping)
{
	if (os_atomic_load(&fp_fod_down, acquire) == 0) {
		return EAGAIN;
	}
	uint64_t deadline = 0;
	clock_interval_to_deadline(settle_ms, NSEC_PER_MSEC, &deadline);
	for (;;) {
		if (*stopping || os_atomic_load(cancel_gen, acquire) != cancel_snap ||
		    os_atomic_load(&fp_panel_state, acquire) == 0) {
			return ECANCELED;
		}
		if (os_atomic_load(&fp_fod_down, acquire) == 0) {
			return EAGAIN;
		}
		uint64_t now = mach_absolute_time();
		if (now >= deadline) {
			return 0;
		}
		lck_mtx_lock(lock);
		if (os_atomic_load(cancel_gen, acquire) != cancel_snap) {
			lck_mtx_unlock(lock);
			return ECANCELED;
		}
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 15000000L }; /* 15 ms slice */
		int merr = msleep(&fp_settle_chan, lock, PZERO | PCATCH, "annibale-fp-settle", &ts);
		lck_mtx_unlock(lock);
		if (merr == EINTR || merr == ERESTART) {
			return EINTR;
		}
	}
}

/*
 * Wait until the finger has been in contact for at least min_age_ms AND its touch
 * centroid shifts <= 8 px across a 30 ms slice (bounded by max_wait_ms), so the first
 * ultrasonic capture runs after the finger pad finishes rolling onto the glass.
 */
static int
fp_settle_fod_contact(uint32_t min_age_ms, uint32_t max_wait_ms, uint32_t cancel_snap,
    lck_mtx_t *lock, uint32_t *cancel_gen, const bool *stopping)
{
	if (os_atomic_load(&fp_fod_down, acquire) == 0) {
		return EAGAIN;
	}
	uint64_t enter_ms = fp_now_ms();
	uint64_t down_ms = os_atomic_load(&fp_fod_down_ms, relaxed);
	if (down_ms == 0 || down_ms > enter_ms) {
		down_ms = enter_ms;
	}
	uint32_t prev_px = os_atomic_load(&fp_fod_px, relaxed);
	uint32_t prev_py = os_atomic_load(&fp_fod_py, relaxed);

	for (;;) {
		if (*stopping || os_atomic_load(cancel_gen, acquire) != cancel_snap ||
		    os_atomic_load(&fp_panel_state, acquire) == 0) {
			return ECANCELED;
		}
		if (os_atomic_load(&fp_fod_down, acquire) == 0) {
			return EAGAIN;
		}
		uint64_t now_ms = fp_now_ms();
		if (now_ms - enter_ms >= (uint64_t)max_wait_ms) {
			return 0;
		}
		lck_mtx_lock(lock);
		if (os_atomic_load(cancel_gen, acquire) != cancel_snap) {
			lck_mtx_unlock(lock);
			return ECANCELED;
		}
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 30000000L }; /* 30 ms slice */
		int merr = msleep(&fp_settle_chan, lock, PZERO | PCATCH, "annibale-fp-contact", &ts);
		lck_mtx_unlock(lock);
		if (merr == EINTR || merr == ERESTART) {
			return EINTR;
		}
		if (os_atomic_load(&fp_fod_down, acquire) == 0) {
			return EAGAIN;
		}
		uint32_t cur_px = os_atomic_load(&fp_fod_px, relaxed);
		uint32_t cur_py = os_atomic_load(&fp_fod_py, relaxed);
		int32_t dx = (int32_t)cur_px - (int32_t)prev_px;
		int32_t dy = (int32_t)cur_py - (int32_t)prev_py;
		prev_px = cur_px;
		prev_py = cur_py;
		now_ms = fp_now_ms();
		if ((now_ms - down_ms >= (uint64_t)min_age_ms) &&
		    (dx * dx + dy * dy <= 64)) {
			return 0;
		}
	}
}

#else /* ANNIBALE_FP_HOST_TEST */
#define fp_klog(...) printf(__VA_ARGS__)
#endif /* !ANNIBALE_FP_HOST_TEST */

/* fingerpr_ann TA command IDs (verified against tz_app_cmd_handler @ 0x7ec). */
#define QFP_CMD_CLOSE_FRAMEWORK         116u
#define QFP_CMD_IDENTIFY_CAPTURE_VER    300u
#define QFP_CMD_ENROLL_BEGIN_VER        301u
#define QFP_CMD_SET_CONFIG_VALUE_VER    303u
#define QFP_CMD_GET_CONFIG_VALUE_VER    304u
#define QFP_CMD_GENERATE_CHALLENGE      309u
#define QFP_CMD_REVOKE_CHALLENGE        310u
#define QFP_CMD_VERIFY_AUTH_TOKEN       312u
#define QFP_CMD_ENROLL_CAPTURE_VER      322u
#define QFP_CMD_ENROLL_COMMIT_VER       323u
#define QFP_CMD_ENROLL_CANCEL_VER       324u
#define QFP_CMD_RETRIEVE_ENROLLEE_VER   325u
#define QFP_CMD_DELETE_ENROLLEE_VER     326u
#define QFP_CMD_DELETE_FINGER_VER       327u
#define QFP_CMD_CALIB_AND_TEST_VER      335u
#define QFP_CMD_PRE_ENROLL_VER          336u
#define QFP_CMD_VERIFY_ENROLL_VER       338u
#define QFP_CMD_POST_ENROLL_VER         339u
#define QFP_CMD_SET_STORAGE_PATH_VER    340u
#define QFP_CMD_SET_ENC_KEY_VER         342u
#define QFP_CMD_SET_FD_MODE_VER         350u
#define QFP_CMD_SET_TOUCHINFO_EVENT_VER 358u
#define QFP_CMD_IDENTIFY_CANCEL_VER     360u
#define QFP_CMD_IDENTIFY_INIT_VER       362u
#define QFP_CMD_IDENTIFY_FINAL_VER      363u
#define QFP_CMD_ENROLL_TAP_INIT_VER     364u
#define QFP_CMD_ENROLL_TAP_FINAL_VER    365u
#define QFP_CMD_GET_ADD_LOGGING_VER     367u
#define QFP_CMD_OPEN_FRAMEWORK_VER      379u
#define QFP_CMD_LOAD_BGE_BINS_VER       384u

#endif /* _ANNIBALE_FP_HW_INC_ */
