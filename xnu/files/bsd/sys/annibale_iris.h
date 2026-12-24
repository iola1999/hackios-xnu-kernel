/*
 * Public ioctl ABI for SM8750 Iris VPU v3.5 (/dev/annibale-iris).
 */
#ifndef _SYS_ANNIBALE_IRIS_H_
#define _SYS_ANNIBALE_IRIS_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define IRIS_ABI_VERSION        1u

#define IRIS_CODEC_H264         1u      /* 'avc1' */
#define IRIS_CODEC_HEVC         2u      /* 'hvc1' / 'hev1' */
#define IRIS_CODEC_VP9          3u      /* 'vp09' */
#define IRIS_CODEC_AV1          4u      /* 'av01' */

#define IRIS_CODEC_MASK_H264    (1u << IRIS_CODEC_H264)
#define IRIS_CODEC_MASK_HEVC    (1u << IRIS_CODEC_HEVC)
#define IRIS_CODEC_MASK_VP9     (1u << IRIS_CODEC_VP9)
#define IRIS_CODEC_MASK_AV1     (1u << IRIS_CODEC_AV1)

#define IRIS_INFO_DEV_PRESENT   0x01u
#define IRIS_INFO_FW_PRESENT    0x02u
#define IRIS_INFO_HW_READY      0x04u

#define IRIS_FRAME_DECODED      0x01u
#define IRIS_FRAME_CORRUPT      0x02u    /* Damaged returned out_tag; output planes are untouched. */
#define IRIS_FRAME_NEED_MORE    0x04u
#define IRIS_FRAME_DRAIN        0x08u
#define IRIS_FRAME_POLL         0x10u
#define IRIS_FRAME_NO_OUTPUT    0x20u    /* Out: invisible alt-ref / no-output frame; out_tag retired without image. */
#define IRIS_FRAME_EXPECT_NO_OUTPUT 0x40u /* In: caller verified VP9/AV1 AU has only invisible frames (show_frame==0). */

struct iris_device_info {
	uint32_t version;
	uint32_t flags;
	uint32_t codecs_mask;
	uint32_t max_width;
	uint32_t max_height;
	uint32_t fw_size;
};

struct iris_session_params {
	uint32_t codec_type;    /* IRIS_CODEC_* */
	uint32_t width;
	uint32_t height;
	uint32_t session_id;    /* Out: 1..IRIS_MAX_SESSIONS */
};

struct iris_decode_frame {
	uint32_t session_id;
	uint32_t input_len;
	uint64_t input_user_addr;
	uint64_t in_tag;        /* In: opaque caller frame tag echoed into HFI timestamp */
	uint64_t out_tag;       /* Out: caller frame tag from emitted HFI_BUFFER_RAW */
	uint64_t out_user_y;    /* Userland CVPixelBuffer plane 0 (Y) */
	uint64_t out_user_uv;   /* Userland CVPixelBuffer plane 1 (UV) */
	uint32_t out_stride;    /* In: userland destination bytesPerRow; Out: active row stride */
	uint32_t flags;         /* In: DRAIN / POLL; Out: DECODED / CORRUPT / NEED_MORE (mutually exclusive). */
};

#define IRIS_IOC_OPEN_SESSION   _IOWR('V', 1, struct iris_session_params)
#define IRIS_IOC_DECODE_FRAME   _IOWR('V', 2, struct iris_decode_frame)
#define IRIS_IOC_CLOSE_SESSION  _IOW('V', 3, uint32_t)
#define IRIS_IOC_GET_INFO       _IOR('V', 4, struct iris_device_info)
#define IRIS_IOC_FLUSH_SESSION  _IOW('V', 5, uint32_t)

/* Low-latency AVC: one NV12 frame in, one Annex B access unit out. */
#define IRIS_MIN_DIM 64
#define IRIS_MAX_BITSTREAM_BYTES (4u * 1024u * 1024u)
#define IRIS_AVC_MAX_PIXELS (1920 * 1080)
#define IRIS_AVC_MIN_BITRATE 64000
#define IRIS_AVC_MAX_INTERVAL 600

struct iris_encoder_params {
	struct iris_session_params session;
	uint32_t bitrate;
	uint32_t fps;
	uint32_t key_interval;
};

#define IRIS_ENCODE_FORCE_IDR 1u
struct iris_encode_frame {
	uint32_t session_id;
	uint32_t flags;
	uint64_t y;
	uint64_t uv;
	uint32_t y_stride;
	uint32_t uv_stride;
	uint64_t output;
	uint32_t capacity;
	uint32_t bytes;
};

#define IRIS_IOC_OPEN_ENCODER   _IOWR('V', 6, struct iris_encoder_params)
#define IRIS_IOC_ENCODE_FRAME   _IOWR('V', 7, struct iris_encode_frame)

#ifdef KERNEL
void annibale_iris_init(void);
#endif

#endif /* _SYS_ANNIBALE_IRIS_H_ */
