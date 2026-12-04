#ifndef _SYS_ANNIBALE_MODEM_OBSERVATION_H_
#define _SYS_ANNIBALE_MODEM_OBSERVATION_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define ANNIBALE_MODEM_OBSERVATION_UNKNOWN UINT8_MAX

enum annibale_modem_gw_observation {
	ANNIBALE_MODEM_GW_UNKNOWN,
	ANNIBALE_MODEM_GW_UNASSIGNED,
	ANNIBALE_MODEM_GW_ASSIGNED,
};

enum annibale_modem_nas_observation_source {
	ANNIBALE_MODEM_NAS_UNKNOWN,
	ANNIBALE_MODEM_NAS_MATCHED_REPLY,
	ANNIBALE_MODEM_NAS_INDICATION,
};

/* Cached observations from one boot. Ticks use mach_absolute_time().
 * target_confirmed requires unique primary GW, mapped USIM, and verified idle.
 * ready_interval is zero without a confirmed primary GW READY interval.
 * A NAS sample with ready_interval zero has no READY association.
 * pin1_state uses wire values 1 (unverified) through 5 (permanently blocked).
 * app_state and pin1_state are zero when unknown. Retries and registration
 * use ANNIBALE_MODEM_OBSERVATION_UNKNOWN, so observed zero remains meaningful.
 */
struct annibale_modem_observation {
	uint64_t mpss_session, ready_interval, uim_ticks, nas_ticks;
	uint8_t ap_state, primary_gw, app_state, pin1_state;
	uint8_t pin1_retries, nas_registration, nas_source, target_confirmed;
};

#define ANNIBALE_MODEM_IOC_OBSERVATION _IOR('M', 9, struct annibale_modem_observation)

#endif /* _SYS_ANNIBALE_MODEM_OBSERVATION_H_ */
