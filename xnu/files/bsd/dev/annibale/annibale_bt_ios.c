/*
 * Bluetooth for iOS 26 (boot-arg bt=4): the Skywalk kernel-pipe nexus and kernel control socket
 * com.apple.uart.sk.bluetooth, the character devices /dev/uart.bluetooth, /dev/cu.bluetooth and
 * /dev/bt_h4, the readiness sysctl kern.annibale.bt_ready, and the H4 pump over SE14.
 *
 * bluetoothd's POSIX H4 transport looks up the IOKit service "bluetooth" (AnnibaleBT.cpp) for its
 * BSD Name and 6-byte local-mac-address, connects the kernel control socket com.apple.uart.sk.bluetooth,
 * reads the 16-byte Skywalk nexus UUID from socket option 0x5412, and opens a Skywalk channel on that
 * nexus. Both the control socket connect and /dev/uart.bluetooth open wait up to 40 s for the kernel's
 * WCN7850 firmware download and HCI Reset (annibale_bt_hci.c) to finish before serving H4 packets.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <skywalk/os_skywalk_private.h>
#include <skywalk/nexus/kpipe/nx_kernel_pipe.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/select.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/ttycom.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include <os/atomic_private.h>
#include "annibale_bt_private.h"

extern void AnnibaleBTStart(const char *bsdname, const uint8_t *address);
extern void AnnibaleBTSetAddress(const uint8_t *address);

SYSCTL_DECL(_kern_annibale);

/* One complete H4 ACL frame can carry 65535 payload bytes and a five-byte header. */
#define BT_RING                 (128u << 10)
#define IBS_WAKE_ACK            0xfc
#define IBS_WAKE_IND            0xfd
#define IBS_SLEEP_IND           0xfe

static uint8_t *bt_ring;
/* [out, in) is readable; [in, staged) is the controller's unfinished H4 frame. */
static uint32_t bt_ring_in, bt_ring_out, bt_ring_staged;
static lck_mtx_t *bt_ring_lock;
static struct selinfo bt_sel;
static int bt_serving;
static int bt_ended;                    /* the bring-up thread finished without serving: nothing will come */
static bool bt_ibs_asleep;
static volatile uint32_t bt_irq_event;

/* Protected by bt_ring_lock. HCI Command Complete carries only the opcode. */
enum bt_baud_owner { BAUD_IDLE, BAUD_WAITING, BAUD_LATE };
static enum bt_baud_owner bt_baud_owner;
static int bt_baud_status;
static bool bt_baud_skip_partial;

SYSCTL_INT(_kern_annibale, OID_AUTO, bt_ready, CTLFLAG_RD | CTLFLAG_LOCKED, &bt_serving, 0,
    "whether the WCN7850 Bluetooth firmware and reset are ready");
SYSCTL_INT(_kern_annibale, OID_AUTO, bt_ended, CTLFLAG_RD | CTLFLAG_LOCKED, &bt_ended, 0,
    "whether Bluetooth bring-up ended without serving");

static void
ms(uint32_t n)
{
	delay_for_interval(n, NSEC_PER_MSEC);
}

static uint32_t
bt_ring_used(void)
{
	return bt_ring_in - bt_ring_out;
}

static void
bt_finish_wire_frame(void)
{
	uint32_t start = bt_ring_in, n = bt_ring_staged - start;
	static const uint8_t supported[] = { 0x04, 0x0e, 0x44, 0x01, 0x02, 0x10, 0x00 };

	/* The local responder supplies Read/Write Default Erroneous Data Reporting.
	 * Advertise them in the controller's supported-command event only. */
	if (n == 3 + 0x44) {
		unsigned i = 0;
		while (i < sizeof(supported) && bt_ring[(start + i) % BT_RING] == supported[i]) {
			i++;
		}
		if (i == sizeof(supported)) {
			bt_ring[(start + sizeof(supported) + 18) % BT_RING] |= 0x0c;
		}
	}
	/* Frame diagnostics use H4 headers, never bytes from an ACL payload. */
	static uint32_t said_refused, said_adv, said_acl;
	uint8_t p[7];
	if (n >= sizeof(p)) {
		for (unsigned i = 0; i < sizeof(p); i++) {
			p[i] = bt_ring[(start + i) % BT_RING];
		}
		if (!bt_baud_skip_partial && n == 7 && p[0] == 4 && p[2] == 4) {
			int status = -1;
			if (p[1] == 0x0e && p[4] == 0x48 && p[5] == 0xfc) {
				status = p[6];
			} else if (p[1] == 0x0f && p[3] != 0 && p[5] == 0x48 && p[6] == 0xfc) {
				status = p[3];
			}
			if (status >= 0 && bt_baud_owner == BAUD_LATE) {
				bt_baud_owner = BAUD_IDLE;
			} else if (status >= 0 && bt_baud_owner == BAUD_WAITING && bt_baud_status < 0) {
				bt_baud_status = status;
			}
		}
		if (p[0] == 4 && p[1] == 0x0e && p[6] != 0 && said_refused++ < 40) {
			bt_say("bt: the chip refuses command %#06x: status %#x\n", p[4] | p[5] << 8, p[6]);
		} else if (p[0] == 4 && p[1] == 0x0f && p[3] != 0 && said_refused++ < 40) {
			bt_say("bt: the chip refuses command %#06x (status event): %#x\n", p[5] | p[6] << 8, p[3]);
		} else if (p[0] == 4 && p[1] == 0x3e && p[3] == 2 && said_adv++ < 8) {
			bt_say("bt: LE advertising report to bluetoothd (%u bytes)\n", p[2]);
		} else if (p[0] == 4 && p[1] == 0x3e && (p[3] == 1 || p[3] == 0x0a) && p[4] == 0) {
			bt_say("bt: LE connection established with peripheral (subevent %#x, handle %#x)\n",
			    p[3], p[5] | p[6] << 8);
		} else if (p[0] == 2 && said_acl++ < 20) {
			bt_say("bt: ACL data packet (handle %#x, length %u)\n", (p[1] | p[2] << 8) & 0xfff, p[3] | p[4] << 8);
		}
	}
	bt_baud_skip_partial = false;
	bt_ring_in = bt_ring_staged;
}

/* Called with the ring lock. A complete local event can precede an incomplete wire
 * frame, even when the header or payload of that frame straddles the ring end. */
static int
bt_insert_reply(const uint8_t *reply, uint32_t length)
{
	uint32_t staged = bt_ring_staged - bt_ring_in;

	if (BT_RING - (bt_ring_staged - bt_ring_out) < length) {
		return -ENOBUFS;
	}
	for (uint32_t i = staged; i != 0; i--) {
		uint32_t pos = bt_ring_in + i - 1;
		bt_ring[(pos + length) % BT_RING] = bt_ring[pos % BT_RING];
	}
	for (uint32_t i = 0; i < length; i++) {
		bt_ring[(bt_ring_in + i) % BT_RING] = reply[i];
	}
	bt_ring_in += length;
	bt_ring_staged += length;
	return 1;
}

/*
 * Move bytes from SE14's receive buffer into bt_ring under bt_ring_lock, tracking H4 packet boundaries
 * so single-byte Qualcomm In-Band Sleep indicators (0xfc/0xfd/0xfe) or line noise between packets are
 * handled here and never corrupt bluetoothd's H4 stream.
 */
static void
bt_ring_fill(void)
{
	static uint8_t h4_type;
	static uint32_t h4_hdr_pos, h4_rem, h4_len_lo;
	static uint32_t ibs_said;
	uint32_t have = 0;
	const uint8_t *rx;
	bool send_wake_ack = false;

	(void)annibale_bt_uart_poll();
	rx = annibale_bt_uart_rx(&have);
	uint32_t consumed = 0;
	while (consumed < have && bt_ring_staged - bt_ring_out < BT_RING) {
		uint8_t b = rx[consumed++];

		if (h4_rem != 0) {
			bt_ring[bt_ring_staged++ % BT_RING] = b;
			if (--h4_rem == 0) {
				bt_finish_wire_frame();
			}
			continue;
		}
		if (h4_type != 0) {
			bt_ring[bt_ring_staged++ % BT_RING] = b;
			h4_hdr_pos++;
			if (h4_type == 0x04 && h4_hdr_pos == 2) {
				h4_rem = b;
				h4_type = 0;
			} else if (h4_type == 0x02 && h4_hdr_pos == 3) {
				h4_len_lo = b;
			} else if (h4_type == 0x02 && h4_hdr_pos == 4) {
				h4_rem = h4_len_lo | ((uint32_t)b << 8);
				h4_type = 0;
			} else if (h4_type == 0x03 && h4_hdr_pos == 3) {
				h4_rem = b;
				h4_type = 0;
			}
			if (h4_type == 0 && h4_rem == 0) {
				bt_finish_wire_frame();
			}
			continue;
		}
		if (b == IBS_WAKE_IND) {
			bt_ibs_asleep = false;
			send_wake_ack = true;
			if (ibs_said++ < 8) {
				bt_say("bt: chip sent IBS wake (0xfd); replying 0xfc\n");
			}
			continue;
		}
		if (b == IBS_SLEEP_IND) {
			bt_ibs_asleep = true;
			if (ibs_said++ < 8) {
				bt_say("bt: chip sent IBS sleep (0xfe)\n");
			}
			continue;
		}
		if (b == IBS_WAKE_ACK) {
			bt_ibs_asleep = false;
			continue;
		}
		if (b == 0x04 || b == 0x02 || b == 0x03) {
			bt_ring[bt_ring_staged++ % BT_RING] = b;
			h4_type = b;
			h4_hdr_pos = 0;
			continue;
		}
		if (ibs_said++ < 8) {
			bt_say("bt: dropped non-H4 byte %#04x at packet boundary\n", b);
		}
	}
	if (consumed != 0) {
		annibale_bt_uart_take(consumed);
	}
	if (send_wake_ack) {
		uint8_t ack = IBS_WAKE_ACK;

		(void)annibale_bt_uart_write(&ack, 1);
	}
}

static void
bt_wake_locked(void)
{
	if (bt_ibs_asleep) {
		uint8_t wake = IBS_WAKE_IND;

		bt_ibs_asleep = false;
		(void)annibale_bt_uart_write(&wake, 1);
	}
}

static errno_t
bt_uart_send_locked(const uint8_t *data, uint32_t len)
{
	lck_mtx_lock(bt_ring_lock);
	if (bt_baud_owner == BAUD_WAITING) {
		lck_mtx_unlock(bt_ring_lock);
		return EBUSY;
	}
	bt_wake_locked();
	bool ok = annibale_bt_uart_write(data, len);
	bt_ring_fill();
	lck_mtx_unlock(bt_ring_lock);
	return ok ? 0 : EIO;
}

/* ---- Skywalk kernel-pipe nexus (com.apple.uart.sk.bluetooth) -------------------------------- */

static uuid_t btsk_dom_uuid, btsk_prov_uuid, btsk_nx_uuid;
static nexus_controller_t btsk_ncd;
static kern_pbufpool_t btsk_rx_pp;
static kern_channel_t btsk_active_ch;
static kern_channel_ring_t btsk_txring, btsk_rxring;
static uint64_t btsk_bufsz;
static volatile int btsk_up;
static uint32_t btsk_said;

#define BTSK_SAY(...) do { if (btsk_said++ < 40) bt_say("btsk: " __VA_ARGS__); } while (0)

static errno_t bt_ios_put(const uint8_t *p, uint32_t n);
static uint32_t bt_ring_peek(uint8_t *p, uint32_t most);

static errno_t
btsk_dom_init(kern_nexus_domain_provider_t domprov __unused)
{
	return 0;
}

static void
btsk_dom_fini(kern_nexus_domain_provider_t domprov __unused)
{
}

static errno_t
btsk_pre_connect(kern_nexus_provider_t nxprov __unused, proc_t p __unused, kern_nexus_t nexus,
    nexus_port_t port, kern_channel_t channel, void **ch_ctx)
{
	if (!__atomic_load_n(&bt_serving, __ATOMIC_ACQUIRE)) {
		*ch_ctx = NULL;
		return ENXIO;
	}
	kern_pbufpool_t tx_pp = NULL, rx_pp = NULL;
	errno_t error = kern_nexus_get_pbufpool(nexus, &tx_pp, &rx_pp);

	if (error == 0) {
		lck_mtx_lock(bt_ring_lock);
		btsk_active_ch = channel;
		btsk_rx_pp = rx_pp;
		lck_mtx_unlock(bt_ring_lock);
	}
	*ch_ctx = NULL;
	BTSK_SAY("bluetoothd opens a channel (port %u): pools %d\n", port, error);
	return error;
}

static errno_t
btsk_connected(kern_nexus_provider_t nxprov __unused, kern_nexus_t nexus __unused, kern_channel_t channel)
{
	lck_mtx_lock(bt_ring_lock);
	btsk_active_ch = channel;
	btsk_up = 1;
	lck_mtx_unlock(bt_ring_lock);
	BTSK_SAY("channel is connected: the H4 stream runs through it\n");
	return 0;
}

static void
btsk_pre_disconnect(kern_nexus_provider_t nxprov __unused, kern_nexus_t nexus __unused, kern_channel_t channel)
{
	lck_mtx_lock(bt_ring_lock);
	if (channel == btsk_active_ch) {
		btsk_up = 0;
	}
	lck_mtx_unlock(bt_ring_lock);
}

static void
btsk_disconnected(kern_nexus_provider_t nxprov __unused, kern_nexus_t nexus __unused, kern_channel_t channel)
{
	lck_mtx_lock(bt_ring_lock);
	if (channel == btsk_active_ch) {
		btsk_up = 0;
		btsk_rx_pp = NULL;
		btsk_active_ch = NULL;
	}
	lck_mtx_unlock(bt_ring_lock);
	BTSK_SAY("channel is closed\n");
}

static errno_t
btsk_ring_init(kern_nexus_provider_t nxprov __unused, kern_nexus_t nexus __unused, kern_channel_t channel __unused,
    kern_channel_ring_t ring, boolean_t is_tx_ring, void **ring_ctx)
{
	if (is_tx_ring) {
		btsk_txring = ring;
	} else {
		btsk_rxring = ring;
	}
	*ring_ctx = NULL;
	return 0;
}

static void
btsk_ring_fini(kern_nexus_provider_t nxprov __unused, kern_nexus_t nexus __unused, kern_channel_ring_t ring)
{
	if (ring == btsk_txring) {
		btsk_txring = NULL;
	} else if (ring == btsk_rxring) {
		btsk_rxring = NULL;
	}
}

static errno_t
btsk_slot_init(kern_nexus_provider_t nxprov __unused, kern_nexus_t nexus __unused, kern_channel_ring_t ring __unused,
    channel_slot_t slot __unused, uint32_t slot_id __unused, struct kern_slot_prop **slot_prop_addr, void **pslot_ctx)
{
	*slot_prop_addr = NULL;
	*pslot_ctx = NULL;
	return 0;
}

static void
btsk_slot_fini(kern_nexus_provider_t nxprov __unused, kern_nexus_t nexus __unused, kern_channel_ring_t ring __unused,
    channel_slot_t slot __unused, uint32_t slot_id __unused)
{
}

static errno_t
btsk_sync_tx(kern_nexus_provider_t nxprov __unused, kern_nexus_t nexus __unused, kern_channel_ring_t ring,
    uint32_t flags __unused)
{
	kern_channel_slot_t ts, last = NULL;
	errno_t error = 0;

	for (ts = kern_channel_get_next_slot(ring, NULL, NULL); ts != NULL; ts = kern_channel_get_next_slot(ring, ts, NULL)) {
		kern_packet_t ph = kern_channel_slot_get_packet(ring, ts);
		kern_buflet_t buf = ph != 0 ? kern_packet_get_next_buflet(ph, NULL) : NULL;

		if (buf != NULL) {
			uint8_t *base = kern_buflet_get_data_address(buf);
			uint32_t len = kern_buflet_get_data_length(buf), off = kern_buflet_get_data_offset(buf);

			if (base != NULL && len != 0) {
				error = bt_ios_put(base + off, len);
				if (error) {
					/* A timed-out UART transfer may already have sent a prefix. */
					if (error == EIO || error == ETIMEDOUT || error == EINVAL) {
						last = ts;
					}
					break;
				}
			}
		}
		last = ts;
	}
	if (last != NULL) {
		kern_channel_advance_slot(ring, last);
	}
	return error;
}

static errno_t
btsk_sync_rx(kern_nexus_provider_t nxprov __unused, kern_nexus_t nexus __unused, kern_channel_ring_t ring,
    uint32_t flags __unused)
{
	kern_channel_slot_t rs, last = NULL;

	(void)kern_channel_reclaim(ring);
	if (btsk_rx_pp == NULL) {
		return 0;
	}
	for (rs = kern_channel_get_next_slot(ring, NULL, NULL); rs != NULL; rs = kern_channel_get_next_slot(ring, rs, NULL)) {
		kern_packet_t ph = 0;
		kern_buflet_t buf;
		uint8_t *base;
		uint32_t n, room;

		if (kern_pbufpool_alloc_nosleep(btsk_rx_pp, 1, &ph) != 0 || ph == 0) {
			break;
		}
		buf = kern_packet_get_next_buflet(ph, NULL);
		base = buf != NULL ? kern_buflet_get_data_address(buf) : NULL;
		room = (uint32_t)MIN(btsk_bufsz, 1024ull);
		lck_mtx_lock(bt_ring_lock);
		n = base != NULL ? bt_ring_peek(base, room) : 0;
		if (n == 0 || kern_buflet_set_data_offset(buf, 0) != 0 ||
		    kern_buflet_set_data_length(buf, (uint16_t)n) != 0 ||
		    kern_packet_finalize(ph) != 0 || kern_channel_slot_attach_packet(ring, rs, ph) != 0) {
			lck_mtx_unlock(bt_ring_lock);
			kern_pbufpool_free(btsk_rx_pp, ph);
			break;
		}
		bt_ring_out += n;
		lck_mtx_unlock(bt_ring_lock);
		last = rs;
	}
	if (last != NULL) {
		kern_channel_advance_slot(ring, last);
	}
	return 0;
}

static void
btsk_kick(void)
{
	kern_channel_ring_t ring = btsk_rxring;

	if (btsk_up && ring != NULL) {
		kern_channel_notify(ring, 0);
	}
}

static bool
btsk_uuid(uint8_t uuid[16])
{
	if (uuid_is_null(btsk_nx_uuid)) {
		return false;
	}
	memcpy(uuid, btsk_nx_uuid, 16);
	return true;
}

static void
btsk_start(void)
{
	nexus_attr_t nxa = NULL;
	errno_t error;
	uuid_string_t text;

	struct kern_nexus_domain_provider_init dom_init = {
		.nxdpi_version = KERN_NEXUS_DOMAIN_PROVIDER_CURRENT_VERSION,
		.nxdpi_flags = 0,
		.nxdpi_init = btsk_dom_init,
		.nxdpi_fini = btsk_dom_fini,
	};
	struct kern_nexus_provider_init prov_init = {
		.nxpi_version = KERN_NEXUS_DOMAIN_PROVIDER_CURRENT_VERSION,
		.nxpi_flags = NXPIF_VIRTUAL_DEVICE,
		.nxpi_pre_connect = btsk_pre_connect,
		.nxpi_connected = btsk_connected,
		.nxpi_pre_disconnect = btsk_pre_disconnect,
		.nxpi_disconnected = btsk_disconnected,
		.nxpi_ring_init = btsk_ring_init,
		.nxpi_ring_fini = btsk_ring_fini,
		.nxpi_slot_init = btsk_slot_init,
		.nxpi_slot_fini = btsk_slot_fini,
		.nxpi_sync_tx = btsk_sync_tx,
		.nxpi_sync_rx = btsk_sync_rx,
		.nxpi_tx_doorbell = NULL,
	};
	struct kern_nexus_init nx_init = {
		.nxi_version = KERN_NEXUS_CURRENT_VERSION,
		.nxi_flags = 0,
		.nxi_tx_pbufpool = NULL,
		.nxi_rx_pbufpool = NULL,
	};

	if (!uuid_is_null(btsk_nx_uuid)) {
		return;
	}
	error = kern_nexus_register_domain_provider(NEXUS_TYPE_KERNEL_PIPE, (const uint8_t *)"com.apple.uart.sk.bluetooth",
	    &dom_init, sizeof(dom_init), &btsk_dom_uuid);
	if (error == 0) {
		error = kern_nexus_controller_create(&btsk_ncd);
	}
	if (error == 0) {
		error = kern_nexus_attr_create(&nxa);
	}
	if (error == 0) {
		error = kern_nexus_attr_set(nxa, NEXUS_ATTR_ANONYMOUS, 1);
	}
	if (error == 0) {
		error = kern_nexus_controller_register_provider(btsk_ncd, btsk_dom_uuid,
		    (const uint8_t *)"com.apple.nexus.uart.sk.bluetooth", &prov_init, sizeof(prov_init), nxa, &btsk_prov_uuid);
	}
	if (error == 0) {
		(void)kern_nexus_controller_read_provider_attr(btsk_ncd, btsk_prov_uuid, nxa);
		(void)kern_nexus_attr_get(nxa, NEXUS_ATTR_SLOT_BUF_SIZE, &btsk_bufsz);
		error = kern_nexus_controller_alloc_provider_instance(btsk_ncd, btsk_prov_uuid, NULL, NULL, &btsk_nx_uuid,
		    &nx_init);
	}
	if (nxa != NULL) {
		kern_nexus_attr_destroy(nxa);
	}
	uuid_unparse_upper(btsk_nx_uuid, text);
	bt_say("btsk: the Bluetooth UART's nexus: %s (error %d), buffers of %llu bytes\n", error == 0 ? text : "NONE", error,
	    btsk_bufsz);
}

/* ---- Kernel control socket (com.apple.uart.sk.bluetooth) ----------------------------------- */

static kern_ctl_ref bt_kctl;
static uint32_t bt_kctl_unit;
static volatile int bt_kctl_up;
static int bt_answer_vendor(const uint8_t *packet, uint32_t n);

static errno_t
bt_kctl_connect(kern_ctl_ref ref __unused, struct sockaddr_ctl *sac, void **unitinfo)
{
	int waited;

	for (waited = 0; !__atomic_load_n(&bt_serving, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&bt_ended, __ATOMIC_ACQUIRE) && waited < 40000; waited += 50) {
		ms(50);
	}
	int ready = __atomic_load_n(&bt_serving, __ATOMIC_ACQUIRE);
	*unitinfo = NULL;
	if (!ready) {
		bt_say("bt: control socket unit %u unavailable after %d ms\n", sac->sc_unit, waited);
		return ENXIO;
	}
	bt_kctl_unit = sac->sc_unit;
	bt_kctl_up = 1;
	bt_say("bt: connected to com.apple.uart.sk.bluetooth (unit %u, waited %d ms, ready %d)\n",
	    sac->sc_unit, waited, ready);
	return 0;
}

static errno_t
bt_kctl_disconnect(kern_ctl_ref ref __unused, u_int32_t unit __unused, void *unitinfo __unused)
{
	bt_kctl_up = 0;
	bt_say("bt: disconnected from com.apple.uart.sk.bluetooth\n");
	return 0;
}

static errno_t
bt_kctl_send(kern_ctl_ref ref __unused, u_int32_t unit __unused, void *unitinfo __unused, mbuf_t m, int flags __unused)
{
	if (!__atomic_load_n(&bt_serving, __ATOMIC_ACQUIRE)) {
		mbuf_freem(m);
		return ENXIO;
	}
	static uint32_t said;
	uint8_t buf[1100];
	size_t n = mbuf_pkthdr_len(m);

	if (n > sizeof(buf)) {
		mbuf_freem(m);
		return EMSGSIZE;
	}
	errno_t error = mbuf_copydata(m, 0, n, buf);
	if (error == 0 && n != 0) {
		if (said++ < 24) {
			annibale_bt_hex("iOS sends (socket)", buf, (uint32_t)(n < 16 ? n : 16));
		}
		error = bt_ios_put(buf, (uint32_t)n);
	}
	mbuf_freem(m);
	return error;
}

static errno_t
bt_kctl_setopt(kern_ctl_ref ref __unused, u_int32_t unit __unused, void *unitinfo __unused, int opt, void *data __unused,
    size_t len)
{
	static uint32_t said;

	if (said++ < 16) {
		bt_say("bt: bluetoothd sets socket option %#x (%zu bytes): taken\n", opt, len);
	}
	return 0;
}

static errno_t
bt_kctl_getopt(kern_ctl_ref ref __unused, u_int32_t unit __unused, void *unitinfo __unused, int opt, void *data,
    size_t *len)
{
	static uint32_t said;

	if (data != NULL && len != NULL) {
		bzero(data, *len);
		if ((opt & 0xffff) == 0x5412 && *len >= 16) {
			(void)btsk_uuid(data);
		}
	}
	if (said++ < 16) {
		bt_say("bt: bluetoothd asks socket option %#x (%zu bytes)%s\n", opt, len ? *len : 0,
		    (opt & 0xffff) == 0x5412 ? ": the nexus UUID" : ": zeros");
	}
	return 0;
}

static void
bt_kctl_register(void)
{
	struct kern_ctl_reg reg;
	errno_t error;

	if (bt_kctl != NULL) {
		return;
	}
	bzero(&reg, sizeof(reg));
	strlcpy(reg.ctl_name, "com.apple.uart.sk.bluetooth", sizeof(reg.ctl_name));
	reg.ctl_flags = CTL_FLAG_REG_SOCK_STREAM;
	reg.ctl_sendsize = 64 * 1024;
	reg.ctl_recvsize = 64 * 1024;
	reg.ctl_connect = bt_kctl_connect;
	reg.ctl_disconnect = bt_kctl_disconnect;
	reg.ctl_send = bt_kctl_send;
	reg.ctl_setopt = bt_kctl_setopt;
	reg.ctl_getopt = bt_kctl_getopt;
	error = ctl_register(&reg, &bt_kctl);
	bt_say("bt: kernel control com.apple.uart.sk.bluetooth: %s (%d)\n", error == 0 ? "registered" : "NOT registered", error);
}

/* ---- H4 stream & vendor command responder -------------------------------------------------- */

static errno_t
bt_ios_put(const uint8_t *p, uint32_t n)
{
	if (!__atomic_load_n(&bt_serving, __ATOMIC_ACQUIRE)) {
		return ENXIO;
	}
	static uint32_t said;

	if (said++ < 120) {
		annibale_bt_hex("iOS sends (channel)", p, n < 16 ? n : 16);
	}
	int handled = bt_answer_vendor(p, n);
	if (handled != 0) {
		return handled < 0 ? -handled : 0;
	}
	return bt_uart_send_locked(p, n);
}

static uint32_t
bt_ring_peek(uint8_t *p, uint32_t most)
{
	uint32_t n = MIN(most, bt_ring_used());
	uint32_t first = MIN(n, BT_RING - bt_ring_out % BT_RING);

	memcpy(p, bt_ring + bt_ring_out % BT_RING, first);
	memcpy(p + first, bt_ring, n - first);
	return n;
}

static int
bt_change_baud(const uint8_t *packet, uint32_t n, uint32_t baud)
{
	uint64_t deadline;
	uint32_t have;
	bool clock_ok = true;

	lck_mtx_lock(bt_ring_lock);
	bt_ring_fill();
	if (bt_baud_owner != BAUD_IDLE) {
		lck_mtx_unlock(bt_ring_lock);
		return -EBUSY;
	}
	bt_wake_locked();
	bt_ring_fill();
	(void)annibale_bt_uart_poll();
	(void)annibale_bt_uart_rx(&have);
	if (have != 0) {
		/* Existing UART bytes still awaiting framing cannot belong to this command. */
		lck_mtx_unlock(bt_ring_lock);
		return -EAGAIN;
	}
	bt_baud_skip_partial = bt_ring_in != bt_ring_staged;
	bt_baud_status = -1;
	bt_baud_owner = BAUD_WAITING;
	uint32_t old_baud = annibale_bt_uart_get_baud();
	bool change = baud != old_baud;
	if (change) {
		annibale_bt_uart_flow_control(false);
	}
	bool sent = annibale_bt_uart_write(packet, n);
	bt_ring_fill();
	if (change) {
		/* WCN7850 may return Command Complete at the new rate. Keep RFR deasserted
		 * until the host clock is ready, as in select_download_rate(). */
		if (sent && bt_baud_status <= 0) {
			delay_for_interval(5, NSEC_PER_MSEC);
			clock_ok = annibale_bt_uart_set_baud(baud);
			if (!clock_ok) {
				(void)annibale_bt_uart_set_baud(old_baud);
			}
		}
		annibale_bt_uart_flow_control(true);
	}
	clock_interval_to_deadline(200, NSEC_PER_MSEC, &deadline);
	bt_ring_fill();
	while (sent && clock_ok && bt_baud_status < 0 && mach_absolute_time() < deadline) {
		lck_mtx_unlock(bt_ring_lock);
		delay_for_interval(1, NSEC_PER_MSEC);
		lck_mtx_lock(bt_ring_lock);
		bt_ring_fill();
	}
	if (!sent || !clock_ok || bt_baud_status < 0) {
		/* A timed-out write may have reached the chip. Retire its reply before admitting another request. */
		bt_baud_owner = bt_baud_status < 0 ? BAUD_LATE : BAUD_IDLE;
		lck_mtx_unlock(bt_ring_lock);
		return !sent || !clock_ok ? -EIO : -ETIMEDOUT;
	}
	bt_baud_owner = BAUD_IDLE;
	bool notify_channel = bt_ring_used() != 0 && (btsk_up || bt_kctl_up);
	wakeup(&bt_ring_in);
	lck_mtx_unlock(bt_ring_lock);
	if (notify_channel) {
		btsk_kick();
	}
	selwakeup(&bt_sel);
	return 1;
}

static int
bt_answer_vendor(const uint8_t *packet, uint32_t n)
{
	static uint32_t pass = 0xffffffffu;
	static uint32_t bt_vsc_answered;
	int result;

	if (pass == 0xffffffffu) {
		uint32_t answer = 1;

		if (!PE_parse_boot_argn("bt_vsc", &answer, sizeof(answer))) {
			(void)PE_parse_boot_argn("dadabt_vsc", &answer, sizeof(answer));
		}
		pass = answer == 0;
	}
	if (pass || n < 4 || packet[0] != 0x01 || n != 4u + packet[3]) {
		return false;
	}
	const uint8_t event[7] = { 0x04, 0x0e, 0x04, 0x01, packet[1], packet[2], 0x00 };
	if ((packet[2] & 0xfc) != 0xfc) {
		/*
		 * 0x204a (HCI_LE_Read_Periodic_Advertiser_List_Size) is in Bluetooth 5.0 Table 3.2 (Extended
		 * advertising commands); once WCN7850 receives it, it rejects Legacy advertising/scanning commands
		 * 0x2007 and 0x200b with status 0x0c (Command Disallowed). Answer 0x204a locally so WCN7850 stays in
		 * Legacy mode for bluetoothd's 0x2007/0x200b/0x200c sequence.
		 */
		static uint32_t fake[10] = { 0x0c5b, 0x0c5a, 0x204a };
		static int fake_read;
		uint32_t op = packet[1] | (uint32_t)packet[2] << 8;
		bool hit = false;

		if (!fake_read) {
			char list[96] = { 0 };
			char *q = list;
			unsigned k = 3;

			fake_read = 1;
			if (PE_parse_boot_arg_str("bt_fake", list, sizeof(list)) ||
			    PE_parse_boot_arg_str("dadabt_fake", list, sizeof(list))) {
				while (*q != 0 && k < 10) {
					fake[k++] = (uint32_t)strtoul(q, &q, 0);
					while (*q == ',') {
						q++;
					}
				}
			}
		}
		for (unsigned k = 0; k < 10; k++) {
			hit |= fake[k] != 0 && fake[k] == op;
		}
		if (!hit) {
			return false;
		}
	}
	if (packet[1] == 0x48 && packet[2] == 0xfc) {
		if (n != 5 || (packet[4] != QCA_BAUDRATE_115200 && packet[4] != QCA_BAUDRATE_3000000)) {
			return -EINVAL;
		}
		uint32_t baud = packet[4] == QCA_BAUDRATE_3000000 ? BT_BAUD_HIGH : BT_BAUD;
		return bt_change_baud(packet, n, baud);
	}
	lck_mtx_lock(bt_ring_lock);
	{
		bool vendor = (packet[2] & 0xfc) == 0xfc;
		bool one_more = (packet[1] == 0x5a && packet[2] == 0x0c) ||
		    (packet[1] == 0x4a && packet[2] == 0x20);
		uint8_t ev[16];
		unsigned len;
		static uint32_t shorts[8];
		static int shorts_read;
		uint32_t op = packet[1] | (uint32_t)packet[2] << 8;

		if (!shorts_read) {
			char list[96] = { 0 };
			char *q = list;
			unsigned k = 0;

			shorts_read = 1;
			if (PE_parse_boot_arg_str("bt_short", list, sizeof(list)) ||
			    PE_parse_boot_arg_str("dadabt_short", list, sizeof(list))) {
				while (*q != 0 && k < 8) {
					shorts[k++] = (uint32_t)strtoul(q, &q, 0);
					while (*q == ',') {
						q++;
					}
				}
			}
		}
		for (unsigned k = 0; k < 8; k++) {
			if (shorts[k] != 0 && shorts[k] == op) {
				vendor = false;
			}
		}
		bzero(ev, sizeof(ev));
		memcpy(ev, event, sizeof(event));
		if (vendor) {
			ev[7] = n > 4 ? packet[4] : 0;
			len = 7 + 1 + 8;
		} else {
			len = 7 + (one_more ? 1 : 0);
		}
		ev[2] = (uint8_t)(len - 3);
		result = bt_insert_reply(ev, len);
	}
	wakeup(&bt_ring_in);
	lck_mtx_unlock(bt_ring_lock);
	selwakeup(&bt_sel);
	if (bt_vsc_answered++ < 120) {
		bt_say("bt: iOS's command %#06x (%u bytes of parameters) answered here, not sent\n",
		    packet[1] | packet[2] << 8, packet[3]);
	}
	return result;
}

void
annibale_bt_uart_isr(void *ctx __unused, uint32_t intid)
{
	/* 1. 屏蔽 GIC 电平中断，防止工作线程运行期间产生中断风暴 */
	extern void gic_v3_spi_mask(uint32_t intid);
	gic_v3_spi_mask(intid);

	/* 2. 清除 GENI 硬件中断状态位 */
	annibale_bt_uart_irq_clear();

	/* 3. 中断安全地唤醒工作线程，严禁获取睡眠互斥锁 */
	os_atomic_inc(&bt_irq_event, relaxed);
	thread_wakeup((event_t)&bt_irq_event);
}

__dead2
static void
bt_pump_thread(void *arg __unused, wait_result_t w __unused)
{
	extern void gic_v3_spi_unmask(uint32_t intid);
	for (;;) {
		bool woke = false;

		/* 等待中断唤醒或 20 ms 保底超时轮询 */
		assert_wait_timeout((event_t)&bt_irq_event, THREAD_INTERRUPTIBLE, 20, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);

		lck_mtx_lock(bt_ring_lock);
		bt_ring_fill();
		if (bt_ring_used() != 0 && (btsk_up || bt_kctl_up)) {
			lck_mtx_unlock(bt_ring_lock);
			btsk_kick();
			lck_mtx_lock(bt_ring_lock);
		}
		if (bt_ring_used() != 0) {
			woke = true;
			wakeup(&bt_ring_in);
		}
		lck_mtx_unlock(bt_ring_lock);
		if (woke) {
			selwakeup(&bt_sel);
		}

		/* 处理完毕后重新使能 GIC 电平中断 */
		gic_v3_spi_unmask(32u + 0x1cdu);
	}
}

/* ---- Character devices (/dev/uart.bluetooth, /dev/cu.bluetooth, /dev/bt_h4) ---------------- */

static uint32_t bt_opens, bt_writes, bt_ioctls;

static int
bt_dev_open(dev_t dev __unused, int flags, int devtype __unused, struct proc *p __unused)
{
	int waited;

	if (bt_opens < 8) {
		bt_opens++;
		bt_say("bt: /dev/uart.bluetooth opened (flags %#x; chip %s)\n", flags,
		    __atomic_load_n(&bt_serving, __ATOMIC_ACQUIRE) ? "up" : "not up yet");
	}
	for (waited = 0; !__atomic_load_n(&bt_serving, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&bt_ended, __ATOMIC_ACQUIRE) && waited < 40000; waited += 50) {
		ms(50);
	}
	return __atomic_load_n(&bt_serving, __ATOMIC_ACQUIRE) ? 0 : ENXIO;
}

static int
bt_dev_close(dev_t dev __unused, int flags __unused, int devtype __unused, struct proc *p __unused)
{
	return 0;
}

static int
bt_dev_read(dev_t dev __unused, struct uio *uio, int ioflag)
{
	uint8_t chunk[512];
	int error = 0;

	lck_mtx_lock(bt_ring_lock);
	while (bt_ring_used() == 0) {
		if (ioflag & IO_NDELAY) {
			lck_mtx_unlock(bt_ring_lock);
			return EWOULDBLOCK;
		}
		error = msleep(&bt_ring_in, bt_ring_lock, PCATCH, "btread", NULL);
		if (error != 0) {
			lck_mtx_unlock(bt_ring_lock);
			return error == ERESTART ? 0 : error;
		}
	}
	lck_mtx_unlock(bt_ring_lock);
	while (uio_resid(uio) > 0 && error == 0) {
		user_ssize_t resid = uio_resid(uio);
		uint32_t want = resid > (user_ssize_t)sizeof(chunk) ? (uint32_t)sizeof(chunk) : (uint32_t)resid;
		lck_mtx_lock(bt_ring_lock);
		uint32_t n = bt_ring_peek(chunk, want);
		bt_ring_out += n;
		lck_mtx_unlock(bt_ring_lock);

		if (n == 0) {
			break;
		}
		error = uiomove((caddr_t)chunk, (int)n, uio);
	}
	return error;
}

static int
bt_dev_write(dev_t dev __unused, struct uio *uio, int ioflag __unused)
{
	if (!__atomic_load_n(&bt_serving, __ATOMIC_ACQUIRE)) {
		return ENXIO;
	}
	uint8_t buf[512];
	int error = 0;

	while (uio_resid(uio) > 0 && error == 0) {
		user_ssize_t want = uio_resid(uio);
		uint32_t n = want > (user_ssize_t)sizeof(buf) ? (uint32_t)sizeof(buf) : (uint32_t)want;

		error = uiomove((caddr_t)buf, (int)n, uio);
		if (error != 0) {
			break;
		}
		if (bt_writes < 12) {
			bt_writes++;
			annibale_bt_hex(buf[0] == 1 ? "iOS writes a command" : buf[0] == 2 ? "iOS writes ACL" : "iOS writes",
			    buf, n < 16 ? n : 16);
		}
		error = bt_ios_put(buf, n);
	}
	return error;
}

static int
bt_dev_select(dev_t dev __unused, int which, void *wql, struct proc *p)
{
	int ready = 0;

	if (which == FREAD) {
		lck_mtx_lock(bt_ring_lock);
		if (bt_ring_used() != 0) {
			ready = 1;
		} else {
			selrecord(p, &bt_sel, wql);
		}
		lck_mtx_unlock(bt_ring_lock);
	} else if (which == FWRITE) {
		ready = 1;
	}
	return ready;
}

static int
bt_dev_ioctl(dev_t dev __unused, u_long command, caddr_t data __unused, int flags __unused, struct proc *p __unused)
{
	if (bt_ioctls < 16) {
		bt_ioctls++;
		bt_say("bt: ioctl %#lx\n", command);
	}
	switch (command) {
	case TIOCGETA:
	case TIOCSETA:
	case TIOCSETAW:
	case TIOCSETAF:
	case TIOCMGET:
	case TIOCMSET:
	case TIOCMBIS:
	case TIOCMBIC:
	case TIOCFLUSH:
	case TIOCEXCL:
	case TIOCNXCL:
	default:
		return 0;
	}
}

static const struct cdevsw bt_cdevsw = {
	.d_open = bt_dev_open, .d_close = bt_dev_close, .d_read = bt_dev_read, .d_write = bt_dev_write,
	.d_ioctl = bt_dev_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = bt_dev_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
annibale_bt_ios_early(void)
{
	static lck_grp_t *grp;
	int major;

	if (bt_ring != NULL) {
		return;
	}
	bt_ring = kalloc_data(BT_RING, Z_WAITOK | Z_ZERO);
	if (bt_ring == NULL) {
		return;
	}
	grp = lck_grp_alloc_init("bt-uart", LCK_GRP_ATTR_NULL);
	bt_ring_lock = lck_mtx_alloc_init(grp, LCK_ATTR_NULL);
	major = cdevsw_add(-1, &bt_cdevsw);
	if (major < 0) {
		bt_say("bt: cannot register the bluetooth cdev\n");
		return;
	}
	(void)devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "cu.bluetooth");
	(void)devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "uart.bluetooth");
	(void)devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "bt_h4");
	bt_say("bt: /dev/cu.bluetooth, /dev/uart.bluetooth and /dev/bt_h4 made (opens wait for bt_ready)\n");
	AnnibaleBTStart("uart.bluetooth", NULL);
	btsk_start();
	bt_kctl_register();
}

/*
 * The bring-up thread has finished. bluetoothd holds its stack mutex while it opens the transport, and its
 * watchdog aborts the daemon when that lock is held through two of its periods (31 s in the 2026-11-18 log), so
 * an open that waits the full 40 s for a chip the bring-up has given up on ends in an abort and a respawn, with
 * every synchronous XPC client of bluetoothd blocked meanwhile. Once the thread is done without serving, opens
 * and connects answer ENXIO at once.
 */
void
annibale_bt_ios_ended(void)
{
	if (!__atomic_load_n(&bt_serving, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&bt_ended, 1, __ATOMIC_RELEASE);
		bt_say("bt: bring-up ended without the chip; /dev/uart.bluetooth and the control socket answer ENXIO\n");
	}
}

void
annibale_bt_ios_serve(const uint8_t addr[6])
{
	thread_t thread;

	annibale_bt_ios_early();
	if (bt_ring == NULL) {
		return;
	}
	if (addr != NULL && (addr[0] | addr[1] | addr[2] | addr[3] | addr[4] | addr[5]) != 0) {
		AnnibaleBTSetAddress(addr);
	}
	extern void AnnibaleBTSetPowerState(bool on);
	AnnibaleBTSetPowerState(true);
	lck_mtx_lock(bt_ring_lock);
	bt_ring_fill();
	__atomic_store_n(&bt_serving, 1, __ATOMIC_RELEASE);
	lck_mtx_unlock(bt_ring_lock);
	if (kernel_thread_start(bt_pump_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "bt-uart-pump");
		thread_deallocate(thread);
	}
	annibale_bt_uart_enable_irq();
	bt_say("bt: /dev/uart.bluetooth and com.apple.uart.sk.bluetooth serving; iOS's bluetoothd drives the chip now\n");
}
