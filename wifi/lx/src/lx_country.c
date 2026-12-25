/*
 * The country the radio keeps to. It starts with ANNIBALE_STA_COUNTRY (ath12k/lx_pci.c: probe()), and
 * after a scan follows what the access points heard say in their beacons. The firmware's own search
 * for the country (802.11d) is not used: it starts with the first scan, and that scan took seconds longer.
 */
#include "lx_80211.h"
#include "lx_country.h"

void
lx_country_follow(struct lx_radio *radio)
{
	struct lx_country_votes votes = { .count = 0 };
	const uint8_t *next;
	uint8_t now[2] = { 0, 0 };

	lx_os_lock();
	for (unsigned i = 0; i < radio->heard_count; i++) {
		lx_country_vote(&votes, lx_element(radio->heard[i].elements, radio->heard[i].elements_length, LX_COUNTRY_ELEMENT));
	}
	if (radio->regd != NULL) {		/* (whoever replaces it takes the lock before the old one is freed) */
		memcpy(now, radio->regd->alpha2, sizeof(now));
	}
	lx_os_unlock();
	if ((next = lx_country_next(&votes, now, radio->country_asked)) == NULL) {
		return;
	}
	lx_tell("lx: the access points around say they are in \"%c%c\": the radio is given that country\n", next[0], next[1]);
	if (lx_ath12k_set_country(&radio->hw, next) == 0) {
		memcpy(radio->country_asked, next, sizeof(radio->country_asked));
	}
}
