#!/usr/bin/env python3
"""Host tests for the APPS DRV2 request aggregation (annibale_rpmh.c) and the UFS host's own RPMh votes
(annibale_ufshc_power.inc)."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
ANNIBALE = ROOT / "xnu/files/bsd/dev/annibale"

rpmh_src = (ANNIBALE / "annibale_rpmh.c").read_text()
rpmh_h = (ROOT / "xnu/files/bsd/sys/annibale_rpmh.h").read_text()
ufshc_c = (ANNIBALE / "annibale_ufshc.c").read_text()
rw_inc = (ANNIBALE / "annibale_ufshc_rw.inc").read_text()
intr_inc = (ANNIBALE / "annibale_ufshc_intr.inc").read_text()
power_inc = (ANNIBALE / "annibale_ufshc_power.inc").read_text()
proxy_inc = (ANNIBALE / "annibale_modem_proxy.inc").read_text()


def between(text, start, end):
    offset = text.index(start)
    return text[offset:text.index(end, offset)]


# Wiring: a slot reserves bandwidth before submission; only the last release arms the timer.
assert ufshc_c.index('#include "annibale_ufshc_power.inc"') < ufshc_c.index('#include "annibale_ufshc_rw.inc"')
probe_tail = between(ufshc_c, "\thc_usable = true;\n", 'hc_say("ufs: native: usable:')
assert "ufshc_power_resident();" in probe_tail
slots = between(ufshc_c, "/* One user of the controller less, under hc_lock.", '#include "annibale_ufshc_rw.inc"')
watchdog = between(intr_inc, "static void\nhc_watchdog(", "#endif")
hibern8 = between(ufshc_c, "static int\nufshc_hibern8_sysctl(", "SYSCTL_PROC(_kern_annibale, OID_AUTO, ufs_native_hibern8")
ufs_registers = "\n".join(line for line in ufshc_c.splitlines()
                          if line.startswith(("#define UFSHC_", "#define CAP_AH8")))
assert len(rw_inc.splitlines()) <= 1200

aggregate = rpmh_src[rpmh_src.index("/*\n * One APPS DRV2 request per resource"):].split("/* K90 IPA SVS2 active-set ICC paths", 1)[0]
tcs_result = between(rpmh_src, "enum rpmh_tcs_result {", "static enum rpmh_tcs_result rpmh_tcs_send(")
defines = "\n".join(l for l in rpmh_h.splitlines() if l.startswith("#define ANNIBALE_R"))

harness = rf'''
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
{defines}
#define LCK_MTX_DECLARE(n, g) int n
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define os_atomic_load(p, m) (*(p))
#define os_atomic_store(p, v, m) (*(p) = (v))
#define os_atomic_andnot(p, v, m) (*(p) &= ~(v))
#define os_atomic_or(p, v, m) (*(p) |= (v))
#define os_atomic_inc(p, m) (++(*(p)))
#define os_atomic_inc_orig(p, m) ((*(p))++)
#define os_atomic_dec_orig(p, m) ((*(p))--)
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define SYSCTL_UINT(...)
#define THREAD_CALL_PRIORITY_LOW 0
#define THREAD_CALL_OPTIONS_ONCE 0
static int locks_held;
static void lck_mtx_lock(int *l) {{ assert(*l == 0); *l = 1; locks_held++; }}
static void lck_mtx_unlock(int *l) {{ assert(*l == 1); *l = 0; locks_held--; }}

/* CMD_DB: two ARCs with the SM8750 level table, BCMs with unit 1000 and width 1 except MC0 (width 4). */
static const uint8_t arc_levels[] = {{ 0, 0, 16, 0, 64, 0, 128, 0, 192, 0, 0, 1, 64, 1, 128, 1 }};
static const uint8_t bcm_aux[] = {{ 0xe8, 0x03, 0, 0, 1, 0, 0, 0 }};
static const uint8_t mc0_aux[] = {{ 0xe8, 0x03, 0, 0, 4, 0, 0, 0 }};
static const char *const names[] = {{ "cx.lvl", "mx.lvl", "SN2", "SN0", "SH0", "MC0", "SH1", "CN0", "CE0", "mss.lvl" }};
static uint32_t annibale_cmd_db_lookup(const char *name, const uint8_t **data, uint32_t *len) {{
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {{
        if (strcmp(names[i], name) == 0) {{
            bool arc = i < 2 || strcmp(name, "mss.lvl") == 0;
            const uint8_t *d = arc ? arc_levels : strcmp(name, "MC0") == 0 ? mc0_aux : bcm_aux;
            if (data) *data = d;
            if (len) *len = arc ? sizeof(arc_levels) : sizeof(bcm_aux);
            return 0x30000u + i * 0x10u;
        }}
    }}
    return 0;
}}
static unsigned sends;
static uint32_t last_val[16];
static unsigned late_sends;
static unsigned reject_before_trigger[16], timeout_after_trigger[16];
{tcs_result}
static enum rpmh_tcs_result rpmh_tcs_send(const uint32_t *a, const uint32_t *v, unsigned n) {{
    assert(n == 1 && locks_held >= 1);
    unsigned resource = (*a - 0x30000u) / 0x10u;
    if (reject_before_trigger[resource] != 0) {{
        reject_before_trigger[resource]--;
        return RPMH_TCS_NOT_SUBMITTED;
    }}
    last_val[resource] = *v;
    sends++;
    if (timeout_after_trigger[resource] != 0) {{
        timeout_after_trigger[resource]--;
        return RPMH_TCS_UNCONFIRMED;
    }}
    return RPMH_TCS_COMPLETED;
}}
static bool rpmh_arc_wait_for_diagnostic(uint32_t addr) {{
    (void)addr;
    assert(!"non-diagnostic fixture reached the diagnostic wait");
    return false;
}}
static bool annibale_rpmh_last(uint32_t address, uint32_t *value) {{ *value = last_val[(address - 0x30000u) / 0x10u]; return true; }}
static bool annibale_rpmh_send_late(const uint32_t *a, const uint32_t *v, unsigned n) {{
    assert(locks_held == 0 && n == 2);
    for (unsigned i = 0; i < n; i++) last_val[(a[i] - 0x30000u) / 0x10u] = v[i];
    late_sends++;
    return true;
}}
#define CX  0
#define MX  1
#define SN0 3
#define SH0 4
#define MC0 5
#define CN0 7
#define CE0 8
#define BCM(x, y) (0x60000000u | ((uint32_t)(x) << 14) | (uint32_t)(y))

{aggregate}

enum annibale_busy {{ ANNIBALE_BUSY_MODEM }};
static void annibale_busy(enum annibale_busy who, bool busy) {{ (void)who; (void)busy; }}
{proxy_inc}

/* ---- the UFS host's votes ---- */
static char said[512];
static void hc_say(const char *fmt, ...) {{ va_list ap; va_start(ap, fmt); vsnprintf(said, sizeof(said), fmt, ap); va_end(ap); }}
static uint32_t gcc_page[0x4000 / 4];
static unsigned maps, unmaps;
static vm_offset_t ml_io_map(vm_offset_t pa, vm_size_t sz) {{
    assert(pa == 0x174000u && sz == 0x4000u); maps++; return (vm_offset_t)gcc_page;
}}
static int hc_lock;
static uint32_t hc_in_flight, hc_free = 3;
static uint64_t hc_lock_ticks, hc_slot_waits, hc_slot_wait_ticks, hc_most_in_flight, hc_flight_hist[6];
static bool hc_in = true, hc_closed, hc_dead, hc_usable, hc_link_held, hc_auto_h8_active;
static uint32_t take_back;
static struct {{ uint32_t *take_back; }} hc_loader = {{ &take_back }};
static struct hc_slot {{ bool done, is_async; void *bp; uint64_t start_time; }} hc_slots[2];
static void wakeup(void *event) {{ assert(event == &hc_free && hc_lock); }}
#define msleep(...) assert(!"slot wait not expected in this test")
typedef void *thread_call_t;
typedef void *thread_call_param_t;
static uint64_t now_us;
static uint64_t scheduled_us, gate_us;
static int gate_call;
static bool panel_off;
static bool annibale_panel_is_off(void) {{ return panel_off; }}
#define NSEC_PER_MSEC 1000000
static uint64_t mach_absolute_time(void) {{ return now_us; }}
static void clock_interval_to_deadline(unsigned interval, unsigned scale, uint64_t *deadline) {{
    *deadline = now_us + (uint64_t)interval * scale / 1000;
}}
static void thread_call_enter_delayed(thread_call_t call, uint64_t deadline) {{
    if (call == &gate_call) {{
        gate_us = deadline;
        return;
    }}
    assert(hc_lock);
    scheduled_us = deadline;
}}
static void thread_call_enter(thread_call_t call) {{
    assert(call == &gate_call);      /* the first look at the gate is at once */
    gate_us = now_us;
}}
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
static thread_call_t thread_call_allocate_with_options(thread_call_func_t f, void *p, int a, int b) {{
    (void)f; (void)p; (void)a; (void)b;
    return &gate_call;
}}
{ufs_registers}
static uint32_t hc_read(unsigned reg);
static uint64_t hc_us_since(uint64_t start) {{ return now_us - start; }}
static void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns) {{ *ns = ticks * 1000; }}
#define extern static
{power_inc}
#undef extern
{slots}
__attribute__((unused)) static void ml_io_unmap(vm_offset_t a, vm_size_t s) {{ assert(a == (vm_offset_t)gcc_page && s == 0x4000u); unmaps++; }}

typedef void *event_t;
typedef unsigned wait_result_t;
#define THREAD_UNINT 0
#define THREAD_CONTINUE_NULL 0
#define TIMEOUT_MS 10000
static unsigned hc_watchdog_event, hc_completion_event, watchdog_wakes;
static uint32_t hc_active_slots, hc_pending_slots, doorbell, completion, hc_nslots = 1;
static uint64_t annibale_rest_deadline(uint32_t ms, uint32_t off_ms) {{
    assert(ms == 500 && off_ms == 1000);
    return now_us + ms * 1000ull;
}}
static void assert_wait_deadline(event_t event, int mode, uint64_t deadline) {{
    assert(event == &hc_watchdog_event && mode == THREAD_UNINT && deadline == now_us + 500000);
}}
static void thread_block(int cont) {{
    assert(cont == THREAD_CONTINUE_NULL && ++watchdog_wakes <= 2);
    hc_closed |= watchdog_wakes == 2;
}}
static uint32_t hibern8_cap, hibern8_version, h8_entered = 11, h8_left = 12, status_word;
static unsigned hibern8_reads;
static uint32_t hc_read(unsigned reg) {{
    assert(!ufs_gated);          /* the host's clocks are off: the bus would hang */
    switch (reg) {{
    case UFSHC_UTRLCNR: return completion;
    case UFSHC_UTRLDBR: return doorbell;
    case UFSHC_IS: return status_word;
    case UFSHC_UTMRLDBR:
    case UFSHC_HCS: return 0;
    }}
    assert(hc_lock != 0);
    hibern8_reads++;
    switch (reg) {{
    case 0x00: return hibern8_cap;
    case 0xe4: return hibern8_version;
    case 0x18: return 0x1234;
    case 0xfc: return 0x3c;
    case 0x2700: return h8_entered;
    case 0x270c: return h8_left;
    case 0x2704: return 13;
    case 0x2710: return 14;
    default: assert(!"unexpected MMIO read"); return 0;
    }}
}}
struct sysctl_oid;
struct sysctl_req {{ char text[256]; }};
static int SYSCTL_OUT(struct sysctl_req *req, const char *text, size_t size) {{
    assert(!hc_lock && size == strlen(text) + 1 && size <= sizeof(req->text));
    memcpy(req->text, text, size);
    return 0;
}}
static void thread_wakeup(event_t event) {{ assert(event == &hc_completion_event); }}
static uint64_t hc_ah8_errors;
static void hc_off(void) {{ hc_dead = true; }}
{watchdog}
{hibern8}

static void rcg(uint32_t off, bool on, uint32_t src, uint32_t div2) {{
    gcc_page[(off - 0x74000u) / 4] = on ? 0u : 0x80000000u;
    gcc_page[(off - 0x74000u + 4) / 4] = (src << 8) | div2;
}}

int main(void) {{
    /* 1. ARC: the highest level any client asks; a client's 0 withdraws only its own. */
    assert(annibale_rpmh_arc_request(ANNIBALE_RPMH_CLIENT_UFS, "cx.lvl", ANNIBALE_RPMPD_LEVEL_NOM) && last_val[CX] == 5);
    assert(annibale_rpmh_arc_request(ANNIBALE_RPMH_CLIENT_MODEM, "cx.lvl", ANNIBALE_RPMPD_LEVEL_TURBO) && last_val[CX] == 7);
    assert(annibale_rpmh_arc_vote("cx.lvl", 0) && last_val[CX] == 7);
    assert(annibale_rpmh_arc_request(ANNIBALE_RPMH_CLIENT_MODEM, "cx.lvl", 0) && last_val[CX] == 5);
    assert(annibale_rpmh_arc_request(ANNIBALE_RPMH_CLIENT_UFS, "cx.lvl", 0) && last_val[CX] == 0);
    assert(!annibale_rpmh_arc_request(ANNIBALE_RPMH_CLIENTS, "cx.lvl", 64) && !annibale_rpmh_arc_vote("nope", 64));

    /* 2. BCM: averages add, the peak is the highest; a keepalive BCM stays at 1/1, another one is retired. */
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_MODEM, "MC0", 42, 42, true) && last_val[MC0] == BCM(42, 42));
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_UFS, "MC0", 0, 100, true) && last_val[MC0] == BCM(42, 100));
    assert(annibale_rpmh_bcm_vote("MC0", 0, (7u << 14) | 9u) && last_val[MC0] == BCM(49, 100));
    assert(annibale_rpmh_bcm_vote("MC0", 0, 0) && last_val[MC0] == BCM(42, 100));
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_MODEM, "MC0", 0, 0, true) && last_val[MC0] == BCM(0, 100));
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_UFS, "MC0", 0, 0, true) && last_val[MC0] == BCM(1, 1));
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_MODEM, "CE0", 5, 5, false) && last_val[CE0] == BCM(5, 5));
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_MODEM, "CE0", 0, 0, false) && last_val[CE0] == 0x40000000u);
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_MODEM, "CE0", 0x9000, 0x9000, false) && last_val[CE0] == BCM(0x3fff, 0x3fff));
    /* legacy bandwidth: ceil(bytes per second / unit) on both votes */
    assert(annibale_rpmh_bcm_vote("CE0", 1600000001ULL, 0) && last_val[CE0] == BCM(0x3fff, 0x3fff));
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_MODEM, "CE0", 0, 0, false) && annibale_rpmh_bcm_vote("CE0", 5000ULL, 0));
    assert(last_val[CE0] == BCM(5, 5));

    /* 3. bcm_aggregate() for one node: kbps * width / buswidth * 1000 / unit, bcm_div() rounding up below 1. */
    assert(annibale_rpmh_bcm_kbps("MC0", 7643136u, 4) == 0x3fff);
    assert(annibale_rpmh_bcm_kbps("SH0", 1600u, 16) == 100u && annibale_rpmh_bcm_kbps("SH0", 1u, 16) == 1u);
    assert(annibale_rpmh_bcm_kbps("SH0", 1600u, 0) == 1600u && annibale_rpmh_bcm_kbps("SH0", 0, 16) == 0);

    /* 4. CX and MX at the corner of the fastest UFS PHY clock (gcc-sun.c rate_max, vdd-level.h). */
    rcg(UFS_RCG_AXI, true, 5, 3); rcg(UFS_RCG_UNIPRO, true, 5, 3); rcg(UFS_RCG_ICE, true, 6, 5);
    ufshc_power_resident();
    assert(maps == 1 && unmaps == 0 && last_val[CX] == 5 && last_val[MX] == 5);
    assert(strstr(said, "cx.lvl=1 mx.lvl=1 at level 256 (axi 403, unipro 403, ice 100 MHz") != NULL);
    gcc_page[0x3018 / 4] = 1;
    gcc_page[0x306c / 4] = 2;
    gcc_page[0x307c / 4] = 3;
    gcc_page[0x30bc / 4] = 0x80000000u;
    assert(*ufs_gcc_register(ufs_gcc_page, UFS_CBCR_AXI) == 1);
    assert(*ufs_gcc_register(ufs_gcc_page, UFS_CBCR_UNIPRO) == 2);
    assert(*ufs_gcc_register(ufs_gcc_page, UFS_CBCR_ICE) == 3);
    assert(*ufs_gcc_register(ufs_gcc_page, UFS_CBCR_AUX) == 0x80000000u);
    struct sysctl_req hibern8_report;
    assert(ufshc_hibern8_sysctl(NULL, NULL, 0, &hibern8_report) == ENXIO && hibern8_reads == 0);
    hc_usable = true;
    take_back = 1;
    assert(ufshc_hibern8_sysctl(NULL, NULL, 0, &hibern8_report) == ENXIO && hibern8_reads == 0);
    take_back = 0;
    hibern8_version = 0x60000000;
    assert(ufshc_hibern8_sysctl(NULL, NULL, 0, &hibern8_report) == ENOTSUP && hibern8_reads == 2);
    hibern8_cap = 1u << 23;
    hibern8_version = 0x50000000;
    assert(ufshc_hibern8_sysctl(NULL, NULL, 0, &hibern8_report) == ENOTSUP && hibern8_reads == 4);
    hibern8_version = 0x60010000;
    assert(ufshc_hibern8_sysctl(NULL, NULL, 0, &hibern8_report) == 0 && hibern8_reads == 12);
    assert(strcmp(hibern8_report.text, "hw_version=0x60010000 ahit=0x1234 ah8_cfg=0x3c hw_enter=11 hw_exit=12 "
        "sw_enter=13 sw_exit=14 ah8_err=0 axi=0x1 unipro=0x2 ice=0x3 aux=0x80000000") == 0);
    rcg(UFS_RCG_AXI, true, 6, 5); rcg(UFS_RCG_UNIPRO, true, 5, 7); rcg(UFS_RCG_ICE, false, 5, 3);
    ufshc_power_resident();
    assert(last_val[CX] == 3 && last_val[MX] == 3 && strstr(said, "at level 128 (axi 100, unipro 201, ice 0 MHz") != NULL);
    rcg(UFS_RCG_AXI, true, 6, 23); rcg(UFS_RCG_UNIPRO, false, 0, 0);
    ufshc_power_resident();
    assert(last_val[CX] == 2 && strstr(said, "at level 64 (axi 25, unipro 0, ice 0 MHz") != NULL);
    rcg(UFS_RCG_AXI, true, 1, 1);
    ufshc_power_resident();
    assert(last_val[CX] == 5 && strstr(said, "at level 256 (axi -1,") != NULL);
    rcg(UFS_RCG_AXI, false, 0, 0);
    unsigned before = sends;
    ufshc_power_resident();
    assert(sends == before && strstr(said, "cx.lvl=0 mx.lvl=0 at level 0") != NULL);

    hc_in_flight = 0;            /* the reports above were users of the controller too */
    ufs_bw_on = false;
    ufs_bw_ons = ufs_bw_on_ticks = 0;
    now_us = 0;

    /* 5. Bandwidth: MODE_MAX peak (no average) while requests come, the keepalive floor after the gating delay. */
    ufs_bw_idle_call = &scheduled_us;
    now_us = 1000;
    before = sends;
    struct hc_slot *first = hc_take(false);
    assert(first && sends == before + 6);
    assert(last_val[SH0] == BCM(0, 0x3fff) && last_val[MC0] == BCM(0, 0x3fff) && last_val[SN0] == BCM(0, 0x3fff));
    assert(last_val[CN0] == BCM(0, 1) && last_val[6] == BCM(0, 1) && strstr(said, "bandwidth asked") != NULL);
    now_us = 1010;
    struct hc_slot *second = hc_take(false);
    assert(second && second != first && hc_take(false) == NULL && sends == before + 6);
    char power[256];
#define REPORTS(s) (strncmp(power, s, strlen(s)) == 0)
    ufshc_power_report(power, sizeof(power));
    assert(REPORTS("peak_requested=1 rises=1 requested_us=10 vote_errors=0"));
    lck_mtx_lock(&hc_lock);
    hc_give(second);
    lck_mtx_unlock(&hc_lock);
    assert(!scheduled_us);
    lck_mtx_lock(&hc_lock);
    hc_give(first);
    lck_mtx_unlock(&hc_lock);
    assert(scheduled_us == 51010);
    now_us = 51000;
    first = hc_take(false);
    assert(first);
    now_us = 51010;
    ufshc_power_idle(NULL, NULL);
    assert(sends == before + 6);
    lck_mtx_lock(&hc_lock);
    hc_give(first);
    lck_mtx_unlock(&hc_lock);
    assert(scheduled_us == 101010);
    now_us = 60000;                                     /* one more meanwhile: the call that is due finds it */
    first = hc_take(false);
    lck_mtx_lock(&hc_lock);
    hc_give(first);
    lck_mtx_unlock(&hc_lock);
    assert(scheduled_us == 101010);
    now_us = scheduled_us;
    ufshc_power_idle(NULL, NULL);
    assert(sends == before + 6 && scheduled_us == 110000);
    now_us = scheduled_us;
    ufshc_power_idle(NULL, NULL);
    assert(sends == before + 12 && last_val[SH0] == BCM(1, 1) && last_val[MC0] == BCM(1, 1) && last_val[CN0] == BCM(1, 1));
    assert(last_val[2] == 0x40000000u && last_val[6] == 0x40000000u && strstr(said, "given back after 50 ms") != NULL);
    ufshc_power_idle(NULL, NULL);
    assert(sends == before + 12);
    ufshc_power_report(power, sizeof(power));
    assert(REPORTS("peak_requested=0 rises=1 requested_us=109000 vote_errors=0"));
    first = hc_take(false);
    assert(first && sends == before + 18);
    lck_mtx_lock(&hc_lock);
    hc_give(first);
    lck_mtx_unlock(&hc_lock);
    now_us = scheduled_us;
    reject_before_trigger[SN0] = 1;
    ufshc_power_idle(NULL, NULL);
    ufshc_power_report(power, sizeof(power));
    assert(REPORTS("peak_requested=0 rises=2 requested_us=159000 vote_errors=1"));
    assert(!ufs_bw_on);

    /* 5b. In Hibern8 the branches go off and CX and MX are given back; the next request has them first. */
    rcg(UFS_RCG_AXI, true, 5, 3); rcg(UFS_RCG_UNIPRO, true, 5, 3); rcg(UFS_RCG_ICE, true, 6, 5);
    ufshc_power_resident();
    assert(last_val[CX] == 5 && last_val[MX] == 5 && ufs_gate_call == &gate_call);
    for (unsigned i = 0; i < UFS_BRANCHES; i++) *ufs_gcc_register(ufs_gcc_page, ufs_branches[i]) = 0x4001;
    hc_auto_h8_active = true;
    lck_mtx_lock(&hc_lock);
    ufshc_power_may_gate();
    lck_mtx_unlock(&hc_lock);
    first = hc_take(false);
    panel_off = true;                                   /* the storage rests sooner with the panel off */
    lck_mtx_lock(&hc_lock);
    hc_give(first);
    lck_mtx_unlock(&hc_lock);
    assert(scheduled_us == now_us + 10000);
    panel_off = false;
    now_us = scheduled_us;
    ufshc_power_idle(NULL, NULL);
    assert(gate_us == now_us && !annibale_ufs_at_rest());
    ufshc_power_gate(NULL, NULL);                       /* the link is still awake: looked at again */
    assert(!ufs_gated && last_val[CX] == 5 && !annibale_ufs_at_rest());
    h8_entered++;
    status_word = 1;
    ufshc_power_gate(NULL, NULL);                       /* an interrupt is on its way */
    assert(!ufs_gated);
    status_word = 0;
    ufshc_power_gate(NULL, NULL);
    assert(ufs_gated && last_val[CX] == 0 && last_val[MX] == 0 && annibale_ufs_at_rest());
    for (unsigned i = 0; i < UFS_BRANCHES; i++) assert(*ufs_gcc_register(ufs_gcc_page, ufs_branches[i]) == 0x4000);
    now_us += 1000;
    ufshc_power_report(power, sizeof(power));
    assert(strstr(power, "gated=1 gates=1 gated_us=1000 ") != NULL);
    first = hc_take(false);
    assert(first && !ufs_gated && last_val[CX] == 5 && last_val[MX] == 5 && last_val[MC0] == BCM(0, 0x3fff));
    for (unsigned i = 0; i < UFS_BRANCHES; i++) assert(*ufs_gcc_register(ufs_gcc_page, ufs_branches[i]) == 0x4001);
    ufshc_power_gate(NULL, NULL);                       /* a late look finds a user */
    assert(!ufs_gated && !annibale_ufs_at_rest());
    h8_left++;
    lck_mtx_lock(&hc_lock);
    hc_give(first);
    lck_mtx_unlock(&hc_lock);
    now_us = scheduled_us;
    ufshc_power_idle(NULL, NULL);
    h8_entered++;
    ufshc_power_gate(NULL, NULL);
    assert(ufs_gated);
    ufshc_power_late();                                 /* a panic, or the end: no locks, and never again */
    assert(!ufs_gated && late_sends == 1 && last_val[CX] == 5 && last_val[MX] == 5);
    ufshc_power_gate(NULL, NULL);
    assert(!ufs_gated && !annibale_ufs_at_rest());       /* clocks on: the chip does not sleep over it */

    /* The fault watchdog. */
    hc_free = 2;
    first = hc_take(false);
    assert(first == &hc_slots[1] && ufs_bw_on);
    first->start_time = now_us;
    now_us += (TIMEOUT_MS + 1) * 1000ULL;
    hc_active_slots = 2;
    completion = 2;
    hc_watchdog(NULL, 0);
    assert(hc_pending_slots == 2 && !hc_dead && ufs_bw_on);
    hc_closed = false;
    watchdog_wakes = hc_pending_slots = completion = 0;
    doorbell = 2;
    hc_watchdog(NULL, 0);
    assert(hc_dead && hc_pending_slots == 0 && strstr(said, "watchdog: slot 1 hung") != NULL);
    lck_mtx_lock(&hc_lock);
    hc_give(first);
    lck_mtx_unlock(&hc_lock);
    now_us = scheduled_us;
    before = sends;
    hc_closed = false;
    ufshc_power_idle(NULL, NULL);
    assert(sends == before && ufs_bw_on);
    hc_dead = false;
    hc_closed = true;
    ufshc_power_idle(NULL, NULL);
    assert(sends == before && ufs_bw_on);
    hc_closed = false;

    /* 6. MPSS does not hold a proxy vote that was rejected before submission. */
    memset(rpmh_requests, 0, sizeof(rpmh_requests));
    const uint32_t mc0_proxy = 1u << (MPSS_PROXY_VOTES - 1);
    reject_before_trigger[MC0] = 1;
    before = sends;
    assert((mpss_take_proxy_votes() & mc0_proxy) == 0 && sends == before + 4);
    assert(ufshc_power_bandwidth(true));
    assert(last_val[MC0] == BCM(0, 0x3fff));
    assert(mpss_drop_proxy_votes());

    /* The existing vote remains part of other clients' aggregates if withdrawal never started. */
    assert((mpss_take_proxy_votes() & mc0_proxy) != 0);
    reject_before_trigger[MC0] = 1;
    assert(!mpss_drop_proxy_votes() && mpss_proxy_held == mc0_proxy);
    assert(ufshc_power_bandwidth(false) && last_val[MC0] == BCM(0x3fff, 0x3fff));
    assert(mpss_drop_proxy_votes() && last_val[MC0] == BCM(1, 1));

    /* An abandoned first request leaves neither a keepalive floor nor a slot reservation. */
    memset(rpmh_requests, 0, sizeof(rpmh_requests));
    reject_before_trigger[CE0] = 1;
    assert(!annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_MODEM, "CE0", 42, 42, true));
    assert(rpmh_requests[0].addr == 0);
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_UFS, "CE0", 0, 0, false));
    assert(last_val[CE0] == 0x40000000u);

    /* A timeout follows submission. The later aggregate still contains that intent. */
    memset(rpmh_requests, 0, sizeof(rpmh_requests));
    timeout_after_trigger[MC0] = 1;
    before = sends;
    assert((mpss_take_proxy_votes() & mc0_proxy) == 0 && sends == before + 5);
    assert(ufshc_power_bandwidth(true) && last_val[MC0] == BCM(0x3fff, 0x3fff));

    printf("ok  test-annibale-ufshc-power (DRV2 aggregation, keepalive, bcm_aggregate, UFS corner, bandwidth idle)\n");
    return 0;
}}
'''

with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / "test.c"
    exe = Path(tmp) / "test"
    src.write_text(harness)
    subprocess.run([
        "cc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", str(src), "-o", str(exe),
    ], check=True)
    subprocess.run([str(exe)], check=True)
