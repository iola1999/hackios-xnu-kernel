/* The drivers' own loops and a panel that is off: bsd/dev/annibale/annibale_rest.c. */
#ifndef _SYS_ANNIBALE_REST_H_
#define _SYS_ANNIBALE_REST_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The window server switches the panel on or off (IOMobileFramebuffer selector 12). */
void annibale_panel_power(bool on);
bool annibale_panel_is_off(void);

/*
 * When a loop that only looks shall look again: in ms milliseconds, or, with the panel off, on the first
 * common beat (every quarter of a second) that is off_ms or more away.
 */
uint64_t annibale_rest_deadline(uint32_t ms, uint32_t off_ms);

/* The same as a pause. The panel coming on ends it. */
void annibale_rest(uint32_t ms, uint32_t off_ms);

/*
 * What needs the memory, the rails or the crystal while the processors sleep. Without any the chip sleeps as a whole
 * whenever they all do. The storage, the cable and the last level cache's votes are asked instead.
 */
enum annibale_busy {
	ANNIBALE_BUSY_DISPLAY,          /* (until it says otherwise, like the next) */
	ANNIBALE_BUSY_GPU,
	ANNIBALE_BUSY_CAMERA,
	ANNIBALE_BUSY_VIDEO,
	ANNIBALE_BUSY_PCIE,
	ANNIBALE_BUSY_SPEAKER,
	ANNIBALE_BUSY_MICROPHONE,
	ANNIBALE_BUSY_IPA,
	ANNIBALE_BUSY_BLUETOOTH,
	ANNIBALE_BUSY_SOCCP,            /* (until it has been seen asleep) */
	ANNIBALE_BUSY_MODEM,            /* it starts on the processors' votes */
	ANNIBALE_BUSY_INFRARED,
	ANNIBALE_BUSY_NFC,
	ANNIBALE_BUSY_STORAGE,
	ANNIBALE_BUSY_CABLE,
	ANNIBALE_BUSY_VOTES,            /* a power request is on its way */
	ANNIBALE_BUSY_KINDS
};
void annibale_busy(enum annibale_busy who, bool busy);
bool annibale_usb_in_use(void);
void annibale_display_busy(bool busy);           /* (for iokit) */
void annibale_rest_start(void);
size_t annibale_rest_line(char *text, size_t size);     /* who keeps the chip awake, in words */

#ifdef __cplusplus
}
#endif

#endif /* _SYS_ANNIBALE_REST_H_ */
