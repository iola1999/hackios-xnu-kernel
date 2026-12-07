#!/usr/bin/env python3
"""Exercise the IPA 5.5 endpoint init register packing/apply against a simulated register file."""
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
#include "annibale_ipa_ep.inc"

static uint32_t regs[0x2000 / 4];
static uint32_t wr_off[16]; static uint32_t wr_val[16]; static unsigned wr_n;
static uint32_t op_rd(uint32_t off) { assert(off % 4 == 0 && off < sizeof(regs)); return regs[off / 4]; }
static void op_wr(uint32_t off, uint32_t v)
{
    assert(off % 4 == 0 && off < sizeof(regs));
    regs[off / 4] = v;
    if (wr_n < 16) { wr_off[wr_n] = off; wr_val[wr_n] = v; }
    wr_n++;
}
static const struct ipa_ep_ops ops = { op_rd, op_wr };

__DEVICE_SETUP__

static void test_mode_pack(void)
{
    assert(ipa_ep_mode_val(2, 24) == 0x182u);          /* mode 2, dst 24<<4 */
    assert(ipa_ep_mode_val(7, 0xff) == (0x7u | 0xff0u)); /* fields saturate at their masks */
    assert(ipa_ep_mode_val(0, 0) == 0);
}
static void test_hdr_pack(void)
{
    struct ipa_ep_hdr_cfg h = {
        .hdr_len = 0x45, .hdr_ofst_metadata = 0x42, .hdr_additional_const_len = 3,
        .hdr_ofst_pkt_size = 4, .hdr_ofst_metadata_valid = true,
        .hdr_ofst_pkt_size_valid = true, .hdr_len_inc_deagg_hdr = true,
    };
    /* hdr_len 0x45 -> LSB 0x05, MSB 1<<28; meta 0x42 -> LSB 0x02<<7, MSB 1<<30. */
    assert(ipa_ep_hdr_val(&h) == 0x58486145u);
    struct ipa_ep_hdr_cfg z = { .hdr_len = 4 };
    assert(ipa_ep_hdr_val(&z) == 4u);                  /* short header, no MSB */
}
static void test_aggr_pack(void)
{
    struct ipa_ep_aggr_cfg a = {
        .aggr_en = 1, .aggr_type = 2, .byte_limit = 10, .time_limit = 5, .pkt_limit = 8,
        .sw_eof_active = true, .hard_byte_limit_en = true, .coal_l2 = true,
    };
    assert(ipa_ep_aggr_val(&a) == 0x14905149u);
    struct ipa_ep_aggr_cfg over = { .byte_limit = 64, .pkt_limit = 65, .time_limit = 5 };
    /* Overflow must not turn a byte limit into zero or a packet limit into one. */
    assert(ipa_ep_aggr_val(&over) == ((63u << 5) | (5u << 12) | (63u << 17)));
}
static void test_apply_order(void)
{
    memset(regs, 0, sizeof(regs)); wr_n = 0;
    struct ipa_ep_cfg c = {
        .ep = IPA_EP_WAN_RX, .mode = 2, .dst_pipe = 24,
        .hdr = {
            .hdr_len = 8, .hdr_ofst_metadata = 1, .hdr_ofst_metadata_valid = true,
            .hdr_ofst_pkt_size = 2, .hdr_ofst_pkt_size_valid = true,
        },
        .hdr_ext = { .len_or_pad_valid = true, .payload_len_inc_padding = true },
        .hdr_metadata = 0xdeadbeef, .hdr_metadata_mask = 0xff000000,
        .aggr = { .aggr_en = 0 }, .enable = true,
    };
    assert(ipa_ep_apply(&ops, &c) == 0);
    assert(wr_n == 8);
    assert(wr_off[0] == IPA_EP_CTRL(24) && wr_val[0] == IPA_EP_CTRL_DELAY_BMSK);
    assert(wr_off[1] == IPA_EP_MODE(24) && wr_val[1] == 0x182u);
    assert(wr_off[2] == IPA_EP_HDR(24) && wr_val[2] == 0x002800c8u);
    assert(wr_off[3] == 0x1c14 && wr_val[3] == 0xbu);
    assert(wr_off[4] == IPA_EP_HDR_METADATA_MASK(24) && wr_val[4] == 0xff000000u);
    assert(wr_off[5] == IPA_EP_HDR_METADATA(24) && wr_val[5] == 0xdeadbeefu);
    assert(wr_off[6] == IPA_EP_AGGR(24));
    assert(wr_off[7] == IPA_EP_CTRL(24) && wr_val[7] == 0u);
    assert(regs[IPA_EP_CTRL(24) / 4] == 0u);           /* enabled */
}
static void test_hdr_ext_pack(void)
{
    const struct ipa_ep_cfg c = {
        .hdr = { .hdr_ofst_pkt_size = 0x83, .hdr_additional_const_len = 0xc4 },
        .hdr_ext = {
            .little_endian = true, .len_or_pad_valid = true, .total_len = true,
            .payload_len_inc_padding = true, .len_or_pad_offset = 0x45,
            .pad_to_alignment = 2, .bytes_to_remove_valid = true, .bytes_to_remove = 5,
        },
    };
    assert(ipa_ep_hdr_val(&c.hdr) == 0x00308000u);
    assert(ipa_ep_hdr_ext_val(&c.hdr, &c.hdr_ext) == 0x0579085eu);
}
static void test_apply_disable(void)
{
    memset(regs, 0, sizeof(regs)); wr_n = 0;
    struct ipa_ep_cfg c = { .ep = IPA_EP_WAN_TX, .enable = false };
    assert(ipa_ep_apply(&ops, &c) == 0);
    assert(regs[IPA_EP_CTRL(2) / 4] == IPA_EP_CTRL_DELAY_BMSK);  /* left delayed */
}
static void test_bad_args(void)
{
    struct ipa_ep_cfg c = { .ep = IPA_EP_WAN_TX };
    assert(ipa_ep_apply(NULL, &c) == EINVAL);
    struct ipa_ep_ops bad = ops; bad.wr = NULL;
    assert(ipa_ep_apply(&bad, &c) == EINVAL);
    assert(ipa_ep_apply(&ops, NULL) == EINVAL);
    struct ipa_ep_cfg oob = { .ep = IPA_EP_MAX };
    assert(ipa_ep_apply(&ops, &oob) == EINVAL);
}
static void test_wan_offsets(void)
{
    /* P13 §6 mapping: per-endpoint block base 0x1000 stride 0x80. */
    assert(IPA_EP_WAN_TX == 2 && IPA_EP_WAN_RX == 24 && IPA_EP_WAN_COAL_RX == 23 && IPA_EP_CMD_TX == 14);
    assert(IPA_EP_CTRL(2) == 0x1100 && IPA_EP_MODE(24) == 0x1c20 && IPA_EP_AGGR(14) == 0x1724);
}
static void test_wan_setup_requires_enabled_pair(void)
{
    struct ipa_ep_cfg pair[] = {
        { .ep = IPA_EP_WAN_TX, .enable = true },
        { .ep = IPA_EP_WAN_RX, .enable = false },
    };
    wr_n = 0;
    assert(ipa_data_ep_setup() == ENOTSUP && wr_n == 0);
    annibale_ipa_ep_set_ops(&ops, pair, 1);
    assert(ipa_data_ep_setup() == ENOTSUP && wr_n == 0);
    annibale_ipa_ep_set_ops(&ops, pair, 2);
    assert(ipa_data_ep_setup() == ENOTSUP && wr_n == 0);
    pair[1].ep = pair[0].ep;
    annibale_ipa_ep_set_ops(&ops, pair, 2);
    assert(ipa_data_ep_setup() == EINVAL && wr_n == 0);
    pair[1].ep = IPA_EP_WAN_RX;
    pair[1].enable = true;
    annibale_ipa_ep_set_ops(&ops, pair, 2);
    assert(ipa_data_ep_setup() == 0 && wr_n == 16);
    assert(regs[IPA_EP_CTRL(2) / 4] == 0 && regs[IPA_EP_CTRL(24) / 4] == 0);
}
int main(void)
{
    test_mode_pack();
    test_hdr_pack();
    test_hdr_ext_pack();
    test_aggr_pack();
    test_apply_order();
    test_apply_disable();
    test_bad_args();
    test_wan_offsets();
    test_wan_setup_requires_enabled_pair();
    printf("PASS: IPA 5.5 endpoint init register packing, configure-then-enable apply and validation\n");
    return 0;
}
'''
data = (source_dir / "annibale_ipa_data.inc").read_text()
setup = data[data.index("#define IPA_EP_WAN_CFG_MAX"):data.index("static int\nipa_data_pas_load")]
with tempfile.TemporaryDirectory() as tmp:
    source = Path(tmp) / "test.c"
    exe = source.with_suffix("")
    source.write_text(HARNESS.replace("__DEVICE_SETUP__", setup))
    subprocess.run(["clang", "-std=c17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(source_dir), str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
