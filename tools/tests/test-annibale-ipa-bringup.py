#!/usr/bin/env python3
"""Exercise the IPA/GSI bring-up sequencing and preflight gating."""
from pathlib import Path
import subprocess
import tempfile

source_dir = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale"
HARNESS = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "annibale_ipa_bringup.inc"

static int fail_stage;   /* 0: none; else the ops index that fails */
static int calls[6];
static int ok_icc(void){ calls[0]++; return fail_stage==1?EIO:0; }
static int ok_smmu(void){ calls[1]++; return fail_stage==2?EIO:0; }
static int ok_pas(void){ calls[2]++; return fail_stage==3?EIO:0; }
static int ok_gsi(void){ calls[3]++; return fail_stage==4?EIO:0; }
static int ok_dpm(void){ calls[4]++; return fail_stage==5?EIO:0; }
static int ok_ep(void){ assert(calls[4] == 1); calls[5]++; return fail_stage==6?EIO:0; }
static const struct ipa_bringup_ops ops = { ok_icc, ok_smmu, ok_pas, ok_gsi, ok_dpm, ok_ep };
static const struct ipa_bringup_preflight good = { true, true, true, true, true, true };

static void run_to_end(struct ipa_bringup *b, const struct ipa_bringup_preflight *p)
{
    for (unsigned i = 0; i < 16 && b->stage != IPA_BRINGUP_READY &&
         b->stage != IPA_BRINGUP_FAILED; i++)
        ipa_bringup_step(b, &ops, p);
}

static void test_preflight_gating(void)
{
    struct ipa_bringup b;
    struct ipa_bringup_preflight p;
    struct { bool ip0, bcm, quant, smmu, ee, ep; enum ipa_bringup_stop stop; } cases[] = {
        { false, true, true, true, true, true, IPA_STOP_IP0_UNRESOLVED },
        { true, false, true, true, true, true, IPA_STOP_IP0_UNRESOLVED },
        { true, true, false, true, true, true, IPA_STOP_IP0_QUANTIZE },
        { true, true, true, false, true, true, IPA_STOP_SMMU_SID },
        { true, true, true, true, false, true, IPA_STOP_GSI_EE },
        { true, true, true, true, true, false, IPA_STOP_ENDPOINTS },
    };
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
        memset(&b, 0, sizeof(b)); memset(calls, 0, sizeof(calls));
        p = (struct ipa_bringup_preflight){ cases[i].ip0, cases[i].bcm, cases[i].quant,
            cases[i].smmu, cases[i].ee, cases[i].ep };
        run_to_end(&b, &p);
        assert(b.stage == IPA_BRINGUP_FAILED && b.stop == cases[i].stop);
        assert(!b.icc_acquired && calls[0] == 0);   /* no power committed before preflight passes */
    }
}

static void test_happy_path(void)
{
    struct ipa_bringup b; memset(&b, 0, sizeof(b)); memset(calls, 0, sizeof(calls));
    fail_stage = 0;
    run_to_end(&b, &good);
    assert(b.stage == IPA_BRINGUP_READY && b.stop == IPA_STOP_NONE);
    assert(b.icc_acquired && b.pas_loaded && b.gsi_ready && b.dpm_opened);
    assert(calls[0]==1 && calls[1]==1 && calls[2]==1 && calls[3]==1 && calls[4]==1 && calls[5]==1);
}

static void test_stage_failure(void)
{
    struct ipa_bringup b;
    enum ipa_bringup_stop stops[] = { IPA_STOP_ICC, IPA_STOP_SMMU_SID, IPA_STOP_PAS,
        IPA_STOP_GSI_ALLOC, IPA_STOP_DPM, IPA_STOP_ENDPOINTS };
    for (unsigned s = 1; s <= sizeof(stops)/sizeof(stops[0]); s++) {
        memset(&b, 0, sizeof(b)); memset(calls, 0, sizeof(calls));
        fail_stage = (int)s;
        run_to_end(&b, &good);
        assert(b.stage == IPA_BRINGUP_FAILED && b.stop == stops[s-1]);
        /* stages after the failing one are never invoked */
        for (unsigned k = s; k < sizeof(calls)/sizeof(calls[0]); k++) assert(calls[k] == 0);
        /* earlier acquired resources are retained for teardown */
        assert(b.icc_acquired == (s > 1));
        assert(b.pas_loaded == (s > 3));
        assert(b.dpm_opened == (s > 5));
    }
    fail_stage = 0;
}

int main(void)
{
    test_preflight_gating();
    test_happy_path();
    test_stage_failure();
    printf("PASS: IPA/GSI bring-up preflight gating, ordering and failure retention\n");
    return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "test.c"
    exe = source.with_suffix("")
    source.write_text(HARNESS)
    subprocess.run(["clang", "-std=c17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(source_dir), str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
