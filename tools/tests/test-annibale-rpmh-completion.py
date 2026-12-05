from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
old_source = Path(sys.argv[1]) if len(sys.argv) > 1 else None
reproduce = sys.argv[2] if len(sys.argv) > 2 else ""
reproduce_inherited = reproduce == "--inherited"
reproduce_irq_clear = reproduce == "--irq-clear"
rpmh_path = old_source or ROOT / "xnu/files/bsd/dev/annibale/annibale_rpmh.c"
assert rpmh_path.stat().st_size < 100_000
rpmh = rpmh_path.read_text()
header = (ROOT / "xnu/files/bsd/sys/annibale_rpmh.h").read_text()
touch = (ROOT / "xnu/files/bsd/dev/annibale/annibale_touch_bus_private.h").read_text()
pcie = (ROOT / "xnu/files/bsd/dev/mhi/mhi_pcie_power.c").read_text()
assert "annibale_rpmh_tcs_send_fixed(0u," in touch
assert pcie.count("annibale_rpmh_tcs_send_fixed(2u,") >= 2
defines = "\n".join(line for line in rpmh.splitlines() if line.startswith(("#define RSC_", "#define TCS_", "#define MSGID_")))
defines += f"\n#define OLD_SOURCE {int(old_source is not None and not reproduce)}"
defines += f"\n#define REPRODUCE_INHERITED {int(reproduce_inherited)}"
defines += f"\n#define REPRODUCE_IRQ_CLEAR {int(reproduce_irq_clear)}"
defines += f"\n#define TEST_VCD_WAIT {int(reproduce in ('--vcd-wait-before', '--vcd-wait'))}"
defines += f"\n#define EXPECT_VCD_WAIT_ALL {int(reproduce == '--vcd-wait-before')}"
defines += "\n" + "\n".join(line for line in header.splitlines() if line.startswith("#define ANNIBALE_RPMH_CLIENT"))
ipa_api = header[header.index("enum annibale_rpmh_ipa_icc_result {"):header.index("#endif /* KERNEL */")]
types = ipa_api + rpmh[rpmh.index("enum rpmh_tcs_result {"):rpmh.index("static inline uint32_t\nrpmh_rd")]
sender = rpmh[rpmh.index("bool\nannibale_rpmh_tcs_send"):rpmh.index("bool\nannibale_rpmh_regulator")]
aggregate = rpmh[rpmh.index("#define RPMH_REQUESTS"):]
defines += f"\n#define TEST_IPA_ICC {int(reproduce == '--ipa-icc')}"
defines += f"\n#define HAS_IPA_ICC {int('annibale_rpmh_ipa_icc_active' in rpmh)}"

mock = r'''
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

typedef uintptr_t vm_offset_t;
typedef uintptr_t event_t;
#define NSEC_PER_USEC 1000u
#define NSEC_PER_MSEC 1000000u
#define THREAD_AWAKENED 0
#define THREAD_TIMED_OUT 1
#define THREAD_UNINT 0
#define LCK_SLEEP_DEFAULT 0
#define LCK_MTX_DECLARE(name, group) pthread_mutex_t name = PTHREAD_MUTEX_INITIALIZER
static vm_offset_t rsc_va;
static LCK_MTX_DECLARE(annibale_rpmh_lock, unused);
static _Thread_local unsigned lock_depth, rsc_locked;
static unsigned cleanup_while_busy;
static void lck_mtx_lock(pthread_mutex_t *lock)
{
    assert(pthread_mutex_lock(lock) == 0);
    lock_depth++;
    if (lock == &annibale_rpmh_lock) rsc_locked++;
}
static void lck_mtx_unlock(pthread_mutex_t *lock)
{
    assert(lock_depth > 0);
    if (lock == &annibale_rpmh_lock) {
        assert(rsc_locked == 1);
        rsc_locked--;
    }
    lock_depth--;
    assert(pthread_mutex_unlock(lock) == 0);
}

static pthread_mutex_t timeline_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t timeline = PTHREAD_COND_INITIALIZER, completion = PTHREAD_COND_INITIALIZER;
static unsigned stage, wakes;
static bool test_timeout;

static void __attribute__((unused)) clock_interval_to_deadline(uint32_t amount, uint32_t scale, uint64_t *deadline)
{
    assert(amount == 200u && scale == NSEC_PER_MSEC);
    *deadline = amount;
}

static int __attribute__((unused)) lck_mtx_sleep_deadline(pthread_mutex_t *lock,
    unsigned options, event_t event, unsigned interruptible, uint64_t deadline)
{
    assert(lock == &annibale_rpmh_lock && lock_depth == 1 && rsc_locked == 1);
    assert(options == LCK_SLEEP_DEFAULT && event && interruptible == THREAD_UNINT && deadline == 200u);
    if (test_timeout) return THREAD_TIMED_OUT;
    assert(pthread_mutex_lock(&timeline_lock) == 0);
    assert(stage == 1);
    stage = 2;
    assert(pthread_cond_signal(&timeline) == 0);
    assert(pthread_mutex_unlock(&timeline_lock) == 0);
    struct timespec until;
    assert(timespec_get(&until, TIME_UTC) == TIME_UTC);
    until.tv_nsec += 200000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }
    int error = pthread_cond_timedwait(&completion, lock, &until);
    assert(error == 0 || error == ETIMEDOUT);
    return error == 0 ? THREAD_AWAKENED : THREAD_TIMED_OUT;
}
static void __attribute__((unused)) thread_wakeup(event_t event)
{
    assert(event && rsc_locked == 1);
    wakes++;
    assert(pthread_cond_broadcast(&completion) == 0);
}

#define CTRL 0x24u
#define STATUS 0x28u
#define WAIT 0x20u
#define ENABLE 0x2cu
#define COMMAND 0x34u
#define STRIDE 24u
#define MC0_ADDR 0x50000u
#ifndef TCS_CMD_COMPLETE
#define TCS_CMD_COMPLETE ((1u << 8) | (1u << 16))
#endif

static uint32_t regs[RSC_SIZE / 4u];
static uint32_t submitted_addr[8], submitted_value[8], submitted_msgid[8];
static unsigned trigger_count, submitted_slot, submitted_enable, submitted_wait;
static bool complete, provide_command_status = true;
static uint32_t irq_clear_fault, irq_clear_readback;

static vm_offset_t ml_io_map(vm_offset_t physical, size_t length)
{
    assert(physical == RSC_PHYS && length == RSC_SIZE);
    return (vm_offset_t)regs;
}
static void delay_for_interval(uint32_t duration, uint32_t scale)
{
    assert((duration == 25u || duration == 50u || duration == 100u) && scale == NSEC_PER_USEC);
    if (OLD_SOURCE && duration == 50u) {
        assert(pthread_mutex_lock(&timeline_lock) == 0);
        if (stage == 1) {
            assert(lock_depth == 2 && rsc_locked == 1);
            stage = 2;
            assert(pthread_cond_signal(&timeline) == 0);
            while (stage != 3)
                assert(pthread_cond_wait(&timeline, &timeline_lock) == 0);
        }
        assert(pthread_mutex_unlock(&timeline_lock) == 0);
    }
}
static uint32_t rpmh_rd(vm_offset_t address)
{
    assert(rsc_locked == 1);
    if (address == rsc_va + RSC_IRQ_STATUS && irq_clear_readback != 0) {
        uint32_t failed_readback = irq_clear_readback;
        irq_clear_readback = 0;
        return failed_readback;
    }
    return *(const uint32_t *)address;
}
static void rpmh_wr(vm_offset_t address, uint32_t data)
{
    assert(rsc_locked == 1);
    uint32_t offset = (uint32_t)(address - rsc_va);
    assert(offset < RSC_SIZE);
    regs[offset / 4u] = data;
    if (offset == RSC_IRQ_CLEAR) {
        regs[RSC_IRQ_STATUS / 4u] &= ~data;
        irq_clear_readback = irq_clear_fault;
        irq_clear_fault = 0;
    }

    for (unsigned slot = 0; slot < 3u; slot++) {
        uint32_t base = RSC_TCS(slot);
        if (offset == base + ENABLE && data == 0 && regs[(base + STATUS) / 4u] == 0)
            cleanup_while_busy++;
        if (offset != base + CTRL || !(data & TCS_TRIGGER))
            continue;
        trigger_count++;
        submitted_slot = slot;
        submitted_enable = regs[(base + ENABLE) / 4u];
        submitted_wait = regs[(base + WAIT) / 4u];
        for (unsigned cmd = 0; cmd < 8u; cmd++) {
            uint32_t pos = (base + COMMAND + cmd * STRIDE) / 4u;
            submitted_msgid[cmd] = regs[pos];
            submitted_addr[cmd] = regs[pos + 1u];
            submitted_value[cmd] = regs[pos + 2u];
        }
        regs[(base + STATUS) / 4u] = complete ? 1 : 0;
        if (complete) {
            for (unsigned cmd = 0; cmd < 8u; cmd++)
                regs[(base + COMMAND + cmd * STRIDE + 12u) / 4u] = provide_command_status ? TCS_CMD_COMPLETE : 0;
            regs[RSC_IRQ_STATUS / 4u] |= 1u << slot;
        }
    }
}
#if HAS_IPA_ICC
enum { MC0, SH0, SH1, SN0, SN3, CN0, ACV };
static const struct fixture_bcm {
    const char *name;
    uint32_t address;
    uint8_t aux[8];
} board_bcms[] = {
    [MC0] = { "MC0", MC0_ADDR, {0x00, 0x3e, 0x49, 0, 16, 0, 0, 0} },
    [SH0] = { "SH0", 0x50110u, {0x00, 0x3e, 0x49, 0, 64, 0, 1, 0} },
    [SH1] = { "SH1", 0x50100u, {0x00, 0x3e, 0x49, 0, 64, 0, 1, 0} },
    [SN0] = { "SN0", 0x50120u, {0x50, 0x16, 0x08, 0, 16, 0, 3, 0} },
    [SN3] = { "SN3", 0x50130u, {0x50, 0x16, 0x08, 0, 16, 0, 3, 0} },
    [CN0] = { "CN0", 0x50140u, {0xe0, 0x22, 0x02, 0, 4, 0, 5, 0} },
    [ACV] = { "ACV", 0x50150u, {1, 0, 0, 0, 0, 0, 13, 0} },
};
static bool wrong_cn0_vcd;
#endif
static uint32_t annibale_cmd_db_lookup(const char *name, const uint8_t **aux, uint32_t *length)
{
    if (strcmp(name, "mx.lvl") == 0) {
        static const uint8_t levels[] = {0, 0, 16, 0, 64, 0, 128, 0, 192, 0, 0, 1, 64, 1, 128, 1, 160, 1, 192, 1};
        *aux = levels;
        *length = sizeof(levels);
        return 0x30010u;
    }
#if HAS_IPA_ICC
    static const uint8_t bad_vcd[8] = {0};
    for (unsigned i = 0; i < sizeof(board_bcms) / sizeof(board_bcms[0]); i++) {
        if (strcmp(board_bcms[i].name, name) == 0) {
            if (aux) *aux = i == CN0 && wrong_cn0_vcd ? bad_vcd : board_bcms[i].aux;
            if (length) *length = sizeof(board_bcms[i].aux);
            return board_bcms[i].address;
        }
    }
#endif
    return strcmp(name, "MC0") == 0 ? MC0_ADDR : 0;
}
'''

test = r'''
static const uint32_t active_pair[] = {0x30000u, 0x30010u};
static const uint32_t published_floors[] = {0, 128u};

static void *finish_arc_sequence(void *unused)
{
    (void)unused;
    assert(pthread_mutex_lock(&timeline_lock) == 0);
    while (stage != 2)
        assert(pthread_cond_wait(&timeline, &timeline_lock) == 0);
    assert(pthread_mutex_unlock(&timeline_lock) == 0);

    if (OLD_SOURCE) {
        assert(pthread_mutex_trylock(&annibale_rpmh_request_lock) == EBUSY);
        assert(pthread_mutex_trylock(&annibale_rpmh_lock) == EBUSY);
        assert(pthread_mutex_lock(&timeline_lock) == 0);
        stage = 3;
        assert(pthread_cond_signal(&timeline) == 0);
        assert(pthread_mutex_unlock(&timeline_lock) == 0);
    }
    annibale_rpmh_arc_record_diagnostic_floors(active_pair, published_floors);
    annibale_rpmh_tcs_lock();
    annibale_rpmh_tcs_finish_diagnostic_locked(1u, 0);
    annibale_rpmh_tcs_unlock();
    return NULL;
}

static void test_diagnostic_completion_wait(void)
{
    memset(regs, 0, sizeof(regs));
    memset(rpmh_inflight, 0, sizeof(rpmh_inflight));
    memset(rpmh_requests, 0, sizeof(rpmh_requests));
    memset(rpmh_diagnostic_arc_floors, 0, sizeof(rpmh_diagnostic_arc_floors));
    regs[0] = 3u << 16;
    for (unsigned i = 0; i < 3u; i++)
        regs[(RSC_TCS(i) + STATUS) / 4u] = 1;
    complete = true;
    unsigned initial_triggers = trigger_count;
    annibale_rpmh_tcs_lock();
    assert(annibale_rpmh_tcs_reserve_diagnostic_locked(1u, active_pair));
    annibale_rpmh_tcs_unlock();
    stage = 1;

    pthread_t owner;
    assert(pthread_create(&owner, NULL, finish_arc_sequence, NULL) == 0);
    bool ok = annibale_rpmh_arc_request(ANNIBALE_RPMH_CLIENT_MODEM, "mx.lvl", 64u);
    assert(pthread_join(owner, NULL) == 0);
    if (OLD_SOURCE) {
        assert(!ok && trigger_count == initial_triggers && stage == 3);
        puts("reproduced: ARC waiter holds both locks, diagnostic cannot finish before vote is refused");
        return;
    }
    assert(ok && trigger_count == initial_triggers + 1u && wakes != 0);
    assert(submitted_addr[0] == active_pair[1] && submitted_value[0] == 3u);

    annibale_rpmh_tcs_lock();
    assert(annibale_rpmh_tcs_reserve_diagnostic_locked(1u, active_pair));
    annibale_rpmh_tcs_unlock();
    test_timeout = true;
    assert(!annibale_rpmh_arc_request(ANNIBALE_RPMH_CLIENT_MODEM, "mx.lvl", 64u));
    assert(trigger_count == initial_triggers + 1u && lock_depth == 0 && rpmh_inflight[1].count == 2u);
    puts("ok  diagnostic publishes the floor while ARC sleeps, then ARC retries once; timeout submits nothing");
}

/* Captured before any ordinary publication in the failed K90 cold boot. */
static void set_inherited_tcs0(void)
{
    memset(regs, 0, sizeof(regs));
    regs[0] = 0x30800u;
    regs[RSC_IRQ_ENABLE / 4u] = 1u;
    for (unsigned i = 0; i < 3u; i++) {
        regs[(RSC_TCS(i) + STATUS) / 4u] = 1;
        regs[(RSC_TCS(i) + CTRL) / 4u] = TCS_ACTIVE_MODE;
    }
    regs[(RSC_TCS(0) + CTRL) / 4u] |= TCS_TRIGGER;
    const uint32_t addresses[] = {0x50000, 0x50008, 0x50004, 0x50018, 0x50010, 0x50030, 0x50068};
    regs[(RSC_TCS(0) + ENABLE) / 4u] = 0x7fu;
    for (unsigned i = 0; i < sizeof(addresses) / sizeof(*addresses); i++)
        regs[(RSC_TCS(0) + COMMAND + STRIDE * i + 4u) / 4u] = addresses[i];
}

static void test_inherited_tcs0(void)
{
    const uint32_t ldob12[] = {0x40a00, 0x40a04, 0x40a08}, touch[] = {1800u, 1u, 7u};
    const uint32_t ldof1[] = {0x43200, 0x43204, 0x43208}, wlan[] = {880u, 1u, 7u};
    unsigned initial_triggers = trigger_count;
    set_inherited_tcs0();
    complete = true;
    if (REPRODUCE_INHERITED) {
        assert(!annibale_rpmh_tcs_send_fixed(0u, ldob12, touch, 3u, true));
        assert(!annibale_rpmh_arc_request(ANNIBALE_RPMH_CLIENT_UFS, "mx.lvl", 256u));
        assert(!annibale_rpmh_tcs_send_fixed(2u, ldof1, wlan, 3u, false));
        assert(trigger_count == initial_triggers && rpmh_inflight[0].count == 0);
        puts("reproduced: captured idle firmware TCS0 blocks Goodix, ARC and PCIe before trigger");
        return;
    }

    /* A still-busy external request is never replaced or treated as inherited idle. */
    regs[(RSC_TCS(0) + STATUS) / 4u] = 0;
    assert(!annibale_rpmh_tcs_send_fixed(2u, ldof1, wlan, 3u, false));
    assert(!annibale_rpmh_tcs_send_fixed(0u, ldob12, touch, 3u, false));
    assert(trigger_count == initial_triggers && regs[(RSC_TCS(0) + ENABLE) / 4u] == 0x7fu);
    regs[(RSC_TCS(0) + STATUS) / 4u] = 1;
    regs[(RSC_TCS(0) + COMMAND + 4u) / 4u] = 0x50010u;
    assert(!annibale_rpmh_tcs_send_fixed(2u, ldof1, wlan, 3u, false));
    assert(trigger_count == initial_triggers);
    regs[(RSC_TCS(0) + COMMAND + 4u) / 4u] = 0x50000u;

    provide_command_status = false;
    assert(annibale_rpmh_tcs_send_fixed(2u, ldof1, wlan, 3u, false));
    assert(trigger_count == initial_triggers + 1u && submitted_slot == 2);
    assert(regs[(RSC_TCS(0) + CTRL) / 4u] == (TCS_ACTIVE_MODE | TCS_TRIGGER));
    assert(regs[(RSC_TCS(0) + ENABLE) / 4u] == 0x7fu && regs[RSC_IRQ_ENABLE / 4u] == 1u);

    const uint32_t readback_faults[] = { UINT32_MAX, 1u };
    for (unsigned i = 0; i < sizeof(readback_faults) / sizeof(*readback_faults); i++) {
        irq_clear_fault = readback_faults[i];
        assert(!annibale_rpmh_tcs_send_fixed(0u, ldob12, touch, 3u, true));
        assert(trigger_count == initial_triggers + 1u && rpmh_inflight[0].count == 0);
        if (REPRODUCE_IRQ_CLEAR) {
            assert(regs[(RSC_TCS(0) + CTRL) / 4u] == 0);
            assert(!annibale_rpmh_tcs_send_fixed(0u, ldob12, touch, 3u, true));
            assert(trigger_count == initial_triggers + 1u);
            puts("reproduced: IRQ-clear readback failure loses the inherited signature and blocks retry");
            return;
        }
        assert(regs[(RSC_TCS(0) + CTRL) / 4u] == (TCS_ACTIVE_MODE | TCS_TRIGGER));
        assert(regs[(RSC_TCS(0) + STATUS) / 4u] == 1 && regs[(RSC_TCS(0) + WAIT) / 4u] == 0);
        assert(regs[(RSC_TCS(0) + ENABLE) / 4u] == 0x7fu && regs[RSC_IRQ_ENABLE / 4u] == 1u);
        assert(regs[(RSC_TCS(0) + COMMAND + 4u) / 4u] == 0x50000u);
    }
    assert(annibale_rpmh_tcs_send_fixed(0u, ldob12, touch, 3u, true));
    puts("ok  failed IRQ-clear readback preserves inherited TCS0 for retry");
    assert(trigger_count == initial_triggers + 2u && submitted_slot == 0);
    assert(regs[(RSC_TCS(0) + ENABLE) / 4u] == 0 && regs[RSC_IRQ_ENABLE / 4u] == 1u);
    assert(annibale_rpmh_arc_request(ANNIBALE_RPMH_CLIENT_UFS, "mx.lvl", 256u));
    assert(trigger_count == initial_triggers + 3u && submitted_addr[0] == 0x30010u && submitted_value[0] == 5u);
    /* The controller cannot adopt an unowned dirty TCS0 after its own first publication. */
    set_inherited_tcs0();
    assert(!annibale_rpmh_tcs_send_fixed(2u, ldof1, wlan, 3u, false));
    assert(trigger_count == initial_triggers + 3u);
    memset(rpmh_requests, 0, sizeof(rpmh_requests));
    memset(regs, 0, sizeof(regs));
    trigger_count = 0;
    provide_command_status = true;
    puts("ok  inherited TCS0 may coexist with TCS2; busy or unknown ownership remains held");
}


static void test_vcd_wait(void)
{
    const uint32_t addrs[] = {0x50020u, 0x50030u};
    /* SH1 enables its mask. SH0 retains the numeric floor and commits VCD 1. */
    const uint32_t acquire[] = {0x20000001u, 0x60004001u};
    for (unsigned i = 0; i < RSC_ACTIVE_SLOTS; i++) {
        regs[(RSC_TCS(i) + STATUS) / 4u] = 1;
    }
    regs[0] = 3u << 16;
    complete = true;
#ifdef TCS_WAIT_ALL
    assert(!EXPECT_VCD_WAIT_ALL);
    const uint32_t slots = (1u << RSC_ACTIVE_SLOTS) - 1u;
    const uint32_t tail_wait = 1u << 1;
    assert(rpmh_tcs_send_slots(addrs, acquire, 2u, 1u << 2, slots, 1u, 50u, 25u) == RPMH_TCS_NOT_SUBMITTED);
    assert(rsc_va == 0 && trigger_count == 0);
    assert(rpmh_tcs_send_slots(addrs, acquire, 2u, tail_wait, slots, 1u, 50u, 25u) == RPMH_TCS_COMPLETED);
    assert(submitted_wait == tail_wait);
#else
    assert(EXPECT_VCD_WAIT_ALL);
    assert(rpmh_tcs_send(addrs, acquire, 2u) == RPMH_TCS_COMPLETED);
    assert(submitted_wait == 3u);
#endif
    assert(trigger_count == 1 && submitted_slot == 0 && submitted_enable == 3u);
    assert(submitted_msgid[0] == MSGID_WRITE_WAITED && submitted_msgid[1] == MSGID_WRITE_WAITED);
    assert(memcmp(submitted_addr, addrs, sizeof(addrs)) == 0);
    assert(memcmp(submitted_value, acquire, sizeof(acquire)) == 0);

#ifdef TCS_WAIT_ALL
    /* Withdrawing SH1 leaves SH0's floor. Both addresses stay in-flight on timeout. */
    const uint32_t release[] = {0u, 0x60004001u};
    irq_clear_fault = UINT32_MAX;
    assert(rpmh_tcs_send_slots(addrs, release, 2u, tail_wait, slots, 1u, 50u, 25u) == RPMH_TCS_NOT_SUBMITTED);
    assert(trigger_count == 1 && rpmh_inflight[0].count == 0);

    complete = false;
    assert(rpmh_tcs_send_slots(addrs, release, 2u, tail_wait, slots, 1u, 50u, 25u) == RPMH_TCS_UNCONFIRMED);
    assert(trigger_count == 2 && rpmh_inflight[0].count == 2);
    assert(submitted_wait == tail_wait && memcmp(submitted_value, release, sizeof(release)) == 0);
    assert(memcmp(rpmh_inflight[0].addresses, addrs, sizeof(addrs)) == 0);
    assert(rpmh_tcs_send(addrs, acquire, 1u) == RPMH_TCS_NOT_SUBMITTED);
    assert(rpmh_tcs_send(addrs + 1, acquire + 1, 1u) == RPMH_TCS_NOT_SUBMITTED);
    assert(trigger_count == 2 && cleanup_while_busy == 0);

    complete = true;
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_UFS, "MC0", 0, 100u, true));
    assert(trigger_count == 3 && submitted_slot == 1 && submitted_wait == 1u);
    assert(submitted_value[0] == 0x60000064u && rpmh_inflight[0].count == 2);
    regs[(RSC_TCS(0) + STATUS) / 4u] = 1;
    regs[RSC_IRQ_STATUS / 4u] |= 1u;
    assert(rpmh_tcs_send_slots(addrs, release, 2u, tail_wait, slots, 1u, 50u, 25u) == RPMH_TCS_COMPLETED);
    assert(trigger_count == 4 && rpmh_inflight[0].count == 0 && lock_depth == 0);
    assert(submitted_wait == tail_wait && regs[RSC_IRQ_ENABLE / 4u] == 0);
    puts("ok  VCD tail wait, rejected and unconfirmed batches, adjacent UFS request, and later reclaim");
#else
    puts("reproduced  VCD COMMIT tail preserved, legacy executor sets WAIT=3 instead of WAIT=2");
#endif
}


#if HAS_IPA_ICC
static void test_ipa_icc(void)
{
    regs[0] = 3u << 16;
    for (unsigned i = 0; i < RSC_ACTIVE_SLOTS; i++) {
        regs[(RSC_TCS(i) + STATUS) / 4u] = 1;
    }
    complete = true;
    assert(annibale_rpmh_ipa_icc_active(true) == ANNIBALE_RPMH_IPA_ICC_NOT_SUBMITTED);
    assert(trigger_count == 0);
    const uint32_t ufs_peak = annibale_rpmh_bcm_kbps("MC0", 7643136u, 4u);
    const uint32_t mpss_vote = annibale_rpmh_bcm_kbps("MC0", 1600000u, 0u);
    assert(ufs_peak == 6369u && mpss_vote == 333u);

    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_UFS, "MC0", 0u, ufs_peak, true));
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_MODEM, "MC0", mpss_vote, mpss_vote, true));
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_UFS, "SH0", 0, 0, true));
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_UFS, "SH1", 0, 0, false));
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_UFS, "SN0", 0, 0, true));
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_UFS, "CN0", 0, 0, true));
    const unsigned start = trigger_count;

    wrong_cn0_vcd = true;
    assert(annibale_rpmh_ipa_icc_active(true) == ANNIBALE_RPMH_IPA_ICC_NOT_SUBMITTED);
    assert(trigger_count == start);
    wrong_cn0_vcd = false;
    irq_clear_fault = UINT32_MAX;
    assert(annibale_rpmh_ipa_icc_active(true) == ANNIBALE_RPMH_IPA_ICC_NOT_SUBMITTED);
    assert(trigger_count == start && rpmh_request_of(MC0_ADDR)->ipa.kind == RPMH_IPA_NONE);

    assert(annibale_rpmh_ipa_icc_active(true) == ANNIBALE_RPMH_IPA_ICC_COMPLETED);
    assert(trigger_count == start + 1 && submitted_enable == 0x1fu && submitted_wait == 0x1du);
    assert(submitted_addr[4] == board_bcms[CN0].address && submitted_value[4] == 0x60000001u);
    assert(rpmh_request_of(board_bcms[SN3].address)->addr == 0);
    assert(rpmh_request_of(board_bcms[ACV].address)->addr == 0);
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_UFS, "MC0", 0, 0, true));
    assert(submitted_value[0] == (0x60000000u | (mpss_vote << 14) | 1083u));
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_LEGACY, "SN3", 0, 7, false));
    assert(annibale_rpmh_bcm_vote("ACV", 0, (8u << 14) | 8u));
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_LEGACY, "SH1", 1, 2, false));
    assert(submitted_value[0] == 0x60004003u);

    assert(annibale_rpmh_ipa_icc_active(true) == ANNIBALE_RPMH_IPA_ICC_COMPLETED);
    assert(submitted_enable == 0x7fu && submitted_wait == 0x75u);
    for (unsigned i = 0; i < sizeof(board_bcms) / sizeof(board_bcms[0]); i++) {
        assert(submitted_addr[i] == board_bcms[i].address);
        assert((submitted_value[i] & 0x40000000u) == ((0x75u & (1u << i)) ? 0x40000000u : 0u));
        assert(submitted_msgid[i] == MSGID_WRITE_WAITED);
    }
    assert(submitted_value[MC0] == (0x60000000u | (mpss_vote << 14) | 1083u));
    assert(submitted_value[SH0] == 0x20004001u && submitted_value[SH1] == 0x60004003u);
    assert(submitted_value[SN0] == 0x20004001u && submitted_value[SN3] == 0x60000007u);
    assert(submitted_value[CN0] == 0x60000001u && submitted_value[ACV] == 0x60020008u);

    irq_clear_fault = UINT32_MAX;
    assert(annibale_rpmh_ipa_icc_active(false) == ANNIBALE_RPMH_IPA_ICC_NOT_SUBMITTED);
    assert(rpmh_request_of(MC0_ADDR)->ipa.y == 1083u);
    complete = false;
    assert(annibale_rpmh_ipa_icc_active(false) == ANNIBALE_RPMH_IPA_ICC_UNCONFIRMED);
    assert(rpmh_request_of(MC0_ADDR)->ipa.kind == RPMH_IPA_NONE && rpmh_inflight[0].count == 7);
    assert(submitted_value[MC0] == (0x60000000u | (mpss_vote << 14) | mpss_vote));
    assert(submitted_value[SH1] == 0x60004002u && submitted_value[CN0] == 0x60004001u);
    assert(submitted_value[ACV] == 0x60020008u && submitted_value[SN3] == 0x60000007u);
    assert(!annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_UFS, "MC0", 0u, ufs_peak, true));
    assert(annibale_rpmh_ipa_icc_active(false) == ANNIBALE_RPMH_IPA_ICC_NOT_SUBMITTED);

    complete = true;
    regs[(RSC_TCS(0) + STATUS) / 4u] = 1;
    regs[RSC_IRQ_STATUS / 4u] |= 1u;
    assert(annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_UFS, "MC0", 0u, ufs_peak, true));
    assert(annibale_rpmh_ipa_icc_active(false) == ANNIBALE_RPMH_IPA_ICC_COMPLETED);
    assert(submitted_value[MC0] == (0x60000000u | (mpss_vote << 14) | ufs_peak));
    assert(submitted_value[CN0] == 0x60004001u && submitted_value[ACV] == 0x60020008u);

    complete = false;
    assert(annibale_rpmh_ipa_icc_active(true) == ANNIBALE_RPMH_IPA_ICC_UNCONFIRMED);
    assert(rpmh_request_of(MC0_ADDR)->ipa.y == 1083u);
    assert(annibale_rpmh_ipa_icc_active(false) == ANNIBALE_RPMH_IPA_ICC_NOT_SUBMITTED);
    complete = true;
    regs[(RSC_TCS(0) + STATUS) / 4u] = 1;
    regs[RSC_IRQ_STATUS / 4u] |= 1u;
    assert(annibale_rpmh_ipa_icc_active(false) == ANNIBALE_RPMH_IPA_ICC_COMPLETED);
    assert(submitted_value[MC0] == (0x60000000u | (mpss_vote << 14) | ufs_peak));
    assert(rpmh_inflight[0].count == 0 && lock_depth == 0 && cleanup_while_busy == 0);
    puts("ok  IPA SVS2 active ICC batch, numeric and mask votes, neighboring owners, rejected and unconfirmed requests");
}
#endif

int main(void)
{
#if HAS_IPA_ICC
    if (TEST_IPA_ICC) {
        test_ipa_icc();
        return 0;
    }
#endif
    if (TEST_VCD_WAIT) {
        test_vcd_wait();
        return 0;
    }
    if (OLD_SOURCE) {
        test_diagnostic_completion_wait();
        return 0;
    }
    test_inherited_tcs0();
    if (REPRODUCE_INHERITED || REPRODUCE_IRQ_CLEAR) return 0;
    const uint32_t goodix[] = {0x40100u, 0x40104u, 0x40108u};
    const uint32_t supplies[] = {1800, 1, 7};
    const uint32_t goodix_enable = 0x40104u, pcie = 0x40204u, on = 1;
    regs[0] = 3u << 16;
    regs[RSC_IRQ_ENABLE / 4u] = 0xa0u;
    assert(rpmh_tcs_send(goodix, supplies, 3u) == RPMH_TCS_NOT_SUBMITTED && trigger_count == 0);
    for (unsigned i = 0; i < 3u; i++)
        regs[(RSC_TCS(i) + STATUS) / 4u] = 1;

    /* An enabled slot without a software owner can belong to a prior publisher. */
    regs[(RSC_TCS(1) + ENABLE) / 4u] = 1;
    assert(!annibale_rpmh_tcs_send_fixed(0u, goodix, supplies, 3u, true));
    assert(regs[(RSC_TCS(1) + ENABLE) / 4u] == 1 && trigger_count == 0);
    regs[(RSC_TCS(1) + ENABLE) / 4u] = 0;

    complete = true;
    assert(annibale_rpmh_tcs_send_fixed(0u, goodix, supplies, 3u, true));
    assert(trigger_count == 1 && submitted_slot == 0 && submitted_enable == 7u && submitted_wait == 7u);
    assert(memcmp(submitted_addr, goodix, sizeof(goodix)) == 0);
    assert(memcmp(submitted_value, supplies, sizeof(supplies)) == 0);
    assert(rpmh_inflight[0].count == 0 && regs[RSC_IRQ_ENABLE / 4u] == 0xa0u);

    const uint32_t mc0 = MC0_ADDR, bandwidth = 0x6fffffffu;
    complete = false;
    assert(rpmh_tcs_send(&mc0, &bandwidth, 1u) == RPMH_TCS_UNCONFIRMED);
    assert(submitted_slot == 0 && rpmh_inflight[0].count == 1 && cleanup_while_busy == 0);
    assert(!annibale_rpmh_tcs_send_fixed(0u, goodix, supplies, 3u, true));
    assert(rpmh_tcs_send(&mc0, &bandwidth, 1u) == RPMH_TCS_NOT_SUBMITTED);
    assert(!annibale_rpmh_bcm_request(ANNIBALE_RPMH_CLIENT_UFS, "MC0", 0, 100u, true));
    assert(rpmh_requests[0].addr == 0 && trigger_count == 2);
    assert(regs[(RSC_TCS(0) + ENABLE) / 4u] == 1 && regs[(RSC_TCS(0) + WAIT) / 4u] == 1);

    complete = true;
    assert(annibale_rpmh_tcs_send_fixed(2u, &pcie, &on, 1u, false));
    assert(submitted_slot == 2 && trigger_count == 3);
    assert(regs[RSC_IRQ_ENABLE / 4u] == 0xa1u && rpmh_inflight[0].count == 1);

    /* The IRQ and idle state can first be observed on separate passes. */
    regs[RSC_IRQ_STATUS / 4u] |= 1u;
    assert(!annibale_rpmh_tcs_send_fixed(0u, goodix, supplies, 3u, true));
    regs[(RSC_TCS(0) + STATUS) / 4u] = 1;
    regs[RSC_IRQ_STATUS / 4u] = 0;
    assert(!annibale_rpmh_tcs_send_fixed(0u, goodix, supplies, 3u, true));
    regs[RSC_IRQ_STATUS / 4u] = 1u;
    assert(annibale_rpmh_tcs_send_fixed(0u, goodix, supplies, 3u, true));
    assert(rpmh_inflight[0].count == 0 && trigger_count == 4 && regs[RSC_IRQ_ENABLE / 4u] == 0xa0u);

    /* Request aliases for the voltage and enable registers of one VRM. */
    complete = false;
    assert(!annibale_rpmh_tcs_send_fixed(0u, goodix, supplies, 1u, true));
    assert(!annibale_rpmh_tcs_send_fixed(2u, &goodix_enable, &on, 1u, false));
    assert(trigger_count == 5 && cleanup_while_busy == 0 && lock_depth == 0);

    /* An Adreno failure can require retention even after the hardware reports idle. */
    const uint32_t cx = 0x30000u, mx = 0x30010u;
    const uint32_t arc_pair[] = {cx, mx}, conflicting_pair[] = {cx, goodix_enable};
    annibale_rpmh_tcs_lock();
    assert(!annibale_rpmh_tcs_reserve_diagnostic_locked(1u, conflicting_pair));
    assert(annibale_rpmh_tcs_reserve_diagnostic_locked(1u, arc_pair));
    regs[RSC_IRQ_ENABLE / 4u] |= 2u | 4u;
    regs[RSC_IRQ_STATUS / 4u] |= 2u;
    regs[(RSC_TCS(1) + ENABLE) / 4u] = 1u;
    regs[(RSC_TCS(1) + COMMAND + 12u) / 4u] = TCS_CMD_COMPLETE;
    annibale_rpmh_tcs_unlock();

    complete = true;
    assert(!annibale_rpmh_tcs_send_fixed(2u, &cx, &on, 1u, false));
    assert(!annibale_rpmh_tcs_send_fixed(2u, &mx, &on, 1u, false));
    assert(annibale_rpmh_tcs_send_fixed(2u, &pcie, &on, 1u, false));
    assert(submitted_slot == 2 && trigger_count == 6);
    assert(regs[RSC_IRQ_ENABLE / 4u] == 0xa7u && regs[RSC_IRQ_STATUS / 4u] == 2u);
    assert(regs[(RSC_TCS(1) + ENABLE) / 4u] == 1u && rpmh_inflight[1].count == 2u);
    const uint32_t floors[] = {0, 128u};
    annibale_rpmh_arc_record_diagnostic_floors(arc_pair, floors);
    annibale_rpmh_tcs_lock();
    annibale_rpmh_tcs_finish_diagnostic_locked(1u, cx);
    annibale_rpmh_tcs_unlock();

    assert(rpmh_inflight[1].addresses[0] == cx && rpmh_inflight[1].count == 1u && lock_depth == 0);
    assert(!annibale_rpmh_tcs_send_fixed(2u, &cx, &on, 1u, false));
    assert(annibale_rpmh_arc_request(ANNIBALE_RPMH_CLIENT_MODEM, "mx.lvl", 0));
    assert(submitted_slot == 2 && submitted_addr[0] == mx && submitted_value[0] == 3u);
    assert(trigger_count == 7 && regs[RSC_IRQ_ENABLE / 4u] == 0xa7u);
    test_diagnostic_completion_wait();
    puts("ok  test-annibale-rpmh-completion (late IRQ, fixed slots, ARC retention, BCM and VRM aliases)");
    return 0;
}

'''

with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    path = root / "test.c"
    binary = root / "test"
    path.write_text(defines + "\n" + mock + types + sender + aggregate + test)
    subprocess.run(["cc", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-pthread",
                    str(path), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
