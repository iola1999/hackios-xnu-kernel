#!/usr/bin/env python3
"""Replay acknowledged GICv3 INTIDs through the production IRQ handler."""
from pathlib import Path
import re
import subprocess
import tempfile

SRC = Path(__file__).resolve().parents[2] / "xnu/files/osfmk/arm64/gic_v3_irq.c"

HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define TRUE true
#define ISB_SY 0
#define __builtin_arm_isb(...) ((void)0)
#define __builtin_arm_rsr64(reg) read_iar()
#define __builtin_arm_wsr64(reg, value) write_eoir(value)
#define os_atomic_inc(ptr, order) (++*(ptr))

static uint64_t gic_active_iar[1], gic_unhandled_count, gic_unhandled_lpis[1];
static uint32_t gic_last_unhandled, masked;
static uint64_t pending[3], eoir[3];
static unsigned reads, completions, timers;
static struct { int cpu_decrementer; } cpu_data;
#define getCpuDatap() (&cpu_data)

static uint64_t read_iar(void)
{
    assert(reads < sizeof(pending) / sizeof(*pending));
    return pending[reads++];
}

static void write_eoir(uint64_t value)
{
    assert(completions < sizeof(eoir) / sizeof(*eoir));
    assert(gic_active_iar[0] == (value | GIC_IAR_TAKEN));
    eoir[completions++] = value;
}

static int cpu_number(void) { return 0; }
static void gic_prof_sample(int cpu) { assert(cpu == 0); }
static void rtclock_intr(bool intr) { assert(intr); timers++; }
static void gic_mask(uint32_t intid) { assert(intid < 1020); masked = intid; }
static bool gic_spi_handle(uint32_t intid, int cpu)
{
    assert(intid < 1020 && cpu == 0);
    return false;
}
static void gic_count_signal(int cpu) { assert(cpu == 0); }
static void cpu_signal_handler(void) {}
static void psci_smp_stop_here(void) {}
"""

QUEUE_HARNESS = r"""
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef int kern_return_t;
enum { KERN_SUCCESS, KERN_NOT_SUPPORTED, KERN_RESOURCE_SHORTAGE, KERN_FAILURE, KERN_MEMORY_ERROR };
#define round_page(n) (((n) + 4095) & ~4095UL)
#define VM_WIMG_IO 1
#define VM_PROT_DEFAULT 3
#define KMA_KOBJECT 1
#define KMA_ZERO 2
#define KMA_DATA 4
#define VM_KERN_MEMORY_IOKIT 1
#define kernel_map 0
#define os_atomic_cmpxchg(ptr, old, new, order) (*(ptr) == (old) && (*(ptr) = (new), true))
#define os_atomic_load(ptr, order) (*(ptr))
#define os_atomic_store(ptr, value, order) (*(ptr) = (value))

static unsigned gic_its_queue_state;
enum { GIC_ITS_QUEUE_IDLE, GIC_ITS_QUEUE_ACTIVE, GIC_ITS_QUEUE_CLOSED };
static vm_offset_t gicr_cpu_base[] = { 0x1000 };
static uint32_t armed;
static unsigned frees;
static bool mapped;
static kern_return_t sync_result;
bool gic_v3_its_queue_close(void);

static bool PE_parse_boot_argn(const char *name, void *dst, size_t len)
{
    assert(strcmp(name, "gic_its_queue_test") == 0 && len == sizeof(armed));
    memcpy(dst, &armed, len);
    return armed != 0;
}
static bool gic_v3_annibale_has_its(void) { return true; }
static kern_return_t kmem_alloc_contig(int map, vm_offset_t *va, vm_size_t size, uint64_t align,
    int max_pnum, int pnum_mask, int flags, int tag)
{
    (void)map; (void)max_pnum; (void)pnum_mask; (void)flags; (void)tag;
    assert(size == 65536 && align == 65535);
    *va = 0x10000;
    return KERN_SUCCESS;
}
static uint64_t ml_vtophys(vm_offset_t va) { return va; }
static void kmem_free(int map, vm_offset_t va, vm_size_t size)
{
    (void)map; (void)va; (void)size;
    assert(!mapped && !gic_v3_its_queue_close());
    frees++;
}
static vm_offset_t io_map(vm_offset_t pa, vm_size_t size, int wimg, int prot, bool unmappable)
{
    (void)size; (void)wimg;
    assert(unmappable && prot == VM_PROT_DEFAULT && !mapped);
    mapped = true;
    return pa;
}
static void ml_io_unmap(vm_offset_t va, vm_size_t size)
{
    (void)va; (void)size;
    assert(mapped);
    mapped = false;
}
static kern_return_t gic_its_queue_sync(vm_offset_t its, vm_offset_t queue, uint64_t pa)
{
    (void)its; (void)queue; (void)pa;
    assert(mapped && !gic_v3_its_queue_close());
    return sync_result;
}
"""

CASES = r"""
int main(void)
{
    pending[0] = 8192;
    pending[1] = 27;
    pending[2] = 1023;
    gic_irq_handler(0, 0, 0, 0);
    assert(reads == 1 && completions == 1 && eoir[0] == 8192);
    assert(gic_active_iar[0] == 0 && gic_unhandled_lpis[0] == 1);
    assert(masked == 0 && gic_unhandled_count == 0);

    gic_irq_handler(0, 0, 0, 0);
    assert(reads == 3 && completions == 2 && eoir[1] == 27 && timers == 1);
    assert(gic_active_iar[0] == 0);

    for (unsigned id = 1020; id <= 1023; id++) {
        reads = completions = 0;
        pending[0] = id;
        gic_irq_handler(0, 0, 0, 0);
        assert(reads == 1 && completions == 0 && gic_active_iar[0] == 0);
    }

    reads = completions = 0;
    pending[0] = 172;
    pending[1] = 1023;
    gic_irq_handler(0, 0, 0, 0);
    assert(reads == 2 && completions == 1 && eoir[0] == 172);
    assert(masked == 172 && gic_unhandled_count == 1 && gic_last_unhandled == 172);
    assert(gic_unhandled_lpis[0] == 1 && gic_active_iar[0] == 0);

    assert(gic_v3_its_queue_test() == KERN_NOT_SUPPORTED && frees == 0);
    armed = 1;
    assert(gic_v3_its_queue_test() == KERN_SUCCESS && frees == 1 && !mapped);
    assert(gic_v3_its_queue_close());
    assert(gic_v3_its_queue_test() == KERN_RESOURCE_SHORTAGE && frees == 1);

    gic_its_queue_state = GIC_ITS_QUEUE_IDLE;
    sync_result = KERN_MEMORY_ERROR;
    assert(gic_v3_its_queue_test() == KERN_MEMORY_ERROR && frees == 1 && !mapped);
    assert(!gic_v3_its_queue_close());
    assert(gic_v3_its_queue_test() == KERN_RESOURCE_SHORTAGE && frees == 1);
}
"""

source = SRC.read_text()
macros = "\n".join(re.findall(
    r"^#define (?:GIC_(?:SGI_\w+|INTID_\w+|IAR_TAKEN)|GITS_\w+(?:\(n\))?|ANNIBALE_GITS_PHYS)\s+[^\n]+",
    source, re.M))


def function(signature):
    return source[source.index(signature):].split("\n}\n", 1)[0] + "\n}\n"


with tempfile.TemporaryDirectory() as directory:
    fixture = Path(directory) / "irq.c"
    binary = fixture.with_suffix("")
    fixture.write_text(macros + "\n" + HARNESS + QUEUE_HARNESS + function("static void\ngic_irq_handler(")
                       + function("bool\ngic_v3_its_queue_close(") + function("kern_return_t\ngic_v3_its_queue_test(")
                       + CASES)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    str(fixture), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("GICv3 IRQ dispatch and vITS command queue ownership passed")
