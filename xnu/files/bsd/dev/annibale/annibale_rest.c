/*
 * What the drivers' own loops do while the panel is off.
 *
 * Idle processors sleep deepest together: the medium cluster's CL5 wants 9.1 ms without a timer on any of
 * its cores, the whole complex 10.2 ms (psci_smp.c). A dozen loops that each look at something ten or fifty
 * times a second leave no such stretch. While nobody looks at the phone they look more rarely, and at the
 * same moments, so that one wakeup serves all of them. What must not wait has an interrupt.
 *
 * With nothing at work besides the processors the chip can sleep as a whole when they do: the memory refreshes
 * itself, the main rails rest at retention and the crystal stops. A device that then still wanted to read the memory
 * would wait for the next wakeup, so the drivers say when theirs is at work: annibale_busy().
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include <sys/annibale_rest.h>
#include <sys/annibale_rpmh.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#define BEAT_MS         250u

extern void annibale_haptic_panel(void);        /* annibale_haptic.c */
extern void annibale_nfc_panel(bool on);        /* annibale_nfc.c */
extern void annibale_fp_panel(bool on);         /* annibale_fp.c */
extern bool annibale_ufs_at_rest(void);         /* annibale_ufshc_power.inc */
extern int  annibale_battery_external(void);    /* annibale_battery_state.c */
extern bool loader_live_usb_rests(void);        /* osfmk/arm64/loader_return.c */
extern void psci_smp_let_system_sleep(bool (*may)(bool *soon), void (*woken)(void));  /* osfmk/arm64/psci_smp.c */
extern bool mhi_pcie_link_may_sleep(void);      /* bsd/dev/mhi/mhi_pcie_sleep.inc */
extern void mhi_pcie_link_woken(void);
extern size_t psci_smp_wakers(char *text, size_t size);

static bool panel_off;

void
annibale_panel_power(bool on)
{
	os_atomic_store(&panel_off, !on, release);
	if (on) {
		thread_wakeup((event_t)&panel_off);
	}
	annibale_haptic_panel();
	annibale_nfc_panel(on);
	annibale_fp_panel(on);
}

bool
annibale_panel_is_off(void)
{
	return os_atomic_load(&panel_off, acquire);
}

uint64_t
annibale_rest_deadline(uint32_t ms, uint32_t off_ms)
{
	uint64_t now = mach_absolute_time(), beat, rest;

	if (!annibale_panel_is_off()) {
		nanoseconds_to_absolutetime(ms * (uint64_t)NSEC_PER_MSEC, &rest);
		return now + rest;
	}
	nanoseconds_to_absolutetime(BEAT_MS * (uint64_t)NSEC_PER_MSEC, &beat);
	nanoseconds_to_absolutetime(off_ms * (uint64_t)NSEC_PER_MSEC, &rest);
	return (now + rest + beat - 1) / beat * beat;
}

void
annibale_rest(uint32_t ms, uint32_t off_ms)
{
	bool off = annibale_panel_is_off();

	assert_wait_deadline((event_t)&panel_off, THREAD_UNINT, annibale_rest_deadline(ms, off_ms));
	if (off && !annibale_panel_is_off()) {
		clear_wait(current_thread(), THREAD_AWAKENED);  /* it came on before the wait began */
		return;
	}
	thread_block(THREAD_CONTINUE_NULL);
}

static uint32_t busy_now = 1u << ANNIBALE_BUSY_DISPLAY | 1u << ANNIBALE_BUSY_GPU | 1u << ANNIBALE_BUSY_SOCCP;
static uint32_t busy_kept[ANNIBALE_BUSY_KINDS]; /* how often each kept the chip awake */
static uint32_t busy_none;

void
annibale_busy(enum annibale_busy who, bool busy)
{
	if (busy) {
		os_atomic_or(&busy_now, 1u << who, seq_cst);
	} else {
		os_atomic_andnot(&busy_now, 1u << who, seq_cst);
	}
}

void
annibale_display_busy(bool busy)
{
	annibale_busy(ANNIBALE_BUSY_DISPLAY, busy);
}

/* Whether a host may be at the other end of the cable, with something to ask of the phone. */
bool
annibale_usb_in_use(void)
{
	return annibale_battery_external() && !loader_live_usb_rests();
}

/* psci_smp_let_system_sleep(): no other processor runs, and none does before this returns. */
static bool
chip_may_sleep(bool *soon)
{
	uint32_t busy = os_atomic_load(&busy_now, relaxed);

	if (!annibale_ufs_at_rest()) {
		busy |= 1u << ANNIBALE_BUSY_STORAGE;
	}
	if (annibale_usb_in_use()) {
		busy |= 1u << ANNIBALE_BUSY_CABLE;
	}
	if (busy == 0 && !mhi_pcie_link_may_sleep()) {
		busy = 1u << ANNIBALE_BUSY_PCIE;        /* it goes to L1.2 by itself */
		*soon = true;
	}
	if (busy == 0 && !annibale_rpmh_sleep_ready()) {
		mhi_pcie_link_woken();
		busy = 1u << ANNIBALE_BUSY_VOTES;
		*soon = true;
	}
	for (unsigned i = 0; i < ANNIBALE_BUSY_KINDS; i++) {
		busy_kept[i] += busy >> i & 1u;
	}
	busy_none += busy == 0;
	return busy == 0;
}

void
annibale_rest_start(void)
{
	if (annibale_rpmh_sleep_start()) {
		psci_smp_let_system_sleep(chip_may_sleep, mhi_pcie_link_woken);
	}
}

/* The text of kern.annibale.chip_sleep; its length. */
size_t
annibale_rest_line(char *text, size_t size)
{
	static const char *const names[ANNIBALE_BUSY_KINDS] = {
		"display", "gpu", "camera", "video", "pcie", "speaker", "microphone", "ipa", "bluetooth", "soccp",
		"modem", "infrared", "nfc", "storage", "cable", "votes",
	};
	size_t n;

	n = (size_t)scnprintf(text, size, "slept %u; kept awake", busy_none);
	for (unsigned i = 0; i < ANNIBALE_BUSY_KINDS; i++) {
		if (busy_kept[i] != 0 || (busy_now >> i & 1u) != 0) {
			n += (size_t)scnprintf(text + n, size - n, " %s%s %u", names[i],
			    (busy_now >> i & 1u) != 0 ? "*" : "", busy_kept[i]);
		}
	}
	n += (size_t)scnprintf(text + n, size - n, "; woken by");
	return n + psci_smp_wakers(text + n, size - n);
}

static int
chip_sleep_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char text[512];

	return SYSCTL_OUT(req, text, annibale_rest_line(text, sizeof(text)) + 1);
}

SYSCTL_DECL(_kern_annibale);
SYSCTL_PROC(_kern_annibale, OID_AUTO, chip_sleep, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, chip_sleep_sysctl, "A",
    "How often the last processor to sleep took the chip along, who was in the way (* is now), and interrupts that ended it");
