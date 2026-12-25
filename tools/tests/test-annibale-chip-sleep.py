#!/usr/bin/env python3
"""Who may keep the chip awake (annibale_rest.c), the pins that wake it (annibale_wake_pin.c), the votes that go with its sleep."""
from pathlib import Path
import re
import subprocess
import tempfile

BSD = Path(__file__).resolve().parents[2] / "xnu/files/bsd"
DRIVERS = BSD / "dev/annibale"
HEADERS = ("kern/clock.h", "kern/sched_prim.h", "os/atomic_private.h", "sys/systm.h")

COMMON = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <mach/mach_types.h>
#define os_atomic_load(p, order) (*(p))
#define os_atomic_store(p, v, order) (*(p) = (v))
#define os_atomic_or(p, v, order) (*(p) |= (v))
#define os_atomic_andnot(p, v, order) (*(p) &= ~(v))
"""

DECISION = COMMON + r"""
#define scnprintf snprintf
#define NSEC_PER_MSEC 1000000ull
#define THREAD_UNINT 0
#define THREAD_AWAKENED 0
#define THREAD_CONTINUE_NULL NULL
#define CTLTYPE_STRING 0
#define CTLFLAG_RD 0
#define CTLFLAG_LOCKED 0
#define OID_AUTO 0
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define SYSCTL_DECL(x) extern int x
#define SYSCTL_PROC(tree, n, name, kind, a, b, handler, c, d) int (*const name##_node)(struct sysctl_oid *, void *, int, struct sysctl_req *) = handler
#define SYSCTL_OUT(r, p, n) (memcpy((r)->text, p, n), 0)
typedef const volatile void *event_t;
struct sysctl_oid;
struct sysctl_req { char text[600]; };
static uint64_t now = 1000000007;
static uint64_t mach_absolute_time(void) { return now; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns; }
static unsigned waits, clears, blocks, wakeups;
static uint64_t deadline;
static bool on_meanwhile;
static void assert_wait_deadline(event_t e, int how, uint64_t d);
#define thread_wakeup(e) ((void)(e), wakeups++)
#define clear_wait(t, r) (clears++)
#define thread_block(c) (blocks++)
#define KERNEL 1
#include "annibale_rest.c"
static void assert_wait_deadline(event_t e, int how, uint64_t d)
{ (void)how; assert(e == &panel_off); waits++; deadline = d; if (on_meanwhile) panel_off = false; }

static bool ufs_rests = true, link_rests = true, votes_ready = true, starts = true, loader_rests;
static int external;
static unsigned pin_armed;
static bool (*ask)(bool *), soon;
static bool may(void) { soon = false; return ask(&soon); }
static void (*woken)(void);
void annibale_haptic_panel(void) {}
static unsigned nfc_panel_calls, fp_panel_calls;
static bool nfc_panel_last, fp_panel_last;
void annibale_nfc_panel(bool on) { nfc_panel_calls++; nfc_panel_last = on; }
void annibale_fp_panel(bool on) { fp_panel_calls++; fp_panel_last = on; }
bool annibale_ufs_at_rest(void) { return ufs_rests; }
int annibale_battery_external(void) { return external; }
bool loader_live_usb_rests(void) { return loader_rests; }
void psci_smp_let_system_sleep(bool (*m)(bool *), void (*w)(void)) { ask = m; woken = w; }
bool mhi_pcie_link_may_sleep(void) { pin_armed += link_rests; return link_rests; }
void mhi_pcie_link_woken(void) { assert(pin_armed); pin_armed--; }
size_t psci_smp_wakers(char *text, size_t size) { return (size_t)snprintf(text, size, " 27:3"); }
bool annibale_rpmh_sleep_start(void) { return starts; }
bool annibale_rpmh_sleep_ready(void) { return votes_ready; }

int main(void)
{
    struct sysctl_req req;

    starts = false; annibale_rest_start(); assert(!ask); starts = true; annibale_rest_start(); assert(ask && woken);
    /* the display, the GPU and the SoCCP have to say that they rest; each of the others that it works */
    assert(!may()); annibale_display_busy(false); assert(!may()); annibale_busy(ANNIBALE_BUSY_GPU, false);
    assert(!may()); annibale_busy(ANNIBALE_BUSY_SOCCP, false);  /* the bus would never come back */
    assert(may() && pin_armed == 1); woken(); assert(!pin_armed);
    for (unsigned who = 0; who < ANNIBALE_BUSY_STORAGE; who++) {
        annibale_busy(who, true); annibale_busy(who, true); assert(!may() && !soon && !pin_armed);
        annibale_busy(who, false); assert(may()); woken();
    }
    ufs_rests = false; assert(!may() && !soon); ufs_rests = true;
    external = 1; assert(!may() && annibale_usb_in_use()); loader_rests = true; assert(may() && !annibale_usb_in_use()); woken();
    /* the link is asked last, and let go if the votes are not ready after it; nobody says when either changes */
    link_rests = false; assert(!may() && soon && !pin_armed); link_rests = true;
    votes_ready = false; assert(!may() && soon && !pin_armed); votes_ready = true;
    annibale_busy(ANNIBALE_BUSY_SPEAKER, true); assert(!may());
    chip_sleep_sysctl(NULL, NULL, 0, &req);
    assert(!strcmp(req.text, "slept 15; kept awake display 2 gpu 3 camera 1 video 1 pcie 2 speaker* 2 microphone 1 ipa 1 bluetooth 1 soccp 4 modem 1 infrared 1 nfc 1 storage 1 cable 1 votes 1; woken by 27:3"));

    /* the loops: their own time with the panel on; with it off the common beat, and the panel ends the wait */
    annibale_panel_power(true); assert(annibale_rest_deadline(20, 1000) == now + 20 * NSEC_PER_MSEC);
    assert(nfc_panel_calls == 1 && nfc_panel_last == true && fp_panel_calls == 1 && fp_panel_last == true);
    annibale_panel_power(false); uint64_t d = annibale_rest_deadline(20, 1000);
    assert(nfc_panel_calls == 2 && nfc_panel_last == false && fp_panel_calls == 2 && fp_panel_last == false);
    assert(d % (250 * NSEC_PER_MSEC) == 0 && d >= now + 1000 * NSEC_PER_MSEC && d < now + 1250 * NSEC_PER_MSEC);
    annibale_rest(20, 1000); assert(waits == 1 && blocks == 1 && deadline == d);
    on_meanwhile = true; annibale_rest(20, 1000); assert(clears == 1 && blocks == 1);
    assert(wakeups == 1); annibale_panel_power(true); assert(wakeups == 2);
    return 0;
}
"""

PIN = COMMON + r"""
#define PIN_PAGE 0xf167000ul            /* GPIO 103 */
#define PDC_PAGE 0xb220000ul
static uint32_t pin_page[0x400], pdc_page[0x400];
typedef void (*fell_t)(void *, uint32_t);
static fell_t handler; static void *handler_context;
static bool masked, pending, attach_ok = true;
static unsigned falls;
vm_offset_t ml_io_map(vm_offset_t at, vm_size_t size)
{ assert(size == 0x1000 && (at == PIN_PAGE || at == PDC_PAGE)); return (vm_offset_t)(at == PIN_PAGE ? pin_page : pdc_page); }
kern_return_t gic_v3_spi_attach(uint32_t id, bool edge, void (*h)(void *, uint32_t), void *c)
{ assert(id == 750 && edge); handler = h; handler_context = c; masked = false; return attach_ok ? KERN_SUCCESS : 5; }
void gic_v3_spi_mask(uint32_t id) { assert(id == 750); masked = true; }
/* nothing old may be left when the interrupt is let through, and the PDC has to watch already */
#define WORD pdc_page[(0x110 + 4 * 131) / 4]
void gic_v3_spi_unmask(uint32_t id) { assert(id == 750 && masked && !pending && WORD == 0xa); masked = false; }
void gic_v3_spi_forget(uint32_t id) { assert(id == 750 && WORD == 0xa); pending = false; }
bool gic_v3_spi_state(uint32_t id, unsigned *e, unsigned *p) { assert(id == 750); *e = !masked; *p = pending; return true; }
#include "annibale_wake_pin.c"
static void fell(void) { falls++; }
static void deliver(void) { if (pending && !masked) { pending = false; handler(handler_context, 750); } }

int main(void)
{
    struct annibale_wake_pin p = { .gpio = 103, .pdc = 131, .intid = 750, .fell = fell };

    assert(!annibale_wake_pin_setup(&p) && !p.pin);     /* a pin without the bit that says it can */
    pin_page[2] = 1u << 6; assert(annibale_wake_pin_setup(&p) && p.pin && masked && pin_page[2] == 0xc0 && WORD == 2);
    assert(annibale_wake_pin_setup(&p));
    pin_page[1] = 1; assert(annibale_wake_pin_high(&p)); pin_page[1] = 2; assert(!annibale_wake_pin_high(&p));
    /* the PDC hands falls on while the pin is not armed; none of them counts */
    pending = true; deliver(); assert(!falls);
    annibale_wake_pin_arm(&p); assert(WORD == 0xa && !masked); deliver(); assert(!falls);
    pending = true; deliver(); assert(falls == 1 && masked);
    pending = true; deliver(); assert(falls == 1);      /* once for each time */
    pending = false; annibale_wake_pin_disarm(&p); assert(WORD == 2 && masked);
    /* it fell just before it is disarmed: the handler comes, and masks it */
    annibale_wake_pin_arm(&p); pending = true; annibale_wake_pin_disarm(&p); assert(!masked); deliver(); assert(falls == 2 && masked);
    annibale_wake_pin_disarm(&p); annibale_wake_pin_arm(&p); annibale_wake_pin_arm(&p); assert(!masked);
    return 0;
}
"""


def main():
    with tempfile.TemporaryDirectory(prefix="chip-sleep-") as directory:
        directory = Path(directory)
        for name in HEADERS:
            (directory / name).parent.mkdir(exist_ok=True)
            (directory / name).write_text("")
        (directory / "sys/sysctl.h").write_text("")
        for name, text in (("decision", DECISION), ("pin", PIN)):
            source, binary = directory / (name + ".c"), directory / name
            source.write_text(text)
            subprocess.run(["clang", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-I", str(directory),
                            "-I", str(DRIVERS), "-I", str(BSD), str(source), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30)
    print("the chip's sleep: who keeps it awake, the order of the questions, the common beat, wake pins: PASS")


if __name__ == "__main__":
    main()
