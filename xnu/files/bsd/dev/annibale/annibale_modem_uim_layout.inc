/* Legacy and extended status use the same packed card/application records. */
struct uim_card_layout {
	const uint8_t *gw, *one_x, *cards;
	uint8_t ngw, n1x, ncards;
	uint16_t cards_len;
};

static bool
modem_uim_card_layout(const uint8_t *v, uint16_t n, bool extended, struct uim_card_layout *out)
{
	if (v == NULL || n < (extended ? 3u : 9u)) {
		return false;
	}
	size_t off = 0;
	struct uim_card_layout l = {0};
	if (extended) {
		l.ngw = v[off++];
		if (l.ngw > 5 || 2u * l.ngw >= n - off) {
			return false;
		}
		l.gw = v + off;
		off += 2u * l.ngw;
		l.n1x = v[off++];
		if (l.n1x > 5 || 2u * l.n1x >= n - off) {
			return false;
		}
		l.one_x = v + off;
		off += 2u * l.n1x;
	} else {
		l.gw = v;
		l.one_x = v + 2;
		l.ngw = l.n1x = 2;
		off = 8;
	}
	l.ncards = v[off++];
	if (l.ncards > (extended ? 5 : 2)) {
		return false;
	}
	l.cards = v + off;
	l.cards_len = (uint16_t)(n - off);
	for (unsigned s = 0; s < l.ncards; s++) {
		if (n - off < 6 || v[off + 5] > (extended ? 20 : 8)) {
			return false;
		}
		unsigned apps = v[off + 5];
		off += 6;
		for (unsigned a = 0; a < apps; a++) {
			if (n - off < 14 || v[off + 6] > 32 || n - off < 14u + v[off + 6]) {
				return false;
			}
			off += 14u + v[off + 6];
		}
	}
	if (off != n) {
		return false;
	}
	*out = l;
	return true;
}

static uint16_t
modem_uim_session_index(const uint8_t *v, unsigned count, unsigned role, bool extended)
{
	if (role >= count) {
		return 0xffffu;
	}
	v += (extended ? 2u : 4u) * role;
	return v[0] | ((uint16_t)v[1] << 8);
}

static bool
modem_uim_layout_agrees(const struct uim_card_layout *legacy, const struct uim_card_layout *extended)
{
	for (unsigned r = 0; r < 2; r++) {
		if (modem_uim_session_index(legacy->gw, legacy->ngw, r, false) !=
		    modem_uim_session_index(extended->gw, extended->ngw, r, true) ||
		    modem_uim_session_index(legacy->one_x, legacy->n1x, r, false) !=
		    modem_uim_session_index(extended->one_x, extended->n1x, r, true)) {
			return false;
		}
	}
	/* A full legacy projection may omit extra slots, but must match its slot records. */
	return legacy->ncards <= extended->ncards && legacy->cards_len <= extended->cards_len &&
	       memcmp(legacy->cards, extended->cards, legacy->cards_len) == 0;
}
