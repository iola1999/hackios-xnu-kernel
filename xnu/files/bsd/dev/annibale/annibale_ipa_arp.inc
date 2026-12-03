/* Synthesize an ARP reply for the point-to-point cellular gateway so IPv4 routes over Ethernet framing. */
static void
ipa_handle_arp(const uint8_t *frame, size_t len)
{
	uint8_t reply[42];
	uint32_t target_ip;

	if (len < 42 || frame[14] != 0x00 || frame[15] != 0x01 ||
	    frame[16] != 0x08 || frame[17] != 0x00 ||
	    frame[20] != 0x00 || frame[21] != 0x01) {
		return;
	}
	memcpy(&target_ip, frame + 38, sizeof(target_ip));
	lck_mtx_lock(&ipa_lock);
	bool local = ntohl(target_ip) == ipa_state.ipv4_addr;
	lck_mtx_unlock(&ipa_lock);
	if (local) {
		return;
	}
	memcpy(reply, frame + 6, 6);
	memcpy(reply + 6, ipa_gw_mac, 6);
	reply[12] = 0x08;
	reply[13] = 0x06;
	memcpy(reply + 14, frame + 14, 6);
	reply[20] = 0x00;
	reply[21] = 0x02; /* ARP reply */
	memcpy(reply + 22, ipa_gw_mac, 6);
	memcpy(reply + 28, frame + 38, 4); /* target IP becomes sender IP */
	memcpy(reply + 32, frame + 22, 10);
	ipa_inject_ether_rx(reply, sizeof(reply));
}
