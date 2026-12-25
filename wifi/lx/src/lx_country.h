/*
 * What the access points around say of the country they are in, and which country the radio is to
 * keep to by that. No driver or kernel call is made here: tools/tests/test-lx-country.py compiles
 * this file for the host.
 */
#ifndef _LX_COUNTRY_H_
#define _LX_COUNTRY_H_

#define LX_COUNTRY_ELEMENT	7
#define LX_COUNTRIES_MOST	16

struct lx_country_votes {
	struct {
		uint8_t alpha2[2];
		uint8_t votes;			/* (no more access points are kept than HEARD_MOST: 128) */
	} of[LX_COUNTRIES_MOST];
	unsigned count;
};

/*
 * One access point's country element, or NULL if its beacon has none (IEEE 802.11-2020, 9.4.2.8): two letters of
 * ISO 3166, the environment, then a triplet of first channel, channels and power at the least. "XX" is no country.
 */
static inline void
lx_country_vote(struct lx_country_votes *votes, const uint8_t *element)
{
	unsigned i;

	if (element == NULL || element[1] < 6 || element[2] < 'A' || element[2] > 'Z' || element[3] < 'A' || element[3] > 'Z' ||
	    (element[2] == 'X' && element[3] == 'X')) {
		return;
	}
	for (i = 0; i < votes->count && memcmp(votes->of[i].alpha2, element + 2, 2) != 0; i++) {
	}
	if (i == LX_COUNTRIES_MOST) {
		return;
	}
	if (i == votes->count) {
		votes->count++;
		memcpy(votes->of[i].alpha2, element + 2, 2);
		votes->of[i].votes = 0;
	}
	votes->of[i].votes++;
}

/*
 * The country to give the radio next, or NULL to leave it as it is. More access points must name it than name any
 * other: one that was set up for another country does not take the radio there, and does not make it go back and
 * forth. `asked` is what the radio was given last: a country the firmware does not know ("EU" is in some beacons)
 * leaves the domain as it was, and is not asked for again after every scan.
 */
static inline const uint8_t *
lx_country_next(const struct lx_country_votes *votes, const uint8_t now[2], const uint8_t asked[2])
{
	const uint8_t *best = NULL;
	unsigned most = 0;

	for (unsigned i = 0; i < votes->count; i++) {
		if (votes->of[i].votes > most) {
			most = votes->of[i].votes;
			best = votes->of[i].alpha2;
		} else if (votes->of[i].votes == most) {
			best = NULL;
		}
	}
	return (best == NULL || memcmp(best, now, 2) == 0 || memcmp(best, asked, 2) == 0 ? NULL : best);
}

#endif
