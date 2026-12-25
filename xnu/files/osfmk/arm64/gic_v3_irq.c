/*
 * Minimal GICv3 support for generic (non-Apple) ARMv8 boards.
 *
 * Open-source XNU has no interrupt controller driver: on Apple hardware that
 * is a kext (AppleInterruptController), and the timer arrives as FIQ. Here
 * everything is a Group 1 IRQ, which is what an EL1 guest gets from a stock
 * hypervisor or from QEMU's virt machine:
 *
 *   - the CPU interface is driven through the ICC_*_EL1 system registers
 *   - the EL1 virtual timer PPI is routed to the kernel's rtclock
 *   - with more than one processor (psci_smp.c), two software-generated
 *     interrupts carry the kernel's signals between them: cpu_signal() and
 *     the order to stop when the system goes back to the boot loader
 *   - a shared peripheral interrupt (SPI, numbers 32 to 1019) is a driver's once it
 *     is attached (gic_v3_spi_attach()): configured, routed to the processor that
 *     attaches it, enabled, and its handler called in interrupt context for each
 *     one that arrives, before it is ended
 *   - an LPI (numbers from 8192) is a driver's once an event of its device is mapped to it
 *     through the K90's virtual ITS (gic_v3_its.inc), and its handler called like an SPI's
 *   - unowned SGIs, PPIs and SPIs are masked and counted; unowned LPIs
 *     are counted and completed without touching SPI registers
 *   - an owned SPI whose handler does not quiet it is masked and logged (gic_spi_storm()), and a
 *     processor that never gets to the end of its interrupts panics (GIC_STORM_PASS)
 *
 * Every processor has its own CPU interface, redistributor frame and timer,
 * and sets them up for itself (gic_v3_irq_cpu_init(), from PE_init_cpu()).
 *
 * Registers come from the device tree node /arm-io/gic:
 *   reg = <distributor offset, size, redistributor offset, size>
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/locks.h>
#include <kern/simple_lock.h>
#include <os/atomic_private.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/machine_cpu.h>
#include <arm/machine_routines.h>
#include <arm/rtclock.h>
#include <arm64/psci_smp.h>
#include <arm64/proc_reg.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/board_config.h>
#include <kern/processor.h>
#include <kern/task.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <string.h>

#if defined(GENERIC_GIC_V3_IRQ)

#define GICD_CTLR               0x0000
#define GICD_CTLR_ENABLE_G1NS   (1u << 1)
#define GICD_CTLR_ARE_NS        (1u << 4)
#define GICD_CTLR_RWP           (1u << 31)
#define GICD_TYPER              0x0004
#define GICD_TYPER_LPIS         (1u << 17)
#define GICD_IIDR               0x0008
#define GICD_IGROUPR(n)         (0x0080 + 4 * (n))
#define GICD_ISENABLER(n)       (0x0100 + 4 * (n))
#define GICD_ICENABLER(n)       (0x0180 + 4 * (n))
#define GICD_ISPENDR(n)         (0x0200 + 4 * (n))
#define GICD_ICPENDR(n)         (0x0280 + 4 * (n))
#define GICD_ISACTIVER(n)       (0x0300 + 4 * (n))
#define GICD_ICACTIVER(n)       (0x0380 + 4 * (n))
#define GICD_IPRIORITYR(n)      (0x0400 + (n))
#define GICD_ICFGR(n)           (0x0c00 + 4 * (n))
#define GICD_IGRPMODR(n)        (0x0d00 + 4 * (n))
#define GICD_IROUTER(n)         (0x6000 + 8 * (n))

#define GICR_FRAME_SIZE         0x20000     /* RD_base + SGI_base per CPU */
#define GICR_CTLR               0x0000
#define GICR_CTLR_ENABLE_LPIS   (1u << 0)
#define GICR_TYPER              0x0008
#define GICR_TYPER_PLPIS        (1u << 0)
#define GICR_TYPER_LAST         (1u << 4)
#define GICR_WAKER              0x0014
#define GICR_WAKER_PROCSLEEP    (1u << 1)
#define GICR_WAKER_CHILDASLEEP  (1u << 2)
#define GICR_SGI_BASE           0x10000
#define GICR_IGROUPR0           (GICR_SGI_BASE + 0x0080)
#define GICR_ISENABLER0         (GICR_SGI_BASE + 0x0100)
#define GICR_ICENABLER0         (GICR_SGI_BASE + 0x0180)
#define GICR_ICPENDR0           (GICR_SGI_BASE + 0x0280)
#define GICR_ICACTIVER0         (GICR_SGI_BASE + 0x0380)
#define GICR_IPRIORITYR(n)      (GICR_SGI_BASE + 0x0400 + (n))
#define GICR_IGRPMODR0          (GICR_SGI_BASE + 0x0d00)

#define ANNIBALE_GICD_PHYS      0x16000000u
#define ANNIBALE_GITS_PHYS      0x16040000u
#define GUNYAH_GICD_IIDR        0x47000070u
#define GITS_CTLR               0x0000
#define GITS_CTLR_ENABLE        (1u << 0)
#define GITS_CTLR_QUIESCENT     (1u << 31)
#define GITS_IIDR               0x0004
#define GITS_TYPER              0x0008
#define GITS_CBASER             0x0080
#define GITS_CWRITER            0x0088
#define GITS_CREADR             0x0090
#define GITS_BASER(n)           (0x0100 + 8 * (n))
#define GITS_BASER_COUNT        8
#define GITS_BASER_VALID        (1ULL << 63)
#define GITS_PIDR2              0xffe8
#define GITS_TYPER_PTA          (1ULL << 19)
#define GITS_CREADR_STALLED     (1ULL << 0)
#define GITS_CMD_SYNC           0x05
#define GITS_CMD_BYTES          32
#define GITS_QUEUE_ADDR_MASK    0x000fffffffff0000ULL
#define GITS_CBASER_QUEUE_MASK  (GITS_BASER_VALID | GITS_QUEUE_ADDR_MASK | 0xffu)

#define GIC_SGI_SIGNAL          0           /* cpu_signal(): another processor wants this one's attention */
#define GIC_SGI_STOP            1           /* psci_smp_stop_here(): the system is going back to the boot loader */
#define GIC_INTID_VTIMER        27          /* EL1 virtual timer PPI */
#define GIC_INTID_SPI_MIN       32
#define GIC_INTID_SPURIOUS_MIN  1020
#define GIC_INTID_LPI_MIN       8192
#define GIC_SPI_MOST            48          /* attached at a time */
#define GIC_PRIORITY_DEFAULT    0xa0

/*
 * What no working device does. A level-triggered line that its handler leaves high interrupts again
 * at once, and all SPIs go to one processor (gic_spi_default_route()).
 *
 * GIC_STORM_SPI of one SPI in GIC_STORM_WINDOW_MS, 100,000 a second, and it is masked. The whole
 * phone takes some 3,000 to 7,000 interrupts a second. The drivers here mask their line in the handler
 * or follow a report or message rate, except UFS: a completion each, at most 32 requests out. The
 * limit is far from that because masking a working line costs more than it explains: asynchronous UFS
 * requests then complete on a watchdog's look every 500 ms, GLINK and touch fall to their slow polls,
 * cellular data stops. It is also above the GPU driver's own (HFI_IRQ_FLOOD, 20,000 in 100 ms), which
 * tells its waiters to poll. The window spans calls of the handler: under a hypervisor the next
 * interrupt may arrive only after this one's return.
 *
 * GIC_STORM_PASS interrupts of any kind in one call: a storm that cannot be masked (a timer, a
 * signal, an LPI, a mask without effect) or one too slow for the limit above. The processor
 * would stay here for good.
 */
#define GIC_STORM_WINDOW_MS     400
#define GIC_STORM_SPI           40000
#define GIC_STORM_PASS          400000
#define GIC_STORM_LOGGED        8

static vm_offset_t gicd_base, gicr_base;
static vm_offset_t gicd_phys;
static vm_size_t   gicr_size;
static uint64_t    gicr_stride = GICR_FRAME_SIZE;
static vm_offset_t gicr_cpu_base[MAX_CPUS]; /* each processor's redistributor frame */

/*
 * Acknowledged, not yet EOI'd; 0: none. The signal between processors is interrupt 0 and reads
 * as 0 from ICC_IAR1_EL1, hence the mark: without it a core switched off in the middle of that
 * signal (which is where every core but one is during a panic) kept it active, and with the
 * active priority still set in its CPU interface the next kernel on that core saw no interrupt
 * at all.
 */
#define GIC_IAR_TAKEN           (1ULL << 63)
static uint64_t gic_active_iar[MAX_CPUS];
static uint64_t gic_unhandled_lpis[MAX_CPUS];
uint64_t        gic_unhandled_count;
uint32_t        gic_last_unhandled;
static uint32_t gic_storms;                 /* SPIs masked by gic_spi_storm(), all told */
static uint32_t gic_pass_most[MAX_CPUS];    /* the most interrupts one call of the handler took */

/*
 * The attached SPIs. A slot is filled before its interrupt is enabled and emptied after it has
 * been disabled and no handler of it runs any more (busy), so the handler path reads the table
 * without a lock.
 */
struct gic_spi {
	uint32_t intid;                     /* 0: a free slot */
	void   (*handler)(void *context, uint32_t intid);
	void    *context;
	uint32_t busy;                      /* handlers of it running now */
	uint64_t count;
	uint64_t requested_route;
	int last_cpu;                       /* -1 until the CPU interface acknowledges this SPI */
	uint64_t window;                    /* CNTVCT_EL0 when the current GIC_STORM_WINDOW_MS began */
	uint32_t in_window;
	uint32_t window_most;
	uint32_t storms;
};
static struct gic_spi gic_spi[GIC_SPI_MOST];
static decl_simple_lock_data(, gic_spi_lock);

void gic_v3_irq_cpu_init(void);
void gic_v3_irq_quiesce(void);
kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
void gic_v3_spi_mask(uint32_t intid);
void gic_v3_spi_unmask(uint32_t intid);
void gic_v3_spi_detach(uint32_t intid);
uint64_t gic_v3_spi_count(uint32_t intid);
bool gic_v3_spi_state(uint32_t intid, unsigned *enabled, unsigned *pending);
int gic_v3_spi_route_report(uint32_t intid, const char *label, char *text, unsigned size);
int gic_v3_lpi_report(char *text, size_t size);
int gic_v3_spi_report(char *text, size_t size);
void gic_v3_irq_cpu_shutdown(void);
void gic_v3_irq_signal(uint32_t phys_id);
void gic_v3_irq_signal_stop(uint32_t phys_id);
extern void loader_log_line(const char *line);     /* loader_return.c: any context */

static inline uint32_t
gic_read32(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void
gic_write32(vm_offset_t addr, uint32_t value)
{
	*(volatile uint32_t *)addr = value;
}

static inline uint64_t
gic_read64(vm_offset_t addr)
{
	return *(volatile uint64_t *)addr;
}

static inline void
gic_write64(vm_offset_t addr, uint64_t value)
{
	*(volatile uint64_t *)addr = value;
}

static void
gic_mask(uint32_t intid)
{
	if (intid < 32) {
		gic_write32(gicr_cpu_base[cpu_number()] + GICR_ICENABLER0, 1u << intid);
	} else {
		gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
	}
}

/*
 * A software-generated interrupt for the processor with that MPIDR (its two
 * low affinity fields, as in the device tree's "reg").
 * ICC_SGI1R_EL1: Aff1 in [23:16], the interrupt in [27:24], and in [15:0] a
 * bit for every Aff0 addressed. Aff2 occupies [39:32]; this ABI supplies the low three affinity fields.
 */
static void
gic_send_sgi(uint32_t phys_id, uint32_t sgi)
{
	uint64_t aff0 = phys_id & 0xff, aff1 = (phys_id >> 8) & 0xff;

	__builtin_arm_wsr64("ICC_SGI1R_EL1", ((uint64_t)(phys_id >> 16) << 32) | ((uint64_t)sgi << 24) | (aff1 << 16) | (1ULL << (aff0 & 15)));
	__builtin_arm_isb(ISB_SY);
}

/* The platform's half of cpu_signal(): interrupt that processor (GenericARMCPU::signalCPU()). */
void
gic_v3_irq_signal(uint32_t phys_id)
{
	gic_send_sgi(phys_id, GIC_SGI_SIGNAL);
}

void
gic_v3_irq_signal_stop(uint32_t phys_id)
{
	gic_send_sgi(phys_id, GIC_SGI_STOP);
}

/*
 * After its handler, in interrupt context: one more of this SPI. Over the limit it is masked until its
 * driver unmasks or attaches it again. The line goes straight into the loader's log, without
 * printf()'s locks; kern.annibale.gic_spi keeps the count.
 */
static void
gic_spi_storm(struct gic_spi *spi, uint32_t intid, int cpu)
{
	uint64_t now = __builtin_arm_rsr64("CNTVCT_EL0");
	char line[128];

	if (now - spi->window >= __builtin_arm_rsr64("CNTFRQ_EL0") * GIC_STORM_WINDOW_MS / 1000) {
		spi->window = now;
		spi->in_window = 0;
	}
	if (++spi->in_window > spi->window_most) {
		spi->window_most = spi->in_window;
	}
	if (spi->in_window < GIC_STORM_SPI) {
		return;
	}
	gic_v3_spi_mask(intid);
	spi->in_window = 0;
	spi->storms++;
	if (os_atomic_inc(&gic_storms, relaxed) <= GIC_STORM_LOGGED) {
		snprintf(line, sizeof(line), "gic: interrupt storm: INTID %u came %u times within %u ms on cpu %d: masked\n",
		    intid, GIC_STORM_SPI, GIC_STORM_WINDOW_MS, cpu);
		loader_log_line(line);
	}
}

/* An SPI that a driver has attached: its handler called. false: nobody has it. */
static bool
gic_spi_handle(uint32_t intid, int cpu)
{
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		struct gic_spi *spi = &gic_spi[i];

		if (os_atomic_load(&spi->intid, acquire) == intid) {
			os_atomic_inc(&spi->busy, acquire);
			if (os_atomic_load(&spi->intid, relaxed) == intid) {
				os_atomic_store(&spi->last_cpu, cpu, relaxed);
				spi->count++;
				spi->handler(spi->context, intid);
				gic_spi_storm(spi, intid, cpu);
			}
			os_atomic_dec(&spi->busy, release);
			return true;
		}
	}
	return false;
}

static void
gic_distributor_settle(void)
{
	while (gic_read32(gicd_base + GICD_CTLR) & GICD_CTLR_RWP) {
		/* wait for the change to take effect */
	}
}

void
gic_v3_spi_mask(uint32_t intid)
{
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
		gic_distributor_settle();
	}
}

void
gic_v3_spi_unmask(uint32_t intid)
{
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ISENABLER(intid / 32), 1u << (intid % 32));
	}
}

/* What an edge left behind while it was masked. */
void gic_v3_spi_forget(uint32_t intid);

void
gic_v3_spi_forget(uint32_t intid)
{
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ICPENDR(intid / 32), 1u << (intid % 32));
	}
}

/*
 * Pick an online cluster-0 (medium) core for SPI routing when one is present: cluster 1
 * (the fast cores on SM8750) is parked by cpufreq_park so it can stay in CL5, and pinning
 * an active SPI such as ADSP IPCC to a parked fast core wakes cluster 1 out of CL5 on
 * every interrupt. Falls back to the calling processor when no cluster-0 core is online.
 */
static uint64_t
gic_spi_default_route(void)
{
	int last = ml_get_max_cpu_number();

	for (int i = 0; i <= last && i < MAX_CPUS; i++) {
		cpu_data_t *c = cpu_datap(i);

		if (c != NULL && gicr_cpu_base[i] != 0 && ((c->cpu_phys_id >> 16) & 0xffu) == 0u) {
			return (uint64_t)c->cpu_phys_id & 0x00ffffffull;
		}
	}
	return __builtin_arm_rsr64("MPIDR_EL1") & 0xff00ffffffull;
}

/*
 * A driver takes an SPI: edge- or level-triggered, Group 1, the default priority, routed to an
 * online cluster-0 processor (or the calling processor if none), and enabled. The handler runs
 * in interrupt context, with interrupts off, before the interrupt is ended; for a level-triggered
 * one it has to quiet the source or mask the interrupt (gic_v3_spi_mask()). Thread context.
 */
kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context)
{
	uint64_t route = gic_spi_default_route();
	struct gic_spi *slot = NULL;
	uint32_t config;

	if (gicd_base == 0 || intid < GIC_INTID_SPI_MIN || intid >= GIC_INTID_SPURIOUS_MIN || handler == NULL) {
		return KERN_INVALID_ARGUMENT;
	}
	simple_lock(&gic_spi_lock, LCK_GRP_NULL);
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			simple_unlock(&gic_spi_lock);
			return KERN_NAME_EXISTS;
		}
		if (slot == NULL && gic_spi[i].intid == 0 && gic_spi[i].busy == 0) {
			slot = &gic_spi[i];
		}
	}
	if (slot == NULL) {
		simple_unlock(&gic_spi_lock);
		return KERN_RESOURCE_SHORTAGE;
	}
	slot->handler = handler;
	slot->context = context;
	slot->count = 0;
	slot->window = 0;
	slot->in_window = slot->window_most = slot->storms = 0;
	os_atomic_store(&slot->requested_route, route, relaxed);
	os_atomic_store(&slot->last_cpu, -1, relaxed);
	os_atomic_store(&slot->intid, intid, release);
	simple_unlock(&gic_spi_lock);

	gic_v3_spi_mask(intid);
	gic_write32(gicd_base + GICD_ICPENDR(intid / 32), 1u << (intid % 32));
	gic_write32(gicd_base + GICD_ICACTIVER(intid / 32), 1u << (intid % 32));
	gic_write32(gicd_base + GICD_IGROUPR(intid / 32), gic_read32(gicd_base + GICD_IGROUPR(intid / 32)) | 1u << (intid % 32));
	gic_write32(gicd_base + GICD_IGRPMODR(intid / 32), gic_read32(gicd_base + GICD_IGRPMODR(intid / 32)) & ~(1u << (intid % 32)));
	*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(intid)) = GIC_PRIORITY_DEFAULT;
	config = gic_read32(gicd_base + GICD_ICFGR(intid / 16)) & ~(3u << (intid % 16 * 2));
	gic_write32(gicd_base + GICD_ICFGR(intid / 16), config | (edge ? 2u : 0u) << (intid % 16 * 2));
	/* GICD_IROUTER: Aff3 in [39:32], Aff2.Aff1.Aff0 in [23:0]; bit 31 (any processor) clear */
	*(volatile uint64_t *)(gicd_base + GICD_IROUTER(intid)) = route;
	gic_distributor_settle();
	gic_v3_spi_unmask(intid);
	return KERN_SUCCESS;
}

/* ... and gives it back: disabled, nothing pending, and no handler of it running when this returns. */
void
gic_v3_spi_detach(uint32_t intid)
{
	gic_v3_spi_mask(intid);
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		gic_write32(gicd_base + GICD_ICPENDR(intid / 32), 1u << (intid % 32));
	}
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			os_atomic_store(&gic_spi[i].intid, 0, release);
			while (os_atomic_load(&gic_spi[i].busy, acquire) != 0) {
				/* a handler of it on another processor is finishing */
			}
		}
	}
}

/* How many have arrived since it was attached. */
uint64_t
gic_v3_spi_count(uint32_t intid)
{
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			return gic_spi[i].count;
		}
	}
	return 0;
}

bool
gic_v3_spi_state(uint32_t intid, unsigned *enabled, unsigned *pending)
{
	if (gicd_base == 0 || intid < GIC_INTID_SPI_MIN || intid >= GIC_INTID_SPURIOUS_MIN) {
		return false;
	}
	uint32_t bit = 1u << (intid % 32);
	*enabled = (gic_read32(gicd_base + GICD_ISENABLER(intid / 32)) & bit) != 0;
	*pending = (gic_read32(gicd_base + GICD_ISPENDR(intid / 32)) & bit) != 0;
	return true;
}

static bool
gic_v3_annibale_has_its(void)
{
	return gicd_base != 0 && gicd_phys == ANNIBALE_GICD_PHYS &&
	       gic_read32(gicd_base + GICD_IIDR) == GUNYAH_GICD_IIDR &&
	       (gic_read32(gicd_base + GICD_TYPER) & GICD_TYPER_LPIS) != 0;
}

static int
gic_v3_its_probe(char *text, size_t size)
{
	vm_size_t map_size = round_page(GITS_PIDR2 + sizeof(uint32_t));
	if (!gic_v3_annibale_has_its()) {
		return -1;
	}
	vm_offset_t its = io_map(ANNIBALE_GITS_PHYS, map_size, VM_WIMG_IO, VM_PROT_READ, true);
	if (its == 0) {
		return -1;
	}
	uint32_t pidr2 = gic_read32(its + GITS_PIDR2);
	uint32_t iidr = gic_read32(its + GITS_IIDR);
	uint64_t typer = *(volatile uint64_t *)(its + GITS_TYPER);
	uint32_t ctlr = gic_read32(its + GITS_CTLR);
	uint64_t cbaser = *(volatile uint64_t *)(its + GITS_CBASER);
	uint64_t cwriter = *(volatile uint64_t *)(its + GITS_CWRITER);
	uint64_t creadr = *(volatile uint64_t *)(its + GITS_CREADR);
	unsigned valid = 0;
	for (unsigned i = 0; i < GITS_BASER_COUNT; i++) {
		if ((*(volatile uint64_t *)(its + GITS_BASER(i)) & GITS_BASER_VALID) != 0) {
			valid |= 1u << i;
		}
	}
	ml_io_unmap(its, map_size);

	return snprintf(text, size, "\nGITS_PIDR2=%#x GITS_IIDR=%#x GITS_TYPER=%#llx GITS_CTLR=%#x"
	    "\nGITS_CBASER_VALID=%u GITS_CWRITER=%#llx GITS_CREADR=%#llx GITS_BASER_VALID_MASK=%#x",
	    pidr2, iidr, (unsigned long long)typer, ctlr, (unsigned)((cbaser & GITS_BASER_VALID) != 0),
	    (unsigned long long)cwriter, (unsigned long long)creadr, valid);
}

#include "gic_v3_its.inc"

int
gic_v3_lpi_report(char *text, size_t size)
{
	if (gicd_base == 0) {
		return -1;
	}
	uint32_t typer = gic_read32(gicd_base + GICD_TYPER);
	size_t n = (size_t)snprintf(text, size, "GICD_TYPER=%#x LPIS=%u",
	    typer, (unsigned)((typer & GICD_TYPER_LPIS) != 0));
	for (unsigned cpu = 0; cpu < MAX_CPUS && n < size; cpu++) {
		vm_offset_t gicr = gicr_cpu_base[cpu];
		if (gicr == 0) {
			continue;
		}
		uint64_t redist = *(volatile uint64_t *)(gicr + GICR_TYPER);
		bool plpis = (redist & GICR_TYPER_PLPIS) != 0;
		bool enabled = plpis && (gic_read32(gicr + GICR_CTLR) & GICR_CTLR_ENABLE_LPIS) != 0;
		n += (size_t)snprintf(text + n, size - n,
		    "\ncpu %u GICR_TYPER=%#llx PLPIS=%u EnableLPIs=%u unhandled_lpis=%llu",
		    cpu, (unsigned long long)redist, plpis, enabled,
		    (unsigned long long)os_atomic_load(&gic_unhandled_lpis[cpu], relaxed));
	}
	int its_probe = 0;
	if (n < size && PE_parse_boot_argn("gic_its_probe", &its_probe, sizeof(its_probe)) && its_probe == 1) {
		int len = gic_v3_its_probe(text + n, size - n);
		if (len < 0) {
			return -1;
		}
		n += (size_t)len;
	}
	if (n < size) {
		n += gic_its_report(text + n, size - n);
	}
	return n < size ? (int)n : -1;
}

/*
 * kern.annibale.gic_spi: the attached SPIs, and how near either limit anything has come. -1: does
 * not fit.
 */
int
gic_v3_spi_report(char *text, size_t size)
{
	size_t n = (size_t)snprintf(text, size, "storms=%u unhandled=%llu last_unhandled=%u limit=%u/%u ms pass_most=",
	    os_atomic_load(&gic_storms, relaxed), (unsigned long long)gic_unhandled_count, gic_last_unhandled,
	    GIC_STORM_SPI, GIC_STORM_WINDOW_MS);

	for (unsigned cpu = 0; cpu < MAX_CPUS && n < size; cpu++) {
		if (gicr_cpu_base[cpu] != 0) {
			n += (size_t)snprintf(text + n, size - n, " %u", gic_pass_most[cpu]);
		}
	}
	for (unsigned i = 0; i < GIC_SPI_MOST && n < size; i++) {
		struct gic_spi *spi = &gic_spi[i];
		uint32_t intid = os_atomic_load(&spi->intid, acquire);
		unsigned enabled = 0, pending = 0;

		if (intid != 0 && gic_v3_spi_state(intid, &enabled, &pending)) {
			n += (size_t)snprintf(text + n, size - n, "\n%u count=%llu window_most=%u storms=%u enabled=%u pending=%u cpu=%d",
			    intid, (unsigned long long)spi->count, spi->window_most, spi->storms, enabled, pending,
			    os_atomic_load(&spi->last_cpu, relaxed));
		}
	}
	return n < size ? (int)n : -1;
}

int
gic_v3_spi_route_report(uint32_t intid, const char *label, char *text, unsigned size)
{
	if (gicd_base == 0 || intid < GIC_INTID_SPI_MIN || intid >= GIC_INTID_SPURIOUS_MIN) {
		return -1;
	}
	uint32_t bank = intid / 32, bit = 1u << (intid % 32);
	uint32_t config = gic_read32(gicd_base + GICD_ICFGR(intid / 16));
	bool are = (gic_read32(gicd_base + GICD_CTLR) & GICD_CTLR_ARE_NS) != 0;
	uint32_t iidr = gic_read32(gicd_base + GICD_IIDR);
	vm_offset_t route_reg = gicd_base + GICD_IROUTER(intid);
	uint64_t route = are ? *(volatile uint64_t *)route_reg : 0;
	uint32_t route_lo = are ? gic_read32(route_reg) : 0;
	uint64_t target = 0;
	int last_cpu = -1;
	bool attached = false;
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		struct gic_spi *spi = &gic_spi[i];
		if (os_atomic_load(&spi->intid, acquire) == intid) {
			target = os_atomic_load(&spi->requested_route, relaxed);
			last_cpu = os_atomic_load(&spi->last_cpu, relaxed);
			attached = os_atomic_load(&spi->intid, relaxed) == intid;
			break;
		}
	}

	return snprintf(text, size,
	    "%s_edge=%u %s_group=%u %s_active=%u %s_are=%u %s_route=%#llx %s_priority=%#x "
	    "%s_route_lo=%#x %s_attached=%u %s_target=%#llx %s_last_cpu=%d %s_iidr=%#x",
	    label, (config >> (2u * (intid % 16) + 1u)) & 1u,
	    label, (unsigned)((gic_read32(gicd_base + GICD_IGROUPR(bank)) & bit) != 0),
	    label, (unsigned)((gic_read32(gicd_base + GICD_ISACTIVER(bank)) & bit) != 0),
	    label, (unsigned)are, label, (unsigned long long)route,
	    label, *(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(intid)),
	    label, route_lo, label, attached, label, attached ? target : 0, label, attached ? last_cpu : -1,
	    label, iidr);
}

/*
 * What the processor-signal interrupts asked for, per receiving processor: one count per SIGP bit
 * (0..11) set in its cpu_signal word when the interrupt was taken, and in GIC_SIGNAL_KINDS - 1 the
 * ones that found no bit set (SIGPnop: a wake from WFI and nothing else). For kern.annibale.cpus.
 */
static uint32_t gic_signal_kinds[MAX_CPUS][GIC_SIGNAL_KINDS];

void
gic_v3_signal_kinds(int cpu, uint32_t kinds[GIC_SIGNAL_KINDS])
{
	for (unsigned i = 0; i < GIC_SIGNAL_KINDS; i++) {
		kinds[i] = cpu >= 0 && cpu < MAX_CPUS ? gic_signal_kinds[cpu][i] : 0;
	}
}

static void
gic_count_signal(int cpu)
{
	uint32_t bits = getCpuDatap()->cpu_signal & ((1u << (GIC_SIGNAL_KINDS - 1)) - 1);

	if (bits == 0) {
		gic_signal_kinds[cpu][GIC_SIGNAL_KINDS - 1]++;
	}
	for (; bits != 0; bits &= bits - 1) {
		gic_signal_kinds[cpu][__builtin_ctz(bits)]++;
	}
}

/*
 * kern.annibale.prof: where the processors are, sampled at every interrupt. Each interrupt
 * records the interrupted context in a per-processor table keyed by (pid, pc, lr): the user pc and
 * lr when it came from user space, the unslid kernel pc when from the kernel (pid 0 for kernel
 * threads, and GIC_PROF_IDLE for a processor's idle thread). Interrupts arrive at about 10,000 a
 * second per processor here, mostly the scheduler's IPIs, so a few seconds give a profile of
 * everything that runs, user and system time apart. Off until kern.annibale.prof is written.
 */
#define GIC_PROF_SLOTS          GIC_PROF_TABLE
#define GIC_PROF_PROBES         8
#define GIC_PROF_IDLE           (-2)

static volatile bool gic_prof_on;
static volatile int32_t gic_prof_only;          /* > 0: only this pid's samples are kept */
static struct gic_prof_slot gic_prof[MAX_CPUS][GIC_PROF_SLOTS];
static uint32_t gic_prof_lost[MAX_CPUS];

/*
 * Two return addresses above the interrupted kernel code, from its frame chain: pc and lr name a
 * leaf such as ml_set_interrupts_enabled or a lock's spin, and these name who called it. The walk
 * stays inside the thread's kernel stack and stops at the first frame outside it.
 */
static void
gic_prof_frames(uint64_t fp, uint64_t up[2])
{
	thread_t thread = current_thread();
	uint64_t base = thread->kernel_stack, top = base + kernel_stack_size;

	for (unsigned i = 0; i < 2; i++) {
		if (base == 0 || fp < base || fp + 16 > top || (fp & 7) != 0) {
			return;
		}
		up[i] = VM_KERNEL_UNSLIDE(((uint64_t *)fp)[1]);
		fp = ((uint64_t *)fp)[0];
	}
}

static void
gic_prof_sample(int cpu)
{
	arm_saved_state_t *state = getCpuDatap()->cpu_int_state;
	uint64_t pc, lr = 0, up[2] = { 0, 0 };
	int32_t pid;
	bool user;

	if (!gic_prof_on || state == NULL || cpu < 0 || cpu >= MAX_CPUS) {
		return;
	}
	user = PSR64_IS_USER(get_saved_state_cpsr(state));
	if (user) {
		pc = get_saved_state_pc(state) & GIC_PROF_USER_MASK;
		lr = get_saved_state_lr(state) & GIC_PROF_USER_MASK;
		pid = task_pid(current_task());
	} else {
		pc = VM_KERNEL_UNSLIDE(get_saved_state_pc(state));
		/* the caller of a leaf (ml_get_timebase, adreno8_rd) is what tells two spins apart */
		lr = VM_KERNEL_UNSLIDE(get_saved_state_lr(state));
		pid = current_thread() == current_processor()->idle_thread ? GIC_PROF_IDLE : task_pid(current_task());
		gic_prof_frames(get_saved_state_fp(state), up);
	}
	if (gic_prof_only > 0 && pid != gic_prof_only) {
		return;
	}
	uint32_t h = (uint32_t)((pc >> 2) ^ ((lr >> 2) * 0x9e3779b1u) ^ (up[0] >> 2) ^ (uint32_t)pid) % GIC_PROF_SLOTS;
	for (unsigned i = 0; i < GIC_PROF_PROBES; i++) {
		struct gic_prof_slot *slot = &gic_prof[cpu][(h + i) % GIC_PROF_SLOTS];

		if (slot->count == 0) {
			*slot = (struct gic_prof_slot){ .pc = pc, .lr = lr, .up = { up[0], up[1] }, .pid = pid, .user = user, .count = 1 };
			return;
		}
		if (slot->pc == pc && slot->lr == lr && slot->up[0] == up[0] && slot->up[1] == up[1] && slot->pid == pid) {
			slot->count++;
			return;
		}
	}
	gic_prof_lost[cpu]++;
}

/* Starting clears the tables; stopping preserves them for reading. only_pid > 0 filters samples. */
void
gic_v3_prof_control(bool on, int only_pid)
{
	gic_prof_on = false;
	gic_prof_only = only_pid;
	__builtin_arm_dmb(DMB_ISH);
	if (on) {
		bzero(gic_prof, sizeof(gic_prof));
		bzero(gic_prof_lost, sizeof(gic_prof_lost));
	}
	__builtin_arm_dmb(DMB_ISH);
	gic_prof_on = on;
}

/* A copy of one processor's table, for the report; the samples taken meanwhile may be torn. */
void
gic_v3_prof_table(int cpu, struct gic_prof_slot *out, uint32_t *lost)
{
	if (cpu < 0 || cpu >= MAX_CPUS) {
		bzero(out, sizeof(gic_prof[0]));
		*lost = 0;
		return;
	}
	memcpy(out, gic_prof[cpu], sizeof(gic_prof[0]));
	*lost = gic_prof_lost[cpu];
}

static void
gic_irq_handler(__unused void *target, __unused void *refCon, __unused void *nub, __unused int source)
{
	int cpu = cpu_number();
	uint32_t taken = 0;

	gic_prof_sample(cpu);

	for (;;) {
		uint64_t iar = __builtin_arm_rsr64("ICC_IAR1_EL1");
		uint32_t intid = (uint32_t)(iar & 0xffffff);
		bool lpi = intid >= GIC_INTID_LPI_MIN, unowned_lpi = false;

		if (intid >= GIC_INTID_SPURIOUS_MIN && !lpi) {
			break;
		}
		gic_active_iar[cpu] = iar | GIC_IAR_TAKEN;

		if (lpi) {
			if (!gic_lpi_handle(intid, cpu)) {
				/* LPIs are masked through their property table, not GICD_ICENABLER. */
				os_atomic_inc(&gic_unhandled_lpis[cpu], relaxed);
				unowned_lpi = true;
			}
		} else if (intid == GIC_INTID_VTIMER) {
			/* same sequence as the FIQ path in sleh_fiq() */
			getCpuDatap()->cpu_decrementer = -1; /* Large */
			rtclock_intr(TRUE);
		} else if (intid == GIC_SGI_SIGNAL) {
			gic_count_signal(cpu);
			cpu_signal_handler();
		} else if (intid == GIC_SGI_STOP) {
			/* comes back only if nobody has in fact asked for that */
			psci_smp_stop_here();
		} else if (intid >= GIC_INTID_SPI_MIN && gic_spi_handle(intid, cpu)) {
			/* a driver's */
		} else {
			/* nobody owns this interrupt yet: keep it from storming */
			gic_mask(intid);
			gic_unhandled_count++;
			gic_last_unhandled = intid;
		}

		__builtin_arm_wsr64("ICC_EOIR1_EL1", iar);
		__builtin_arm_isb(ISB_SY);
		gic_active_iar[cpu] = 0;
		if (++taken >= GIC_STORM_PASS) {
			panic("gic: cpu %d took %u interrupts without an end, the last INTID %u; %u SPIs masked as storms, "
			    "%llu interrupts of nobody's", cpu, taken, intid, os_atomic_load(&gic_storms, relaxed),
			    (unsigned long long)gic_unhandled_count);
		}
		if (unowned_lpi) {
			break;
		}
	}
	if (taken > gic_pass_most[cpu]) {
		gic_pass_most[cpu] = taken;
	}
}

/*
 * Leave the controller in a state another environment can take over from:
 * finish any interrupt that this processor acknowledged but did not complete.
 * Used when control goes back to the boot loader (see loader_return.c), and
 * by a processor that is about to be switched off for that (psci_smp.c).
 */
void
gic_v3_irq_quiesce(void)
{
	int cpu;

	if (gicd_base == 0) {
		return;         /* as early as this there is no interrupt, nor a cpu number to ask for */
	}
	cpu = cpu_number();
	/* (what drivers had of the shared interrupts goes with this kernel: none of them may fire under the loader) */
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		uint32_t intid = gic_spi[i].intid;

		if (intid != 0) {
			gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
		}
	}
	if (gic_active_iar[cpu] != 0) {
		__builtin_arm_wsr64("ICC_EOIR1_EL1", gic_active_iar[cpu] & ~GIC_IAR_TAKEN);
		__builtin_arm_isb(ISB_SY);
		gic_active_iar[cpu] = 0;
	}
}

/*
 * This processor is leaving for good: the firmware is about to be asked to switch it off
 * (psci_smp_cpu_off(), and the boot processor in the loader's stub when the kernel has a core of
 * its own). Nothing may be left that could interrupt it. The redistributor outlives the core, and
 * so does what is pending in it: the "stop" signal that reached a core whose interrupts were off
 * (every core is in that state while another one panics), or its timer. A core asked to go with
 * an interrupt pending and the CPU interface still passing it on does not go cleanly, and the
 * next kernel that is started on it hangs.
 */
void
gic_v3_irq_cpu_shutdown(void)
{
	vm_offset_t gicr;

	if (gicd_base == 0) {
		return;
	}
	gic_v3_irq_quiesce();
	gicr = gicr_cpu_base[cpu_number()];
	if (gicr != 0) {
		gic_write32(gicr + GICR_ICENABLER0, 0xffffffffu);
		gic_write32(gicr + GICR_ICPENDR0, 0xffffffffu);
		gic_write32(gicr + GICR_ICACTIVER0, 0xffffffffu);
	}
	__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 0);
	__builtin_arm_isb(ISB_SY);
}

static vm_offset_t
gic_find_redistributor(void)
{
	uint64_t mpidr = __builtin_arm_rsr64("MPIDR_EL1");
	/* GICR_TYPER[63:32] packs Aff3.Aff2.Aff1.Aff0 */
	uint32_t affinity = (uint32_t)(((mpidr >> 32) & 0xff) << 24 | (mpidr & 0xffffff));

	for (vm_offset_t frame = gicr_base; frame + GICR_FRAME_SIZE <= gicr_base + gicr_size; frame += gicr_stride) {
		uint64_t typer = *(volatile uint64_t *)(frame + GICR_TYPER);

		if ((uint32_t)(typer >> 32) == affinity) {
			return frame;
		}
		if (typer & GICR_TYPER_LAST) {
			break;
		}
	}
	panic("gic: no redistributor for MPIDR 0x%llx", mpidr);
}

/* Per-CPU bring-up: every processor calls this for itself, the boot processor first. */
void
gic_v3_irq_cpu_init(void)
{
	int cpu = cpu_number();
	vm_offset_t gicr;
	uint32_t mine = 1u << GIC_INTID_VTIMER;

	if (gicd_base == 0) {
		DTEntry entry;
		void const *prop;
		unsigned int prop_size;

		if (SecureDTLookupEntry(NULL, "/arm-io/gic", &entry) != kSuccess ||
		    SecureDTGetProperty(entry, "reg", &prop, &prop_size) != kSuccess ||
		    prop_size < 4 * sizeof(uint64_t)) {
			panic("gic: no usable /arm-io/gic node in the device tree");
		}
		uint64_t const *reg = prop;
		vm_offset_t soc_base = pe_arm_get_soc_base_phys();

		simple_lock_init(&gic_spi_lock, 0);
		gicd_phys = soc_base + reg[0];
		gicd_base = ml_io_map(gicd_phys, reg[1]);
		gicr_base = ml_io_map(soc_base + reg[2], reg[3]);
		gicr_size = reg[3];
		/* SM8750 leaves an unmapped gap between its redistributor frames. */
		if (SecureDTGetProperty(entry, "redistributor-stride", &prop, &prop_size) == kSuccess) {
			if (prop_size != sizeof(uint64_t)) {
				panic("gic: invalid redistributor-stride size");
			}
			gicr_stride = *(const uint64_t *)prop;
			if (gicr_stride < GICR_FRAME_SIZE || gicr_stride > gicr_size || (gicr_stride & 0xffff)) {
				panic("gic: invalid redistributor stride 0x%llx", gicr_stride);
			}
		}
		if (gicd_base == 0 || gicr_base == 0) {
			panic("gic: cannot map the distributor/redistributor");
		}
	} else if (gicr_cpu_base[cpu] != 0) {
		return;
	}

	/* System-register CPU interface */
	__builtin_arm_wsr64("ICC_SRE_EL1", __builtin_arm_rsr64("ICC_SRE_EL1") | 1);
	__builtin_arm_isb(ISB_SY);

	gicr = gicr_cpu_base[cpu] = gic_find_redistributor();

	uint32_t waker = gic_read32(gicr + GICR_WAKER);
	if (waker & (GICR_WAKER_PROCSLEEP | GICR_WAKER_CHILDASLEEP)) {
		gic_write32(gicr + GICR_WAKER, waker & ~GICR_WAKER_PROCSLEEP);
		while (gic_read32(gicr + GICR_WAKER) & GICR_WAKER_CHILDASLEEP) {
			/* spin until the redistributor is awake */
		}
	}

	/*
	 * The interrupts between processors, where there is more than one. A core that an earlier
	 * kernel switched off in the middle of one (a return to the boot loader, started again
	 * since) may still have it marked active, and would then never see another.
	 */
	if (ml_get_cpu_count() > 1) {
		uint32_t sgis = (1u << GIC_SGI_SIGNAL) | (1u << GIC_SGI_STOP);

		gic_write32(gicr + GICR_ICACTIVER0, sgis);
		gic_write32(gicr + GICR_ICPENDR0, sgis);        /* ... or one that it never took */
		*(volatile uint8_t *)(gicr + GICR_IPRIORITYR(GIC_SGI_SIGNAL)) = GIC_PRIORITY_DEFAULT;
		*(volatile uint8_t *)(gicr + GICR_IPRIORITYR(GIC_SGI_STOP)) = GIC_PRIORITY_DEFAULT;
		mine |= sgis;
	}

	/* Virtual timer PPI (and those): Group 1 (IRQ), default priority, enabled */
	gic_write32(gicr + GICR_IGROUPR0, gic_read32(gicr + GICR_IGROUPR0) | mine);
	gic_write32(gicr + GICR_IGRPMODR0, gic_read32(gicr + GICR_IGRPMODR0) & ~mine);
	*(volatile uint8_t *)(gicr + GICR_IPRIORITYR(GIC_INTID_VTIMER)) = GIC_PRIORITY_DEFAULT;
	gic_write32(gicr + GICR_ISENABLER0, mine);

	/* Distributor: affinity routing, Group 1 enabled (normally already so) */
	uint32_t ctlr = gic_read32(gicd_base + GICD_CTLR);
	if ((ctlr & (GICD_CTLR_ENABLE_G1NS | GICD_CTLR_ARE_NS)) != (GICD_CTLR_ENABLE_G1NS | GICD_CTLR_ARE_NS)) {
		gic_write32(gicd_base + GICD_CTLR, ctlr | GICD_CTLR_ENABLE_G1NS | GICD_CTLR_ARE_NS);
		while (gic_read32(gicd_base + GICD_CTLR) & GICD_CTLR_RWP) {
			/* wait for the write to take effect */
		}
	}

	/*
	 * CPU interface: accept all priorities, no preemption grouping, Group 1 on. And no priority
	 * active: a core that the firmware switches off and on again need not lose that, and a
	 * kernel that left in the middle of an interrupt without ending it would leave this one
	 * waiting for an end that never comes.
	 */
	__builtin_arm_wsr64("ICC_AP1R0_EL1", 0);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0xff);
	__builtin_arm_wsr64("ICC_BPR1_EL1", 0);
	__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 1);
	__builtin_arm_isb(ISB_SY);

	ml_install_interrupt_handler(NULL, 0, NULL, gic_irq_handler, NULL);
	kprintf("gic: v3, distributor %p, cpu %d's redistributor %p, virtual timer on PPI %d\n",
	    (void *)gicd_base, cpu, (void *)gicr, GIC_INTID_VTIMER);
}

#endif /* GENERIC_GIC_V3_IRQ */
