#ifndef _SYS_ANNIBALE_MODEM_PIN_H_
#define _SYS_ANNIBALE_MODEM_PIN_H_

#include <stdint.h>
#include <sys/ioccom.h>

enum annibale_modem_pin_state {
	ANNIBALE_MODEM_PIN_UNAVAILABLE,
	ANNIBALE_MODEM_PIN_ELIGIBLE,
	ANNIBALE_MODEM_PIN_PENDING,
	ANNIBALE_MODEM_PIN_ACCEPTED,
	ANNIBALE_MODEM_PIN_REJECTED,
	ANNIBALE_MODEM_PIN_UNKNOWN,
};

struct annibale_modem_pin_status {
	uint64_t observation;
	uint8_t retries, state, reserved[6];
};

struct annibale_modem_verify_pin {
	uint64_t observation;
	uint8_t length, pin[8], reserved[7];
};

#define ANNIBALE_MODEM_IOC_PIN_STATUS _IOR('M', 6, struct annibale_modem_pin_status)
#define ANNIBALE_MODEM_IOC_VERIFY_PIN _IOW('M', 7, struct annibale_modem_verify_pin)

#endif /* _SYS_ANNIBALE_MODEM_PIN_H_ */
