/*
 * AnnibaleBaseband: the IOKit services of Apple's PCIe baseband (AppleBaseband, AppleBasebandPCIControl, one
 * AppleBasebandPCIInterface per channel, the PDP manager and AppleIPAppender) for CommCenter's baseband manager and BBUpdater,
 * over the MPSS that annibale_modem.c starts in this SoC.
 *
 * What each part answers, with its source in iOS 26.6.2 (23G90): bsd/dev/annibale/annibale_bb_board.h (channels, selectors,
 * BHI registers, the board lines) and bsd/dev/annibale/annibale_bb_qmux.h (QMUX on qmux1/qmux2 to QMI over QRTR). The design
 * and its open questions: docs/analysis/2026-11-29-baseband-commcenter.md in the top-level repository.
 *
 * bb=1 publishes the bridge. modem=3 also starts the physical MPSS worker.
 *
 * Threads. User threads (ABM's) only copy data and queue: answers to the host go to a channel's frame queue, requests for the
 * modem to the transmit queue. The modem's worker thread (annibale_modem.c) owns QRTR: it calls annibale_bb_poll() each cycle,
 * which opens and closes the clients' QRTR ports and sends what is queued, and the router hands it the modem's messages through
 * bb_qrtr_receive(). One IOLock covers the bridge, the queues and the counters; user memory is copied outside it, and
 * asynchronous reads complete on a thread call.
 *
 * Logs carry QMI header fields only (service, message, transaction, length, error), never TLV contents: no ICCID, IMSI, phone
 * number, APN or address reaches the log.
 */
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>

extern "C" {
#include "../../bsd/sys/annibale_qrtr.h"
void annibale_bb_start(void);
void annibale_bb_poll(void);
int annibale_bb_pending(void);
void annibale_bb_modem_reset(void);
void annibale_bb_report(void);
int annibale_bb_sahara_status(char *text, unsigned size);
}

#include "../../bsd/dev/annibale/annibale_bb_board.h"
#include "../../bsd/dev/annibale/annibale_bb_qmux.h"
#include "../../bsd/dev/annibale/annibale_bb_sahara.h"

#define BB_FRAME_MAX            65536u  /* one read or write: a QMUX frame is at most 65536 bytes */
/* Frames waiting for ABM on one channel. At start-up some fifty clients register and their indications arrive faster than
 * ABM reads; a dropped frame is a lost answer, so the queue is deep. */
#define BB_QUEUE                1024u
#define BB_READS                8u      /* asynchronous reads waiting, per channel */
#define BB_TX                   128u    /* QMI requests waiting for the worker thread */
#define BB_TX_TRIES             40u     /* worker cycles a request may wait for a GLINK intent (25 ms each) */
#define BB_SYNC_READ_SECONDS    30u

namespace {
struct bb_frame {
	uint32_t len;
	uint8_t *data;
	int modem_slot;
	uint64_t generation;
};
struct bb_read {
	OSAsyncReference64 reference;
	IOMemoryDescriptor *memory;
	uint32_t len;
	void *owner;                       /* the user client that posted it, for cancel on its close */
};
struct bb_channel {
	bb_frame frames[BB_QUEUE];
	uint32_t head, count;
	bb_read reads[BB_READS];
	uint32_t reads_waiting;
	uint64_t read_epoch;
	uint32_t openers;                  /* clients holding the channel open; stock shares it across pci_client and pci_bh */
	uint32_t peak_openers, sync_reads, reads_completed, start_errors;
	uint32_t opens, frames_in, frames_out, dropped, bytes_in, bytes_out;
	uint32_t reads_posted, rd_notopen, rd_badarg, rd_nores, rd_vm, rd_aborted, start_calls;
};
struct bb_tx {
	uint32_t slot, node, port, len, tries;
	uint8_t cid, service;
	uint64_t generation;
	uint8_t *data;
};
}

static IOLock *bb_lock;
static thread_call_t bb_complete_call;
static int bb_published;
static struct bbq_bridge bb_qmux;
static struct bbb_control bb_board;
static struct bbs_dev bb_sahara;                             /* the sahara device side, one channel */
static void bb_sahara_stage_complete(void);                  /* SBL->AMSS when the image transfer completes */
static void bb_enter_sbl(void);                              /* PBL->SBL on the first BHI image push, publish sahara */
static bb_channel bb_ch[BBB_CHANNEL_COUNT];
static bb_tx bb_txq[BB_TX];
static uint32_t bb_tx_head, bb_tx_count, bb_tx_dropped, bb_polls;
static struct annibale_qrtr_port *bb_port[BBQ_MAX_CLIENTS];    /* the worker thread's alone */
static uint8_t bb_out[BB_FRAME_MAX];                           /* answers built under bb_lock */
static uint32_t bb_private_seen[64], bb_private_count, bb_trace_lines, bb_images, bb_registers_seen;

#define BB_TRACE_BUDGET         4000u

/* ------------------------------------------------------------------ logging (bb_lock held) */

/* The header of one QMI message: service, type, message, transaction, length, and the QMI error of a response. */
static void
bb_trace(const char *dir, uint32_t channel, uint32_t service, uint32_t cid, const uint8_t *sdu, uint32_t n)
{
	uint32_t error = 0, vlen = 0;
	const uint8_t *v;

	if (service == 0 || n < BBQ_SDU_HDR || bb_trace_lines >= BB_TRACE_BUDGET) {
		return;
	}
	bb_trace_lines++;
	if (sdu[0] == BBQ_RESPONSE && (v = bbq_tlv(sdu + BBQ_SDU_HDR, n - BBQ_SDU_HDR, 0x02, &vlen)) != NULL && vlen == 4u) {
		error = bbq_rd16(v + 2);
	}
	IOLog("annibale-bb: qmi %s ch %u svc 0x%x cid %u type %u msg 0x%x txn %u len %u err 0x%x\n", dir, channel, service, cid,
	    sdu[0], bbq_rd16(sdu + 3), bbq_rd16(sdu + 1), n, error);
}

/* ------------------------------------------------------------------ frame queues (bb_lock held) */

static void
bb_push(uint32_t channel, const uint8_t *data, uint32_t len, int modem_slot = -1)
{
	bb_channel *c = &bb_ch[channel];
	uint8_t *copy = len != 0 && len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : NULL;

	if (copy == NULL || c->count == BB_QUEUE) {
		if (copy != NULL) {
			IOFreeData(copy, len);
		}
		if (c->dropped++ < 32u) {
			IOLog("annibale-bb: %s: frame for the host dropped (%s, %u queued, %u bytes)\n", bbb_channels[channel].name,
			    copy != NULL ? "queue full" : "no memory", c->count, len);
		}
		return;
	}
	memcpy(copy, data, len);
	uint64_t generation = modem_slot >= 0 ? bb_qmux.client[modem_slot].generation : 0;
	c->frames[(c->head + c->count++) % BB_QUEUE] = { len, copy, modem_slot, generation };
	c->frames_out++;
	c->bytes_out += len;
	IOLockWakeup(bb_lock, c, false);
	if (c->reads_waiting != 0) {
		thread_call_enter(bb_complete_call);
	}
}

static bb_frame
bb_pop(uint32_t channel)
{
	bb_channel *c = &bb_ch[channel];
	bb_frame f{};

	if (c->count != 0) {
		f = c->frames[c->head];
		c->head = (c->head + 1) % BB_QUEUE;
		c->count--;
	}
	return f;
}

static bool
bb_frame_ready(uint32_t channel)
{
	bb_channel *c = &bb_ch[channel];

	while (c->count != 0) {
		const bb_frame &f = c->frames[c->head];
		if (f.modem_slot < 0 || bbq_queued_client_current(&bb_qmux, (unsigned)f.modem_slot, f.generation)) {
			return true;
		}
		bb_frame stale = bb_pop(channel);
		IOFreeData(stale.data, stale.len);
		c->dropped++;
	}
	return false;
}

static uint32_t
bb_qmux_channel(uint32_t qmux)
{
	return qmux == 0 ? BBB_QMUX1 : BBB_QMUX2;
}

/* ------------------------------------------------------------------ QMUX from the host (bb_lock held) */

static uint64_t
bb_find_server(void *context, uint32_t service, uint32_t *node, uint32_t *port)
{
	(void)context;
	return annibale_qrtr_mpss_server_find(service, node, port);
}

static void
bb_queue_tx(const struct bbq_result &r, const uint8_t *sdu)
{
	uint8_t *copy = static_cast<uint8_t *>(IOMallocData(r.len));

	if (copy == NULL || bb_tx_count == BB_TX) {
		if (copy != NULL) {
			IOFreeData(copy, r.len);
		}
		bb_tx_dropped++;
		return;
	}
	memcpy(copy, sdu, r.len);
	bb_txq[(bb_tx_head + bb_tx_count++) % BB_TX] = {
		(uint32_t)r.slot, r.node, r.port, r.len, 0, r.cid, r.service, bb_qmux.client[r.slot].generation, copy,
	};
}

/* Apple's private services: no message is implemented yet. Each (service, message) is logged once and answered unsupported. */
static void
bb_private(uint32_t channel, const struct bbq_result &r, const uint8_t *sdu)
{
	uint32_t key = (uint32_t)r.service << 16 | r.message, n;
	bool seen = false;

	for (uint32_t i = 0; i < bb_private_count && !seen; i++) {
		seen = bb_private_seen[i] == key;
	}
	if (!seen) {
		if (bb_private_count < 64u) {
			bb_private_seen[bb_private_count++] = key;
		}
		IOLog("annibale-bb: private service 0x%x message 0x%x (%u bytes) answered not supported\n", r.service, r.message, r.len);
	}
	n = bbq_service_message(BBQ_RESPONSE, bbq_rd16(sdu + 1), r.message, r.service, r.cid, BBQ_ERR_NOT_SUPPORTED, NULL, 0,
	    bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
	}
}

static void
bb_host_qmux(uint32_t channel, const uint8_t *data, uint32_t len)
{
	uint32_t qmux = channel == BBB_QMUX1 ? 0u : 1u;
	struct bbq_result r = bbq_host(&bb_qmux, qmux, data, len, bb_out, sizeof(bb_out));

	if (len >= BBQ_HDR) {
		bb_trace("host", qmux + 1u, data[4], data[5], data + BBQ_HDR, len - BBQ_HDR);
	}
	switch (r.action) {
	case BBQ_REPLY:
		if (data[4] == 0 && bb_trace_lines < BB_TRACE_BUDGET) {
			bb_trace_lines++;
			IOLog("annibale-bb: ctl ch %u msg 0x%x service 0x%x cid %u slot %d\n", qmux + 1u, r.message, r.service, r.cid, r.slot);
		}
		bb_push(channel, bb_out, r.len);
		break;
	case BBQ_FORWARD:
		bb_queue_tx(r, data + BBQ_HDR);
		break;
	case BBQ_PRIVATE:
		bb_private(channel, r, data + BBQ_HDR);
		break;
	case BBQ_DROP:
		break;
	}
}

/* The sahara device side: on the first open of an exchange, reset and queue Hello; the host's first posted read completes with it (bb_lock held). */
static void
bb_sahara_open(uint32_t channel)
{
	if (channel != BBB_SAHARA) {
		return;
	}
	/* BBUpdater can reopen after abandoning a transfer with a reply still queued. */
	while (bb_ch[channel].count != 0) {
		bb_frame stale = bb_pop(channel);
		IOFreeData(stale.data, stale.len);
	}
	bbs_init(&bb_sahara);
	uint32_t n = bbs_hello(bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(channel, bb_out, n);
		bb_sahara.state = BBS_WAIT_HELLO_RESP;
	}
}

/* One write from the host on a channel, after its bytes were copied in. */
static bool
bb_host_write(uint32_t channel, const uint8_t *data, uint32_t len)
{
	bb_channel *c = &bb_ch[channel];
	bool completed = false;

	c->frames_in++;
	c->bytes_in += len;
	if (channel == BBB_QMUX1 || channel == BBB_QMUX2) {
		bb_host_qmux(channel, data, len);
		return false;
	}
	if (channel == BBB_SAHARA) {
		enum bbs_state previous = bb_sahara.state;
		struct bbs_result r = bbs_host_write(&bb_sahara, data, len, bb_out, sizeof(bb_out));
		if (r.action == BBS_SEND) {
			bb_push(channel, bb_out, r.len);
		}
		completed = previous != BBS_COMPLETE && bb_sahara.state == BBS_COMPLETE;
	}
	/* The other channels have no device side yet. SAHARA packets start with command and length words; their first writes are logged. */
	if (c->frames_in <= 16u) {
		IOLog("annibale-bb: %s write %u: %u bytes, words 0x%x 0x%x\n", bbb_channels[channel].name, c->frames_in, len,
		    len >= 4 ? (uint32_t)(data[0] | data[1] << 8 | data[2] << 16 | (uint32_t)data[3] << 24) : 0u,
		    len >= 8 ? (uint32_t)(data[4] | data[5] << 8 | data[6] << 16 | (uint32_t)data[7] << 24) : 0u);
	}
	return completed;
}

/* ------------------------------------------------------------------ the modem side (the worker thread) */

static void
bb_qrtr_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	unsigned slot = (unsigned)((uintptr_t)context - 1u);
	const uint8_t *sdu = static_cast<const uint8_t *>(data);
	struct bbq_result r;

	if (length > BB_FRAME_MAX - BBQ_HDR || bb_lock == NULL) {
		return;
	}
	IOLockLock(bb_lock);
	r = bbq_modem(&bb_qmux, slot, node, port, sdu, (uint32_t)length, bb_out, sizeof(bb_out));
	if (r.action == BBQ_REPLY) {
		bb_trace("modem", r.channel + 1u, r.service, r.cid, sdu, (uint32_t)length);
		bb_push(bb_qmux_channel(r.channel), bb_out, r.len, r.slot);
	}
	IOLockUnlock(bb_lock);
}

/* Clients whose server has gone are revoked (bb_lock held). */
static void
bb_check_servers(void)
{
	for (unsigned i = 0; i < BBQ_MAX_CLIENTS; i++) {
		const struct bbq_client *c = &bb_qmux.client[i];
		struct bbq_result r = bbq_revoke_stale(&bb_qmux, i, bb_out, sizeof(bb_out));
		if (r.action == BBQ_REPLY) {
			IOLog("annibale-bb: client %u revoked after service 0x%x at %u:%u changed\n",
			    r.cid, c->service, c->node, c->port);
			bb_push(bb_qmux_channel(r.channel), bb_out, r.len);
		}
	}
}

int
annibale_bb_pending(void)
{
	int pending;

	if (!bb_published) {
		return 0;
	}
	IOLockLock(bb_lock);
	pending = bb_tx_count != 0 || bbq_next_closing(&bb_qmux) >= 0;
	IOLockUnlock(bb_lock);
	return pending;
}

void
annibale_bb_poll(void)
{
	if (!bb_published) {
		return;
	}
	/* Released clients: their ports are closed (the router sends DEL_CLIENT), then the slot is free. */
	for (;;) {
		struct annibale_qrtr_port *port;
		int slot;

		IOLockLock(bb_lock);
		slot = bbq_next_closing(&bb_qmux);
		port = slot >= 0 ? bb_port[slot] : NULL;
		if (slot >= 0) {
			bb_port[slot] = NULL;
		}
		IOLockUnlock(bb_lock);
		if (slot < 0) {
			break;
		}
		if (port != NULL) {
			annibale_qrtr.close(port);
		}
		IOLockLock(bb_lock);
		bbq_slot_free(&bb_qmux, (unsigned)slot);
		IOLockUnlock(bb_lock);
	}
	/* Requests for the modem, in order; one that the link cannot take now waits at the head for the next cycle. */
	for (;;) {
		struct annibale_qrtr_port *port = NULL;
		bool live;
		bb_tx tx;
		int error;

		IOLockLock(bb_lock);
		if (bb_tx_count == 0) {
			IOLockUnlock(bb_lock);
			break;
		}
		tx = bb_txq[bb_tx_head];
		live = bbq_queued_client_current(&bb_qmux, tx.slot, tx.generation);
		port = live ? bb_port[tx.slot] : NULL;
		IOLockUnlock(bb_lock);
		if (live && port == NULL) {
			port = annibale_qrtr.open(bb_qrtr_receive, NULL, (void *)(uintptr_t)(tx.slot + 1u));
			IOLockLock(bb_lock);
			bb_port[tx.slot] = port;
			IOLockUnlock(bb_lock);
		}
		error = !live ? 0 : port == NULL ? ENOSPC : annibale_qrtr.send(port, tx.node, tx.port, tx.data, tx.len);
		IOLockLock(bb_lock);
		if (error != 0 && error != ENOSPC && ++bb_txq[bb_tx_head].tries < BB_TX_TRIES) {
			IOLockUnlock(bb_lock);
			break;
		}
		if (error != 0) {
			bb_tx_dropped++;
			IOLog("annibale-bb: request svc 0x%x for %u:%u not sent (error %d)\n", tx.service, tx.node, tx.port, error);
		} else if (live) {
			bb_trace("modem-tx", bb_qmux.client[tx.slot].channel + 1u, tx.service, tx.cid, tx.data, tx.len);
		}
		bb_tx_head = (bb_tx_head + 1) % BB_TX;
		bb_tx_count--;
		IOLockUnlock(bb_lock);
		IOFreeData(tx.data, tx.len);
	}
	IOLockLock(bb_lock);
	if ((++bb_polls & 7u) == 0) {
		bb_check_servers();
	}
	IOLockUnlock(bb_lock);
}

/* The MPSS has stopped or restarted: every client is released and ABM is told with CTL Sync on both channels. */
void
annibale_bb_modem_reset(void)
{
	uint32_t n;

	if (!bb_published) {
		return;
	}
	IOLockLock(bb_lock);
	n = bbq_restart(&bb_qmux, bb_out, sizeof(bb_out));
	if (n != 0) {
		bb_push(BBB_QMUX1, bb_out, n);
		bb_push(BBB_QMUX2, bb_out, n);
	}
	IOLockUnlock(bb_lock);
	IOLog("annibale-bb: modem restarted, QMUX clients released\n");
}

void
annibale_bb_report(void)
{
	uint32_t clients = 0;

	if (!bb_published) {
		return;
	}
	IOLockLock(bb_lock);
	for (unsigned i = 0; i < BBQ_MAX_CLIENTS; i++) {
		clients += bb_qmux.client[i].state == BBQ_OPEN;
	}
	IOLog("annibale-bb: %u clients, dropped %u/%u, ctl accepted %u (last 0x%x), private %u, board calls %u (%u unsupported, last %u, "
	    "selectors 0x%llx), images %u\n", clients, bb_qmux.dropped, bb_tx_dropped, bb_qmux.ctl_accepted, bb_qmux.last_ctl,
	    bb_qmux.private_requests, bb_board.calls, bb_board.unsupported, bb_board.last_unsupported,
	    (unsigned long long)bb_board.unsupported_seen, bb_images);
	for (unsigned c = 0; c < BBB_CHANNEL_COUNT; c++) {
		const bb_channel *ch = &bb_ch[c];
		if (ch->opens != 0) {
			IOLog("annibale-bb: %s: opens %u, openers %u, in %u/%u B, out %u/%u B, dropped %u, queued %u, reads %u\n", bbb_channels[c].name,
			    ch->opens, ch->openers, ch->frames_in, ch->bytes_in, ch->frames_out, ch->bytes_out, ch->dropped, ch->count, ch->reads_waiting);
			IOLog("annibale-bb: %s: read posted %u, rej notopen %u badarg %u nores %u vm %u aborted %u, start %u\n", bbb_channels[c].name,
			    ch->reads_posted, ch->rd_notopen, ch->rd_badarg, ch->rd_nores, ch->rd_vm, ch->rd_aborted, ch->start_calls);
		}
	}
	IOLockUnlock(bb_lock);
}

/* ------------------------------------------------------------------ asynchronous completions */

/* IOUserClient::sendAsyncResult64 is a protected static; the user client classes forward to it through this one. */
class AnnibaleBBAsync : public IOUserClient
{
	OSDeclareDefaultStructors(AnnibaleBBAsync);
public:
	static IOReturn
	send(OSAsyncReference64 reference, IOReturn result, io_user_reference_t *args, UInt32 count)
	{
		return sendAsyncResult64(reference, result, args, count);
	}
};
OSDefineMetaClassAndStructors(AnnibaleBBAsync, IOUserClient);

static void
bb_copy_reference(OSAsyncReference64 to, const IOExternalMethodArguments *args)
{
	uint32_t n = args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count;

	memset(to, 0, sizeof(OSAsyncReference64));
	memcpy(to, args->asyncReference, n * sizeof(io_user_reference_t));
}

static bool
bb_is_async(const IOExternalMethodArguments *args)
{
	return args->asyncWakePort != MACH_PORT_NULL && args->asyncReference != NULL;
}

static IOReturn
bb_reply(const IOExternalMethodArguments *args, IOReturn result, uint32_t count, uint64_t a = 0, uint64_t b = 0)
{
	io_user_reference_t values[2] = { a, b };
	OSAsyncReference64 reference;

	bb_copy_reference(reference, args);
	return AnnibaleBBAsync::send(reference, result, values, count);
}

static bool
bb_finish_read(bb_read *read, IOReturn result, const uint8_t *data, uint32_t len)
{
	io_user_reference_t args[1] = { 0 };

	if (data != NULL && read->memory != NULL) {
		uint32_t n = len < read->len ? len : read->len;
		args[0] = read->memory->writeBytes(0, data, n);
		if (len > read->len) {
			result = kIOReturnOverrun;
		}
	}
	if (read->memory != NULL) {
		read->memory->complete();
		read->memory->release();
		read->memory = NULL;
	}
	IOReturn sent = AnnibaleBBAsync::send(read->reference, result, args, 1);
	/* The accepted read still owns the wake-port right after sending its completion. */
	IOUserClient::releaseAsyncReference64(read->reference);
	return sent == kIOReturnSuccess && result == kIOReturnSuccess && args[0] == len;
}

static void
bb_complete(thread_call_param_t, thread_call_param_t)
{
	for (;;) {
		bb_read read;
		bb_frame frame{};
		bb_channel *channel = NULL;

		IOLockLock(bb_lock);
		for (uint32_t c = 0; c < BBB_CHANNEL_COUNT; c++) {
			bb_channel *ch = &bb_ch[c];
			if (ch->reads_waiting == 0 || !bb_frame_ready(c)) {
				continue;
			}
			read = ch->reads[0];
			memmove(&ch->reads[0], &ch->reads[1], (--ch->reads_waiting) * sizeof(ch->reads[0]));
			frame = bb_pop(c);
			channel = ch;
			break;
		}
		IOLockUnlock(bb_lock);
		if (channel == NULL) {
			return;
		}
		if (bb_finish_read(&read, kIOReturnSuccess, frame.data, frame.len) && channel == &bb_ch[BBB_SAHARA]) {
			IOLockLock(bb_lock);
			channel->reads_completed++;
			IOLockUnlock(bb_lock);
		}
		IOFreeData(frame.data, frame.len);
	}
}

/* Detach the waiting reads owned by uc (every read when uc is NULL) into ended; bb_lock held. */
static uint32_t
bb_detach_reads(bb_channel *ch, void *uc, bb_read *ended)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < ch->reads_waiting;) {
		if (uc == NULL || ch->reads[i].owner == uc) {
			ended[n++] = ch->reads[i];
			memmove(&ch->reads[i], &ch->reads[i + 1], (ch->reads_waiting - i - 1) * sizeof(ch->reads[0]));
			ch->reads_waiting--;
		} else {
			i++;
		}
	}
	return n;
}

/* ------------------------------------------------------------------ user memory */

static uint8_t *
bb_copy_in(task_t task, mach_vm_address_t address, uint32_t len)
{
	IOMemoryDescriptor *memory;
	uint8_t *copy;
	bool ok;

	if (len == 0 || len > BB_FRAME_MAX) {
		return NULL;
	}
	memory = IOMemoryDescriptor::withAddressRange(address, len, kIODirectionOut, task);
	copy = static_cast<uint8_t *>(IOMallocData(len));
	ok = memory != NULL && copy != NULL && memory->prepare() == kIOReturnSuccess;
	if (ok) {
		ok = memory->readBytes(0, copy, len) == len;
		memory->complete();
	}
	OSSafeReleaseNULL(memory);
	if (!ok && copy != NULL) {
		IOFreeData(copy, len);
		copy = NULL;
	}
	return copy;
}

/* The bytes of a synchronous write: inline structure input, or a descriptor for a large one. */
static uint8_t *
bb_copy_struct(const IOExternalMethodArguments *args, uint32_t *len)
{
	uint8_t *copy = NULL;

	*len = 0;
	if (args->structureInputDescriptor != NULL) {
		IOMemoryDescriptor *memory = args->structureInputDescriptor;
		bool ok;

		*len = (uint32_t)memory->getLength();
		copy = *len != 0 && *len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(*len)) : NULL;
		ok = copy != NULL && memory->prepare() == kIOReturnSuccess;
		if (ok) {
			ok = memory->readBytes(0, copy, *len) == *len;
			memory->complete();
		}
		if (!ok && copy != NULL) {
			IOFreeData(copy, *len);
			copy = NULL;
		}
	} else if (args->structureInput != NULL && args->structureInputSize != 0 && args->structureInputSize <= BB_FRAME_MAX) {
		*len = args->structureInputSize;
		copy = static_cast<uint8_t *>(IOMallocData(*len));
		if (copy != NULL) {
			memcpy(copy, args->structureInput, *len);
		}
	}
	return copy;
}

/* `data` into the caller's structure output; kIOReturnOverrun when it held less. */
static IOReturn
bb_copy_out(IOExternalMethodArguments *args, const uint8_t *data, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor *memory = args->structureOutputDescriptor;
		uint32_t room = (uint32_t)memory->getLength(), n = len < room ? len : room;

		if (memory->prepare() != kIOReturnSuccess) {
			return kIOReturnVMError;
		}
		memory->writeBytes(0, data, n);
		memory->complete();
		args->structureOutputDescriptorSize = n;
		return len > room ? kIOReturnOverrun : kIOReturnSuccess;
	}
	if (args->structureOutput != NULL) {
		uint32_t n = len < args->structureOutputSize ? len : args->structureOutputSize;

		memcpy(args->structureOutput, data, n);
		args->structureOutputSize = n;
		return len > n ? kIOReturnOverrun : kIOReturnSuccess;
	}
	return kIOReturnBadArgument;
}

#include "AnnibaleBasebandClients.inc"

int
annibale_bb_sahara_status(char *text, unsigned size)
{
	if (!bb_published) {
		return -1;
	}
	IOLockLock(bb_lock);
	const bb_channel *ch = &bb_ch[BBB_SAHARA];
	int n = snprintf(text, size, "stage=%u state=%u opens=%u openers=%u peak_openers=%u "
	    "starts=%u start_errors=%u async_reads=%u sync_reads=%u completed=%u waiting=%u "
	    "queued=%u rx_frames=%u rx_bytes=%u tx_frames=%u tx_bytes=%u dropped=%u read_errors=%u",
	    bb_exec_stage, (unsigned)bb_sahara.state, ch->opens, ch->openers, ch->peak_openers,
	    ch->start_calls, ch->start_errors, ch->reads_posted, ch->sync_reads, ch->reads_completed, ch->reads_waiting,
	    ch->count, ch->frames_in, ch->bytes_in, ch->frames_out, ch->bytes_out, ch->dropped,
	    ch->rd_notopen + ch->rd_badarg + ch->rd_nores + ch->rd_vm + ch->rd_aborted);
	IOLockUnlock(bb_lock);
	return n;
}
