/*
 * SM8750 (annibale) IPA v5.5 cellular data path and iOS pdp_ip0 network interface.
 *
 * Registers pdp_ip0 (IFT_CELLULAR), frames QMAP packets and provides local L2 resolution.
 * The shared PAS staging code uses the active IPA node's ipa_gsi_region for ipa_fws.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <netinet/in.h>
#include <netinet/in_var.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/proc.h>
#include <sys/annibale_input.h>
#include <sys/annibale_qrtr.h>
#include <sys/annibale_rpmh.h>
#include <sys/sockio.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern uint64_t kvtophys(vm_offset_t va);
extern const uint8_t *annibale_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

#ifndef IFT_CELLULAR
#define IFT_CELLULAR            0xff
#endif
/* SM8750 IPA v5.5 hardware & reserved memory regions from annibale.dtb */
#define IPA_WRAPPER_PHYS        0x03e00000ULL
#define IPA_WRAPPER_SIZE        0x00100000ULL
#define IPA_GSI_PHYS            0x03e04000ULL
/* qcom,ipa@3e00000 binds ipa_fws and PAS 15 to ipa_gsi_region. */
#define IPA_GSI_MEM_PHYS        0x9b090000ULL
#define IPA_GSI_MEM_SIZE        0x0000a000ULL
#define IPA_PAS_ID              15u

#define IPA_DEFAULT_MTU         1500u
#define IPA_FRAME_MAX           2048u
#define QMAP_HDR_LEN            4u
#define QMAP_V5_CSUM_LEN        4u
#define QMAP_V5_CSUM_TYPE       2u
#define QMAP_NEXT_HEADER        0x40u
#define QMAP_CONTROL            0x80u
#define QMAP_DEFAULT_MUX_ID     1u

struct qmap_hdr {
	uint8_t pad_cd;         /* control bit 7, next-header bit 6, padding in bits 5..0 */
	uint8_t mux_id;         /* PDN mux identifier (default 1) */
	uint16_t pkt_len_be;    /* payload length including padding, big-endian */
} __attribute__((packed));

static LCK_GRP_DECLARE(ipa_lck_grp, "annibale-ipa");
static LCK_MTX_DECLARE(ipa_lock, &ipa_lck_grp);

static ifnet_t ipa_ifp;
static bool ipa_inited;
static bool ipa_link_up, ipa_link_publishing;
static uint8_t ipa_mux_id = QMAP_DEFAULT_MUX_ID;
static const uint8_t ipa_lladdr[ETHER_ADDR_LEN] = { 0x02, 0x50, 0x44, 0x50, 0x00, 0x00 };
static const uint8_t ipa_gw_mac[ETHER_ADDR_LEN] = { 0x02, 0x50, 0x44, 0x50, 0x00, 0x01 };

static struct {
	uint64_t tx_pkts, tx_bytes, rx_pkts, rx_bytes, tx_drops, rx_drops;
	uint32_t ipv4_addr, ipv4_gw, ipv4_mask, ipv4_dns1, ipv4_dns2, mtu;
} ipa_state = { .mtu = IPA_DEFAULT_MTU };

static int (*ipa_modem_tx_fn)(const uint8_t *qmap_frame, size_t len);
static unsigned ipa_tx_inflight;
static bool ipa_tx_changing;

static bool
ipa_link_ready(void)
{
	return ipa_state.ipv4_addr != 0 && ipa_modem_tx_fn != NULL;
}

SYSCTL_DECL(_kern_annibale);
static char sysctl_cellular_ipv4[32] = "0.0.0.0";
static char sysctl_cellular_gw[32] = "0.0.0.0";
static char sysctl_cellular_dns[64] = "0.0.0.0";
SYSCTL_STRING(_kern_annibale, OID_AUTO, cellular_ipv4, CTLFLAG_RD | CTLFLAG_LOCKED,
    sysctl_cellular_ipv4, sizeof(sysctl_cellular_ipv4), "Cellular pdp_ip0 IPv4 address");
SYSCTL_STRING(_kern_annibale, OID_AUTO, cellular_gw, CTLFLAG_RD | CTLFLAG_LOCKED,
    sysctl_cellular_gw, sizeof(sysctl_cellular_gw), "Cellular pdp_ip0 IPv4 gateway");
SYSCTL_STRING(_kern_annibale, OID_AUTO, cellular_dns, CTLFLAG_RD | CTLFLAG_LOCKED,
    sysctl_cellular_dns, sizeof(sysctl_cellular_dns), "Cellular pdp_ip0 IPv4 DNS servers");

/* Defined in annibale_ipa_data.inc, included after the PAS staging at the end of this file. */
static void ipa_data_bringup(void);
static unsigned ipa_data_poll(void);
static void ipa_data_stop(void);

static int
cellular_rx_poll_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	int value = 0, changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);

	if (error == 0 && changed) {
		if (value != 0) {
			value = (int)ipa_data_poll();
		} else {
			ipa_data_stop();
		}
	}
	return error;
}

SYSCTL_PROC(_kern_annibale, OID_AUTO, cellular_rx_poll, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, cellular_rx_poll_sysctl, "I",
    "Write 1 to run one IPA GSI receive poll round (reads buffers delivered), 0 to stop");

static void
ipa_format_ip(uint32_t ip, char *buf, size_t cap)
{
	snprintf(buf, cap, "%u.%u.%u.%u",
	    (ip >> 24) & 0xff, (ip >> 16) & 0xff, (ip >> 8) & 0xff, ip & 0xff);
}

static void
ipa_link_event(ifnet_t ifp, uint32_t code)
{
	_Alignas(struct kern_event_msg) char msg[sizeof(struct kern_event_msg) + sizeof(struct net_event_data)] = { 0 };
	struct kern_event_msg *hdr = (struct kern_event_msg *)msg;
	struct net_event_data *ev = (struct net_event_data *)(hdr + 1);

	if (ifp == NULL) {
		return;
	}
	hdr->total_size = sizeof(msg);
	hdr->vendor_code = KEV_VENDOR_APPLE;
	hdr->kev_class = KEV_NETWORK_CLASS;
	hdr->kev_subclass = KEV_DL_SUBCLASS;
	hdr->event_code = code;
	ev->if_family = ifnet_family(ifp);
	ev->if_unit = ifnet_unit(ifp);
	strlcpy(ev->if_name, ifnet_name(ifp), IFNAMSIZ);
	ifnet_event(ifp, hdr);
}

/* Inject an Ethernet-framed packet into pdp_ip0's BSD receive path. */
static void
ipa_inject_ether_rx(const uint8_t *frame, size_t length)
{
	struct ifnet_stat_increment_param stats = { .packets_in = 1, .bytes_in = (uint32_t)length };
	unsigned int chunks = 1;
	mbuf_t packet = NULL;
	char *header;

	if (ipa_ifp == NULL || length < ETHER_HDR_LEN || length > IPA_FRAME_MAX ||
	    mbuf_allocpacket(MBUF_DONTWAIT, length, &chunks, &packet) != 0) {
		ipa_state.rx_drops++;
		return;
	}
	if (mbuf_copyback(packet, 0, length, frame, MBUF_DONTWAIT) != 0) {
		mbuf_freem(packet);
		ipa_state.rx_drops++;
		return;
	}
	header = mbuf_data(packet);
	mbuf_pkthdr_setrcvif(packet, ipa_ifp);
	mbuf_pkthdr_setheader(packet, header);
	mbuf_pkthdr_adjustlen(packet, -ETHER_HDR_LEN);
	mbuf_setdata(packet, header + ETHER_HDR_LEN, length - ETHER_HDR_LEN);
	bpf_tap_in(ipa_ifp, DLT_EN10MB, packet, header, ETHER_HDR_LEN);
	ipa_state.rx_pkts++;
	ipa_state.rx_bytes += length - ETHER_HDR_LEN;
	ifnet_input(ipa_ifp, packet, &stats);
}

#include "annibale_ipa_arp.inc"

/* Receive a raw IPv4/IPv6 packet from MPSS/IPA and deliver it to pdp_ip0. */
void
annibale_ipa_rx_ip(const uint8_t *ip_pkt, size_t ip_len)
{
	uint8_t *frame;
	uint8_t ver;
	uint16_t ethertype;

	if (ip_pkt == NULL || ip_len < 20 || ip_len + ETHER_HDR_LEN > IPA_FRAME_MAX) {
		ipa_state.rx_drops++;
		return;
	}
	ver = ip_pkt[0] >> 4;
	if (ver == 4) {
		ethertype = ETHERTYPE_IP;
	} else if (ver == 6) {
		ethertype = ETHERTYPE_IPV6;
	} else {
		ipa_state.rx_drops++;
		return;
	}
	frame = kalloc_data(ETHER_HDR_LEN + ip_len, Z_NOWAIT);
	if (frame == NULL) {
		ipa_state.rx_drops++;
		return;
	}
	memcpy(frame, ipa_lladdr, ETHER_ADDR_LEN);
	memcpy(frame + ETHER_ADDR_LEN, ipa_gw_mac, ETHER_ADDR_LEN);
	frame[12] = (uint8_t)(ethertype >> 8);
	frame[13] = (uint8_t)(ethertype & 0xff);
	memcpy(frame + ETHER_HDR_LEN, ip_pkt, ip_len);
	ipa_inject_ether_rx(frame, ETHER_HDR_LEN + ip_len);
	kfree_data(frame, ETHER_HDR_LEN + ip_len);
}

/* Decapsulate one or more aggregated QMAP frames from MPSS/IPA and pass each IP packet to pdp_ip0. */
void
annibale_ipa_rx_qmap(const uint8_t *data, size_t len)
{
	size_t off = 0;
	uint8_t mux_id;

	lck_mtx_lock(&ipa_lock);
	mux_id = ipa_mux_id;
	lck_mtx_unlock(&ipa_lock);
	while (len - off >= QMAP_HDR_LEN) {
		const struct qmap_hdr *qh = (const struct qmap_hdr *)(data + off);
		uint16_t pkt_len = (uint16_t)(qh->pkt_len_be >> 8 | qh->pkt_len_be << 8);
		uint8_t pad = qh->pad_cd & 0x3f;
		bool control = (qh->pad_cd & QMAP_CONTROL) != 0;

		off += QMAP_HDR_LEN;
		if ((qh->pad_cd & QMAP_NEXT_HEADER) != 0) {
			/* pkt_len excludes the extension. An unsupported header has no known boundary here. */
			if (control || len - off < QMAP_V5_CSUM_LEN || pkt_len <= pad ||
			    data[off] != (QMAP_V5_CSUM_TYPE << 1)) {
				break;
			}
			off += QMAP_V5_CSUM_LEN; /* Leave checksum verification to BSD. */
		}
		if (pkt_len == 0 || pkt_len > len - off) {
			break;
		}
		if (!control && qh->mux_id == mux_id && pkt_len > pad) {
			annibale_ipa_rx_ip(data + off, pkt_len - pad);
		}
		off += pkt_len;
	}
}

/* Encapsulate an outgoing IPv4/IPv6 packet into QMAP and transmit via MPSS/IPA. */
static errno_t
ipa_output(ifnet_t ifp, mbuf_t packet)
{
	size_t len = mbuf_pkthdr_len(packet);
	uint8_t *buf = NULL;
	const uint8_t *ip_ptr;
	size_t ip_len, pad, qmap_total;
	int (*tx_fn)(const uint8_t *, size_t);
	bool sent = false;

	if (len < ETHER_HDR_LEN || len > IPA_FRAME_MAX) {
		ipa_state.tx_drops++;
		ifnet_stat_increment_out(ifp, 0, 0, 1);
		mbuf_freem(packet);
		return 0;
	}
	bpf_tap_out(ifp, DLT_EN10MB, packet, NULL, 0);
	buf = kalloc_data(QMAP_HDR_LEN + len + 4, Z_WAITOK);
	if (buf == NULL) {
		ipa_state.tx_drops++;
		mbuf_freem(packet);
		return 0;
	}
	if (mbuf_copydata(packet, 0, len, buf + QMAP_HDR_LEN) != 0) {
		kfree_data(buf, QMAP_HDR_LEN + len + 4);
		ipa_state.tx_drops++;
		mbuf_freem(packet);
		return 0;
	}
	mbuf_freem(packet);

	/* Check for ARP requests on the Ethernet-framed cellular interface. */
	if (buf[QMAP_HDR_LEN + 12] == 0x08 && buf[QMAP_HDR_LEN + 13] == 0x06) {
		ipa_handle_arp(buf + QMAP_HDR_LEN, len);
		kfree_data(buf, QMAP_HDR_LEN + len + 4);
		ifnet_stat_increment_out(ifp, 1, (uint32_t)len, 0);
		return 0;
	}

	/* Strip the 14-byte L2 header and prepend the 4-byte QMAP header right before the IP payload. */
	ip_ptr = buf + QMAP_HDR_LEN + ETHER_HDR_LEN;
	ip_len = len - ETHER_HDR_LEN;
	pad = (4 - (ip_len & 3)) & 3;
	if (pad > 0) {
		bzero((void *)(uintptr_t)(ip_ptr + ip_len), pad);
	}
	qmap_total = QMAP_HDR_LEN + ip_len + pad;
	{
		uint8_t *qmap_pkt = (uint8_t *)(uintptr_t)(ip_ptr - QMAP_HDR_LEN);
		uint16_t plen = (uint16_t)(ip_len + pad);

		qmap_pkt[0] = (uint8_t)(pad & 0x3f);
		qmap_pkt[2] = (uint8_t)(plen >> 8);
		qmap_pkt[3] = (uint8_t)(plen & 0xff);

		lck_mtx_lock(&ipa_lock);
		qmap_pkt[1] = ipa_mux_id;
		tx_fn = ipa_link_up && ipa_link_ready() ? ipa_modem_tx_fn : NULL;
		if (tx_fn != NULL) {
			ipa_tx_inflight++;
		}
		lck_mtx_unlock(&ipa_lock);
		if (tx_fn != NULL) {
			sent = tx_fn(qmap_pkt, qmap_total) == 0;
			lck_mtx_lock(&ipa_lock);
			if (--ipa_tx_inflight == 0 && ipa_tx_changing) {
				thread_wakeup((event_t)&ipa_tx_inflight);
			}
			lck_mtx_unlock(&ipa_lock);
		}
	}
	kfree_data(buf, QMAP_HDR_LEN + len + 4);
	if (sent) {
		ipa_state.tx_pkts++;
		ipa_state.tx_bytes += ip_len;
		ifnet_stat_increment_out(ifp, 1, (uint32_t)ip_len, 0);
	} else {
		ipa_state.tx_drops++;
		ifnet_stat_increment_out(ifp, 0, 0, 1);
	}
	return 0;
}

/* Caller holds ipa_lock. Complete each notification before publishing another. */
static void
ipa_publish_link(void)
{
	ifnet_t ifp = ipa_ifp;
	if (ifp == NULL || ipa_link_publishing) {
		return;
	}
	ipa_link_publishing = true;
	for (;;) {
		bool ready = ipa_link_ready();
		uint16_t flags = ifnet_flags(ifp);
		uint16_t running = ready && (flags & IFF_UP) != 0 ? IFF_RUNNING : 0;
		if ((flags & IFF_RUNNING) != running) {
			lck_mtx_unlock(&ipa_lock);
			ifnet_set_flags(ifp, running, IFF_RUNNING);
			lck_mtx_lock(&ipa_lock);
			continue;
		}
		if (ipa_link_up == ready) {
			break;
		}
		ipa_link_up = ready;
		lck_mtx_unlock(&ipa_lock);
		ipa_link_event(ifp, ready ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF);
		lck_mtx_lock(&ipa_lock);
	}
	ipa_link_publishing = false;
}

static errno_t
ipa_ioctl(ifnet_t ifp, u_long command, void *data)
{
	struct ifreq *ifr = data;
	struct ifmediareq *ifmr = data;
	const int media[] = { IFM_ETHER | IFM_AUTO };
	user_addr_t list;
	errno_t error = 0;

	switch (command) {
	case SIOCSIFADDR:
	case SIOCSIFFLAGS:
		if (command == SIOCSIFADDR) {
			ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		}
		lck_mtx_lock(&ipa_lock);
		ipa_publish_link();
		lck_mtx_unlock(&ipa_lock);
		break;
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64:
		list = command == SIOCGIFMEDIA64 ? ((struct ifmediareq64 *)ifmr)->ifmu_ulist :
		    CAST_USER_ADDR_T(((struct ifmediareq32 *)ifmr)->ifmu_ulist);
		ifmr->ifm_active = ifmr->ifm_current = media[0];
		ifmr->ifm_mask = 0;
		lck_mtx_lock(&ipa_lock);
		ifmr->ifm_status = IFM_AVALID | (ipa_link_up ? IFM_ACTIVE : 0);
		lck_mtx_unlock(&ipa_lock);
		if (list != USER_ADDR_NULL && ifmr->ifm_count > 0) {
			error = copyout(media, list, sizeof(media));
		}
		ifmr->ifm_count = 1;
		break;
	case SIOCGIFDEVMTU:
		ifr->ifr_devmtu.ifdm_current = ifnet_mtu(ifp);
		ifr->ifr_devmtu.ifdm_max = IPA_DEFAULT_MTU;
		ifr->ifr_devmtu.ifdm_min = IF_MINMTU;
		break;
	case SIOCSIFMTU:
		error = (ifr->ifr_mtu > (int)IPA_DEFAULT_MTU || ifr->ifr_mtu < IF_MINMTU) ?
		    EINVAL : ifnet_set_mtu(ifp, ifr->ifr_mtu);
		break;
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		break;
	default:
		error = EOPNOTSUPP;
		break;
	}
	return error;
}

/*
 * Run outside the TX callback from a context that can sleep. The callback borrows the frame only
 * until it returns; an async GSI transport must copy it into DMA storage before returning. Drain
 * in-flight calls before swapping so the old callback never runs against a freed transport.
 */
void
annibale_ipa_set_tx_handler(int (*tx_fn)(const uint8_t *qmap_frame, size_t len), uint8_t mux_id)
{
	lck_mtx_lock(&ipa_lock);
	while (ipa_tx_changing) {
		lck_mtx_sleep(&ipa_lock, LCK_SLEEP_DEFAULT, (event_t)&ipa_tx_changing, THREAD_UNINT);
	}
	ipa_tx_changing = true;
	ipa_modem_tx_fn = NULL;
	while (ipa_tx_inflight != 0) {
		lck_mtx_sleep(&ipa_lock, LCK_SLEEP_DEFAULT, (event_t)&ipa_tx_inflight, THREAD_UNINT);
	}
	if (mux_id != 0) {
		ipa_mux_id = mux_id;
	}
	ipa_modem_tx_fn = tx_fn;
	ipa_tx_changing = false;
	thread_wakeup((event_t)&ipa_tx_changing);
	ipa_publish_link();
	lck_mtx_unlock(&ipa_lock);
}

void
annibale_ipa_configure_v4(uint32_t ipv4_addr, uint32_t ipv4_gw, uint32_t ipv4_mask,
    uint32_t dns1, uint32_t dns2, uint32_t mtu)
{
	char dns1_str[24], dns2_str[24];
	uint32_t log_mtu;
	bool log_link_up;
	bool update_mtu = mtu >= IF_MINMTU && mtu <= IPA_DEFAULT_MTU;

	/* QRTR serializes WDS runtime updates. Set MTU and administrative UP before publishing carrier. */
	ifnet_t ifp = ipa_ifp;
	if (ifp != NULL) {
		if (update_mtu) {
			ifnet_set_mtu(ifp, mtu);
		}
		if (ipv4_addr != 0 && (ifnet_flags(ifp) & IFF_UP) == 0) {
			ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		}
	}
	lck_mtx_lock(&ipa_lock);
	ipa_state.ipv4_addr = ipv4_addr;
	ipa_state.ipv4_gw = ipv4_gw;
	ipa_state.ipv4_mask = ipv4_mask ? ipv4_mask : 0xfffffffcU;
	ipa_state.ipv4_dns1 = dns1;
	ipa_state.ipv4_dns2 = dns2;
	if (update_mtu) {
		ipa_state.mtu = mtu;
	}
	ipa_format_ip(ipv4_addr, sysctl_cellular_ipv4, sizeof(sysctl_cellular_ipv4));
	ipa_format_ip(ipv4_gw, sysctl_cellular_gw, sizeof(sysctl_cellular_gw));
	ipa_format_ip(dns1, dns1_str, sizeof(dns1_str));
	ipa_format_ip(dns2, dns2_str, sizeof(dns2_str));
	if (dns2 != 0) {
		snprintf(sysctl_cellular_dns, sizeof(sysctl_cellular_dns), "%s,%s", dns1_str, dns2_str);
	} else {
		strlcpy(sysctl_cellular_dns, dns1_str, sizeof(sysctl_cellular_dns));
	}
	ipa_publish_link();
	log_mtu = ipa_state.mtu;
	log_link_up = ipa_link_up;
	lck_mtx_unlock(&ipa_lock);
	printf("annibale-ipa: pdp_ip0 runtime configured=%s mtu=%u link=%s\n",
	    ipv4_addr != 0 ? "yes" : "no", log_mtu, log_link_up ? "up" : "down");
}

void
annibale_ipa_init(void)
{
	struct ifnet_init_eparams init = {
		.ver = IFNET_INIT_CURRENT_VERSION,
		.len = sizeof(init),
		.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO,
		.uniqueid = "annibale-pdp_ip0",
		.uniqueid_len = 16,
		.name = "pdp_ip",
		.unit = 0,
		.family = IFNET_FAMILY_ETHERNET,
		.subfamily = IFNET_SUBFAMILY_ANY,
		.type = IFT_CELLULAR,
		.output = ipa_output,
		.demux = ether_demux,
		.add_proto = ether_add_proto,
		.del_proto = ether_del_proto,
		.check_multi = ether_check_multi,
		.framer_extended = ether_frameout_extended,
		.ioctl = ipa_ioctl,
		.broadcast_addr = etherbroadcastaddr,
		.broadcast_len = ETHER_ADDR_LEN,
	};
	ifnet_t ifp = NULL;
	errno_t error;
	uint32_t mpss_diag = 0;
	uint32_t ipa_data_arg = 0;

	if (!annibale_platform_is_annibale() || ipa_inited) {
		return;
	}
	ipa_inited = true;

	if (PE_parse_boot_argn("mpss_diag", &mpss_diag, sizeof(mpss_diag)) && mpss_diag == 1) {
		const uint8_t *aux = NULL;
		uint32_t aux_len = 0, unit_khz = 0;
		uint32_t addr = annibale_cmd_db_lookup("IP0", &aux, &aux_len);
		bool bcm = ((addr >> 16) & 7u) == 5u;
		const char *quantization = "unavailable";
		if (bcm && aux_len == 8 && aux != NULL) {
			unit_khz = (uint32_t)aux[0] | ((uint32_t)aux[1] << 8) |
			    ((uint32_t)aux[2] << 16) | ((uint32_t)aux[3] << 24);
		}
		if (unit_khz != 0 && unit_khz <= UINT32_MAX / 1000u) {
			uint32_t steps = 120000u / unit_khz;
			quantization = steps == 0 ? "minimum" : steps > 0x3fffu ? "saturated" : "valid";
		}
		printf("annibale-ipa: CMD_DB IP0 lookup=%s aux_len=%u bcm=%u unit_nonzero=%u quantize_120mhz=%s\n",
		    addr != 0 ? "present" : "unresolved", aux_len, (unsigned)bcm,
		    (unsigned)(unit_khz != 0), quantization);
	}

	error = ifnet_allocate_extended(&init, &ifp);
	if (error != 0) {
		printf("annibale-ipa: failed to allocate pdp_ip0 (err=%d)\n", error);
		return;
	}
	ifnet_set_capabilities_enabled(ifp, 0, -1);
	ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
	ifnet_set_baudrate(ifp, 1000ULL * 1000ULL * 1000ULL);
	ifnet_set_mtu(ifp, IPA_DEFAULT_MTU);
	ifnet_set_flags(ifp, IFF_BROADCAST | IFF_MULTICAST | IFF_SIMPLEX, 0xffff);
	ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
	ifnet_set_offload(ifp, 0);

	error = ifnet_attach(ifp, NULL);
	if (error != 0) {
		printf("annibale-ipa: failed to attach pdp_ip0 (err=%d)\n", error);
		ifnet_release(ifp);
		return;
	}
	ifnet_set_lladdr(ifp, ipa_lladdr, ETHER_ADDR_LEN);
	bpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);
	ipa_ifp = ifp;
	printf("annibale-ipa: pdp_ip0 attached (mux_id=%u, mtu=%u)\n",
	    ipa_mux_id, IPA_DEFAULT_MTU);

	if (PE_parse_boot_argn("ipa_data", &ipa_data_arg, sizeof(ipa_data_arg)) && ipa_data_arg == 1) {
		ipa_data_bringup();
	}
}

#include "annibale_ipa_route.inc"
/* ---- Shared SM8750 TrustZone PAS .mdt + .bNN firmware loader (for IPA & MPSS) ---------------------- */

#define SCM_64                  (1ULL << 30)
#define SCM_SIP                 (2ULL << 24)
#define SCM_CALL(svc, cmd)      ((uint64_t)(svc) << 8 | (cmd))
#define SCM_PAS_INIT_IMAGE      SCM_CALL(2, 1)
#define SCM_PAS_MEM_SETUP       SCM_CALL(2, 2)
#define SCM_PAS_AUTH_AND_RESET  SCM_CALL(2, 5)
#define SCM_PAS_SHUTDOWN        SCM_CALL(2, 6)
#define SCM_MP_ASSIGN           SCM_CALL(0xc, 0x16)
#define SCM_MP_ASSIGN_ARGINFO   0x1117ULL
#define QCOM_VMID_HLOS          3u
#define QCOM_PERM_RW            6u
#define QCOM_PERM_RWX           7u

struct ipa_elf32_phdr {
	uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

static int64_t
annibale_tz_smc(uint64_t fn, uint64_t arginfo, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t *res1_out, bool *terminal)
{
	uint64_t x0 = fn | SCM_SIP | SCM_64;
	uint64_t x1 = arginfo, x2 = a0, x3 = a1, x4 = a2, x5 = a3, x6 = 0;
	unsigned ebusy_tries = 0;

	for (unsigned tries = 0; tries < 2000; tries++) {
		register uint64_t rx0 __asm__("x0") = x0;
		register uint64_t rx1 __asm__("x1") = x1;
		register uint64_t rx2 __asm__("x2") = x2;
		register uint64_t rx3 __asm__("x3") = x3;
		register uint64_t rx4 __asm__("x4") = x4;
		register uint64_t rx5 __asm__("x5") = x5;
		register uint64_t rx6 __asm__("x6") = x6;
		register uint64_t rx7 __asm__("x7") = 0;

		__asm__ volatile("smc #0"
		    : "+r"(rx0), "+r"(rx1), "+r"(rx2), "+r"(rx3), "+r"(rx4), "+r"(rx5), "+r"(rx6), "+r"(rx7)
		    :
		    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		if (rx0 == 1) {
			x0 = 1ULL;
			x1 = arginfo;
			x2 = a0;
			x3 = a1;
			x4 = a2;
			x5 = a3;
			x6 = rx6;
			delay_for_interval(1, NSEC_PER_MSEC);
			continue;
		}
		/* WAITQ_SLEEP needs a wake and resume. Tracked PAS calls retain ownership on unknown replies. */
		bool retry_legacy = terminal == NULL &&
		    (rx0 == 2 || rx0 == 6 || (int64_t)rx0 == -6 || (int64_t)rx0 == -13);
		bool retry_busy = (int64_t)rx0 == -12 && ebusy_tries < 120u;
		/* SM8750 PAS_SHUTDOWN replies -3145800 (0xffcfffb8, -0x300048) while the TZ wait queue
		 * sleeps. The call has not settled and still owns the PAS transaction, so re-issue it until
		 * firmware wakes and returns a terminal result; crash recovery then completes AOSS load_state
		 * off, drops the proxy votes and frees the MPSS SMEM lock. This applies to tracked calls
		 * (terminal != NULL) as well, bounded by the outer loop. MiCode SM8750 qcom_scm WAITQ sleep/wake. */
		bool retry_waitq = (int64_t)rx0 == -3145800;
		if (retry_legacy || retry_busy || retry_waitq) {
			if (retry_busy) {
				ebusy_tries++;
			}
			x0 = fn | SCM_SIP | SCM_64;
			x1 = arginfo;
			x2 = a0;
			x3 = a1;
			x4 = a2;
			x5 = a3;
			x6 = 0;
			delay_for_interval(retry_busy ? 30 : 1, NSEC_PER_MSEC);
			continue;
		}
		if (res1_out != NULL) {
			*res1_out = rx1;
		}
		if (terminal != NULL) {
			/* Qualcomm SCM success and its documented terminal errors (-1 through -5). */
			*terminal = (int64_t)rx0 <= 0 && (int64_t)rx0 >= -5;
		}
		return (int64_t)rx0;
	}
	if (res1_out != NULL) {
		*res1_out = 0;
	}
	if (terminal != NULL) {
		*terminal = false;
	}
	return -1;
}

extern bool annibale_ufs_fat16_fw_read(const char *name, uint64_t *size_out, volatile void *dst_buf, uint64_t dst_cap);

int64_t
annibale_tz_pas_is_supported(uint32_t pas_id, uint64_t *res1_out)
{
	return annibale_tz_smc(SCM_CALL(2, 7), 1u, pas_id, 0, 0, 0, res1_out, NULL);
}

int64_t
annibale_tz_pas_auth_reset_detail(uint32_t pas_id, uint64_t *res1_out, bool *terminal)
{
	return annibale_tz_smc(SCM_PAS_AUTH_AND_RESET, 1u, pas_id, 0, 0, 0, res1_out, terminal);
}

int64_t
annibale_tz_pas_shutdown(uint32_t pas_id, uint64_t *res1_out, bool *terminal)
{
	return annibale_tz_smc(SCM_PAS_SHUTDOWN, 1u, pas_id, 0, 0, 0, res1_out, terminal);
}

static uint8_t *
annibale_read_fw_override(const char *name, uint64_t *size_out, bool *needs_free_out)
{
	static const char *const fw_dirs[] = { "/fw", "/annibale/fw", "/System/Volumes/iOS/fw" };
	const uint8_t *img_data;
	vfs_context_t ctx;

	*size_out = 0;
	*needs_free_out = false;
	img_data = annibale_image_file("fw", name, size_out, NULL);
	if (img_data != NULL && *size_out > 0) {
		return __DECONST(uint8_t *, img_data);
	}
	if (rootvnode != NULLVP) {
		ctx = vfs_context_kernel();
		for (unsigned d = 0; d < sizeof(fw_dirs) / sizeof(fw_dirs[0]); d++) {
			char path[96];
			vnode_t vp = NULLVP;
			struct vnode_attr va;
			uint8_t *buf;
			int resid = 0, err;

			snprintf(path, sizeof(path), "%s/%s", fw_dirs[d], name);
			if (vnode_lookup(path, 0, &vp, ctx) != 0) {
				continue;
			}
			VATTR_INIT(&va);
			VATTR_WANTED(&va, va_data_size);
			if (vnode_getattr(vp, &va, ctx) != 0 || va.va_data_size == 0 || va.va_data_size > 0x0f600000ULL) {
				vnode_put(vp);
				continue;
			}
			buf = kalloc_data(va.va_data_size, Z_WAITOK);
			if (buf == NULL) {
				vnode_put(vp);
				return NULL;
			}
			err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)va.va_data_size, 0, UIO_SYSSPACE, 0,
			    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
			vnode_put(vp);
			if (err == 0 && resid == 0) {
				*size_out = va.va_data_size;
				*needs_free_out = true;
				return buf;
			}
			kfree_data(buf, va.va_data_size);
		}
	}
	return NULL;
}

static uint8_t *
annibale_read_fw_file(const char *name, uint64_t *size_out, uint64_t *alloc_sz_out)
{
	bool needs_free;
	uint8_t *buf = annibale_read_fw_override(name, size_out, &needs_free);
	uint64_t capacity = 0;

	*alloc_sz_out = needs_free ? *size_out : 0;
	if (buf != NULL) {
		return buf;
	}
	if (annibale_ufs_fat16_fw_read(name, &capacity, NULL, 0) && capacity > 0 && capacity <= 0x400000ULL) {
		buf = kalloc_data(capacity, Z_WAITOK);
		if (buf != NULL) {
			/* The FAT read can fall back to another partition and report a different size. */
			if (annibale_ufs_fat16_fw_read(name, size_out, buf, capacity)) {
				*alloc_sz_out = capacity;
				return buf;
			}
			kfree_data(buf, capacity);
		}
	}
	return NULL;
}

static void
ipa_wcomb_copy(volatile uint8_t *dst, const uint8_t *src, uint32_t len)
{
	uint32_t i = 0;

	while (i < len && (((uintptr_t)(dst + i)) & 7UL) != 0) {
		dst[i] = src[i];
		i++;
	}
	while (i + 8u <= len) {
		uint64_t w;
		memcpy(&w, src + i, sizeof(w));
		*(volatile uint64_t *)(dst + i) = w;
		i += 8u;
	}
	while (i < len) {
		dst[i] = src[i];
		i++;
	}
}

static void
ipa_wcomb_zero(volatile uint8_t *dst, uint32_t len)
{
	uint32_t i = 0;

	while (i < len && (((uintptr_t)(dst + i)) & 7UL) != 0) {
		dst[i++] = 0;
	}
	while (i + 8u <= len) {
		*(volatile uint64_t *)(dst + i) = 0ULL;
		i += 8u;
	}
	while (i < len) {
		dst[i++] = 0;
	}
}

#define IPA_CARVEOUT_MAP_CHUNK  0x00400000ULL

static vm_offset_t
ipa_carveout_map_range(uint64_t phys, uint64_t len, vm_size_t *map_sz_out, uint64_t *va_off_out)
{
	uint64_t pa_start, pa_end, span_sz;
	vm_size_t map_sz;

	if (len == 0 || len > UINT64_MAX - (uint64_t)PAGE_MASK ||
	    phys > UINT64_MAX - len - (uint64_t)PAGE_MASK) {
		return 0;
	}
	pa_start = phys & ~(uint64_t)PAGE_MASK;
	pa_end = (phys + len + (uint64_t)PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	span_sz = pa_end - pa_start;
	map_sz = (vm_size_t)span_sz;
	if (pa_end <= pa_start || (uint64_t)map_sz != span_sz) {
		return 0;
	}
	*map_sz_out = map_sz;
	*va_off_out = phys - pa_start;
	return ml_io_map_unmappable((vm_offset_t)pa_start, map_sz, VM_WIMG_WCOMB);
}

static bool
ipa_carveout_copy(uint64_t phys, const uint8_t *src, uint32_t len)
{
	uint32_t done = 0;

	while (done < len) {
		uint32_t chunk = len - done;
		vm_size_t map_sz = 0;
		uint64_t va_off = 0;
		vm_offset_t va;

		if (chunk > IPA_CARVEOUT_MAP_CHUNK) {
			chunk = (uint32_t)IPA_CARVEOUT_MAP_CHUNK;
		}
		va = ipa_carveout_map_range(phys + done, chunk, &map_sz, &va_off);
		if (va == 0) {
			return false;
		}
		ipa_wcomb_copy((volatile uint8_t *)(va + va_off), src + done, chunk);
		__builtin_arm_dsb(0xf);
		ml_io_unmap(va, map_sz);
		done += chunk;
	}
	return true;
}

static bool
ipa_carveout_zero(uint64_t phys, uint64_t len)
{
	uint64_t done = 0;

	while (done < len) {
		uint64_t rem = len - done;
		uint32_t chunk = rem > IPA_CARVEOUT_MAP_CHUNK ?
		    (uint32_t)IPA_CARVEOUT_MAP_CHUNK : (uint32_t)rem;
		vm_size_t map_sz = 0;
		uint64_t va_off = 0;
		vm_offset_t va;

		va = ipa_carveout_map_range(phys + done, chunk, &map_sz, &va_off);
		if (va == 0) {
			return false;
		}
		ipa_wcomb_zero((volatile uint8_t *)(va + va_off), chunk);
		__builtin_arm_dsb(0xf);
		ml_io_unmap(va, map_sz);
		done += chunk;
	}
	return true;
}

static bool
ipa_carveout_read32(uint64_t phys, uint32_t *val_out)
{
	vm_size_t map_sz = 0;
	uint64_t va_off = 0;
	vm_offset_t va = ipa_carveout_map_range(phys, sizeof(uint32_t), &map_sz, &va_off);

	if (va == 0) {
		return false;
	}
	*val_out = *(volatile const uint32_t *)(va + va_off);
	ml_io_unmap(va, map_sz);
	return true;
}

static int64_t
pas_init_try(uint32_t pas, uint64_t hdr_pa, uint64_t *res1, bool *terminal)
{
	return annibale_tz_smc(SCM_PAS_INIT_IMAGE, 2u | (2u << 6), pas, hdr_pa, 0, 0, res1, terminal);
}

bool
annibale_fw_exists(const char *name)
{
	uint64_t sz = 0;
	bool need_free = false;
	uint8_t *buf;

	if (annibale_ufs_fat16_fw_read(name, &sz, NULL, 0) && sz > 0) {
		return true;
	}
	buf = annibale_read_fw_override(name, &sz, &need_free);
	if (buf == NULL) {
		return false;
	}
	if (need_free) {
		kfree_data(buf, sz);
	}
	return true;
}

#define IPA_TZ_HDR_SLOTS        3u
#define IPA_TZ_HDR_SLOT_SZ      0x10000u

static vm_offset_t ipa_tz_hdr_va[IPA_TZ_HDR_SLOTS];
static uint64_t ipa_tz_hdr_pa[IPA_TZ_HDR_SLOTS];

static bool
ipa_ensure_tz_hdr_pages(void)
{
	vm_offset_t va[IPA_TZ_HDR_SLOTS] = { 0 };
	uint64_t pa[IPA_TZ_HDR_SLOTS] = { 0 };
	bool from_lowdma = false;
	uint64_t low = 0, mb = 0;

	lck_mtx_lock(&ipa_lock);
	if (ipa_tz_hdr_va[0] != 0 && ipa_tz_hdr_va[1] != 0 && ipa_tz_hdr_va[2] != 0) {
		lck_mtx_unlock(&ipa_lock);
		return true;
	}
	lck_mtx_unlock(&ipa_lock);

	/* SM8750 TZ PAS rejects metadata headers >= 4 GiB and pins f120=1 SHM bridges until AUTH_AND_RESET. */
	if (PE_parse_boot_argn("lowdma", &low, sizeof(low)) &&
	    PE_parse_boot_argn("lowdma_mb", &mb, sizeof(mb)) &&
	    low >= 0x80000000ULL && mb >= 32 && mb <= 1024) {
		uint64_t pool_sz = IPA_TZ_HDR_SLOTS * (uint64_t)IPA_TZ_HDR_SLOT_SZ;
		uint64_t low_end = low + (mb << 20);
		uint64_t base_pa = low_end - pool_sz;

		if (low_end <= 0x100000000ULL && base_pa >= low + 0x02000000ULL) {
			vm_offset_t mapped = ml_io_map_unmappable((vm_offset_t)base_pa,
			    (vm_size_t)pool_sz, VM_WIMG_DEFAULT);
			if (mapped != 0) {
				for (unsigned s = 0; s < IPA_TZ_HDR_SLOTS; s++) {
					va[s] = mapped + s * IPA_TZ_HDR_SLOT_SZ;
					pa[s] = base_pa + s * IPA_TZ_HDR_SLOT_SZ;
				}
				from_lowdma = true;
			}
		}
	}

	if (!from_lowdma) {
		ppnum_t max_pnum_4g = (ppnum_t)(0xffffffffULL >> PAGE_SHIFT);

		for (unsigned s = 0; s < IPA_TZ_HDR_SLOTS; s++) {
			vm_offset_t sva = 0;
			uint64_t p0 = 0;
			bool contig = true;

			if (kmem_alloc_contig(kernel_map, &sva, IPA_TZ_HDR_SLOT_SZ, PAGE_MASK, max_pnum_4g, 0,
			    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS &&
			    kmem_alloc_contig(kernel_map, &sva, IPA_TZ_HDR_SLOT_SZ, PAGE_MASK, 0, 0,
			    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				for (unsigned k = 0; k < s; k++) {
					kmem_free(kernel_map, va[k], IPA_TZ_HDR_SLOT_SZ);
				}
				return false;
			}
			p0 = kvtophys(sva);
			if (p0 == 0 || (p0 & 0xfffULL) != 0) {
				contig = false;
			}
			for (uint32_t p = 0; contig && p < IPA_TZ_HDR_SLOT_SZ; p += 4096u) {
				if (kvtophys(sva + p) != p0 + p) {
					contig = false;
				}
			}
			if (!contig) {
				kmem_free(kernel_map, sva, IPA_TZ_HDR_SLOT_SZ);
				for (unsigned k = 0; k < s; k++) {
					kmem_free(kernel_map, va[k], IPA_TZ_HDR_SLOT_SZ);
				}
				return false;
			}
			va[s] = sva;
			pa[s] = p0;
		}
	}

	lck_mtx_lock(&ipa_lock);
	if (ipa_tz_hdr_va[0] == 0) {
		for (unsigned s = 0; s < IPA_TZ_HDR_SLOTS; s++) {
			ipa_tz_hdr_va[s] = va[s];
			ipa_tz_hdr_pa[s] = pa[s];
			va[s] = 0;
		}
		printf("annibale-ipa: tz hdr %s slots pa0=%#llx pa1=%#llx pa2=%#llx sz=%#x\n",
		    from_lowdma ? "lowdma" : "kmem",
		    ipa_tz_hdr_pa[0], ipa_tz_hdr_pa[1], ipa_tz_hdr_pa[2], IPA_TZ_HDR_SLOT_SZ);
	}
	lck_mtx_unlock(&ipa_lock);
	if (va[0] != 0) {
		if (from_lowdma) {
			ml_io_unmap(va[0], IPA_TZ_HDR_SLOTS * IPA_TZ_HDR_SLOT_SZ);
		} else {
			for (unsigned s = 0; s < IPA_TZ_HDR_SLOTS; s++) {
				if (va[s] != 0) {
					kmem_free(kernel_map, va[s], IPA_TZ_HDR_SLOT_SZ);
				}
			}
		}
	}
	return true;
}

struct tz_assign_mem {
	uint64_t addr;
	uint64_t size;
};

struct tz_assign_perm {
	uint32_t vmid;
	uint32_t perm;
	uint64_t ctx;
	uint32_t ctx_size;
	uint32_t pad;
};

int64_t
annibale_tz_assign_mem_perms(uint64_t region_pa, uint64_t region_sz,
    const uint32_t *dst_vmids, const uint32_t *dst_perms, uint32_t dst_cnt, uint64_t *res1_out)
{
	if (res1_out != NULL) {
		*res1_out = 0;
	}
	if (region_sz == 0 || dst_vmids == NULL || dst_perms == NULL ||
	    dst_cnt == 0u || dst_cnt > 4u || !ipa_ensure_tz_hdr_pages()) {
		return -1;
	}

	lck_mtx_lock(&ipa_lock);
	vm_offset_t va = ipa_tz_hdr_va[2];
	uint64_t pa = ipa_tz_hdr_pa[2];
	uint64_t src_pa = pa + 0x000ULL, mem_pa = pa + 0x040ULL;
	uint64_t dst_pa = pa + 0x080ULL, ext_pa = pa + 0x100ULL;
	uint32_t src_vmid = QCOM_VMID_HLOS;
	struct tz_assign_mem mem = { .addr = region_pa, .size = region_sz };
	struct tz_assign_perm dst[4] = { 0 };
	uint64_t dst_sz = (uint64_t)dst_cnt * sizeof(struct tz_assign_perm);
	for (uint32_t i = 0; i < dst_cnt; i++) {
		dst[i].vmid = dst_vmids[i];
		dst[i].perm = dst_perms[i];
	}
	uint64_t ext[7] = { 4ULL, dst_pa, dst_sz, 0ULL, 0ULL, 0ULL, 0ULL };

	bzero((void *)va, 0x200u);
	memcpy((void *)(va + 0x000u), &src_vmid, sizeof(src_vmid));
	memcpy((void *)(va + 0x040u), &mem, sizeof(mem));
	memcpy((void *)(va + 0x080u), dst, (size_t)dst_sz);
	memcpy((void *)(va + 0x100u), ext, sizeof(ext));
	for (uint32_t off = 0; off < 0x200u; off += 64u) {
		uintptr_t line = (uintptr_t)va + off;
		__asm__ volatile("dc civac, %0" :: "r"(line) : "memory");
	}
	__builtin_arm_dsb(0xf);

	int64_t rc = annibale_tz_smc(SCM_MP_ASSIGN, SCM_MP_ASSIGN_ARGINFO, mem_pa, 16ULL, src_pa, ext_pa, res1_out, NULL);
	lck_mtx_unlock(&ipa_lock);
	return rc;
}

int64_t
annibale_tz_assign_mem(uint64_t region_pa, uint64_t region_sz, uint32_t peer_vmid, bool shared, uint64_t *res1_out)
{
	/* Match qcom_q6v5_pas.ko sun_mpss_resource (region_assign_shared=0): exclusive peer or HLOS+peer. */
	uint32_t vmids[2] = { shared ? QCOM_VMID_HLOS : peer_vmid, peer_vmid };
	uint32_t perms[2] = { QCOM_PERM_RW, QCOM_PERM_RW };
	return annibale_tz_assign_mem_perms(region_pa, region_sz, vmids, perms, shared ? 2u : 1u, res1_out);
}

#include "annibale_ipa_mdt.inc"
#include "annibale_ipa_rx_status.inc"
#include "annibale_ipa_gsi.inc"
#include "annibale_ipa_ep.inc"
#include "annibale_ipa_tx.inc"
#include "annibale_ipa_dpm.inc"
#include "annibale_ipa_rx_poll.inc"
#include "annibale_ipa_smmu.inc"
#include "annibale_ipa_bringup.inc"
#include "annibale_ipa_data.inc"
