#!/usr/bin/env python3
"""Host unit tests for SM8750 Iris VPU erhai-absorbed capabilities:
  1. Unified codec capability table, 16-session macroblock*fps budget,
     single-client multi-encoder concurrency, and 7-OPP PLL0/RPMh scaling.
  2. Bitstream compatibility (multi-param-set avcC/hvcC, H.264 POC type 1,
     HEVC default display window, relaxed temporal metadata, Main Still,
     SAR=0, full-range 420f/xf20, 4:2:2/4:4:4 refusal, EBUSY->NotAvailableNow,
     VP9 superframe/no-show + AV1 OBU/level31, and aligned IOSurface attrs).
  3. Kernel VP9/AV1 HFI open/buffer sizing and NO_OUTPUT / NOSHOW frame retirement.
"""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
IRIS_DIR = ROOT / 'xnu/files/bsd/dev/annibale'
VT_DIR = ROOT.parent / 'hackios-xnu-userland/userland/src/inject'

BUDGET_OPP_HARNESS = r'''
#define ANNIBALE_IRIS_HOST_TEST 1
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/ioctl.h>

#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define DEVFS_CHAR 1
#define UID_ROOT 0
#define GID_WHEEL 0

struct proc { int pid; };
struct cdevsw {
	int (*d_open)(dev_t, int, int, struct proc *);
	int (*d_close)(dev_t, int, int, struct proc *);
	void (*d_read)(void), (*d_write)(void);
	int (*d_ioctl)(dev_t, u_long, caddr_t, int, struct proc *);
	void (*d_stop)(void), (*d_reset)(void), (*d_select)(void), (*d_mmap)(void), (*d_strategy)(void);
	int d_type;
};
static void no_operation(void) {}
#define eno_rdwrt no_operation
#define eno_stop no_operation
#define eno_reset no_operation
#define eno_select no_operation
#define eno_mmap no_operation
#define eno_strat no_operation

#define ANNIBALE_RPMPD_LEVEL_OFF        0u
#define ANNIBALE_RPMPD_LEVEL_RETENTION  16u
#define ANNIBALE_RPMPD_LEVEL_MIN_SVS    48u
#define ANNIBALE_RPMPD_LEVEL_LOW_SVS    64u
#define ANNIBALE_RPMPD_LEVEL_SVS        128u
#define ANNIBALE_RPMPD_LEVEL_SVS_L1     192u
#define ANNIBALE_RPMPD_LEVEL_NOM        256u
#define ANNIBALE_RPMPD_LEVEL_NOM_L1     320u
#define ANNIBALE_RPMPD_LEVEL_TURBO      384u
#define ANNIBALE_RPMH_CLIENT_VIDEO      8u

#include "annibale_iris_private.h"

/* Simulated VIDCC MMIO + RPMh sequencing log to prove voltage-before-clock / clock-before-voltage. */
static uint32_t vidcc_regs[0x10000u / 4u];
static uint64_t sim_now_us;
static bool sim_fail_latch;
static bool sim_fail_rpmh;
static uint32_t last_mxc_vlvl, last_mmcx_vlvl;
enum { EV_RAIL = 1, EV_PLL_LATCH = 2 };
static int event_log[64];
static unsigned event_count;

static void log_event(int ev) {
	if (event_count < 64u) event_log[event_count++] = ev;
}

static uint32_t mmio_r32(vm_offset_t base, uint32_t off) {
	assert(base == 0x1000u && off < sizeof(vidcc_regs) && (off & 3u) == 0);
	return vidcc_regs[off / 4u];
}

static void mmio_w32(vm_offset_t base, uint32_t off, uint32_t v) {
	assert(base == 0x1000u && off < sizeof(vidcc_regs) && (off & 3u) == 0);
	if (off == VIDCC_PLL0_MODE) {
		if ((v & (1u << 14)) != 0) {
			log_event(EV_PLL_LATCH);
			if (!sim_fail_latch) v |= (1u << 13) | (1u << 31);
			else v &= ~(1u << 13);
		} else {
			v = (v & ~(1u << 13)) | (1u << 31);
		}
	}
	vidcc_regs[off / 4u] = v;
}

void iris_sleep_us(uint32_t us) { (void)us; }
uint64_t iris_now_us(void) { return sim_now_us; }
static bool annibale_rpmh_arc_request(uint32_t client, const char *name, uint32_t min_level) {
	assert(client == ANNIBALE_RPMH_CLIENT_VIDEO);
	if (sim_fail_rpmh) return false;
	if (strcmp(name, "mxc.lvl") == 0) last_mxc_vlvl = min_level;
	else if (strcmp(name, "mmcx.lvl") == 0) last_mmcx_vlvl = min_level;
	else assert(0);
	log_event(EV_RAIL);
	return true;
}

#include "annibale_iris_opp.inc"

static int lock_depth;
static void iris_lock_acquire(void) { assert(lock_depth++ == 0); }
static void iris_lock_release(void) { assert(--lock_depth == 0); }
static int iris_caller_pid(struct proc *p) { return p ? p->pid : 0; }
static int cdevsw_add(int n, const struct cdevsw *ops) { (void)n; (void)ops; return 42; }
static void *devfs_make_node(dev_t d, int t, int u, int g, int m, const char *n)
{ (void)d; (void)t; (void)u; (void)g; (void)m; (void)n; return (void *)1; }
static void iris_rest_later(void) { assert(lock_depth == 1); }

bool iris_hw_probe_firmware(void) { g_iris.fw_size = 2413256u; return true; }
bool iris_hw_ensure_ready(void) { g_iris.hw_ready = true; return true; }
int iris_hfi_session_open(struct iris_session *s) { s->opened = true; return 0; }
int iris_hfi_decode_frame(struct iris_session *s, struct iris_decode_frame *req) {
	(void)s; req->flags = IRIS_FRAME_DECODED; req->out_tag = req->in_tag; return 0;
}
int iris_hfi_encode_frame(struct iris_session *s, struct iris_encode_frame *req) {
	assert(s->bitrate != 0); req->bytes = 16384u; return 0;
}
int iris_hfi_session_flush(struct iris_session *s) { (void)s; return 0; }
int iris_hfi_session_close(struct iris_session *s) { s->opened = false; return 0; }

__IRIS_C_BODY__

static void reset_hw_opp(void) {
	memset(vidcc_regs, 0, sizeof(vidcc_regs));
	vidcc_regs[VIDCC_PLL0_L_VAL / 4u] = 0x44440025u;
	vidcc_regs[VIDCC_PLL0_ALPHA_VAL / 4u] = 0x8000u;
	vidcc_regs[VIDCC_PLL0_MODE / 4u] = (1u << 31) | 1u;
	vidcc_regs[VIDCC_PLL0_OPMODE / 4u] = 1u;
	g_iris.vidcc = 0x1000u;
	g_iris.hw_ready = true;
	g_iris.opp_index = 0u;
	g_iris.rail_opp_index = 0u;
	g_iris.pll_dirty = false;
	last_mxc_vlvl = g_iris_opps[0].mxc_vlvl;
	last_mmcx_vlvl = g_iris_opps[0].mmcx_vlvl;
	event_count = 0u;
	sim_fail_latch = false;
	sim_fail_rpmh = false;
}

int main(void) {
	struct proc p1 = { .pid = 1001 }, p2 = { .pid = 2002 };
	reset_hw_opp();

	/* 1. 7-OPP selection and strict voltage-before-clock / clock-before-voltage ordering */
	assert(iris_opp_for_hz(0) == 0u);
	assert(iris_opp_for_hz(240000000ULL) == 0u);
	assert(iris_opp_for_hz(240000001ULL) == 1u);
	assert(iris_opp_for_hz(338000000ULL) == 1u);
	assert(iris_opp_for_hz(420000000ULL) == 2u);
	assert(iris_opp_for_hz(444000000ULL) == 3u);
	assert(iris_opp_for_hz(533333334ULL) == 4u);
	assert(iris_opp_for_hz(570000000ULL) == 5u);
	assert(iris_opp_for_hz(630000000ULL) == 6u);
	assert(iris_opp_for_hz(999000000ULL) == 6u);

	/* Scale UP 0 -> 6 (240 -> 630 MHz): rails MUST be raised BEFORE PLL latch */
	event_count = 0u;
	assert(iris_hw_set_opp(6u));
	assert(g_iris.opp_index == 6u && g_iris.rail_opp_index == 6u && !g_iris.pll_dirty);
	assert((vidcc_regs[VIDCC_PLL0_L_VAL / 4u] & 0xffffu) == 0x62u);
	assert((vidcc_regs[VIDCC_PLL0_L_VAL / 4u] >> 16) == 0x4444u);
	assert(vidcc_regs[VIDCC_PLL0_ALPHA_VAL / 4u] == 0x7000u);
	assert(last_mxc_vlvl == ANNIBALE_RPMPD_LEVEL_NOM && last_mmcx_vlvl == ANNIBALE_RPMPD_LEVEL_TURBO);
	assert(event_count == 3u && event_log[0] == EV_RAIL && event_log[1] == EV_RAIL && event_log[2] == EV_PLL_LATCH);

	/* Scale DOWN 6 -> 0 (630 -> 240 MHz): PLL latch MUST happen BEFORE rails are lowered */
	event_count = 0u;
	assert(iris_hw_set_opp(0u));
	assert(g_iris.opp_index == 0u && g_iris.rail_opp_index == 0u && !g_iris.pll_dirty);
	assert((vidcc_regs[VIDCC_PLL0_L_VAL / 4u] & 0xffffu) == 0x25u);
	assert(vidcc_regs[VIDCC_PLL0_ALPHA_VAL / 4u] == 0x8000u);
	assert(last_mxc_vlvl == ANNIBALE_RPMPD_LEVEL_SVS && last_mmcx_vlvl == ANNIBALE_RPMPD_LEVEL_LOW_SVS);
	assert(event_count == 3u && event_log[0] == EV_PLL_LATCH && event_log[1] == EV_RAIL && event_log[2] == EV_RAIL);

	/* Fault injection: PLL latch failure keeps rail OPP raised and sets pll_dirty */
	assert(iris_hw_set_opp(5u));
	sim_fail_latch = true;
	assert(!iris_hw_set_opp(0u));
	assert(g_iris.pll_dirty && g_iris.opp_index == 5u && g_iris.rail_opp_index == 5u);
	assert(last_mmcx_vlvl == ANNIBALE_RPMPD_LEVEL_NOM_L1);
	sim_fail_latch = false;
	iris_pll0_reset_to_base();
	assert(!g_iris.pll_dirty && g_iris.opp_index == 0u);
	assert((vidcc_regs[VIDCC_PLL0_L_VAL / 4u] & 0xffffu) == 0x25u);

	/* 2. Unified codec caps: VP9 36864 MB limit and 6 concurrent instances */
	reset_hw_opp();
	struct iris_session_params sp = { .codec_type = IRIS_CODEC_VP9, .width = 4096, .height = 2400 };
	assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_OPEN_SESSION, (caddr_t)&sp, 0, &p1) == EINVAL);
	uint32_t vp9_sids[6];
	for (unsigned i = 0; i < 6u; i++) {
		sp = (struct iris_session_params){ .codec_type = IRIS_CODEC_VP9, .width = 1280, .height = 720 };
		assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_OPEN_SESSION, (caddr_t)&sp, 0, &p1) == 0);
		vp9_sids[i] = sp.session_id;
	}
	/* 7th VP9 refused with EBUSY, while AVC still admitted */
	sp = (struct iris_session_params){ .codec_type = IRIS_CODEC_VP9, .width = 1280, .height = 720 };
	assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_OPEN_SESSION, (caddr_t)&sp, 0, &p1) == EBUSY);
	sp = (struct iris_session_params){ .codec_type = IRIS_CODEC_H264, .width = 1280, .height = 720 };
	assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_OPEN_SESSION, (caddr_t)&sp, 0, &p1) == 0);
	assert(iris_cdevsw.d_close(0, 0, 0, &p1) == 0);

	/* 3. 16 concurrent decode sessions across AVC/HEVC/AV1; 17th refused with EBUSY */
	for (unsigned i = 0; i < 16u; i++) {
		uint32_t codecs[3] = { IRIS_CODEC_H264, IRIS_CODEC_HEVC, IRIS_CODEC_AV1 };
		sp = (struct iris_session_params){ .codec_type = codecs[i % 3u], .width = 1280, .height = 720 };
		assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_OPEN_SESSION, (caddr_t)&sp, 0, (i < 8u ? &p1 : &p2)) == 0);
		assert(sp.session_id == i + 1u);
	}
	sp = (struct iris_session_params){ .codec_type = IRIS_CODEC_H264, .width = 1280, .height = 720 };
	assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_OPEN_SESSION, (caddr_t)&sp, 0, &p1) == EBUSY);
	assert(iris_cdevsw.d_close(0, 0, 0, &p1) == 0);

	/* 4. Core MBPS & MBPF budget:
	 *    3 x 4096x4096 @ 30fps = 196608 MB / 5898240 MB/s (ok);
	 *    4th 4096x4096 = 7864320 MB/s > 7776000 (EBUSY);
	 *    4096x2160 (+34560 MB -> 6935040 MB/s) still fits.
	 *    Also test pure MBPF overflow with low-fps session demand (mbpf > 278528, mbps <= 7776000). */
	for (unsigned i = 0; i < 3u; i++) {
		sp = (struct iris_session_params){ .codec_type = IRIS_CODEC_HEVC, .width = 4096, .height = 4096 };
		assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_OPEN_SESSION, (caddr_t)&sp, 0, &p1) == 0);
	}
	sp = (struct iris_session_params){ .codec_type = IRIS_CODEC_HEVC, .width = 4096, .height = 4096 };
	assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_OPEN_SESSION, (caddr_t)&sp, 0, &p1) == EBUSY);
	sp = (struct iris_session_params){ .codec_type = IRIS_CODEC_HEVC, .width = 4096, .height = 2160 };
	assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_OPEN_SESSION, (caddr_t)&sp, 0, &p1) == 0);
	/* Pure MBPF guard: simulate 1-fps active sessions totaling 262144 MB (262144 MB/s), then add 34560 MB (> 278528) */
	assert(iris_cdevsw.d_close(0, 0, 0, &p1) == 0);
	for (unsigned i = 0; i < 4u; i++) {
		g_iris.sessions[i].active = true;
		g_iris.sessions[i].codec_type = IRIS_CODEC_H264;
		g_iris.sessions[i].mbpf = 65536u;
		g_iris.sessions[i].demand_fps = 1u;
		g_iris.sessions[i].fps_measured = true;
	}
	const struct iris_codec_caps *hevc_caps = iris_find_codec_caps(IRIS_CODEC_HEVC, false);
	assert(iris_budget_admit(hevc_caps, 4096, 2160, 0) == EBUSY); /* 262144 + 34560 > 278528 */
	assert(iris_budget_admit(hevc_caps, 1920, 1080, 0) == 0);     /* 262144 + 8160 <= 278528 */
	memset(g_iris.sessions, 0, sizeof(g_iris.sessions));

	/* 5. Single-client multi-encoder concurrency + core MBPS budget (8K60 = 7776000 MB/s) */
	uint32_t enc_sids[15];
	for (unsigned i = 0; i < 15u; i++) {
		struct iris_encoder_params ep = {
			.session = { IRIS_CODEC_H264, 1920, 1080, 0 },
			.bitrate = 8000000, .fps = 60, .key_interval = 60
		};
		assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_OPEN_ENCODER, (caddr_t)&ep, 0, &p1) == 0);
		enc_sids[i] = ep.session.session_id;
	}
	/* 16th 1080p60 encoder exceeds 7776000 MB/s -> EBUSY */
	struct iris_encoder_params ep_over = {
		.session = { IRIS_CODEC_H264, 1920, 1080, 0 },
		.bitrate = 8000000, .fps = 60, .key_interval = 60
	};
	assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_OPEN_ENCODER, (caddr_t)&ep_over, 0, &p1) == EBUSY);
	/* Same client encodes independently on multiple sessions; foreign PID refused */
	uint8_t dummy_buf[64] = {0};
	struct iris_encode_frame ef = { .session_id = enc_sids[0], .y = (uintptr_t)dummy_buf, .uv = (uintptr_t)dummy_buf,
	    .y_stride = 1920, .uv_stride = 1920, .output = (uintptr_t)dummy_buf, .capacity = 64 };
	assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_ENCODE_FRAME, (caddr_t)&ef, 0, &p1) == 0 && ef.bytes == 16384u);
	ef.session_id = enc_sids[14];
	assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_ENCODE_FRAME, (caddr_t)&ef, 0, &p1) == 0 && ef.bytes == 16384u);
	assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_ENCODE_FRAME, (caddr_t)&ef, 0, &p2) == EINVAL);
	/* Close one encoder -> room opens for a new encoder */
	assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_CLOSE_SESSION, (caddr_t)&enc_sids[0], 0, &p1) == 0);
	assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_OPEN_ENCODER, (caddr_t)&ep_over, 0, &p1) == 0);
	assert(iris_cdevsw.d_close(0, 0, 0, &p1) == 0);

	/* 6. Decoder FPS measurement window & dynamic OPP retune */
	reset_hw_opp();
	sp = (struct iris_session_params){ .codec_type = IRIS_CODEC_HEVC, .width = 4096, .height = 2160 };
	assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_OPEN_SESSION, (caddr_t)&sp, 0, &p1) == 0);
	/* Provisional MAXIMUM_FPS (480) on 4K -> OPP 6 (630 MHz) */
	assert(g_iris.opp_index == 6u);
	struct iris_decode_frame df = { .session_id = sp.session_id, .input_len = 8192, .input_user_addr = 1 };
	sim_now_us = 1000000ULL;
	for (unsigned f = 0; f < 30u; f++) {
		sim_now_us += 36000ULL; /* ~28 fps -> clamped to 30 fps */
		assert(iris_cdevsw.d_ioctl(0, IRIS_IOC_DECODE_FRAME, (caddr_t)&df, 0, &p1) == 0);
	}
	/* After 1s window, measured fps drops from 480 -> 30 and OPP scales down to 0 (240 MHz) */
	assert(g_iris.sessions[0].fps_measured && g_iris.sessions[0].demand_fps == 30u);
	assert(g_iris.opp_index == 0u);
	assert(iris_cdevsw.d_close(0, 0, 0, &p1) == 0);

	puts("PASS: Iris 16-session budget, unified caps, multi-encoder, and 7-OPP scaling verified");
	return 0;
}
'''

VT_COMPAT_HARNESS = r'''
#define IRIS_VT_HOST_TEST 1
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int32_t OSStatus;
typedef uint8_t Boolean;
typedef unsigned long CFHashCode;
typedef unsigned long CFTypeID;
typedef intptr_t CFIndex;
typedef uint32_t FourCharCode;
typedef FourCharCode CMVideoCodecType;
typedef uint32_t VTDecodeFrameFlags;
typedef uint32_t VTDecodeInfoFlags;
typedef int32_t CVReturn;

enum {
	noErr = 0,
	kCVReturnSuccess = 0,
	kCMBlockBufferNoErr = 0,
	kVTDecodeInfo_FrameDropped = 1u << 2,
	kVTCouldNotFindVideoDecoderErr = -12906,
	kVTVideoDecoderBadDataErr = -12909,
	kVTVideoDecoderUnsupportedDataFormatErr = -12910,
	kVTVideoDecoderMalfunctionErr = -12911,
	kVTVideoDecoderNotAvailableNowErr = -12913,
	kCMVideoCodecType_H264 = 0x61766331u,
	kCMVideoCodecType_HEVC = 0x68766331u,
	kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange = 0x34323076u,
	kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange = 0x78343230u,
	kCFNumberSInt32Type = 3,
};

typedef const void *CFTypeRef;
typedef const void *CFAllocatorRef;
typedef const char *CFStringRef;
typedef const void *CFDictionaryRef;
typedef const void *CFNumberRef;
typedef const void *CFBooleanRef;
typedef const void *CFDataRef;
typedef const void *CFArrayRef;
typedef void *CMFormatDescriptionRef;
typedef void *CMVideoFormatDescriptionRef;
typedef void *CMSampleBufferRef;
typedef void *CMBlockBufferRef;
typedef void *CVPixelBufferRef;
typedef void *CVImageBufferRef;
typedef void *VTDecoderSessionRef;
typedef void *VTDecodeFrameRef;
typedef struct { int32_t width, height; } CMVideoDimensions;

#define kCFAllocatorDefault ((CFAllocatorRef)NULL)
#define CFSTR(s) (s)
static const int k_true_obj = 1, k_false_obj = 0;
#define kCFBooleanTrue ((CFBooleanRef)&k_true_obj)
static const int kCFTypeDictionaryKeyCallBacks = 0;
static const int kCFTypeDictionaryValueCallBacks = 0;
static const char *kVTVideoDecoder_IsHardwareAccelerated = "IsHardwareAccelerated";
static const char *kVTVideoDecoderInfo_Rating = "Rating";
static const char *kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms = "Atoms";
static const char *kCVPixelBufferPixelFormatTypeKey = "PixelFormatType";
static const char *kCVPixelBufferWidthKey = "Width";
static const char *kCVPixelBufferHeightKey = "Height";
static const char *kCVPixelBufferIOSurfacePropertiesKey = "IOSurfaceProperties";
static const char *kCMSampleAttachmentKey_NotSync = "NotSync";

struct fake_cf_obj {
	int refcnt;
	int kind; /* 1=num, 2=dict, 3=obj */
	int32_t num_val;
	int32_t dict_pixfmt, dict_w, dict_h, dict_bpr, dict_plane, dict_alloc, dict_ext_b, dict_ext_r;
	_Alignas(16) uint8_t storage[512];
};

static int cf_live;
static struct fake_cf_obj last_pb_attrs;

static CFTypeRef CFRetain(CFTypeRef p) {
	if (!p || p == kCFBooleanTrue || p == (CFTypeRef)&k_false_obj) return p;
	((struct fake_cf_obj *)p)->refcnt++; return p;
}
static void CFRelease(CFTypeRef p) {
	if (!p || p == kCFBooleanTrue || p == (CFTypeRef)&k_false_obj) return;
	struct fake_cf_obj *o = (struct fake_cf_obj *)p;
	assert(o->refcnt > 0);
	if (--o->refcnt == 0) { cf_live--; free(o); }
}
static Boolean CFEqual(CFTypeRef a, CFTypeRef b) { return a && b && strcmp((const char *)a, (const char *)b) == 0; }
static Boolean CFBooleanGetValue(CFBooleanRef b) { return b == kCFBooleanTrue; }
static CFNumberRef CFNumberCreate(CFAllocatorRef a, int t, const void *v) {
	(void)a; (void)t;
	struct fake_cf_obj *o = calloc(1, sizeof(*o));
	o->refcnt = 1; o->kind = 1; o->num_val = *(const int32_t *)v; cf_live++; return o;
}
static CFDictionaryRef CFDictionaryCreate(CFAllocatorRef a, const void **k, const void **v, CFIndex n, const int *kc, const int *vc) {
	(void)a; (void)kc; (void)vc;
	struct fake_cf_obj *o = calloc(1, sizeof(*o));
	o->refcnt = 1; o->kind = 2; cf_live++;
	for (CFIndex i = 0; i < n; i++) {
		const char *key = (const char *)k[i];
		const struct fake_cf_obj *val = (const struct fake_cf_obj *)v[i];
		if (!key || !val) continue;
		if (!strcmp(key, "PixelFormatType")) o->dict_pixfmt = val->num_val;
		else if (!strcmp(key, "Width")) o->dict_w = val->num_val;
		else if (!strcmp(key, "Height")) o->dict_h = val->num_val;
		else if (!strcmp(key, "BytesPerRowAlignment")) o->dict_bpr = val->num_val;
		else if (!strcmp(key, "PlaneAlignment")) o->dict_plane = val->num_val;
		else if (!strcmp(key, "IOSurfaceAllocSize")) o->dict_alloc = val->num_val;
		else if (!strcmp(key, "IOSurfaceProperties")) o->dict_alloc = val->dict_alloc;
		else if (!strcmp(key, "ExtendedPixelsBottom")) o->dict_ext_b = val->num_val;
		else if (!strcmp(key, "ExtendedPixelsRight")) o->dict_ext_r = val->num_val;
	}
	return o;
}
static CFStringRef CFStringCreateWithFormat(CFAllocatorRef a, CFDictionaryRef o, CFStringRef f, ...) {
	(void)a; (void)o; (void)f;
	struct fake_cf_obj *s = calloc(1, sizeof(*s)); s->refcnt = 1; cf_live++; return (CFStringRef)s;
}

struct fake_data { const uint8_t *bytes; size_t len; };
struct fake_fmt { CMVideoCodecType sub; int32_t w, h; struct fake_data cfg; bool container_full_range; };
struct fake_sample { const uint8_t *bytes; size_t len; bool not_sync; };
struct fake_pixbuf { struct fake_cf_obj base; uint8_t y[256 * 128]; uint8_t uv[256 * 64]; };

static const void *CFDictionaryGetValue(CFDictionaryRef d, const void *key) {
	const struct fake_fmt *f = (const struct fake_fmt *)d;
	if (!strcmp((const char *)key, "avcC") || !strcmp((const char *)key, "hvcC") ||
	    !strcmp((const char *)key, "vpcC") || !strcmp((const char *)key, "av1C"))
		return f->cfg.bytes ? &f->cfg : NULL;
	if (!strcmp((const char *)key, "NotSync"))
		return ((const struct fake_sample *)d)->not_sync ? kCFBooleanTrue : (CFBooleanRef)&k_false_obj;
	return NULL;
}
static const uint8_t *CFDataGetBytePtr(CFDataRef d) { return ((const struct fake_data *)d)->bytes; }
static CFIndex CFDataGetLength(CFDataRef d) { return (CFIndex)((const struct fake_data *)d)->len; }
static CFIndex CFArrayGetCount(CFArrayRef a) { return a ? 1 : 0; }
static const void *CFArrayGetValueAtIndex(CFArrayRef a, CFIndex i) { (void)i; return a; }
static CMVideoDimensions CMVideoFormatDescriptionGetDimensions(CMVideoFormatDescriptionRef f) {
	const struct fake_fmt *ff = f; return (CMVideoDimensions){ ff->w, ff->h };
}
static FourCharCode CMFormatDescriptionGetMediaSubType(CMFormatDescriptionRef f) { return ((const struct fake_fmt *)f)->sub; }
static CFTypeRef CMFormatDescriptionGetExtension(CMFormatDescriptionRef f, CFStringRef k) {
	if (k && !strcmp(k, "FullRangeVideo")) return ((const struct fake_fmt *)f)->container_full_range ? kCFBooleanTrue : NULL;
	return f;
}
static CMBlockBufferRef CMSampleBufferGetDataBuffer(CMSampleBufferRef s) { return s; }
static size_t CMBlockBufferGetDataLength(CMBlockBufferRef b) { return ((const struct fake_sample *)b)->len; }
static OSStatus CMBlockBufferGetDataPointer(CMBlockBufferRef b, size_t off, size_t *lat, size_t *tot, char **p) {
	const struct fake_sample *s = b; (void)off; *lat = s->len; *tot = s->len; *p = (char *)(uintptr_t)s->bytes; return 0;
}
static OSStatus CMBlockBufferCopyDataBytes(CMBlockBufferRef b, size_t off, size_t len, void *dst) {
	memcpy(dst, ((const struct fake_sample *)b)->bytes + off, len); return 0;
}
static CFArrayRef CMSampleBufferGetSampleAttachmentsArray(CMSampleBufferRef s, Boolean c) { (void)c; return s; }

static CFTypeID VTVideoDecoderGetClassID(void) { return 77; }
static const void *last_vtable;
static OSStatus CMDerivedObjectCreate(CFAllocatorRef a, const void *vt, CFTypeID cid, CFTypeRef *out) {
	(void)a; (void)cid; last_vtable = vt;
	struct fake_cf_obj *o = calloc(1, sizeof(*o) + 2048); o->refcnt = 1; cf_live++; *out = o; return noErr;
}
static void *CMBaseObjectGetDerivedStorage(CFTypeRef o) { return ((struct fake_cf_obj *)o)->storage; }
static OSStatus VTRegisterVideoDecoderWithInfo(CMVideoCodecType c, CFDictionaryRef i, OSStatus (*cb)(CMVideoCodecType, CFAllocatorRef, CFTypeRef *))
{ (void)c; (void)i; (void)cb; return noErr; }
static OSStatus VTDecoderSessionSetPixelBufferAttributes(VTDecoderSessionRef s, CFDictionaryRef a) {
	(void)s; last_pb_attrs = *(const struct fake_cf_obj *)a; return noErr;
}
static OSStatus VTDecoderSessionCreatePixelBuffer(VTDecoderSessionRef s, VTDecodeFrameRef fr, CVPixelBufferRef *out) {
	(void)s; (void)fr; struct fake_pixbuf *pb = calloc(1, sizeof(*pb)); pb->base.refcnt = 1; cf_live++; *out = pb; return noErr;
}
static CVReturn CVPixelBufferLockBaseAddress(CVPixelBufferRef pb, uint64_t f) { (void)pb; (void)f; return 0; }
static CVReturn CVPixelBufferUnlockBaseAddress(CVPixelBufferRef pb, uint64_t f) { (void)pb; (void)f; return 0; }
static void *CVPixelBufferGetBaseAddressOfPlane(CVPixelBufferRef pb, size_t idx) {
	struct fake_pixbuf *p = pb; return idx == 0 ? p->y : p->uv;
}
static size_t CVPixelBufferGetBytesPerRowOfPlane(CVPixelBufferRef pb, size_t idx) { (void)pb; (void)idx; return 256; }

static int emit_cnt;
static OSStatus emit_st[16];
static VTDecodeInfoFlags emit_fl[16];
static bool emit_img[16];
static OSStatus VTDecoderSessionEmitDecodedFrame(VTDecoderSessionRef s, VTDecodeFrameRef fr, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef img) {
	(void)s; (void)fr;
	emit_st[emit_cnt] = st; emit_fl[emit_cnt] = fl; emit_img[emit_cnt] = (img != NULL); emit_cnt++;
	return noErr;
}

static unsigned hw_opens;
static int sim_open_errno;
static bool sim_return_no_output;
static uint8_t last_bs[65536];
static uint32_t last_bs_len;

static int iris_sys_open(const char *path, int flags) { (void)path; (void)flags; hw_opens++; return 10; }
static int iris_sys_close(int fd) { (void)fd; return 0; }
static int iris_sys_ioctl(int fd, unsigned long cmd, void *arg);

#include "__VT_SOURCE__"

static int iris_sys_ioctl(int fd, unsigned long cmd, void *arg) {
	(void)fd;
	if (cmd == IRIS_IOC_OPEN_SESSION) {
		if (sim_open_errno) { errno = sim_open_errno; return -1; }
		((struct iris_session_params *)arg)->session_id = 1;
		return 0;
	}
	if (cmd == IRIS_IOC_DECODE_FRAME) {
		struct iris_decode_frame *req = arg;
		if (req->input_len > 0 && req->input_len <= sizeof(last_bs)) {
			memcpy(last_bs, (const void *)(uintptr_t)req->input_user_addr, req->input_len);
			last_bs_len = req->input_len;
		}
		req->out_tag = req->in_tag;
		req->flags = sim_return_no_output ? IRIS_FRAME_NO_OUTPUT : IRIS_FRAME_DECODED;
		return 0;
	}
	return 0;
}

/* Minimal bit writer to construct bit-exact H.264/HEVC SPS/avcC/hvcC fixtures. */
struct bw { uint8_t buf[512]; size_t n; unsigned bit; };
static void bw_put(struct bw *w, uint32_t v, unsigned bits) {
	for (unsigned i = bits; i--; ) {
		if (w->bit == 0) w->buf[w->n++] = 0;
		w->buf[w->n - 1] |= (uint8_t)(((v >> i) & 1u) << (7u - w->bit));
		w->bit = (w->bit + 1u) & 7u;
	}
}
static void bw_ue(struct bw *w, uint32_t v) {
	uint32_t code = v + 1u; unsigned len = 0;
	for (uint32_t t = code; t > 1u; t >>= 1) len++;
	bw_put(w, 0, len); bw_put(w, code, len + 1u);
}
static void bw_se(struct bw *w, int32_t v) { bw_ue(w, v > 0 ? (uint32_t)(2 * v - 1) : (uint32_t)(-2 * v)); }
static void bw_end(struct bw *w) { bw_put(w, 1u, 1u); while (w->bit) bw_put(w, 0u, 1u); }

static size_t build_avc_sps(uint8_t *out, uint8_t profile, uint32_t sps_id, uint32_t chroma,
    uint32_t poc_type, uint32_t mbw, uint32_t mbh, bool sar0, bool full_range, bool has_vui) {
	struct bw w = {0};
	out[0] = 0x67;
	bw_put(&w, profile, 8); bw_put(&w, 0, 8); bw_put(&w, 40, 8); bw_ue(&w, sps_id);
	if (profile == 100 || profile == 110 || profile == 122 || profile == 244) {
		bw_ue(&w, chroma); if (chroma == 3) bw_put(&w, 0, 1);
		bw_ue(&w, 0); bw_ue(&w, 0); bw_put(&w, 0, 1); bw_put(&w, 0, 1);
	}
	bw_ue(&w, 0); bw_ue(&w, poc_type);
	if (poc_type == 0) bw_ue(&w, 4);
	else if (poc_type == 1) { bw_put(&w, 0, 1); bw_se(&w, 0); bw_se(&w, 0); bw_ue(&w, 3); bw_se(&w, 2); bw_se(&w, 4); bw_se(&w, 6); }
	bw_ue(&w, 2); bw_put(&w, 0, 1);
	bw_ue(&w, mbw - 1); bw_ue(&w, mbh - 1);
	bw_put(&w, 1, 1); /* frame_mbs_only */
	bw_put(&w, 1, 1); /* direct_8x8 */
	bw_put(&w, 0, 1); /* no crop */
	bw_put(&w, has_vui ? 1 : 0, 1);
	if (has_vui) {
		bw_put(&w, sar0 ? 1 : 0, 1); if (sar0) bw_put(&w, 0, 8);
		bw_put(&w, 0, 1); /* overscan */
		bw_put(&w, 1, 1); bw_put(&w, 5, 3); bw_put(&w, full_range ? 1 : 0, 1); bw_put(&w, 0, 1);
		bw_put(&w, 0, 1); bw_put(&w, 0, 1); bw_put(&w, 0, 1); bw_put(&w, 0, 1); bw_put(&w, 0, 1); bw_put(&w, 0, 1);
	}
	bw_end(&w);
	memcpy(out + 1, w.buf, w.n);
	return 1 + w.n;
}

static size_t build_avcc_2(uint8_t *out, uint8_t hdr_prof, const uint8_t *sps1, size_t s1,
    const uint8_t *sps2, size_t s2, const uint8_t *pps1, size_t p1, const uint8_t *pps2, size_t p2) {
	size_t o = 0;
	out[o++] = 1; out[o++] = hdr_prof; out[o++] = 0; out[o++] = 40; out[o++] = 0xff;
	out[o++] = (uint8_t)(0xe0u | (s2 ? 2u : 1u));
	out[o++] = (uint8_t)(s1 >> 8); out[o++] = (uint8_t)s1; memcpy(out + o, sps1, s1); o += s1;
	if (s2) { out[o++] = (uint8_t)(s2 >> 8); out[o++] = (uint8_t)s2; memcpy(out + o, sps2, s2); o += s2; }
	out[o++] = p2 ? 2u : 1u;
	out[o++] = (uint8_t)(p1 >> 8); out[o++] = (uint8_t)p1; memcpy(out + o, pps1, p1); o += p1;
	if (p2) { out[o++] = (uint8_t)(p2 >> 8); out[o++] = (uint8_t)p2; memcpy(out + o, pps2, p2); o += p2; }
	return o;
}

static size_t build_hevc_sps(uint8_t *out, uint32_t sps_id, uint32_t prof, uint32_t chroma,
    uint32_t depth, uint32_t w, uint32_t h, bool nested, bool sar0, bool full_range, bool def_win, uint32_t dw_r) {
	struct bw b = {0};
	out[0] = (33u << 1); out[1] = 1u;
	bw_put(&b, 0, 4); bw_put(&b, 0, 3); bw_put(&b, nested ? 1 : 0, 1);
	bw_put(&b, 0, 2); bw_put(&b, 0, 1); bw_put(&b, prof, 5);
	bw_put(&b, 0, 32); bw_put(&b, 0, 16); bw_put(&b, 0, 32); bw_put(&b, 120, 8);
	bw_ue(&b, sps_id); bw_ue(&b, chroma); if (chroma == 3) bw_put(&b, 0, 1);
	bw_ue(&b, w); bw_ue(&b, h); bw_put(&b, 0, 1);
	bw_ue(&b, depth - 8); bw_ue(&b, depth - 8); bw_ue(&b, 4);
	bw_put(&b, 1, 1); bw_ue(&b, 3); bw_ue(&b, 0); bw_ue(&b, 0);
	bw_ue(&b, 0); bw_ue(&b, 3); bw_ue(&b, 0); bw_ue(&b, 3); bw_ue(&b, 0); bw_ue(&b, 0);
	bw_put(&b, 0, 1); bw_put(&b, 1, 1); bw_put(&b, 1, 1); bw_put(&b, 0, 1);
	bw_ue(&b, 0); bw_put(&b, 0, 1); bw_put(&b, 1, 1); bw_put(&b, 1, 1);
	bw_put(&b, 1, 1); /* vui */
	bw_put(&b, sar0 ? 1 : 0, 1); if (sar0) bw_put(&b, 0, 8);
	bw_put(&b, 0, 1);
	bw_put(&b, 1, 1); bw_put(&b, 5, 3); bw_put(&b, full_range ? 1 : 0, 1); bw_put(&b, 0, 1);
	bw_put(&b, 0, 1); bw_put(&b, 0, 1); bw_put(&b, 0, 1); bw_put(&b, 0, 1);
	bw_put(&b, def_win ? 1 : 0, 1);
	if (def_win) { bw_ue(&b, 0); bw_ue(&b, dw_r); bw_ue(&b, 0); bw_ue(&b, 0); }
	bw_put(&b, 0, 1); bw_put(&b, 0, 1);
	bw_put(&b, 0, 1);
	bw_end(&b);
	memcpy(out + 2, b.buf, b.n);
	return 2 + b.n;
}

static size_t build_hvcc(uint8_t *out, uint8_t hdr_prof, uint8_t hdr_chroma, uint8_t depth,
    uint8_t byte21, const uint8_t *sps1, size_t s1, const uint8_t *sps2, size_t s2) {
	static const uint8_t vps1[] = { 0x40, 0x01, 0x0c, 0x01 };
	static const uint8_t pps1[] = { 0x44, 0x01, 0xc1, 0x72 };
	memset(out, 0, 23);
	out[0] = 1; out[1] = hdr_prof; out[12] = 120; out[13] = 0xf0;
	out[15] = 0xfc; out[16] = (uint8_t)(0xfcu | hdr_chroma);
	out[17] = (uint8_t)(0xf8u | (depth - 8u)); out[18] = (uint8_t)(0xf8u | (depth - 8u));
	out[21] = byte21; out[22] = 3;
	size_t o = 23;
	out[o++] = 0xa0; out[o++] = 0; out[o++] = 1; out[o++] = 0; out[o++] = sizeof(vps1);
	memcpy(out + o, vps1, sizeof(vps1)); o += sizeof(vps1);
	out[o++] = 0xa1; out[o++] = 0; out[o++] = s2 ? 2 : 1;
	out[o++] = (uint8_t)(s1 >> 8); out[o++] = (uint8_t)s1; memcpy(out + o, sps1, s1); o += s1;
	if (s2) { out[o++] = (uint8_t)(s2 >> 8); out[o++] = (uint8_t)s2; memcpy(out + o, sps2, s2); o += s2; }
	out[o++] = 0xa2; out[o++] = 0; out[o++] = 1; out[o++] = 0; out[o++] = sizeof(pps1);
	memcpy(out + o, pps1, sizeof(pps1)); o += sizeof(pps1);
	return o;
}

int main(void) {
	uintptr_t sess_mem[4] = {1, 2, 3, 4};
	VTDecoderSessionRef sess = sess_mem;

	/* 1. Multi-SPS/PPS avcC, H.264 POC type 1, SAR=0, full-range 420f, aligned IOSurface 854x480 */
	uint8_t sps1[128], sps2[128], avcc[512];
	static const uint8_t pps1[] = { 0x68, 0xce, 0x3c, 0x80 };
	static const uint8_t pps2[] = { 0x68, 0xee, 0x3c, 0x80 };
	size_t s1 = build_avc_sps(sps1, 100, 0, 1, 1 /* POC type 1 */, 54, 30, true /* SAR=0 */, true /* full */, true);
	size_t s2 = build_avc_sps(sps2, 100, 1, 1, 0, 54, 30, true, true, true);
	size_t avcc_len = build_avcc_2(avcc, 100, sps1, s1, sps2, s2, pps1, sizeof(pps1), pps2, sizeof(pps2));

	CFTypeRef dec = NULL;
	assert(iris_decoder_create_instance(kCMVideoCodecType_H264, NULL, &dec) == noErr);
	const struct iris_cm_vtable *vt = last_vtable;
	struct fake_fmt fmt = { .sub = kCMVideoCodecType_H264, .w = 854, .h = 480, .cfg = { avcc, avcc_len } };
	assert(vt->derived_class->start_session(dec, sess, &fmt) == noErr);
	/* Full-range '420f' + aligned 854x480 IOSurface (stride 896, alloc 647168) */
	assert(last_pb_attrs.dict_pixfmt == 0x34323066);
	assert(last_pb_attrs.dict_bpr == 128 && last_pb_attrs.dict_plane == 4096);
	assert(last_pb_attrs.dict_alloc == 647168 && last_pb_attrs.dict_ext_b == 0);
	/* Both SPS and both PPS must be prepended ahead of first frame */
	static const uint8_t idr[] = { 0, 0, 0, 3, 0x65, 0x88, 0x84 };
	struct fake_sample sample = { idr, sizeof(idr), false };
	assert(vt->derived_class->decode_frame(dec, (void *)1, &sample, 0, NULL) == noErr);
	assert(last_bs_len == (4 + s1) + (4 + s2) + (4 + sizeof(pps1)) + (4 + sizeof(pps2)) + 7);
	/* can_accept_format rejects switching full-range -> video-range */
	uint8_t sps_lim[128], avcc_lim[256];
	size_t slim = build_avc_sps(sps_lim, 100, 0, 1, 0, 54, 30, true, false, true);
	size_t alim = build_avcc_2(avcc_lim, 100, sps_lim, slim, NULL, 0, pps1, sizeof(pps1), NULL, 0);
	struct fake_fmt fmt_lim = { .sub = kCMVideoCodecType_H264, .w = 854, .h = 480, .cfg = { avcc_lim, alim } };
	assert(!vt->derived_class->can_accept_format(dec, &fmt_lim));

	/* 2. Refuse 4:2:2 / 4:4:4 / High 10 (explicit AND mislabelled) with ZERO hw opens */
	unsigned opens_before = hw_opens;
	uint8_t bad_sps[128], bad_avcc[256];
	for (unsigned k = 0; k < 4u; k++) {
		uint8_t hprof = (k == 0) ? 122 : (k == 1) ? 244 : (k == 2) ? 110 : 100;
		uint32_t chroma = (k == 0 || k == 3) ? 2 : (k == 1) ? 3 : 1;
		size_t bs = build_avc_sps(bad_sps, hprof, 0, chroma, 0, 40, 30, false, false, false);
		size_t ba = build_avcc_2(bad_avcc, hprof, bad_sps, bs, NULL, 0, pps1, sizeof(pps1), NULL, 0);
		struct fake_fmt bf = { .sub = kCMVideoCodecType_H264, .w = 640, .h = 480, .cfg = { bad_avcc, ba } };
		assert(vt->derived_class->start_session(dec, sess, &bf) == kVTVideoDecoderUnsupportedDataFormatErr);
	}
	assert(hw_opens == opens_before);

	/* 3. Over-budget EBUSY returns kVTVideoDecoderNotAvailableNowErr (-12913) */
	sim_open_errno = EBUSY;
	assert(vt->derived_class->start_session(dec, sess, &fmt) == kVTVideoDecoderNotAvailableNowErr);
	sim_open_errno = 0;

	/* 4. Container FullRangeVideo fallback when VUI has no color signal + 1600x900 aligned attrs */
	uint8_t sps_novui[128], avcc_novui[256];
	size_t snv = build_avc_sps(sps_novui, 100, 0, 1, 0, 100, 57, false, false, false);
	size_t anv = build_avcc_2(avcc_novui, 100, sps_novui, snv, NULL, 0, pps1, sizeof(pps1), NULL, 0);
	struct fake_fmt fmt_1600 = { .sub = kCMVideoCodecType_H264, .w = 1600, .h = 900,
	    .cfg = { avcc_novui, anv }, .container_full_range = true };
	assert(vt->derived_class->start_session(dec, sess, &fmt_1600) == noErr);
	assert(last_pb_attrs.dict_pixfmt == 0x34323066);
	assert(last_pb_attrs.dict_bpr == 128 && last_pb_attrs.dict_ext_b == 28 && last_pb_attrs.dict_alloc == 2318336);
	vt->base_class->invalidate(dec); vt->base_class->finalize(dec); CFRelease(dec);

	/* 5. HEVC: default display window, relaxed temporal metadata (0x0b / 0x03), Main Still, xf20, 4:2:2/4:4:4 refusal */
	assert(iris_decoder_create_instance(kCMVideoCodecType_HEVC, NULL, &dec) == noErr);
	vt = last_vtable;
	uint8_t hs1[256], hs2[256], hvcc[1024];
	/* Main10, nested SPS, SAR=0, full-range, non-zero default display window (dw_r=4), byte21=0x0b (numTL=1, nested=0) */
	size_t hl1 = build_hevc_sps(hs1, 0, 2, 1, 10, 1920, 1080, true, true, true, true, 4);
	size_t hl2 = build_hevc_sps(hs2, 1, 2, 1, 10, 1920, 1080, true, true, true, false, 0);
	size_t hlen = build_hvcc(hvcc, 2, 1, 10, 0x0b, hs1, hl1, hs2, hl2);
	struct fake_fmt hfmt = { .sub = kCMVideoCodecType_HEVC, .w = 1920, .h = 1080, .cfg = { hvcc, hlen } };
	assert(vt->derived_class->start_session(dec, sess, &hfmt) == noErr);
	assert(last_pb_attrs.dict_pixfmt == 0x78663230); /* 'xf20' */
	assert(last_pb_attrs.dict_bpr == 256 && last_pb_attrs.dict_ext_b == 8 && last_pb_attrs.dict_alloc == 6266880);

	/* Main Still Picture (profile 3): 8-bit accepted, 10-bit rejected */
	size_t hstill = build_hevc_sps(hs1, 0, 3, 1, 8, 640, 480, true, true, false, false, 0);
	hlen = build_hvcc(hvcc, 3, 1, 8, 0x03 /* numTL=0 unknown */, hs1, hstill, NULL, 0);
	hfmt = (struct fake_fmt){ .sub = kCMVideoCodecType_HEVC, .w = 640, .h = 480, .cfg = { hvcc, hlen } };
	assert(vt->derived_class->start_session(dec, sess, &hfmt) == noErr);
	assert(last_pb_attrs.dict_pixfmt == 0x34323076 && last_pb_attrs.dict_alloc == 462848);

	/* Refuse HEVC RExt profile 4, mislabelled 4:2:2/4:4:4 SPS, and 10-bit Main Still with ZERO opens */
	opens_before = hw_opens;
	size_t hbad = build_hevc_sps(hs1, 0, 4, 2, 8, 640, 480, true, false, false, false, 0);
	hlen = build_hvcc(hvcc, 4, 2, 8, 0x0f, hs1, hbad, NULL, 0);
	hfmt = (struct fake_fmt){ .sub = kCMVideoCodecType_HEVC, .w = 640, .h = 480, .cfg = { hvcc, hlen } };
	assert(vt->derived_class->start_session(dec, sess, &hfmt) == kVTVideoDecoderUnsupportedDataFormatErr);
	/* Mislabelled: hvcC claims Main 4:2:0, but SPS encodes chroma=2 (4:2:2) and chroma=3 (4:4:4) */
	for (uint32_t ch = 2; ch <= 3; ch++) {
		hbad = build_hevc_sps(hs1, 0, 1, ch, 8, 640, 480, true, false, false, false, 0);
		hlen = build_hvcc(hvcc, 1, 1, 8, 0x0f, hs1, hbad, NULL, 0);
		hfmt = (struct fake_fmt){ .sub = kCMVideoCodecType_HEVC, .w = 640, .h = 480, .cfg = { hvcc, hlen } };
		assert(vt->derived_class->start_session(dec, sess, &hfmt) == kVTVideoDecoderUnsupportedDataFormatErr);
	}
	assert(hw_opens == opens_before);
	vt->base_class->invalidate(dec); vt->base_class->finalize(dec); CFRelease(dec);

	/* 6. VP9: vpcC Profile 0/2, 420f/xf20, superframe + invisible alt-ref, IRIS_FRAME_NO_OUTPUT */
	assert(iris_decoder_create_instance((CMVideoCodecType)'vp09', NULL, &dec) == noErr);
	vt = last_vtable;
	static const uint8_t vpcc_p0_full[12] = { 1, 0, 0, 0, 0, 41, (8 << 4) | 1, 1, 1, 1, 0, 0 };
	struct fake_fmt vfmt = { .sub = (CMVideoCodecType)'vp09', .w = 640, .h = 480, .cfg = { vpcc_p0_full, 12 } };
	assert(vt->derived_class->start_session(dec, sess, &vfmt) == noErr);
	assert(last_pb_attrs.dict_pixfmt == 0x34323066);
	/* VP9 > 36864 MBs (4096x2400) refused */
	struct fake_fmt vbig = { .sub = (CMVideoCodecType)'vp09', .w = 4096, .h = 2400, .cfg = { vpcc_p0_full, 12 } };
	assert(vt->derived_class->start_session(dec, sess, &vbig) == kVTVideoDecoderUnsupportedDataFormatErr);
	/* Standalone invisible alt-ref VP9 inter frame (frame_marker=2, profile=0, show_existing=0, inter=1, show=0) */
	static const uint8_t vp9_noshow[] = { 0x84, 0x00, 0x11, 0x22 };
	bool show = true;
	assert(iris_vp9_parse_au(vp9_noshow, sizeof(vp9_noshow), &show) && !show);
	emit_cnt = 0;
	sim_return_no_output = true;
	struct fake_sample vsamp = { vp9_noshow, sizeof(vp9_noshow), true };
	assert(vt->derived_class->decode_frame(dec, (void *)77, &vsamp, 0, NULL) == noErr);
	assert(emit_cnt == 1 && emit_st[0] == noErr && emit_fl[0] == kVTDecodeInfo_FrameDropped && !emit_img[0]);
	sim_return_no_output = false;
	vt->base_class->invalidate(dec); vt->base_class->finalize(dec); CFRelease(dec);

	/* 7. AV1: av1C level 31 (unconstrained), OBU_TILE_GROUP (4) vs OBU_FRAME (6), configOBUs prepend */
	assert(iris_decoder_create_instance((CMVideoCodecType)'av01', NULL, &dec) == noErr);
	vt = last_vtable;
	/* av1C with level 31 (0x1f), 10-bit 4:2:0 (high_bd=1, sub_x=1, sub_y=1 -> 0x4c), plus minimal seq hdr OBU */
	static const uint8_t av1c_lvl31[] = { 0x81, 0x1f, 0x4c, 0x00, 0x0a, 0x04, 0x00, 0x00, 0x00, 0x00 };
	struct fake_fmt afmt = { .sub = (CMVideoCodecType)'av01', .w = 1920, .h = 1080, .cfg = { av1c_lvl31, sizeof(av1c_lvl31) } };
	assert(vt->derived_class->start_session(dec, sess, &afmt) == noErr);
	assert(last_pb_attrs.dict_pixfmt == 0x78343230); /* 10-bit 'x420' */
	/* OBU_FRAME_HEADER (type 3 -> 0x1a) + OBU_TILE_GROUP (type 4 -> 0x22) must succeed and prepend configOBUs */
	static const uint8_t av1_au[] = { 0x1a, 0x02, 0x10, 0x00, 0x22, 0x02, 0xaa, 0xbb };
	struct fake_sample asamp = { av1_au, sizeof(av1_au), false };
	assert(vt->derived_class->decode_frame(dec, (void *)88, &asamp, 0, NULL) == noErr);
	assert(last_bs_len == 6u + sizeof(av1_au));
	/* Pure OBU_TILE_GROUP without frame header must NOT be misparsed as a frame */
	static const uint8_t av1_tile_only[] = { 0x22, 0x02, 0xaa, 0xbb };
	struct iris_av1_walk aw;
	assert(iris_av1_walk_obus(av1_tile_only, sizeof(av1_tile_only), false, &aw) && !aw.has_frame);
	vt->base_class->invalidate(dec); vt->base_class->finalize(dec); CFRelease(dec);

	assert(cf_live == 0);
	puts("PASS: Iris bitstream compatibility, 4:2:2/4:4:4 refusal, 420f/xf20, VP9/AV1, and aligned IOSurface verified");
	return 0;
}
'''

HFI_VP9_AV1_HARNESS = r'''
#define ANNIBALE_IRIS_HOST_TEST 1
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/ioctl.h>

#define PAGE_SIZE 16384u
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#ifndef __APPLE__
typedef uintptr_t user_addr_t;
#endif

#include "annibale_iris_private.h"

struct iris_controller g_iris;
static unsigned alloc_calls, free_calls;
static uint32_t tx_cursor;
static uint32_t seen_codec_prop, seen_min_out, seen_partial_bufs, seen_comv_bufs, seen_non_comv_bufs;
static uint32_t seen_av1_drap, seen_av1_op_point, seen_pipe_prop;
static bool emit_no_output_prop, emit_noshow_flag, emit_superframe_pair;

static uint32_t get32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void put32(void *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(void *p, uint64_t v) { memcpy(p, &v, 8); }

static void push_rx(const uint8_t *data, size_t len) {
	struct hfi_queue_header *q = (void *)(g_iris.uc_region.kva + 0x158u);
	uint32_t *ring = (void *)(g_iris.uc_region.kva + 0xc81c8u);
	for (size_t i = 0; i < len / 4; i++)
		memcpy(&ring[(q->write_idx + i) % 0x32000u], data + 4 * i, 4);
	q->write_idx = (q->write_idx + len / 4) % 0x32000u;
}

static void reply_cmd(uint32_t sid, uint32_t type, uint32_t id, uint32_t port) {
	uint8_t msg[64] = {0};
	put32(msg, 64); put32(msg + 4, sid); put32(msg + 28, 1);
	put32(msg + 32, 32); put32(msg + 36, type); put32(msg + 40, 1);
	put32(msg + 48, port); put32(msg + 52, id);
	push_rx(msg, sizeof(msg));
}

static void emit_buf_done(uint32_t sid, uint32_t port, uint32_t type, uint32_t idx,
    uint64_t addr, uint32_t sz, uint32_t dlen, uint64_t ts, uint32_t flags, bool with_no_output_prop,
    uint32_t pic_type_prop) {
	uint8_t msg[192] = {0};
	uint32_t npkts = 1u + (with_no_output_prop ? 1u : 0u) + (pic_type_prop ? 1u : 0u);
	uint32_t off = 32u;
	uint8_t *p = msg + off;
	put32(p, 96); put32(p + 4, HFI_CMD_BUFFER); put32(p + 8, 1);
	put32(p + 12, HFI_PAYLOAD_STRUCTURE); put32(p + 16, port);
	put32(p + 32, type); put32(p + 36, idx); put64(p + 40, addr);
	put32(p + 52, sz); put32(p + 60, dlen); put64(p + 64, ts); put32(p + 72, flags);
	off += 96u;
	if (with_no_output_prop) {
		uint8_t *pr = msg + off;
		put32(pr, 32); put32(pr + 4, HFI_PROP_NO_OUTPUT);
		put32(pr + 8, 0); put32(pr + 12, HFI_PAYLOAD_NONE); put32(pr + 16, port);
		off += 32u;
	}
	if (pic_type_prop) {
		uint8_t *pr = msg + off;
		put32(pr, 36); put32(pr + 4, HFI_PROP_PICTURE_TYPE);
		put32(pr + 8, 0); put32(pr + 12, HFI_PAYLOAD_U32); put32(pr + 16, HFI_PORT_RAW);
		put32(pr + 32, pic_type_prop);
		off += 36u;
	}
	put32(msg, off); put32(msg + 4, sid); put32(msg + 28, npkts);
	push_rx(msg, off);
}

static void on_tx_pkt(uint32_t sid, const uint8_t *p) {
	uint32_t type = get32(p + 4), port = get32(p + 16), id = get32(p + 20);
	if (type == HFI_PROP_CODEC) seen_codec_prop = get32(p + 32);
	if (type == HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT) seen_min_out = get32(p + 32);
	if (type == HFI_PROP_AV1_DRAP_CONFIG) seen_av1_drap++;
	if (type == HFI_PROP_AV1_OP_POINT) seen_av1_op_point++;
	if (type == HFI_PROP_PIPE) seen_pipe_prop = get32(p + 32);
	if (type == HFI_CMD_STOP || type == HFI_CMD_CLOSE) reply_cmd(sid, type, id, port);
	if (type == HFI_CMD_BUFFER && get32(p + 12) == HFI_PAYLOAD_STRUCTURE) {
		const uint8_t *b = p + 32;
		uint32_t btype = get32(b);
		if (btype == HFI_BUFFER_PARTIAL) seen_partial_bufs++;
		if (btype == HFI_BUFFER_COMV) seen_comv_bufs++;
		if (btype == HFI_BUFFER_NON_COMV) seen_non_comv_bufs++;
		if (btype == HFI_BUFFER_BITSTREAM) {
			uint64_t ts = 0; memcpy(&ts, b + 32, 8);
			emit_buf_done(sid, HFI_PORT_BITSTREAM, HFI_BUFFER_BITSTREAM, get32(b + 4),
			    get32(b + 8), get32(b + 20), 0, ts, 0, emit_no_output_prop, 0);
			if (emit_noshow_flag) {
				struct iris_session *s = &g_iris.sessions[0];
				if (s->raw_count > 0 && s->raw_state[0] == IRIS_RAW_QUEUED) {
					emit_buf_done(sid, HFI_PORT_RAW, HFI_BUFFER_RAW, 0,
					    s->raw[0].iova, s->raw[0].size, s->raw[0].size, ts, 0, false,
					    HFI_PICTURE_NOSHOW);
				}
				if (emit_superframe_pair && s->raw_count > 1 && s->raw_state[1] == IRIS_RAW_QUEUED) {
					emit_buf_done(sid, HFI_PORT_RAW, HFI_BUFFER_RAW, 1,
					    s->raw[1].iova, s->raw[1].size, s->raw[1].size, ts, 0, false, 0);
				}
			}
		}
	}
}

void iris_cache_clean_inval(const void *address, size_t length) {
	(void)length;
	if (!g_iris.uc_region.kva || address != (void *)(g_iris.uc_region.kva + 0x120u)) return;
	struct hfi_queue_header *q = (void *)address;
	uint32_t *ring = (void *)(g_iris.uc_region.kva + 0x1c8u);
	while (tx_cursor != q->write_idx) {
		uint32_t len = ring[tx_cursor];
		assert(len >= 32 && len <= 1024 && (len % 4) == 0);
		uint8_t msg[1024];
		for (uint32_t i = 0; i < len / 4; i++)
			memcpy(msg + 4 * i, &ring[(tx_cursor + i) % 0x32000u], 4);
		tx_cursor = (tx_cursor + len / 4) % 0x32000u;
		for (uint32_t off = 32; off < len; off += get32(msg + off))
			on_tx_pkt(get32(msg + 4), msg + off);
	}
	q->read_idx = q->write_idx;
}
void iris_sleep_us(uint32_t us) { (void)us; }
uint64_t iris_now_us(void) { return 0; }
bool iris_hw_ensure_ready(void) { return true; }
bool iris_dma_alloc_map(struct iris_dma_buf *buf, uint32_t iova, uint32_t size, bool cached) {
	(void)cached;
	size = (size + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
	assert(size > 0);
	buf->kva = (uintptr_t)calloc(1, size); assert(buf->kva);
	buf->iova = iova; buf->size = size; alloc_calls++;
	return true;
}
bool iris_dma_free_unmap(struct iris_dma_buf *buf) {
	if (!buf->kva) return true;
	free((void *)buf->kva); memset(buf, 0, sizeof(*buf)); free_calls++; return true;
}
static int copyin(user_addr_t src, void *dst, size_t n) { memcpy(dst, (void *)src, n); return 0; }
static int copyout(const void *src, user_addr_t dst, size_t n) { memcpy((void *)dst, src, n); return 0; }

__HFI_SOURCE__

static void check_16_slot_iova_disjoint(void) {
	struct range { uint32_t lo, hi; };
	struct range r[IRIS_MAX_SESSIONS * 4];
	unsigned n = 0;
	for (uint32_t id = 1; id <= IRIS_MAX_SESSIONS; id++) {
		uint32_t b = IRIS_IOVA_BITSTREAM_BASE + (id - 1u) * IRIS_IOVA_BITSTREAM_STRIDE;
		uint32_t in = iris_session_internal_iova(id);
		uint32_t rw = IRIS_IOVA_RAW_BASE + (id - 1u) * IRIS_IOVA_RAW_SESSION_STRIDE;
		uint32_t cv = iris_session_psc_comv_iova(id);
		r[n++] = (struct range){ b, b + IRIS_IOVA_BITSTREAM_STRIDE };
		r[n++] = (struct range){ in, in + IRIS_IOVA_SESSION_STRIDE };
		r[n++] = (struct range){ rw, rw + IRIS_IOVA_RAW_SESSION_STRIDE };
		r[n++] = (struct range){ cv, cv + IRIS_IOVA_PSC_COMV_STRIDE };
	}
	for (unsigned i = 0; i < n; i++) {
		assert(r[i].lo >= IRIS_IOVA_BITSTREAM_BASE && r[i].hi <= 0xe0000000u && r[i].lo < r[i].hi);
		for (unsigned j = i + 1; j < n; j++)
			assert(r[i].hi <= r[j].lo || r[j].hi <= r[i].lo);
	}
}

int main(void) {
	check_16_slot_iova_disjoint();
	g_iris.hw_ready = true;
	g_iris.uc_region.kva = (uintptr_t)calloc(1, 0x300000u);
	g_iris.sfr_region.kva = (uintptr_t)calloc(1, 4096u);
	g_iris.mmio = (uintptr_t)calloc(1, 0xf0000u);
	g_iris.next_header_id = 1; g_iris.next_packet_id = 1; g_iris.next_wire_session_id = 1;

	/* 1. VP9 open + buffer allocation (PARTIAL before DPB, 0 COMV, 0 NON_COMV) + NO_OUTPUT & NOSHOW */
	assert(HFI_PICTURE_NOSHOW == 0x40u);
	struct iris_session *s = &g_iris.sessions[0];
	memset(s, 0, sizeof(*s));
	s->active = true; s->session_id = 1; s->codec_type = IRIS_CODEC_VP9; s->width = 1280; s->height = 720;
	seen_codec_prop = seen_min_out = seen_partial_bufs = seen_comv_bufs = seen_non_comv_bufs = 0;
	seen_av1_drap = seen_av1_op_point = seen_pipe_prop = 0;
	assert(iris_hfi_session_open(s) == 0);
	assert(seen_codec_prop == HFI_CODEC_DECODE_VP9 && seen_min_out == 9u && seen_pipe_prop == 4u);
	assert(seen_comv_bufs == 0 && seen_non_comv_bufs == 0 && seen_partial_bufs == 1);
	assert(s->intern_partial.iova + s->intern_partial.size <= s->intern_dpb.iova);
	assert(s->intern_bin.kva != 0 && s->intern_line.kva != 0 && s->intern_persist.kva != 0);

	/* Test HFI_PROP_NO_OUTPUT -> IRIS_FRAME_NO_OUTPUT with exact out_tag */
	static const uint8_t vp9_pkt[16] = { 0x84, 0x00, 0x11, 0x22 };
	uint8_t dummy_y[64], dummy_uv[64];
	struct iris_decode_frame req = {
		.session_id = 1, .input_user_addr = (user_addr_t)vp9_pkt, .input_len = sizeof(vp9_pkt),
		.out_user_y = (user_addr_t)dummy_y, .out_user_uv = (user_addr_t)dummy_uv,
		.out_stride = 64, .in_tag = 0x1122334455667788ULL,
	};
	emit_no_output_prop = true; emit_noshow_flag = false;
	assert(iris_hfi_decode_frame(s, &req) == 0);
	assert((req.flags & IRIS_FRAME_NO_OUTPUT) != 0 && (req.flags & IRIS_FRAME_DECODED) == 0);
	assert(req.out_tag == 0x1122334455667788ULL);

	/* Test HFI_PICTURE_NOSHOW on RAW port with IRIS_FRAME_EXPECT_NO_OUTPUT -> IRIS_FRAME_NO_OUTPUT */
	s->raw_state[0] = IRIS_RAW_QUEUED;
	s->started_ports |= 1u << HFI_PORT_RAW;
	req.in_tag = 0x99aabbccddeeff00ULL; req.out_tag = 0; req.flags = IRIS_FRAME_EXPECT_NO_OUTPUT;
	emit_no_output_prop = false; emit_noshow_flag = true; emit_superframe_pair = false;
	assert(iris_hfi_decode_frame(s, &req) == 0);
	assert((req.flags & IRIS_FRAME_NO_OUTPUT) != 0 && req.out_tag == 0x99aabbccddeeff00ULL);
	assert(s->last_picture_type == 0);

	/* Test visible multi-frame AU (NOSHOW RAW without IRIS_FRAME_EXPECT_NO_OUTPUT -> NEED_MORE, NOT NO_OUTPUT,
	 * then NOSHOW RAW + visible RAW with same tag -> IRIS_FRAME_DECODED with no_output_tag == 0) */
	req.in_tag = 0x1111222233334444ULL; req.out_tag = 0; req.flags = 0;
	s->raw_state[0] = IRIS_RAW_QUEUED;
	assert(iris_hfi_decode_frame(s, &req) == 0);
	assert((req.flags & IRIS_FRAME_NO_OUTPUT) == 0 && (req.flags & IRIS_FRAME_NEED_MORE) != 0);
	assert(s->no_output_tag == 0 && s->raw_state[0] == IRIS_RAW_QUEUED);

	uint8_t *big_y = calloc(1, 1280 * 720); uint8_t *big_uv = calloc(1, 1280 * 360);
	assert(big_y && big_uv);
	s->raw_state[0] = IRIS_RAW_QUEUED; s->raw_state[1] = IRIS_RAW_QUEUED;
	struct iris_decode_frame sf_req = {
		.session_id = 1, .input_user_addr = (user_addr_t)vp9_pkt, .input_len = sizeof(vp9_pkt),
		.out_user_y = (user_addr_t)big_y, .out_user_uv = (user_addr_t)big_uv,
		.out_stride = 1280, .in_tag = 0x5566778899aabbccULL,
	};
	emit_superframe_pair = true;
	assert(iris_hfi_decode_frame(s, &sf_req) == 0);
	assert((sf_req.flags & IRIS_FRAME_DECODED) != 0 && sf_req.out_tag == 0x5566778899aabbccULL);
	assert(s->no_output_tag == 0);
	emit_noshow_flag = false; emit_superframe_pair = false;
	free(big_y); free(big_uv);

	iris_hfi_session_close(s);
	assert(free_calls == alloc_calls);

	/* 2. AV1 open + buffer allocation (COMV + PARTIAL before DPB, 0 NON_COMV) on slot 16 */
	struct iris_session *s16 = &g_iris.sessions[15];
	memset(s16, 0, sizeof(*s16));
	s16->active = true; s16->session_id = 16; s16->codec_type = IRIS_CODEC_AV1; s16->width = 1920; s16->height = 1080;
	seen_codec_prop = seen_min_out = seen_partial_bufs = seen_comv_bufs = seen_non_comv_bufs = 0;
	seen_av1_drap = seen_av1_op_point = seen_pipe_prop = 0;
	assert(iris_hfi_session_open(s16) == 0);
	assert(seen_codec_prop == HFI_CODEC_DECODE_AV1 && seen_min_out == 11u);
	assert(seen_av1_drap == 1u && seen_av1_op_point == 1u && seen_pipe_prop == 4u);
	assert(seen_comv_bufs == 1 && seen_partial_bufs == 1 && seen_non_comv_bufs == 0);
	assert(s16->intern_partial.kva != 0 && s16->intern_dpb.kva != 0);
	/* intern_partial must precede intern_dpb so DPB/P010 in-place expansion cannot collide. */
	assert(s16->intern_partial.iova + s16->intern_partial.size <= s16->intern_dpb.iova);

	/* AV1 PSC with count=11 (8-bit): no redundant intern_dpb realloc or psc_comv alloc */
	uint32_t dpb_iova_init = s16->intern_dpb.iova;
	unsigned frees_before = free_calls;
	s16->psc_seen = (1u << PSC_RES) | (1u << PSC_CROP_LT) | (1u << PSC_DEPTH) |
	    (1u << PSC_MIN_COUNT) | (1u << PSC_PROFILE) | (1u << PSC_LEVEL) | (1u << PSC_COLOR);
	s16->psc_values[PSC_RES] = (1920u << 16) | 1080u;
	s16->psc_values[PSC_CROP_LT] = 0;
	s16->psc_values[PSC_CROP_RB] = 0;
	s16->psc_values[PSC_DEPTH] = 0x00080008u;
	s16->psc_values[PSC_MIN_COUNT] = 11u;
	assert(iris_start_output(s16) == 0);
	assert(free_calls == frees_before && s16->psc_comv.kva == 0);
	assert(s16->intern_dpb.iova == dpb_iova_init);
	iris_hfi_session_close(s16);
	assert(free_calls == alloc_calls);

	/* 3. AV1 8-bit PSC count=13 DPB expansion & 10-bit P010 reconfiguration stay disjoint from intern_partial */
	for (int mode = 0; mode < 2; mode++) {
		memset(s16, 0, sizeof(*s16));
		s16->active = true; s16->session_id = 16; s16->codec_type = IRIS_CODEC_AV1;
		s16->width = 1280; s16->height = 720;
		assert(iris_hfi_session_open(s16) == 0);
		uint32_t part_end = s16->intern_partial.iova + s16->intern_partial.size;
		uint32_t slot_end = iris_session_internal_iova(16) + IRIS_IOVA_SESSION_STRIDE;
		assert(part_end <= s16->intern_dpb.iova);
		s16->psc_seen = (1u << PSC_RES) | (1u << PSC_CROP_LT) | (1u << PSC_DEPTH) |
		    (1u << PSC_MIN_COUNT) | (1u << PSC_PROFILE) | (1u << PSC_LEVEL) | (1u << PSC_COLOR);
		s16->psc_values[PSC_RES] = (1280u << 16) | 720u;
		s16->psc_values[PSC_CROP_LT] = 0;
		s16->psc_values[PSC_CROP_RB] = 0;
		s16->psc_values[PSC_DEPTH] = mode == 0 ? 0x00080008u : 0x000a000au;
		s16->psc_values[PSC_MIN_COUNT] = mode == 0 ? 13u : 12u;
		assert(iris_start_output(s16) == 0);
		assert(s16->intern_dpb.iova >= part_end);
		assert((uint64_t)s16->intern_dpb.iova + s16->intern_dpb.size <= slot_end);
		if (mode == 1) assert(s16->is_10bit);
		iris_hfi_session_close(s16);
		assert(free_calls == alloc_calls);
	}

	free((void *)g_iris.uc_region.kva); free((void *)g_iris.sfr_region.kva); free((void *)g_iris.mmio);
	puts("PASS: Kernel HFI Gen2 VP9/AV1 open, PARTIAL buffer, NO_OUTPUT/NOSHOW, and 16-slot IOVA verified");
	return 0;
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='iris-erhai-absorb-') as tmp:
        d = Path(tmp)
        # 1. Compile and run kernel budget + 7-OPP test
        iris_c = (IRIS_DIR / 'annibale_iris.c').read_text()
        filtered = '\n'.join(l for l in iris_c.splitlines() if not l.startswith('#include "annibale_iris_private.h"'))
        b_src = d / 'test_budget_opp.c'
        b_src.write_text(BUDGET_OPP_HARNESS.replace('__IRIS_C_BODY__', filtered))
        b_bin = d / 'test_budget_opp'
        subprocess.run([
            'clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
            '-I' + str(ROOT / 'xnu/files/bsd'), '-I' + str(IRIS_DIR),
            str(b_src), '-o', str(b_bin),
        ], check=True)
        res = subprocess.run([str(b_bin)], capture_output=True, text=True)
        if res.returncode != 0:
            raise AssertionError(f'test_budget_opp failed ({res.returncode}):\n{res.stdout}\n{res.stderr}')
        print(res.stdout.strip())

        # 2. Compile and run VT bitstream compatibility + aligned IOSurface test
        vt_code = (VT_DIR / 'videotoolbox_iris.c').read_text()
        vt_hdr = d / 'vt_src.h'
        vt_hdr.write_text(vt_code)
        v_src = d / 'test_vt_compat.c'
        v_src.write_text(VT_COMPAT_HARNESS.replace('__VT_SOURCE__', str(vt_hdr)))
        v_bin = d / 'test_vt_compat'
        subprocess.run([
            'clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-four-char-constants',
            '-Wno-unused-function', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
            '-I' + str(VT_DIR), str(v_src), '-lpthread', '-o', str(v_bin),
        ], check=True)
        res = subprocess.run([str(v_bin)], capture_output=True, text=True)
        if res.returncode != 0:
            raise AssertionError(f'test_vt_compat failed ({res.returncode}):\n{res.stdout}\n{res.stderr}')
        print(res.stdout.strip())

        # 3. Compile and run kernel HFI VP9/AV1 + NO_OUTPUT + 16-slot IOVA test
        hfi_c = (IRIS_DIR / 'annibale_iris_hfi.c').read_text()
        hfi_filtered = '\n'.join(l for l in hfi_c.splitlines() if not l.startswith('#include "annibale_iris_private.h"'))
        h_src = d / 'test_hfi_vp9_av1.c'
        h_src.write_text(HFI_VP9_AV1_HARNESS.replace('__HFI_SOURCE__', hfi_filtered))
        h_bin = d / 'test_hfi_vp9_av1'
        subprocess.run([
            'clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
            '-I' + str(ROOT / 'xnu/files/bsd'), '-I' + str(IRIS_DIR),
            str(h_src), '-o', str(h_bin),
        ], check=True)
        res = subprocess.run([str(h_bin)], capture_output=True, text=True)
        if res.returncode != 0:
            raise AssertionError(f'test_hfi_vp9_av1 failed ({res.returncode}):\n{res.stdout}\n{res.stderr}')
        print(res.stdout.strip())


if __name__ == '__main__':
    main()
