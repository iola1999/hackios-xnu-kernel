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

#ifndef ANNIBALE_FP_HOST_TEST

static vm_offset_t fp_gpio85_page;
static vm_offset_t fp_gpio164_page;
static bool fp_initialized;
static uint32_t fp_hw_powered;
static uint32_t fp_panel_state = 1u;
static uint32_t fp_fod_fingers_mask;
static uint32_t fp_fod_down;
static uint32_t fp_fod_px;
static uint32_t fp_fod_py;
static uint32_t fp_fod_seq;
static uint32_t fp_wait_chan;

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
		printf("annibale-fp: RPMh ldob16 3.3V enable failed\n");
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
	printf("annibale-fp: sensor powered on (ldob16=3.3V gpio164=%#x/%#x gpio85=%#x/%#x)\n",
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
	printf("annibale-fp: sensor powered off\n");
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

static uint64_t
fp_now_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (ns / 1000000ULL) + 1ULL;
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
	os_atomic_store(&fp_fod_down, now_down, release);
	if (was_down != now_down) {
		os_atomic_add(&fp_fod_seq, 1u, seq_cst);
		wakeup(&fp_wait_chan);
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

/* Allow the finger pad to flatten on the glass before starting a ~400 ms ultrasonic SBI burst. */
static int
fp_settle_fod_impl(uint32_t settle_ms, uint32_t cancel_snap,
    lck_mtx_t *lock, uint32_t *cancel_gen, const bool *stopping)
{
	if (os_atomic_load(&fp_fod_down, acquire) == 0) {
		return 0;
	}
	lck_mtx_lock(lock);
	if (*stopping || os_atomic_load(cancel_gen, acquire) != cancel_snap ||
	    os_atomic_load(&fp_panel_state, acquire) == 0) {
		lck_mtx_unlock(lock);
		return ECANCELED;
	}
	struct timespec ts = { .tv_sec = 0, .tv_nsec = (long)settle_ms * 1000000L };
	int merr = msleep(&fp_wait_chan, lock, PZERO | PCATCH, "annibale-fp-settle", &ts);
	lck_mtx_unlock(lock);
	if (merr == EINTR || merr == ERESTART) {
		return EINTR;
	}
	if (*stopping || os_atomic_load(cancel_gen, acquire) != cancel_snap ||
	    os_atomic_load(&fp_panel_state, acquire) == 0) {
		return ECANCELED;
	}
	return (os_atomic_load(&fp_fod_down, acquire) != 0) ? 0 : EAGAIN;
}

#endif /* !ANNIBALE_FP_HOST_TEST */

#endif /* _ANNIBALE_FP_HW_INC_ */
