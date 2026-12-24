/*
 * The infrared LED of the REDMI K90 (annibale, SM8750 "sun"), for remote controls: /dev/annibale-ir.
 *
 * The LED hangs on the data line of a SPI bus (device tree ir-spi@0 under qupv3_se15_spi at 0x89c000:
 * QUP wrapper 2's serial engine 7, GPIO28 MISO, 29 MOSI, 30 CLK, 31 CS): lit while the line is high.
 * So a frame is one long SPI transfer whose bits are the light, 1.92 million a second in 32-bit
 * words as the phone's own ir-spi.ko sends them; annibale_ir_wave.h makes them. The engine's register
 * layout and the order of the writes follow Linux's qcom-geni-se.c and spi-geni-qcom.c, the clocks
 * gcc-sm8750.c. See docs/plan/2026-12-20-nonstandard-peripherals-design.md (3 and 4).
 *
 * Nothing is touched until somebody sends: each frame votes the engine's clock on, borrows the four
 * pins, and gives both back.
 *
 * The phone's firmware switches the engine's FIFO interface off (GENI_IF_DISABLE_RO reads 1, and the
 * page with the register behind it is not ours: reading 0x89e008 ends in a panic). Android drives it
 * through the GPI DMA controller. The engine's own DMA does as well for one buffer in one direction,
 * and needs nothing from the processor on the way: the sender sleeps until the frame is over. Its
 * stream goes past the apps SMMU's stage 1, so it is given physical addresses.
 *
 * The clock votes share a register with Bluetooth, the camera and PCIe (GCC 0x52010). Those only
 * ever set bits, and have set theirs by the time a program can run; this driver clears nothing but
 * the engine's own bit, so none of their votes can be lost to it.
 *
 *   ir=0   leaves the device out
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/annibale_input.h>
#include <sys/annibale_ir.h>
#include <sys/annibale_rest.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>

#include "annibale_apps_smmu_private.h"
#include "annibale_ir_wave.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void CleanPoC_DcacheRegion(vm_offset_t va, size_t length);
extern uint64_t kvtophys(vm_offset_t va);

/* ---- clocks (gcc-sm8750.c) ------------------------------------------------------------------------ */

#define GCC_PHYS                0x00100000UL
#define GCC_SIZE                0x53000UL
#define GCC_VOTE                0x52010
#define VOTE_WRAPPER            0xfu            /* wrapper 2: core, s_ahb, m_ahb, core_2x; left on, Bluetooth needs them too */
#define VOTE_ENGINE             (1u << 17)
#define GCC_QUP2_M_AHB_CBCR     0x23298
#define GCC_QUP2_S_AHB_CBCR     0x2329c
#define GCC_QUP2_CORE_CBCR      0x232a0
#define GCC_ENGINE_CBCR         0x1e8a8
#define CBCR_OFF                (1u << 31)
#define GCC_ENGINE_RCG          0x1e8b8         /* CMD; CFG +4, M +8, NOT(N-M) +0xc */
#define RCG_DFSR                0x14            /* bit 0: the engine picks one of eight presets */
#define RCG_PERF_CFG(l)         (0x1c + 4 * (l))
#define RCG_PERF_M(l)           (0x5c + 4 * (l))
#define RCG_PERF_N(l)           (0x9c + 4 * (l))
#define PRESETS                 8u

/* ---- pins ------------------------------------------------------------------------------------------ */

#define TLMM_PHYS               0x0f100000UL
#define PIN_FIRST               28u
#define PIN_COUNT               4u
#define PIN_CONFIG              0x3ffu          /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
#define PIN_SPI                 (1u << 2 | 2u << 6)     /* qup2_se7, 6 mA, no pull: the device tree's active state */
#define PIN_ASLEEP              0u              /* an input, 2 mA, no pull: its sleep state */

/* ---- the serial engine ------------------------------------------------------------------------------ */

#define SE_PHYS                 0x0089c000UL
#define SE_SIZE                 0x4000UL
#define SE_STREAM               0x423           /* the DMA of wrapper 2's engines, at the apps SMMU */
#define SE_FORCE_DEFAULT        0x020
#define SE_OUTPUT_CTRL          0x024
#define SE_CGC_CTRL             0x028
#define SE_STATUS               0x040           /* bit 0: a command is running, bit 12: a secondary one */
#define SE_ACTIVE               (1u << 0 | 1u << 12)
#define SE_M_CLK_CFG            0x048           /* bit 0 enable, [15:4] divider */
#define SE_IF_DISABLE_RO        0x064           /* bit 0: no FIFO interface */
#define SE_FW_REVISION_RO       0x068           /* [15:8] protocol */
#define PROTOCOL_SPI            1u
#define SE_CLK_SEL              0x07c
#define SE_SPI_CPHA             0x224
#define SE_SPI_LOOPBACK         0x22c
#define SE_SPI_CPOL             0x230
#define SE_SPI_DEMUX_INV        0x24c
#define SE_SPI_DEMUX_SEL        0x250
#define SE_BYTE_GRAN            0x254
#define SE_DMA_MODE             0x258
#define SE_SPI_TRANS_CFG        0x25c
#define SE_TX_PACK0             0x260
#define SE_TX_PACK1             0x264
#define SE_SPI_WORD_LEN         0x268
#define SE_SPI_TX_LEN           0x26c           /* words of a transfer */
#define SE_SPI_DELAYS           0x278
#define SE_M_CMD0               0x600
#define CMD_TX_ONLY             (1u << 27)
#define SE_M_CMD_CTRL           0x604
#define CTRL_ABORT              (1u << 1)
#define CTRL_CANCEL             (1u << 2)
#define SE_M_IRQ_STATUS         0x610
#define SE_M_IRQ_EN             0x614
#define SE_M_IRQ_CLEAR          0x618
#define IRQ_DONE                (1u << 0)
#define IRQ_CANCELED            (1u << 4)
#define IRQ_ABORTED             (1u << 5)
#define IRQ_ERRORS              (1u << 1 | 1u << 2 | 1u << 3)
#define SE_S_IRQ_CLEAR          0x648
#define SE_DMA_TX_PTR_L         0xc30
#define SE_DMA_TX_PTR_H         0xc34
#define SE_DMA_TX_ATTR          0xc38           /* bit 0: the buffer ends the transfer */
#define SE_DMA_TX_LEN           0xc3c           /* bytes; starts it */
#define SE_DMA_TX_IRQ_STAT      0xc40
#define DMA_DONE                (1u << 0)
#define DMA_BUS_ERROR           (1u << 2)
#define DMA_RESET_DONE          (1u << 3)
#define SE_DMA_TX_IRQ_CLR       0xc44
#define SE_DMA_TX_IRQ_EN_SET    0xc4c
#define SE_DMA_TX_FSM_RST       0xc58
#define SE_DMA_RX_IRQ_CLR       0xd44
#define SE_GSI_EVENT_EN         0xe18
#define SE_IRQ_EN               0xe1c
#define SE_DMA_IF_EN_RO         0xe20           /* bit 0: the DMA interface is there */
#define SE_DMA_GENERAL_CFG      0xe30

static LCK_GRP_DECLARE(ir_lock_group, "annibale-ir");
static LCK_MTX_DECLARE(ir_lock, &ir_lock_group);        /* one frame at a time, and the state below */
static struct annibale_ir_status ir_status;
static vm_offset_t gcc, tlmm, se;
static bool seen;                       /* ir_status has the pins and the votes as they were found */
static bool stuck;
static volatile bool pins_lent;

/* The frame being sent. Kept for good: the engine is given its physical address. */
#define WAVE_WORDS              (ANNIBALE_IR_TOTAL_MAX * 48 / 25 / 32 + 1)
static uint32_t *wave_memory;
static bool routed;                     /* the engine's stream reaches memory */

static uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

/* True once `mask` of the register reads as `value`; looks for 10 ms. */
static bool
settles(vm_offset_t address, uint32_t mask, uint32_t value)
{
	for (int i = 0; i < 1000; i++) {
		if ((rd(address) & mask) == value) {
			return true;
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	return false;
}

static void
pins(uint32_t config)
{
	for (uint32_t i = 0; i < PIN_COUNT; i++) {
		vm_offset_t pin = tlmm + 0x1000UL * i;

		wr(pin, (rd(pin) & ~PIN_CONFIG) | config);
	}
	pins_lent = config != PIN_ASLEEP;
}

static uint32_t
source_hz(uint32_t config, uint32_t m, uint32_t not_n_minus_m)
{
	static const uint32_t parent[8] = { 19200000, 600000000, 0, 0, 0, 0, 300000000, 0 };    /* XO, GPLL0, its half */
	uint64_t hz = parent[config >> 8 & 7];

	if (config & 0x1f) {
		hz = hz * 2 / ((config & 0x1f) + 1);
	}
	if (config >> 12 & 3) {
		uint32_t n = (~not_n_minus_m & 0xffff) + (m & 0xffff);

		hz = n ? hz * (m & 0xffff) / n : 0;
	}
	return (uint32_t)hz;
}

/* The slowest source that divides into the sample rate exactly. The presets are the boot firmware's; none is changed. */
static bool
choose_rate(uint32_t *preset)
{
	vm_offset_t rcg = gcc + GCC_ENGINE_RCG;
	bool presets = (rd(rcg + RCG_DFSR) & 1) != 0;

	ir_status.engine_hz = 0;
	for (uint32_t i = 0; i < (presets ? PRESETS : 1); i++) {
		uint32_t hz = presets ? source_hz(rd(rcg + RCG_PERF_CFG(i)), rd(rcg + RCG_PERF_M(i)), rd(rcg + RCG_PERF_N(i))) :
		    source_hz(rd(rcg + 4), rd(rcg + 8), rd(rcg + 0xc));

		ir_status.source_hz[i] = hz;
		if (hz != 0 && hz % IR_SAMPLE_HZ == 0 && (ir_status.engine_hz == 0 || hz < ir_status.engine_hz)) {
			ir_status.engine_hz = hz;
			*preset = i;
		}
	}
	ir_status.divider = ir_status.engine_hz / IR_SAMPLE_HZ;
	return ir_status.engine_hz != 0;
}

static uint32_t
engine_on(void)
{
	uint32_t preset = 0, wanted = VOTE_WRAPPER | VOTE_ENGINE;

	if (gcc == 0) {
		gcc = ml_io_map(GCC_PHYS, GCC_SIZE);
		tlmm = ml_io_map(TLMM_PHYS + 0x1000UL * PIN_FIRST, 0x1000UL * PIN_COUNT);
		se = ml_io_map(SE_PHYS, SE_SIZE);
	}
	if (gcc == 0 || tlmm == 0 || se == 0) {
		return ANNIBALE_IR_STEP_MAP;
	}
	if (!seen) {
		for (uint32_t i = 0; i < PIN_COUNT; i++) {
			ir_status.pins[i] = rd(tlmm + 0x1000UL * i);
		}
		ir_status.clock_vote = rd(gcc + GCC_VOTE);
		seen = true;
	}
	wr(gcc + GCC_VOTE, rd(gcc + GCC_VOTE) | wanted);
	/* the engine's registers sit behind these: reading them with a bus clock off would fault */
	if (!settles(gcc + GCC_QUP2_CORE_CBCR, CBCR_OFF, 0) || !settles(gcc + GCC_QUP2_S_AHB_CBCR, CBCR_OFF, 0) ||
	    !settles(gcc + GCC_QUP2_M_AHB_CBCR, CBCR_OFF, 0)) {
		return ANNIBALE_IR_STEP_BUS_CLOCK;
	}
	ir_status.firmware = rd(se + SE_FW_REVISION_RO);
	ir_status.fifo_off = rd(se + SE_IF_DISABLE_RO) & 1;
	ir_status.dma_on = rd(se + SE_DMA_IF_EN_RO) & 1;
	if ((ir_status.firmware >> 8 & 0xff) != PROTOCOL_SPI) {
		return ANNIBALE_IR_STEP_PROTOCOL;
	}
	if (ir_status.dma_on == 0) {
		return ANNIBALE_IR_STEP_DMA;
	}
	if ((rd(se + SE_STATUS) & SE_ACTIVE) != 0) {
		return ANNIBALE_IR_STEP_BUSY;
	}
	if (!choose_rate(&preset)) {
		return ANNIBALE_IR_STEP_RATE;
	}
	if (!settles(gcc + GCC_ENGINE_CBCR, CBCR_OFF, 0)) {
		return ANNIBALE_IR_STEP_ENGINE_CLOCK;
	}
	wr(se + SE_CLK_SEL, preset);
	wr(se + SE_M_CLK_CFG, ir_status.divider << 4 | 1);
	return ANNIBALE_IR_STEP_OK;
}

static void
engine_off(void)
{
	if (gcc != 0) {
		wr(gcc + GCC_VOTE, rd(gcc + GCC_VOTE) & ~VOTE_ENGINE);
	}
}

/* DMA, SPI mode 0, chip select 0, 32-bit words sent from bit 31. The status bits follow the enables; no interrupt is taken. */
static void
engine_setup(void)
{
	wr(se + SE_GSI_EVENT_EN, 0);
	wr(se + SE_M_IRQ_CLEAR, 0xffffffff);
	wr(se + SE_S_IRQ_CLEAR, 0xffffffff);
	wr(se + SE_DMA_TX_IRQ_CLR, 0xffffffff);
	wr(se + SE_DMA_RX_IRQ_CLR, 0xffffffff);
	wr(se + SE_CGC_CTRL, rd(se + SE_CGC_CTRL) | 0x7f);
	wr(se + SE_DMA_GENERAL_CFG, rd(se + SE_DMA_GENERAL_CFG) | 0xf);
	wr(se + SE_OUTPUT_CTRL, 0x7f);
	wr(se + SE_FORCE_DEFAULT, 1);
	wr(se + SE_DMA_MODE, rd(se + SE_DMA_MODE) | 1);
	wr(se + SE_IRQ_EN, rd(se + SE_IRQ_EN) | 0xf);
	wr(se + SE_M_IRQ_EN, IRQ_DONE | IRQ_CANCELED | IRQ_ABORTED | IRQ_ERRORS);
	wr(se + SE_DMA_TX_IRQ_EN_SET, 0xf);
	wr(se + SE_SPI_LOOPBACK, 0);
	wr(se + SE_SPI_DEMUX_SEL, 0);
	wr(se + SE_SPI_DEMUX_INV, 0);
	wr(se + SE_SPI_CPHA, 0);
	wr(se + SE_SPI_CPOL, 0);
	wr(se + SE_SPI_TRANS_CFG, rd(se + SE_SPI_TRANS_CFG) & ~2u);
	wr(se + SE_SPI_DELAYS, 0);
	/* four bytes a word, taken from bits 31, 23, 15 and 7 downwards (geni_se_config_packing) */
	wr(se + SE_TX_PACK0, 0x000bfbfe);
	wr(se + SE_TX_PACK1, 0x0003fdfe);
	wr(se + SE_BYTE_GRAN, 2);
	wr(se + SE_SPI_WORD_LEN, 32 - 4);
}

/* A command that did not end is made to; false if the engine will not have it. */
static bool
engine_stop(void)
{
	if ((rd(se + SE_STATUS) & SE_ACTIVE) == 0) {
		return true;
	}
	wr(se + SE_M_CMD_CTRL, CTRL_CANCEL);
	if (!settles(se + SE_M_IRQ_STATUS, IRQ_CANCELED, IRQ_CANCELED)) {
		wr(se + SE_M_CMD_CTRL, CTRL_ABORT);
		(void)settles(se + SE_M_IRQ_STATUS, IRQ_ABORTED, IRQ_ABORTED);
	}
	wr(se + SE_DMA_TX_FSM_RST, 1);
	(void)settles(se + SE_DMA_TX_IRQ_STAT, DMA_RESET_DONE, DMA_RESET_DONE);
	return (rd(se + SE_STATUS) & SE_ACTIVE) == 0;
}

/* The first `count` words of wave_memory. */
static uint32_t
transfer(uint32_t count)
{
	uint64_t phys = kvtophys((vm_offset_t)wave_memory), began, took;
	uint32_t result = ANNIBALE_IR_STEP_OK;

	if (!routed && !(routed = annibale_apps_smmu_bypass(SE_STREAM))) {
		return ANNIBALE_IR_STEP_MEMORY;
	}
	CleanPoC_DcacheRegion((vm_offset_t)wave_memory, count * sizeof(*wave_memory));
	engine_setup();
	pins(PIN_SPI);
	began = mach_absolute_time();
	wr(se + SE_SPI_TX_LEN, count);
	wr(se + SE_M_CMD0, CMD_TX_ONLY);
	wr(se + SE_DMA_TX_PTR_L, (uint32_t)phys);
	wr(se + SE_DMA_TX_PTR_H, (uint32_t)(phys >> 32));
	wr(se + SE_DMA_TX_ATTR, 1);
	wr(se + SE_DMA_TX_LEN, count * (uint32_t)sizeof(*wave_memory));

	/* a word takes 16.7 us */
	delay_for_interval(count / 60 + 1, NSEC_PER_MSEC);
	for (int i = 0; i < 50 && (rd(se + SE_STATUS) & SE_ACTIVE) != 0; i++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &took);
	/* the light first, whatever happened */
	pins(PIN_ASLEEP);

	ir_status.elapsed_us = (uint32_t)(took / NSEC_PER_USEC);
	ir_status.dma_status = rd(se + SE_DMA_TX_IRQ_STAT);
	ir_status.irq_status = rd(se + SE_M_IRQ_STATUS);
	if ((rd(se + SE_STATUS) & SE_ACTIVE) != 0) {
		result = ANNIBALE_IR_STEP_TIMEOUT;
	} else if ((ir_status.dma_status & (DMA_DONE | DMA_BUS_ERROR)) != DMA_DONE || (ir_status.irq_status & IRQ_ERRORS) != 0) {
		result = ANNIBALE_IR_STEP_TRANSFER;
	}
	if (!engine_stop()) {
		stuck = true;
		result = ANNIBALE_IR_STEP_STUCK;
	}
	return result;
}

static int
send_locked(const struct annibale_ir_frame *frame)
{
	struct ir_wave wave;
	int error = ir_wave_plan(frame, &wave);

	if (error != 0) {
		return error;
	}
	if (stuck) {
		return EIO;
	}
	ir_wave_render(frame, &wave, wave_memory);
	ir_status.period = wave.period;
	ir_status.high = wave.high;
	ir_status.samples = wave.samples;
	ir_status.words = wave.words;

	/* the sender sleeps for as long as the frame takes, and the chip must not: its sleep takes the engine's bus away */
	annibale_busy(ANNIBALE_BUSY_INFRARED, true);
	ir_status.step = engine_on();
	if (ir_status.step == ANNIBALE_IR_STEP_OK) {
		ir_status.step = transfer(wave.words);
	}
	if (!stuck) {
		engine_off();           /* (an engine that is still running keeps its clock, and the chip awake) */
		annibale_busy(ANNIBALE_BUSY_INFRARED, false);
	}
	ir_status.frames++;
	if (ir_status.step != ANNIBALE_IR_STEP_OK) {
		ir_status.errors++;
		printf("annibale-ir: a frame failed: step %u, DMA %#x, engine %#x\n", ir_status.step, ir_status.dma_status,
		    ir_status.irq_status);
		return ir_status.step == ANNIBALE_IR_STEP_TIMEOUT ? ETIMEDOUT : EIO;
	}
	return 0;
}

static int
ir_ioctl(__unused dev_t dev, u_long command, caddr_t data, __unused int flags, __unused struct proc *p)
{
	int error = 0;

	lck_mtx_lock(&ir_lock);
	switch (command) {
	case ANNIBALE_IR_SEND:
		error = send_locked((const struct annibale_ir_frame *)(const void *)data);
		break;
	case ANNIBALE_IR_PROBE:
		if (!stuck) {
			ir_status.step = engine_on();
			engine_off();
		}
		OS_FALLTHROUGH;
	case ANNIBALE_IR_STATUS:
		memcpy(data, &ir_status, sizeof(ir_status));
		break;
	default:
		error = ENOTTY;
	}
	lck_mtx_unlock(&ir_lock);
	return error;
}

static int
ir_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw ir_cdevsw = {
	.d_open = ir_open, .d_close = ir_open, .d_read = eno_rdwrt, .d_write = eno_rdwrt,
	.d_ioctl = ir_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
annibale_ir_init(void)
{
	vm_offset_t memory = 0;
	int wanted = 1, major;

	(void)PE_parse_boot_argn("ir", &wanted, sizeof(wanted));
	if (!annibale_platform_is_annibale() || wanted == 0) {
		return;
	}
	/* in one piece, which is easy to have only now */
	if (kmem_alloc_contig(kernel_map, &memory, round_page(WAVE_WORDS * sizeof(*wave_memory)), PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("annibale-ir: no memory for a frame\n");
		return;
	}
	wave_memory = (uint32_t *)memory;
	major = cdevsw_add(-1, &ir_cdevsw);
	/* any app may send, as any app may work the motor: what a frame can do is bounded above */
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "annibale-ir") == NULL) {
		printf("annibale-ir: %s cannot be made\n", ANNIBALE_IR_DEVICE);
	}
}

/*
 * At the run's end and on a panic's way out: a frame on its way would go on without the kernel.
 */
void
annibale_ir_quiesce(void)
{
	if (pins_lent) {
		pins(PIN_ASLEEP);
		(void)engine_stop();
	}
}
