/*
 * /dev/annibale-nfc: NXP SN220U NFC controller on REDMI K90 (annibale, SM8750).
 *
 * Shared kernel/userland ABI (copied byte-identically to hackios-xnu-userland
 * userland/src/apps/annibale_nfc.h). Fixed-width types only; no user pointers
 * in ioctl payloads.
 *
 * Hardware map (docs/analysis/2026-12-25-nfc-access-card-feasibility.md):
 *   - 7-bit I2C slave 0x28 on QUP1 SE0 pins: GPIO32 (SDA), GPIO33 (SCL)
 *   - GPIO34 (VEN), GPIO35 (CLKREQ, read-only), GPIO75 (IRQ, active-high)
 *   - QTEE ownership probe: UID 0x108, op 1, device 0x506
 */
#ifndef _SYS_ANNIBALE_NFC_H_
#define _SYS_ANNIBALE_NFC_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define ANNIBALE_NFC_DEVICE              "/dev/annibale-nfc"
#define ANNIBALE_NFC_ABI_VERSION         1u

#define ANNIBALE_NFC_NCI_HDR_LEN         3u
#define ANNIBALE_NFC_NCI_MAX_PAYLOAD     255u
#define ANNIBALE_NFC_NCI_MAX_PACKET      258u

#define ANNIBALE_NFC_TIMEOUT_MIN_MS      1u
#define ANNIBALE_NFC_TIMEOUT_MAX_MS      5000u
#define ANNIBALE_NFC_TIMEOUT_DEFAULT_MS  2000u

#define ANNIBALE_NFC_GPIO_COUNT          5u
#define ANNIBALE_NFC_PIN_IDX_SDA         0u /* GPIO32 */
#define ANNIBALE_NFC_PIN_IDX_SCL         1u /* GPIO33 */
#define ANNIBALE_NFC_PIN_IDX_VEN         2u /* GPIO34 */
#define ANNIBALE_NFC_PIN_IDX_CLKREQ      3u /* GPIO35 */
#define ANNIBALE_NFC_PIN_IDX_IRQ         4u /* GPIO75 */

#define ANNIBALE_NFC_DEFAULT_POWER_STATE 0x3Bu
#define ANNIBALE_NFC_SCREEN_ON_UNLOCKED  0x00u
#define ANNIBALE_NFC_SCREEN_OFF_LOCKED   0x03u
#define ANNIBALE_NFC_SCREEN_UNKNOWN      0xffffffffu

enum annibale_nfc_owner {
	ANNIBALE_NFC_OWNER_UNKNOWN = 0,
	ANNIBALE_NFC_OWNER_AP = 1,
	ANNIBALE_NFC_OWNER_SECURE = 2,
};

enum annibale_nfc_state {
	ANNIBALE_NFC_STATE_OFF = 0,
	ANNIBALE_NFC_STATE_OWNED = 1,
	ANNIBALE_NFC_STATE_READY = 2,
	ANNIBALE_NFC_STATE_CE_ACTIVE = 3,
	ANNIBALE_NFC_STATE_DESYNCED = 4,
	ANNIBALE_NFC_STATE_FAULT = 5,
};

struct annibale_nfc_info {
	uint32_t version;
	uint32_t owner;
	uint32_t state;
	uint32_t generation;
	uint32_t timeout_ms;
	uint32_t rx_packets;
	uint32_t tx_packets;
	uint32_t timeouts;
	uint32_t short_io;
	uint32_t i2c_nack_retries;
	int32_t  last_errno;

	/* N0 QTEE ownership query 5-tuple (UID 0x108, op 1, device 0x506) */
	int32_t  qtee_transport_err;
	int32_t  qtee_open_res;
	int32_t  qtee_invoke_res;
	uint32_t qtee_raw_len;
	uint32_t qtee_sec_state;

	/* Cold hardware snapshot (TLMM 0x0f100000 & GCC SE0 CBCR 0x18004) */
	uint32_t gpio_cfg[ANNIBALE_NFC_GPIO_COUNT];
	uint32_t gpio_io[ANNIBALE_NFC_GPIO_COUNT];
	uint32_t egpio_blocked_mask;
	uint32_t se0_cbcr_start;
	uint32_t se0_cbcr_end;
	uint32_t se0_clk_seen_on;
	uint32_t ven_level;
	uint32_t irq_level;

	/* Silent-tap eSE card emulation telemetry */
	uint32_t ce_ese_id;
	uint32_t ce_screen_state;
	uint32_t ce_power_updates;
	uint32_t ce_errors;
	uint32_t ce_clock_lost_count;
	uint32_t ce_nfcee_count;
	uint32_t ce_routing_entries;
};

struct annibale_nfc_ce_cfg {
	uint32_t flags;       /* 0 = auto discover + enable eSE + 0x3B routing + Listen-only RF_DISCOVER */
	uint32_t ese_id;      /* 0 = auto-discover dynamically via 22 00 00, or explicit wire NFCEE ID */
	uint32_t power_state; /* 0 = default 0x3B */
	uint32_t reserved;
};

#define ANNIBALE_NFC_IOC_RESET       _IO('n', 1)
#define ANNIBALE_NFC_IOC_GET_INFO    _IOR('n', 2, struct annibale_nfc_info)
#define ANNIBALE_NFC_IOC_SET_TIMEOUT _IOW('n', 3, uint32_t)
#define ANNIBALE_NFC_IOC_CHECK_OWNER _IOR('n', 4, struct annibale_nfc_info)
#define ANNIBALE_NFC_IOC_CE_START    _IOWR('n', 5, struct annibale_nfc_ce_cfg)
#define ANNIBALE_NFC_IOC_CE_STOP     _IO('n', 6)

#ifdef KERNEL
#include <stdbool.h>
void annibale_nfc_init(void);
void annibale_nfc_panel(bool on);
void annibale_nfc_stop(void);
void annibale_nfc_quiesce(void);
#endif

#endif /* _SYS_ANNIBALE_NFC_H_ */
