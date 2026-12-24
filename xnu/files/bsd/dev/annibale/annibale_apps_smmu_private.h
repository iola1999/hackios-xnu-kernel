#ifndef _ANNIBALE_APPS_SMMU_PRIVATE_H_
#define _ANNIBALE_APPS_SMMU_PRIVATE_H_

#include <stdbool.h>
#include <stdint.h>

/* Normal threads take the route mutex inside their own driver locks.
 * Prepare allocations and clocks before taking it. Loader return has
 * already stopped the other CPUs and uses the existing lockless cleanup.
 */
void annibale_apps_smmu_lock(void);
void annibale_apps_smmu_unlock(void);

/* A device's stream sent past stage 1, in the bank the audio DSP's streams share (annibale_audio_smmu.inc). */
bool annibale_apps_smmu_bypass(uint16_t stream);

/* Read under the route mutex. This bank remains assigned on camera close. */
bool annibale_camera_smmu_bank_retained(uint32_t bank);

/* The PCIe startup scan supplies SMRs it already read from the apps SMMU. */
#define ANNIBALE_APPS_SMMU_MAX_SMRS 128u
void annibale_dpa_record_smrs(const uint32_t *smrs, uint32_t count);

#endif
