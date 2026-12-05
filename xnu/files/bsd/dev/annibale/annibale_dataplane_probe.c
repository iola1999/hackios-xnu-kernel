/*
 * Read-only IPA/GSI/apps-SMMU dataplane observation probe (P13 OBSERVE-PLAN §7 HackiOS gaps).
 *
 * The stock B slot can read the device tree, RMNET format, ipa/stats, gsi IPC log and interrupts,
 * but the raw GSI chstate/CNTXT registers, the apps SMMU SMR/S2CR/CBAR slots and the IPA core
 * register window have no read-only stock entry (gsi debugfs is write-only, apps_smmu has no
 * read-only debugfs, /dev/mem is limited by CONFIG_STRICT_DEVMEM). This probe maps those three
 * windows and reads them once per sysctl trigger so the observation round can record the AP EE0
 * GSI capacity/reserved ranges and the AP SID 0x4a0 SMMU mapping.
 *
 * Strictly read-only: it issues only volatile loads, never writes a register, never powers a block,
 * never allocates a channel or event ring and never commits IPA power. A window that reads back
 * 0xffffffff is treated as unpowered/inaccessible: the probe stops that window and records the
 * node/offset/value, then moves to the next window. It does not retry power and does not write.
 *
 * Gating: the kern.annibale.dpa_probe sysctl runs the collection only when the boot argument
 * dpa_probe=1 is present (an explicitly selected diagnostic, default off, not in the daily payload).
 * With the argument absent the handler returns EACCES and touches no hardware. The probe never
 * changes smmu_sid_owned or gsi_ee_confirmed; those gates are filled by the main session from the
 * recorded readings, not by this probe.
 *
 * Offsets: GSI are the GSI_VER_5_5 entries of the vendor gsihal register table
 * (gsihal_reg.c, LA.VENDOR.15.4.0.r1-15000-pakala.0), resolved for EE0 (n_ofst=0), as parsed in
 * out/p13-ipa-gsi-transport.al3hLxyA/gsi-5_5-regs.json and reused by annibale_ipa_gsi.inc. The
 * apps SMMU offsets match the existing bypass readers (mhi_pcie_fw.c smmu_open,
 * annibale_ipa_smmu.inc): IDR0 0x20, IDR1 0x24, SMR(n) 0x800+4n, S2CR(n) 0xc00+4n,
 * CBAR(n) 0x1000+4n, CBA2R(n) 0x1800+4n. The IPA wrapper base is IPA_WRAPPER_PHYS 0x03e00000;
 * ipa_reg_base_ofst is a device-confirmation gap (ipam.ko ctrl table) and is not presumed here.
 */

#ifndef DPA_PROBE_HOST_TEST
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
SYSCTL_DECL(_kern_annibale);

static uint32_t
dpa_rd32(uint64_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__builtin_arm_dsb(0xf);
	return v;
}
#else
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
/* The host harness supplies ml_io_map, dpa_rd32 and PE_parse_boot_argn against a register file. */
extern uint64_t ml_io_map(uint64_t phys, uint64_t size);
extern uint32_t dpa_rd32(uint64_t base, uint32_t off);
extern int PE_parse_boot_argn(const char *name, void *value, int max_len);
#endif

/* GSI window (IPA wrapper内 0x03e04000, size 0x000fc000). */
#define DPA_GSI_PHYS            0x03e04000ULL
#define DPA_GSI_SIZE            0x000fc000ULL
/* apps SMMU global space 0 (0x15000000 + 0x100000). */
#define DPA_SMMU_PHYS           0x15000000ULL
#define DPA_SMMU_SIZE           0x00100000ULL
/* IPA wrapper base; the core register sub-region sits below GSI at +0x4000. */
#define DPA_IPA_PHYS            0x03e00000ULL
#define DPA_IPA_SIZE            0x00004000ULL

/* GSI EE0 offsets (gsi-5_5-regs.json, n_ofst=0). */
#define DPA_GSI_CFG             0x0000u
#define DPA_GSI_MCS_CFG         0xb000u
#define DPA_GSI_SW_VERSION      0x25044u   /* GSI_EE_n_GSI_SW_VERSION; hw GSI_VER ofst absent from table */
#define DPA_GSI_TYPE_IRQ        0x25080u
#define DPA_GSI_INTSET          0x25220u
#define DPA_GSI_IEOB_IRQ        0x120b0u
#define DPA_GSI_IEOB_MSK        0x120b8u
#define DPA_GSI_IEOB_IRQ_k      0x250a8u   /* group 0; group stride 4 */
#define DPA_GSI_CH_CNTXT_0(k)   (0x14000u + 0x80u * (k))
#define DPA_GSI_EV_CNTXT_0(k)   (0x1c000u + 0x80u * (k))
#define DPA_GSI_EV_CNTXT_1(k)   (0x1c004u + 0x80u * (k))
#define DPA_GSI_EV_CNTXT_2(k)   (0x1c008u + 0x80u * (k))
#define DPA_GSI_EV_CNTXT_3(k)   (0x1c00cu + 0x80u * (k))
#define DPA_GSI_CH_MAX          36u        /* k = 0..35 */
#define DPA_GSI_EV_MAX          31u        /* k = 0..30 */
#define DPA_GSI_WAN_TX_CH       11u
#define DPA_GSI_WAN_RX_CH       1u
#define DPA_GSI_MHI_EV_FIRST    9u
#define DPA_GSI_MHI_EV_LAST     0xbu

/* apps SMMU offsets (ARM SMMUv2 global space 0). */
#define DPA_SMMU_IDR0           0x020u
#define DPA_SMMU_IDR1           0x024u
#define DPA_SMMU_SMR(n)         (0x800u + 4u * (n))
#define DPA_SMMU_S2CR(n)        (0xc00u + 4u * (n))
#define DPA_SMMU_CBAR(n)        (0x1000u + 4u * (n))
#define DPA_SMMU_CBA2R(n)       (0x1800u + 4u * (n))
#define DPA_SMMU_CBAR_S1_BYPASS 0x10000u
#define DPA_AP_SID              0x4a0u

/* CNTXT_0 chstate bits 23:20 (0=NOT_ALLOCATED, 1=ALLOCATED, 2=STARTED); owner EE bits 11:8. */
static uint32_t
dpa_chstate(uint32_t cntxt0)
{
	return (cntxt0 >> 20) & 0xfu;
}

static uint32_t
dpa_ch_ee(uint32_t cntxt0)
{
	return (cntxt0 >> 8) & 0xfu;
}

/* SMR: bit31 VALID, bits15:0 SID, bits30:16 mask. A slot matches when the unmasked SID bits equal. */
static bool
dpa_smr_match(uint32_t smr, uint32_t sid)
{
	uint32_t mask = (smr >> 16) & 0x7fffu;
	return (smr >> 31) != 0 && (((smr ^ sid) & 0xffffu & ~mask) == 0);
}

static void
dpa_probe_gsi(uint64_t base)
{
	uint32_t cfg = dpa_rd32(base, DPA_GSI_CFG);
	if (cfg == UINT32_MAX) {
		printf("dpa-probe: gsi STOP node=gsi off=0x0 val=0xffffffff (unpowered/inaccessible)\n");
		return;
	}
	printf("dpa-probe: gsi cfg=0x%08x enable=%u double_mcs=%u\n", cfg, cfg & 1u, (cfg >> 2) & 1u);
	printf("dpa-probe: gsi sw_version=0x%08x mcs_cfg=0x%08x (hw GSI_VER ofst not in 5.5 table)\n",
	    dpa_rd32(base, DPA_GSI_SW_VERSION), dpa_rd32(base, DPA_GSI_MCS_CFG));
	printf("dpa-probe: gsi ee0 type_irq=0x%08x intset=0x%08x ieob_irq=0x%08x ieob_msk=0x%08x group0=0x%08x\n",
	    dpa_rd32(base, DPA_GSI_TYPE_IRQ), dpa_rd32(base, DPA_GSI_INTSET),
	    dpa_rd32(base, DPA_GSI_IEOB_IRQ), dpa_rd32(base, DPA_GSI_IEOB_MSK),
	    dpa_rd32(base, DPA_GSI_IEOB_IRQ_k));
	for (uint32_t k = 0; k < DPA_GSI_CH_MAX; k++) {
		uint32_t c0 = dpa_rd32(base, DPA_GSI_CH_CNTXT_0(k));
		if (c0 == UINT32_MAX) {
			printf("dpa-probe: gsi STOP node=ch%u off=0x%x val=0xffffffff\n", k, DPA_GSI_CH_CNTXT_0(k));
			return;
		}
		uint32_t st = dpa_chstate(c0), ee = dpa_ch_ee(c0);
		bool wan = (k == DPA_GSI_WAN_TX_CH || k == DPA_GSI_WAN_RX_CH);
		if (st != 0 || wan) {
			printf("dpa-probe: gsi ch%u cntxt0=0x%08x state=%u ee=%u%s\n", k, c0, st, ee,
			    wan ? " (WAN candidate TX11/RX1)" : "");
		}
	}
	for (uint32_t k = 0; k < DPA_GSI_EV_MAX; k++) {
		uint32_t c0 = dpa_rd32(base, DPA_GSI_EV_CNTXT_0(k));
		if (c0 == UINT32_MAX) {
			printf("dpa-probe: gsi STOP node=ev%u off=0x%x val=0xffffffff\n", k, DPA_GSI_EV_CNTXT_0(k));
			return;
		}
		uint32_t st = dpa_chstate(c0), ee = dpa_ch_ee(c0);
		bool mhi = (k >= DPA_GSI_MHI_EV_FIRST && k <= DPA_GSI_MHI_EV_LAST);
		if (st != 0 || k == 0 || mhi) {
			printf("dpa-probe: gsi ev%u cntxt0=0x%08x state=%u ee=%u%s\n", k, c0, st, ee,
			    mhi ? " (MHI reserved 9-0xb)" : (k == 0 ? " (WAN shared ring0)" : ""));
			if (mhi) {
				printf("dpa-probe: gsi ev%u cntxt1=0x%08x cntxt2=0x%08x cntxt3=0x%08x\n", k,
				    dpa_rd32(base, DPA_GSI_EV_CNTXT_1(k)), dpa_rd32(base, DPA_GSI_EV_CNTXT_2(k)),
				    dpa_rd32(base, DPA_GSI_EV_CNTXT_3(k)));
			}
		}
	}
}

static void
dpa_probe_smmu(uint64_t base)
{
	uint32_t idr0 = dpa_rd32(base, DPA_SMMU_IDR0);
	if (idr0 == UINT32_MAX) {
		printf("dpa-probe: smmu STOP node=smmu off=0x20 val=0xffffffff (unpowered/inaccessible)\n");
		return;
	}
	uint32_t idr1 = dpa_rd32(base, DPA_SMMU_IDR1);
	uint32_t count = idr0 & 0xffu;
	if (count > 128u) {
		count = 128u;
	}
	uint32_t banks = idr1 & 0xffu;
	printf("dpa-probe: smmu idr0=0x%08x idr1=0x%08x smr_count=%u banks=%u\n", idr0, idr1, count, banks);
	uint32_t used = 0, matches = 0;
	for (uint32_t n = 0; n < count; n++) {
		uint32_t smr = dpa_rd32(base, DPA_SMMU_SMR(n));
		if (smr == UINT32_MAX) {
			printf("dpa-probe: smmu STOP node=smr%u off=0x%x val=0xffffffff\n", n, DPA_SMMU_SMR(n));
			return;
		}
		if ((smr >> 31) == 0) {
			continue;
		}
		used++;
		if (dpa_smr_match(smr, DPA_AP_SID)) {
			uint32_t s2cr = dpa_rd32(base, DPA_SMMU_S2CR(n));
			uint32_t bank = s2cr & 0xffu;
			uint32_t cbar = dpa_rd32(base, DPA_SMMU_CBAR(bank));
			uint32_t cba2r = dpa_rd32(base, DPA_SMMU_CBA2R(bank));
			printf("dpa-probe: smmu SID_0x4a0 MATCH slot=%u smr=0x%08x s2cr=0x%08x bank=%u "
			    "cbar=0x%08x cba2r=0x%08x%s\n", n, smr, s2cr, bank, cbar, cba2r,
			    cbar == DPA_SMMU_CBAR_S1_BYPASS ? " (S1-bypass-S2)" : "");
			matches++;
		}
	}
	printf("dpa-probe: smmu AP-visible smr_count=%u valid=%u sid_0x4a0_matches=%u%s\n", count, used, matches,
	    matches == 0 ? " (no match: smmu_sid_owned stays false; confirm IPA AP domain visibility)" : "");
}

static void
dpa_probe_ipa(uint64_t base)
{
	uint32_t w0 = dpa_rd32(base, 0x0);
	if (w0 == UINT32_MAX) {
		printf("dpa-probe: ipa STOP node=ipa off=0x0 val=0xffffffff (unpowered/inaccessible)\n");
		return;
	}
	printf("dpa-probe: ipa wrapper@0x3e00000 word0=0x%08x (distinct from GSI@0x3e04000)\n", w0);
	printf("dpa-probe: ipa GAP ipa_reg_base_ofst unresolved (ipam.ko ctrl table hw 0x18 row22 ELF); "
	    "core endpoint register offset not presumed\n");
}

/* The diagnostic gate: only an explicit dpa_probe=1 boot argument enables collection. */
static bool
dpa_probe_enabled(void)
{
	uint32_t arg = 0;
	return PE_parse_boot_argn("dpa_probe", &arg, sizeof(arg)) && arg == 1;
}

static int
dpa_probe_collect(void)
{
	printf("dpa-probe: begin (read-only; no power, no channel/ring alloc, no IPA power commit)\n");
	uint64_t gsi = (uint64_t)ml_io_map(DPA_GSI_PHYS, DPA_GSI_SIZE);
	if (gsi != 0) {
		dpa_probe_gsi(gsi);
	} else {
		printf("dpa-probe: gsi map failed phys=0x%llx\n", (unsigned long long)DPA_GSI_PHYS);
	}
	uint64_t smmu = (uint64_t)ml_io_map(DPA_SMMU_PHYS, DPA_SMMU_SIZE);
	if (smmu != 0) {
		dpa_probe_smmu(smmu);
	} else {
		printf("dpa-probe: smmu map failed phys=0x%llx\n", (unsigned long long)DPA_SMMU_PHYS);
	}
	uint64_t ipa = (uint64_t)ml_io_map(DPA_IPA_PHYS, DPA_IPA_SIZE);
	if (ipa != 0) {
		dpa_probe_ipa(ipa);
	} else {
		printf("dpa-probe: ipa map failed phys=0x%llx\n", (unsigned long long)DPA_IPA_PHYS);
	}
	printf("dpa-probe: end\n");
	return 0;
}

#ifndef DPA_PROBE_HOST_TEST
static int
dpa_probe_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	if (!dpa_probe_enabled()) {
		return EACCES;                 /* default off: no hardware access */
	}
	int rc = dpa_probe_collect();
	return SYSCTL_OUT(req, &rc, sizeof(rc));
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, dpa_probe, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, dpa_probe_sysctl, "I", "read-only IPA/GSI/apps-SMMU dataplane observation (enable: dpa_probe=1)");
#endif
