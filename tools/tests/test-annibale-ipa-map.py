#!/usr/bin/env python3
"""Host ASan+UBSan unit tests for bounded/chunked carveout mapping in annibale_ipa.c."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
IPA_C = ROOT / "xnu/files/bsd/dev/annibale/annibale_ipa.c"
ipa_src = IPA_C.read_text()


def extract_c_function(src: str, signature_prefix: str) -> str:
    idx = src.find(signature_prefix)
    if idx < 0:
        raise AssertionError(f"missing {signature_prefix!r} in {IPA_C}")
    line_start = src.rfind("\n", 0, idx)
    ret_start = src.rfind("\n", 0, line_start)
    start = 0 if ret_start < 0 else ret_start + 1
    brace = src.find("{", idx)
    depth = 0
    for pos in range(brace, len(src)):
        if src[pos] == "{":
            depth += 1
        elif src[pos] == "}":
            depth -= 1
            if depth == 0:
                return src[start : pos + 1]
    raise AssertionError(f"unbalanced braces for {signature_prefix!r}")


assert "ml_io_map_unmappable(mem_phys, region_size" not in ipa_src
assert "#define IPA_CARVEOUT_MAP_CHUNK" in ipa_src
assert "annibale_ufs_fat16_fw_stream(" in IPA_C.with_name("annibale_ipa_mdt.inc").read_text()
assert "annibale_ufs_fat16_fw_stream(" in IPA_C.with_name("annibale_adsp_fw.inc").read_text()
assert "ml_io_map_unmappable(" not in (ROOT / "xnu/files/bsd/dev/mhi/mhi_pcie_fw.c").read_text()

carveout_src = IPA_C.with_name("annibale_carveout.h").read_text()
carveout_clean = "\n".join(
    line for line in carveout_src.splitlines()
    if not line.startswith("#ifndef _ANNIBALE_CARVEOUT_H_")
    and not line.startswith("#define _ANNIBALE_CARVEOUT_H_")
    and not line.startswith("#endif /* _ANNIBALE_CARVEOUT_H_ */")
)

ipa_defines = "\n".join(re.findall(r"^#define IPA_(?:GSI_MEM_(?:PHYS|SIZE)|PAS_ID)\b.*", ipa_src, re.M))
helpers_src = "\n\n".join([
    carveout_clean,
    extract_c_function(ipa_src, "annibale_read_fw_file("),
    extract_c_function(IPA_C.with_name("annibale_ipa_mdt.inc").read_text(), "annibale_load_mdt_image("),
])

harness = f'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;

#define PAGE_SHIFT 14u
#define PAGE_SIZE (1u << PAGE_SHIFT)
#define PAGE_MASK (PAGE_SIZE - 1u)
#define VM_WIMG_WCOMB 2u
#define Z_WAITOK 0
#define SCM_PAS_MEM_SETUP 0x0202u
#define IPA_TZ_HDR_SLOTS 3u
#define IPA_TZ_HDR_SLOT_SZ 0x10000u
#define IPA_CARVEOUT_MAP_CHUNK  0x00400000ULL
{ipa_defines}

struct ipa_elf32_phdr {{
    uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
}};

#define MPSS_TEST_BASE 0x8bc00000ULL
#define MOCK_CAP  0x03200000ULL
#define MOCK_REGION_REPORTED 0x0f600000ULL

static uint64_t mock_base = MPSS_TEST_BASE;
static struct {{ uint64_t pas, phys, size; unsigned calls; bool reject; }} mock_setup;

static uint8_t *mock_carveout;
static uint8_t mock_hdr[IPA_TZ_HDR_SLOTS][IPA_TZ_HDR_SLOT_SZ];
static vm_offset_t ipa_tz_hdr_va[IPA_TZ_HDR_SLOTS];
static uint64_t ipa_tz_hdr_pa[IPA_TZ_HDR_SLOTS];

struct mock_file {{
    char name[32];
    const uint8_t *data;
    uint32_t size;
    bool is_override;
}};
static struct mock_file mock_files[8];
static unsigned mock_file_count;
static uint32_t mock_mdt_probe_size;
static void *fat_buffer;
static uint64_t fat_capacity;

static uint64_t active_map_pa, max_map_sz, total_mapped_bytes;
static size_t active_map_sz;
static bool map_open;
static unsigned map_calls, unmap_calls, fail_on_map_call, pas_init_calls;

static bool ipa_ensure_tz_hdr_pages(void) {{
    for (unsigned s = 0; s < IPA_TZ_HDR_SLOTS; s++) {{
        ipa_tz_hdr_va[s] = (vm_offset_t)mock_hdr[s];
        ipa_tz_hdr_pa[s] = 0xcf6fc000ULL + (uint64_t)s * IPA_TZ_HDR_SLOT_SZ;
    }}
    return true;
}}
static int64_t pas_init_try(uint32_t pas, uint64_t hdr_pa, uint64_t *res1, bool *terminal) {{
    (void)pas; (void)hdr_pa;
    pas_init_calls++;
    *res1 = 0;
    *terminal = true;
    return 0;
}}
static int64_t annibale_tz_smc(uint64_t fn, uint64_t ai, uint64_t a0, uint64_t a1,
    uint64_t a2, uint64_t a3, uint64_t *res1_out, bool *terminal) {{
    if (terminal != NULL) *terminal = true;
    assert(fn == SCM_PAS_MEM_SETUP && ai == 3 && a3 == 0 && map_calls == 0);
    mock_setup.pas = a0;
    mock_setup.phys = a1;
    mock_setup.size = a2;
    mock_setup.calls++;
    *res1_out = 0;
    return mock_setup.reject ? -2 : 0;
}}

static vm_offset_t ml_io_map_unmappable(vm_offset_t pa, vm_size_t sz, unsigned int fl) {{
    assert(fl == VM_WIMG_WCOMB);
    assert(!map_open);
    assert((pa & PAGE_MASK) == 0 && (sz & PAGE_MASK) == 0 && sz > 0);
    map_calls++;
    if (fail_on_map_call != 0 && map_calls == fail_on_map_call) {{
        return 0;
    }}
    assert(pa >= mock_base && (pa - mock_base) + sz <= MOCK_CAP);
    assert(sz <= IPA_CARVEOUT_MAP_CHUNK + PAGE_SIZE);
    map_open = true;
    active_map_pa = pa;
    active_map_sz = sz;
    if (sz > max_map_sz) max_map_sz = sz;
    total_mapped_bytes += sz;
    return (vm_offset_t)(mock_carveout + (pa - mock_base));
}}

static void ml_io_unmap(vm_offset_t va, vm_size_t sz) {{
    assert(map_open);
    assert(va == (vm_offset_t)(mock_carveout + (active_map_pa - mock_base)));
    assert(sz == active_map_sz);
    map_open = false;
    unmap_calls++;
}}

static uint8_t *annibale_read_fw_override(const char *name, uint64_t *sz, bool *need_free) {{
    *sz = 0;
    *need_free = false;
    for (unsigned i = 0; i < mock_file_count; i++) {{
        if (mock_files[i].is_override && strcmp(mock_files[i].name, name) == 0) {{
            uint8_t *cp = malloc(mock_files[i].size);
            assert(cp != NULL);
            memcpy(cp, mock_files[i].data, mock_files[i].size);
            *sz = mock_files[i].size;
            *need_free = true;
            return cp;
        }}
    }}
    return NULL;
}}

static bool annibale_ufs_fat16_fw_read(const char *name, uint64_t *sz, volatile void *dst, uint64_t cap) {{
    for (unsigned i = 0; i < mock_file_count; i++) {{
        if (!mock_files[i].is_override && strcmp(mock_files[i].name, name) == 0) {{
            *sz = mock_files[i].size;
            if (dst == NULL) {{
                if (mock_mdt_probe_size != 0 && strcmp(name, "ipa_fws.mdt") == 0) {{
                    *sz = mock_mdt_probe_size;
                }}
                return true;
            }}
            if (*sz > cap) {{
                return false;
            }}
            for (uint32_t j = 0; j < mock_files[i].size; j++) {{
                ((volatile uint8_t *)dst)[j] = mock_files[i].data[j];
            }}
            return true;
        }}
    }}
    return false;
}}

static bool annibale_ufs_fat16_fw_stream(const char *name, uint64_t *sz, uint64_t cap,
    bool (*sink)(void *ctx, uint64_t offset, const uint8_t *data, uint32_t len), void *ctx) {{
    for (unsigned i = 0; i < mock_file_count; i++) {{
        if (!mock_files[i].is_override && strcmp(mock_files[i].name, name) == 0) {{
            *sz = mock_files[i].size;
            if (mock_files[i].size > cap) {{
                return false;
            }}
            const uint32_t io_cap = 262144u;
            for (uint32_t off = 0; off < mock_files[i].size; off += io_cap) {{
                uint32_t ask = mock_files[i].size - off;
                if (ask > io_cap) ask = io_cap;
                if (!sink(ctx, off, mock_files[i].data + off, ask)) {{
                    return false;
                }}
            }}
            return true;
        }}
    }}
    return false;
}}

static void *kalloc_data(uint64_t size, int flags) {{
    assert(fat_buffer == NULL && flags == Z_WAITOK);
    fat_buffer = malloc(size);
    fat_capacity = size;
    return fat_buffer;
}}

static void kfree_data(void *p, uint64_t sz) {{
    if (p == fat_buffer) {{
        assert(sz == fat_capacity);
        fat_buffer = NULL;
    }}
    free(p);
}}

{helpers_src}

static void build_elf(uint8_t *mdt, uint32_t e_phoff, const struct ipa_elf32_phdr *phs, uint16_t count) {{
    memset(mdt, 0, e_phoff + count * sizeof(*phs));
    mdt[0] = 0x7f; mdt[1] = 'E'; mdt[2] = 'L'; mdt[3] = 'F';
    mdt[4] = 1; mdt[5] = 1; mdt[6] = 1;
    memcpy(mdt + 28, &e_phoff, 4);
    uint16_t phentsz = 32;
    memcpy(mdt + 42, &phentsz, 2);
    memcpy(mdt + 44, &count, 2);
    memcpy(mdt + e_phoff, phs, count * sizeof(*phs));
}}

static void reset_env(void) {{
    memset(mock_carveout, 0x5a, MOCK_CAP);
    mock_file_count = 0;
    mock_setup.calls = 0;
    mock_setup.reject = false;
    pas_init_calls = 0;
    map_open = false;
    map_calls = 0;
    unmap_calls = 0;
    max_map_sz = 0;
    total_mapped_bytes = 0;
    fail_on_map_call = 0;
}}

static void test_k90_gsi_image(void) {{
    /* Loadable entries from K90 ipa_fws.mdt; use synthetic segment contents. */
    struct ipa_elf32_phdr phs[5] = {{
        {{ .filesz = 0xd4, .flags = 0x07000000 }},
        {{ .type = 1, .paddr = 0, .filesz = 0x4818, .memsz = 0x8100, .flags = 0x08000007 }},
        {{ .type = 1, .paddr = 0x8100, .filesz = 0x80, .memsz = 0x80, .flags = 0x08000007 }},
        {{ .type = 1, .paddr = 0x8180, .filesz = 0x3e8, .memsz = 0x3e8, .flags = 0x08000007 }},
        {{ .filesz = 0xf98, .memsz = 0xf98, .flags = 0x02000000 }},
    }};
    const uint64_t phys = 0x9b090000, size = 0xa000;
    const uint32_t pas = 15;
    const size_t gsi_off = 0x10000;
    uint8_t mdt[52 + 5 * 32], b01[0x4818], b02[0x80], b03[0x3e8];
    uint32_t used_pas = 0;

    mock_base = 0x9b080000;
    reset_env();
    build_elf(mdt, 52, phs, 5);
    memset(b01, 0x11, sizeof(b01));
    memset(b02, 0x22, sizeof(b02));
    memset(b03, 0x33, sizeof(b03));
    mock_files[0] = (struct mock_file){{ "ipa_fws.mdt", mdt, sizeof(mdt), true }};
    mock_files[1] = (struct mock_file){{ "ipa_fws.b01", b01, sizeof(b01), false }};
    mock_files[2] = (struct mock_file){{ "ipa_fws.b02", b02, sizeof(b02), true }};
    mock_files[3] = (struct mock_file){{ "ipa_fws.b03", b03, sizeof(b03), false }};
    mock_file_count = 4;

    assert(!annibale_load_mdt_image("ipa_fws", pas, 0, mock_base, 0x10000, NULL));
    assert(!annibale_load_mdt_image("ipa_fws", pas, 0, mock_base, size, NULL));
    assert(!annibale_load_mdt_image("ipa_fws", pas, 0, phys, 0x10000, NULL));
    assert(!annibale_load_mdt_image("ipa_fws", pas, 4, phys, size, NULL));
    assert(!annibale_load_mdt_image("ipa_fws", 4, 0, phys, size, NULL));
    assert(!annibale_load_mdt_image("modem", 4, pas, phys, size, NULL));
    phs[3].memsz = 0xa001 - phs[3].paddr;
    build_elf(mdt, 52, phs, 5);
    assert(!annibale_load_mdt_image("ipa_fws", pas, 0, phys, size, NULL));
    assert(pas_init_calls == 0 && mock_setup.calls == 0 && map_calls == 0);
    phs[3].memsz = sizeof(b03);
    build_elf(mdt, 52, phs, 5);

    mock_files[0].is_override = false;
    mock_mdt_probe_size = sizeof(mdt) - 1;
    assert(!annibale_load_mdt_image("ipa_fws", pas, 0, phys, size, NULL));
    assert(fat_buffer == NULL && pas_init_calls == 0 && map_calls == 0);

    mock_mdt_probe_size = sizeof(mdt) + 1024;
    assert(annibale_load_mdt_image("ipa_fws", pas, 0, phys, size, &used_pas));
    assert(fat_buffer == NULL);
    assert(used_pas == pas && pas_init_calls == 1 && mock_setup.calls == 1 && mock_setup.pas == pas);
    assert(mock_setup.phys == phys && mock_setup.size == 0x9000);
    assert(!map_open && map_calls == unmap_calls);
    const uint8_t *gsi = mock_carveout + gsi_off;
    assert(memcmp(gsi, b01, sizeof(b01)) == 0);
    for (size_t i = sizeof(b01); i < 0x8100; i++) assert(gsi[i] == 0);
    assert(memcmp(gsi + 0x8100, b02, sizeof(b02)) == 0);
    assert(memcmp(gsi + 0x8180, b03, sizeof(b03)) == 0);
    for (size_t i = 0x8568; i < 0x9000; i++) assert(gsi[i] == 0);
    for (size_t i = 0; i < gsi_off; i++) assert(mock_carveout[i] == 0x5a);
    for (size_t i = 0x9000; i < 0xc000; i++) assert(gsi[i] == 0x5a);
}}

static void test_relocation_setup(const char *prefix, uint32_t pas, uint64_t phys, uint64_t region,
    const uint8_t *mdt, uint32_t size, uint64_t expected)
{{
    uint32_t used_pas = 0;

    reset_env();
    snprintf(mock_files[0].name, sizeof(mock_files[0].name), "%s.mdt", prefix);
    mock_files[0].data = mdt;
    mock_files[0].size = size;
    mock_files[0].is_override = false;
    mock_file_count = 1;
    assert(!annibale_load_mdt_image(prefix, pas, 0, phys, expected - 1, &used_pas));
    assert(pas_init_calls == 0 && mock_setup.calls == 0 && map_calls == 0);
    assert(used_pas == 0);

    /* Capture the actual MEM_SETUP arguments before any segment mapping. */
    mock_setup.reject = true;
    assert(!annibale_load_mdt_image(prefix, pas, 0, phys, region, &used_pas));
    assert(pas_init_calls == 1 && mock_setup.calls == 1 && map_calls == 0);
    assert(used_pas == pas && mock_setup.pas == pas && mock_setup.phys == phys);
    assert(mock_setup.size == expected);
}}

static void test_unaligned_relocation_padding(void) {{
    const uint64_t region = 0x4000u;
    const uint32_t span = 0x1000u;
    const uint8_t segment[32] = {{ 0x12, 0x34, 0x56, 0x78 }};
    struct ipa_elf32_phdr phs[2] = {{
        {{ .type = 1, .paddr = 0x123u, .filesz = sizeof(segment), .memsz = 0x100u, .flags = 1u << 27 }},
        {{ .type = 1, .memsz = 0x8000u, .flags = 2u << 24 }},
    }};
    uint8_t mdt[52 + sizeof(phs)];
    uint32_t used_pas = 0;

    mock_base = 0x8ba00000u;
    reset_env();
    build_elf(mdt, 52, phs, 2);
    mock_files[0] = (struct mock_file){{ "modem.mdt", mdt, sizeof(mdt), false }};
    mock_files[1] = (struct mock_file){{ "modem.b00", segment, sizeof(segment), false }};
    mock_file_count = 2;

    assert(annibale_load_mdt_image("modem", 4, 0, mock_base, region, &used_pas));
    assert(pas_init_calls == 1 && mock_setup.calls == 1 && used_pas == 4);
    assert(mock_setup.phys == mock_base && mock_setup.size == region);
    assert(map_calls != 0 && map_calls == unmap_calls && !map_open);
    assert(memcmp(mock_carveout, segment, sizeof(segment)) == 0);
    for (uint32_t offset = sizeof(segment); offset < span; offset++) {{
        assert(mock_carveout[offset] == 0);
    }}
    for (uint32_t offset = span; offset < region; offset++) {{
        assert(mock_carveout[offset] == 0x5a);
    }}
    phs[0].paddr = 0xfffu;
    phs[0].filesz = phs[0].memsz = 1;
    build_elf(mdt, 52, phs, 2);
    reset_env();
    mock_files[0] = (struct mock_file){{ "modem.mdt", mdt, sizeof(mdt), false }};
    mock_files[1] = (struct mock_file){{ "modem.b00", segment, 1, false }};
    mock_file_count = 2;
    assert(annibale_load_mdt_image("modem", 4, 0, mock_base, region, &used_pas));
    assert(mock_setup.size == region && map_calls >= 1 && map_calls == unmap_calls && !map_open);
    assert(mock_carveout[0] == segment[0] && mock_carveout[1] == 0);
    for (uint32_t offset = span; offset < region; offset++) {{
        assert(mock_carveout[offset] == 0x5a);
    }}
    puts("PASS: unaligned relocated MDT copy, padding, and diagnostic reads stay within the PAS window");
}}

static void test_k90_modem_mdt(const char *path, const char *prefix, uint32_t pas,
    uint64_t phys, uint64_t region, uint32_t size, uint64_t image_span)
{{
    FILE *file = fopen(path, "rb");
    uint8_t *mdt = malloc(size);
    uint32_t used_pas = 0;
    assert(file != NULL && mdt != NULL);
    assert(fread(mdt, 1, size, file) == size && fgetc(file) == EOF && !ferror(file));
    assert(fclose(file) == 0);

    /* A carveout smaller than the loaded image fails before PAS init. */
    reset_env();
    snprintf(mock_files[0].name, sizeof(mock_files[0].name), "%s.mdt", prefix);
    mock_files[0].data = mdt; mock_files[0].size = size; mock_files[0].is_override = false;
    mock_file_count = 1;
    assert(!annibale_load_mdt_image(prefix, pas, 0, phys, image_span - 1, &used_pas));
    assert(pas_init_calls == 0 && mock_setup.calls == 0 && map_calls == 0);

    /* MPSS and its DTB assign the full carveout to the MSA VMID, not just the ELF span: the
     * modem heap lives beyond the image, and sizing setup to the span stalled USIM app init at
     * DETECTED with the gateway unprovisioned (P13 reg-rerun 28abbda2). GSI keeps the span window
     * (test_k90_gsi_image), which is the negative control for this full-carveout requirement. */
    mock_setup.reject = true;
    assert(!annibale_load_mdt_image(prefix, pas, 0, phys, region, &used_pas));
    assert(pas_init_calls == 1 && mock_setup.calls == 1 && map_calls == 0);
    assert(used_pas == pas && mock_setup.pas == pas && mock_setup.phys == phys);
    assert(mock_setup.size == region);
    free(mdt);
}}

int main(int argc, char **argv) {{
    mock_carveout = calloc(1, MOCK_CAP);
    assert(mock_carveout != NULL);

    /* Case 1: Sub-16 KiB unaligned segment, >4 MiB override copy, >4 MiB UFS stream, >4 MiB BSS, and tail zeroing. */
    reset_env();
    uint32_t seg1_off = 0x1240u;
    uint32_t seg1_filesz = 0x500u;
    uint32_t seg1_memsz = 0x5000u;
    uint32_t seg2_off = 0x10400u;
    uint32_t seg2_filesz = 0x480000u; /* 4.5 MiB: crosses IPA_CARVEOUT_MAP_CHUNK */
    uint32_t seg2_memsz = 0xa00000u;  /* +5.5 MiB BSS: crosses chunk twice */
    uint32_t seg3_off = 0xa20300u;
    uint32_t seg3_filesz = 0x4c0000u; /* 4.75 MiB UFS non-override: must stream in <= 4 MiB chunks */
    uint32_t seg3_memsz = 0x500000u;

    uint8_t mdt1[52 + 4 * 32];
    struct ipa_elf32_phdr phs1[4] = {{
        {{ .type = 1, .paddr = (uint32_t)mock_base, .filesz = 52 + 4 * 32, .memsz = 0x1000, .flags = 0 }},
        {{ .type = 1, .paddr = (uint32_t)mock_base + seg1_off, .filesz = seg1_filesz, .memsz = seg1_memsz, .flags = 0 }},
        {{ .type = 1, .paddr = (uint32_t)mock_base + seg2_off, .filesz = seg2_filesz, .memsz = seg2_memsz, .flags = 0 }},
        {{ .type = 1, .paddr = (uint32_t)mock_base + seg3_off, .filesz = seg3_filesz, .memsz = seg3_memsz, .flags = 0 }},
    }};
    build_elf(mdt1, 52, phs1, 4);

    uint8_t *b00 = malloc(phs1[0].filesz);
    uint8_t *b01 = malloc(seg1_filesz);
    uint8_t *b02 = malloc(seg2_filesz);
    uint8_t *b03 = malloc(seg3_filesz);
    assert(b00 && b01 && b02 && b03);
    for (uint32_t i = 0; i < phs1[0].filesz; i++) b00[i] = (uint8_t)(0x10u + (i & 0x3fu));
    b00[0] = 0x41; b00[1] = 0x42; b00[2] = 0x43; b00[3] = 0x44;
    memset(b01, 0x3c, seg1_filesz);
    for (uint32_t i = 0; i < seg2_filesz; i++) b02[i] = (uint8_t)(0x80u ^ (i & 0x7fu));
    for (uint32_t i = 0; i < seg3_filesz; i++) b03[i] = (uint8_t)(0x33u + (i & 0x55u));

    strcpy(mock_files[0].name, "modem.mdt"); mock_files[0].data = mdt1; mock_files[0].size = sizeof(mdt1); mock_files[0].is_override = false;
    strcpy(mock_files[1].name, "modem.b00"); mock_files[1].data = b00; mock_files[1].size = phs1[0].filesz; mock_files[1].is_override = false;
    strcpy(mock_files[2].name, "modem.b01"); mock_files[2].data = b01; mock_files[2].size = seg1_filesz; mock_files[2].is_override = false;
    strcpy(mock_files[3].name, "modem.b02"); mock_files[3].data = b02; mock_files[3].size = seg2_filesz; mock_files[3].is_override = true;
    strcpy(mock_files[4].name, "modem.b03"); mock_files[4].data = b03; mock_files[4].size = seg3_filesz; mock_files[4].is_override = false;
    mock_file_count = 5;

    uint32_t used_pas = 99;
    assert(annibale_load_mdt_image("modem", 4, 0, mock_base, MOCK_REGION_REPORTED, &used_pas));
    assert(used_pas == 4);
    assert(pas_init_calls == 1 && mock_setup.calls == 1 && mock_setup.phys == mock_base);
    assert(mock_setup.size == MOCK_REGION_REPORTED);
    assert(!map_open && map_calls == unmap_calls && map_calls >= 8);
    assert(max_map_sz <= IPA_CARVEOUT_MAP_CHUNK + PAGE_SIZE);
    assert(memcmp(mock_carveout, b00, phs1[0].filesz) == 0);
    assert(mock_carveout[seg1_off - 1] == 0x5a);
    assert(memcmp(mock_carveout + seg1_off, b01, seg1_filesz) == 0);
    for (uint32_t z = seg1_off + seg1_filesz; z < seg1_off + seg1_memsz; z++) assert(mock_carveout[z] == 0);
    assert(mock_carveout[seg1_off + seg1_memsz] == 0x5a);
    assert(memcmp(mock_carveout + seg2_off, b02, seg2_filesz) == 0);
    for (uint32_t z = seg2_off + seg2_filesz; z < seg2_off + seg2_memsz; z++) assert(mock_carveout[z] == 0);
    assert(memcmp(mock_carveout + seg3_off, b03, seg3_filesz) == 0);
    for (uint32_t z = seg3_off + seg3_filesz; z < seg3_off + seg3_memsz; z++) assert(mock_carveout[z] == 0);
    uint32_t highest = seg3_off + seg3_memsz;
    uint32_t span = (highest + 0xfffu) & ~0xfffu;
    for (uint32_t z = highest; z < span; z++) assert(mock_carveout[z] == 0);

    /* Case 2: Map failure mid-way must unmap/free cleanly without leaks. */
    reset_env();
    mock_file_count = 5;
    fail_on_map_call = 3;
    assert(!annibale_load_mdt_image("modem", 4, 0, mock_base, MOCK_REGION_REPORTED, &used_pas));
    assert(!map_open && map_calls == 3 && unmap_calls == 2);

    /* Case 3: Verify 48,660,480-byte issue-#4 segment streams across 12 bounded windows without exceeding 4 MiB + PAGE_SIZE. */
    uint8_t *big = malloc(48660480u);
    assert(big != NULL);
    for (size_t i = 0; i < 48660480u; i++) big[i] = (uint8_t)(i * 13u + 7u);
    struct annibale_carveout_stream big_stream = {{ .base_phys = mock_base, .total_len = 48660480ULL }};
    reset_env();
    for (uint64_t off = 0; off < 48660480ULL; off += 262144u) {{
        uint32_t ask = (48660480ULL - off) > 262144u ? 262144u : (uint32_t)(48660480ULL - off);
        assert(annibale_carveout_stream_write(&big_stream, off, big + off, ask));
        assert(max_map_sz <= IPA_CARVEOUT_MAP_CHUNK + PAGE_SIZE);
    }}
    annibale_carveout_stream_close(&big_stream);
    assert(!map_open && map_calls == 12 && unmap_calls == 12);
    assert(memcmp(mock_carveout, big, 48660480u) == 0);
    assert(mock_carveout[48660480u] == 0x5a);
    free(big);

    free(b00);
    free(b01);
    free(b02);
    free(b03);
    test_k90_gsi_image();

    /* Absolute ELF end 0x1123 rounds to 0x2000, then subtract the base 0x123. */
    struct ipa_elf32_phdr unaligned[2] = {{
        {{ .type = 1, .paddr = 0x123u, .memsz = 0x1000u, .flags = 1u << 27 }},
        {{ .type = 1, .memsz = 0x8000u, .flags = 2u << 24 }},
    }};
    uint8_t unaligned_mdt[52 + sizeof(unaligned)];
    build_elf(unaligned_mdt, 52, unaligned, 2);
    test_relocation_setup("modem", 4, 0x8ba00000u, 0x1eddu, unaligned_mdt, sizeof(unaligned_mdt), 0x1eddu);

    test_unaligned_relocation_padding();

    assert(argc == 1 || argc == 3);
    if (argc == 3) {{
        test_k90_modem_mdt(argv[1], "modem", 4, 0x8ba00000u, 0xf600000u, 9016, 0xe400000u);
        test_k90_modem_mdt(argv[2], "modem_dtb", 38, 0x9b000000u, 0x80000u, 5396, 0x1c000u);
        puts("PASS: OS3.0.303.0 K90 PAS4 and PAS38 MDT setup arguments");
    }}
    free(mock_carveout);
    printf("PASS: annibale_ipa chunked page-aligned carveout map tests (ASan+UBSan)\\n");
    return 0;
}}
'''

with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / "test.c"
    exe = Path(tmp) / "test"
    src.write_text(harness)
    subprocess.run([
        "cc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        str(src), "-o", str(exe),
    ], check=True)
    subprocess.run([str(exe), *sys.argv[1:]], check=True)
