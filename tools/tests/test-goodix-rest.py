#!/usr/bin/env python3
"""Run the touch controller's rest (goodix_rest() of annibale_goodix.c) against a model of the chip and its pin."""
from pathlib import Path
import subprocess
import tempfile

BSD = Path(__file__).resolve().parents[2] / "xnu/files/bsd"
TEXT = (BSD / "dev/annibale/annibale_goodix.c").read_text()


def part(start, end):
    begin = TEXT.index(start)
    return TEXT[begin:TEXT.index(end, begin)]


FIXTURE = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/annibale_input.h>
#include <sys/annibale_wake_pin.h>
#define GOODIX_MAX_TOUCHES 10
#define GOODIX_STATUS_TOUCH 0x80
#define GOODIX_STATUS_REQUEST 0x40
#define GOODIX_STATUS_GESTURE 0x20
#define PIN_INT 162u
#define THREAD_UNINT 0
#define THREAD_AWAKENED 0
#define THREAD_CONTINUE_NULL NULL
typedef const void *event_t;
static volatile uint32_t int_rung;
static struct { bool down, seen; uint32_t missed, x, y; } contact[GOODIX_MAX_TOUCHES];
static const uint32_t touch_address = 0x10308;
static bool twice_the_rate, bad_sum;
static const char *report_rate;

/* ---- the chip: what it was told since its last reset, and the report that waits */
static uint8_t head[8];
static char told[256];          /* R reset, C coordinates, G look for a tap, S sleep, D/U a finger down and up, W wait */
static struct annibale_wake_pin *armed;
static void tell(char c) { size_t n = strlen(told); assert(n + 1 < sizeof(told)); told[n] = c; told[n + 1] = 0; }
static void touch_reset(void) { tell('R'); memset(head, 0, sizeof(head)); }
static bool goodix_command(uint8_t command, uint16_t data, unsigned bytes)
{
    switch (command) {
    case 0x90: assert(data == 2 && bytes == 2); return true;
    case 0x91: assert(data == 1 && bytes == 1); tell('C'); return true;
    case 0xa6: assert(data == 0xefff && bytes == 2); tell('G'); return true;
    case 0x84: assert(bytes == 0); tell('S'); return true;
    case 0xd2: assert(data == 5 && bytes == 1); return true;
    }
    assert(command == 0xc0); return true;
}
static bool goodix_read(uint32_t at, uint8_t *data, uint32_t n) { assert(at == touch_address && n == 8); memcpy(data, head, n); return true; }
static bool goodix_write(uint32_t at, const uint8_t *data, uint32_t n) { assert(at == touch_address && n == 1); head[0] = *data; return true; }
static bool goodix_checksum_ok(const uint8_t *data, uint32_t n) { assert(data[0] != 0 && n == 8); return !bad_sum; }
void annibale_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
    assert(finger == 0 && x == 32768 && y == 32768);
    tell(type == ANNIBALE_TOUCH_DOWN ? 'D' : 'U');
}

/* ---- the pin that wakes the phone, and the thread's wait, during which the next thing happens */
bool annibale_wake_pin_setup(struct annibale_wake_pin *p) { assert(p->gpio == 162 && p->pdc == 109 && p->intid == 652); return true; }
void annibale_wake_pin_arm(struct annibale_wake_pin *p) { assert(!p->armed); p->armed = true; armed = p; }
void annibale_wake_pin_disarm(struct annibale_wake_pin *p) { assert(p->armed); p->armed = false; armed = NULL; }
static const char *script;      /* t tap, f a touch report, r wants a reset, b garbled, x nothing to read, or a mode: T N O */
static bool woken;
static void thread_wakeup(event_t e) { assert(e == (event_t)&int_rung); woken = true; }
static void assert_wait_deadline(event_t e, int how, uint64_t deadline)
{
    (void)how;
    assert(e == (event_t)&int_rung && deadline == 0);
    woken = false;
}
static void clear_wait(int thread, int result) { (void)thread; (void)result; woken = true; }
static int current_thread(void) { return 0; }
static void happen(void);
static void thread_block(void *c) { (void)c; tell('W'); while (!woken) { happen(); } }
"""

MAIN = r"""
static void happen(void)
{
    char c = *script++;

    assert(c != 0);
    bad_sum = false;
    switch (c) {
    case 'T': annibale_goodix_mode(ANNIBALE_TOUCH_MODE_TAP); return;
    case 'N': annibale_goodix_mode(ANNIBALE_TOUCH_MODE_NONE); return;
    case 'O': annibale_goodix_mode(ANNIBALE_TOUCH_MODE_ON); return;
    case 't': head[0] = 0x20; break;
    case 'f': head[0] = 0x80; break;
    case 'r': head[0] = 0x40; break;
    case 'b': head[0] = 0x20; bad_sum = true; break;
    }
    assert(armed != NULL && armed->fell != NULL);
    armed->fell();
}

static void run(const char *what, const char *expected)
{
    told[0] = 0;
    script = what;
    happen();
    goodix_rest();
    if (strcmp(told, expected) != 0 || *script != 0 || armed != NULL) {
        fprintf(stderr, "%s: %s instead of %s\n", what, told, expected);
        assert(0);
    }
}

int main(void)
{
    run("TO", "GWRC");
    run("NO", "SWRC");                      /* (the pin is not armed: nothing can come) */
    run("TtO", "GWGDUWRC");                 /* a tap wakes the phone, once */
    run("TxO", "GWWRC");                    /* the pin's two interrupts for one report */
    run("TfO", "GWGWRC");                   /* a finger that was there before is no tap */
    run("TbO", "GWGWRC");
    run("TrtO", "GWRGWGDUWRC");
    run("TNTO", "GWRSWRGWRC");              /* only a reset ends a rest */
    contact[0].down = true; contact[0].x = contact[0].y = 32768;
    run("TO", "UGWRC");
    assert(!contact[0].down);
}
"""

with tempfile.TemporaryDirectory(prefix="goodix-rest-") as directory:
    source, binary = Path(directory) / "check.c", Path(directory) / "check"
    source.write_text(FIXTURE + "\n".join([
        part("#define GOODIX_CMD_SLEEP", "static bool\ngoodix_command("),
        part("static void\ngoodix_sync_fod_attn(", "/* What has been seen so far"),
        part("static void\nint_rang(void)", "static void\nint_arrived("),
        part("static uint32_t mode_asked", "#define GOODIX_ACTIVE_POLL_US"),
        part("/* The chip saw something", "/*\n * Idle look interval"),
    ]) + MAIN)
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wno-unused-function", "-fsanitize=address,undefined",
                    "-I", str(BSD), str(source), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=15)
print("PASS: the touch controller rests as iOS asks, a tap is told once, a reset brings it back")
