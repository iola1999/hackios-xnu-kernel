/* Reading an unpowered IPA or GSI register can reset the SoC before the load returns.
 * Report the SMRs observed during PCIe startup. The sysctl uses only this cached scan.
 */
#ifndef DPA_PROBE_HOST_TEST
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
SYSCTL_DECL(_kern_annibale);
#endif
#include "annibale_apps_smmu_private.h"

struct dpa_smmu_sample {
	int status;
	uint32_t scanned;
	uint32_t matches;
	uint32_t first_slot;
	uint32_t first_smr;
};

static struct dpa_smmu_sample dpa_sample = { .status = EAGAIN };

static bool
dpa_probe_enabled(void)
{
	uint32_t arg = 0;
	return PE_parse_boot_argn("dpa_probe", &arg, sizeof(arg)) && arg == 1;
}

void
annibale_dpa_record_smrs(const uint32_t *smrs, uint32_t count)
{
	if (!dpa_probe_enabled()) {
		return;
	}
	struct dpa_smmu_sample sample = { .scanned = count };
	for (uint32_t i = 0; i < count; i++) {
		uint32_t smr = smrs[i];
		uint32_t mask = (smr >> 16) & 0x7fffu;
		if (smr == UINT32_MAX) {
			sample.status = EIO;
			break;
		}
		if ((smr >> 31) && ((smr ^ 0x4a0u) & 0xffffu & ~mask) == 0) {
			if (sample.matches++ == 0) {
				sample.first_slot = i;
				sample.first_smr = smr;
			}
		}
	}
	annibale_apps_smmu_lock();
	dpa_sample = sample;
	annibale_apps_smmu_unlock();
}

static int
dpa_probe_report(void)
{
	if (!dpa_probe_enabled()) {
		return EACCES;
	}
	annibale_apps_smmu_lock();
	struct dpa_smmu_sample sample = dpa_sample;
	annibale_apps_smmu_unlock();
	if (sample.status != 0) {
		return sample.status;
	}
	printf("dpa-probe: PCIe startup SMRs=%u SID_0x4a0 matches=%u (GSI/IPA unsampled)\n",
	    sample.scanned, sample.matches);
	if (sample.matches != 0) {
		printf("dpa-probe: first match slot=%u smr=0x%08x\n", sample.first_slot, sample.first_smr);
	}
	return 0;
}

#ifndef DPA_PROBE_HOST_TEST
static int
dpa_probe_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int rc = dpa_probe_report();
	if (rc != 0) {
		return rc;
	}
	return SYSCTL_OUT(req, &rc, sizeof(rc));
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, dpa_probe, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, dpa_probe_sysctl, "I", "report cached PCIe startup SMRs for the IPA AP SID (enable: dpa_probe=1)");
#endif
