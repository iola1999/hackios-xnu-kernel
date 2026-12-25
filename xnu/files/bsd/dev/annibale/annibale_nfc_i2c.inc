/*
 * annibale_nfc_i2c.inc - Dedicated open-drain GPIO32/33 bitbang I2C transport,
 * TLMM/GCC read-only N0 snapshot, VEN reset pulse, and lockless pin restore
 * for NXP SN220U on REDMI K90 (annibale, SM8750).
 *
 * Included by annibale_nfc.c to keep every file well under 1200 lines.
 *
 * Hardware safety invariants (docs/analysis/2026-12-25-nfc-access-card-feasibility.md §4.2-4.3
 * and mainline Linux pinctrl-sm8750.c / pinctrl-msm.c):
 *   - Only GPIO32..35 and GPIO75 pages are mapped; TZ-reserved GPIO74 is never mapped or touched.
 *   - GPIO35 (CLKREQ) and GPIO75 (IRQ) are strictly read-only.
 *   - SM8750 TLMM CFG bits: bit 11 = RO EGPIO_PRESENT, bit 12 = R/W EGPIO_ENABLE (1 = APSS TLMM,
 *     0 = island/cold-reset), bit 13 = R/W I2C_PULL (on-SoC 2.2 kOhm strong pull-up, matching
 *     annibale.dts.gz qupv3_se0_i2c_sda/scl_active).
 *   - N0 snapshot is strictly read-only (zero writes); active I2C/VEN sets EGPIO_ENABLE=1 on
 *     eGPIO-capable pads (GPIO32/33/34) only after N0 confirms AP ownership and halted SE0 clock.
 *   - Original pre-NFC cold CFG for GPIO32/33 is saved and restored on annibale_nfc_stop() and
 *     lockless annibale_nfc_quiesce().
 *   - ANNIBALE_BUSY_NFC is held ONLY during active I2C / VEN hardware operations, never while idle.
 */

#ifndef _ANNIBALE_NFC_I2C_INC_
#define _ANNIBALE_NFC_I2C_INC_

#define NFC_TLMM_PHYS               0x0f100000UL
#define NFC_PIN_SDA                 32u
#define NFC_PIN_SCL                 33u
#define NFC_PIN_VEN                 34u
#define NFC_PIN_CLKREQ              35u
#define NFC_PIN_IRQ                 75u

#define NFC_TLMM_BUS_FIRST          NFC_PIN_SDA
#define NFC_TLMM_BUS_COUNT          4u /* GPIO32, 33, 34, 35 only (excludes GPIO74) */
#define NFC_TLMM_BUS_PHYS           (NFC_TLMM_PHYS + 0x1000UL * NFC_TLMM_BUS_FIRST)
#define NFC_TLMM_BUS_SIZE           (0x1000UL * NFC_TLMM_BUS_COUNT)
#define NFC_TLMM_IRQ_PHYS           (NFC_TLMM_PHYS + 0x1000UL * NFC_PIN_IRQ)
#define NFC_TLMM_IRQ_SIZE           0x1000UL

#define NFC_GCC_SE0_PAGE_PHYS       0x00118000UL
#define NFC_GCC_SE0_PAGE_SIZE       0x1000UL
#define NFC_GCC_SE0_CBCR_OFF        0x0004UL
#define NFC_CBCR_CLK_OFF            (1u << 31)

#define NFC_TLMM_CFG_PULL_MASK      0x3u
#define NFC_TLMM_CFG_PULL_UP        3u
#define NFC_TLMM_CFG_FUNC_SHIFT     2u
#define NFC_TLMM_CFG_FUNC_MASK      0x3cu
#define NFC_TLMM_CFG_DRV_6MA        (2u << 6)
#define NFC_TLMM_CFG_OE             (1u << 9)
#define NFC_TLMM_CFG_LOW10          0x3ffu
#define NFC_TLMM_CFG_EGPIO_PRESENT  (1u << 11) /* RO capability bit on SM8750 */
#define NFC_TLMM_CFG_EGPIO_ENABLE   (1u << 12) /* R/W: 1 = APSS TLMM, 0 = island/cold-reset */
#define NFC_TLMM_CFG_I2C_PULL       (1u << 13) /* R/W: 1 = on-SoC 2.2 kOhm strong I2C pull-up */
#define NFC_TLMM_CFG_RW_MASK        (NFC_TLMM_CFG_LOW10 | NFC_TLMM_CFG_EGPIO_ENABLE | NFC_TLMM_CFG_I2C_PULL)
#define NFC_TLMM_IO_IN              (1u << 0)
#define NFC_TLMM_IO_OUT             (1u << 1)

#define NFC_I2C_ADDR_7BIT           0x28u
#define NFC_I2C_ADDR_WRITE          ((uint8_t)(NFC_I2C_ADDR_7BIT << 1))       /* 0x50 */
#define NFC_I2C_ADDR_READ           ((uint8_t)((NFC_I2C_ADDR_7BIT << 1) | 1u)) /* 0x51 */
#define NFC_I2C_HALF_PERIOD_US      5u    /* ~100 kHz open-drain bitbang */
#define NFC_I2C_SCL_STRETCH_LOOPS   5000u /* up to 25 ms SCL stretch */
#define NFC_I2C_IRQ_WAIT_RETRIES    5u    /* up to 5 x 3 ms pre-write IRQ wait */
#define NFC_I2C_NACK_MAX_RETRIES    5u    /* up to 5 x 3 ms standby wake retry */
#define NFC_I2C_RETRY_DELAY_MS      3u

#define NFC_VEN_HIGH_WAIT_MS        10u
#define NFC_VEN_LOW_WAIT_MS         20u
#define NFC_CBCR_POLL_SAMPLES       100u
#define NFC_CBCR_POLL_STEP_MS       10u   /* 100 x 10 ms = 1 s halt observation */

static vm_offset_t nfc_tlmm_bus;
static vm_offset_t nfc_tlmm_irq;
static vm_offset_t nfc_gcc_se0;

/* Lockless snapshot for loader_return() -> annibale_nfc_quiesce(). */
static bool nfc_pins_borrowed;
static bool nfc_cold_pins_saved;
static uint32_t nfc_cold_sda_cfg;
static uint32_t nfc_cold_scl_cfg;
static uint32_t nfc_saved_sda_cfg;
static uint32_t nfc_saved_scl_cfg;

static uint32_t
nfc_mmio_rd(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static void
nfc_mmio_wr(vm_offset_t addr, uint32_t val)
{
	*(volatile uint32_t *)addr = val;
	__builtin_arm_dsb(0xf);
}

static vm_offset_t
nfc_pin_cfg_addr(uint32_t pin)
{
	if (pin >= NFC_TLMM_BUS_FIRST && pin < NFC_TLMM_BUS_FIRST + NFC_TLMM_BUS_COUNT) {
		return nfc_tlmm_bus + 0x1000UL * (pin - NFC_TLMM_BUS_FIRST);
	}
	if (pin == NFC_PIN_IRQ) {
		return nfc_tlmm_irq;
	}
	return 0;
}

static uint32_t
nfc_pin_rd_cfg(uint32_t pin)
{
	vm_offset_t addr = nfc_pin_cfg_addr(pin);
	return addr != 0 ? nfc_mmio_rd(addr) : 0u;
}

static uint32_t
nfc_pin_rd_io(uint32_t pin)
{
	vm_offset_t addr = nfc_pin_cfg_addr(pin);
	return addr != 0 ? nfc_mmio_rd(addr + 4UL) : 0u;
}

static bool
nfc_pin_is_writable(uint32_t pin)
{
	/* GPIO35 (CLKREQ) and GPIO75 (IRQ) are strictly read-only; GPIO74 is never mapped. */
	return pin == NFC_PIN_SDA || pin == NFC_PIN_SCL || pin == NFC_PIN_VEN;
}

static bool
nfc_pin_conflict(uint32_t pin)
{
	uint32_t cfg = nfc_pin_rd_cfg(pin);
	if (cfg == 0xffffffffu) {
		return true;
	}
	uint32_t func = (cfg & NFC_TLMM_CFG_FUNC_MASK) >> NFC_TLMM_CFG_FUNC_SHIFT;
	if (pin == NFC_PIN_SDA || pin == NFC_PIN_SCL) {
		/* Expect GPIO (0) or qup1_se0 (1); any other function indicates a conflicting owner. */
		return func > 1u;
	}
	if (pin == NFC_PIN_VEN) {
		return func != 0u;
	}
	return true;
}

static uint32_t
nfc_read_egpio_mask(void)
{
	uint32_t mask = 0;
	if (nfc_pin_conflict(NFC_PIN_SDA)) {
		mask |= (1u << ANNIBALE_NFC_PIN_IDX_SDA);
	}
	if (nfc_pin_conflict(NFC_PIN_SCL)) {
		mask |= (1u << ANNIBALE_NFC_PIN_IDX_SCL);
	}
	if (nfc_pin_conflict(NFC_PIN_VEN)) {
		mask |= (1u << ANNIBALE_NFC_PIN_IDX_VEN);
	}
	return mask;
}

static bool
nfc_irq_high(void)
{
	return (nfc_pin_rd_io(NFC_PIN_IRQ) & NFC_TLMM_IO_IN) != 0;
}

static bool
nfc_pin_in(uint32_t pin)
{
	return (nfc_pin_rd_io(pin) & NFC_TLMM_IO_IN) != 0;
}

static int
nfc_map_mmio_once(void)
{
	if (nfc_tlmm_bus == 0) {
		nfc_tlmm_bus = ml_io_map(NFC_TLMM_BUS_PHYS, NFC_TLMM_BUS_SIZE);
	}
	if (nfc_tlmm_irq == 0) {
		nfc_tlmm_irq = ml_io_map(NFC_TLMM_IRQ_PHYS, NFC_TLMM_IRQ_SIZE);
	}
	if (nfc_gcc_se0 == 0) {
		nfc_gcc_se0 = ml_io_map(NFC_GCC_SE0_PAGE_PHYS, NFC_GCC_SE0_PAGE_SIZE);
	}
	if (nfc_tlmm_bus == 0 || nfc_tlmm_irq == 0 || nfc_gcc_se0 == 0) {
		return ENOMEM;
	}
	return 0;
}

static void
nfc_sleep_ms(uint32_t ms)
{
	if (ms > 0) {
		delay_for_interval(ms, NSEC_PER_MSEC);
	}
}

static void
nfc_i2c_half_delay(void)
{
	delay_for_interval(NFC_I2C_HALF_PERIOD_US, NSEC_PER_USEC);
}

/*
 * Safe APSS TLMM CFG write: preserves RO bit 11 (EGPIO_PRESENT) and bits [31:14],
 * sets bit 12 (EGPIO_ENABLE=1) when EGPIO_PRESENT is set (matching mainline Linux
 * pinctrl-msm.c msm_pinmux_set_mux and existing K90 SM8750 drivers), and optionally
 * enables bit 13 (on-SoC 2.2 kOhm strong I2C pull-up) for open-drain SDA/SCL release.
 */
static bool
nfc_pin_wr_cfg_ap(uint32_t pin, uint32_t low10, bool i2c_pull)
{
	if (!nfc_pin_is_writable(pin)) {
		return false;
	}
	vm_offset_t addr = nfc_pin_cfg_addr(pin);
	if (addr == 0) {
		return false;
	}
	uint32_t cur = nfc_mmio_rd(addr);
	if (cur == 0xffffffffu) {
		return false;
	}
	uint32_t next = (cur & ~NFC_TLMM_CFG_RW_MASK) | (low10 & NFC_TLMM_CFG_LOW10);
	if ((cur & NFC_TLMM_CFG_EGPIO_PRESENT) != 0) {
		next |= NFC_TLMM_CFG_EGPIO_ENABLE;
	}
	if (i2c_pull) {
		next |= NFC_TLMM_CFG_I2C_PULL;
	}
	nfc_mmio_wr(addr, next);
	return true;
}

static bool
nfc_pin_restore_cfg(uint32_t pin, uint32_t saved)
{
	if (!nfc_pin_is_writable(pin)) {
		return false;
	}
	vm_offset_t addr = nfc_pin_cfg_addr(pin);
	if (addr == 0) {
		return false;
	}
	uint32_t cur = nfc_mmio_rd(addr);
	if (cur == 0xffffffffu) {
		return false;
	}
	uint32_t next = (cur & ~NFC_TLMM_CFG_RW_MASK) | (saved & NFC_TLMM_CFG_RW_MASK);
	nfc_mmio_wr(addr, next);
	return true;
}

static bool
nfc_pin_wr_io_safe(uint32_t pin, uint32_t io_val)
{
	if (!nfc_pin_is_writable(pin)) {
		return false;
	}
	vm_offset_t addr = nfc_pin_cfg_addr(pin);
	if (addr == 0) {
		return false;
	}
	if (nfc_mmio_rd(addr) == 0xffffffffu) {
		return false;
	}
	nfc_mmio_wr(addr + 4UL, io_val);
	return true;
}

/* Lockless pin restore: safe to invoke from loader_return() when other CPUs are stopped. */
static void
nfc_i2c_restore_pins_raw(void)
{
	if ((!os_atomic_load(&nfc_pins_borrowed, acquire) && !os_atomic_load(&nfc_cold_pins_saved, acquire)) ||
	    nfc_tlmm_bus == 0) {
		return;
	}
	uint32_t sda_saved = os_atomic_load(&nfc_cold_pins_saved, acquire) ?
	    os_atomic_load(&nfc_cold_sda_cfg, relaxed) : os_atomic_load(&nfc_saved_sda_cfg, relaxed);
	uint32_t scl_saved = os_atomic_load(&nfc_cold_pins_saved, acquire) ?
	    os_atomic_load(&nfc_cold_scl_cfg, relaxed) : os_atomic_load(&nfc_saved_scl_cfg, relaxed);
	(void)nfc_pin_restore_cfg(NFC_PIN_SDA, sda_saved);
	(void)nfc_pin_restore_cfg(NFC_PIN_SCL, scl_saved);
	os_atomic_store(&nfc_pins_borrowed, false, release);
	os_atomic_store(&nfc_cold_pins_saved, false, release);
}

/* Must be called with nfc_lock held. Reads cold hardware snapshot without any writes. */
static void
nfc_snapshot_hw_readonly_locked(void)
{
	static const uint32_t pins[ANNIBALE_NFC_GPIO_COUNT] = {
		NFC_PIN_SDA, NFC_PIN_SCL, NFC_PIN_VEN, NFC_PIN_CLKREQ, NFC_PIN_IRQ
	};

	for (uint32_t i = 0; i < ANNIBALE_NFC_GPIO_COUNT; i++) {
		nfc_info.gpio_cfg[i] = nfc_pin_rd_cfg(pins[i]);
		nfc_info.gpio_io[i] = nfc_pin_rd_io(pins[i]);
	}
	nfc_info.egpio_blocked_mask = nfc_read_egpio_mask();
	nfc_info.ven_level = (nfc_info.gpio_io[ANNIBALE_NFC_PIN_IDX_VEN] & NFC_TLMM_IO_IN) != 0 ? 1u : 0u;
	nfc_info.irq_level = (nfc_info.gpio_io[ANNIBALE_NFC_PIN_IDX_IRQ] & NFC_TLMM_IO_IN) != 0 ? 1u : 0u;

	uint32_t cbcr = nfc_mmio_rd(nfc_gcc_se0 + NFC_GCC_SE0_CBCR_OFF);
	nfc_info.se0_cbcr_start = cbcr;
	nfc_info.se0_clk_seen_on = (cbcr & NFC_CBCR_CLK_OFF) == 0 ? 1u : 0u;

	for (uint32_t i = 0; i < NFC_CBCR_POLL_SAMPLES; i++) {
		nfc_sleep_ms(NFC_CBCR_POLL_STEP_MS);
		cbcr = nfc_mmio_rd(nfc_gcc_se0 + NFC_GCC_SE0_CBCR_OFF);
		if ((cbcr & NFC_CBCR_CLK_OFF) == 0) {
			nfc_info.se0_clk_seen_on = 1u;
		}
	}
	nfc_info.se0_cbcr_end = cbcr;
}

static void
nfc_note_egpio_fault_locked(void)
{
	nfc_info.egpio_blocked_mask = nfc_read_egpio_mask();
	nfc_info.owner = ANNIBALE_NFC_OWNER_UNKNOWN;
	nfc_info.state = ANNIBALE_NFC_STATE_FAULT;
	nfc_info.last_errno = EACCES;
}

/* Open-drain helpers: high = release line (input + pull-up + 2.2k I2C_PULL), low = drive 0 (OE=1, 6 mA, IO=0). */
static bool
nfc_od_set(uint32_t pin, bool high)
{
	if (high) {
		return nfc_pin_wr_cfg_ap(pin, NFC_TLMM_CFG_PULL_UP, true);
	}
	if (!nfc_pin_wr_io_safe(pin, 0u)) {
		return false;
	}
	return nfc_pin_wr_cfg_ap(pin, NFC_TLMM_CFG_OE | NFC_TLMM_CFG_DRV_6MA, false);
}

static bool
nfc_i2c_scl_high(void)
{
	if (!nfc_od_set(NFC_PIN_SCL, true)) {
		return false;
	}
	for (uint32_t i = 0; i < NFC_I2C_SCL_STRETCH_LOOPS; i++) {
		if (nfc_pin_in(NFC_PIN_SCL)) {
			nfc_i2c_half_delay();
			return true;
		}
		nfc_i2c_half_delay();
	}
	return nfc_pin_in(NFC_PIN_SCL);
}

static bool
nfc_i2c_scl_low(void)
{
	if (!nfc_od_set(NFC_PIN_SCL, false)) {
		return false;
	}
	nfc_i2c_half_delay();
	return true;
}

static bool
nfc_i2c_sda_set(bool high)
{
	return nfc_od_set(NFC_PIN_SDA, high);
}

static bool
nfc_i2c_bus_recover(void)
{
	if (!nfc_i2c_sda_set(true) || !nfc_i2c_scl_high()) {
		return false;
	}
	if (nfc_pin_in(NFC_PIN_SDA) && nfc_pin_in(NFC_PIN_SCL)) {
		return true;
	}
	for (uint32_t i = 0; i < 9u; i++) {
		if (!nfc_i2c_scl_low() || !nfc_i2c_sda_set(true) || !nfc_i2c_scl_high()) {
			return false;
		}
		if (nfc_pin_in(NFC_PIN_SDA)) {
			break;
		}
	}
	if (!nfc_i2c_sda_set(false)) {
		return false;
	}
	nfc_i2c_half_delay();
	bool ok = nfc_i2c_scl_high() && nfc_i2c_sda_set(true);
	nfc_i2c_half_delay();
	return ok && nfc_pin_in(NFC_PIN_SDA) && nfc_pin_in(NFC_PIN_SCL);
}

static bool
nfc_i2c_start(void)
{
	if (!nfc_i2c_sda_set(true) || !nfc_i2c_scl_high() || !nfc_pin_in(NFC_PIN_SDA)) {
		return false;
	}
	if (!nfc_i2c_sda_set(false)) {
		return false;
	}
	nfc_i2c_half_delay();
	return nfc_i2c_scl_low();
}

static bool
nfc_i2c_stop(void)
{
	if (!nfc_i2c_sda_set(false)) {
		return false;
	}
	nfc_i2c_half_delay();
	bool clocked = nfc_i2c_scl_high();
	bool released = nfc_i2c_sda_set(true);
	nfc_i2c_half_delay();
	return clocked && released;
}

/* Returns: 0 = ACK, EAGAIN = NACK (bus healthy), EIO = bus/egpio/stretch error. */
static int
nfc_i2c_write_byte(uint8_t byte)
{
	for (int bit = 7; bit >= 0; bit--) {
		if (!nfc_i2c_sda_set(((byte >> bit) & 1u) != 0)) {
			return EIO;
		}
		nfc_i2c_half_delay();
		if (!nfc_i2c_scl_high()) {
			(void)nfc_i2c_scl_low();
			return EIO;
		}
		if (!nfc_i2c_scl_low()) {
			return EIO;
		}
	}
	if (!nfc_i2c_sda_set(true)) {
		return EIO;
	}
	nfc_i2c_half_delay();
	if (!nfc_i2c_scl_high()) {
		(void)nfc_i2c_scl_low();
		return EIO;
	}
	bool ack = !nfc_pin_in(NFC_PIN_SDA);
	if (!nfc_i2c_scl_low()) {
		return EIO;
	}
	return ack ? 0 : EAGAIN;
}

static bool
nfc_i2c_read_byte(bool send_ack, uint8_t *out)
{
	uint8_t byte = 0;

	if (!nfc_i2c_sda_set(true)) {
		return false;
	}
	for (int bit = 7; bit >= 0; bit--) {
		nfc_i2c_half_delay();
		if (!nfc_i2c_scl_high()) {
			(void)nfc_i2c_scl_low();
			return false;
		}
		if (nfc_pin_in(NFC_PIN_SDA)) {
			byte |= (uint8_t)(1u << bit);
		}
		if (!nfc_i2c_scl_low()) {
			return false;
		}
	}
	if (!nfc_i2c_sda_set(!send_ack)) {
		return false;
	}
	nfc_i2c_half_delay();
	bool clocked = nfc_i2c_scl_high();
	bool lowered = nfc_i2c_scl_low();
	bool released = nfc_i2c_sda_set(true);
	if (!clocked || !lowered || !released) {
		return false;
	}
	*out = byte;
	return true;
}

static bool
nfc_cfg_is_active_pullup(uint32_t cfg)
{
	if ((cfg & NFC_TLMM_CFG_PULL_MASK) != NFC_TLMM_CFG_PULL_UP) {
		return false;
	}
	if ((cfg & NFC_TLMM_CFG_EGPIO_PRESENT) != 0 && (cfg & NFC_TLMM_CFG_EGPIO_ENABLE) == 0) {
		return false;
	}
	return true;
}

static int
nfc_i2c_acquire_pins_locked(void)
{
	if (nfc_map_mmio_once() != 0) {
		return ENOMEM;
	}
	if (nfc_pin_conflict(NFC_PIN_SDA) || nfc_pin_conflict(NFC_PIN_SCL)) {
		nfc_note_egpio_fault_locked();
		return EACCES;
	}
	uint32_t sda_cfg = nfc_pin_rd_cfg(NFC_PIN_SDA);
	uint32_t scl_cfg = nfc_pin_rd_cfg(NFC_PIN_SCL);
	annibale_busy(ANNIBALE_BUSY_NFC, true);
	if (!os_atomic_load(&nfc_cold_pins_saved, acquire)) {
		os_atomic_store(&nfc_cold_sda_cfg, sda_cfg, relaxed);
		os_atomic_store(&nfc_cold_scl_cfg, scl_cfg, relaxed);
		os_atomic_store(&nfc_cold_pins_saved, true, release);
	}
	os_atomic_store(&nfc_saved_sda_cfg, sda_cfg, relaxed);
	os_atomic_store(&nfc_saved_scl_cfg, scl_cfg, relaxed);
	os_atomic_store(&nfc_pins_borrowed, true, release);

	if (!nfc_od_set(NFC_PIN_SDA, true) || !nfc_od_set(NFC_PIN_SCL, true) ||
	    !nfc_pin_wr_io_safe(NFC_PIN_SDA, 0u) || !nfc_pin_wr_io_safe(NFC_PIN_SCL, 0u)) {
		nfc_i2c_restore_pins_raw();
		annibale_busy(ANNIBALE_BUSY_NFC, false);
		nfc_note_egpio_fault_locked();
		return EACCES;
	}
	/* Allow on-SoC 2.2 kOhm I2C pull-ups to settle lines high when transitioning from cold pull-down. */
	delay_for_interval(10u, NSEC_PER_USEC);
	if (!nfc_i2c_bus_recover()) {
		nfc_i2c_restore_pins_raw();
		annibale_busy(ANNIBALE_BUSY_NFC, false);
		return EIO;
	}
	return 0;
}

static void
nfc_i2c_release_pins_locked(void)
{
	uint32_t sda_saved = os_atomic_load(&nfc_saved_sda_cfg, relaxed);
	uint32_t scl_saved = os_atomic_load(&nfc_saved_scl_cfg, relaxed);
	/*
	 * If pins were already AP-owned pull-up I2C (e.g. GENI active state), restore exact saved CFG.
	 * If pins started in cold reset pull-down (0x801, EGPIO_ENABLE=0), keep them cleanly parked in
	 * open-drain idle-HIGH (EGPIO_ENABLE=1, I2C_PULL=1, PULL_UP=3) between NCI frames so SDA/SCL do
	 * not droop to 0 V while SN220U is powered; stop()/quiesce() restores the original cold CFG.
	 */
	if (nfc_cfg_is_active_pullup(sda_saved) && nfc_cfg_is_active_pullup(scl_saved)) {
		(void)nfc_pin_restore_cfg(NFC_PIN_SDA, sda_saved);
		(void)nfc_pin_restore_cfg(NFC_PIN_SCL, scl_saved);
	} else {
		(void)nfc_od_set(NFC_PIN_SDA, true);
		(void)nfc_od_set(NFC_PIN_SCL, true);
	}
	os_atomic_store(&nfc_pins_borrowed, false, release);
	annibale_busy(ANNIBALE_BUSY_NFC, false);
}

/* Raw I2C read transaction (START -> 0x51 -> count bytes -> STOP). Caller holds pins. */
static int
nfc_i2c_raw_recv(uint8_t *buf, size_t count)
{
	if (!nfc_i2c_start()) {
		(void)nfc_i2c_stop();
		return EIO;
	}
	int rc = nfc_i2c_write_byte(NFC_I2C_ADDR_READ);
	if (rc != 0) {
		(void)nfc_i2c_stop();
		return EIO;
	}
	for (size_t i = 0; i < count; i++) {
		if (!nfc_i2c_read_byte(i + 1u < count, &buf[i])) {
			(void)nfc_i2c_stop();
			return EIO;
		}
	}
	return nfc_i2c_stop() ? 0 : EIO;
}

/* Must be called with nfc_lock held. Validates NCI framing and sends one packet with NACK wake retry. */
static int
nfc_i2c_write_packet_locked(const uint8_t *pkt, size_t len)
{
	if (pkt == NULL || len < ANNIBALE_NFC_NCI_HDR_LEN || len > ANNIBALE_NFC_NCI_MAX_PACKET ||
	    len != ANNIBALE_NFC_NCI_HDR_LEN + (size_t)pkt[2]) {
		return EINVAL;
	}

	/* Pre-write IRQ wait (nxp-nci.ko i2c_write: up to 5 x 3 ms if IRQ high). */
	for (uint32_t w = 0; w < NFC_I2C_IRQ_WAIT_RETRIES && nfc_irq_high(); w++) {
		nfc_sleep_ms(NFC_I2C_RETRY_DELAY_MS);
	}

	for (uint32_t attempt = 0; attempt <= NFC_I2C_NACK_MAX_RETRIES; attempt++) {
		int err = nfc_i2c_acquire_pins_locked();
		if (err != 0) {
			return err;
		}
		if (!nfc_i2c_start()) {
			(void)nfc_i2c_stop();
			nfc_i2c_release_pins_locked();
			nfc_info.short_io++;
			nfc_info.state = ANNIBALE_NFC_STATE_DESYNCED;
			return EIO;
		}
		int addr_rc = nfc_i2c_write_byte(NFC_I2C_ADDR_WRITE);
		if (addr_rc == EAGAIN) {
			(void)nfc_i2c_stop();
			nfc_i2c_release_pins_locked();
			if (attempt < NFC_I2C_NACK_MAX_RETRIES) {
				nfc_info.i2c_nack_retries++;
				nfc_sleep_ms(NFC_I2C_RETRY_DELAY_MS);
				continue;
			}
			nfc_info.short_io++;
			nfc_info.state = ANNIBALE_NFC_STATE_DESYNCED;
			return EIO;
		}
		if (addr_rc != 0) {
			(void)nfc_i2c_stop();
			nfc_i2c_release_pins_locked();
			if (nfc_pin_conflict(NFC_PIN_SDA) || nfc_pin_conflict(NFC_PIN_SCL)) {
				nfc_note_egpio_fault_locked();
				return EACCES;
			}
			nfc_info.short_io++;
			nfc_info.state = ANNIBALE_NFC_STATE_DESYNCED;
			return EIO;
		}

		/* Address ACKed: send full NCI packet; never replay after partial payload failure. */
		int data_rc = 0;
		for (size_t i = 0; i < len; i++) {
			if (nfc_i2c_write_byte(pkt[i]) != 0) {
				data_rc = EIO;
				break;
			}
		}
		bool stopped = nfc_i2c_stop();
		nfc_i2c_release_pins_locked();
		if (data_rc != 0 || !stopped) {
			if (nfc_pin_conflict(NFC_PIN_SDA) || nfc_pin_conflict(NFC_PIN_SCL)) {
				nfc_note_egpio_fault_locked();
				return EACCES;
			}
			nfc_info.short_io++;
			nfc_info.state = ANNIBALE_NFC_STATE_DESYNCED;
			return EIO;
		}
		nfc_info.tx_packets++;
		nfc_info.irq_level = nfc_irq_high() ? 1u : 0u;
		return 0;
	}

	nfc_info.short_io++;
	nfc_info.state = ANNIBALE_NFC_STATE_DESYNCED;
	return EIO;
}

/*
 * Must be called with nfc_lock held (temporarily dropped only during bounded IRQ sleep).
 * Reads 3-byte NCI header then immediately reads hdr[2] payload bytes without waiting for a second IRQ.
 */
static int
nfc_i2c_read_packet_locked(uint8_t *buf, size_t cap, size_t *out_len,
    uint32_t timeout_ms, bool nonblock, bool interruptible)
{
	if (buf == NULL || out_len == NULL) {
		return EINVAL;
	}
	if (cap < ANNIBALE_NFC_NCI_MAX_PACKET) {
		return EMSGSIZE;
	}
	*out_len = 0;

	uint32_t start_gen = nfc_info.generation;
	if (!nfc_irq_high()) {
		if (nonblock || timeout_ms == 0) {
			return nonblock ? EAGAIN : ETIMEDOUT;
		}
		uint64_t now = mach_absolute_time(), span = 0;
		nanoseconds_to_absolutetime((uint64_t)timeout_ms * NSEC_PER_MSEC, &span);
		uint64_t deadline = now + span;

		while (!nfc_irq_high()) {
			if ((nfc_stopping && !nfc_in_stop_preserve) || nfc_info.owner != ANNIBALE_NFC_OWNER_AP) {
				return EACCES;
			}
			if (nfc_info.generation != start_gen) {
				return EIO;
			}
			now = mach_absolute_time();
			if (now >= deadline) {
				nfc_info.timeouts++;
				return ETIMEDOUT;
			}
			uint64_t rem_ns = 0;
			absolutetime_to_nanoseconds(deadline - now, &rem_ns);
			if (rem_ns > 2ULL * NSEC_PER_MSEC) {
				rem_ns = 2ULL * NSEC_PER_MSEC;
			}
			struct timespec ts;
			ts.tv_sec = 0;
			ts.tv_nsec = (long)(rem_ns > 0 ? rem_ns : 100000L);
			int pri = interruptible ? (PZERO | PCATCH) : PZERO;
			int merr = msleep(&nfc_rx_wait_chan, &nfc_lock, pri, "annibale-nfc-rx", &ts);
			if (interruptible && (merr == EINTR || merr == ERESTART)) {
				return EINTR;
			}
		}
	}

	if ((nfc_stopping && !nfc_in_stop_preserve) || nfc_info.owner != ANNIBALE_NFC_OWNER_AP) {
		return EACCES;
	}
	if (nfc_info.generation != start_gen) {
		return EIO;
	}

	int err = nfc_i2c_acquire_pins_locked();
	if (err != 0) {
		return err;
	}

	/* Stage 1: 3-byte NCI header. */
	err = nfc_i2c_raw_recv(buf, ANNIBALE_NFC_NCI_HDR_LEN);
	if (err != 0) {
		nfc_i2c_release_pins_locked();
		if (nfc_pin_conflict(NFC_PIN_SDA) || nfc_pin_conflict(NFC_PIN_SCL)) {
			nfc_note_egpio_fault_locked();
			return EACCES;
		}
		nfc_info.short_io++;
		nfc_info.state = ANNIBALE_NFC_STATE_DESYNCED;
		return EIO;
	}

	/* Stage 2: payload (0..255 bytes) immediately without waiting for another IRQ. */
	size_t plen = (size_t)buf[2];
	if (plen > 0) {
		err = nfc_i2c_raw_recv(buf + ANNIBALE_NFC_NCI_HDR_LEN, plen);
		if (err != 0) {
			nfc_i2c_release_pins_locked();
			if (nfc_pin_conflict(NFC_PIN_SDA) || nfc_pin_conflict(NFC_PIN_SCL)) {
				nfc_note_egpio_fault_locked();
				return EACCES;
			}
			nfc_info.short_io++;
			nfc_info.state = ANNIBALE_NFC_STATE_DESYNCED;
			return EIO;
		}
	}

	nfc_i2c_release_pins_locked();
	nfc_info.rx_packets++;
	nfc_info.irq_level = nfc_irq_high() ? 1u : 0u;
	*out_len = ANNIBALE_NFC_NCI_HDR_LEN + plen;
	return 0;
}

/* Drive GPIO34 (VEN) with APSS eGPIO handoff, delay, and readback verification. Caller holds nfc_lock. */
static int
nfc_ven_set_locked(bool high)
{
	if (nfc_map_mmio_once() != 0) {
		return ENOMEM;
	}
	if (nfc_pin_conflict(NFC_PIN_VEN)) {
		nfc_note_egpio_fault_locked();
		return EACCES;
	}
	/* Hand pad to APSS TLMM as input first if EGPIO_ENABLE==0 so GPIO_IO latch write always takes effect. */
	uint32_t ven_cfg = nfc_pin_rd_cfg(NFC_PIN_VEN);
	if ((ven_cfg & NFC_TLMM_CFG_EGPIO_PRESENT) != 0 && (ven_cfg & NFC_TLMM_CFG_EGPIO_ENABLE) == 0) {
		if (!nfc_pin_wr_cfg_ap(NFC_PIN_VEN, 0u, false)) {
			nfc_note_egpio_fault_locked();
			return EACCES;
		}
	}
	/* Set safe output level before enabling output driver; func 0, 2 mA, no pull, OE=1, EGPIO_ENABLE=1. */
	if (!nfc_pin_wr_io_safe(NFC_PIN_VEN, high ? NFC_TLMM_IO_OUT : 0u) ||
	    !nfc_pin_wr_cfg_ap(NFC_PIN_VEN, NFC_TLMM_CFG_OE, false)) {
		nfc_note_egpio_fault_locked();
		return EACCES;
	}
	nfc_sleep_ms(high ? NFC_VEN_HIGH_WAIT_MS : NFC_VEN_LOW_WAIT_MS);
	uint32_t level = nfc_pin_in(NFC_PIN_VEN) ? 1u : 0u;
	nfc_info.ven_level = level;
	if (level != (high ? 1u : 0u)) {
		printf("annibale-nfc: VEN readback mismatch (want=%u got=%u)\n", high ? 1u : 0u, level);
		nfc_info.state = ANNIBALE_NFC_STATE_FAULT;
		return EIO;
	}
	return 0;
}

#endif /* _ANNIBALE_NFC_I2C_INC_ */
