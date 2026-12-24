/*
 * SM8750 Iris VPU 3.5 7-OPP PLL0 frequency and RPMh rail scaling (included by
 * annibale_iris_hw.c). PLL0 runs 720..1890 MHz divided by 3 to 240..630 MHz.
 */
#define VIDCC_PLL0_L_CAL_MASK           0xffff0000u
#define VIDCC_PLL0_L_VAL_MASK           0x0000ffffu
#define VIDCC_PLL0_MODE_OUTCTRL         (1u << 0)
#define VIDCC_PLL0_MODE_ACK_LATCH       (1u << 13)
#define VIDCC_PLL0_MODE_LATCH_INPUT     (1u << 14)
#define VIDCC_PLL0_MODE_LOCK_DET        (1u << 31)
#define VIDCC_PLL0_USER_FSM_MODE        (1u << 25)
#define VIDCC_PLL0_BASE_L               0x25u
#define VIDCC_PLL0_BASE_ALPHA           0x8000u

struct iris_opp_entry {
	uint32_t core_mhz;
	uint32_t pll_l;
	uint32_t pll_alpha;
	uint32_t mxc_vlvl;
	uint32_t mmcx_vlvl;
};

static const struct iris_opp_entry g_iris_opps[IRIS_OPP_COUNT] = {
	{ 240u, 0x25u, 0x8000u, ANNIBALE_RPMPD_LEVEL_SVS,    ANNIBALE_RPMPD_LEVEL_LOW_SVS },
	{ 338u, 0x34u, 0xd000u, ANNIBALE_RPMPD_LEVEL_SVS,    ANNIBALE_RPMPD_LEVEL_LOW_SVS },
	{ 420u, 0x41u, 0xa000u, ANNIBALE_RPMPD_LEVEL_SVS_L1, ANNIBALE_RPMPD_LEVEL_SVS     },
	{ 444u, 0x45u, 0x6000u, ANNIBALE_RPMPD_LEVEL_SVS_L1, ANNIBALE_RPMPD_LEVEL_SVS_L1  },
	{ 533u, 0x53u, 0x5556u, ANNIBALE_RPMPD_LEVEL_SVS_L1, ANNIBALE_RPMPD_LEVEL_NOM     },
	{ 570u, 0x59u, 0x1000u, ANNIBALE_RPMPD_LEVEL_NOM,    ANNIBALE_RPMPD_LEVEL_NOM_L1  },
	{ 630u, 0x62u, 0x7000u, ANNIBALE_RPMPD_LEVEL_NOM,    ANNIBALE_RPMPD_LEVEL_TURBO   },
};

#ifndef ANNIBALE_IRIS_HOST_TEST
uint64_t
iris_now_us(void)
{
	uint64_t ticks = 0, ns = 0;
	clock_get_uptime(&ticks);
	absolutetime_to_nanoseconds(ticks, &ns);
	return ns / 1000ULL;
}
#endif

static bool
iris_pll0_set_rate(uint32_t target_l, uint32_t target_alpha)
{
	if (g_iris.vidcc == 0) {
		return false;
	}
	if ((mmio_r32(g_iris.vidcc, VIDCC_PLL0_USER_CTL) & VIDCC_PLL0_USER_FSM_MODE) != 0) {
		return false;
	}
	uint32_t cur_l = mmio_r32(g_iris.vidcc, VIDCC_PLL0_L_VAL);
	mmio_w32(g_iris.vidcc, VIDCC_PLL0_L_VAL,
	    (cur_l & VIDCC_PLL0_L_CAL_MASK) | (target_l & VIDCC_PLL0_L_VAL_MASK));
	mmio_w32(g_iris.vidcc, VIDCC_PLL0_ALPHA_VAL, target_alpha & 0xffffu);

	uint32_t mode = mmio_r32(g_iris.vidcc, VIDCC_PLL0_MODE);
	mmio_w32(g_iris.vidcc, VIDCC_PLL0_MODE, mode | VIDCC_PLL0_MODE_LATCH_INPUT);
	iris_sleep_us(1u);
	mode = mmio_r32(g_iris.vidcc, VIDCC_PLL0_MODE);
	bool acked = (mode != UINT32_MAX) && ((mode & VIDCC_PLL0_MODE_ACK_LATCH) != 0);
	mmio_w32(g_iris.vidcc, VIDCC_PLL0_MODE, mode & ~VIDCC_PLL0_MODE_LATCH_INPUT);
	if (!acked) {
		return false;
	}

	bool running = (mmio_r32(g_iris.vidcc, VIDCC_PLL0_OPMODE) & 1u) != 0 &&
	    (mmio_r32(g_iris.vidcc, VIDCC_PLL0_MODE) & VIDCC_PLL0_MODE_OUTCTRL) != 0;
	if (running) {
		bool locked = false;
		for (uint32_t i = 0; i < 1500u; i++) {
			uint32_t m = mmio_r32(g_iris.vidcc, VIDCC_PLL0_MODE);
			if (m != UINT32_MAX && (m & VIDCC_PLL0_MODE_LOCK_DET) != 0) {
				locked = true;
				break;
			}
			iris_sleep_us(1u);
		}
		if (!locked) {
			return false;
		}
	}
	iris_sleep_us(100u);
	return true;
}

static bool
iris_opp_vote_rails(uint32_t mxc_vlvl, uint32_t mmcx_vlvl)
{
	/* annibale_rpmh_arc_request aggregates across clients; display keeps its own floor. */
	bool ok_mxc = annibale_rpmh_arc_request(ANNIBALE_RPMH_CLIENT_VIDEO, "mxc.lvl", mxc_vlvl);
	bool ok_mmcx = annibale_rpmh_arc_request(ANNIBALE_RPMH_CLIENT_VIDEO, "mmcx.lvl", mmcx_vlvl);
	return ok_mxc && ok_mmcx;
}

bool
iris_hw_set_opp(uint32_t target)
{
	if (!g_iris.hw_ready || g_iris.vidcc == 0) {
		return false;
	}
	if (target >= IRIS_OPP_COUNT) {
		target = IRIS_OPP_COUNT - 1u;
	}
	if (!g_iris.pll_dirty && target == g_iris.opp_index && target == g_iris.rail_opp_index) {
		return true;
	}
	const struct iris_opp_entry *cur_rail = &g_iris_opps[g_iris.rail_opp_index < IRIS_OPP_COUNT ?
	    g_iris.rail_opp_index : 0u];
	const struct iris_opp_entry *dst = &g_iris_opps[target];

	/* 1. Raise rails before raising PLL0 frequency. */
	if (dst->mxc_vlvl > cur_rail->mxc_vlvl || dst->mmcx_vlvl > cur_rail->mmcx_vlvl) {
		uint32_t want_mxc = dst->mxc_vlvl > cur_rail->mxc_vlvl ? dst->mxc_vlvl : cur_rail->mxc_vlvl;
		uint32_t want_mmcx = dst->mmcx_vlvl > cur_rail->mmcx_vlvl ? dst->mmcx_vlvl : cur_rail->mmcx_vlvl;
		if (!iris_opp_vote_rails(want_mxc, want_mmcx)) {
			return false;
		}
		g_iris.rail_opp_index = target;
	}

	/* 2. Latch PLL0 whenever target differs or prior latch left MMIO dirty. */
	if (g_iris.pll_dirty || target != g_iris.opp_index) {
		g_iris.pll_dirty = true;
		if (!iris_pll0_set_rate(dst->pll_l, dst->pll_alpha)) {
			iris_say("PLL0 OPP %u->%u (%u MHz) latch/lock failed; rail OPP %u kept\n",
			    g_iris.opp_index, target, dst->core_mhz, g_iris.rail_opp_index);
			return false;
		}
		g_iris.opp_index = target;
		g_iris.pll_dirty = false;
	}

	/* 3. Lower rails only after PLL0 is confirmed at target. */
	const struct iris_opp_entry *now_rail = &g_iris_opps[g_iris.rail_opp_index < IRIS_OPP_COUNT ?
	    g_iris.rail_opp_index : 0u];
	if (dst->mxc_vlvl < now_rail->mxc_vlvl || dst->mmcx_vlvl < now_rail->mmcx_vlvl) {
		if (!iris_opp_vote_rails(dst->mxc_vlvl, dst->mmcx_vlvl)) {
			return false;
		}
	}
	g_iris.rail_opp_index = target;
	return true;
}

static void
iris_pll0_reset_to_base(void)
{
	if (g_iris.vidcc == 0) {
		return;
	}
	if (g_iris.opp_index == 0u && !g_iris.pll_dirty) {
		return;
	}
	if (iris_pll0_set_rate(VIDCC_PLL0_BASE_L, VIDCC_PLL0_BASE_ALPHA)) {
		g_iris.opp_index = 0u;
		g_iris.pll_dirty = false;
	} else {
		g_iris.pll_dirty = true;
	}
}
