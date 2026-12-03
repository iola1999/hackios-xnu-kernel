#!/usr/bin/env python3
"""Check RTC source selection before the calendar is published to user space."""
from pathlib import Path
import subprocess
import tempfile


SOURCE = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale/annibale_ufs_rw.inc"
code = SOURCE.read_text()
rtc = code[code.index("\n\n", code.index("extern void clock_initialize_calendar(void);")):
           code.index("static uint32_t\nufs_ext4_block0(")]
sync = code[code.index("static void\nannibale_ufs_sync_rtc("):
            code.index("static const struct bdevsw ufs_bdevsw")]

HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define Z_WAITOK 0
typedef unsigned long clock_sec_t;
typedef unsigned int clock_usec_t;

static const char *supplied_epoch;
static uint64_t offset_ms = 1800000000123ULL;
static unsigned reads, calendar_calls;
static clock_sec_t utc_sec;
static clock_usec_t utc_usec;

static bool PE_parse_boot_arg_str(const char *name, char *buf, size_t len)
{
    assert(!strcmp(name, "boot_epoch"));
    if (supplied_epoch == NULL) return false;
    snprintf(buf, len, "%s", supplied_epoch);
    return true;
}

static void *kalloc_data(size_t size, int flags)
{
    (void)flags;
    return malloc(size);
}

static void kfree_data(void *buf, size_t size)
{
    (void)size;
    free(buf);
}

static int annibale_ufs_part_read(const char *part, uint64_t offset, void *buf, uint64_t len)
{
    assert(!strcmp(part, "persist"));
    reads++;
    if (offset == 0) {
        assert(len == 4096);
        memset(buf, 0, len);
        uint8_t *super = (uint8_t *)buf + 1024;
        super[0x18] = 2;
        super[0x28] = 32;
        super[0x38] = 0x53;
        super[0x39] = 0xef;
        super[0x58] = 128;
    } else {
        assert(offset == 8 * 4096 && len == sizeof(uint64_t));
        memcpy(buf, &offset_ms, sizeof(offset_ms));
    }
    return 0;
}

static uint32_t ufs_ext4_lookup(uint8_t *buf, uint32_t parent, const char *name,
    uint32_t inodes_per_group, uint16_t inode_size, uint16_t desc_size)
{
    (void)buf;
    assert(inodes_per_group == 32 && inode_size == 128 && desc_size == 32);
    if (parent == 2 && !strcmp(name, "time")) return 4;
    assert(parent == 4 && !strcmp(name, "ats_2"));
    return 5;
}

static uint32_t ufs_ext4_block0(uint32_t ino, uint32_t inodes_per_group,
    uint16_t inode_size, uint16_t desc_size)
{
    assert(ino == 5 && inodes_per_group == 32 && inode_size == 128 && desc_size == 32);
    return 8;
}

typedef uintptr_t vm_offset_t;
static uint32_t arb_core[0x3000 / 4], arb_obsrv[0x40 / 4];
static unsigned spmi_reads;

static bool annibale_platform_is_annibale(void) { return true; }

static vm_offset_t ml_io_map(vm_offset_t addr, size_t size)
{
    if (addr == 0x0c400000UL) {
        assert(size == 0x3000UL);
        return (vm_offset_t)arb_core;
    }
    assert(addr == 0x0c440000UL && size == 0x80000UL);
    return (vm_offset_t)arb_obsrv;
}

static void annibale_spmi_lock(void) { spmi_reads++; }
static void annibale_spmi_unlock(void)
{
    assert(arb_obsrv[(0x20 + 0x00) / 4] == 0x68000483);
}

@RTC@

static void PESetUTCTimeOfDay(clock_sec_t secs, clock_usec_t usecs)
{
    utc_sec = secs;
    utc_usec = usecs;
}

static void clock_initialize_calendar(void)
{
    assert(utc_sec != 0);
    calendar_calls++;
}

@SYNC@

static void expect(const char *argument, clock_sec_t secs, clock_usec_t usecs,
    unsigned part_reads, unsigned rtc_reads, unsigned updates)
{
    supplied_epoch = argument;
    utc_sec = 1;
    utc_usec = 0;
    reads = 0;
    spmi_reads = 0;
    calendar_calls = 0;
    annibale_ufs_sync_rtc();
    assert(utc_sec == secs && utc_usec == usecs);
    assert(reads == part_reads && spmi_reads == rtc_reads && calendar_calls == updates);
}

int main(void)
{
    arb_core[0] = 0x70000000;
    arb_core[1] = 2;
    arb_core[0x2000 / 4] = 0x06000;
    arb_core[0x2004 / 4] = 0x06100;
    arb_obsrv[(0x20 + 0x08) / 4] = 1;
    arb_obsrv[(0x20 + 0x18) / 4] = 120;

    expect("1801929600", 1801929600UL, 0, 0, 0, 1);
    expect("4102444799", 4102444799UL, 0, 0, 0, 1);
    const char *fallback[] = { NULL, "", "1", "-800000000", "1801929600x", "18019296000",
        "1801929600000000000000", "1699999999", "4102444800" };
    for (unsigned i = 0; i < sizeof(fallback) / sizeof(fallback[0]); i++) {
        expect(fallback[i], 1800000120UL, 123000, 2, 1, 1);
    }

    arb_obsrv[(0x20 + 0x18) / 4] = 0;
    expect(NULL, 1800000000UL, 123000, 2, 1, 1);
    arb_obsrv[(0x20 + 0x18) / 4] = 120;
    offset_ms = 4102444679999ULL; /* 2099-12-31 23:57:59.999 UTC before adding the 120 s counter */
    expect(NULL, 4102444799UL, 999000, 2, 1, 1);
    offset_ms++;
    expect(NULL, 1, 0, 2, 1, 0);
    offset_ms = UINT64_MAX;
    expect(NULL, 1, 0, 2, 1, 0);
    offset_ms = 1800000000123ULL;
    arb_obsrv[(0x20 + 0x08) / 4] = 0; /* timeout */
    expect(NULL, 1, 0, 2, 1, 0);
    arb_obsrv[(0x20 + 0x08) / 4] = 5; /* command done with error */
    expect(NULL, 1, 0, 2, 1, 0);
    arb_core[0x2000 / 4] = arb_core[0x2004 / 4] = 0; /* channel missing */
    expect(NULL, 1, 0, 2, 0, 0);
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="ufs-rtc-") as directory:
    scratch = Path(directory)
    source = scratch / "test.c"
    binary = scratch / "test"
    source.write_text(HARNESS.replace("@RTC@", rtc).replace("@SYNC@", sync))
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-format",
                    "-fsanitize=address,undefined", str(source), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True, stdout=subprocess.DEVNULL)
print("RTC: host epoch takes priority; only successful PMIC reads apply the persist offset")
