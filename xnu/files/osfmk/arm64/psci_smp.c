/*
 * More than one processor on generic (non-Apple) ARMv8 boards.
 *
 * On Apple hardware the other cores are powered up by closed drivers. Here
 * the firmware does it, through the standard power interface of ARM systems
 * (PSCI): CPU_ON starts a core at an address of the caller's choice, CPU_OFF
 * stops the calling core for good. The address we give is the kernel's own
 * reset vector (LowResetVectorBase in start.s), so that a new core takes the
 * path Apple's cores take: it finds its cpu data by its MPIDR, turns the MMU
 * on and comes out in arm_init_cpu(). The calls are made with SMC or, under
 * a hypervisor that implements them itself, with HVC; the boot loader says
 * which (/chosen/psci-method).
 *
 * The platform expert (iokit/Kernel/GenericARMPE.cpp) registers the cores of
 * the device tree and starts them here, one after the other. Signals between
 * processors are interrupts of the GIC (gic_v3_irq.c).
 *
 * A new core begins with its MMU and caches off, and what it reads then it
 * reads from memory. On real hardware that is not the same as what the
 * running processors see: under Qualcomm's hypervisor (the phone this was
 * written for) a line that is dirty in another core's cache is simply not
 * there yet. QEMU has no cache and shows none of this. So before CPU_ON
 * everything that core will read before its MMU is on is written back to
 * memory (psci_smp_start_cpu()), and what it writes in that state is read
 * only after throwing away the reader's cached copy.
 *
 * The other half is the way out. The kernel ends by returning to the boot
 * loader (loader_return.c), and the loader gets back only what it started:
 * one core, the boot processor's. psci_smp_stop_others() makes every other
 * core switch itself off first, wherever it is.
 */
#include <mach/mach_types.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/debug.h>
#include <kern/kalloc.h>
#include <kern/misc_protos.h>
#include <libkern/kernel_mach_header.h>
#include <machine/atomic.h>
#include <arm/caches_internal.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/machine_routines.h>
#include <arm64/proc_reg.h>
#include <arm64/psci_smp.h>
#include <arm64/annibale_stuck_cpu.h>
#include <kern/processor.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/board_config.h>
#include <vm/pmap.h>

#if defined(GENERIC_PSCI_SMP)

#define PSCI_VERSION            0x84000000u
#define PSCI_CPU_OFF            0x84000002u
#define PSCI_CPU_ON             0xC4000003u
#define PSCI_AFFINITY_INFO      0xC4000004u
#define PSCI_FEATURES           0x8400000Au
#define PSCI_SET_SUSPEND_MODE   0x8400000Fu
#define PSCI_SUSPEND_MODE_OSI   1u
#define PSCI_CPU_SUSPEND        0xC4000001u
#define PSCI_STAT_RESIDENCY     0xC4000010u
#define PSCI_STAT_COUNT         0xC4000011u
#define PSCI_RET_NOT_SUPPORTED  (-1)
#define PSCI_RET_DENIED         (-3)
#define PSCI_C4_STATE_ID        0x00000004u     /* SM8750 MEDIUM_OFF_C4 / LARGE_OFF_C4 (StateType=0 retention) */
#define PSCI_CL5_STATE_ID       0x01000054u     /* SM8750 MEDIUM_/LARGE_CLUSTER_PWR_DN (StateType=0 ret-pll-off) */
#define PSCI_SS3_STATE_ID       0x0200c354u     /* SM8750 APSS_OFF (StateType=0 apps-pc) */
#define PSCI_C4_MIN_RES_C0_US   560u            /* annibale.dts.gz: medium-cluster0-c4 min-residency-us = 0x230 */
#define PSCI_C4_MIN_RES_C1_US   686u            /* annibale.dts.gz: large-cluster1-c4  min-residency-us = 0x2ae */
#define PSCI_CL5_MIN_RES_US     9144u           /* annibale.dts.gz: both *-cluster-cl5 min-residency-us = 0x23b8 */
#define PSCI_SS3_MIN_RES_US     10150u          /* annibale.dts.gz: cluster-ss3 min-residency-us = 0x27a6 */
#define PSCI_RETRY_US           60u             /* a core on its way into C4 is counted asleep before it is */
#define PSCI_RETRIES            4
#define PSCI_LOOK_MS            3u              /* a refusal that ends by itself: the first look after it, then twice as long */
#define PSCI_INTERRUPTED        1               /* psci_suspend_patiently(): stopped asking */
#define PSCI_HOLDOFF_US         10000u          /* after a refusal, doubled with each one up to 1.28 s */
#define PSCI_CL5_SHORT_STREAK   2u              /* consecutive CL5 stays under min-residency before holding off */
#define PSCI_CL5_SHORT_HOLD_US  50000u          /* initial CL5 holdoff after short non-timer wakes (up to 400 ms) */
#define PSCI_AFFINITY_OFF       1
#define PSCI_WAKERS             16
#define PSCI_LOADER_CLUSTER     0u              /* with the core the boot loader keeps, which is none of the kernel's */

#define PSCI_SMP_START_SECONDS  5       /* how long a started core is waited for */
#define PSCI_SMP_STOP_SECONDS   3       /* ... and the cores that were told to stop */

extern void loader_return(void);
extern void loader_log_putc(char c);
extern void loader_log_line(const char *line);
extern void loader_live_let_system_sleep(bool may);     /* loader_return.c */
extern unsigned long gVirtBase, gPhysBase;
extern const char *proc_name_address(void *p);

/* The firmware is called with HVC, not SMC. (start.s reads this too, at its physical address.) */
uint32_t psci_smp_hvc;

/*
 * Left by a core that took an exception between its first instruction and the kernel's vectors
 * (Lsecondary_early_exception in start.s). That core writes it with its cache off; it has a
 * cache line to itself so that looking at memory does not disturb anything else.
 */
struct psci_smp_start_fault {
	uint64_t valid, mpidr, esr, elr, far, lr, sp, unused;
} psci_smp_start_fault __attribute__((aligned(64)));
_Static_assert(sizeof(struct psci_smp_start_fault) == 64, "one cache line");

static uint32_t psci_smp_cpu_stage[MAX_CPUS];   /* PSCI_SMP_CPU_*, by cpu number */
static uint32_t psci_smp_started;               /* a bit per core that CPU_ON was granted for */

static int      psci_smp_stop_owner = -1;       /* the processor that began the return to the boot loader */
static bool     psci_smp_boot_wanted;           /* it was not the boot processor: that one is to finish */
static bool     psci_smp_boot_busy;             /* ... and has begun to */
static bool     psci_smp_stopping;              /* every other core switches itself off */
static bool     psci_idle_possible;             /* PSCI >= 1.0 with CPU_SUSPEND */
static bool     psci_osi;                       /* ... and it takes the last core's word for the levels above a core */
static uint32_t psci_idle_depth = PSCI_DEPTH_WFI;       /* the deepest state in use: psci_idle=, kern.annibale.cpu_idle_depth */
static uint32_t psci_idle_limit = PSCI_DEPTH_SYSTEM;    /* lowered for good by an error that is no refusal */
static int32_t  psci_stat_residency_feat = PSCI_RET_NOT_SUPPORTED;
static int32_t  psci_stat_count_feat = PSCI_RET_NOT_SUPPORTED;
static uint64_t psci_c4_min_ticks[2];           /* [0]=cluster0 (560 us), [1]=cluster1 (686 us) */
extern int      setPop(uint64_t time);          /* osfmk/arm/rtclock.c: this processor's timer */
static uint64_t psci_cl5_min_ticks, psci_ss3_min_ticks, psci_retry_ticks, psci_holdoff_ticks, psci_look_ticks;
static uint64_t psci_cl5_short_hold_ticks;

/* Who sleeps, for the last one of a cluster and of them all to ask for more than its own sleep. */
static uint32_t psci_sleep_lock;
static uint32_t psci_asleep;                    /* a bit per cpu number */
static uint64_t psci_wake_at[MAX_CPUS];         /* the timer that ends the sleep at the latest */
static bool     psci_cluster_down[2];           /* the firmware accepted a cluster state, and nobody woke since */
static int      psci_asker[3];                  /* the last one to have asked for each cluster's state, and the system's */
static uint32_t psci_looks;                     /* since the system last slept: refusals that were to end soon */
static uint32_t psci_refusals[3];               /* in a row, of each cluster's state and of the system's */
static uint32_t psci_cl5_short[2];              /* consecutive CL5 stays shorter than min-residency, per cluster */
static uint32_t psci_cl5_short_hold[2];         /* backoff exponent for short-wake CL5 holdoff, per cluster */
static uint64_t psci_ask_again[3];
static bool     (*psci_system_may_sleep)(bool *soon);
static void     (*psci_system_woken)(void);
static bool     psci_system_down;               /* it may, and no processor has woken since */
static struct {
	uint32_t intid, count;
} psci_wakers[PSCI_WAKERS];                             /* the interrupts that ended that; the last: all others */

static uint64_t psci_c4_count[MAX_CPUS];
static uint64_t psci_c4_ticks[MAX_CPUS];
static uint64_t psci_c4_err_count[MAX_CPUS];
static uint64_t psci_cl5_count[MAX_CPUS];
static uint64_t psci_cl5_denied_count[MAX_CPUS];
static uint64_t psci_cl5_err_count[MAX_CPUS];
static uint64_t psci_ss3_count[MAX_CPUS];
static uint64_t psci_ss3_denied_count[MAX_CPUS];
struct annibale_cpu_crumb annibale_cpu_crumbs[MAX_CPUS];

static inline uint64_t
psci_crumb_counter(void)
{
	return __builtin_arm_rsr64("CNTVCT_EL0");
}

static inline void
psci_idle_crumb_enter(int cpu, uint32_t state)
{
	if (cpu >= 0 && cpu < MAX_CPUS) {
		annibale_cpu_crumbs[cpu].idle_state = state;
		annibale_cpu_crumbs[cpu].idle_ret = 0;
		annibale_cpu_crumbs[cpu].idle_in = psci_crumb_counter();
	}
}

static inline void
psci_idle_crumb_exit(int cpu, int64_t ret)
{
	if (cpu >= 0 && cpu < MAX_CPUS) {
		annibale_cpu_crumbs[cpu].idle_ret = (int32_t)ret;
		annibale_cpu_crumbs[cpu].idle_out = psci_crumb_counter();
	}
}

static int64_t
psci_call(uint64_t function, uint64_t arg1, uint64_t arg2, uint64_t arg3)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = arg1;
	register uint64_t x2 __asm__("x2") = arg2;
	register uint64_t x3 __asm__("x3") = arg3;

	if (psci_smp_hvc) {
		__asm__ volatile ("hvc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
                    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
	} else {
		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
                    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
	}
	return (int64_t)(int32_t)(uint32_t)x0;
}

static const char *
psci_error(int64_t status)
{
	static const char *const names[] = {
		"success", "not supported", "invalid parameters", "denied", "already on", "on pending",
		"internal failure", "not present", "disabled", "invalid address",
	};

	return (status <= 0 && status > -(int64_t)(sizeof(names) / sizeof(names[0]))) ? names[-status] : "?";
}

void
psci_smp_init(void)
{
	DTEntry chosen;
	void const *prop;
	unsigned int size;
	int64_t ver, feat;
	uint32_t depth = PSCI_DEPTH_SYSTEM;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "psci-method", &prop, &size) == kSuccess &&
	    size >= 3 && strncmp((const char *)prop, "hvc", 3) == 0) {
		psci_smp_hvc = 1;
	}
	(void)PE_parse_boot_argn("psci_idle", &depth, sizeof(depth));

	ver = psci_call(PSCI_VERSION, 0, 0, 0);
	if ((int32_t)ver < 0) {
		printf("psci: method=%s version=err(%lld:%s) psci_idle=0\n",
		    psci_smp_hvc ? "hvc" : "smc", (long long)(int32_t)ver,
		    psci_error((int32_t)ver));
		return;
	}
	uint32_t major = ((uint32_t)ver >> 16) & 0x7fffu;
	uint32_t minor = (uint32_t)ver & 0xffffu;
	if (major >= 1) {
		psci_stat_residency_feat = (int32_t)psci_call(PSCI_FEATURES, PSCI_STAT_RESIDENCY, 0, 0);
		psci_stat_count_feat = (int32_t)psci_call(PSCI_FEATURES, PSCI_STAT_COUNT, 0, 0);
		feat = psci_call(PSCI_FEATURES, PSCI_CPU_SUSPEND, 0, 0);
		if ((int32_t)feat < 0) {
			printf("psci: method=%s version=%u.%u cpu_suspend=err(%lld:%s) psci_idle=0\n",
			    psci_smp_hvc ? "hvc" : "smc", major, minor,
			    (long long)(int32_t)feat, psci_error((int32_t)feat));
		} else {
			uint32_t f = (uint32_t)feat;
			nanoseconds_to_absolutetime((uint64_t)PSCI_C4_MIN_RES_C0_US * NSEC_PER_USEC,
			    &psci_c4_min_ticks[0]);
			nanoseconds_to_absolutetime((uint64_t)PSCI_C4_MIN_RES_C1_US * NSEC_PER_USEC,
			    &psci_c4_min_ticks[1]);
			nanoseconds_to_absolutetime((uint64_t)PSCI_CL5_MIN_RES_US * NSEC_PER_USEC, &psci_cl5_min_ticks);
			nanoseconds_to_absolutetime((uint64_t)PSCI_SS3_MIN_RES_US * NSEC_PER_USEC, &psci_ss3_min_ticks);
			nanoseconds_to_absolutetime((uint64_t)PSCI_RETRY_US * NSEC_PER_USEC, &psci_retry_ticks);
			nanoseconds_to_absolutetime(PSCI_LOOK_MS * NSEC_PER_MSEC, &psci_look_ticks);
			nanoseconds_to_absolutetime((uint64_t)PSCI_HOLDOFF_US * NSEC_PER_USEC, &psci_holdoff_ticks);
			nanoseconds_to_absolutetime((uint64_t)PSCI_CL5_SHORT_HOLD_US * NSEC_PER_USEC,
			    &psci_cl5_short_hold_ticks);
			psci_idle_possible = true;
			if ((f & 1u) != 0u && (f & 2u) != 0u) {
				int64_t mode_feat = (int32_t)psci_call(PSCI_FEATURES, PSCI_SET_SUSPEND_MODE, 0, 0);
				int64_t mode_ret = mode_feat < 0 ? mode_feat :
				    (int32_t)psci_call(PSCI_SET_SUSPEND_MODE, PSCI_SUSPEND_MODE_OSI, 0, 0);
				printf("psci: set_suspend_mode feat=%lld (%s) ret=%lld (%s)\n",
				    (long long)mode_feat, mode_feat >= 0 ? "supported" : psci_error(mode_feat),
				    (long long)mode_ret, psci_error(mode_ret));
				psci_osi = mode_ret == 0;
			}
			(void)psci_smp_set_idle((int)MIN(depth, (uint32_t)PSCI_DEPTH_SYSTEM));
			printf("psci: method=%s version=%u.%u cpu_suspend=0x%x (osi=%u ext_stateid=%u) psci_idle=%d\n",
			    psci_smp_hvc ? "hvc" : "smc", major, minor, f, f & 1u, (f >> 1) & 1u,
			    psci_smp_idle_depth());
		}
	} else {
		printf("psci: method=%s version=%u.%u cpu_suspend=n/a psci_idle=0\n",
		    psci_smp_hvc ? "hvc" : "smc", major, minor);
	}
}

/* kern.annibale.cpu_idle_depth: how far idle processors go. Processors look at each idle entry. */
int
psci_smp_idle_depth(void)
{
	return (int)MIN(os_atomic_load(&psci_idle_depth, relaxed), os_atomic_load(&psci_idle_limit, relaxed));
}

int
psci_smp_set_idle(int depth)
{
	if (depth < PSCI_DEPTH_WFI || depth > PSCI_DEPTH_SYSTEM) {
		return KERN_INVALID_ARGUMENT;
	}
	if (depth != PSCI_DEPTH_WFI && !psci_idle_possible) {
		return KERN_NOT_SUPPORTED;
	}
	if (depth > PSCI_DEPTH_CORE && !psci_osi) {
		depth = PSCI_DEPTH_CORE;
	}
	os_atomic_store(&psci_idle_depth, (uint32_t)depth, release);
	return KERN_SUCCESS;
}

static inline void
psci_sleep_lock_acquire(void)
{
	while (os_atomic_xchg(&psci_sleep_lock, 1u, acq_rel) != 0u) {
		/* (its holder may have panicked in a driver's answer, and then the boot processor has to get past) */
		if (os_atomic_load(&psci_smp_stopping, relaxed) || os_atomic_load(&psci_smp_boot_wanted, relaxed)) {
			return;
		}
	}
}

static inline void
psci_sleep_lock_release(void)
{
	os_atomic_store(&psci_sleep_lock, 0u, release);
}

static inline unsigned
psci_cluster_of(const cpu_data_t *cdp)
{
	return (cdp->cpu_phys_id & 0x10000u) ? 1u : 0u;
}

void
psci_smp_let_system_sleep(bool (*may)(bool *soon), void (*woken)(void))
{
	psci_system_woken = woken;
	os_atomic_store(&psci_system_may_sleep, may, release);
}

size_t
psci_smp_wakers(char *text, size_t size)
{
	size_t n = 0;

	for (unsigned i = 0; i < PSCI_WAKERS && psci_wakers[i].count != 0; i++) {
		n += (size_t)scnprintf(text + n, size - n, " %u:%u", psci_wakers[i].intid, psci_wakers[i].count);
	}
	return n;
}

/* The first processor back from a sleep of the whole system, its interrupts still off: what waits for it. */
static void
psci_note_waker(void)
{
	uint32_t intid = (uint32_t)__builtin_arm_rsr64("ICC_HPPIR1_EL1");
	unsigned i;

	if (intid >= 1020 && intid < 8192) {
		intid = 0;
	}
	for (i = 0; i < PSCI_WAKERS - 1 && psci_wakers[i].count != 0 && psci_wakers[i].intid != intid; i++) {
	}
	psci_wakers[i].intid = intid;
	psci_wakers[i].count++;
}

/*
 * The deepest state the calling core may ask for now that it sleeps too; the caller holds the lock. While it
 * does no other processor of the kernel runs, if this one is the last. SOON: it is worth asking again shortly.
 */
static uint32_t
psci_deepest(unsigned cluster, uint64_t now, uint32_t depth, bool *soon)
{
	uint64_t cluster_wake = UINT64_MAX, system_wake = UINT64_MAX;
	bool other_down = psci_cluster_down[cluster ^ 1u];
	bool system = depth >= PSCI_DEPTH_SYSTEM && (other_down || (cluster ^ 1u) == PSCI_LOADER_CLUSTER);
	bool (*may)(bool *) = os_atomic_load(&psci_system_may_sleep, acquire);
	int last = ml_get_max_cpu_number();

	if (depth < PSCI_DEPTH_CLUSTER || now < psci_ask_again[cluster]) {
		return PSCI_DEPTH_CORE;
	}
	for (int i = 0; i <= last && i < MAX_CPUS; i++) {
		cpu_data_t *c = cpu_datap(i);

		if (c == NULL) {
			continue;
		}
		if ((psci_asleep & (1u << i)) == 0u) {
			if (psci_cluster_of(c) == cluster) {
				return PSCI_DEPTH_CORE;
			}
			system = false;
			continue;
		}
		system_wake = MIN(system_wake, psci_wake_at[i]);
		if (psci_cluster_of(c) == cluster) {
			cluster_wake = MIN(cluster_wake, psci_wake_at[i]);
		}
	}
	if (cluster_wake <= now || cluster_wake - now < psci_cl5_min_ticks) {
		return PSCI_DEPTH_CORE;
	}
	if (!system || system_wake <= now || system_wake - now < psci_ss3_min_ticks ||
	    may == NULL || !may(soon)) {
		return PSCI_DEPTH_CLUSTER;
	}
	/* if the loader's core is awake it will be the last one, and the one to ask */
	psci_system_down = true;
	loader_live_let_system_sleep(true);
	return other_down && now >= psci_ask_again[2] ? PSCI_DEPTH_SYSTEM : PSCI_DEPTH_CLUSTER;
}

/*
 * The firmware refuses a state above the core (DENIED) while it still sees another core of that
 * level awake. That is so for the 0.1 ms in which a neighbour goes to sleep itself, which is
 * waited out here: whoever asks last sleeps longest, and a refusal would leave the cluster up
 * for all of it. That neighbour may be another one that asks, having woken and found all others
 * asleep, this one too: each would be refused for the other. The later one stays, the earlier one
 * goes to sleep. It is also so as long as the boot loader's own core, which no kernel processor
 * is, looks after its devices; then the question is not repeated for a while.
 */
static int64_t
psci_suspend_patiently(uint32_t state, unsigned cluster, unsigned level, int cpu, uint64_t *since)
{
	int64_t status;

	for (unsigned tries = 0;; tries++) {
		if (os_atomic_load(&psci_asker[level], relaxed) != cpu) {
			return PSCI_INTERRUPTED;
		}
		*since = mach_absolute_time();
		psci_idle_crumb_enter(cpu, state);
		status = (int32_t)psci_call(PSCI_CPU_SUSPEND, state, 0, 0);
		psci_idle_crumb_exit(cpu, status);
		if (status != PSCI_RET_DENIED || tries == PSCI_RETRIES) {
			return status;
		}
		while (mach_absolute_time() - *since < psci_retry_ticks) {
		}
		if (cpu_interrupt_is_pending() || !os_atomic_load(&psci_cluster_down[cluster], relaxed) ||
		    (state == PSCI_SS3_STATE_ID && !os_atomic_load(&psci_system_down, relaxed))) {
			return PSCI_INTERRUPTED;        /* there is work here, or a neighbour woke for some */
		}
	}
}

/*
 * An idle processor, interrupts masked, sleeps on its own (C4, 0x4), and the last one of a
 * cluster asks for the whole cluster (CL5, 0x01000054), the last one of all for the processor
 * complex (SS3, 0x0200c354): the firmware's OS-initiated mode. Every state keeps its context
 * (StateType 0), so the call returns like a WFI, and each has the vendor's shortest stay worth it.
 */
void
psci_smp_cpu_idle(void)
{
	static const uint32_t states[] = {
		[PSCI_DEPTH_CORE] = PSCI_C4_STATE_ID,
		[PSCI_DEPTH_CLUSTER] = PSCI_CL5_STATE_ID,
		[PSCI_DEPTH_SYSTEM] = PSCI_SS3_STATE_ID,
	};
	uint32_t ask = PSCI_DEPTH_CORE;
	cpu_data_t *cdp = current_cpu_datap();
	uint64_t now = mach_absolute_time(), due = cdp->rtcPop, pop = due, start;
	uint32_t depth = (uint32_t)psci_smp_idle_depth();
	unsigned cluster = psci_cluster_of(cdp);
	int cpu = cpu_number();
	int64_t status = 0;
	bool soon = false;

	if (cdp->cpu_idle_pop > now && (pop <= now || cdp->cpu_idle_pop < pop)) {
		pop = cdp->cpu_idle_pop;
	}
	if (depth == PSCI_DEPTH_WFI || cpu < 0 || cpu >= MAX_CPUS ||
	    pop <= now || (pop - now) < psci_c4_min_ticks[cluster]) {
		psci_idle_crumb_enter(cpu, 0u);
		__builtin_arm_wfi();
		psci_idle_crumb_exit(cpu, 0);
		return;
	}

	psci_sleep_lock_acquire();
	psci_wake_at[cpu] = pop;
	psci_asleep |= 1u << cpu;
	ask = psci_deepest(cluster, now, depth, &soon);
	if (soon) {
		uint64_t look = now + (psci_look_ticks << MIN(psci_looks, 3u));

		psci_looks++;
		if ((soon = look < pop)) {
			setPop(look);           /* its interrupt finds nothing due, and this processor comes by again */
			psci_wake_at[cpu] = look;
			ask = PSCI_DEPTH_CORE;
		}
	} else if (ask == PSCI_DEPTH_SYSTEM) {
		psci_looks = 0;
	}
	if (ask >= PSCI_DEPTH_CLUSTER) {
		psci_asker[cluster] = cpu;
	}
	if (ask == PSCI_DEPTH_SYSTEM) {
		psci_asker[2] = cpu;
	}
	psci_cluster_down[cluster] = ask >= PSCI_DEPTH_CLUSTER;
	psci_sleep_lock_release();

	for (; ask != PSCI_DEPTH_CORE; ask--) {
		unsigned level = ask == PSCI_DEPTH_SYSTEM ? 2u : cluster;

		status = psci_suspend_patiently(states[ask], cluster, level, cpu, &start);
		if (status == 0) {
			psci_refusals[level] = 0;
			break;
		}
		if (status == PSCI_RET_DENIED) {
			(ask == PSCI_DEPTH_SYSTEM ? psci_ss3_denied_count : psci_cl5_denied_count)[cpu]++;
			psci_ask_again[level] = mach_absolute_time() +
			    (psci_holdoff_ticks << MIN(psci_refusals[level], 7u));
			psci_refusals[level]++;
		} else if (status != PSCI_INTERRUPTED) {
			psci_cl5_err_count[cpu]++;
			os_atomic_store(&psci_idle_limit, ask - 1u, release);
			printf("psci: cpu %d state %#x failed: %lld (%s); not used any more\n",
			    cpu, states[ask], status, psci_error(status));
		}
	}
	if (ask == PSCI_DEPTH_CORE) {
		if (os_atomic_load(&psci_asker[cluster], relaxed) == cpu) {
			os_atomic_store(&psci_cluster_down[cluster], false, relaxed);
		}
		start = mach_absolute_time();
		psci_idle_crumb_enter(cpu, states[ask]);
		status = (int32_t)psci_call(PSCI_CPU_SUSPEND, states[ask], 0, 0);
		psci_idle_crumb_exit(cpu, status);
	}

	uint64_t woke = mach_absolute_time();

	psci_sleep_lock_acquire();
	psci_asleep &= ~(1u << cpu);
	psci_cluster_down[cluster] = false;
	if (status == 0 && ask == PSCI_DEPTH_CLUSTER) {
		uint64_t stayed = woke > start ? woke - start : 0;

		if (stayed >= psci_cl5_min_ticks) {
			psci_cl5_short[cluster] = 0;
			psci_cl5_short_hold[cluster] = 0;
		} else if (stayed > 0 && ++psci_cl5_short[cluster] >= PSCI_CL5_SHORT_STREAK) {
			uint64_t until = woke + (psci_cl5_short_hold_ticks << MIN(psci_cl5_short_hold[cluster], 3u));

			if (until > psci_ask_again[cluster]) {
				psci_ask_again[cluster] = until;
			}
			if (psci_cl5_short_hold[cluster] < 3u) {
				psci_cl5_short_hold[cluster]++;
			}
			psci_cl5_short[cluster] = 0;
		}
	} else if (status == 0 && ask == PSCI_DEPTH_SYSTEM) {
		psci_cl5_short[cluster] = 0;
		psci_cl5_short_hold[cluster] = 0;
	}
	if (psci_system_down) {
		psci_system_down = false;
		loader_live_let_system_sleep(false);
		psci_note_waker();
		psci_system_woken();
	}
	psci_sleep_lock_release();
	if (soon && !ml_get_timer_pending()) {
		setPop(due);
	}

	if (status != 0) {
		psci_c4_err_count[cpu]++;
		if (status != PSCI_RET_DENIED && os_atomic_xchg(&psci_idle_limit, PSCI_DEPTH_WFI, acq_rel) != PSCI_DEPTH_WFI) {
			printf("psci: cpu %d C4 suspend failed: %lld (%s); falling back to WFI\n",
			    cpu, status, psci_error(status));
		}
		psci_idle_crumb_enter(cpu, 0u);
		__builtin_arm_wfi();
		psci_idle_crumb_exit(cpu, 0);
		return;
	}
	if (ask == PSCI_DEPTH_SYSTEM) {
		psci_ss3_count[cpu]++;
	} else if (ask == PSCI_DEPTH_CLUSTER) {
		psci_cl5_count[cpu]++;
	} else {
		psci_c4_count[cpu]++;
		/* Guest elapsed time includes firmware and hypervisor overhead. */
		os_atomic_store(&psci_c4_ticks[cpu], psci_c4_ticks[cpu] + mach_absolute_time() - start, relaxed);
	}
}

/* A processor other than the boot processor says how far it has come. */
void
psci_smp_cpu_reached(uint32_t stage)
{
	os_atomic_store(&psci_smp_cpu_stage[cpu_number()], stage, release);
}

/* ... all the way: from GenericARMCPU::initCPU(), where the scheduler takes it. */
void
psci_smp_cpu_running(void)
{
	psci_smp_cpu_reached(PSCI_SMP_CPU_RUNNING);
}

static void
psci_smp_clean_segment(const char *name)
{
	unsigned long size = 0;
	vm_offset_t start = (vm_offset_t)getsegdatafromheader(&_mh_execute_header, name, &size);

	if (start != 0 && size != 0) {
		CleanPoC_DcacheRegion(start, size);
	}
}

/*
 * Start a registered processor: the platform's half of cpu_start(). Waits until the core has
 * joined the scheduler, and says what became of it if it has not: on a phone the log is all
 * there is to go by.
 */
kern_return_t
psci_smp_start_cpu(int cpu)
{
	cpu_data_t *cdp = cpu_datap(cpu);
	uint32_t phys_id = cdp->cpu_phys_id, stage;
	uint64_t entry = ml_static_vtop((vm_offset_t)&LowResetVectorBase);
	uint64_t now, deadline;
	int64_t status;

	/*
	 * What that core reads with its MMU off: the code and the page tables of start.s, and what
	 * the reset vector finds its way by (ResetHandlerData, CpuDataEntries, the boot arguments,
	 * cpu_ttep, psci_smp_hvc ...), all of it in the kernel's own segments; and the cpu data of
	 * every processor, which the reset vector goes through looking for its own.
	 * Clean, not flush: the processors that are running keep using all of it.
	 */
	psci_smp_start_fault.valid = 0;
	psci_smp_clean_segment("__TEXT");
	psci_smp_clean_segment("__DATA_CONST");
	psci_smp_clean_segment("__TEXT_EXEC");
	psci_smp_clean_segment("__DATA");
	psci_smp_clean_segment("__BOOTDATA");
	for (int other = 0; other <= ml_get_max_cpu_number(); other++) {
		if (cpu_datap(other) != NULL) {
			CleanPoC_DcacheRegion((vm_offset_t)cpu_datap(other), sizeof(cpu_data_t));
		}
	}
	__builtin_arm_dsb(DSB_SY);

	os_atomic_store(&psci_smp_cpu_stage[cpu], PSCI_SMP_CPU_ASKED, release);
	status = psci_call(PSCI_CPU_ON, phys_id, entry, 0);
	if (status != 0) {
		os_atomic_store(&psci_smp_cpu_stage[cpu], 0, release);
		printf("psci: cpu %d (MPIDR 0x%x) was not started: the firmware answers %lld (%s)\n",
		    cpu, phys_id, status, psci_error(status));
		return KERN_FAILURE;
	}
	os_atomic_or(&psci_smp_started, 1u << cpu, relaxed);

	clock_interval_to_deadline(PSCI_SMP_START_SECONDS, NSEC_PER_SEC, &deadline);
	do {
		stage = os_atomic_load(&psci_smp_cpu_stage[cpu], acquire);
		if (stage >= PSCI_SMP_CPU_RUNNING) {
			return KERN_SUCCESS;
		}
		/* memory, not this processor's copy of it */
		FlushPoC_DcacheRegion((vm_offset_t)&psci_smp_start_fault, sizeof(psci_smp_start_fault));
		if (psci_smp_start_fault.valid != 0) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
		now = mach_absolute_time();
	} while (now < deadline);

	if (psci_smp_start_fault.valid != 0) {
		struct psci_smp_start_fault *f = &psci_smp_start_fault;
		uint64_t to_virtual = gVirtBase - gPhysBase;

		printf("psci: cpu %d (MPIDR 0x%llx) took an exception on its way in and has switched itself off: "
		    "ESR 0x%llx ELR 0x%llx FAR 0x%llx LR 0x%llx SP 0x%llx (ELR and LR as kernel addresses: 0x%llx 0x%llx)\n",
		    cpu, f->mpidr, f->esr, f->elr, f->far, f->lr, f->sp, f->elr + to_virtual, f->lr + to_virtual);
		os_atomic_andnot(&psci_smp_started, 1u << cpu, relaxed);        /* nothing of it is left to stop */
	} else {
		printf("psci: cpu %d (MPIDR 0x%x) was started %d seconds ago and has not joined: %s\n",
		    cpu, phys_id, PSCI_SMP_START_SECONDS,
		    stage >= PSCI_SMP_CPU_IN_KERNEL ? "it got as far as arm_init_cpu()" : "no sign of it since the firmware took the request");
	}
	return KERN_FAILURE;
}

/*
 * The calling processor switches itself off. Its interrupted work, if any, is abandoned where
 * it was: only for the end of the system.
 */
void
psci_smp_cpu_off(void)
{
	__builtin_arm_wsr("DAIFSet", DAIFSC_ALL);
	/* leave nothing behind that would interrupt a core that is no longer there */
	__builtin_arm_wsr64("CNTV_CTL_EL0", CNTV_CTL_EL0_IMASKED);
	gic_v3_irq_cpu_shutdown();
	os_atomic_store(&psci_smp_cpu_stage[cpu_number()], PSCI_SMP_CPU_OFF, release);
	__builtin_arm_dsb(DSB_SY);

	(void) psci_call(PSCI_CPU_OFF, 0, 0, 0);
	for (;;) {
		__builtin_arm_wfi();    /* the firmware refused: stay out of the way all the same */
	}
}

static void
psci_smp_note(const char *what, int cpu)
{
	static const char prefix[] = "\npsci: cpu ";

	for (const char *c = prefix; *c; c++) {
		loader_log_putc(*c);
	}
	loader_log_putc((char)('0' + cpu));
	for (const char *c = what; *c; c++) {
		loader_log_putc(*c);
	}
}

/* Tell every core but this one to switch itself off (psci_smp_stop_here() is where they hear it). */
static void
psci_smp_stop_rest(void)
{
	int me = cpu_number(), max_cpu = ml_get_max_cpu_number();

	os_atomic_store(&psci_smp_stopping, true, release);
	os_atomic_store(&psci_idle_limit, (uint32_t)PSCI_DEPTH_CORE, release);
	__builtin_arm_dsb(DSB_SY);
	for (int cpu = 0; cpu <= max_cpu; cpu++) {
		cpu_data_t *cdp = cpu_datap(cpu);

		if (cpu != me && cdp != NULL && (cpu == master_cpu || (psci_smp_started & (1u << cpu)))) {
			gic_v3_irq_signal_stop(cdp->cpu_phys_id);
		}
	}
	/* for those that wait with their interrupts off (wait_while_mp_kdp_trap(), after a panic) */
	__builtin_arm_sev();
}

/*
 * The system is going back to the boot loader (loader_return()). Returns on the boot processor
 * only, once the other cores are off -- or have been given up on. On any other processor it
 * does not return: that one hands the job to the boot processor, which the loader's side of
 * the return belongs to, and switches itself off like the rest.
 */
void
psci_smp_stop_others(void)
{
	int me, max_cpu;
	uint64_t now, deadline;

	if (psci_smp_started == 0) {
		return;                 /* there is only this one */
	}
	__builtin_arm_wsr("DAIFSet", DAIFSC_ALL);
	me = cpu_number();
	max_cpu = ml_get_max_cpu_number();
	if (!os_atomic_cmpxchg(&psci_smp_stop_owner, -1, me, acq_rel) && psci_smp_stop_owner != me && me != master_cpu) {
		psci_smp_cpu_off();     /* another processor is at it already */
	}

	if (me != master_cpu) {
		/*
		 * Nobody is stopped before the boot processor has answered: a core that is switched
		 * off while it holds a lock the boot processor is waiting for would take the return
		 * with it.
		 */
		psci_smp_note(" ends the system: the return to the boot loader is the boot processor's to make\n", me);
		os_atomic_store(&psci_smp_boot_wanted, true, release);
		__builtin_arm_dsb(DSB_SY);
		gic_v3_irq_signal_stop(cpu_datap(master_cpu)->cpu_phys_id);
		__builtin_arm_sev();
		now = mach_absolute_time();
		nanoseconds_to_absolutetime(PSCI_SMP_STOP_SECONDS * NSEC_PER_SEC, &deadline);
		deadline += now;
		while (!os_atomic_load(&psci_smp_stopping, acquire) && now < deadline) {
			now = mach_absolute_time();
		}
		if (!os_atomic_load(&psci_smp_stopping, acquire)) {
			/*
			 * It does not hear (stuck with its interrupts off). There is no return without
			 * it; a loader that watches from its own core will find the kernel silent and
			 * take the log as it is, and so this goes into the log.
			 */
			psci_smp_note(" cannot return to the boot loader and the boot processor does not answer: all cores stop here\n", me);
			psci_smp_stop_rest();
		}
		psci_smp_cpu_off();
	}

	psci_smp_stop_rest();
	now = mach_absolute_time();
	nanoseconds_to_absolutetime(PSCI_SMP_STOP_SECONDS * NSEC_PER_SEC, &deadline);
	deadline += now;
	for (int cpu = 0; cpu <= max_cpu; cpu++) {
		cpu_data_t *cdp = cpu_datap(cpu);

		if (cpu == me || cdp == NULL || !(psci_smp_started & (1u << cpu))) {
			continue;
		}
		while (now < deadline) {
			if (os_atomic_load(&psci_smp_cpu_stage[cpu], acquire) == PSCI_SMP_CPU_OFF) {
				/* it has said it is going; the firmware knows when it has gone (if it can tell at all) */
				int64_t state = psci_call(PSCI_AFFINITY_INFO, cdp->cpu_phys_id, 0, 0);

				if (state == PSCI_AFFINITY_OFF || state < 0) {
					break;
				}
			}
			now = mach_absolute_time();
		}
		if (os_atomic_load(&psci_smp_cpu_stage[cpu], acquire) != PSCI_SMP_CPU_OFF &&
		    psci_call(PSCI_AFFINITY_INFO, cdp->cpu_phys_id, 0, 0) != PSCI_AFFINITY_OFF) {
			psci_smp_note(" did not stop: it is left running\n", cpu);
			annibale_stuck_cpu_dump("psci_stop", 1u << cpu, false);
		}
	}
}

/*
 * Lockless memory-only diagnostic dump of CPUs that stopped answering interrupts
 * (called from DebuggerXCallEnter or psci_smp_stop_others). Uses loader_log_line()
 * so output reaches the loader/panic log without acquiring printf/console locks.
 */
void
annibale_stuck_cpu_dump(const char *who, uint32_t mask, bool poke)
{
	const uint64_t frq = __builtin_arm_rsr64("CNTFRQ_EL0");
	uint32_t irq0[MAX_CPUS] = { 0 };
	kern_return_t poked[MAX_CPUS] = { 0 };
	char line[256];

	if (poke) {
		for (int cpu = 0; cpu < MAX_CPUS; cpu++) {
			cpu_data_t *cdp = (mask & (1u << cpu)) ? cpu_datap(cpu) : NULL;
			if (cdp != NULL) {
				irq0[cpu] = (uint32_t)os_atomic_load(&cdp->cpu_stat.irq_ex_cnt, relaxed);
				poked[cpu] = cpu_signal(cdp, SIGPnop, NULL, NULL);
			}
		}
		delay(20000);
	}
	const uint64_t now = __builtin_arm_rsr64("CNTVCT_EL0");
	snprintf(line, sizeof(line), "annibale-stuck: %s: mask=%#x from cpu%d\n",
	    who ? who : "?", mask, cpu_number());
	loader_log_line(line);

	for (int cpu = 0; cpu < MAX_CPUS; cpu++) {
		cpu_data_t *cdp = (mask & (1u << cpu)) ? cpu_datap(cpu) : NULL;
		if (cdp == NULL) {
			continue;
		}
		const struct annibale_cpu_crumb *cr = &annibale_cpu_crumbs[cpu];
		const uint32_t irqs = (uint32_t)os_atomic_load(&cdp->cpu_stat.irq_ex_cnt, relaxed);
		const arm_saved_state_t *st = (const arm_saved_state_t *)cdp->cpu_int_state;
		const struct annibale_stuck_view v = {
			.idle_in = cr->idle_in, .idle_out = cr->idle_out,
			.irq_in = cr->irq_in, .irq_out = cr->irq_out,
			.in_irq = st != NULL,
			.poked = poke && poked[cpu] == KERN_SUCCESS,
			.poke_irqs = irqs - irq0[cpu],
		};
		const int32_t affinity = (int32_t)psci_call(PSCI_AFFINITY_INFO, cdp->cpu_phys_id, 0, 0);
		snprintf(line, sizeof(line),
		    "annibale-stuck: cpu%d verdict=%s idle_state=%#x idle_in=%lldus idle_out=%lldus psci=%d "
		    "affinity=%d sig=%#x ast=%#x\n",
		    cpu, annibale_stuck_verdict_name(annibale_stuck_verdict(&v)), cr->idle_state,
		    annibale_stuck_ago_us(now, v.idle_in, frq),
		    v.idle_out >= v.idle_in ? annibale_stuck_ago_us(now, v.idle_out, frq) : -1LL,
		    cr->idle_ret, affinity, (unsigned)cdp->cpu_signal, (unsigned)cdp->cpu_pending_ast);
		loader_log_line(line);

		uint64_t irq_pc = 0, irq_lr = 0;
		uint32_t irq_cpsr = 0;
		if (st != NULL && ml_validate_nofault((vm_offset_t)st, sizeof(*st))) {
			irq_pc = (uint64_t)VM_KERNEL_UNSLIDE(get_saved_state_pc(st));
			irq_lr = (uint64_t)VM_KERNEL_UNSLIDE(get_saved_state_lr(st));
			irq_cpsr = get_saved_state_cpsr(st);
		}
		snprintf(line, sizeof(line),
		    "annibale-stuck: cpu%d irq=%u ipi=%llu timer=%llu irq_in=%lldus irq_out=%lldus "
		    "in_irq=%#llx/%#llx/%#x\n",
		    cpu, irqs, cdp->cpu_stat.ipi_cnt, cdp->cpu_stat.timer_cnt,
		    annibale_stuck_ago_us(now, v.irq_in, frq),
		    v.irq_out >= v.irq_in ? annibale_stuck_ago_us(now, v.irq_out, frq) : -1LL,
		    (unsigned long long)irq_pc, (unsigned long long)irq_lr, irq_cpsr);
		loader_log_line(line);

		thread_t t = cdp->cpu_active_thread;
		if (t != THREAD_NULL && ml_validate_nofault((vm_offset_t)t, sizeof(*t))) {
			char comm[32] = "?";
			int pid = -1;
			task_t task = get_threadtask(t);
			if (task != TASK_NULL && ml_validate_nofault((vm_offset_t)task, sizeof(*task))) {
				pid = task_pid(task);
				void *proc = get_bsdtask_info(task);
				if (proc != NULL && ml_nofault_copy((vm_offset_t)proc_name_address(proc),
				    (vm_offset_t)comm, sizeof(comm) - 1u) != sizeof(comm) - 1u) {
					strlcpy(comm, "?", sizeof(comm));
				}
				comm[sizeof(comm) - 1u] = '\0';
			}
			snprintf(line, sizeof(line),
			    "annibale-stuck: cpu%d thread tid=%llu proc=%s pid=%d state=%#x pri=%d preempt=%u\n",
			    cpu, (unsigned long long)thread_tid(t), comm, pid, (unsigned)t->state,
			    t->sched_pri, (unsigned)t->machine.preemption_count);
			loader_log_line(line);
		}
	}
}

/*
 * Whether every other CPU that was started is confirmed off, using the same test as the
 * stop-timeout note above: a core is left running when its stage is not OFF and PSCI cannot
 * report it OFF. The lockless apps-SMMU reclaim in loader_return() assumes the others stopped;
 * on stop-timeout that assumption fails, so the caller gates the reclaim on this and retains
 * resources instead of racing a core that may still access the SMMU. Single-core: nothing to stop.
 */
bool
psci_smp_others_stopped(void)
{
	if (psci_smp_started == 0) {
		return true;
	}
	int me = cpu_number();
	int max_cpu = ml_get_max_cpu_number();
	for (int cpu = 0; cpu <= max_cpu; cpu++) {
		cpu_data_t *cdp = cpu_datap(cpu);
		if (cpu == me || cdp == NULL || !(psci_smp_started & (1u << cpu))) {
			continue;
		}
		if (os_atomic_load(&psci_smp_cpu_stage[cpu], acquire) != PSCI_SMP_CPU_OFF &&
		    psci_call(PSCI_AFFINITY_INFO, cdp->cpu_phys_id, 0, 0) != PSCI_AFFINITY_OFF) {
			return false;
		}
	}
	return true;
}

/*
 * Where a processor learns that the system is ending: the interrupt psci_smp_stop_rest() sends,
 * and the loop in which the processors wait while another one panics (they have their
 * interrupts off there). Comes back if there is nothing of the kind going on.
 */
void
psci_smp_stop_here(void)
{
	if (psci_smp_started == 0) {
		return;
	}
	if (cpu_number() != master_cpu) {
		if (os_atomic_load(&psci_smp_stopping, acquire)) {
			psci_smp_cpu_off();
		}
		return;
	}
	if (os_atomic_load(&psci_smp_boot_wanted, acquire) && !psci_smp_boot_busy) {
		psci_smp_boot_busy = true;
		loader_return();        /* stops the rest (psci_smp_stop_others()); back only if no loader listens */
		for (;;) {
			__builtin_arm_wfi();
		}
	}
}


/*
 * For kern.annibale.cpus: whether processors may idle, and per processor the signal word (bit 31,
 * SIGPdisabled, keeps cpu_idle() from waiting in WFI: the core then spins in its idle loop) and the
 * interrupt, IPI, timer and WFE counts, which two readings a few seconds apart turn into rates.
 */
int
psci_smp_report(char *buf, size_t size)
{
	extern boolean_t idle_enable;
	size_t n = (size_t)snprintf(buf, size,
	    "idle_enable %d psci_idle %d stat_residency_feat %d stat_count_feat %d\n",
	    idle_enable, psci_smp_idle_depth(), psci_stat_residency_feat, psci_stat_count_feat);

	for (unsigned int cpu = 0; cpu <= (unsigned int)ml_get_max_cpu_number() && n < size; cpu++) {
		cpu_data_t *cdp = cpu_datap(cpu);

		if (cdp == NULL) {
			continue;
		}
		uint32_t kinds[GIC_SIGNAL_KINDS];
		uint64_t c4_ns;

		gic_v3_signal_kinds((int)cpu, kinds);
		absolutetime_to_nanoseconds(os_atomic_load(&psci_c4_ticks[cpu], relaxed), &c4_ns);
		n += (size_t)snprintf(buf + n, size - n, "cpu %u phys %#llx signal %#x flags %#x irq %llu ipi %llu "
		    "timer %llu wfe %llu c4 %llu c4_err %llu cl5 %llu cl5_denied %llu cl5_err %llu ss3 %llu ss3_denied %llu "
		    "c4_call_us %llu; "
		    "ipi kinds nop %u maint %u xcall %u ast %u debug %u kppet %u imm %u "
		    "tlocal %u deferred %u\n", cpu, (unsigned long long)cdp->cpu_phys_id, (unsigned)cdp->cpu_signal,
		    (unsigned)os_atomic_load(&cdp->cpu_flags, relaxed), cdp->cpu_stat.irq_ex_cnt,
		    cdp->cpu_stat.ipi_cnt, cdp->cpu_stat.timer_cnt, cdp->wfe_count,
		    psci_c4_count[cpu], psci_c4_err_count[cpu], psci_cl5_count[cpu], psci_cl5_denied_count[cpu],
		    psci_cl5_err_count[cpu], psci_ss3_count[cpu], psci_ss3_denied_count[cpu],
		    (unsigned long long)(c4_ns / NSEC_PER_USEC), kinds[GIC_SIGNAL_KINDS - 1],
		    kinds[0], kinds[2], kinds[3], kinds[4], kinds[8], kinds[9], kinds[10], kinds[11]);
	}
	return (int)(n < size ? n : size);
}
/*
 * kern.annibale.prof, read: the interrupt samples of all processors (gic_v3_irq.c) merged by
 * (pid, pc, lr, two return addresses above a kernel sample). First the samples per pid, user and
 * kernel apart (pid -2 is the idle threads, 0 the kernel's own), then the PROF_TOP most frequent
 * places: "count pid u|k pc lr up0 up1" (0 where a user sample or the walk has none).
 */
#define PROF_TOP        1024
#define PROF_PIDS       48

int
psci_smp_prof_report(char *buf, size_t size)
{
	unsigned int cpus = (unsigned int)ml_get_max_cpu_number() + 1;
	size_t capacity = (size_t)cpus * GIC_PROF_TABLE * 2;     /* open addressing, at most half full */
	struct gic_prof_slot *merged = kalloc_data(capacity * sizeof(*merged), Z_WAITOK | Z_ZERO);
	struct gic_prof_slot *table = kalloc_data(GIC_PROF_TABLE * sizeof(*table), Z_WAITOK);
	struct { int32_t pid; uint32_t user, kernel; } pids[PROF_PIDS];
	unsigned int distinct = 0, npids = 0;
	uint64_t total = 0, lost = 0;
	size_t n = 0;

	if (merged == NULL || table == NULL) {
		n = (size_t)snprintf(buf, size, "no memory for the report\n");
		goto out;
	}
	bzero(pids, sizeof(pids));
	for (unsigned int cpu = 0; cpu < cpus; cpu++) {
		uint32_t cpu_lost;

		gic_v3_prof_table((int)cpu, table, &cpu_lost);
		lost += cpu_lost;
		for (unsigned int i = 0; i < GIC_PROF_TABLE; i++) {
			struct gic_prof_slot *slot = &table[i];
			unsigned int j, k;

			if (slot->count == 0) {
				continue;
			}
			total += slot->count;
			for (k = 0; k < npids && pids[k].pid != slot->pid; k++) {
			}
			if (k == npids && npids < PROF_PIDS) {
				pids[npids++].pid = slot->pid;
			}
			if (k < npids) {
				*(slot->user ? &pids[k].user : &pids[k].kernel) += slot->count;
			}
			j = (unsigned int)(((slot->pc >> 2) ^ ((slot->lr >> 2) * 0x9e3779b1u) ^ (slot->up[0] >> 2) ^ (uint32_t)slot->pid) % capacity);
			while (merged[j].count != 0 &&
			    (merged[j].pid != slot->pid || merged[j].pc != slot->pc || merged[j].lr != slot->lr ||
			    merged[j].up[0] != slot->up[0] || merged[j].up[1] != slot->up[1])) {
				j = (unsigned int)((j + 1) % capacity);
			}
			if (merged[j].count == 0) {
				merged[j] = *slot;
				distinct++;
			} else {
				merged[j].count += slot->count;
			}
		}
	}
	n = (size_t)snprintf(buf, size, "samples %llu lost %llu distinct %u\n", total, lost, distinct);
	for (unsigned int k = 0; k < npids && n < size; k++) {
		n += (size_t)snprintf(buf + n, size - n, "pid %d user %u kernel %u\n", pids[k].pid, pids[k].user,
		    pids[k].kernel);
	}
	for (unsigned int top = 0; top < PROF_TOP && n < size; top++) {
		size_t best = capacity;

		for (size_t j = 0; j < capacity; j++) {
			if (merged[j].count != 0 && (best == capacity || merged[j].count > merged[best].count)) {
				best = j;
			}
		}
		if (best == capacity) {
			break;
		}
		n += (size_t)snprintf(buf + n, size - n, "%u %d %c %llx %llx %llx %llx\n", merged[best].count, merged[best].pid,
		    merged[best].user ? 'u' : 'k', merged[best].pc, merged[best].lr, merged[best].up[0], merged[best].up[1]);
		merged[best].count = 0;
	}
out:
	if (merged != NULL) {
		kfree_data(merged, capacity * sizeof(*merged));
	}
	if (table != NULL) {
		kfree_data(table, GIC_PROF_TABLE * sizeof(*table));
	}
	return (int)(n < size ? n : size);
}
#endif /* defined(GENERIC_PSCI_SMP) */
