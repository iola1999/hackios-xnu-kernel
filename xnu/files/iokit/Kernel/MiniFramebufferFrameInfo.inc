/*
 * Frame information for the window server: when each swap reached the panel. iOS 26's QuartzCore
 * (23G90) asks which fields the display reports (selector 74), subscribes to notification type 3
 * (selector 72) and turns fields on (selector 73). Its frame_info_callback puts Presentation_time
 * into the display's shared timing page, and the window server's heartbeat and every process's
 * CADisplayLink take their phase and period from that page. With no fields offered the page stays
 * empty and the heartbeat runs on its own at the mode's 120.0 Hz while the panel refreshes at about
 * 120.56 Hz, so its phase against the panel moves through a whole refresh every two seconds.
 *
 * The time of a refresh comes from INTF's tear-check counter: the panel's TE pulse loads it with
 * TEAR_VSYNC_INIT, it then counts 19.2 MHz / (TEAR_VSYNC count) and the DPU starts a frame, taking
 * a pending CTL_FLUSH, when it passes TEAR_START_POS. Both divide the timebase, so one read gives
 * the pulse to one count (3 us) and does not depend on when the flush was seen to be taken.
 *
 * Times on this interface are continuous time; the framework converts to absolute time.
 * Included by MiniIOMobileFramebuffer.cpp after both of its classes.
 */
#define FLIP_INTF_TEAR_INIT     0x294
#define FLIP_INTF_TEAR_THRESH   0x29c
#define FLIP_INTF_TEAR_START    0x2a0
#define FLIP_TEAR_VSYNC_COUNT   0x7ffffu        /* TEAR_VSYNC: timebase ticks a count */
#define FRAME_INFO_LEAD_MAX_US  8000
#define FRAME_INFO_HELD_MAX     3               /* refreshes a swap is held back for at most */
#define FRAME_INFO_NEAR_US      2000            /* about what 832 MHz saves of a frame drawn at 525 */
#define FRAME_INFO_NEAR_MOST    3               /* ... and so many near misses of the last 32 frames are too many */

/* The names the framework hands on as dictionary keys; a field's index is its bit in selector 73's mask. */
static const char * const gFrameInfoNames[kFBFrameInfoTags] = {
	"Presentation_time", "Requested_presentation", "Last_Fence_or_Event_Time",
};

/*
 * fb_frameinfo=0 offers no fields; at run time kern.annibale.fb_frameinfo=0 only stops the
 * notifications. fb_frameinfo_lead_us: how long before the panel takes a frame the heartbeat falls.
 * A frame that needs longer than a refresh from heartbeat to flush then still makes its refresh.
 */
static uint32_t gFrameInfo = 1, gFrameInfoLeadUs = 5000, gFrameInfoHold = 1;
static uint64_t gFrameInfoSent, gFrameInfoUnsent;

/* The panel's clock: its last TE pulse and mean period, in timebase ticks; under fFrameInfoLock. */
static struct {
	uint64_t        edge, period;
	uint32_t        start;          /* ticks from the pulse to TEAR_START_POS */
} fbPanel;

/* The last TE pulse before *AT, the time of the reading. False while the counter tells nothing. */
static bool
panel_pulse(uint64_t * at, uint64_t * edge, uint32_t * start)
{
	uint32_t base = FLIP_INTF(flip.intf);
	uint32_t ticks = flip_rd(base + FLIP_INTF_TEAR_VSYNC) & FLIP_TEAR_VSYNC_COUNT;
	uint32_t init = flip_rd(base + FLIP_INTF_TEAR_INIT) & 0xffff;
	uint32_t line = flip_rd(base + FLIP_INTF_TEAR_START) & 0xffff;
	boolean_t enabled = ml_set_interrupts_enabled(FALSE);
	uint32_t count = flip_rd(base + FLIP_INTF_TEAR_COUNT) & 0xffff;

	*at = mach_absolute_time();
	ml_set_interrupts_enabled(enabled);
	if (ticks == 0 || count < init) {
		return false;
	}
	*edge = *at - (uint64_t) (count - init) * ticks;
	*start = line > init ? (line - init) * ticks : 0;
	return true;
}

/*
 * The next moment after now at which the panel takes a flush (0: unknown); keeps the clock. Pulses
 * at most eight refreshes apart correct the period, each by a sixteenth of the difference.
 */
static uint64_t
panel_next_start(void)
{
	uint64_t at, edge, nominal, next;
	uint32_t start;

	if (!panel_pulse(&at, &edge, &start)) {
		return 0;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &nominal);
	if (fbPanel.period == 0) {
		fbPanel.period = nominal;
	}
	if (fbPanel.edge != 0 && edge > fbPanel.edge) {
		uint64_t refreshes = (edge - fbPanel.edge + nominal / 2) / nominal;
		int64_t off = refreshes >= 1 && refreshes <= 8 ?
		    (int64_t) ((edge - fbPanel.edge) / refreshes) - (int64_t) fbPanel.period : INT64_MAX;

		if (off < (int64_t) (nominal / 16) && off > -(int64_t) (nominal / 16)) {
			fbPanel.period = (uint64_t) ((int64_t) fbPanel.period + off / 16);
		}
	}
	fbPanel.edge = edge;
	fbPanel.start = start;
	for (next = edge + start; next <= at; next += fbPanel.period) {
	}
	return next;
}

void
IOMobileFramebuffer::frameInfoStart(void)
{
	fFrameInfoLock = IOLockAlloc();
	PE_parse_boot_argn("fb_frameinfo", &gFrameInfo, sizeof(gFrameInfo));
	PE_parse_boot_argn("fb_frameinfo_lead_us", &gFrameInfoLeadUs, sizeof(gFrameInfoLeadUs));
	gFrameInfoLeadUs = MIN(gFrameInfoLeadUs, FRAME_INFO_LEAD_MAX_US);
	fFrameInfoOffered = gFrameInfo != 0 && flip.ready && fFrameInfoLock != NULL;
	if (fFrameInfoOffered) {
		uint32_t base = FLIP_INTF(flip.intf);

		IOLog("MiniIOMobileFramebuffer: frame info: lead %u us; tear check: vsync %08x init %u start %u threshold %08x\n",
		    gFrameInfoLeadUs, flip_rd(base + FLIP_INTF_TEAR_VSYNC), flip_rd(base + FLIP_INTF_TEAR_INIT),
		    flip_rd(base + FLIP_INTF_TEAR_START), flip_rd(base + FLIP_INTF_TEAR_THRESH));
	}
}

/* A client wants the notifications (or, WANTED false, is going away: none is sent to it after this returns). */
IOReturn
IOMobileFramebuffer::frameInfoClient(IOMobileFramebufferUserClient * client, bool wanted)
{
	IOReturn result = wanted ? kIOReturnNoResources : kIOReturnSuccess;

	if (!fFrameInfoOffered) {
		return kIOReturnSuccess;
	}
	IOLockLock(fFrameInfoLock);
	for (unsigned i = 0; i < FRAME_INFO_CLIENTS; i++) {
		if (fFrameInfoClients[i] == client) {
			fFrameInfoClients[i] = NULL;
		}
		if (wanted && result != kIOReturnSuccess && fFrameInfoClients[i] == NULL) {
			fFrameInfoClients[i] = client;
			result = kIOReturnSuccess;
		}
	}
	IOLockUnlock(fFrameInfoLock);
	return result;
}

/* SwapEnd: when the client meant SWAP to be seen (IOMobileFramebufferSwapSetTimestamp type 1; 0: it did not say). */
void
IOMobileFramebuffer::frameInfoRequested(uint32_t swap, uint64_t requested)
{
	if (!fFrameInfoOffered) {
		return;
	}
	struct FrameInfo * info = &fFrameInfo[swap % FRAME_INFO_SWAPS];

	IOLockLock(fFrameInfoLock);
	info->swap = swap;
	info->requested = requested;
	info->ready = info->taken = 0;
	IOLockUnlock(fFrameInfoLock);
}

/*
 * SWAP is ready for the panel. With surfaces to spare the window server draws two refreshes ahead and
 * says when it means the swap to be seen; one that is done early waits here for its turn. Shown at once
 * it would be a refresh ahead of its place, and the next one, no quicker than usual, would leave a
 * refresh without a new frame. The times asked for are on the clock frameInfoDone() reports, the
 * panel's less the lead; and because of the lead a frame is due one refresh before the time asked for.
 */
void
IOMobileFramebuffer::frameInfoHold(uint32_t swap)
{
	struct FrameInfo * info = &fFrameInfo[swap % FRAME_INFO_SWAPS];
	uint64_t next, wanted, lead, latch, until = 0;

	if (!fFrameInfoOffered || gFrameInfo == 0 || gFrameInfoHold == 0) {
		return;
	}
	nanoseconds_to_absolutetime((uint64_t) gFrameInfoLeadUs * NSEC_PER_USEC, &lead);
	IOLockLock(fFrameInfoLock);
	next = panel_next_start();
	if (next != 0 && info->swap == swap && info->requested != 0) {
		wanted = continuoustime_to_absolutetime(info->requested) + lead;
		for (unsigned i = 0; i < FRAME_INFO_HELD_MAX && next + fbPanel.period * 3 / 2 < wanted; i++) {
			until = next;
			next += fbPanel.period;
		}
	}
	IOLockUnlock(fFrameInfoLock);
	if (until != 0) {
		nanoseconds_to_absolutetime(FLIP_LATCH_US * NSEC_PER_USEC, &latch);
		clock_delay_until(until + latch);
	}
}

extern "C" void adreno8_speed_hurry(void);
extern "C" void adreno8_speed_frame(uint64_t since, uint64_t done, uint64_t due, uint64_t period);

/*
 * A frame whose GPU work ended at READY is taken by the refresh at TAKEN. In a run of frames, one that leaves
 * refreshes without a new picture and was ready less than FRAME_INFO_NEAR_US after the one it missed would have
 * made it on a faster GPU. One that was drawn late by its program would not, and neither a pause nor a frame
 * that was meant for this refresh (WANTED, as in frameInfoHold(); 0: not said) is a miss. fFrameInfoLock is held.
 */
static void
frame_near_miss(uint64_t ready, uint64_t taken, uint64_t wanted)
{
	static uint64_t last;
	static uint32_t history;
	uint64_t apart = taken - last, near, missed = taken - fbPanel.period;

	if (taken == 0 || fbPanel.period == 0 || taken == last) {
		return;
	}
	last = taken;
	if (apart > fbPanel.period * 9 / 2) {
		history = 0;
		return;
	}
	nanoseconds_to_absolutetime(FRAME_INFO_NEAR_US * NSEC_PER_USEC, &near);
	history = history << 1 | (apart > fbPanel.period * 3 / 2 && (wanted == 0 || taken + fbPanel.period / 2 > wanted) &&
	    ready != 0 && ready + near / 2 > missed && ready < missed + near);
	if (__builtin_popcount(history) >= FRAME_INFO_NEAR_MOST) {
		history = 0;
		adreno8_speed_hurry();
	}
}

/* SWAP's flush has just been written, its GPU work having ended at READY: the refresh that will take it. */
void
IOMobileFramebuffer::frameInfoFlushed(uint32_t swap, uint64_t ready, uint64_t since)
{
	struct FrameInfo * info = &fFrameInfo[swap % FRAME_INFO_SWAPS];
	uint64_t lead, frame_due = 0, frame_period = 0;

	if (!fFrameInfoOffered) {
		return;
	}
	IOLockLock(fFrameInfoLock);
	if (info->swap == swap) {
		info->ready = ready;
		flip.due = info->taken = panel_next_start();
		nanoseconds_to_absolutetime((uint64_t) gFrameInfoLeadUs * NSEC_PER_USEC, &lead);
		uint64_t wanted = info->requested != 0 ? continuoustime_to_absolutetime(info->requested) + lead : 0;
		frame_near_miss(ready, info->taken, wanted);
		frame_due = wanted != 0 ? wanted : info->taken;
		frame_period = fbPanel.period;
	}
	IOLockUnlock(fFrameInfoLock);
	if (since != 0 && ready > since && frame_due != 0 && frame_period != 0) {
		adreno8_speed_frame(since, ready, frame_due, frame_period);
	}
}

/*
 * SWAP has been taken by the panel, or never will be: it changed nothing or was given up. The window
 * server keeps a record of every swap until it hears of it, so one that is not shown is reported as
 * well, at the refresh that is on the panel now.
 */
void
IOMobileFramebuffer::frameInfoDone(uint32_t swap, uint64_t ready)
{
	struct FrameInfo * info = &fFrameInfo[swap % FRAME_INFO_SWAPS];
	uint64_t now, lead, shown, values[kFBFrameInfoTags];

	if (!fFrameInfoOffered) {
		return;
	}
	IOLockLock(fFrameInfoLock);
	if (info->swap != swap || gFrameInfo == 0) {
		IOLockUnlock(fFrameInfoLock);
		return;
	}
	if (info->taken == 0) {
		info->ready = ready;
		info->taken = panel_next_start();
	}
	nanoseconds_to_absolutetime((uint64_t) gFrameInfoLeadUs * NSEC_PER_USEC, &lead);
	now = mach_absolute_time();
	/* (without the panel's clock there is only the time at which the flush was seen to be taken) */
	for (shown = info->taken != 0 ? info->taken - lead : now; shown > now; shown -= fbPanel.period) {
	}
	values[kFBFrameInfoPresented] = absolutetime_to_continuoustime(shown);
	values[kFBFrameInfoRequested] = info->requested != 0 ? info->requested : values[kFBFrameInfoPresented];
	values[kFBFrameInfoFence] = info->ready != 0 ? absolutetime_to_continuoustime(info->ready) : values[kFBFrameInfoPresented];
	for (unsigned i = 0; i < FRAME_INFO_CLIENTS; i++) {
		if (fFrameInfoClients[i] != NULL) {
			fFrameInfoClients[i]->frameInfo(swap, values);
		}
	}
	if (gTouchLat) {
		annibale_tl("tl: fi %u taken %llu shown %llu requested %llu pulse %llu period %llu at %llu\n", swap,
		    micros(info->taken), micros(shown), micros(info->requested), micros(fbPanel.edge),
		    micros(fbPanel.period * 1000), micros(now));
	}
	info->swap = 0;
	IOLockUnlock(fFrameInfoLock);
}

/* The owner's fFrameInfoLock is held, which keeps this client from being closed meanwhile. */
void
IOMobileFramebufferUserClient::frameInfo(uint32_t swap, const uint64_t values[kFBFrameInfoTags])
{
	OSAsyncReference64 ref;
	io_user_reference_t args[2 + 2 * kFBFrameInfoTags];
	uint32_t mask = 0, count = 2;

	IOLockLock(fLock);
	if (!fClosed && fCallbacks[kFBNotifyFrameInfo] != 0 && fPorts[kFBNotifyFrameInfo] != NULL) {
		mask = fFrameInfoMask;
		setAsyncReference64(ref, fPorts[kFBNotifyFrameInfo], fCallbacks[kFBNotifyFrameInfo],
		    fRefcons[kFBNotifyFrameInfo], fTask);
	}
	IOLockUnlock(fLock);
	if (mask == 0) {
		return;
	}
	args[0] = mask | kFBFrameInfoSplit;
	args[1] = swap;
	for (unsigned tag = 0; tag < kFBFrameInfoTags; tag++) {
		if (mask & (1u << tag)) {
			args[count++] = (uint32_t) values[tag];
			args[count++] = values[tag] >> 32;
		}
	}
	bool sent = sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, count,
	    kIOUserNotifyOptionCanDrop) == kIOReturnSuccess;
	__atomic_fetch_add(sent ? &gFrameInfoSent : &gFrameInfoUnsent, 1, __ATOMIC_RELAXED);
}
