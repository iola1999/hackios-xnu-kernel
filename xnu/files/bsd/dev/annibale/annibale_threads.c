/*
 * kern.annibale.thread_dump: what every thread of one process is waiting on, on demand.
 *
 * Write a pid; one line per thread of that process goes into the loader's log (the format and the
 * reading of it are in osfmk/kern/annibale_threads.c, which does the walk). This half is the sysctl
 * front: it finds the process by pid and hands its task over.
 *
 * The two halves are split because neither build can include the other's headers. `struct task`,
 * `task->threads` and task_lock sit behind MACH_KERNEL_PRIVATE in osfmk/kern/task.h, which a BSD
 * file does not see; the sysctl plumbing is in bsd/sys/sysctl.h, whose types collide with osfmk's
 * when both are included. Only task_t and plain values cross the boundary, and task_t stays
 * incomplete on both sides.
 *
 * This half also answers "which image is this user address in", for two readers: the exec base of
 * the dump above, and the bad-access pc printed from osfmk/arm64/sleh.c. A pc on its own says
 * nothing because the shared cache is slid per boot and the images dyld mapped per process sit
 * above it, so both readers get the map entry from the vm layer and the file name from the VFS
 * namecache. The name is a basename; the entry bounds printed next to it give the offset when no
 * name is available.
 *
 * kern.annibale.cmd is the other way in: the last command the host sent through the loader with
 * "oem sh TEXT" while this kernel runs, read by /annibale/bin/annsh, which runs it as root and so may
 * also write thread_dump for a process that cannot do it for itself.
 *
 * Nothing is enabled unless asked: no boot argument, no timer, no work while idle.
 */

#include <sys/annibale_rest.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <mach/mach_types.h>
#include <mach/vm_prot.h>
#include <kern/task.h>
#include <sys/bsdtask_info.h>
#include <kern/kalloc.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <vm/vm_kern.h>
#include <pexpert/pexpert.h>
#include <sys/annibale_audio.h>
#include <sys/annibale_input.h>

SYSCTL_DECL(_kern_annibale);

/* Regions probed while looking for the first executable one. A task maps a handful of files and
 * the main binary's __TEXT is executable, so this only has to outlast the read-only mappings that
 * come before it; the bound keeps a malformed entry from turning the walk into a spin. */
#define ANNIBALE_EXEC_IMAGE_PROBES 64

void annibale_thread_dump(task_t task, int pid, uint64_t exec_base, const char *exec_image);
void annibale_thread_dump_main(task_t task, int pid);
extern void annibale_tl(const char *format, ...) __printflike(1, 2);
int annibale_task_region_image(task_t task, uint64_t addr, char *name, uint32_t namelen,
    uint64_t *start, uint64_t *end);
uint64_t annibale_task_exec_image(task_t task, char *name, uint32_t namelen);
uint64_t loader_live_command(char *text, size_t size);         /* osfmk/arm64/loader_return.c */
uint64_t loader_live_inbox(const char **data, uint64_t *len);  /* the same */
int psci_smp_report(char *buf, size_t size);                  /* osfmk/arm64/psci_smp.c */
int psci_smp_idle_depth(void);
int psci_smp_set_idle(int depth);
int psci_smp_prof_report(char *buf, size_t size);             /* the same */
void gic_v3_prof_control(bool on, int only_pid);              /* osfmk/arm64/gic_v3_irq.c */
int gic_v3_lpi_report(char *text, size_t size);               /* the same */
int gic_v3_spi_report(char *text, size_t size);               /* the same */
extern uint64_t arm64_ctr_el0;                                /* osfmk/arm/cpuid.c */

/*
 * fill_procregioninfo* hands the vnode over as a bare address because it cannot hold a reference
 * across the copyout it was written for, so the vid is what makes taking one here safe: the vnode
 * may have been recycled between the map walk and this call. Both helpers leave `name` non-empty,
 * "-" when the region has no vnode or the namecache has no name for it, so the printed line keeps
 * the same number of fields either way.
 */
static bool
annibale_vnode_name(uintptr_t vnodeaddr, uint32_t vid, char *name, uint32_t namelen)
{
	vnode_t vp = (vnode_t)(uintptr_t)vnodeaddr;
	const char *cached;
	bool have = false;

	strlcpy(name, "-", namelen);
	if (vnodeaddr == 0) {
		return false;
	}
	if (vnode_getwithvid(vp, vid) != 0) {
		return false;
	}
	cached = vnode_getname(vp);
	if (cached != NULL) {
		strlcpy(name, cached, namelen);
		vnode_putname(cached);
		have = true;
	}
	vnode_put(vp);
	return have;
}

/*
 * The image backing `addr`, or 0 when no map entry covers it. fill_procregioninfo reports the next
 * region when the address falls in a hole, which answers "what is mapped above this" and not "what
 * is this address in", so the containment check is done here rather than trusted to the callee.
 */
int
annibale_task_region_image(task_t task, uint64_t addr, char *name, uint32_t namelen,
    uint64_t *start, uint64_t *end)
{
	struct proc_regioninfo_internal info = {};
	uintptr_t vnodeaddr = 0;
	uint32_t vid = 0;

	if (fill_procregioninfo(task, addr, &info, &vnodeaddr, &vid) == 0) {
		strlcpy(name, "-", namelen);
		return 0;
	}
	if (addr < info.pri_address || addr >= info.pri_address + info.pri_size) {
		strlcpy(name, "-", namelen);
		return 0;
	}

	if (start != NULL) {
		*start = info.pri_address;
	}
	if (end != NULL) {
		*end = info.pri_address + info.pri_size;
	}
	annibale_vnode_name(vnodeaddr, vid, name, namelen);
	return 1;
}

/*
 * Start of the first vnode-backed region of the task whose permissions include execute, which on
 * iOS is the main binary's __TEXT, and its file name. 0 when the task maps no such region.
 */
uint64_t
annibale_task_exec_image(task_t task, char *name, uint32_t namelen)
{
	uint64_t addr = 0;
	int probes;

	strlcpy(name, "-", namelen);
	for (probes = 0; probes < ANNIBALE_EXEC_IMAGE_PROBES; probes++) {
		struct proc_regioninfo_internal info = {};
		uintptr_t vnodeaddr = 0;
		uint32_t vid = 0;
		uint64_t next;

		if (fill_procregioninfo_onlymappedvnodes(task, addr, &info, &vnodeaddr, &vid) == 0) {
			return 0;
		}
		next = info.pri_address + info.pri_size;
		if (info.pri_protection & VM_PROT_EXECUTE) {
			annibale_vnode_name(vnodeaddr, vid, name, namelen);
			return info.pri_address;
		}
		if (next <= addr) {
			return 0;
		}
		addr = next;
	}
	return 0;
}

static int
annibale_thread_dump_pid(int pid)
{
	proc_t p = proc_find(pid);

	if (p == NULL) {
		return ESRCH;
	}

	task_t task = proc_task(p);
	uint64_t exec_base;
	char exec_image[64];

	/* Read before the dump, not inside it: fill_procregioninfo* takes task_lock itself, and the
	 * osfmk half holds it across the thread walk. */
	exec_base = annibale_task_exec_image(task, exec_image, sizeof(exec_image));
	annibale_thread_dump(task, pid, exec_base, exec_image);
	proc_rele(p);
	return 0;
}

static int
annibale_thread_dump_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	int pid = 0;
	int error;

	error = sysctl_io_number(req, 0, sizeof(pid), &pid, NULL);
	if (error != 0 || req->newptr == NULL) {
		return error;
	}
	if (pid <= 0) {
		return EINVAL;
	}
	return annibale_thread_dump_pid(pid);
}

/*
 * kern.annibale.touch_stacks=PID: from every touch-down on, the main thread's stack of PID each
 * TOUCH_STACKS_MS, TOUCH_STACKS times, after a "tl: ts" line with the time. For what an application
 * does between the finger landing and its first frame; 0, the default, stops it.
 */
#define TOUCH_STACKS_MS         3
#define TOUCH_STACKS            30

static int touch_stacks_pid;
static uint32_t touch_stacks_began;     /* touch-downs since the thread began */

static void
touch_stacks_thread(__unused void *argument, __unused wait_result_t result)
{
	uint32_t taken = os_atomic_load(&touch_stacks_began, relaxed);

	for (;;) {
		assert_wait((event_t)&touch_stacks_began, THREAD_UNINT);
		if (os_atomic_load(&touch_stacks_began, relaxed) != taken) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
		thread_block(THREAD_CONTINUE_NULL);
		taken = os_atomic_load(&touch_stacks_began, relaxed);
		for (unsigned i = 0; i < TOUCH_STACKS; i++) {
			int pid = os_atomic_load(&touch_stacks_pid, relaxed);
			proc_t p = pid > 0 ? proc_find(pid) : PROC_NULL;
			uint64_t ns;

			if (p == PROC_NULL) {
				break;
			}
			absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
			annibale_tl("tl: ts %d %u at %llu\n", pid, i, (unsigned long long)ns / 1000);
			annibale_thread_dump_main(proc_task(p), pid);
			proc_rele(p);
			delay_for_interval(TOUCH_STACKS_MS, NSEC_PER_MSEC);
		}
	}
}

/* annibale_input.c's touch_post(), at a touch-down. */
void
annibale_touch_stacks(void)
{
	if (os_atomic_load(&touch_stacks_pid, relaxed) > 0) {
		os_atomic_inc(&touch_stacks_began, relaxed);
		thread_wakeup((event_t)&touch_stacks_began);
	}
}

static int
touch_stacks_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	static bool started;
	int pid = touch_stacks_pid, changed = 0;
	int error = sysctl_io_number(req, pid, sizeof(pid), &pid, &changed);
	thread_t thread;

	if (error != 0 || !changed) {
		return error;
	}
	if (pid < 0) {
		return EINVAL;
	}
	if (pid > 0 && !started) {
		if (kernel_thread_start(touch_stacks_thread, NULL, &thread) != KERN_SUCCESS) {
			return EAGAIN;
		}
		thread_deallocate(thread);
		started = true;
	}
	os_atomic_store(&touch_stacks_pid, pid, relaxed);
	return 0;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, touch_stacks, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, touch_stacks_sysctl, "I", "The process whose main thread is sampled after every touch-down, 0 for none");

/*
 * With boot-arg touch_lat=1, on every tick of the processor governor (annibale_cpufreq.c, 50 ms), the
 * threads of backboardd, SpringBoard and the input service go into the log as thread_dump writes
 * them in three cases:
 *   - a gesture with no answer: a touch began (the first after GESTURE_GAP_MS without one), and
 *     QUIET_MS later the panel has had fewer than QUIET_FRAMES new frames. In kernel-12377-cmd40-bo16
 *     and cmd41-bo17 the swipes that moved the screen had 9 to 26 frames by then, the others 0 to 4
 *     (the clock icon's second hand draws at 10 Hz); in bo16 neither backboardd nor SpringBoard
 *     submitted anything after those until the next gesture, about four seconds later;
 *   - an animation that stops while the screen is being touched: the panel's frame count had been
 *     moving since the gesture began (two changes at most STALL_FLOWING_MS apart, the last after the
 *     gesture's first touch), has not moved for STALL_MS since, and the last finger sample is under
 *     STALL_TOUCH_MS old, so the finger is still on the glass.
 *   - a gap in a flowing stream of frames, armed per measurement through kern.annibale.tdump:
 *     the frame count had been advancing by at least FLOW_FRAMES a tick (a 50 ms tick, so 40 Hz
 *     or faster, which the settled screen's 10 Hz redraw never reaches), then has not moved for
 *     FLOW_GAP_MS. A second dump follows at FLOW_GAP2_MS when the gap lasts that long. This case
 *     is for the production silence of kernel-12377-flipwd9-b5r22: a page swipe's settle stopped
 *     producing for 216-225 ms at 615 ms after the finger lifted, which both cases above miss --
 *     the gap never reached STALL_MS, and the touch was far older than STALL_TOUCH_MS. The arming
 *     write carries the number of dumps it buys; it stays 0 until the host arms it, so the
 *     animations of a boot or an app opening spend nothing.
 * Each of the first two cases dumps once per gesture or stall, and at most STALL_DUMPS times a boot.
 * Only finger samples count as touches (annibale_touch_last). In kernel-12377-cmd43-bo20, with button
 * presses counted and a stall allowed up to a second after the last touch, the six home presses on the
 * first page, which draw nothing, used most of the first case's dumps, and all eight of the second
 * case's came 445 to 954 ms after the finger had lifted, once a page swipe had settled.
 */
#define GESTURE_GAP_MS          300
#define QUIET_MS                400
#define QUIET_FRAMES            8
#define STALL_MS                300
#define STALL_FLOWING_MS        100
#define STALL_TOUCH_MS          100
#define STALL_DUMPS             8
#define FLOW_FRAMES             2
#define FLOW_GAP_MS             60
#define FLOW_GAP2_MS            160

static int tdump_dumps;         /* the dumps kern.annibale.tdump has armed and not yet spent */

/* Microseconds since boot, on the timeline of the other "tl:" lines. */
static uint64_t
tdump_micros(uint64_t absolute)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(absolute, &ns);
	return ns / 1000;
}

/*
 * The "tl: tdump mark" lines bracket each dump with exact timestamps: the dump lines themselves
 * carry none, and on kernel-12377-flipwd9-b5r22 a dump's place in time had to be estimated from
 * the frame lines around it, which put it up to 180 ms off its actual window.
 */
static void
freeze_dump(void)
{
	static const char *const names[] = { "backboardd", "SpringBoard", "input26-service" };

	annibale_tl("tl: tdump mark at %llu begin\n", (unsigned long long)tdump_micros(mach_absolute_time()));
	for (int pid = 1; pid < 2000; pid++) {
		char name[32] = "";

		proc_name(pid, name, sizeof(name));
		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			if (strcmp(name, names[i]) == 0) {
				printf("freeze: %s pid %d\n", name, pid);
				annibale_thread_dump_pid(pid);
			}
		}
	}
	annibale_tl("tl: tdump mark at %llu end\n", (unsigned long long)tdump_micros(mach_absolute_time()));
}

void
annibale_freeze_check(uint64_t touched)
{
	static int enabled = -1;
	static uint32_t frames, dumps, began_frames, quiet_dumps, first_touch_frames;
	static uint32_t flow_frames, flow_delta, flow_stage;
	static uint64_t moved, moved_before, touch_seen, began, first_touch;
	static bool dumped, began_dumped, first_touch_logged;
	uint64_t now = mach_absolute_time(), touch_ns, still_ns, flowing_ns;

	if (touched != 0 && first_touch == 0) {
		first_touch = touched;
		first_touch_frames = annibale_frames_shown;
	}
	if (first_touch != 0 && !first_touch_logged && annibale_frames_shown > first_touch_frames && now >= first_touch) {
		uint64_t resp_ns = 0, t_ns = 0, lat_ns = 0;

		first_touch_logged = true;
		absolutetime_to_nanoseconds(now, &resp_ns);
		absolutetime_to_nanoseconds(first_touch, &t_ns);
		absolutetime_to_nanoseconds(now - first_touch, &lat_ns);
		annibale_tl("milestone: first_touch_response at %llu.%03llu s (touch at %llu.%03llu s, latency %llu ms, frame %u)\n",
		    (unsigned long long)(resp_ns / NSEC_PER_SEC),
		    (unsigned long long)((resp_ns / NSEC_PER_MSEC) % 1000),
		    (unsigned long long)(t_ns / NSEC_PER_SEC),
		    (unsigned long long)((t_ns / NSEC_PER_MSEC) % 1000),
		    (unsigned long long)(lat_ns / NSEC_PER_MSEC),
		    annibale_frames_shown);
	}
	if (enabled < 0) {
		uint32_t value = 0;

		enabled = PE_parse_boot_argn("touch_lat", &value, sizeof(value)) && value != 0;
	}
	if (!enabled || touched > now) {
		return;
	}
	if (touched != touch_seen) {
		absolutetime_to_nanoseconds(touched - touch_seen, &touch_ns);
		if (touch_seen == 0 || touch_ns > GESTURE_GAP_MS * NSEC_PER_MSEC) {
			began = touched;
			began_frames = annibale_frames_shown;
			began_dumped = false;
		}
		touch_seen = touched;
	}
	if (began != 0 && !began_dumped && quiet_dumps < STALL_DUMPS && annibale_frames_shown - began_frames < QUIET_FRAMES) {
		absolutetime_to_nanoseconds(now - began, &touch_ns);
		if (touch_ns >= QUIET_MS * NSEC_PER_MSEC && touch_ns < NSEC_PER_SEC) {
			began_dumped = true;
			quiet_dumps++;
			printf("freeze: %u frames %llu ms after a touch began (frame %u), %u touch samples unread; the "
			    "threads of backboardd, SpringBoard and input26-service follow\n", annibale_frames_shown - began_frames,
			    touch_ns / NSEC_PER_MSEC, began_frames, annibale_touch_unread());
			freeze_dump();
		}
	}
	if (annibale_frames_shown != frames || moved == 0) {
		flow_delta = annibale_frames_shown - flow_frames;
		flow_frames = annibale_frames_shown;
		flow_stage = 0;
		frames = annibale_frames_shown;
		moved_before = moved;
		moved = now;
		dumped = false;
		return;
	}
	/*
	 * The flow-gap case. flow_delta is the count the tick that saw the last change had gained:
	 * at 120 Hz that is about 6, at the settled screen's 10 Hz redraw never more than 1, so a
	 * gap behind a delta of FLOW_FRAMES or more is one the flowing stream stopped for. The tick
	 * is 50 ms, which puts the first dump 60-110 ms into the gap and the second 160-210 ms in;
	 * both land inside the 216-225 ms silences this is for.
	 */
	if (tdump_dumps > 0 && flow_delta >= FLOW_FRAMES && flow_stage < 2) {
		absolutetime_to_nanoseconds(now - moved, &still_ns);
		if (flow_stage == 0 && still_ns >= FLOW_GAP_MS * NSEC_PER_MSEC) {
			flow_stage = 1;
			tdump_dumps--;
			printf("freeze: no frame for %llu ms in a stream of %u frames a tick (frame %u); the "
			    "threads of backboardd, SpringBoard and input26-service follow\n",
			    still_ns / NSEC_PER_MSEC, flow_delta, frames);
			freeze_dump();
		} else if (flow_stage == 1 && still_ns >= FLOW_GAP2_MS * NSEC_PER_MSEC) {
			flow_stage = 2;
			tdump_dumps--;
			printf("freeze: still no frame at %llu ms into the gap (frame %u); a second set of "
			    "threads follows\n", still_ns / NSEC_PER_MSEC, frames);
			freeze_dump();
		}
	}
	if (dumped || dumps >= STALL_DUMPS || began == 0 || moved_before == 0 || moved < began) {
		return;         /* (a screen that stopped before this gesture began is the other case's) */
	}
	absolutetime_to_nanoseconds(now - touched, &touch_ns);
	absolutetime_to_nanoseconds(now - moved, &still_ns);
	absolutetime_to_nanoseconds(moved - moved_before, &flowing_ns);
	if (touch_ns > STALL_TOUCH_MS * NSEC_PER_MSEC || still_ns < STALL_MS * NSEC_PER_MSEC ||
	    flowing_ns > STALL_FLOWING_MS * NSEC_PER_MSEC) {
		return;
	}
	dumped = true;
	dumps++;
	printf("freeze: no frame for %llu ms after frames %llu ms apart, touched %llu ms ago (frame %u); "
	    "the threads of backboardd, SpringBoard and input26-service follow\n", still_ns / NSEC_PER_MSEC, flowing_ns / NSEC_PER_MSEC,
	    touch_ns / NSEC_PER_MSEC, frames);
	freeze_dump();
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, thread_dump, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, annibale_thread_dump_sysctl, "I",
    "write a pid: one line per thread of it (id, state, wait event, priority, user pc)");

SYSCTL_INT(_kern_annibale, OID_AUTO, tdump, CTLFLAG_RW | CTLFLAG_LOCKED,
    &tdump_dumps, 0,
    "arm the flow-gap thread dumps: the number of dumps to buy; each fired dump spends one, 0 disarms");

/* "SEQ TEXT": SEQ is 0 and TEXT empty until the host has sent a command. */
static int
annibale_cmd_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char text[128], line[160];

	if (!annibale_usb_in_use()) {           /* nobody can send one: annsh, which asks four times a second, waits here */
		annibale_rest(1000, 2000);
	}
	uint64_t seq = loader_live_command(text, sizeof(text));
	int n = snprintf(line, sizeof(line), "%llu %s", (unsigned long long)seq, text);

	return SYSCTL_OUT(req, line, (size_t)n + 1);
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, cmd, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, annibale_cmd_sysctl, "A",
    "the last command the host sent through the loader (oem sh), as SEQ TEXT");

/* kern.annibale.inbox: the last file the host pushed through the loader ("oem push"), preceded by
 * its sequence number (8 bytes, 0 before the first push); annsh "pull" writes it to a file. */
static int
annibale_inbox_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	const char *data;
	uint64_t len, seq = loader_live_inbox(&data, &len);
	int error = SYSCTL_OUT(req, &seq, sizeof(seq));

	return error != 0 ? error : SYSCTL_OUT(req, data, (size_t)len);
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, inbox, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, annibale_inbox_sysctl, "S",
    "the last file the host pushed through the loader (oem push): an 8-byte sequence number, then the file");

/*
 * kern.annibale.outbox: a file for the host, handed over the way a screen recording is. Each write is
 * a header { total bytes, offset } and then that piece of the file. The piece at offset 0 takes a
 * buffer of the total size in one physical piece, and the piece that completes the file publishes
 * it in loader_recording: after "oem stop" the loader stages it ("oem recording") and the host
 * reads it with "fastboot get_staged" (tools/k90auto/run-auto.py). This replaces a screen
 * recording of the same run. Reading answers { total bytes, bytes written so far }.
 *
 * The loaded file system has no other way off the phone faster than the log (annsh "cat", 48 bytes a
 * line). The buffer is allocated on the first write, which finds no 328 MB in one piece once iOS
 * runs (kernel-12377-cmd29-seed2); boot-arg outbox_mb=N takes N MB at boot instead, while memory
 * is still in large pieces (annibale_outbox_init, called with the other drivers' inits).
 */
extern uint64_t loader_recording[3];    /* osfmk/arm64/loader_return.c */
extern uint64_t kvtophys(vm_offset_t va);
static LCK_GRP_DECLARE(annibale_outbox_grp, "annibale-outbox");
static LCK_MTX_DECLARE(annibale_outbox_lock, &annibale_outbox_grp);
static vm_offset_t annibale_outbox;
static uint64_t annibale_outbox_size, annibale_outbox_total, annibale_outbox_filled;

#define ANNIBALE_OUTBOX_MAX (1ULL << 30)  /* what the loader takes as a recording */

void
annibale_outbox_init(void)
{
	uint32_t mb = 0;

	if (!PE_parse_boot_argn("outbox_mb", &mb, sizeof(mb)) || mb == 0) {
		return;
	}
	annibale_outbox_size = (uint64_t)MIN(mb, (uint32_t)(ANNIBALE_OUTBOX_MAX >> 20)) << 20;
	if (kmem_alloc_contig(kernel_map, &annibale_outbox, annibale_outbox_size, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		annibale_outbox = 0;
		annibale_outbox_size = 0;
	}
	printf("outbox: %llu MB in one piece taken at boot%s\n", (uint64_t)mb,
	    annibale_outbox != 0 ? "" : ": none to be had");
}

static int
annibale_outbox_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	uint64_t head[2], piece;
	int error = 0;

	lck_mtx_lock(&annibale_outbox_lock);
	if (req->newptr == USER_ADDR_NULL) {
		head[0] = annibale_outbox_total;
		head[1] = annibale_outbox_filled;
		goto out;
	}
	if (req->newlen < sizeof(head) || (error = SYSCTL_IN(req, head, sizeof(head))) != 0) {
		error = error != 0 ? error : EINVAL;
		goto out;
	}
	piece = req->newlen - sizeof(head);
	if (head[0] == 0 || head[0] > ANNIBALE_OUTBOX_MAX || head[1] > head[0] || piece > head[0] - head[1]) {
		error = EINVAL;
		goto out;
	}
	if (head[1] == 0) {
		loader_recording[0] = loader_recording[1] = loader_recording[2] = 0;
		if (annibale_outbox != 0 && annibale_outbox_size < round_page(head[0])) {
			kmem_free(kernel_map, annibale_outbox, annibale_outbox_size);
			annibale_outbox = 0;
		}
		if (annibale_outbox == 0 && kmem_alloc_contig(kernel_map, &annibale_outbox, round_page(head[0]), PAGE_MASK,
		    0, 0, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			printf("outbox: no memory in one piece for %llu MB\n", head[0] >> 20);
			annibale_outbox = 0;
			error = ENOMEM;
			goto out;
		}
		annibale_outbox_size = MAX(annibale_outbox_size, round_page(head[0]));
		annibale_outbox_total = head[0];
		annibale_outbox_filled = 0;
	}
	/* pieces come in order: one out of order means the writer lost track, and the file has a hole */
	if (annibale_outbox == 0 || head[0] != annibale_outbox_total || head[1] != annibale_outbox_filled) {
		error = ESPIPE;
		goto out;
	}
	if (piece != 0 && (error = SYSCTL_IN(req, (void *)(annibale_outbox + head[1]), (size_t)piece)) != 0) {
		goto out;
	}
	annibale_outbox_filled += piece;
	if (annibale_outbox_filled == annibale_outbox_total) {
		loader_recording[0] = kvtophys(annibale_outbox);
		loader_recording[1] = annibale_outbox_total;
		loader_recording[2] = (uint64_t)annibale_outbox;
		printf("outbox: %llu bytes for the host at %#llx (oem recording after the run)\n",
		    annibale_outbox_total, loader_recording[0]);
	}
	head[0] = annibale_outbox_total;
	head[1] = annibale_outbox_filled;
out:
	lck_mtx_unlock(&annibale_outbox_lock);
	return error != 0 ? error : SYSCTL_OUT(req, head, sizeof(head));
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, outbox, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, annibale_outbox_sysctl, "S",
    "a file for the host, staged by the loader after the run: write { total, offset } and a piece");

/*
 * kern.annibale.env: settings for the processes that load libannibalemetal, written by annsh
 * ("setenv", "addenv") while iOS runs. The words are PROCESS:NAME=VALUE or PROCESS:-NAME; the
 * driver applies its process's words when the process loads it, so a probe can be changed and the
 * process restarted ("restart NAME") without a new image. Empty until written; writing needs root.
 */
static char annibale_env[4096];
SYSCTL_STRING(_kern_annibale, OID_AUTO, env, CTLFLAG_RW | CTLFLAG_LOCKED, annibale_env,
    sizeof(annibale_env), "settings for libannibalemetal, as PROCESS:NAME=VALUE words");

/* kern.annibale.cpus: psci_smp_report(), one line per processor. */
static int
annibale_cpus_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char text[2048];
	int n = psci_smp_report(text, sizeof(text));

	return SYSCTL_OUT(req, text, (size_t)n + 1 <= sizeof(text) ? (size_t)n + 1 : sizeof(text));
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, cpus, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, annibale_cpus_sysctl, "A", "per processor: signal word, interrupt, IPI, timer and WFE counts");

/* kern.annibale.cpu_idle_depth: how far idle processors go: 0 WFI, 1 C4, 2 also CL5, 3 also SS3 (psci_smp.c). */
static int
annibale_cpu_idle_depth_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	int depth = psci_smp_idle_depth(), changed = 0;
	int error = sysctl_io_number(req, depth, sizeof(depth), &depth, &changed);

	if (error != 0 || !changed) {
		return error;
	}
	return psci_smp_set_idle(depth) == KERN_SUCCESS ? 0 : ENOTSUP;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, cpu_idle_depth, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, annibale_cpu_idle_depth_sysctl, "I", "idle processors: 0 WFI, 1 C4, 2 CL5, 3 SS3");

static int
annibale_gic_lpi_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char text[2048];
	int n = gic_v3_lpi_report(text, sizeof(text));

	return n < 0 ? ENXIO : SYSCTL_OUT(req, text, (size_t)n + 1);
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, gic_lpi, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, annibale_gic_lpi_sysctl, "A", "GIC distributor and redistributor LPI capabilities");

static int
annibale_gic_spi_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char text[2048];
	int n = gic_v3_spi_report(text, sizeof(text));

	return n < 0 ? ENOMEM : SYSCTL_OUT(req, text, (size_t)n + 1);
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, gic_spi, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, annibale_gic_spi_sysctl, "A", "attached SPIs: counts, busiest window, interrupt storms");

/* Decides how code pages are synchronized (osfmk/arm64/ctr_el0_policy.h). L1Ip [15:14] 3: by line. */
SYSCTL_QUAD(_kern_annibale, OID_AUTO, ctr_el0, CTLFLAG_RD | CTLFLAG_LOCKED, &arm64_ctr_el0,
    "CTR_EL0 of all processors combined");

/*
 * kern.annibale.prof_on: 1 clears the interrupt-sampled profile and starts it, 0 stops it; a pid
 * written to kern.annibale.prof_pid first keeps that process's samples only (0: every process).
 * kern.annibale.prof: the profile so far (psci_smp_prof_report): samples per pid, then the most
 * frequent (pid, pc, lr). Two reads a few seconds apart after a 1 say where the processors were.
 */
static int annibale_prof_on, annibale_prof_pid;

SYSCTL_INT(_kern_annibale, OID_AUTO, prof_pid, CTLFLAG_RW | CTLFLAG_LOCKED, &annibale_prof_pid, 0,
    "the process kern.annibale.prof_on samples, 0 for all");

static int
annibale_prof_on_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	int value = annibale_prof_on, changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);

	if (error == 0 && changed) {
		annibale_prof_on = value != 0;
		gic_v3_prof_control(annibale_prof_on, annibale_prof_pid);
	}
	return error;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, prof_on, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, annibale_prof_on_sysctl, "I", "1: clear the interrupt-sampled profile and start it, 0: stop");

static int
annibale_prof_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	const size_t size = 96 * 1024;  /* PROF_TOP lines of about 80 bytes */
	char *text = kalloc_data(size, Z_WAITOK);
	int n, error;

	if (text == NULL) {
		return ENOMEM;
	}
	n = psci_smp_prof_report(text, size);
	error = SYSCTL_OUT(req, text, (size_t)n + 1 <= size ? (size_t)n + 1 : size);
	kfree_data(text, size);
	return error;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, prof, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, annibale_prof_sysctl, "A", "interrupt-sampled profile: samples per pid, then count pid u|k pc lr");

/*
 * kern.annibale.say: a line any process writes here goes into the kernel log as
 * "say PID NAME: TEXT". It is for libraries inserted into processes whose standard error goes
 * nowhere (an XPC service under xpcproxy, a sandboxed extension), which is where the loops that
 * keep the processors busy run. At most ANNIBALE_SAY_PER_SECOND lines a second are printed and the
 * rest counted, so a library that says too much costs the log one line a second.
 */
#define ANNIBALE_SAY_PER_SECOND  200

static int
annibale_say_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	static uint64_t window;
	static uint32_t said, dropped;
	char text[256], name[32];
	size_t length = req->newlen < sizeof(text) - 1 ? req->newlen : sizeof(text) - 1;
	uint64_t now = mach_absolute_time(), second;
	int error;

	if (req->newptr == USER_ADDR_NULL) {
		return 0;
	}
	error = SYSCTL_IN(req, text, length);
	if (error != 0) {
		return error;
	}
	text[length] = '\0';
	while (length > 0 && (text[length - 1] == '\n' || text[length - 1] == '\0')) {
		text[--length] = '\0';
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
	if (now - window >= second) {
		if (dropped != 0) {
			annibale_tl("say: %u lines over %u a second not printed\n", dropped, ANNIBALE_SAY_PER_SECOND);
		}
		window = now;
		said = dropped = 0;
	}
	if (++said > ANNIBALE_SAY_PER_SECOND) {
		dropped++;
		return 0;
	}
	proc_selfname(name, sizeof(name));
	annibale_tl("say %d %s: %s\n", proc_selfpid(), name, text);
	return 0;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, say, CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, annibale_say_sysctl, "A", "a line for the kernel log, from any process");

extern void halt_all_cpus(boolean_t reboot) __attribute__((noreturn));

static int
annibale_halt_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);

	if (error == 0 && changed && value != 0) {
		annibale_tl("halt requested by pid %d\n", proc_selfpid());
		halt_all_cpus(FALSE);
	}
	return error;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, halt, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, annibale_halt_sysctl, "I", "1: blank the panel, save /private/var and return to the loader");

/*
 * kern.annibale.thread_wakes: the threads switched to most often over the next kern.annibale.thread_wakes_ms, "times, us they ran, pid,
 * process, tid, thread".
 */
#define WAKES_ROOM      3072u
#define WAKES_SHOWN     48u
#define WAKES_TEXT      6144u

struct thread_count {
	uint64_t tid;
	uint64_t ran;
	uint32_t switches;
	int      pid;
	char     name[36];
};
struct thread_counts {
	unsigned count;
	struct thread_count of[WAKES_ROOM];
};
extern void annibale_thread_counts(void (*each)(void *context, uint64_t tid, int pid, uint32_t switches,
    uint64_t ran, const char *name), void *context);
static uint32_t wakes_ms = 2000;

static void
thread_count_note(void *context, uint64_t tid, int pid, uint32_t switches, uint64_t ran, const char *name)
{
	struct thread_counts *all = context;

	if (all->count < WAKES_ROOM) {
		struct thread_count *one = &all->of[all->count++];

		*one = (struct thread_count){ .tid = tid, .switches = switches, .ran = ran, .pid = pid };
		strlcpy(one->name, name, sizeof(one->name));
	}
}

static int
thread_wakes_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct thread_counts *was, *is;
	size_t used = 0;
	unsigned total = 0;
	uint32_t ms = MIN(wakes_ms, 600000u);
	char *text;
	int error;

	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, WAKES_TEXT);
	}
	was = kalloc_data(sizeof(*was), Z_WAITOK | Z_ZERO);
	is = kalloc_data(sizeof(*is), Z_WAITOK | Z_ZERO);
	text = kalloc_data(WAKES_TEXT, Z_WAITOK | Z_ZERO);
	annibale_thread_counts(thread_count_note, was);
	delay_for_interval(ms, NSEC_PER_MSEC);
	annibale_thread_counts(thread_count_note, is);
	for (unsigned i = 0, j; i < is->count; i++) {
		for (j = 0; j < was->count && was->of[j].tid != is->of[i].tid; j++) {
		}
		if (j < was->count) {
			is->of[i].switches -= was->of[j].switches;
			is->of[i].ran -= was->of[j].ran;
		}
		total += is->of[i].switches;
	}
	used += scnprintf(text, WAKES_TEXT, "%u threads, %u switches in %u ms", is->count, total, ms);
	for (unsigned n = 0; n < WAKES_SHOWN; n++) {
		struct thread_count *most = &is->of[0];
		char process[20] = "";
		uint64_t ns;

		for (unsigned i = 1; i < is->count; i++) {
			if (is->of[i].switches > most->switches) {
				most = &is->of[i];
			}
		}
		if (most->switches < 4) {
			break;
		}
		proc_name(most->pid, process, sizeof(process));
		absolutetime_to_nanoseconds(most->ran, &ns);
		used += scnprintf(text + used, WAKES_TEXT - used, "\n%u %llu %d %s %llu %s", most->switches, ns / NSEC_PER_USEC,
		    most->pid, process, most->tid, most->name);
		most->switches = 0;
	}
	error = SYSCTL_OUT(req, text, used + 1);
	kfree_data(was, sizeof(*was));
	kfree_data(is, sizeof(*is));
	kfree_data(text, WAKES_TEXT);
	return error;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, thread_wakes, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, thread_wakes_sysctl, "A", "Threads switched to most often over thread_wakes_ms");
SYSCTL_UINT(_kern_annibale, OID_AUTO, thread_wakes_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &wakes_ms, 0, "how long thread_wakes looks");

/* kern.annibale.task_io: "pid process: KB read in how many requests, KB written in how many", since each began. */
extern void annibale_task_io(void (*each)(void *context, int pid, uint64_t read_bytes, uint64_t reads, uint64_t write_bytes,
    uint64_t writes), void *context);
struct task_io_text {
	char   *text;
	size_t used, size;
};

static void
task_io_line(void *context, int pid, uint64_t read_bytes, uint64_t reads, uint64_t write_bytes, uint64_t writes)
{
	struct task_io_text *t = context;

	if (reads + writes != 0) {
		t->used += scnprintf(t->text + t->used, t->size - t->used, "\n%d %llu %llu %llu %llu", pid, read_bytes >> 10, reads,
		    write_bytes >> 10, writes);
	}
}

static int
task_io_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct task_io_text t = { .size = 32768 };
	int error;

	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, t.size);
	}
	t.text = kalloc_data(t.size, Z_WAITOK | Z_ZERO);
	t.used = scnprintf(t.text, t.size, "pid, KB read, reads, KB written, writes");
	annibale_task_io(task_io_line, &t);
	error = SYSCTL_OUT(req, t.text, t.used + 1);
	kfree_data(t.text, t.size);
	return error;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, task_io, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, task_io_sysctl, "A", "Storage traffic of each process since its start");
