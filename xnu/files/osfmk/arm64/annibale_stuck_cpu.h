/*
 * Lockless per-CPU idle / IRQ breadcrumbs and stuck-CPU verdict policy for
 * osfmk/arm64/psci_smp.c and osfmk/arm64/sleh.c.
 * Plain inline C so host tests compile the exact same verdict and tick math.
 */
#ifndef _ARM64_ANNIBALE_STUCK_CPU_H_
#define _ARM64_ANNIBALE_STUCK_CPU_H_

#include <stdbool.h>
#include <stdint.h>

struct annibale_cpu_crumb {
	volatile uint64_t idle_in;      /* CNTVCT_EL0 at last idle/PSCI entry (0 = never) */
	volatile uint64_t idle_out;     /* CNTVCT_EL0 at last idle/PSCI exit */
	volatile uint32_t idle_state;   /* PSCI power_state (0 = WFI) */
	volatile int32_t  idle_ret;     /* PSCI return status */
	volatile uint64_t irq_in;       /* CNTVCT_EL0 at last sleh_irq entry */
	volatile uint64_t irq_out;      /* CNTVCT_EL0 at last sleh_irq exit */
} __attribute__((aligned(64)));

struct annibale_stuck_view {
	uint64_t idle_in, idle_out;
	uint64_t irq_in, irq_out;
	bool     in_irq;                /* cpu_int_state != NULL */
	bool     poked;                 /* a nop IPI was sent */
	uint32_t poke_irqs;             /* irq_ex_cnt delta after the poke */
};

enum {
	ANNIBALE_STUCK_ANSWERS = 0,     /* took the poke IPI: responds to interrupts */
	ANNIBALE_STUCK_IN_IDLE = 1,     /* inside PSCI/WFI and never returned */
	ANNIBALE_STUCK_IN_IRQ = 2,      /* inside an IRQ handler and never returned */
	ANNIBALE_STUCK_IN_THREAD = 3,   /* out of idle and IRQs, ignoring interrupts */
};

static inline int
annibale_stuck_verdict(const struct annibale_stuck_view *v)
{
	if (v->poked && v->poke_irqs != 0u) {
		return ANNIBALE_STUCK_ANSWERS;
	}
	if (v->idle_in != 0u && v->idle_out < v->idle_in) {
		return ANNIBALE_STUCK_IN_IDLE;
	}
	if (v->in_irq || (v->irq_in != 0u && v->irq_out < v->irq_in)) {
		return ANNIBALE_STUCK_IN_IRQ;
	}
	return ANNIBALE_STUCK_IN_THREAD;
}

static inline const char *
annibale_stuck_verdict_name(int verdict)
{
	static const char *const names[] = { "answers", "in-idle", "in-irq", "in-thread" };
	return (verdict >= 0 && verdict < (int)(sizeof(names) / sizeof(names[0]))) ? names[verdict] : "?";
}

/* Counter ticks THEN as microseconds before NOW at FRQ ticks/sec (-1 for never, 0 if ahead). */
static inline long long
annibale_stuck_ago_us(uint64_t now, uint64_t then, uint64_t frq)
{
	if (then == 0u) {
		return -1;
	}
	if (then >= now || frq == 0u) {
		return 0;
	}
	const uint64_t d = now - then;
	return (long long)((d / frq) * 1000000ULL + ((d % frq) * 1000000ULL) / frq);
}

#if defined(MACH_KERNEL_PRIVATE) && defined(GENERIC_PSCI_SMP)
#include <pexpert/arm64/board_config.h>
extern struct annibale_cpu_crumb annibale_cpu_crumbs[MAX_CPUS];

static inline void
annibale_irq_crumb_in(unsigned int cpu)
{
	if (cpu < MAX_CPUS) {
		annibale_cpu_crumbs[cpu].irq_in = __builtin_arm_rsr64("CNTVCT_EL0");
	}
}

static inline void
annibale_irq_crumb_out(unsigned int cpu)
{
	if (cpu < MAX_CPUS) {
		annibale_cpu_crumbs[cpu].irq_out = __builtin_arm_rsr64("CNTVCT_EL0");
	}
}
#endif /* MACH_KERNEL_PRIVATE && GENERIC_PSCI_SMP */

#endif /* _ARM64_ANNIBALE_STUCK_CPU_H_ */
