#ifndef _ANNIBALE_IPA_BRINGUP_INC_
#define _ANNIBALE_IPA_BRINGUP_INC_

/*
 * IPA/GSI data-path bring-up sequencer.
 *
 * Order follows the vendor probe and the P13 pre-power checklist: interconnect vote, AP SMMU stream
 * mapping, IPA firmware (PAS 15) into ipa_gsi_region, GSI enable + WAN ring/channel allocation, then
 * the DPM Open Port handshake with MPSS and WAN endpoint setup. A failure stops the
 * sequence at a known point and the reason is recorded. Stages that depend on a contract not yet
 * confirmed on device (AP SID 0x4a0 SMMU domain ownership, IP0 CMD_DB address / boot-leftover DRV2
 * request, AP EE GSI reserved ranges, and the IPA endpoint/filter/routing + modem IPA-QMI handshake
 * that actually steer packets) are gated by preflight checks rather than assumed.
 */

enum ipa_bringup_stage {
	IPA_BRINGUP_IDLE = 0,
	IPA_BRINGUP_PREFLIGHT,
	IPA_BRINGUP_ICC,
	IPA_BRINGUP_SMMU,
	IPA_BRINGUP_PAS,
	IPA_BRINGUP_GSI,
	IPA_BRINGUP_DPM,
	IPA_BRINGUP_READY,
	IPA_BRINGUP_FAILED,
};

/* Reason a preflight or stage stopped; recorded for the handoff, not guessed around. */
enum ipa_bringup_stop {
	IPA_STOP_NONE = 0,
	IPA_STOP_IP0_UNRESOLVED,        /* IP0 CMD_DB entry absent or not a BCM */
	IPA_STOP_IP0_QUANTIZE,          /* IP0 quantization unit zero / 120 MHz not representable */
	IPA_STOP_SMMU_SID,              /* AP SID 0x4a0 has no owned SMR/context mapping */
	IPA_STOP_GSI_EE,                /* AP EE GSI state/capacity not confirmed */
	IPA_STOP_ICC,                   /* interconnect vote not completed */
	IPA_STOP_PAS,                   /* ipa_fws PAS 15 staging/auth failed */
	IPA_STOP_GSI_ALLOC,             /* event ring / channel allocation failed */
	IPA_STOP_DPM,                   /* DPM Open Port refused or timed out */
	IPA_STOP_ENDPOINTS,             /* WAN endpoint configuration unavailable or failed */
};

struct ipa_bringup {
	enum ipa_bringup_stage stage;
	enum ipa_bringup_stop stop;
	bool icc_acquired;
	bool pas_loaded;
	bool gsi_ready;
	bool dpm_opened;
};

/* Preflight inputs gathered at runtime; a false here stops before any power is committed. */
struct ipa_bringup_preflight {
	bool ip0_present;
	bool ip0_bcm;
	bool ip0_quantize_ok;
	bool smmu_sid_owned;
	bool gsi_ee_confirmed;
	bool endpoints_valid;
};

static int
ipa_bringup_preflight(struct ipa_bringup *b, const struct ipa_bringup_preflight *p)
{
	if (!p->ip0_present || !p->ip0_bcm) {
		b->stop = IPA_STOP_IP0_UNRESOLVED;
		return EIO;
	}
	if (!p->ip0_quantize_ok) {
		b->stop = IPA_STOP_IP0_QUANTIZE;
		return EIO;
	}
	if (!p->smmu_sid_owned) {
		b->stop = IPA_STOP_SMMU_SID;
		return EIO;
	}
	if (!p->gsi_ee_confirmed) {
		b->stop = IPA_STOP_GSI_EE;
		return EIO;
	}
	if (!p->endpoints_valid) {
		b->stop = IPA_STOP_ENDPOINTS;
		return ENOTSUP;
	}
	return 0;
}

/*
 * Advance one stage. The hardware actions are injected so the sequencing and gating are testable on
 * the host; on device they are the RPMh ICC vote, the apps_smmu S1 bypass, annibale_load_mdt_image()
 * for ipa_fws, the GSI register transport, and the DPM client. A stage that fails leaves the sequence
 * at IPA_BRINGUP_FAILED with the stop reason; earlier acquired resources are retained for teardown.
 */
struct ipa_bringup_ops {
	int (*icc_acquire)(void);
	int (*smmu_map)(void);
	int (*pas_load)(void);
	int (*gsi_setup)(void);
	int (*dpm_open)(void);
	int (*endpoint_setup)(void);
};

static int
ipa_bringup_step(struct ipa_bringup *b, const struct ipa_bringup_ops *ops,
    const struct ipa_bringup_preflight *p)
{
	int rc;

	switch (b->stage) {
	case IPA_BRINGUP_IDLE:
		b->stage = IPA_BRINGUP_PREFLIGHT;
		rc = ipa_bringup_preflight(b, p);
		if (rc != 0) {
			b->stage = IPA_BRINGUP_FAILED;
			return rc;
		}
		b->stage = IPA_BRINGUP_ICC;
		return 0;
	case IPA_BRINGUP_ICC:
		rc = ops->icc_acquire();
		if (rc != 0) {
			b->stop = IPA_STOP_ICC;
			b->stage = IPA_BRINGUP_FAILED;
			return rc;
		}
		b->icc_acquired = true;
		b->stage = IPA_BRINGUP_SMMU;
		return 0;
	case IPA_BRINGUP_SMMU:
		rc = ops->smmu_map();
		if (rc != 0) {
			b->stop = IPA_STOP_SMMU_SID;
			b->stage = IPA_BRINGUP_FAILED;
			return rc;
		}
		b->stage = IPA_BRINGUP_PAS;
		return 0;
	case IPA_BRINGUP_PAS:
		rc = ops->pas_load();
		if (rc != 0) {
			b->stop = IPA_STOP_PAS;
			b->stage = IPA_BRINGUP_FAILED;
			return rc;
		}
		b->pas_loaded = true;
		b->stage = IPA_BRINGUP_GSI;
		return 0;
	case IPA_BRINGUP_GSI:
		rc = ops->gsi_setup();
		if (rc != 0) {
			b->stop = IPA_STOP_GSI_ALLOC;
			b->stage = IPA_BRINGUP_FAILED;
			return rc;
		}
		b->gsi_ready = true;
		b->stage = IPA_BRINGUP_DPM;
		return 0;
	case IPA_BRINGUP_DPM:
		rc = ops->dpm_open();
		if (rc != 0) {
			b->stop = IPA_STOP_DPM;
			b->stage = IPA_BRINGUP_FAILED;
			return rc;
		}
		b->dpm_opened = true;
		rc = ops->endpoint_setup();
		if (rc != 0) {
			b->stop = IPA_STOP_ENDPOINTS;
			b->stage = IPA_BRINGUP_FAILED;
			return rc;
		}
		b->stage = IPA_BRINGUP_READY;
		return 0;
	default:
		return 0;
	}
}

#endif /* _ANNIBALE_IPA_BRINGUP_INC_ */
