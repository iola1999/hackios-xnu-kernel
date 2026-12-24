/*
 * Character device /dev/annibale-iris for SM8750 Iris VPU v3.5.
 * Registration and open() perform zero hardware or firmware accesses; hardware
 * bring-up runs lazily on ioctl under iris_lock.
 */
#ifndef ANNIBALE_IRIS_HOST_TEST
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/ioccom.h>
#include <sys/proc.h>
#endif

#include "annibale_iris_private.h"

struct iris_controller g_iris;

#include "annibale_iris_budget.inc"

#ifndef ANNIBALE_IRIS_HOST_TEST
static LCK_GRP_DECLARE(iris_lck_grp, "annibale-iris");
static LCK_MTX_DECLARE(iris_lock, &iris_lck_grp);

static void
iris_lock_acquire(void)
{
	lck_mtx_lock(&iris_lock);
}

static void
iris_lock_release(void)
{
	lck_mtx_unlock(&iris_lock);
}

static int
iris_caller_pid(struct proc *p)
{
	return p != NULL ? proc_pid(p) : 0;
}

#define IRIS_REST_MS    3000u           /* a player that seeks or goes on to the next video opens a new session at once */

static void iris_rest_later(void);

/* The node's close comes with its last user only: a session whose process ended before that is ended here. */
static bool
iris_session_orphaned(const struct iris_session *s)
{
	struct proc *owner = s->owner_pid != 0 ? proc_find(s->owner_pid) : NULL;

	if (owner != NULL) {
		proc_rele(owner);
	}
	return s->owner_pid != 0 && owner == NULL;
}

static void
iris_rest(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	bool used = false;

	iris_lock_acquire();
	for (uint32_t i = 0; i < IRIS_MAX_SESSIONS; i++) {
		struct iris_session *s = &g_iris.sessions[i];

		if (s->active && iris_session_orphaned(s) && iris_hfi_session_close(s) == 0) {
			iris_say("slot %u: its process is gone\n", s->session_id);
			memset(s, 0, sizeof(*s));
			iris_budget_retune();
		}
		used = used || s->active;
	}
	if (used) {
		iris_rest_later();
	} else {
		iris_hw_rest();
	}
	iris_lock_release();
}

/* A session has begun or ended; with the lock. */
static void
iris_rest_later(void)
{
	static thread_call_t call;
	uint64_t deadline;

	if (call == NULL) {
		call = thread_call_allocate(iris_rest, NULL);
	}
	clock_interval_to_deadline(IRIS_REST_MS, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(call, deadline);
}
#endif /* !ANNIBALE_IRIS_HOST_TEST */

static int
iris_dev_open(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused)
{
	return 0;
}

static int
iris_dev_close(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused)
{
	int error = 0;

	iris_lock_acquire();
	for (uint32_t i = 0; i < IRIS_MAX_SESSIONS; i++) {
		struct iris_session *s = &g_iris.sessions[i];
		if (s->active) {                /* (the last close: nobody has the node any more) */
			int result = iris_hfi_session_close(s);
			if (result == 0) memset(s, 0, sizeof(*s));
			else {
				if (error == 0) error = result;
				iris_say("device close retained slot=%u error=%d\n", s->session_id, result);
			}
		}
	}
	iris_rest_later();
	iris_lock_release();
	return error;
}

static int
iris_ioctl_get_info(struct iris_device_info *info)
{
	struct iris_device_info out;

	memset(&out, 0, sizeof(out));
	out.version = IRIS_ABI_VERSION;
	out.flags = IRIS_INFO_DEV_PRESENT;
	out.max_width = IRIS_MAX_WIDTH;
	out.max_height = IRIS_MAX_HEIGHT;

	if (iris_hw_probe_firmware()) {
		out.flags |= IRIS_INFO_FW_PRESENT;
		out.fw_size = g_iris.fw_size;
		out.codecs_mask = IRIS_CODEC_MASK_H264 | IRIS_CODEC_MASK_HEVC |
		    IRIS_CODEC_MASK_VP9 | IRIS_CODEC_MASK_AV1;
	}
	/* Probing stays free of side effects: mediaserverd issues GET_INFO when the
	 * inject dylib loads, and powering the VPU here kept PAS 9 and its DMA up for
	 * the whole run even when nothing ever decoded a frame. The hardware comes
	 * up on the first OPEN_SESSION instead. */
	if (g_iris.hw_ready) {
		out.flags |= IRIS_INFO_HW_READY;
	}
	*info = out;
	return 0;
}

static int
iris_ioctl_open_session(struct iris_session_params *params, int pid, const struct iris_encoder_params *enc)
{
	const struct iris_codec_caps *caps = NULL;
	int cap_err = iris_validate_open_caps(params, enc, &caps);
	if (cap_err != 0) {
		return cap_err;
	}
	if (!iris_hw_ensure_ready()) {
		return EOPNOTSUPP;
	}
	if (iris_budget_admit(caps, params->width, params->height, enc != NULL ? enc->fps : 0u) != 0) {
		return EBUSY;
	}

	struct iris_session *slot = NULL;
	uint32_t sid = 0;
	for (uint32_t i = 0; i < IRIS_MAX_SESSIONS; i++) {
		if (!g_iris.sessions[i].active) {
			slot = &g_iris.sessions[i];
			sid = i + 1u;
			break;
		}
	}
	if (slot == NULL) {
		return EBUSY;
	}

	memset(slot, 0, sizeof(*slot));
	slot->session_id = sid;
	slot->codec_type = params->codec_type;
	slot->width = params->width;
	slot->height = params->height;
	slot->owner_pid = pid;
	slot->mbpf = iris_calc_mbpf(params->width, params->height);
	if (enc != NULL) {
		slot->bitrate = enc->bitrate;
		slot->fps = enc->fps;
		slot->key_interval = enc->key_interval;
		slot->demand_fps = enc->fps;
		slot->fps_measured = true;
	} else {
		slot->demand_fps = IRIS_MAX_FPS;
		slot->fps_measured = false;
	}
	/* Reserve the slot before OPEN publishes any session or DMA addresses. */
	slot->active = true;

	int err = iris_hfi_session_open(slot);
	if (err != 0) {
		int cleanup = iris_hfi_session_close(slot);

		iris_rest_later();
		if (cleanup == 0) memset(slot, 0, sizeof(*slot));
		else iris_say("open cleanup retained slot=%u open_error=%d close_error=%d\n", sid, err, cleanup);
		iris_budget_retune();
		return cleanup != 0 ? cleanup : err;
	}
	iris_budget_retune();
	iris_rest_later();
	params->session_id = sid;
	return 0;
}

static struct iris_session *
iris_find_session(uint32_t session_id)
{
	if (session_id == 0 || session_id > IRIS_MAX_SESSIONS) {
		return NULL;
	}
	struct iris_session *s = &g_iris.sessions[session_id - 1u];
	return s->active ? s : NULL;
}

static int
iris_dev_ioctl(dev_t dev __unused, u_long cmd, caddr_t data, int flags __unused, struct proc *p)
{
	if (data == NULL) {
		switch (cmd) {
		case IRIS_IOC_GET_INFO:
		case IRIS_IOC_OPEN_SESSION:
		case IRIS_IOC_OPEN_ENCODER:
		case IRIS_IOC_ENCODE_FRAME:
		case IRIS_IOC_DECODE_FRAME:
		case IRIS_IOC_FLUSH_SESSION:
		case IRIS_IOC_CLOSE_SESSION:
			return EINVAL;
		default:
			return ENOTTY;
		}
	}

	int err = 0;
	iris_lock_acquire();
	switch (cmd) {
	case IRIS_IOC_GET_INFO:
		err = iris_ioctl_get_info((struct iris_device_info *)data);
		break;
	case IRIS_IOC_OPEN_SESSION:
		err = iris_ioctl_open_session((struct iris_session_params *)data, iris_caller_pid(p), NULL);
		break;
	case IRIS_IOC_OPEN_ENCODER: {
		struct iris_encoder_params *enc = (struct iris_encoder_params *)data;
		err = iris_ioctl_open_session(&enc->session, iris_caller_pid(p), enc);
		break;
	}
	case IRIS_IOC_ENCODE_FRAME: {
		struct iris_encode_frame *req = (struct iris_encode_frame *)data;
		struct iris_session *s = iris_find_session(req->session_id);
		err = s != NULL && s->bitrate && s->owner_pid == iris_caller_pid(p) ?
		    iris_hfi_encode_frame(s, req) : EINVAL;
		if (err == 0 && s != NULL && req->bytes != 0) {
			iris_budget_record_input(s, req->bytes);
		}
		break;
	}
	case IRIS_IOC_DECODE_FRAME: {
		struct iris_decode_frame *req = (struct iris_decode_frame *)data;
		struct iris_session *s = iris_find_session(req->session_id);
		bool submitted = (req->flags & (IRIS_FRAME_DRAIN | IRIS_FRAME_POLL)) == 0 && req->input_len != 0;
		uint32_t in_len = req->input_len;
		err = (s != NULL && !s->bitrate) ? iris_hfi_decode_frame(s, req) : EINVAL;
		if (err == 0 && s != NULL && submitted) {
			iris_budget_record_input(s, in_len);
		}
		break;
	}
	case IRIS_IOC_FLUSH_SESSION: {
		uint32_t sid = *(const uint32_t *)data;
		struct iris_session *s = iris_find_session(sid);
		err = (s != NULL && !s->bitrate) ? iris_hfi_session_flush(s) : EINVAL;
		break;
	}
	case IRIS_IOC_CLOSE_SESSION: {
		uint32_t sid = *(const uint32_t *)data;
		struct iris_session *s = iris_find_session(sid);
		if (s == NULL || (s->bitrate && s->owner_pid != iris_caller_pid(p))) {
			err = EINVAL;
		} else {
			err = iris_hfi_session_close(s);
			iris_rest_later();
			if (err == 0) memset(s, 0, sizeof(*s));
			else iris_say("ioctl close retained slot=%u error=%d\n", sid, err);
			iris_budget_retune();
		}
		break;
	}
	default:
		err = ENOTTY;
		break;
	}
	iris_lock_release();
	return err;
}

static const struct cdevsw iris_cdevsw = {
	.d_open = iris_dev_open,
	.d_close = iris_dev_close,
	.d_read = eno_rdwrt,
	.d_write = eno_rdwrt,
	.d_ioctl = iris_dev_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0
};

void
annibale_iris_init(void)
{
	static bool initialized = false;
	if (initialized) {
		return;
	}
	initialized = true;

	iris_say("registering SM8750 Iris VPU v3.5 (/dev/annibale-iris)...\n");

	int major = cdevsw_add(-1, &iris_cdevsw);
	if (major >= 0) {
		if (devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "annibale-iris") != NULL) {
			iris_say("/dev/annibale-iris created successfully\n");
		} else {
			iris_say("warning: failed to create devfs node /dev/annibale-iris\n");
		}
	} else {
		iris_say("warning: failed to allocate cdevsw major for iris\n");
	}
}
