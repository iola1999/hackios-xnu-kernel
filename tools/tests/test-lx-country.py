#!/usr/bin/env python3
"""Check the country the Wi-Fi radio keeps to (wifi/lx/src/lx_country.h, lx_country.c) and the channels it leaves.

The first part reads country elements with the real lx_element() and chooses. The second runs lx_country_follow() over
a list of access points and counts what the driver is asked. The third needs ath12k's source: a domain goes through
regd_apply(), the driver's ath12k_regd_update() with our patch, and ath12k_reg_update_chan_list(), and the channels the
firmware is given are counted: China's 5 GHz channels must all be among them although the radio has 6 GHz and China none.
"""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
lx = root / "wifi/lx/src"
layer = (lx / "lx_80211.c").read_text()
driver = root / "xnu-deps/build/ath12k/src/ath12k"
patch = root / "wifi/lx/ath12k/patches/0012-keep-5ghz-range-without-6ghz.patch"


def function(source, name):
    start = re.search(r"^(?:\w[\w \*]*\s\**)?" + name + r"\([^;]*?\)\n\{", source, re.M | re.S).start()
    if source[start:].startswith(name):
        start = source.rindex("\n", 0, start - 1) + 1
    return source[start:source.index("\n}", start) + 2] + "\n"


rule = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define ELEMENTS_MOST 64
#define HEARD_MOST 128
struct ieee80211_hw { int unused; };
struct lx_heard { uint16_t elements_length; uint8_t elements[ELEMENTS_MOST]; };
struct domain { char alpha2[3]; };
struct lx_radio {
	struct ieee80211_hw hw;
	struct domain *regd;
	uint8_t country_asked[2];
	unsigned heard_count;
	struct lx_heard heard[HEARD_MOST];
};
static int locked, given, send_error;
static char last[3];
static void lx_os_lock(void) { assert(!locked++); }
static void lx_os_unlock(void) { assert(!--locked); }
static void lx_tell(const char *format, ...) { assert(!locked); }
static int lx_ath12k_set_country(struct ieee80211_hw *hw, const uint8_t *alpha2) {
	assert(!locked);
	given++;
	memcpy(last, alpha2, 2);
	return send_error;
}
""" + function(layer, "lx_element") + (lx / "lx_country.h").read_text() + \
    (lx / "lx_country.c").read_text().replace('#include "lx_80211.h"\n#include "lx_country.h"\n', "") + r"""
static struct domain domain;
static struct lx_radio radio = { .regd = &domain };

/* an access point: its name, its channel, and the country element, if it is to have one, of that length */
static void
hear(const char *country, unsigned length)
{
	struct lx_heard *h = &radio.heard[radio.heard_count++];
	uint8_t *e = h->elements;

	memcpy(e, "\0\4test\3\1\6", 9);
	h->elements_length = 9;
	if (country != NULL) {
		e[9] = 7;
		e[10] = (uint8_t)length;
		memcpy(e + 11, country, 2);
		memcpy(e + 13, " \1\15\24", 4);
		h->elements_length += 2 + length;
	}
}
static void forget(void) { memset(radio.heard, 0, sizeof(radio.heard)); radio.heard_count = 0; }
static void
start(const char *now)
{
	forget();
	memset(radio.country_asked, 0, 2);
	strcpy(domain.alpha2, now);
	given = send_error = 0;
	last[0] = 0;
}
/* a scan is over: what the driver has been asked in all, and the last country */
static void
scan(int asked, const char *country)
{
	lx_country_follow(&radio);
	assert(given == asked && strcmp(last, country) == 0);
}

int
main(void)
{
	/* nobody heard; nobody names a country; the radio's own is named, once and by many */
	start("CN"); scan(0, "");
	hear(NULL, 0); hear(NULL, 0); scan(0, "");
	hear("CN", 6); scan(0, "");
	for (int i = 0; i < 100; i++) hear("CN", 6);
	scan(0, "");

	/* another country: asked for once, before its domain has come and after */
	start("CN"); hear(NULL, 0); hear("US", 6); scan(1, "US"); scan(1, "US");
	strcpy(domain.alpha2, "US"); scan(1, "US");
	/* ... and back */
	forget(); hear("CN", 6); scan(2, "CN"); strcpy(domain.alpha2, "CN"); scan(2, "CN");

	/* one access point set up for elsewhere, in any order, moves nothing; nor does a draw */
	start("CN"); hear("US", 6); hear("CN", 6); hear("CN", 6); scan(0, "");
	start("CN"); hear("US", 6); hear("CN", 6); scan(0, "");
	start("CN"); hear("US", 6); hear("JP", 6); scan(0, "");
	start("CN"); hear("US", 6); hear("JP", 6); hear("JP", 6); hear("CN", 6); scan(1, "JP");

	/* no country: too short, cut off by the end of the frame, "XX", not two capital letters */
	start("CN"); hear("US", 5); hear("US", 3); hear("US", 0); scan(0, "");
	start("CN"); hear("US", 6); radio.heard[0].elements_length--; scan(0, "");
	start("CN"); hear("XX", 6); scan(0, ""); hear("us", 6); scan(0, ""); hear("00", 6); hear("\0\0", 6); scan(0, "");
	start("CN"); hear("US", 6); radio.heard[0].elements_length = 0; scan(0, "");

	/* the firmware does not know the country, and its domain stays: not asked for after every scan, another one is */
	start("CN"); hear("EU", 6); hear("EU", 6); scan(1, "EU"); scan(1, "EU");
	forget(); hear("DE", 6); scan(2, "DE");
	/* the command did not go out: asked for again */
	start("CN"); send_error = -11; hear("US", 6); scan(1, "US"); send_error = 0; scan(2, "US"); scan(2, "US");
	/* the country given at the start did not come through: the beacons ask for it */
	start("US"); hear("CN", 6); scan(1, "CN");
	radio.regd = NULL; memset(radio.country_asked, 0, 2); scan(2, "CN");
	radio.regd = &domain;

	/* more countries than there is room for */
	start("CN");
	for (int i = 0; i < 26; i++) hear((char[]){ 'A', (char)('A' + i), 0 }, 6);
	hear("CN", 6); scan(0, "");
	puts("the country of the beacons: ok");
	return 0;
}
"""


def run(work, name, code, *flags):
    (work / (name + ".c")).write_text(code)
    subprocess.run(["/usr/bin/cc", "-std=gnu11", "-Wall", "-Werror", "-Wno-unused-function", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-o", work / name, work / (name + ".c"), *flags], check=True)
    subprocess.run([work / name], check=True)


with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    run(work, "rule", rule)
    if not (driver / "reg.c").is_file():
        print("SKIP the channels: run tools/mk-ath12k.sh fetch first")
        raise SystemExit(77)
    (work / "reg.c").write_text((driver / "reg.c").read_text())
    if "sbands[NL80211_BAND_5GHZ].channels" not in (work / "reg.c").read_text():
        subprocess.run(["patch", "-s", "--fuzz=0", "-p1", "-d", work, "-i", patch], check=True)
    reg = (work / "reg.c").read_text()
    update = function(reg, "ath12k_regd_update")
    ranges = update[update.index("\tsupported_bands = "):update.index("\t/* If one of the radios within ah has already")]
    listed = function(reg, "ath12k_reg_update_chan_list")
    listed = listed[listed.index("\tbands = "):listed.index("\tif (!num_channels)")]
    channels = r"""
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32;
enum nl80211_band { NL80211_BAND_2GHZ, NL80211_BAND_5GHZ, NL80211_BAND_60GHZ, NL80211_BAND_6GHZ, NUM_NL80211_BANDS };
enum { WMI_HOST_WLAN_2GHZ_CAP = 1, WMI_HOST_WLAN_5GHZ_CAP = 2, ATH12K_DBG_MAC };
enum { IEEE80211_CHAN_DISABLED = 1, IEEE80211_CHAN_NO_IR = 2, IEEE80211_CHAN_RADAR = 4, IEEE80211_CHAN_NO_80MHZ = 8,
       IEEE80211_CHAN_NO_160MHZ = 16 };
enum { NL80211_RRF_NO_IR = 1, NL80211_RRF_DFS = 2, NL80211_RRF_AUTO_BW = 4, NL80211_RRF_NO_80MHZ = 8, NL80211_RRF_NO_160MHZ = 16 };
#define MHZ_TO_KHZ(f) ((f) * 1000)
#define KHZ_TO_MHZ(f) ((f) / 1000)
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define ath12k_dbg(...) ((void)0)
struct linuxkpi_ieee80211_channel { unsigned center_freq, flags, orig_flags; int max_power, orig_mpwr, max_reg_power, max_antenna_gain; };
struct ieee80211_supported_band { int n_channels; struct linuxkpi_ieee80211_channel *channels; };
struct ieee80211_reg_rule {
	unsigned flags;
	struct { int start_freq_khz, end_freq_khz, max_bandwidth_khz; } freq_range;
	struct { int max_eirp, max_antenna_gain; } power_rule;
};
struct linuxkpi_ieee80211_regdomain { int n_reg_rules; char alpha2[3]; struct ieee80211_reg_rule reg_rules[8]; };
struct wiphy { struct ieee80211_supported_band *bands[NUM_NL80211_BANDS]; };
struct lx_radio { struct wiphy *wiphy; struct linuxkpi_ieee80211_regdomain *regd; bool kept; };
struct ath12k_reg_freq { u32 start_freq, end_freq; };
struct ath12k_wmi_hal_reg_capabilities_ext_arg { u32 low_2ghz_chan, high_2ghz_chan, low_5ghz_chan, high_5ghz_chan; };
struct ath12k_base {
	struct { bool single_pdev_only; } *hw_params;
	struct ath12k_wmi_hal_reg_capabilities_ext_arg hal_reg_cap[3];
	struct ath12k_reg_freq reg_freq_2ghz, reg_freq_5ghz, reg_freq_6ghz;
};
struct ath12k_pdev { struct { u32 supported_bands; struct { u32 phy_id; } band[NUM_NL80211_BANDS]; } cap; };
struct ath12k {
	struct ath12k_base *ab;
	struct ath12k_pdev *pdev;
	int pdev_idx;
	bool supports_6ghz;
	struct ath12k_reg_freq freq_range;
	struct { struct ieee80211_supported_band sbands[NUM_NL80211_BANDS]; } mac;
};
struct ieee80211_hw { struct wiphy *wiphy; };
""" + function(layer, "regd_apply") + function((driver / "mac.c").read_text(), "ath12k_mac_update_freq_range") + r"""
static void
ranges(struct ath12k *ar)
{
	struct ath12k_wmi_hal_reg_capabilities_ext_arg *reg_cap;
	u32 phy_id, freq_low, freq_high, supported_bands;
	struct ath12k_base *ab = ar->ab;
""" + ranges + r"""}

static int
listed(struct ath12k *ar, struct ieee80211_hw *hw)
{
	struct ieee80211_supported_band **bands;
	enum nl80211_band band;
	int i, num_channels = 0;
""" + listed + r"""	return num_channels;
}

static struct linuxkpi_ieee80211_channel two[14], five[27], six[60];
static struct ath12k_base ab;
static struct ath12k_pdev pdev;
static struct ath12k ar = { .ab = &ab, .pdev = &pdev, .supports_6ghz = true };
static struct wiphy wiphy;
static struct ieee80211_hw hw = { &wiphy };
static struct lx_radio radio = { .wiphy = &wiphy };

static void
take(const char *country, const int (*rules)[2], int count)
{
	static struct linuxkpi_ieee80211_regdomain regd;
	struct ath12k_reg_freq *freq[] = { &ab.reg_freq_2ghz, &ab.reg_freq_5ghz, &ab.reg_freq_6ghz };

	memset(&regd, 0, sizeof(regd));
	strcpy(regd.alpha2, country);
	for (int i = 0; i < 3; i++) *freq[i] = (struct ath12k_reg_freq){ INT_MAX, 0 };
	for (int i = 0; i < count; i++) {	/* (ath12k_reg_build_regd() */
		struct ath12k_reg_freq *f = freq[rules[i][0] < 5000 ? 0 : rules[i][0] < 5925 ? 1 : 2];
		regd.reg_rules[i].freq_range.start_freq_khz = rules[i][0] * 1000;
		regd.reg_rules[i].freq_range.end_freq_khz = rules[i][1] * 1000;
		f->start_freq = min(f->start_freq, (u32)rules[i][0]);
		f->end_freq = max(f->end_freq, (u32)rules[i][1]);
	}
	regd.n_reg_rules = count;
	radio.regd = &regd;
	regd_apply(&radio);
	ranges(&ar);
}
static int
allowed(int band)
{
	int n = 0;
	for (int i = 0; i < wiphy.bands[band]->n_channels; i++) n += !(wiphy.bands[band]->channels[i].flags & IEEE80211_CHAN_DISABLED);
	return n;
}

int
main(void)
{
	/* the rules of wireless-regdb; the phone's log has four for China as well, and 11, 27 and 60 channels for the US */
	static const int china[][2] = { { 2400, 2483 }, { 5150, 5250 }, { 5250, 5350 }, { 5725, 5850 } };
	static const int states[][2] = { { 2400, 2472 }, { 5150, 5250 }, { 5250, 5350 }, { 5470, 5730 }, { 5730, 5895 }, { 5925, 7125 } };
	__typeof__(*ab.hw_params) params = { true };
	struct ieee80211_supported_band *s = ar.mac.sbands;

	for (int i = 0; i < 14; i++) two[i].center_freq = i == 13 ? 2484 : 2412 + 5 * i;
	for (int i = 0; i < 27; i++) five[i].center_freq = i < 8 ? 5180 + 20 * i : i < 20 ? 5500 + 20 * (i - 8) : 5745 + 20 * (i - 20);
	for (int i = 0; i < 60; i++) six[i].center_freq = i == 59 ? 5935 : 5955 + 20 * i;
	s[NL80211_BAND_2GHZ] = (struct ieee80211_supported_band){ 14, two };
	s[NL80211_BAND_5GHZ] = (struct ieee80211_supported_band){ 27, five };
	s[NL80211_BAND_6GHZ] = (struct ieee80211_supported_band){ 60, six };
	for (int b = 0; b < NUM_NL80211_BANDS; b++) wiphy.bands[b] = s[b].channels != NULL ? &s[b] : NULL;
	ab.hw_params = &params;
	pdev.cap.supported_bands = WMI_HOST_WLAN_2GHZ_CAP | WMI_HOST_WLAN_5GHZ_CAP;

	/* one PHY for everything; then 2.4 GHz on a PHY of its own (it reports 5 and 6 GHz too: supports_6ghz is read from it) */
	for (int phys = 1; phys <= 2; phys++) {
		ab.hal_reg_cap[0] = (struct ath12k_wmi_hal_reg_capabilities_ext_arg){ phys == 1 ? 2312 : 0, phys == 1 ? 2732 : 0, 4900, 7125 };
		ab.hal_reg_cap[1] = (struct ath12k_wmi_hal_reg_capabilities_ext_arg){ 2312, 2732, 4900, 7125 };
		pdev.cap.band[NL80211_BAND_2GHZ].phy_id = phys - 1;

		take("US", states, 6);
		assert(allowed(NL80211_BAND_2GHZ) == 11 && allowed(NL80211_BAND_5GHZ) == 27 && allowed(NL80211_BAND_6GHZ) == 60);
		assert(listed(&ar, &hw) == 98);
		take("CN", china, 4);
		assert(allowed(NL80211_BAND_2GHZ) == 13 && allowed(NL80211_BAND_5GHZ) == 13 && allowed(NL80211_BAND_6GHZ) == 0);
		assert(listed(&ar, &hw) == 26);
		take("US", states, 6);
		assert(listed(&ar, &hw) == 98);
	}
	puts("the channels of China and the US: ok");
	return 0;
}
"""
    run(work, "channels", channels)
