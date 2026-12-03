#ifndef _SYS_ANNIBALE_MODEM_ROUTE_TEST_H_
#define _SYS_ANNIBALE_MODEM_ROUTE_TEST_H_

#include <stdint.h>
#include <sys/ioccom.h>

/* Start a standalone manual WDS session for one IPv4 destination in network byte order. */
#define ANNIBALE_MODEM_IOC_ROUTE_TEST_START _IOW('M', 8, uint32_t)

#endif
