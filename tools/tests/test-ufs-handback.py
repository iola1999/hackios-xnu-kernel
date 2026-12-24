#!/usr/bin/env python3
"""Exercise UFS transfer-list hand-back and boot-time UIC command ownership."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]

kernel = (ROOT / "xnu/files/bsd/dev/annibale/annibale_ufshc.c").read_text()
rw = (ROOT / "xnu/files/bsd/dev/annibale/annibale_ufshc_rw.inc").read_text()
intr = (ROOT / "xnu/files/bsd/dev/annibale/annibale_ufshc_intr.inc").read_text()
uic = (ROOT / "xnu/files/bsd/dev/annibale/annibale_ufshc_uic.inc").read_text()
loader = (ROOT / "xnuloader/loader_03_ufs_block_watch.inc").read_text()


def routine(text, name, result, storage="static "):
    start = text.index(f"{storage}{result}\n{name}(")
    return text[start:text.index("\n}", start) + 2]


uic_constants = "\n".join(line for line in (kernel + intr).splitlines()
                          if line.startswith(("#define UFSHC_UIC", "#define UIC_", "#define HCS_UCRDY",
                                              "#define HCS_UPMCRS", "#define MPHY_TX_FSM_", "#define IS_FATAL",
                                              "#define UFSHC_IS_UCCS", "#define UFSHC_IS_UH", "#define UFSHC_IS_AH8",
                                              "#define UFSHC_IE_", "#define CAP_AH8",
                                              "#define UFSHC_CAP ", "#define UFSHC_AHIT ", "#define BLOCK ",
                                              "#define UFSHC_QCOM_", "#define UFSHC_HCS ", "#define AHIT_",
                                              "#define H8_HAND_BACK_US")))
HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BASE 0x50
#define BASE_HI 0x54
#define DB 0x58
#define CLEAR 0x5c
#define RUN 0x60
#define CNR 0x64
#define TASK_DB 0x78
#define UFSHC_UTRLBA BASE
#define UFSHC_UTRLBAU BASE_HI
#define UFSHC_UTRLDBR DB
#define UFSHC_UTRLCLR CLEAR
#define UFSHC_UTRLRSR RUN
#define UFSHC_UTRLCNR CNR
#define UFSHC_UTMRLDBR TASK_DB
#define UFSHC_IS 0x20
#define UFSHC_IE 0x24
#define HC_UTRLBA BASE
#define HC_UTRLBAU BASE_HI
#define HC_UTRLDBR DB
#define HC_UTRLCLR CLEAR
#define HC_UTRLRSR RUN
#define HC_UTRLCNR CNR
#define HC_UTMRLDBR TASK_DB
#define HC_CAP 0
#define HC_VER 8
#define HC_HCS 0x30
#define HC_HCE 0x34
#define HC_IS 0x20
#define HC_IE 0x24
""" + uic_constants + r"""

static uint32_t regs[0x3000 / 4], list_in, switched_out, take_back;
static uint8_t hc_area[16];
static int hc_requested, hc_known = 1;
static uint64_t ticks;
static bool hc_in = true, hc_closed, hc_dead, hc_link_held, uic_asleep, bad_read;
static bool hc_auto_h8_active;
static void ufshc_power_may_gate(void) { assert(!hc_auto_h8_active); }
static uint32_t hc_runtime_ahit = AHIT_5_MS;
static uint32_t hc_leave;
static uint32_t hc_link_probe, uic_result, uic_stall, uic_power_status = 1;
static unsigned uic_starts, uic_polls, reads;
static bool auto_enter, auto_exit, read_wakes;
static unsigned ahit_writes;
static bool clear_succeeds, stop_succeeds, restart_succeeds, task_during_stop, cnr_stuck;
static unsigned base_writes, stop_writes, clear_writes;
static uint32_t hc_uefi_lo = 0x1000, hc_uefi_hi = 1;
static const uint32_t hc_list_lo = 0x2000, hc_list_hi = 1;
static const uint32_t hc_cnr_in = 1;
static uint32_t hc_switch_out_count;
static const struct {
    uint32_t uefi_lo, uefi_hi, *list_in, *switched_out, *take_back;
} hc_loader = {0x1000, 1, &list_in, &switched_out, &take_back};
static struct {
    struct { uint32_t take_back; } loader_native;
    struct { uint32_t list_in, switched_in, switched_out, cnr_at_switch; } kernel_native;
} block_shared = {{0}, {0, 1, 0, 1}};

static uint64_t mach_absolute_time(void) { return ticks += 1000; }
static uint64_t hc_us_since(uint64_t start) { return mach_absolute_time() - start; }
static uint64_t hc_ms_since(uint64_t start) { return hc_us_since(start) / 1000; }
#define READ_SYSREG(reg) mach_absolute_time()
static void hc_yield(void);
#define __builtin_arm_yield() hc_yield()
#define print(...) ((void)0)
#define clean_dcache(start, end) ((void)0)
#define flush_dcache(start, end) ((void)0)
#define hc_print_state(when) ((void)(when))
#define lck_mtx_lock(lock) ((void)0)
#define lck_mtx_unlock(lock) ((void)0)
#define hc_say(...) ((void)(0 && printf(__VA_ARGS__)))

static uint32_t hc_read(uint32_t off) { return regs[off / 4]; }
static void uic_tick(void)
{
    uint32_t cmd = hc_read(UFSHC_UICCMD);
    if (hc_read(UFSHC_AHIT) != 0) {
        if (auto_enter) {
            uic_asleep = true;
            regs[UFSHC_QCOM_HW_H8_ENTER / 4]++;
        }
        return;
    }
    if (cmd == 0) {
        regs[UFSHC_HCS / 4] |= HCS_UCRDY;
        return;
    }
    if (++uic_polls == 1) {
        regs[UFSHC_IS / 4] |= UFSHC_IS_UCCS | 1;
        regs[UFSHC_UICCMDARG2 / 4] = uic_result;
        regs[UFSHC_UICCMDARG3 / 4] = uic_asleep ? 1 : 5;
    } else if (uic_polls == 2 && cmd != uic_stall) {
        assert(cmd == UIC_HIBERN8_EXIT ? uic_asleep : !uic_asleep);
        uic_asleep = cmd == UIC_HIBERN8_ENTER;
        regs[UFSHC_HCS / 4] = HCS_UCRDY | (uic_power_status << 8);
        regs[UFSHC_IS / 4] |= uic_asleep ? UFSHC_IS_UHES : UFSHC_IS_UHXS;
        regs[(uic_asleep ? UFSHC_QCOM_SW_H8_ENTER : UFSHC_QCOM_SW_H8_EXIT) / 4]++;
    }
}
static void IOSleep(unsigned ms)
{
    assert(ms == 1 && hc_link_held && !hc_closed);
    uic_tick();
}
static void hc_yield(void)
{
    if (hc_auto_h8_active && hc_link_held)
        uic_tick();
}
static int ufshc_read(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len)
{
    assert(lun == 0 && offset == 4096 && len == 4096);
    assert(!uic_asleep && !hc_link_held && hc_read(UFSHC_AHIT) == 0);
    assert(hc_read(UFSHC_QCOM_SW_H8_EXIT) + hc_read(UFSHC_QCOM_HW_H8_EXIT) == 1);
    reads++;
    memset(dst, bad_read ? 0x5a : 0xa5, len);
    return 0;
}
static int hc_read_blocks(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len, bool link_probe)
{
    assert(link_probe && offset == BLOCK && len == BLOCK);
    assert(lun == 0 && uic_asleep && hc_link_held && hc_read(UFSHC_AHIT) == AHIT_5_MS);
    reads++;
    if (!read_wakes)
        return ETIMEDOUT;
    regs[UFSHC_QCOM_HW_H8_EXIT / 4]++;
    uic_asleep = false;
    memset(dst, bad_read ? 0x5a : 0xa5, BLOCK);
    return 0;
}
static void hc_write(uint32_t off, uint32_t value)
{
    if (off == BASE || off == BASE_HI) {
        assert(hc_read(RUN) == 0 && hc_read(DB) == 0 && hc_read(TASK_DB) == 0);
        base_writes++;
    } else if (off == CLEAR) {
        clear_writes++;
        if (clear_succeeds) regs[DB / 4] = 0;
    } else if (off == RUN && value == 0) {
        stop_writes++;
        if (!stop_succeeds) return;
        if (task_during_stop) regs[TASK_DB / 4] = 1;
    } else if (off == RUN && value == 1 && !restart_succeeds) {
        return;
    } else if (off == CNR || off == UFSHC_IS) {
        if (off != CNR || !cnr_stuck) {
            regs[off / 4] &= ~value;
        }
        return;
    } else if (off == UFSHC_UICCMD) {
        assert(value == 1 || value == 0x17 || value == 0x18);
        assert(hc_read(UFSHC_UICCMDARG1) == (value == 1 ? 0x00410000u : 0u));
        assert(hc_read(UFSHC_UICCMDARG2) == 0 && hc_read(UFSHC_UICCMDARG3) == 0);
        assert(!(hc_read(UFSHC_IS) & UFSHC_IS_UCCS) && hc_link_held && (hc_read(UFSHC_HCS) & HCS_UCRDY));
        if (value != 1) {
            assert(!(hc_read(UFSHC_IS) & (value == 0x17 ? UFSHC_IS_UHES : UFSHC_IS_UHXS)));
        }
        uic_starts++;
        uic_polls = 0;
    } else if (off == UFSHC_AHIT) {
        assert((hc_link_held || hc_auto_h8_active) &&
               value == ((ahit_writes & 1) ? 0 : ahit_writes == 0 ? AHIT_5_MS : hc_runtime_ahit));
        ahit_writes++;
        if (value == 0 && uic_asleep && auto_exit) {
            uic_asleep = false;
            regs[UFSHC_QCOM_HW_H8_EXIT / 4]++;
        }
    }
    regs[off / 4] = value;
}
#define hc_rd hc_read
#define hc_wr hc_write
""" + kernel[kernel.index("struct hc_put_back_result {"):kernel.index("/*\n * UEFI's list back into")] + (
    routine(rw, "hc_list_is_ours", "bool") + "\n" +
    routine(rw, "hc_owns_list", "bool") + "\n" +
    routine(rw, "hc_can_ring", "bool") + "\n" +
    routine(intr, "ufshc_is_auto_h8_error", "bool", storage="static inline ") + "\n" +
    routine(intr, "ufshc_intr_set_ah8_watch", "void") + "\n" +
    uic + "\n" +
    routine(kernel, "hc_probe_auto_hibern8", "int") + "\n" +
    routine(kernel, "ufshc_check_link", "bool", storage="") + "\n" +
    routine(kernel, "hc_put_back", "void") + "\n" +
    routine(loader, "hc_list_is_uefis", "int") + "\n" +
    routine(loader, "hc_take_back", "int") + "\n" +
    routine(loader, "hc_init", "int")
) + r"""

int main(void)
{
    enum { IDLE, CLEARED, TRANSFER_BUSY, TASK_BUSY, TASK_DURING_STOP, STOP_TIMEOUT, RESTART_FAILED, CNR_STUCK };
    uint64_t area = (uintptr_t)hc_area;
    for (int path = 0; path < 2; path++) {
        uint32_t list_lo = path == 0 ? hc_list_lo : (uint32_t)area;
        uint32_t list_hi = path == 0 ? hc_list_hi : (uint32_t)(area >> 32);
        for (int outcome = IDLE; outcome <= CNR_STUCK; outcome++) {
            memset(regs, 0, sizeof(regs));
            regs[BASE / 4] = list_lo;
            regs[BASE_HI / 4] = list_hi;
            regs[RUN / 4] = 1;
            regs[CNR / 4] = 3;
            regs[DB / 4] = outcome == CLEARED || outcome == TRANSFER_BUSY;
            regs[TASK_DB / 4] = outcome == TASK_BUSY;
            list_in = 1;
            switched_out = hc_switch_out_count = 0;
            block_shared.kernel_native.list_in = 1;
            block_shared.kernel_native.switched_out = 0;
            base_writes = stop_writes = clear_writes = 0;
            clear_succeeds = outcome == CLEARED;
            stop_succeeds = outcome != STOP_TIMEOUT;
            restart_succeeds = outcome != RESTART_FAILED;
            task_during_stop = outcome == TASK_DURING_STOP;
            cnr_stuck = outcome == CNR_STUCK;
            bool ok;
            if (path == 0) {
                struct hc_put_back_result r;
                hc_put_back(&r);
                ok = r.ok;
                assert(list_in == !ok && switched_out == (unsigned)ok && hc_switch_out_count == (unsigned)ok);
            } else {
                ok = hc_take_back("test");
                assert(block_shared.kernel_native.list_in == !ok);
                assert(block_shared.kernel_native.switched_out == (unsigned)ok);
            }
            bool stopped = ok || outcome == RESTART_FAILED;
            assert(ok == (outcome == IDLE || outcome == CLEARED));
            assert(clear_writes == (unsigned)(outcome == CLEARED || outcome == TRANSFER_BUSY));
            assert(stop_writes == (unsigned)(outcome != TRANSFER_BUSY && outcome != TASK_BUSY));
            assert(base_writes == (stopped ? 2u : 0u));
            assert(hc_read(BASE) == (stopped ? hc_uefi_lo : list_lo));
            assert(hc_read(BASE_HI) == (stopped ? hc_uefi_hi : list_hi));
            assert(hc_read(RUN) == (unsigned)(restart_succeeds && !task_during_stop && !cnr_stuck));
            assert(hc_read(CNR) == (stopped ? 1u : 3u));
        }
    }
    cnr_stuck = false;

    /* A foreign transfer list must not be accepted as UEFI's on a later run. */
    hc_requested = 1;
    regs[BASE / 4] = 0x4000;
    regs[BASE_HI / 4] = 1;
    regs[RUN / 4] = regs[HC_HCE / 4] = 1;
    regs[HC_HCS / 4] = 0x0f;
    regs[DB / 4] = regs[TASK_DB / 4] = 0;
    struct hc_put_back_result r;
    base_writes = stop_writes = clear_writes = 0;
    hc_put_back(&r);
    assert(!r.ok && r.lo == 0x4000);
    assert(base_writes == 0 && stop_writes == 0 && clear_writes == 0);

    assert(!hc_init() && hc_uefi_lo == 0x1000);
    base_writes = stop_writes = clear_writes = 0;
    assert(!hc_take_back("foreign list"));
    assert(base_writes == 0 && stop_writes == 0 && clear_writes == 0);
    regs[BASE / 4] = (uint32_t)area;
    regs[BASE_HI / 4] = (uint32_t)((uint64_t)area >> 32);
    hc_known = 0;
    assert(!hc_init() && !hc_known);
    regs[BASE / 4] = 0x1000;
    regs[BASE_HI / 4] = 1;
    assert(hc_init() && hc_known);
    hc_requested = 0;
    assert(hc_init());
    regs[TASK_DB / 4] = 1;
    assert(!hc_init());

    regs[UFSHC_CAP / 4] = CAP_AH8;
    regs[UFSHC_QCOM_HW_VERSION / 4] = 0x60010000;
    uint8_t expected[4096], readback[4096];
    memset(expected, 0xa5, sizeof(expected));
    hc_link_probe = 1;
    assert(ufshc_check_link(0, expected, readback) && uic_starts == 0);
    regs[BASE / 4] = hc_list_lo;
    assert(ufshc_check_link(0, expected, readback) && uic_starts == 0);
    regs[TASK_DB / 4] = 0;
    regs[UFSHC_AHIT / 4] = 1;
    assert(ufshc_check_link(0, expected, readback) && uic_starts == 0);
    regs[UFSHC_AHIT / 4] = 0;
    regs[UFSHC_IS / 4] = UFSHC_IS_UCCS | 1;
    assert(ufshc_check_link(0, expected, readback));
    assert(!hc_link_held && uic_starts == 1 && hc_read(UFSHC_IS) == 1);
    uic_result = 4;
    assert(!ufshc_check_link(0, expected, readback));
    assert(hc_link_held && uic_starts == 2);
    uic_result = 0;

    enum { H8_OK, H8_NO_EXIT, H8_BAD_PWR, H8_BAD_BLOCK };
    hc_link_probe = 2;
    for (int outcome = H8_OK; outcome <= H8_BAD_BLOCK; outcome++) {
        hc_link_held = uic_asleep = false;
        reads = uic_starts = 0;
        uic_power_status = outcome == H8_BAD_PWR ? 2 : 1;
        uic_stall = outcome == H8_NO_EXIT ? UIC_HIBERN8_EXIT : 0;
        bad_read = outcome == H8_BAD_BLOCK;
        regs[UFSHC_QCOM_SW_H8_ENTER / 4] = regs[UFSHC_QCOM_SW_H8_EXIT / 4] = 0;
        regs[UFSHC_IS / 4] = UFSHC_IS_UCCS | UFSHC_IS_UHES | UFSHC_IS_UHXS | 1;
        assert(ufshc_check_link(0, expected, readback) == (outcome == H8_OK));
        assert(uic_starts == (outcome == H8_BAD_PWR ? 2u : outcome == H8_NO_EXIT ? 3u : 4u));
        assert(reads == (outcome == H8_OK || outcome == H8_BAD_BLOCK));
        assert(hc_link_held == (outcome != H8_OK));
        if (hc_link_held) {
            assert(!hc_can_ring(1));
            base_writes = stop_writes = clear_writes = 0;
            hc_put_back(&r);
            assert(!r.ok && base_writes == 0 && stop_writes == 0 && clear_writes == 0);
        }
    }
    hc_link_probe = 3;
    for (int outcome = 0; outcome < 3; outcome++) {
        hc_link_held = uic_asleep = bad_read = false;
        reads = uic_starts = ahit_writes = 0;
        auto_enter = outcome != 2;
        auto_exit = outcome == 1;
        regs[UFSHC_QCOM_SW_H8_ENTER / 4] = regs[UFSHC_QCOM_SW_H8_EXIT / 4] = 0;
        regs[UFSHC_QCOM_HW_H8_ENTER / 4] = regs[UFSHC_QCOM_HW_H8_EXIT / 4] = 0;
        assert(ufshc_check_link(0, expected, readback) == auto_enter);
        assert(ahit_writes == 2 && hc_read(UFSHC_AHIT) == 0);
        assert(reads == (unsigned)auto_enter && hc_link_held == !auto_enter);
        assert(uic_starts == (outcome == 0 ? 4u : outcome == 1 ? 3u : 1u));
    }
    hc_link_probe = 4;
    auto_exit = false;
    for (int outcome = 0; outcome < 4; outcome++) {
        hc_link_held = uic_asleep = false;
        reads = uic_starts = ahit_writes = 0;
        auto_enter = outcome != 3;
        read_wakes = outcome != 1;
        bad_read = outcome == 2;
        regs[UFSHC_QCOM_HW_H8_ENTER / 4] = regs[UFSHC_QCOM_HW_H8_EXIT / 4] = 0;
        assert(ufshc_check_link(0, expected, readback) == (outcome == 0));
        assert(ahit_writes == 2 && hc_read(UFSHC_AHIT) == 0);
        assert(reads == (unsigned)auto_enter);
        assert(uic_starts == (auto_enter && read_wakes ? 3u : 1u));
        assert(hc_link_held == (outcome != 0));
        if (hc_link_held) {
            base_writes = stop_writes = clear_writes = 0;
            hc_put_back(&r);
            assert(!hc_can_ring(1) && !r.ok && base_writes == 0 && stop_writes == 0 && clear_writes == 0);
        }
    }
    hc_link_probe = 5;
    for (int outcome = 0; outcome < 4; outcome++) {
        hc_in = true;
        hc_closed = hc_auto_h8_active = hc_link_held = uic_asleep = bad_read = false;
        hc_runtime_ahit = outcome & 1 ? AHIT_MS(50u) : AHIT_5_MS;
        reads = uic_starts = ahit_writes = 0;
        auto_enter = read_wakes = true;
        regs[BASE / 4] = hc_list_lo;
        regs[BASE_HI / 4] = hc_list_hi;
        regs[RUN / 4] = 1;
        regs[DB / 4] = regs[TASK_DB / 4] = 0;
        regs[UFSHC_AHIT / 4] = 0;
        regs[UFSHC_QCOM_SW_H8_ENTER / 4] = regs[UFSHC_QCOM_SW_H8_EXIT / 4] = 0;
        regs[UFSHC_QCOM_HW_H8_ENTER / 4] = regs[UFSHC_QCOM_HW_H8_EXIT / 4] = 0;
        assert(ufshc_check_link(0, expected, readback) && hc_auto_h8_active && !hc_link_held);
        assert(ahit_writes == 3 && hc_read(UFSHC_AHIT) == hc_runtime_ahit);
        assert((hc_read(UFSHC_IE) & (UFSHC_IE_UHES | UFSHC_IE_UHXS)) == (UFSHC_IE_UHES | UFSHC_IE_UHXS));
        assert(ufshc_is_auto_h8_error(UFSHC_IS_UHES, hc_auto_h8_active, hc_link_held));
        assert(ufshc_is_auto_h8_error(UFSHC_IS_UHXS, hc_auto_h8_active, hc_link_held));
        assert(!ufshc_is_auto_h8_error(UFSHC_IS_UHES, hc_auto_h8_active, true));
        assert(!ufshc_is_auto_h8_error(UFSHC_IS_UHES, false, false));
        hc_in = false;
        hc_closed = true;
        uic_asleep = outcome != 0;
        uic_stall = outcome == 2 ? UIC_HIBERN8_EXIT : 0;
        regs[DB / 4] = outcome == 3;
        base_writes = stop_writes = clear_writes = 0;
        hc_put_back(&r);
        assert(r.ok == (outcome < 2) && r.h8_restored == r.ok);
        assert(ahit_writes == (outcome == 3 ? 3u : 4u));
        assert(base_writes == (r.ok ? 2u : 0u) && stop_writes == (unsigned)r.ok && clear_writes == 0);
        assert(hc_auto_h8_active != r.ok);
        if (outcome != 3) {
            assert((hc_read(UFSHC_IE) & (UFSHC_IE_UHES | UFSHC_IE_UHXS)) == 0);
        }
    }
    return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="ufs-handback-") as directory:
    source = Path(directory) / "test.c"
    binary = source.with_suffix("")
    source.write_text(HARNESS)
    subprocess.run(["clang", "-std=gnu17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    str(source), "-o", str(binary)], check=True)
    subprocess.run([binary], check=True)
print("UFS hand-back: stop, UIC completion, Hibern8 wake by read and GPT read-back verified")
