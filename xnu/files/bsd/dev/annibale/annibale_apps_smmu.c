#include <kern/locks.h>
#include "annibale_apps_smmu_private.h"

static LCK_GRP_DECLARE(apps_smmu_group, "annibale-apps-smmu");
static LCK_MTX_DECLARE(apps_smmu_lock, &apps_smmu_group);

void
annibale_apps_smmu_lock(void)
{
	lck_mtx_lock(&apps_smmu_lock);
}

void
annibale_apps_smmu_unlock(void)
{
	lck_mtx_unlock(&apps_smmu_lock);
}
