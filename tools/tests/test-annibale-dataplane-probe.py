#!/usr/bin/env python3
"""Compile the sysctl report with the PCIe startup scan and count its hardware reads."""
from pathlib import Path
import subprocess
import tempfile

dev = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev"
pci = (dev / "mhi/mhi_pcie_fw.c").read_text()
start = pci.index("static bool\nsmmu_open(void)")
scan = pci[start:pci.index("\n}", start) + 2]
defs = "\n".join(line for line in pci.splitlines()
                 if line.startswith(("#define SMMU_", "#define SMR_VALID", "#define APPS_SMMU_")))

harness = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
#include <string.h>

#define DPA_PROBE_HOST_TEST
static int boot_arg;
static bool held;
static int PE_parse_boot_argn(const char *name, void *out, int size) {
    assert(strcmp(name, "dpa_probe") == 0 && size == sizeof(uint32_t));
    *(uint32_t *)out = boot_arg;
    return boot_arg != 0;
}
void annibale_apps_smmu_lock(void) {
    assert(!held);
    held = true;
}
void annibale_apps_smmu_unlock(void) {
    assert(held);
    held = false;
}
#include "annibale_dataplane_probe.c"
#define MIN(a,b) ((a) < (b) ? (a) : (b))
static uint64_t smmu;
static uint32_t smmu_streams, smmu_bank, smmu_cb;
static uint32_t registers[0x10000 / 4], reads, maps;
static uint64_t ml_io_map(uint64_t base, uint64_t size) {
    assert(base == APPS_SMMU_PHYS && size == APPS_SMMU_SIZE);
    maps++;
    return base;
}
static uint32_t rd(uint64_t addr) {
    assert(addr >= APPS_SMMU_PHYS && addr - APPS_SMMU_PHYS < sizeof(registers));
    reads++;
    return registers[(addr - APPS_SMMU_PHYS) / 4];
}
'''

cases = r'''
int main(void) {
    assert(dpa_probe_report() == EACCES && reads == 0 && maps == 0);
    registers[0x20 / 4] = 4;
    registers[0x24 / 4] = 3;
    registers[SMMU_SMR(1) / 4] = SMR_VALID | 0x4a0;
    registers[SMMU_SMR(2) / 4] = SMR_VALID | (1u << 16) | 0x4a1;
    assert(smmu_open() && maps == 1);
    uint32_t startup_reads = reads;
    boot_arg = 1;
    assert(dpa_probe_report() == EAGAIN && reads == startup_reads && maps == 1);
    assert(smmu_open() && reads == 2 * startup_reads && maps == 2);
    assert(dpa_probe_report() == 0 && dpa_probe_report() == 0);
    assert(dpa_sample.scanned == 4 && dpa_sample.matches == 2);
    assert(dpa_sample.first_slot == 1 && dpa_sample.first_smr == (SMR_VALID | 0x4a0));
    assert(reads == 2 * startup_reads && maps == 2);
    registers[SMMU_SMR(1) / 4] = 0x4a0;
    registers[SMMU_SMR(2) / 4] = SMR_VALID | 0x4a1;
    assert(smmu_open() && dpa_probe_report() == 0 && dpa_sample.matches == 0);
    registers[SMMU_SMR(3) / 4] = UINT32_MAX;
    assert(smmu_open() && dpa_probe_report() == EIO);
    assert(reads == 4 * startup_reads && maps == 4 && !held);
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "probe.c"
    exe = source.with_suffix("")
    source.write_text(defs + "\n" + harness + "\n" + scan + "\n" + cases)
    subprocess.run(["clang", "-std=c17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-I", str(dev / "annibale"),
                    str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
