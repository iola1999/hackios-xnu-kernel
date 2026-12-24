#!/usr/bin/env python3
"""Host ASan+UBSan tests of the K90's infrared LED (annibale_ir_wave.h and annibale_ir.c).

The waveform is compared word by word with a separate model of the vendor HAL's arithmetic, and with the
two samples worked out by hand in docs/plan/2026-12-20-nonstandard-peripherals-design.md (3.3). The driver
is compiled as it is against a fake serial engine with its DMA, for the ways a frame can end.
"""
from pathlib import Path
import random
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
FILES = ROOT / "xnu/files/bsd"
DRIVER = (FILES / "dev/annibale/annibale_ir.c").read_text()

WAVE = r"""
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/annibale_ir.h>
#include "annibale_ir_wave.h"
/* a line in: HZ COUNT US...; a line out: ERRNO, or 0 PERIOD HIGH SAMPLES WORDS and the words */
int main(void) {
    static struct annibale_ir_frame f;
    while (scanf("%u %u", &f.carrier_hz, &f.count) == 2) {
        struct ir_wave w;
        for (uint32_t i = 0, us; i < f.count; i++) {
            if (scanf("%u", &us) != 1) return 1;
            if (i < ANNIBALE_IR_TIMES_MAX) f.times_us[i] = us;
        }
        int error = ir_wave_plan(&f, &w);
        if (error) { printf("%s\n", error == EINVAL ? "EINVAL" : error == EMSGSIZE ? "EMSGSIZE" : "?"); continue; }
        uint32_t *words = malloc(w.words * 4);
        ir_wave_render(&f, &w, words);
        printf("0 %u %u %u %u", w.period, w.high, w.samples, w.words);
        for (uint32_t i = 0; i < w.words; i++) printf(" %x", words[i]);
        printf("\n");
        free(words);
    }
    return 0;
}
"""


def vendor(hz, times):
    """consumerir.qcom.so, from its disassembly: 0x4234 to 0x442c."""
    ends, total = [], -5
    for us in times:
        total += us
        ends.append(total)
    samples = ends[-1] * 1920 // 1000
    period = (1920000 + hz // 2) // hz
    high = 10 * period // 25
    bits, j, phase = [], 0, 0
    for i in range(samples):
        while ends[j] < i * 1000 // 1920:
            j += 1
        if j & 1:
            phase = 0
            bits.append(0)
        else:
            bits.append(int(phase < high))
            phase = (phase + 1) % period
    return period, high, bits


def nec(*data):
    times = [9000, 4500]
    for byte in data:
        for bit in range(8):
            times += [560, 1690 if byte >> bit & 1 else 560]
    return times + [560]


def test_wave(exe):
    rng = random.Random(90)
    good = [(38000, [100, 100, 100]), (38000, nec(0x20, 0xDF, 0x10, 0xEF)), (38000, [6]), (56000, [10000]),
            (36000, [10000, 590000]), (30000, [500, 600] * 256)]
    good += [(hz, [562] * 3) for hz in (30000, 33000, 36000, 38000, 40000, 56000)]
    # transfers whose last sample is the last bit of a word, and one either side
    good += [(38000, [5 + us]) for us in (50, 100, 150)]
    good += [(rng.randint(30000, 56000), [rng.randint(6, 3000) for _ in range(rng.randint(1, 60))]) for _ in range(40)]
    bad = [((29999, [100]), "EINVAL"), ((56001, [100]), "EINVAL"), ((38000, []), "EINVAL"), ((38000, [100] * 513), "EINVAL"),
           ((38000, [5]), "EINVAL"), ((38000, [100, 0, 100]), "EINVAL"), ((38000, [10001]), "EMSGSIZE"),
           ((38000, [100, 599901]), "EMSGSIZE"), ((38000, [100, 4294967295, 100]), "EMSGSIZE")]
    text = "".join(f"{hz} {len(t)} {' '.join(map(str, t))}\n" for hz, t in good + [b[0] for b in bad])
    lines = subprocess.run([exe], input=text, capture_output=True, text=True, check=True).stdout.splitlines()
    assert len(lines) == len(good) + len(bad)
    results = []
    for (hz, times), line in zip(good, lines):
        error, period, high, samples, words, *data = line.split()
        want_period, want_high, bits = vendor(hz, times)
        assert (error, int(period), int(high), int(samples)) == ("0", want_period, want_high, len(bits)), (hz, times[:6])
        got = "".join(f"{int(word, 16):032b}" for word in data)
        assert len(data) == int(words) and len(got) > len(bits), "no dark sample after the last"
        assert got == "".join(map(str, bits)).ljust(len(got), "0"), (hz, times[:6])
        results.append((int(samples), got.count("1"), data[:3]))
    assert results[0] == (566, 160, ["fffff000", "1fff", "fe000000"])
    assert results[1] == (130512, 20773, ["fffff000", "1fff", "fe000000"])
    for (_, want), line in zip(bad, lines[len(good):]):
        assert line == want, (line, want)
    print(f"wave: {len(good)} frames as the vendor's, {len(bad)} refused")


MOCK = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#undef __unused
#define __unused __attribute__((unused))
typedef uintptr_t vm_offset_t; typedef size_t vm_size_t; typedef int kern_return_t;
struct proc;
#define KERN_SUCCESS 0
#define NSEC_PER_USEC 1000ull
#define NSEC_PER_MSEC 1000000ull
#define OS_FALLTHROUGH __attribute__((fallthrough))
#define LCK_GRP_DECLARE(n, s) int n __unused
#define LCK_MTX_DECLARE(n, g) int n
#define PAGE_MASK 0x3ffful
#define round_page(x) (((x) + PAGE_MASK) & ~PAGE_MASK)
#define KMA_KOBJECT 1
#define KMA_ZERO 2
#define KMA_DATA 4
#define VM_KERN_MEMORY_IOKIT 3
#define kernel_map NULL
#define DEVFS_CHAR 0
#define UID_ROOT 0
#define GID_WHEEL 0
#define printf(...) ((void)0)
struct cdevsw { void *d_open, *d_close, *d_read, *d_write, *d_ioctl, *d_stop, *d_reset, *d_select, *d_mmap, *d_strategy; int d_type; };
#define eno_rdwrt NULL
#define eno_stop NULL
#define eno_reset NULL
#define eno_select NULL
#define eno_mmap NULL
#define eno_strat NULL
static int boot_arg = -1, nodes, node_mode;
enum annibale_busy { ANNIBALE_BUSY_INFRARED = 1 };
static int busy;
static void annibale_busy(enum annibale_busy who, bool on) { assert(who == ANNIBALE_BUSY_INFRARED); busy = on; }
static bool annibale_platform_is_annibale(void) { return true; }
static bool PE_parse_boot_argn(const char *n, void *v, size_t s) { assert(!strcmp(n, "ir")); if (boot_arg < 0) return false; memcpy(v, &boot_arg, s); return true; }
static int cdevsw_add(int i, const struct cdevsw *d) { return 40; }
static void *devfs_make_node(dev_t d, int c, int u, int g, int mode, const char *n) { nodes++; node_mode = mode; return &nodes; }
static vm_offset_t buffer; static vm_size_t buffer_size, cleaned;
static kern_return_t kmem_alloc_contig(void *map, vm_offset_t *va, vm_size_t size, vm_offset_t mask, uint64_t top, uint64_t align, int flags, int tag) {
    assert(buffer == 0 && mask == PAGE_MASK && (size & PAGE_MASK) == 0 && size >= 36001 * 4);
    buffer_size = size; *va = buffer = (vm_offset_t)aligned_alloc(0x4000, size); memset((void *)buffer, 0, size);
    return KERN_SUCCESS;
}
#define PHYS 0x8c0004000ull
static uint64_t kvtophys(vm_offset_t va) { assert(va == buffer); return PHYS; }
static void CleanPoC_DcacheRegion(vm_offset_t va, size_t n) { assert(va == buffer && n <= buffer_size); cleaned = n; }
static int locked;
static void lck_mtx_lock(int *l) { assert(!locked); locked = 1; }
static void lck_mtx_unlock(int *l) { assert(locked); locked = 0; }

/* ---- the fake phone ---- */
enum { OK, SILENT, STUCK, UART, NO_DMA, BUSY, NO_RATE, BUS_OFF, ENGINE_OFF, ERROR, NO_ROUTE, SCENARIOS };
static int scenario;
static uint32_t gcc_regs[0x53000 / 4], pin_regs[0x4000 / 4], se_regs[0x4000 / 4];
#define GCC_BASE 0x10000000ul
#define PIN_BASE 0x20000000ul
#define SE_BASE  0x30000000ul
static uint64_t now, ends;                              /* ns, also mach_absolute_time() */
static uint32_t line[40000], line_words, se_accesses, routes;
static bool running;
bool annibale_apps_smmu_bypass(uint16_t stream) { assert(stream == 0x423); routes++; return scenario != NO_ROUTE; }
/* the engine at work: a word every 16.7 us, and the pins its own meanwhile */
static void work(void) {
    if (!running || ends == 0 || scenario == SILENT || scenario == STUCK) return;
    assert((pin_regs[0x400] & 0x3ff) == 0x084);
    if (scenario == ERROR) { running = false; se_regs[0xc40 / 4] |= 1u << 2; return; }
    if (now >= ends) { running = false; se_regs[0xc40 / 4] |= 3; se_regs[0x610 / 4] |= 1; }
}
static bool clocked(void) { return (gcc_regs[0x52010 / 4] & 0xf) == 0xf && scenario != BUS_OFF; }

static vm_offset_t ml_io_map(vm_offset_t p, vm_size_t s) {
    if (p == 0x100000) { assert(s <= sizeof(gcc_regs)); return GCC_BASE; }
    if (p == 0x0f11c000) { assert(s <= sizeof(pin_regs)); return PIN_BASE; }
    assert(p == 0x89c000 && s <= sizeof(se_regs)); return SE_BASE;
}
static uint32_t rd(vm_offset_t a) {
    if (a >= SE_BASE) {
        uint32_t r = a - SE_BASE;
        assert(clocked()); se_accesses++;
        assert(r < 0x1000);                                  /* the pages behind the first are the firmware's */
        work();
        if (r == 0x040) return scenario == BUSY || running;
        return se_regs[r / 4];
    }
    if (a >= PIN_BASE) return pin_regs[(a - PIN_BASE) / 4];
    uint32_t r = a - GCC_BASE, vote = gcc_regs[0x52010 / 4];
    if (r == 0x23298 || r == 0x2329c || r == 0x232a0) return clocked() ? 1 : 1u << 31;
    if (r == 0x1e8a8) return (vote & 1u << 17) && scenario != ENGINE_OFF ? 1 : 1u << 31;
    return gcc_regs[r / 4];
}
static void wr(vm_offset_t a, uint32_t v) {
    if (a >= SE_BASE) {
        uint32_t r = a - SE_BASE;
        assert(clocked()); se_accesses++;
        assert(r < 0x1000);
        if (r == 0xc3c) {
            assert(busy && running && ends == 0 && v == se_regs[0x26c / 4] * 4 && v <= cleaned && se_regs[0xc38 / 4] == 1);
            assert(((uint64_t)se_regs[0xc34 / 4] << 32 | se_regs[0xc30 / 4]) == PHYS && routes == 1);
            assert((se_regs[0x258 / 4] & 1) && se_regs[0xe18 / 4] == 0 && (se_regs[0xc4c / 4] & 7) == 7);
            memcpy(line, (void *)buffer, v); line_words = v / 4;
            ends = now + line_words * 16667ull;
        } else if (r == 0xc44) {
            se_regs[0xc40 / 4] &= ~v;
        } else if (r == 0xc58) {
            se_regs[0xc40 / 4] |= 1u << 3;
        } else if (r == 0x618) {
            se_regs[0x610 / 4] &= ~v;
        } else if (r == 0x600) {
            assert(v == 1u << 27 && !running && (gcc_regs[0x52010 / 4] & 1u << 17));
            assert(se_regs[0x260 / 4] == 0xbfbfe && se_regs[0x264 / 4] == 0x3fdfe && se_regs[0x268 / 4] == 28 && se_regs[0x254 / 4] == 2);
            assert(se_regs[0x07c / 4] == 3 && se_regs[0x048 / 4] == (10u << 4 | 1));
            running = true; ends = 0;
        } else if (r == 0x604) {
            assert((pin_regs[0x400] & 0x3c) == 0);      /* the light was put out before */
            if (scenario != STUCK) { running = false; se_regs[0x610 / 4] |= v == 4 ? 1u << 4 : 1u << 5; }
        } else {
            se_regs[r / 4] = v;
        }
        return;
    }
    if (a >= PIN_BASE) { pin_regs[(a - PIN_BASE) / 4] = v; return; }
    assert(a - GCC_BASE == 0x52010);                    /* nothing else of the clock controller is written */
    gcc_regs[0x52010 / 4] = v;
}
static void delay_for_interval(uint32_t n, uint64_t unit) { now += n * unit; }
static uint64_t mach_absolute_time(void) { return now; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *n) { *n = t; }
"""

CASES = r"""
static struct annibale_ir_frame frame;
static struct annibale_ir_status st;
static int call(u_long command, void *data) { return ir_ioctl(0, command, data, 0, NULL); }
static void idle_checks(bool engine_voted) {
    assert(!locked);
    assert(((gcc_regs[0x52010 / 4] >> 17) & 1) == engine_voted && busy == engine_voted);
    assert((gcc_regs[0x52010 / 4] & 0x300400) == 0x300400);    /* Bluetooth's, the camera's and PCIe's votes */
    for (int i = 0; i < 4; i++) {
        uint32_t pin = pin_regs[0x400 * i];
        assert((pin & 0x3ff) == 0 || (pin & 0x3ff) == 0x005);  /* asleep, or never touched */
        assert((pin & ~0x3ffu) == 0x2000);                     /* bits that are not the driver's */
    }
}
int main(int argc, char **argv) {
    static const int wants[SCENARIOS] = { 0, ETIMEDOUT, EIO, EIO, EIO, EIO, EIO, EIO, EIO, EIO, EIO };
    static const uint32_t steps[SCENARIOS] = { ANNIBALE_IR_STEP_OK, ANNIBALE_IR_STEP_TIMEOUT, ANNIBALE_IR_STEP_STUCK,
        ANNIBALE_IR_STEP_PROTOCOL, ANNIBALE_IR_STEP_DMA, ANNIBALE_IR_STEP_BUSY, ANNIBALE_IR_STEP_RATE,
        ANNIBALE_IR_STEP_BUS_CLOCK, ANNIBALE_IR_STEP_ENGINE_CLOCK, ANNIBALE_IR_STEP_TRANSFER, ANNIBALE_IR_STEP_MEMORY };
    scenario = atoi(argv[1]);
    gcc_regs[0x52010 / 4] = 0x300400;
    for (int i = 0; i < 4; i++) pin_regs[0x400 * i] = 0x2005;
    se_regs[0x068 / 4] = scenario == UART ? 0x204 : 0x10b;
    se_regs[0x064 / 4] = 1;                                  /* no FIFO, as on the phone */
    se_regs[0xe20 / 4] = scenario != NO_DMA;
    gcc_regs[(0x1e8b8 + 0x14) / 4] = 1;
    /* presets: 7.3728 MHz, 14.7456 MHz, 100 MHz, 19.2 MHz (the one that fits), 120 MHz */
    uint32_t cfg[8] = { 0x2601, 0x2601, 0x605, 0x001, 0x604, 0x605, 0x605, 0x605 };
    uint32_t m[2] = { 384, 768 };
    if (scenario == NO_RATE) cfg[3] = cfg[4] = 0x605;
    for (int i = 0; i < 8; i++) gcc_regs[(0x1e8b8 + 0x1c) / 4 + i] = cfg[i];
    for (int i = 0; i < 2; i++) { gcc_regs[(0x1e8b8 + 0x5c) / 4 + i] = m[i]; gcc_regs[(0x1e8b8 + 0x9c) / 4 + i] = ~(15625 - m[i]) & 0xffff; }

    boot_arg = 0; annibale_ir_init(); assert(nodes == 0);
    boot_arg = -1; annibale_ir_init(); assert(nodes == 1 && node_mode == 0666);
    assert(call(ANNIBALE_IR_STATUS, &st) == 0 && st.step == ANNIBALE_IR_STEP_NONE && se_accesses == 0);

    /* a look: the clocks come and go, the pins stay */
    assert(call(ANNIBALE_IR_PROBE, &st) == 0 && st.frames == 0 && line_words == 0);
    assert(st.pins[1] == 0x2005 && st.clock_vote == 0x300400 && pin_regs[0x400] == 0x2005);
    if (scenario == OK) assert(st.step == ANNIBALE_IR_STEP_OK && st.engine_hz == 19200000 && st.divider == 10 && st.source_hz[0] == 7372800 && st.source_hz[4] == 120000000);
    idle_checks(false);

    frame.carrier_hz = 38000; frame.count = 67;
    for (uint32_t i = 0; i < 67; i++) frame.times_us[i] = i == 0 ? 9000 : i == 1 ? 4500 : 560;
    int got = call(ANNIBALE_IR_SEND, &frame);
    assert(got == wants[scenario]);
    assert(call(ANNIBALE_IR_STATUS, &st) == 0 && st.step == steps[scenario] && st.frames == 1 && st.errors == (scenario != OK));
    idle_checks(scenario == STUCK);
    if (scenario == BUS_OFF) assert(se_accesses == 0);
    if (scenario == OK) {
        struct ir_wave w;
        assert(ir_wave_plan(&frame, &w) == 0);
        uint32_t *want = malloc(w.words * 4);
        ir_wave_render(&frame, &w, want);
        assert(line_words == w.words && !memcmp(line, want, w.words * 4));
        free(want);
        assert(st.fifo_off == 1 && st.dma_on == 1 && st.dma_status == 3 && st.elapsed_us > w.words * 16 && st.elapsed_us < w.words * 17 + 2000);
        /* a second one after the first, and a refused one that touches nothing */
        line_words = 0;
        assert(call(ANNIBALE_IR_SEND, &frame) == 0 && line_words == w.words && routes == 1);
        frame.count = 0; se_accesses = 0;
        assert(call(ANNIBALE_IR_SEND, &frame) == EINVAL && se_accesses == 0);
        assert(call(0, &st) == ENOTTY);
    }
    if (scenario == STUCK) {
        se_accesses = 0;
        assert(call(ANNIBALE_IR_SEND, &frame) == EIO && call(ANNIBALE_IR_PROBE, &st) == 0 && se_accesses == 0);
    }
    /* the run ending with nothing on its way, and with a frame */
    se_accesses = 0; annibale_ir_quiesce(); assert(se_accesses == 0);
    if (scenario == OK) {
        engine_on(); pins(PIN_SPI); running = true; ends = 0;
        annibale_ir_quiesce();
        assert((pin_regs[0x400] & 0x3ff) == 0 && !running);
    }
    return 0;
}
"""


def driver_source():
    source = re.sub(r"^#include <(?!sys/annibale_ir\.h)[^>]+>\n", "", DRIVER, flags=re.M)
    source = re.sub(r"^extern [^;]*(?:ml_io_map|CleanPoC_DcacheRegion|kvtophys)\([^;]*;\n", "", source, flags=re.M)
    source, count = re.subn(r"static (?:uint32_t\nrd|void\nwr)\(vm_offset_t address.*?\n}\n", "", source, flags=re.S)
    assert count == 2
    return MOCK + source + CASES


def main():
    flags = ["-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-unused-function",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", f"-I{FILES}", f"-I{FILES / 'dev/annibale'}"]
    with tempfile.TemporaryDirectory() as tmp:
        for name, text in (("wave", WAVE), ("driver", driver_source())):
            path = Path(tmp) / f"{name}.c"
            path.write_text(text)
            subprocess.run(["cc", *flags, "-o", str(path.with_suffix("")), str(path)], check=True)
        test_wave(Path(tmp) / "wave")
        for scenario in range(11):
            subprocess.run([Path(tmp) / "driver", str(scenario)], check=True)
        print("driver: 11 ways a frame ends")


if __name__ == "__main__":
    main()
