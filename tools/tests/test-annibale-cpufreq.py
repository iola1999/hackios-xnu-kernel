#!/usr/bin/env python3
"""Run annibale's SCMI governor against a fake CPUCP, fake TSENS and a fake scheduler clock on the host."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
text = (ROOT / "xnu/files/bsd/dev/annibale/annibale_cpufreq.c").read_text()
for part in ("annibale_cpufreq_frames.inc", "annibale_cpufreq_park.inc"):
    text = text.replace(f'#include "{part}"\n', (ROOT / "xnu/files/bsd/dev/annibale" / part).read_text())
block = """struct sysctl_req { int value; };
#define SYSCTL_DECL(parent)
#define SYSCTL_INT(...)
#define SYSCTL_PROC(...)
#define SYSCTL_HANDLER_ARGS (void *oidp, void *arg1, int arg2, struct sysctl_req *req)
#define EINVAL 22
static int sysctl_io_number(struct sysctl_req *r, int was, size_t n, int *out, int *changed)
{ (void)n; *changed = r->value != was; *out = r->value; return 0; }
""" + text[text.index("static uint32_t overrun_levels = 2;"):]

head = r'''
#include <assert.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uintptr_t vm_offset_t;
typedef unsigned long vm_size_t;
typedef int boolean_t, wait_result_t, kern_return_t;
typedef void *thread_t, *event_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
typedef struct { uint32_t phys_id; } ml_topology_cpu_t;
typedef struct { unsigned int num_cpus; ml_topology_cpu_t cpus[8]; } ml_topology_info_t;
#define FALSE 0
#define KERN_SUCCESS 0
#define THREAD_UNINT 0
#define THREAD_CONTINUE_NULL NULL
#define NSEC_PER_USEC 1000ULL
#define NSEC_PER_MSEC 1000000ULL
#define NSEC_PER_SEC 1000000000ULL
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define __builtin_arm_rsr64(name) 0x10100ULL
#define __builtin_arm_dsb(kind) ((void)0)
#define os_atomic_load(p, order) (*(p))
#define os_atomic_store(p, v, order) (*(p) = (v))
#define os_atomic_xchg(p, v, order) ({ __typeof__(*(p)) _old = *(p); *(p) = (v); _old; })
#define os_atomic_cmpxchg(p, e, v, order) (*(p) == (e) ? (*(p) = (v), true) : false)
#define os_atomic_inc(p, order) (++*(p))
/* The scheduler's performance-control interface, as far as annibale_cpufreq.c names it. */
#define WORK_INTERVAL_TYPE_MASK 0xf0000000u
#define WORK_INTERVAL_TYPE_COREAUDIO 0x10000000u
#define WORK_INTERVAL_TYPE_CA_RENDER_SERVER 0x20000000u
#define WORK_INTERVAL_TYPE_CA_CLIENT 0x30000000u
#define WORK_INTERVAL_TYPE_HID_DELIVERY 0x50000000u
#define WORK_INTERVAL_TYPE_FRAME_COMPOSITOR 0x80000000u
#define QUANTUM_EXPIRY 4
#define PERFCONTROL_CLASS_USER_INITIATED 5
#define SCHED_PERFCONTROL_CALLBACKS_VERSION_7 7
typedef struct perfcontrol_state *perfcontrol_state_t;
typedef struct perfcontrol_work_interval { uint32_t create_flags; uint64_t start, finish, deadline; } *perfcontrol_work_interval_t;
typedef int perfcontrol_event;
struct perfcontrol_thread_data { int perfctl_class; };
struct sched_perfcontrol_callbacks {
    unsigned long version;
    void (*work_interval_notify)(perfcontrol_state_t, perfcontrol_work_interval_t);
    void (*state_update)(perfcontrol_event, uint32_t, uint64_t, uint32_t, struct perfcontrol_thread_data *, uint64_t *);
};
static struct sched_perfcontrol_callbacks *perfcontrol_registered;
static void sched_perfcontrol_register_callbacks(struct sched_perfcontrol_callbacks *callbacks, unsigned long size) {
    (void)size; perfcontrol_registered = callbacks;
}

static const uint32_t device_khz[16] = { 1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600,
    2841600, 3072000, 3283200, 3513600, 3801600, 4089600, 4204800, 4320000 };
static uint32_t shmem[0x80], doorbell[0xc0], tsens[3][0x80];
static uint32_t version, indexing, batch, sustained_khz, descending, level_key[2];
static uint32_t get_words[2], level_gets[2];
static int32_t get_status[2];
static uint32_t sets, set_domain[256], set_key[256], deny_set, never_free;
static uint32_t cfg_mode, cap_mhz, cap_given, threads, wakeups;
static uint64_t now_ns, idle_ns[8];
static uint32_t busy_now;               /* thousandths busy of each of our cores from here on */
static uint32_t busy_of[8];             /* ... or, with busy_each set, of each by itself */
static bool busy_each;
/* From this tick of a run() on: the cores of the mask this busy, the others 50. */
typedef struct { unsigned tick; uint32_t cores, busy; } busy_step;
static busy_step busy_script;
static int32_t temp_now;                /* cluster 1, tenths; < -1000: invalid */
static unsigned ticks, stop_after, run_length;
static jmp_buf out_of_thread;
static thread_continue_t thread_fn;
static ml_topology_info_t topology = { 2, { { 0x10100 }, { 0x10000 } } };

#define LINES 64
static char lines[LINES][512];
static unsigned nlines;
#define last_line lines[(nlines - 1) % LINES]

static bool disable_serial_output, disable_kprintf_output;
static void annibale_tl(const char *format, ...) { (void)format; }
static void loader_log_line(const char *line)
{
    snprintf(lines[nlines++ % LINES], sizeof(lines[0]), "%s", line);
}
static int printf_stub(const char *format, ...)
{
    va_list list;
    va_start(list, format);
    vsnprintf(lines[nlines++ % LINES], sizeof(lines[0]), format, list);
    va_end(list);
    return 0;
}
#define printf printf_stub
static const ml_topology_info_t *ml_get_topology_info(void) { return &topology; }
static boolean_t ml_set_interrupts_enabled(boolean_t on) { (void)on; return 1; }
static uint64_t mach_absolute_time(void) { return now_ns++; }
static void absolutetime_to_nanoseconds(uint64_t a, uint64_t *n) { *n = a; }
static void nanoseconds_to_absolutetime(uint64_t n, uint64_t *a) { *a = n; }
static void thread_deallocate(thread_t t) { (void)t; }
static kern_return_t kernel_thread_start(thread_continue_t f, void *arg, thread_t *t) { (void)arg; thread_fn = f; *t = 0; threads++; return 0; }
static void thread_wakeup(event_t e) { (void)e; wakeups++; }
static uint32_t off_tick;     /* what the governor last asked for with the panel off */
static uint64_t annibale_rest_deadline(uint32_t ms, uint32_t off_ms) { assert(ms == 50 && (off_ms == 50 || off_ms == 1000)); off_tick = off_ms; return now_ns + ms * 1000000ULL; }
static wait_result_t assert_wait_deadline(event_t e, int i, uint64_t deadline) { (void)e; (void)i; assert(deadline > now_ns); return 0; }
static bool ml_cpu_idle_time(int cpu, uint64_t *idle) { *idle = idle_ns[cpu]; return true; }
/* (no frame of the tests lasts long enough for the call that raises its clock) */
typedef void *thread_call_t, *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
#define THREAD_CALL_PRIORITY_KERNEL_HIGH 0
static thread_call_t thread_call_allocate_with_priority(thread_call_func_t f, thread_call_param_t p, int priority) { (void)p; (void)priority; return (thread_call_t)f; }
static bool thread_call_enter_delayed(thread_call_t call, uint64_t deadline) { (void)call; (void)deadline; return false; }
static bool thread_call_cancel(thread_call_t call) { (void)call; return false; }
static void thread_set_thread_name(thread_t t, const char *name) { (void)t; (void)name; }
static uint32_t ddr_asked_khz, recommended, recommends;
static void annibale_ddr_request(uint32_t khz) { ddr_asked_khz = khz; }
static void MiniIOMobileFramebufferTouched(void) {}
static void sched_perfcontrol_update_recommended_cores(uint32_t cores) { recommended = cores; recommends++; }
/* annibale_threads.c's freeze watchdog runs from this thread's tick; it has no part in the governor. */
static int batt_temp_c = 25;
static int annibale_battery_temperature(void) { return batt_temp_c; }
static uint64_t annibale_touch_last(void) { return 0; }
static void annibale_freeze_check(uint64_t touched) { (void)touched; }
static void AnnibaleGPUIdleSpeed(void) {}
static bool PE_parse_boot_argn(const char *name, void *value, int size)
{
    (void)size;
    if (!strcmp(name, "cpufreq") && cfg_mode) { *(uint32_t *)value = cfg_mode; return true; }
    if (!strcmp(name, "cpufreq_boost")) { *(uint32_t *)value = 2500; return true; }
    if (!strcmp(name, "cpufreq_mhz") && cap_given) { *(uint32_t *)value = cap_mhz; return true; }
    return false;
}
static vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size)
{
    (void)size;
    switch (phys) {
    case 0x17b4e000: return (vm_offset_t)shmem;
    case 0x17830000: return (vm_offset_t)doorbell;
    case 0x0c228000: return (vm_offset_t)tsens[0];
    case 0x0c229000: return (vm_offset_t)tsens[1];
    case 0x0c22a000: return (vm_offset_t)tsens[2];
    }
    assert(0);
    return 0;
}

/* Per-sensor state of the fake TSENS: own[g][s] overrides the group's temperature for that sensor,
   blank[g] bit s clears its valid bit. Both survive the refresh in thread_block(). */
#define OWN_NONE 0x7fffffff
static int32_t own[3][0x18];
static uint32_t blank[3];

/* What cluster 1 is to read from a given tick on, so that one run() can hold a whole 30 s window. */
typedef struct { unsigned tick; int32_t tenths; uint32_t blank; } temp_step;
static temp_step script[16];
static unsigned nscript;

static void put_reading(unsigned group, unsigned sensor, int32_t tenths)
{
    tsens[group][(0xa0 + 4 * sensor) / 4] = tenths < -1000 ? 0 : (1u << 21) | ((uint32_t)tenths & 0xfff);
}
static void set_temperature(unsigned group, int32_t tenths)
{
    for (unsigned s = 0; s < 0x18; s++)
        put_reading(group, s, blank[group] >> s & 1 ? -2000 : own[group][s] == OWN_NONE ? tenths : own[group][s]);
}
static void thread_block(void *continuation)
{
    (void)continuation;
    if (++ticks > stop_after)
        longjmp(out_of_thread, 1);
    now_ns += 50000000ULL;
    if (busy_script.tick != 0 && ticks == stop_after - run_length + busy_script.tick)
        for (int i = 0; i < 8; i++) busy_of[i] = busy_script.cores >> i & 1 ? busy_script.busy : 50;
    for (int i = 0; i < 8; i++)
        idle_ns[i] += 50000000ULL * (1000 - (busy_each ? busy_of[i] : busy_now)) / 1000;
    for (unsigned i = 0; i < nscript; i++)
        if (script[i].tick == ticks) {
            temp_now = script[i].tenths;
            blank[1] = script[i].blank;
        }
    set_temperature(1, temp_now);
}

/* The platform: answers whatever is in the channel once the doorbell rang. */
static void firmware(void)
{
    uint32_t message = shmem[6] & 0xff, *in = &shmem[7], *out = &shmem[8], words = 0;
    int32_t status = 0;

    if (never_free || (shmem[1] & 1) || doorbell[0x41] == 0)
        return;
    doorbell[0x41] = 0;
    assert(((shmem[6] >> 10) & 0xff) == 0x13 && shmem[4] == 0);
    switch (message) {
    case 0x0: out[0] = version; words = 1; break;
    case 0x1: out[0] = 2; words = 4; break;
    case 0x3:
        out[0] = 0x6a000000 & (indexing ? ~0u : ~(1u << 25)); out[1] = 0; out[2] = sustained_khz; out[3] = 15;
        memcpy(&out[4], in[0] ? "NCC1\0\0\0\0\0\0\0\0\0\0\0\0" : "NCC0\0\0\0\0\0\0\0\0\0\0\0\0", 16);
        words = 8; break;
    case 0x4: {
        uint32_t entry = version >= 0x40000 ? 5 : 3, first = in[1], n = MIN(batch, 16 - first);
        out[0] = n | (16 - first - n) << 16;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t k = descending ? 15 - (first + i) : first + i;
            out[1 + i * entry] = indexing ? k * 1000 : device_khz[k];   /* (with indices: values that are no frequency) */
            out[2 + i * entry] = 7;
            if (entry == 5) { out[4 + i * entry] = device_khz[k]; out[5 + i * entry] = k; }
        }
        words = 1 + n * entry; break;
    }
    case 0x7: {
        uint32_t ok = 0;
        for (uint32_t k = 0; k < 16; k++) ok |= in[1] == (indexing ? k : device_khz[k]);
        if (deny_set || !ok) { status = deny_set ? -3 : -2; break; }
        set_domain[sets] = in[0]; set_key[sets++] = in[1]; level_key[in[0]] = in[1]; break;
    }
    case 0x8: {
        uint32_t d = in[0];
        level_gets[d]++;
        out[0] = level_key[d];
        words = get_words[d];
        status = get_status[d];
        break;
    }
    default: status = -1;
    }
    shmem[7] = (uint32_t)status;
    shmem[5] = 8 + 4 * words;
    shmem[1] = 1;
}
static void delay_for_interval(uint32_t interval, uint64_t scale) { (void)interval; (void)scale; firmware(); }
'''

tail = r'''
/* The most recent line printed that starts with prefix, or "" when there is none. */
static const char *last_of(const char *prefix)
{
    for (unsigned k = 0; k < LINES && k < nlines; k++) {
        char *line = lines[(nlines - 1 - k) % LINES];
        if (!strncmp(line, prefix, strlen(prefix)))
            return line;
    }
    return "";
}

/* A fresh phone (the 4.0 firmware as it is on annibale unless a test changes it after), not yet started. */
static void reset(uint32_t m)
{
    memset(shmem, 0, sizeof(shmem));
    shmem[1] = 1;
    version = 0x40000; indexing = 1; batch = 8; sustained_khz = 4089600; descending = 0;
    level_key[0] = 8; level_key[1] = 0;
    get_words[0] = get_words[1] = 1;
    get_status[0] = get_status[1] = 0;
    level_gets[0] = level_gets[1] = 0;
    sets = deny_set = never_free = threads = wakeups = ticks = nlines = 0;
    busy_now = 50; temp_now = 400; touch_at = 0; governing = false;
    cfg_mode = m;
    nscript = 0; reports = 0;
    memset(perf_domain, 0, sizeof(perf_domain));
    memset(&park, 0, sizeof(park));
    park_enabled = 1; recommended = recommends = 0; busy_each = false;
    memset(tsens_seen, 0, sizeof(tsens_seen));
    memset(blank, 0, sizeof(blank));
    batt_thermal_state = 0;
    batt_temp_c = 25;
    for (unsigned g = 0; g < 3; g++)
        for (unsigned s = 0; s < 0x18; s++)
            own[g][s] = OWN_NONE;
    for (unsigned g = 0; g < 3; g++) set_temperature(g, 400);
}

/* The governor for `n` more ticks of 50 ms. A fresh call re-enters the thread, so its locals
   (report_ns, level_since) start over: a 30 s window is only consistent within one run(). */
static void run(unsigned n)
{
    stop_after = ticks + n;
    run_length = n;
    if (!setjmp(out_of_thread))
        thread_fn(NULL, 0);
}

static unsigned now_mhz(void) { return perf_domain[1].khz[perf_domain[1].now] / 1000; }

int main(void)
{
    /* idle: stays where the boot loader left it; only our cluster is governed */
    reset(1);
    annibale_cpufreq_init();
    assert(threads == 1 && perf_domain[1].ours && !perf_domain[0].ours);
    assert(perf_domain[1].boot == 0 && perf_domain[1].ceiling == 15 && perf_domain[1].boost == 6);
    run(40);
    assert(sets == 0 && now_mhz() == 1017);
    assert(off_tick == 1000);                /* little to do: a panel that is off lets it look once a second */

    /* busy: a quarter more than it used each tick, up to the full SCMI ceiling (4320 MHz) */
    busy_now = 1000;
    run(1); assert(sets == 1 && set_domain[0] == 1 && set_key[0] == 2);
    run(1); assert(set_key[1] == 4);
    run(1); assert(set_key[2] == 7);
    run(1); assert(set_key[3] == 11);
    run(1); assert(set_key[4] == 15);
    run(5); assert(sets == 5 && now_mhz() == 4320);
    assert(off_tick == 50);                  /* busy cores keep the tick */

    /* idle again: only after 200 ms of wanting less, then straight down */
    busy_now = 50;
    run(4); assert(sets == 5);
    run(1); assert(sets == 6 && set_key[5] == 0);
    run(20); assert(sets == 6);

    /* a touch: woken at once, at least 2438 MHz until 300 ms after it; a second touch within that wakes nothing */
    annibale_cpufreq_touch();
    assert(wakeups == 1);
    run(1); assert(sets == 7 && set_key[6] == 6);
    now_ns += 1000000; annibale_cpufreq_touch();
    assert(wakeups == 1);
    run(9); assert(sets == 7);
    run(2); assert(sets == 8 && set_key[7] == 0);

    /* 90 C: a level down each tick, busy or not; 95 C: slowest at once; 82 C: held; under 82 C: a level up every 4 ticks */
    busy_now = 1000;
    run(8); assert(now_mhz() == 4320);
    temp_now = 900;
    run(1); assert(now_mhz() == 4204 && perf_domain[1].hot && perf_domain[1].hot_entries == 1);
    run(1); assert(now_mhz() == 4089);
    temp_now = 950;
    run(1); assert(now_mhz() == 1017 && perf_domain[1].hot && perf_domain[1].hot_entries == 1);
    temp_now = 820;
    run(5); assert(now_mhz() == 1017 && !perf_domain[1].hot);
    temp_now = 819;
    run(3); assert(now_mhz() == 1017);
    run(1); assert(now_mhz() == 1209);
    run(56); assert(now_mhz() == 4320);

    /* battery temperature guardrail: >= 42 C caps to boost (2438 MHz) until < 40 C; >= 45 C caps to level 0 until < 43 C */
    batt_temp_c = 42;
    run(1); assert(now_mhz() == 2438);
    batt_temp_c = 40;
    run(2); assert(now_mhz() == 2438);
    batt_temp_c = 45;
    run(1); assert(now_mhz() == 1017);
    batt_temp_c = 43;
    run(2); assert(now_mhz() == 1017);
    batt_temp_c = 42;
    run(6); assert(now_mhz() == 2438);
    batt_temp_c = 39;
    run(6); assert(now_mhz() == 4320);
    batt_temp_c = -273;
    run(2); assert(now_mhz() == 4320);
    batt_temp_c = 25;

    /* no reading of its own: the last one stands in for TSENS_STALE_MS, then the domain goes to its slowest */
    temp_now = -2000;
    run(1); assert(now_mhz() == 4320 && !perf_domain[1].hot);           /* (50 ms after the last 81.9 C) */
    run(2); assert(now_mhz() == 4320 && !perf_domain[1].hot);           /* (100, 150 ms: it still stands in) */
    run(3); assert(now_mhz() == 1017 && perf_domain[1].hot && perf_domain[1].hot_by_no_reading == 1);

    /* the 30 s report */
    temp_now = 450; busy_now = 300;
    run(700);
    assert(strstr(last_line, "cluster 1 45.0 C") != NULL);

    /* Accumulate only adjacent valid ticks, including the first pair after expiry. */
    reset(1);
    annibale_cpufreq_init();
    temp_now = 450;
    script[0] = (temp_step){ 4, -2000, 0 };
    script[1] = (temp_step){ 14, 690, 0 };
    script[2] = (temp_step){ 15, 750, 0 };
    nscript = 3;
    run(16);
    assert(perf_domain[1].hot_by_no_reading == 1);
    assert(perf_domain[1].step_max == 60 && perf_domain[1].steps == 1);

    /* a window of its own, so its figures come from one run(): the cap goes on by temperature at tick
       100 and off 500 ms later; the readings disappear at tick 300, the cap goes on without one 250 ms
       after that, and the readings come back at tick 320 */
    reset(1);
    annibale_cpufreq_init();
    temp_now = 450; busy_now = 1000;
    script[0] = (temp_step){ 100, 920, 0 };
    script[1] = (temp_step){ 110, 450, 0 };
    script[2] = (temp_step){ 300, -2000, 0 };
    script[3] = (temp_step){ 320, 450, 0 };
    nscript = 4;
    run(700);
    assert(strstr(last_of("cpufreq: domain 1 in 30 s:"), "hottest 92.0 C") != NULL);
    assert(strstr(last_of("cpufreq: domain 1 window"),
        "window 1: coolest 45.0 C; 1 by temperature, 1 without a reading; "
        "600 ticks, sensor sets changed 2; largest step 47.0 C, 2 ticks stepped 5.0 C or more, "
        "6 of 6 sensors spread 10.0 C or more") != NULL);
    assert(strstr(last_of("cpufreq: domain 1 hot ticks"),
        "hot ticks 10 of 600, 500 ms of 30000 ms: ") != NULL);
    /* every sensor of the group read the same, so each of them produced the maximum on those ticks,
       and each of them moved between the window's two temperatures */
    assert(strstr(last_of("cpufreq: domain 1 sensors"), " 1 45.0-92.0 C") != NULL);
    assert(strstr(last_of("cpufreq: domain 1 sensors"), " 6 45.0-92.0 C") != NULL);
    /* a report the 256-byte buffer cut would come out exactly 255 characters long */
    for (unsigned k = 0; k < LINES && k < nlines; k++)
        assert(strlen(lines[(nlines - 1 - k) % LINES]) < 255);

    /* the same cap reached by a ramp instead: ten moves of 4.5 C, so no tick stepped 5.0 C or more */
    reset(1);
    annibale_cpufreq_init();
    temp_now = 450; busy_now = 1000;
    for (unsigned k = 0; k < 10; k++)
        script[k] = (temp_step){ 100 + 10 * k, 495 + 45 * k, 0 };
    nscript = 10;
    run(700);
    assert(strstr(last_of("cpufreq: domain 1 window"),
        "window 1: coolest 45.0 C; 1 by temperature, 0 without a reading; "
        "600 ticks, sensor sets changed 0; largest step 4.5 C, 0 ticks stepped 5.0 C or more, "
        "6 of 6 sensors spread 10.0 C or more") != NULL);
    assert(strstr(last_of("cpufreq: domain 1 hot ticks"), "hot ticks 411 of 600") != NULL);

    /* a hot sensor whose valid bit drops out: its reading still holds the cap for TSENS_STALE_MS */
    reset(1);
    annibale_cpufreq_init();
    temp_now = 450; busy_now = 1000; own[1][1] = own[1][2] = 950;       /* (two of cluster 1's sensors) */
    run(1); assert(now_mhz() == 1017 && perf_domain[1].hot && perf_domain[1].hot_by_temp == 1);
    blank[1] = 1u << 1 | 1u << 2;
    run(1); assert(now_mhz() == 1017 && perf_domain[1].hot && perf_domain[1].hottest == 950);
    run(2); assert(now_mhz() == 1017 && perf_domain[1].hot && perf_domain[1].hot_entries == 1);
    run(4); assert(!perf_domain[1].hot && now_mhz() == 1017);           /* (out of date: the 45.0 C decides) */
    run(1); assert(now_mhz() == 1209);                                  /* (a level up after 4 ticks under 82 C) */

    /* a valid bit that flaps: the set of sensors with a reading of their own changes, the level does not */
    reset(1);
    annibale_cpufreq_init();
    temp_now = 450; busy_now = 300;
    run(1);
    blank[1] = 1u << 1; run(1);
    blank[1] = 0; run(1);
    blank[1] = 1u << 1; run(1);
    assert(sets == 0 && !perf_domain[1].hot && perf_domain[1].hot_ticks == 0);
    assert(perf_domain[1].ticks == 4 && perf_domain[1].mask_changes == 3);

    /* One missing sensor for 3 or 7 ticks: the old window fields match, but only the longer gap expires. */
    char previous_window[512];
    for (unsigned gap = 3; gap <= 7; gap += 4) {
        reset(1);
        annibale_cpufreq_init();
        temp_now = 450;
        script[0] = (temp_step){ 100, 450, 1u << 1 };
        script[1] = (temp_step){ 100 + gap, 450, 0 };
        nscript = 2;
        run(600);
        const char *window = last_of("cpufreq: domain 1 window");
        assert(strstr(window, "600 ticks, sensor sets changed 2"));
        if (gap == 3) {
            snprintf(previous_window, sizeof(previous_window), "%s", window);
        } else {
            assert(strcmp(window, previous_window) == 0);
        }
        const char *sources = last_of("cpufreq: domain 1 TSENS window");
        const char *expected = gap == 3 ? "raw 3597 cached 3 expired 0 unseen 0" :
            "raw 3593 cached 4 expired 3 unseen 0";
        assert(strstr(sources, expected));
        assert(strstr(sources, "cached-only peak 0, no peak 0 of 600"));
        puts(sources);
    }

    /* All six start without history. After one sample, only cached peaks remain for four ticks. */
    reset(1);
    set_temperature(1, -2000);
    annibale_cpufreq_init();
    temp_now = -2000;
    script[0] = (temp_step){ 590, 450, 0 };
    script[1] = (temp_step){ 591, -2000, 0 };
    nscript = 2;
    run(1200);
    const char *sources = last_of("cpufreq: domain 1 TSENS window 1:");
    assert(strstr(sources, "raw 6 cached 24 expired 36 unseen 3534"));
    assert(strstr(sources, "cached-only peak 4, no peak 595 of 600"));
    sources = last_of("cpufreq: domain 1 TSENS window 2:");
    assert(strstr(sources, "raw 0 cached 0 expired 3600 unseen 0"));
    assert(strstr(sources, "cached-only peak 0, no peak 600 of 600"));

    /* cpufreq=2: reports only, whatever the load and the touches */
    reset(2);
    annibale_cpufreq_init();
    busy_now = 1000;
    annibale_cpufreq_touch();
    annibale_cpufreq_fingerprint(true);
    run(50);
    assert(sets == 0 && wakeups == 0);

    /* A sensor transaction ends independently of the display's frame and touch timers. */
    reset(1);
    annibale_cpufreq_init();
    run(6);
    annibale_cpufreq_fingerprint(true);
    run(1);
    assert(now_mhz() == 2438 && touch_at == 0 && !wi_rush_until);
    annibale_cpufreq_fingerprint(false);
    run(1);
    assert(now_mhz() == 1017);
    annibale_cpufreq_fingerprint(true);
    run(41);
    assert(now_mhz() == 1017);
    annibale_cpufreq_fingerprint(true);
    temp_now = 950;
    run(1);
    assert(now_mhz() == 1017);
    annibale_cpufreq_fingerprint(false);

    /* late frames, cpufreq_overrun=0: the ceiling at once, for as long as they come */
    reset(1);
    annibale_cpufreq_init();
    overrun_levels = 0; wi_overrun_until = now_ns + 60000000;
    run(1); assert(now_mhz() == 4320);
    run(4); assert(now_mhz() == 4320);
    run(1); assert(now_mhz() == 1017);

    /* cpufreq_overrun=2: two levels over the boost floor (index 6), two more for each further tick of them,
       never past the ceiling; without them a level down every 100 ms, each once 200 ms have wanted less */
    reset(1);
    annibale_cpufreq_init();
    overrun_levels = 2; wi_overrun_until = now_ns + 170000000;
    run(1); assert(perf_domain[1].now == 8);
    run(1); assert(perf_domain[1].now == 10);
    run(1); assert(perf_domain[1].now == 12);
    wi_overrun_until = now_ns + 70000000; perf_domain[1].pushed_at = now_ns + 20000000;     /* 30 ms after a step: none yet */
    run(1); assert(perf_domain[1].now == 12 && perf_domain[1].push == 12);
    run(5); assert(perf_domain[1].push == 10);
    run(12); assert(perf_domain[1].push == 0 || perf_domain[1].push < 10);
    run(20); assert(perf_domain[1].push == 0 && now_mhz() == 1017);
    wi_overrun_until = now_ns + 2000000000;
    run(8); assert(perf_domain[1].push == 15 && now_mhz() == 4320);
    temp_now = 950; run(1); assert(now_mhz() == 1017);
    temp_now = 400; wi_overrun_until = 0; overrun_levels = 0;

    /* kern.annibale.cpufreq_boost: the floor under a touch, the fastest level no faster than it */
    reset(1);
    annibale_cpufreq_init();
    struct sysctl_req to = { 2000 }, back = { 2500 }, bad = { 200 };
    assert(cpufreq_boost_sysctl(NULL, NULL, 0, &bad) == EINVAL && perf_domain[1].boost == 6);
    assert(cpufreq_boost_sysctl(NULL, NULL, 0, &to) == 0 && perf_domain[1].boost == 4);
    annibale_cpufreq_touch();
    run(1); assert(now_mhz() == 1958);
    assert(cpufreq_boost_sysctl(NULL, NULL, 0, &back) == 0 && perf_domain[1].boost == 6);

    /* cpufreq=3: the ceiling at once, under the same thermal limit */
    reset(3);
    annibale_cpufreq_init();
    run(1); assert(sets == 1 && now_mhz() == 4320);
    temp_now = 920;
    run(1); assert(now_mhz() == 4204);

    /* cpufreq_mhz=2000: ceiling 1958 MHz and the boost no higher; cpufreq_mhz=0: full SCMI table */
    reset(1);
    cap_given = 1; cap_mhz = 2000;
    annibale_cpufreq_init();
    assert(perf_domain[1].ceiling == 4 && perf_domain[1].boost == 4);
    reset(1);
    cap_mhz = 0;
    annibale_cpufreq_init();
    assert(perf_domain[1].ceiling == 15 && perf_domain[1].boost == 6);
    cap_given = 0;

    /* the K90's four medium and two fast cores: the fast ones are parked, and no touch wakes them. (Every run()
       starts with all of them, as a boot does.) */
    const ml_topology_info_t two_fast = topology;
    const uint32_t fast = 0x0a, medium = 0x35;
    topology = (ml_topology_info_t){ 6, { { 0x500 }, { 0x10000 }, { 0x400 }, { 0x10100 }, { 0x300 }, { 0x200 } } };
    reset(1);
    annibale_cpufreq_init();
    assert(perf_domain[0].ours && perf_domain[1].ours && recommends == 0);
    busy_each = true;
    for (unsigned i = 0; i < 6; i++) busy_of[i] = 50;
    run(40);
    assert(recommended == medium && park.outs == 0 && park_parked(1) && !park_parked(0));
    annibale_cpufreq_touch();
    run(2); assert(perf_domain[0].now == 6 && perf_domain[1].now == 0);
    unsigned woken = wakeups;
    wi_overrun_until = now_ns + 60000000;
    run(1); assert(perf_domain[1].now == 0);
    perfctl_maybe_wake(now_ns, false);
    assert(wakeups == woken);
    run(20);

    /* two medium cores at their limit: the fast ones take over from those two, at a high clock from the start */
    busy_of[0] = busy_of[4] = 1000;
    unsigned before = sets, highest = 0;
    run(12); assert(recommended == (fast | 0x24) && park.outs == 1);
    for (unsigned i = before; i < sets; i++) highest = set_domain[i] == 1 && set_key[i] > highest ? set_key[i] : highest;
    assert(device_khz[highest] >= 3000000);

    /* the fast ones keep the work while it lasts, and a second of light work parks them again */
    park_enabled = 0; run(1); park_enabled = 1;
    busy_of[0] = busy_of[4] = 1000; busy_script = (busy_step){ 30, 0x0a, 1000 };
    run(60); assert(recommended == (fast | 0x24) && park.outs == 2);
    busy_of[0] = busy_of[4] = 1000; busy_of[1] = busy_of[3] = 50; busy_script = (busy_step){ 30, 0, 0 };
    run(48); assert(recommended == (fast | 0x24) && park.outs == 3);
    busy_of[0] = busy_of[4] = 1000; busy_script = (busy_step){ 30, 0, 0 };
    run(80); assert(recommended == medium && park.outs == 4 && perf_domain[1].now == 0);
    busy_script.tick = 0;

    /* every medium core busy, none at its limit */
    busy_of[0] = busy_of[2] = busy_of[4] = busy_of[5] = 750;
    run(8); assert(park.outs == 5 && __builtin_popcount(recommended) == 4 && (recommended & fast) == fast);

    /* the switch turned off and on */
    for (unsigned i = 0; i < 6; i++) busy_of[i] = 50;
    park_enabled = 0; run(2); assert(park.now == (fast | medium));
    park_enabled = 1; run(2); assert(recommended == medium);
    topology = two_fast;

    /* a refused request: not asked again */
    reset(1);
    annibale_cpufreq_init();
    deny_set = 1; busy_now = 1000;
    run(10);
    assert(sets == 0 && perf_domain[1].refused);

    /* SCMI 3.x levels by value, slowest last, one per answer: sorted, asked for by value */
    reset(1);
    version = 0x30000; indexing = 0; batch = 1; descending = 1; level_key[1] = device_khz[0];
    annibale_cpufreq_init();
    assert(perf_domain[1].count == 16 && perf_domain[1].khz[0] == 1017600 && perf_domain[1].ceiling == 15);
    busy_now = 1000;
    run(1);
    assert(sets == 1 && set_key[0] == device_khz[2]);

    /* An unrecognized key, a status-only reply and a firmware error all leave this domain idle. */
    for (unsigned failure = 0; failure < 3; failure++) {
        reset(1);
        topology.cpus[0].phys_id = 0;
        if (failure == 0) {
            level_key[1] = 99;
        } else if (failure == 1) {
            get_words[1] = 0;
        } else {
            get_status[1] = -3;
        }
        annibale_cpufreq_init();
        assert(perf_domain[0].known && !perf_domain[1].known);
        busy_now = 1000;
        run(620);
        assert(sets > 0 && level_gets[0] == 1 && level_gets[1] == 1);
        for (unsigned i = 0; i < sets; i++) {
            assert(set_domain[i] == 0);
        }
        topology.cpus[0].phys_id = 0x10100;
    }

    /* Firmware can change levels independently while the driver only reports. */
    reset(2);
    annibale_cpufreq_init();
    level_key[1] = 4;
    run(610);
    assert(sets == 0 && level_gets[0] == 1 && level_gets[1] == 2);
    bool sampled = false;
    for (unsigned i = 0; i < nlines && i < LINES; i++) {
        if (strstr(lines[i], "domain 1: firmware level 4 (1958400 kHz)")) {
            sampled = true;
        }
        assert(!strstr(lines[i], "1017 MHz 100%"));
    }
    assert(sampled);
    level_key[1] = 99;
    unsigned last_report = nlines;
    run(610);
    assert(sets == 0 && level_gets[1] == 3);
    bool unknown = false;
    for (unsigned i = last_report; i < nlines; i++) {
        const char *message = lines[i % LINES];
        assert(!strstr(message, "domain 1: firmware level 4"));
        if (strstr(message, "domain 1: unknown firmware level key 99")) {
            unknown = true;
        }
    }
    assert(unknown);

    /* a channel that never comes free: nothing set, no thread */
    reset(1);
    shmem[1] = 0; never_free = 1;
    annibale_cpufreq_init();
    assert(sets == 0 && threads == 0 && !perf_domain[1].known);

    puts("annibale cpufreq: ok");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    c = Path(tmp) / "t.c"
    exe = Path(tmp) / "t"
    c.write_text(head + block + tail)
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wno-unused-function", "-o", str(exe), str(c)], check=True)
    subprocess.run([str(exe)], check=True)
