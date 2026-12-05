#!/usr/bin/env python3
"""Exercise the AudioReach and PCIe route writers against one shared SMMU."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev"
audio = (ROOT / "annibale/annibale_audio_reach.c").read_text()
pcie = (ROOT / "mhi/mhi_pcie_fw.c").read_text()


def section(source, start, end):
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


audio_registers = section(audio, "#define APPS_SMMU_PHYS", "#define TLMM_PHYS")
pcie_constants = section(pcie, "#define SMR_VALID", "/* the card's registers")
audio_routes = section(audio, "static bool\nsmmu_configure_bypass_route(", "/* ---- GPR packet")
pcie_routes = section(pcie, "static uint32_t smmu_streams,", "/* ---- the card")
pcie_attach = section(pcie, "\tbool streams_ready = false;", '\tmhi_pcie_pause("step 7: the card')
harness = """
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "annibale_apps_smmu_private.h"

typedef uintptr_t vm_offset_t;
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define say(...) printf(__VA_ARGS__)

""" + audio_registers + pcie_constants + """
static _Atomic uint32_t registers[APPS_SMMU_SIZE / 4];
static pthread_mutex_t route_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local bool owns_lock;
static vm_offset_t smmu, smmu_vbase;

void annibale_apps_smmu_lock(void)
{
    assert(!owns_lock && pthread_mutex_lock(&route_lock) == 0);
    owns_lock = true;
}

void annibale_apps_smmu_unlock(void)
{
    assert(owns_lock);
    owns_lock = false;
    assert(pthread_mutex_unlock(&route_lock) == 0);
}

void annibale_dpa_record_smrs(const uint32_t *smrs, uint32_t count)
{
    assert(!owns_lock && smrs != NULL && count == 4);
}

static vm_offset_t ml_io_map(uintptr_t phys, size_t size)
{
    assert(phys == APPS_SMMU_PHYS && size == APPS_SMMU_SIZE && !owns_lock);
    return 0x100000u;
}

static uint32_t rd(vm_offset_t address)
{
    unsigned offset = (unsigned)(address - 0x100000u);
    assert((offset & 3u) == 0 && offset < sizeof(registers));
    return registers[offset / 4];
}

static void wr(vm_offset_t address, uint32_t value)
{
    unsigned offset = (unsigned)(address - 0x100000u);
    assert(owns_lock && (offset & 3u) == 0 && offset < sizeof(registers));
    registers[offset / 4] = value;
}

static uint32_t smmu_rd(uint32_t offset) { assert(owns_lock); return rd(smmu_vbase + offset); }
static void smmu_wr(uint32_t offset, uint32_t value) { wr(smmu_vbase + offset, value); }

""" + audio_routes + pcie_routes + """
static bool attach_pcie(void)
{
""" + pcie_attach + """
    return true;
}

static void *attach_audio(void *arg)
{
    (void)arg;
    assert(smmu_configure_bypass(AUDIO_STREAM));
    assert(!owns_lock);
    return NULL;
}

int main(void)
{
    unsigned banks = 4;
    registers[SMMU_IDR0 / 4] = 4;
    registers[SMMU_IDR1 / 4] = banks;
    pthread_t audio_thread;
    assert(pthread_create(&audio_thread, NULL, attach_audio, NULL) == 0);
    assert(attach_pcie() && !owns_lock);
    assert(pthread_join(audio_thread, NULL) == 0);
    unsigned recognized = 0;
    for (unsigned slot = 0; slot < 4; slot++) {
        uint32_t smr = registers[SMMU_SMR(slot) / 4];
        switch (smr & 0x7fffu) {
        case AUDIO_STREAM: recognized |= 1u; break;
        case 0x1400: recognized |= 2u; break;
        case 0x1401: recognized |= 4u; break;
        default: assert(smr == 0); continue;
        }
        assert((smr & SMR_VALID) != 0 && registers[SMMU_S2CR(slot) / 4] == banks - 1);
    }
    assert(recognized == 7u);
    assert(registers[SMMU_CBAR(banks - 1) / 4] == CBAR_S1_BYPASS_S2);
}
"""

with tempfile.TemporaryDirectory(prefix="annibale-apps-smmu-") as scratch:
    source = Path(scratch) / "route-writers.c"
    binary = source.with_suffix("")
    source.write_text(harness)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-pthread",
                    "-I", str(ROOT / "annibale"), str(source),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=5)
print("PASS: AudioReach and PCIe publish distinct SMR slots through the shared mutex")
