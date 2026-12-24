#!/usr/bin/env python3
"""Host ASan+UBSan unit tests for the idle states of psci_smp.c: C4, both clusters' CL5 and SS3."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PSCI_C = ROOT / "xnu/files/osfmk/arm64/psci_smp.c"

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_CPUS 8
#define NSEC_PER_USEC 1000ULL
#define NSEC_PER_MSEC 1000000ULL
#define NSEC_PER_SEC  1000000000ULL
#define kSuccess 0
#define KERN_SUCCESS 0
#define KERN_INVALID_ARGUMENT 4
#define KERN_NOT_SUPPORTED 46
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define GIC_SIGNAL_KINDS 13
#define relaxed __ATOMIC_RELAXED
#define acquire __ATOMIC_ACQUIRE
#define release __ATOMIC_RELEASE
#define acq_rel __ATOMIC_ACQ_REL

typedef int boolean_t;
typedef void *DTEntry;

#define os_atomic_load(p, mo)       __atomic_load_n((p), (mo))
#define os_atomic_store(p, v, mo)   __atomic_store_n((p), (v), (mo))
#define os_atomic_xchg(p, v, mo)    __atomic_exchange_n((p), (v), (mo))

struct cpu_stat { uint64_t irq_ex_cnt, ipi_cnt, timer_cnt; };
typedef struct {
    uint32_t cpu_phys_id;
    uint32_t cpu_signal;
    uint32_t cpu_flags;
    uint64_t rtcPop;
    uint64_t cpu_idle_pop;
    uint64_t wfe_count;
    struct cpu_stat cpu_stat;
} cpu_data_t;

static cpu_data_t g_cpus[MAX_CPUS];
static int g_cur_cpu = 0;
static uint64_t g_now = 10000000ULL, g_tick;
static uint32_t g_psci_idle_arg = 0;
static int64_t g_psci_ver = 0x00010001LL;
static int64_t g_psci_feat = 0x3LL;
static int64_t g_psci_mode_feat = 0;
static unsigned g_stat_queries;
static int64_t g_psci_set_mode_ret = 0;
static int64_t g_psci_suspend_ret = 0;
static uint64_t g_suspend_elapsed;
static int64_t (*g_suspend_hook)(uint64_t power_state);
static unsigned g_wfi_calls = 0;
static unsigned g_suspend_calls = 0;
static unsigned g_set_mode_calls = 0;
static uint64_t g_last_suspend_mode = 999;
static uint64_t g_last_power_state = 0;
static uint64_t g_last_entry = 999;
static uint64_t g_last_ctx = 999;
boolean_t idle_enable = 1;

static cpu_data_t *current_cpu_datap(void) { return &g_cpus[g_cur_cpu]; }
static cpu_data_t *cpu_datap(int cpu) { return (cpu >= 0 && cpu < 4) ? &g_cpus[cpu] : NULL; }
static int cpu_number(void) { return g_cur_cpu; }
static int ml_get_max_cpu_number(void) { return 3; }
static uint64_t mach_absolute_time(void) { return g_now += g_tick; }
static bool g_pending;
static bool cpu_interrupt_is_pending(void) { return g_pending; }
static uint64_t g_pops[4];
static unsigned g_pop_n;
static bool g_timer_pending;
int setPop(uint64_t time) { assert(g_pop_n < 4); g_pops[g_pop_n++] = time; g_cpus[g_cur_cpu].rtcPop = time; return 0; }
static bool ml_get_timer_pending(void) { return g_timer_pending; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *res) { *res = ns; } /* 1 tick = 1 ns in test */
static void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *res) { *res = ticks; }
static int SecureDTLookupEntry(void *b, const char *p, DTEntry *e) { (void)b; (void)p; *e = NULL; return 1; }
static int SecureDTGetProperty(DTEntry e, const char *n, void const **v, unsigned *s) { (void)e; (void)n; (void)v; (void)s; return 1; }
static bool PE_parse_boot_argn(const char *k, void *v, unsigned s) {
    assert(strcmp(k, "psci_idle") == 0 && s == sizeof(uint32_t));
    if (g_psci_idle_arg != ~0u) *(uint32_t *)v = g_psci_idle_arg;
    return g_psci_idle_arg != ~0u;
}
static void gic_v3_signal_kinds(int cpu, uint32_t kinds[GIC_SIGNAL_KINDS]) {
    (void)cpu;
    memset(kinds, 0, sizeof(uint32_t) * GIC_SIGNAL_KINDS);
}

#define __builtin_arm_wfi() do { g_wfi_calls++; } while (0)
static uint64_t g_waits;        /* the interrupt that waits for the first processor back */
#define __builtin_arm_rsr64(name) (strcmp(name, "CNTVCT_EL0") == 0 ? g_now : (assert(strcmp(name, "ICC_HPPIR1_EL1") == 0), g_waits))
#define scnprintf snprintf

__STUCK_HEADER__

/* The chip's sleep: what the drivers say to it, and the boot loader's core that is told. */
static bool g_may = true, g_loader_may;
static unsigned g_asked_may, g_woken, g_loader_told;
static bool g_soon;
static bool may_sleep(bool *soon) { g_asked_may++; assert(!g_loader_may && !*soon); *soon = g_soon; return g_may; }
static void woken(void) { g_woken++; }
static void loader_live_let_system_sleep(bool may) { assert(may != g_loader_may); g_loader_may = may; g_loader_told++; }

__PSCI_DEFINES__
enum { PSCI_DEPTH_WFI, PSCI_DEPTH_CORE, PSCI_DEPTH_CLUSTER, PSCI_DEPTH_SYSTEM };
int psci_smp_idle_depth(void);
int psci_smp_set_idle(int depth);

uint32_t psci_smp_hvc;
__PSCI_STATE__

static int64_t psci_call(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3) {
    assert(fn != PSCI_STAT_RESIDENCY && fn != PSCI_STAT_COUNT);
    if (fn == PSCI_VERSION) return g_psci_ver;
    if (fn == PSCI_FEATURES && (a1 == PSCI_STAT_RESIDENCY || a1 == PSCI_STAT_COUNT)) {
        assert(a2 == 0 && a3 == 0);
        g_stat_queries++;
        return a1 == PSCI_STAT_RESIDENCY ? 0 : -1;
    }
    if (fn == PSCI_FEATURES && a1 == PSCI_CPU_SUSPEND) return g_psci_feat;
    if (fn == PSCI_FEATURES && a1 == PSCI_SET_SUSPEND_MODE) return g_psci_mode_feat;
    if (fn == PSCI_SET_SUSPEND_MODE) {
        g_set_mode_calls++;
        g_last_suspend_mode = a1;
        return g_psci_set_mode_ret;
    }
    if (fn == PSCI_CPU_SUSPEND) {
        g_suspend_calls++;
        g_last_power_state = a1;
        g_last_entry = a2;
        g_last_ctx = a3;
        if (g_suspend_hook) return g_suspend_hook(a1);
        g_now += g_suspend_elapsed;
        return g_psci_suspend_ret;
    }
    return -1;
}

static bool psci_smp_stopping, psci_smp_boot_wanted;
__PSCI_FUNCS__

static void reset_state(void) {
    psci_idle_possible = psci_osi = false;
    psci_idle_depth = PSCI_DEPTH_WFI;
    psci_idle_limit = PSCI_DEPTH_SYSTEM;
    psci_stat_residency_feat = psci_stat_count_feat = -1;
    psci_sleep_lock = psci_asleep = 0;
#define CLEAR(x) memset(x, 0, sizeof(x))
    CLEAR(psci_c4_min_ticks); CLEAR(psci_wake_at); CLEAR(psci_cluster_down); CLEAR(psci_refusals);
    CLEAR(psci_cl5_short); CLEAR(psci_cl5_short_hold); CLEAR(psci_ask_again);
    CLEAR(psci_c4_count); CLEAR(psci_c4_ticks); CLEAR(psci_c4_err_count); CLEAR(psci_cl5_count);
    CLEAR(psci_cl5_denied_count); CLEAR(psci_cl5_err_count); CLEAR(psci_ss3_count); CLEAR(psci_ss3_denied_count);
    CLEAR(g_cpus); CLEAR(psci_wakers);
    psci_system_down = false;
    psci_looks = 0;
    psci_smp_let_system_sleep(may_sleep, woken);
    g_may = true; g_loader_may = false;
    g_asked_may = g_woken = g_loader_told = 0;
    g_cpus[0].cpu_phys_id = 0x10100u; /* cluster1 prime */
    g_cpus[1].cpu_phys_id = 0x10000u; /* cluster1 prime */
    g_cpus[2].cpu_phys_id = 0x00100u; /* cluster0 medium */
    g_cpus[3].cpu_phys_id = 0x00200u; /* cluster0 medium */
    g_cur_cpu = 0;
    g_now = 10000000ULL;
    g_tick = 0;
    g_pending = false;
    g_suspend_elapsed = 0;
    g_wfi_calls = g_suspend_calls = g_set_mode_calls = g_stat_queries = 0;
    g_last_suspend_mode = 999;
    g_psci_ver = 0x00010001LL;
    g_psci_feat = 0x3LL;
    g_psci_mode_feat = g_psci_set_mode_ret = g_psci_suspend_ret = 0;
    g_suspend_hook = NULL;
}

/* One processor after the other goes to sleep, each inside the sleep of the one before. */
static struct { int cpu; uint64_t us; } g_order[4];
static unsigned g_order_n, g_order_at, g_asked_n;
static uint64_t g_asked[64];
static int64_t (*g_answer)(uint64_t state);

static int64_t nested(uint64_t state) {
    assert(g_asked_n < 64);
    g_asked[g_asked_n++] = state;
    int64_t answer = g_answer != NULL ? g_answer(state) : 0;
    if (answer != 0) return answer;
    if (g_order_at < g_order_n) {
        int saved = g_cur_cpu;
        unsigned at = g_order_at++;
        g_cur_cpu = g_order[at].cpu;
        g_cpus[g_cur_cpu].rtcPop = g_now + g_order[at].us * 1000ULL;
        psci_smp_cpu_idle();
        g_cur_cpu = saved;
    } else {
        g_now += g_suspend_elapsed;
    }
    return 0;
}

static void go(int64_t (*answer)(uint64_t), unsigned n, const int cpus[], const uint64_t us[]) {
    for (unsigned i = 0; i < n; i++) { g_order[i].cpu = cpus[i]; g_order[i].us = us[i]; }
    g_order_n = n; g_order_at = 1; g_asked_n = 0;
    g_answer = answer;
    g_suspend_hook = nested;
    g_cur_cpu = cpus[0];
    g_cpus[cpus[0]].rtcPop = g_now + us[0] * 1000ULL;
    psci_smp_cpu_idle();
    assert(!psci_system_down && !g_loader_may);     /* whoever is back first says so */
    assert(g_order_at == n && psci_asleep == 0 && !psci_cluster_down[0] && !psci_cluster_down[1] && psci_sleep_lock == 0);
}
#define GO(answer, ...) do { const int c_[] = { CPUS }; const uint64_t u_[] = { __VA_ARGS__ }; \
    _Static_assert(sizeof(c_) / sizeof(c_[0]) == sizeof(u_) / sizeof(u_[0]), "one time each"); \
    go(answer, sizeof(c_) / sizeof(c_[0]), c_, u_); } while (0)

static unsigned g_refuse;       /* how many of the next questions above C4 are refused */
static int64_t refuse(uint64_t state) { return state != PSCI_C4_STATE_ID && g_refuse != 0 ? (g_refuse--, 0xfffffffdLL) : 0; }
static int64_t refuse_and_interrupt(uint64_t state) { g_pending = state != PSCI_C4_STATE_ID; return g_pending ? 0xfffffffdLL : 0; }
/* a neighbour woke, found all others asleep and asks as well: the later question stands */
static int64_t overtaken(uint64_t state) {
    if (g_asked_n == 5) assert(state == PSCI_C4_STATE_ID && psci_cluster_down[1]);
    if (state != PSCI_SS3_STATE_ID) return 0;
    psci_asker[1] = psci_asker[2] = 0;
    return -3;
}
static int64_t refuse_system(uint64_t state) { return state == PSCI_SS3_STATE_ID ? -3 : 0; }
static int64_t break_cluster(uint64_t state) { return state == PSCI_CL5_STATE_ID ? -2 : 0; }

int main(void) {
    char report[4096];
    int n;

    reset_state();
    g_psci_idle_arg = ~0u;
    g_psci_ver = 2; /* PSCI 0.2 does not have PSCI_FEATURES. */
    psci_smp_init();
    assert(g_stat_queries == 0 && psci_smp_idle_depth() == PSCI_DEPTH_WFI);

    /* 1. psci_idle=0 -> always WFI, until a depth is asked for at run time, and again once it is taken back. */
    reset_state();
    g_psci_idle_arg = 0;
    psci_smp_init();
    g_cur_cpu = 2;
    g_cpus[2].rtcPop = g_now + 2000000ULL; /* 2 ms */
    psci_smp_cpu_idle();
    assert(g_suspend_calls == 0 && g_wfi_calls == 1 && g_stat_queries == 2);
    assert(psci_smp_report(report, sizeof(report)) > 0);
    assert(strstr(report, "psci_idle 0 stat_residency_feat 0 stat_count_feat -1") != NULL && g_stat_queries == 2);
    assert(psci_smp_set_idle(1) == KERN_SUCCESS && psci_smp_idle_depth() == PSCI_DEPTH_CORE);
    psci_smp_cpu_idle();
    assert(g_suspend_calls == 1 && g_wfi_calls == 1 && g_last_power_state == 0x4u);
    assert(psci_smp_set_idle(0) == KERN_SUCCESS && psci_smp_idle_depth() == PSCI_DEPTH_WFI);
    psci_smp_cpu_idle();
    assert(g_suspend_calls == 1 && g_wfi_calls == 2);
    assert(psci_smp_set_idle(4) == KERN_INVALID_ARGUMENT && psci_smp_set_idle(-1) == KERN_INVALID_ARGUMENT);

    /* 2. No CPU_SUSPEND in the firmware: WFI whatever is asked for. */
    reset_state();
    g_psci_idle_arg = 1;
    g_psci_feat = -1;
    psci_smp_init();
    g_cur_cpu = 2;
    g_cpus[2].rtcPop = g_now + 2000000ULL;
    psci_smp_cpu_idle();
    assert(g_suspend_calls == 0 && g_wfi_calls == 1);
    assert(psci_smp_set_idle(1) == KERN_NOT_SUPPORTED && psci_smp_idle_depth() == PSCI_DEPTH_WFI);

    /* 3. The core's own state: cluster0 from 560 us, cluster1 from 686 us, by the earlier of the two deadlines. */
    reset_state();
    psci_smp_init();
    g_cur_cpu = 2;
    g_cpus[2].rtcPop = g_now + 559000ULL;
    psci_smp_cpu_idle();
    assert(g_suspend_calls == 0 && g_wfi_calls == 1);
    g_cpus[2].rtcPop = g_now + 560000ULL;
    g_suspend_elapsed = 270000;
    psci_smp_cpu_idle();
    assert(g_suspend_calls == 1 && g_wfi_calls == 1);
    assert(g_last_power_state == 0x4u && g_last_entry == 0 && g_last_ctx == 0);
    assert(psci_c4_count[2] == 1 && psci_c4_err_count[2] == 0 && psci_c4_ticks[2] == 270000);
    g_cpus[2].rtcPop = g_now + 2000000ULL;
    g_cpus[2].cpu_idle_pop = g_now + 400000ULL;
    psci_smp_cpu_idle();
    assert(g_suspend_calls == 1 && g_wfi_calls == 2);
    g_cpus[2].cpu_idle_pop = 0;
    g_cur_cpu = 0;
    g_cpus[0].rtcPop = g_now + 685000ULL;
    psci_smp_cpu_idle();
    assert(g_suspend_calls == 1 && g_wfi_calls == 3);
    g_cpus[0].rtcPop = g_now + 686000ULL;
    g_suspend_elapsed = 500000;
    psci_smp_cpu_idle();
    assert(g_suspend_calls == 2 && g_wfi_calls == 3 && psci_c4_count[0] == 1);
    n = psci_smp_report(report, sizeof(report));
    assert(n > 0 && strstr(report, "psci_idle 1 ") != NULL);
    assert(strstr(report, "c4 1 c4_err 0 cl5 0 cl5_denied 0 cl5_err 0 ss3 0 ss3_denied 0 c4_call_us 500;") != NULL);

    /* 4. An error of the core's own state ends its use for good. */
    g_psci_suspend_ret = -2; /* invalid parameters */
    g_cpus[0].rtcPop = g_now + 5000000ULL;
    psci_smp_cpu_idle();
    assert(g_suspend_calls == 3 && g_wfi_calls == 4 && psci_c4_err_count[0] == 1 && psci_c4_ticks[0] == 500000);
    assert(psci_smp_idle_depth() == PSCI_DEPTH_WFI);
    psci_smp_cpu_idle();
    assert(g_suspend_calls == 3 && g_wfi_calls == 5);
    n = psci_smp_report(report, sizeof(report));
    assert(n > 0 && strstr(report, "psci_idle 0") != NULL && strstr(report, "c4 1 c4_err 1") != NULL);

    /* 5. The levels above need the firmware's OS-initiated mode; without it the depth stays at the core. */
    reset_state();
    g_psci_idle_arg = 3; g_psci_feat = 0x2LL; /* osi=0 */
    psci_smp_init();
    assert(g_set_mode_calls == 0 && psci_smp_idle_depth() == PSCI_DEPTH_CORE);
    reset_state();
    g_psci_mode_feat = -1;
    psci_smp_init();
    assert(g_set_mode_calls == 0 && psci_smp_idle_depth() == PSCI_DEPTH_CORE);
    reset_state();
    g_psci_set_mode_ret = 0xfffffffdLL; /* zero-extended w0 (-3) */
    psci_smp_init();
    assert(g_set_mode_calls == 1 && g_last_suspend_mode == PSCI_SUSPEND_MODE_OSI);
    assert(psci_smp_idle_depth() == PSCI_DEPTH_CORE);
    reset_state();
    g_psci_idle_arg = 9;
    psci_smp_init();
    assert(psci_smp_idle_depth() == PSCI_DEPTH_SYSTEM);

    /* 6. The last core of either cluster asks for the cluster, if every timer in it leaves 9144 us. */
    reset_state();
    g_psci_idle_arg = ~0u; /* the default */
    psci_smp_init();
    assert(g_set_mode_calls == 1 && psci_smp_idle_depth() == PSCI_DEPTH_SYSTEM);
    assert(psci_smp_set_idle(2) == KERN_SUCCESS);
#define CPUS 0
    GO(NULL, 20000);
    assert(g_asked_n == 1 && g_asked[0] == 0x4u);
#undef CPUS
#define CPUS 0, 1
    GO(NULL, 9143, 20000);
    assert(g_asked[1] == 0x4u);
    GO(NULL, 20000, 9143);
    assert(g_asked[1] == 0x4u && psci_cl5_count[1] == 0);
    GO(NULL, 20000, 9144);
    assert(g_asked_n == 2 && g_asked[0] == 0x4u && g_asked[1] == 0x01000054u && psci_cl5_count[1] == 1);
#undef CPUS
#define CPUS 2, 3
    GO(NULL, 20000, 20000);
    assert(g_asked_n == 2 && g_asked[0] == 0x4u && g_asked[1] == 0x01000054u && psci_cl5_count[3] == 1);
#undef CPUS
#define CPUS 0, 2
    GO(NULL, 20000, 20000);
    assert(g_asked[0] == 0x4u && g_asked[1] == 0x4u);
#undef CPUS
    /* at the depth of a cluster nobody asks for the system */
#define CPUS 0, 1, 2, 3
    GO(NULL, 90000, 90000, 90000, 90000);
    assert(g_asked_n == 4 && g_asked[1] == 0x01000054u && g_asked[3] == 0x01000054u);

    /* 7. The whole complex: only the last of all, over a cluster that is down, with 10150 us for everybody. */
    assert(psci_smp_set_idle(3) == KERN_SUCCESS);
    GO(NULL, 90000, 90000, 90000, 90000);
    assert(g_asked_n == 4 && g_asked[1] == 0x01000054u && g_asked[2] == 0x4u && g_asked[3] == 0x0200c354u);
    assert(psci_ss3_count[3] == 1 && g_asked_may == 1 && g_woken == 1 && g_loader_told == 2);
    GO(NULL, 90000, 10149, 90000, 90000);
    assert(g_asked[3] == 0x01000054u);
    GO(NULL, 90000, 10150, 90000, 90000);
    assert(g_asked[3] == 0x0200c354u);
    GO(NULL, 90000, 9000, 90000, 90000);    /* the other cluster stayed up */
    assert(g_asked[1] == 0x4u && g_asked[3] == 0x01000054u && g_asked_may == 2 && g_woken == 2);
    /* a driver is at work: the cluster goes, the rest stays; nobody is told that it is over */
    g_may = false;
    GO(NULL, 90000, 90000, 90000, 90000);
    assert(g_asked[3] == 0x01000054u && g_asked_may == 3 && g_woken == 2 && g_loader_told == 4);
    /* ... for a few milliseconds more: the last processor sleeps alone and looks again, ever more rarely, and its timer
     * is put back unless the look is what woke it; nothing is changed if it wakes soon anyway */
    g_soon = true;
    for (unsigned look = 0; look < 5; look++) {
        g_pop_n = 0;
        GO(NULL, 90000, 90000, 90000, 90000);
        assert(g_asked_n == 4 && g_asked[3] == 0x4u && g_pop_n == 2 && g_loader_told == 4);
        assert(g_pops[1] - g_pops[0] == (90000ULL - (3000u << (look < 3 ? look : 3))) * 1000);
    }
    g_pop_n = 0; g_timer_pending = true;
    GO(NULL, 90000, 90000, 90000, 90000);
    assert(g_pop_n == 1); g_timer_pending = false; g_pop_n = 0;
    GO(NULL, 90000, 90000, 90000, 20000);
    assert(g_asked[3] == 0x01000054u && g_pop_n == 0);
    g_may = true; g_soon = false;
    GO(NULL, 90000, 90000, 90000, 90000);
    assert(g_asked[3] == 0x0200c354u && psci_looks == 0);
    g_asked_may = 3; g_woken = 2; g_loader_told = 4;
    psci_ss3_count[3]--;
    psci_smp_let_system_sleep(NULL, NULL);  /* before the drivers have answered for themselves */
    GO(NULL, 90000, 90000, 90000, 90000);
    assert(g_asked[3] == 0x01000054u && g_loader_told == 4);
    psci_smp_let_system_sleep(may_sleep, woken);
#undef CPUS
#define CPUS 0, 2, 3, 1
    GO(NULL, 90000, 90000, 90000, 90000);   /* and in the other order */
    assert(g_asked[2] == 0x01000054u && g_asked[3] == 0x0200c354u && psci_ss3_count[1] == 1);

#undef CPUS
    /*
     * The boot loader keeps a core of cluster 0. If that is awake cluster 0 is refused, and the last processor of the
     * kernel, in cluster 1, still lets the loader's core ask for the system once it is done.
     */
#define CPUS 2, 3, 0, 1
    g_loader_told = 0; g_woken = 0;
    g_tick = 1000;          /* the pauses between the questions end */
    g_refuse = 5;
    GO(refuse, 90000, 90000, 90000, 90000);
    assert(g_asked[6] == 0x4u && g_asked[g_asked_n - 1] == 0x01000054u && g_loader_told == 2 && g_woken == 1);
    g_now += 10000000ULL;
    g_tick = 0;
#undef CPUS
    /* what ended the sleeps, the sixteenth and all after it together */
#define CPUS 0, 2, 3, 1
    CLEAR(psci_wakers);
    for (g_waits = 40; g_waits < 60; g_waits++) GO(NULL, 90000, 90000, 90000, 90000);
    g_waits = 41; GO(NULL, 90000, 90000, 90000, 90000);
    g_waits = 1023; GO(NULL, 90000, 90000, 90000, 90000);   /* nothing waits */
    assert(psci_smp_wakers(report, sizeof(report)) == strlen(report));
    assert(strncmp(report, " 40:1 41:2 42:1 ", 16) == 0 && strstr(report, " 54:1 0:6") != NULL);
    g_waits = 0;

    /* 8. A system state that is refused leaves the cluster its own, and is not asked for again at once. */
    g_tick = 1000;
    g_suspend_elapsed = 9500000ULL; /* 9.5 ms: >= 9.144 ms CL5 min-residency, < 10 ms SS3 refusal holdoff */
    GO(refuse_system, 90000, 90000, 90000, 90000);
    assert(g_asked_n == 3u + 5 + 1 && g_asked[7] == 0x0200c354u && g_asked[8] == 0x01000054u);
    assert(psci_ss3_denied_count[1] == 1 && psci_refusals[2] == 1 && psci_refusals[1] == 0);
    GO(NULL, 90000, 90000, 90000, 90000);
    assert(g_asked_n == 4 && g_asked[3] == 0x01000054u);
    g_now += 10000000ULL;
    GO(NULL, 90000, 90000, 90000, 90000);
    assert(g_asked[3] == 0x0200c354u && psci_refusals[2] == 0);
    uint64_t ss3_denied = psci_ss3_denied_count[1];
    GO(overtaken, 90000, 90000, 90000, 90000);
    assert(g_asked_n == 5 && g_asked[3] == 0x0200c354u && g_asked[4] == 0x4u);
    assert(psci_ss3_denied_count[1] == ss3_denied && psci_refusals[2] == 0 && psci_refusals[1] == 0);
#undef CPUS

    /* 9. A neighbour still on its way to sleep: asked again, without another word. */
#define CPUS 0, 1
    uint64_t denied = psci_cl5_denied_count[1], count = psci_cl5_count[1];
    g_refuse = 2;
    GO(refuse, 90000, 90000);
    assert(g_asked_n == 4 && g_asked[3] == 0x01000054u && psci_cl5_count[1] == count + 1);
    assert(psci_cl5_denied_count[1] == denied && psci_refusals[1] == 0);
    /* refused to the end: the core sleeps alone, and the cluster waits 10 ms, then 20 */
    g_suspend_elapsed = 0;
    for (unsigned round = 0; round < 2; round++) {
        g_refuse = 5;
        GO(refuse, 90000, 90000);
        assert(g_asked_n == 7 && g_asked[5] == 0x01000054u && g_asked[6] == 0x4u && psci_refusals[1] == round + 1);
        GO(NULL, 90000, 90000);
        assert(g_asked_n == 2 && g_asked[1] == 0x4u);
        g_now += (10000000ULL << round) - 1000000ULL;
        GO(NULL, 90000, 90000);
        assert(g_asked[1] == 0x4u);
        g_now += 1000000ULL;
    }
    assert(psci_cl5_denied_count[1] == denied + 2 && psci_smp_idle_depth() == PSCI_DEPTH_SYSTEM);
    g_suspend_elapsed = 10000000ULL;
    GO(NULL, 90000, 90000);
    assert(g_asked[1] == 0x01000054u && psci_refusals[1] == 0);
    /* work that arrived meanwhile ends the questions and is no refusal */
    GO(refuse_and_interrupt, 90000, 90000);
    assert(g_asked_n == 3 && g_asked[2] == 0x4u && psci_cl5_denied_count[1] == denied + 2 && psci_refusals[1] == 0);
    n = psci_smp_report(report, sizeof(report));
    assert(n > 0 && strstr(report, "psci_idle 3 ") != NULL);

    /* 10. Repeated short non-timer CL5 wakeups hold off CL5 on that cluster until residency recovers. */
    reset_state();
    g_psci_idle_arg = 3;
    psci_smp_init();
    g_suspend_elapsed = 3000000ULL; /* 3 ms < 9.144 ms CL5 min-residency */
    GO(NULL, 90000, 90000);
    assert(g_asked[1] == 0x01000054u && psci_cl5_short[1] == 1);
    /* First short wake does not hold off CL5 yet; second consecutive short wake engages 50 ms holdoff. */
    GO(NULL, 90000, 90000);
    assert(g_asked[1] == 0x01000054u && psci_cl5_short[1] == 0 && psci_cl5_short_hold[1] == 1);
    GO(NULL, 90000, 90000);
    assert(g_asked[1] == 0x4u);
    g_now += 40000000ULL; /* 40 ms: still inside 50 ms holdoff */
    GO(NULL, 90000, 90000);
    assert(g_asked[1] == 0x4u);
    g_now += 15000000ULL; /* past 50 ms: probe CL5 again; 2 more short stays double holdoff to 100 ms */
    GO(NULL, 90000, 90000);
    assert(g_asked[1] == 0x01000054u);
    GO(NULL, 90000, 90000);
    assert(g_asked[1] == 0x01000054u && psci_cl5_short_hold[1] == 2);
    GO(NULL, 90000, 90000);
    assert(g_asked[1] == 0x4u);
    g_now += 105000000ULL; /* past 100 ms: a normal >= 9.144 ms stay clears backoff */
    g_suspend_elapsed = 10000000ULL;
    GO(NULL, 90000, 90000);
    assert(g_asked[1] == 0x01000054u && psci_cl5_short[1] == 0 && psci_cl5_short_hold[1] == 0);
    GO(NULL, 90000, 90000);
    assert(g_asked[1] == 0x01000054u);

    /* 11. An error of a cluster state takes it and the one above out of use, the core's own stays. */
    GO(break_cluster, 90000, 90000);
    assert(g_asked_n == 3 && g_asked[2] == 0x4u && psci_cl5_err_count[1] == 1);
    assert(psci_smp_idle_depth() == PSCI_DEPTH_CORE);
    GO(NULL, 90000, 90000);
    assert(g_asked[1] == 0x4u);

    puts("PSCI idle states (C4, CL5 of both clusters, SS3, residency, refusals, short-wake holdoff, errors, report): PASS");
    return 0;
}
'''


def extract(src: str, begin: str, end: str) -> str:
    start = src.index(begin)
    return src[start:src.index(end, start)]


def main() -> None:
    text = PSCI_C.read_text()
    stuck_h = (ROOT / "xnu/files/osfmk/arm64/annibale_stuck_cpu.h").read_text()
    code = (HARNESS
        .replace("__STUCK_HEADER__", stuck_h)
        .replace("__PSCI_DEFINES__", extract(text, "#define PSCI_VERSION", "extern void loader_return"))
        .replace("__PSCI_STATE__", extract(text, "static bool     psci_idle_possible;", "static int64_t\npsci_call("))
        .replace("__PSCI_FUNCS__", extract(text, "static const char *\npsci_error(", "\n/* A processor other than the boot processor says")
                 + "\n" + extract(text, "int\npsci_smp_report(", "/*\n * kern.annibale.prof")))
    with tempfile.TemporaryDirectory(prefix="psci-idle-") as d:
        src = Path(d) / "test.c"
        exe = Path(d) / "test"
        src.write_text(code)
        subprocess.run([
            "clang", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            str(src), "-o", str(exe),
        ], check=True)
        subprocess.run([str(exe)], check=True, timeout=30)


if __name__ == "__main__":
    main()
