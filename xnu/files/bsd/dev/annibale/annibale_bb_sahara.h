/*
 * The device side of the second-stage Sahara exchange on the sahara channel of Apple's PCIe baseband interface, answered for a
 * modem that lives in this SoC and already runs its own firmware. Portable: no kernel headers and no allocation.
 * iokit/Kernel/AnnibaleBaseband.cpp and the host test tools/tests/test-annibale-bb-bridge.py include it.
 *
 * BBUpdater (libBBUpdaterDynamic, BBUEUR20Programmer) opens sahara after the BHI image push and only reads, waiting for the
 * device Hello for up to 40000 ms. The exchange this header drives, with its source in the 23G90 dyld shared cache:
 *   - command and length are two little-endian u32 at +0/+4 (_ETLSAHCommandReceive, libETLSAHDynamic 0x2a2df1838).
 *   - Hello=1 (len 48: version, supported, status, mode at +8/+12/+16/+20, 24 reserved bytes from +24),
 *     HelloResponse=2 (len 48), ReadData=3 (len 20: image id, offset, length at +8/+12/+16),
 *     EndOfImageTransfer=4 (len 16: image id, status), Done=5 (len 8), DoneResponse=6 (len 12: mode at +8).
 *   - image payload frames carry NO Sahara header; one segment is at most 1 MiB.
 *   - the outer loop (sub_20E1094E4) completes when DoneResponse +8 == 1 (Complete) and logs "All images transferred".
 *   - image id 21 is the boot chain; the first EUR25 list item with +24 == 21 is SequencerRam (BBUEUR25 item list).
 * Sources: docs/analysis/2026-11-30-ro-baseband-sahara.md and 2026-11-30-ro-baseband-itemlist-followup.md.
 *
 * This is the minimal path: request ONE 4096-byte chunk of image id 21, take the bytes, end the image, report Complete. It does
 * not validate image content; the MPSS runs its own firmware, so this only drives BBUpdater's software flow to "All images
 * transferred" so the baseband manager proceeds to QMITransportService::engage. Hello mode 0 (Pending) keeps the exchange on the
 * image-transfer path; Maverick (mode 256, type 165), Command Mode (mode 3) and Memory Debug (mode 2) are not taken, and an
 * unexpected command fails the state machine closed.
 *
 * Two points are NOT proven on the device yet:
 *   1. whether BBUpdater accepts an End of Image Transfer after a single 4096-byte chunk, or requires the whole image. If it
 *      rejects the short transfer, the fallback is to request the image in successive ReadData segments (offset advancing by the
 *      bytes taken, each at most 1 MiB) until the cumulative length reaches the image size, then End. The image size is the
 *      first-stage sendImage length, which the bridge currently drops; recording it gives the segment loop its bound.
 *   2. the stock kernel publishes the sahara interface only at SBL (execenv=1), after the host scans the PBL->SBL migration the
 *      first-stage BHI image push triggers (createSetupInterfaces(execEnv); 2026-11-30-ro-baseband-pci-kernel.md §6/§11). The
 *      bridge used to publish pbl and sahara together at boot, so BBUpdater matched and opened sahara during the PBL stage and
 *      never posted the Hello read (round 1: sahara opens 16, Hello queued 16 unconsumed, in 0 B). The bridge now holds the sahara
 *      interface until the first BHI sendImage advances the exec stage to SBL (bbs_stage_on_image), then registers it; bootstage
 *      on AppleBasebandPCIControl is the IOABPControlClass exec window. The open->read->Hello order is host-tested; the device
 *      round confirms BBUpdater matches the late-published sahara and reads Hello.
 */
#ifndef ANNIBALE_BB_SAHARA_H
#define ANNIBALE_BB_SAHARA_H

#include <stdint.h>

#define BBS_CMD_HELLO           1u
#define BBS_CMD_HELLO_RESP      2u
#define BBS_CMD_READ_DATA       3u
#define BBS_CMD_END_IMAGE       4u
#define BBS_CMD_DONE            5u
#define BBS_CMD_DONE_RESP       6u

#define BBS_IMAGE_ID            21u     /* boot chain; first EUR25 item with this online id is SequencerRam */
#define BBS_CHUNK               4096u   /* one payload chunk, within the 1 MiB protocol cap */
#define BBS_MODE_PENDING        0u
#define BBS_MODE_COMPLETE       1u

/*
 * Exec-stage gate for the sahara publish. Stock AppleBasebandPCIMHIDevice::createSetupInterfaces(abpMAVDeviceExecEnv) creates the
 * sahara interface only at SBL (execenv=1) and the qmux/diag interfaces only at AMSS (execenv=2); the host scans the device state
 * and migrates PBL->SBL->AMSS, terminating and recreating interfaces on each switch. The bridge's modem already runs its firmware,
 * so the first-stage BHI image push (sendImage on pbl) is the simulated PBL->SBL trigger and the completed image transfer is the
 * SBL->AMSS trigger. The sahara interface stays unregistered (unmatchable) until SBL, so BBUpdater cannot open it during PBL.
 * Source: docs/analysis/2026-11-30-ro-baseband-pci-kernel.md §6 (execenv 1=sahara, 2=qmux) and §11 (interface publish).
 */
enum bbs_exec_stage { BBS_EXEC_PBL = 0, BBS_EXEC_SBL = 1, BBS_EXEC_AMSS = 2 };

/* The sahara interface is matchable only from SBL on. */
static inline int
bbs_sahara_published(uint32_t stage)
{
	return stage >= (uint32_t)BBS_EXEC_SBL;
}

/* A first-stage BHI image push moves PBL to SBL; later pushes leave the stage unchanged. */
static inline uint32_t
bbs_stage_on_image(uint32_t stage)
{
	return stage < (uint32_t)BBS_EXEC_SBL ? (uint32_t)BBS_EXEC_SBL : stage;
}

/* The completed image transfer moves SBL to AMSS. */
static inline uint32_t
bbs_stage_on_complete(uint32_t stage)
{
	return stage < (uint32_t)BBS_EXEC_AMSS ? (uint32_t)BBS_EXEC_AMSS : stage;
}

enum bbs_state {
	BBS_IDLE = 0,           /* channel opened, Hello not sent yet */
	BBS_WAIT_HELLO_RESP,    /* Hello sent, waiting for the host HelloResponse */
	BBS_WAIT_PAYLOAD,       /* ReadData sent, taking the payload bytes */
	BBS_WAIT_DONE,          /* End of Image Transfer sent, waiting for the host Done */
	BBS_COMPLETE,           /* DoneResponse(Complete) sent */
	BBS_FAILED
};

struct bbs_dev {
	enum bbs_state state;
	uint32_t image_id, offset, want, got;   /* the current ReadData request and payload progress */
	uint64_t bytes_taken;
};

enum bbs_action { BBS_DROP = 0, BBS_SEND };   /* BBS_SEND: out[0..len) is one device frame for the host */

struct bbs_result {
	enum bbs_action action;
	uint32_t len;
};

static inline uint32_t
bbs_rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline void
bbs_wr32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static inline void
bbs_init(struct bbs_dev *d)
{
	d->state = BBS_IDLE;
	d->image_id = BBS_IMAGE_ID;
	d->offset = 0;
	d->want = 0;
	d->got = 0;
	d->bytes_taken = 0;
}

/* The device Hello. The bridge builds it into its scratch buffer and queues it when the host posts its first read. */
static inline uint32_t
bbs_hello(uint8_t *out, uint32_t room)
{
	if (room < 48u) {
		return 0;
	}
	for (uint32_t i = 0; i < 48u; i++) {
		out[i] = 0;
	}
	bbs_wr32(out + 0, BBS_CMD_HELLO);
	bbs_wr32(out + 4, 48u);
	bbs_wr32(out + 8, 2u);                  /* version */
	bbs_wr32(out + 12, 1u);                 /* supported/min version */
	bbs_wr32(out + 16, 0u);                 /* status */
	bbs_wr32(out + 20, BBS_MODE_PENDING);   /* mode 0: transfer images */
	return 48u;                             /* +24..+47 reserved stay zero */
}

static inline uint32_t
bbs_read_data(uint8_t *out, uint32_t room, uint32_t id, uint32_t off, uint32_t len)
{
	if (room < 20u) {
		return 0;
	}
	bbs_wr32(out + 0, BBS_CMD_READ_DATA);
	bbs_wr32(out + 4, 20u);
	bbs_wr32(out + 8, id);
	bbs_wr32(out + 12, off);
	bbs_wr32(out + 16, len);
	return 20u;
}

static inline uint32_t
bbs_end_image(uint8_t *out, uint32_t room, uint32_t id, uint32_t status)
{
	if (room < 16u) {
		return 0;
	}
	bbs_wr32(out + 0, BBS_CMD_END_IMAGE);
	bbs_wr32(out + 4, 16u);
	bbs_wr32(out + 8, id);
	bbs_wr32(out + 12, status);
	return 16u;
}

static inline uint32_t
bbs_done_resp(uint8_t *out, uint32_t room, uint32_t mode)
{
	if (room < 12u) {
		return 0;
	}
	bbs_wr32(out + 0, BBS_CMD_DONE_RESP);
	bbs_wr32(out + 4, 12u);
	bbs_wr32(out + 8, mode);
	return 12u;
}

/*
 * One host write on the sahara channel: a Sahara command, or raw payload while in BBS_WAIT_PAYLOAD. Produces at most one device
 * frame in out; the bridge queues it with bb_push() and the host's posted read completes with it. Called with the bridge lock.
 */
static inline struct bbs_result
bbs_host_write(struct bbs_dev *d, const uint8_t *data, uint32_t len, uint8_t *out, uint32_t room)
{
	struct bbs_result r = { BBS_DROP, 0 };
	uint32_t cmd, flen;

	if (d->state == BBS_WAIT_PAYLOAD) {
		/* raw image bytes, no Sahara header */
		d->got += len;
		d->bytes_taken += len;
		if (d->got >= d->want) {
			r.len = bbs_end_image(out, room, d->image_id, 0);
			d->state = BBS_WAIT_DONE;
			r.action = r.len != 0 ? BBS_SEND : BBS_DROP;
		}
		return r;   /* more payload expected: nothing to send yet */
	}
	if (len < 8u) {
		d->state = BBS_FAILED;
		return r;
	}
	cmd = bbs_rd32(data);
	flen = bbs_rd32(data + 4);
	if (flen < 8u || flen > len) {
		d->state = BBS_FAILED;
		return r;
	}
	switch (cmd) {
	case BBS_CMD_HELLO_RESP:
		if (d->state != BBS_WAIT_HELLO_RESP) {
			d->state = BBS_FAILED;
			break;
		}
		d->offset = 0;
		d->got = 0;
		d->want = BBS_CHUNK;
		r.len = bbs_read_data(out, room, d->image_id, d->offset, d->want);
		d->state = BBS_WAIT_PAYLOAD;
		r.action = r.len != 0 ? BBS_SEND : BBS_DROP;
		break;
	case BBS_CMD_DONE:
		if (d->state != BBS_WAIT_DONE) {
			d->state = BBS_FAILED;
			break;
		}
		r.len = bbs_done_resp(out, room, BBS_MODE_COMPLETE);
		d->state = BBS_COMPLETE;
		r.action = r.len != 0 ? BBS_SEND : BBS_DROP;
		break;
	default:
		d->state = BBS_FAILED;   /* Maverick, Command Mode, Memory Debug: not taken by this minimal path */
		break;
	}
	return r;
}

#endif /* ANNIBALE_BB_SAHARA_H */
