/*
 * Unified SM8750 Iris VPU 3.5 codec capability table, macroblock-rate admission
 * budget, and 7-OPP workload frequency selection (included by annibale_iris.c).
 *
 * Limits follow Linux drivers/media/platform/qcom/iris/ (iris_platform_vpu3x.c,
 * iris_platform_sm8550.h, iris_utils.c, iris_power.c) and SM8750 vendor codec
 * capabilities: up to 16 concurrent sessions, core load within 2 x 8K frames
 * (278,528 MB/frame) and 8K60 (7,776,000 MB/s), VP9 capped at 4096 / 36,864 MB
 * and 6 concurrent instances.
 */
struct iris_codec_caps {
	uint32_t codec_type;
	bool     is_encoder;
	uint32_t min_width;
	uint32_t min_height;
	uint32_t max_width;
	uint32_t max_height;
	uint32_t max_mbpf;
	uint32_t max_sessions;
	uint32_t default_min_output;
};

static const struct iris_codec_caps g_iris_codec_caps[] = {
	{ IRIS_CODEC_H264, false, IRIS_MIN_DIM, IRIS_MIN_DIM, IRIS_MAX_WIDTH, IRIS_MAX_HEIGHT,
	  139264u, IRIS_MAX_SESSIONS, 4u },
	{ IRIS_CODEC_HEVC, false, IRIS_MIN_DIM, IRIS_MIN_DIM, IRIS_MAX_WIDTH, IRIS_MAX_HEIGHT,
	  139264u, IRIS_MAX_SESSIONS, 4u },
	{ IRIS_CODEC_VP9,  false, IRIS_MIN_DIM, IRIS_MIN_DIM, IRIS_MAX_WIDTH, IRIS_MAX_HEIGHT,
	  IRIS_VP9_MAX_MBPF, IRIS_VP9_MAX_SESSIONS, 9u },
	{ IRIS_CODEC_AV1,  false, IRIS_MIN_DIM, IRIS_MIN_DIM, IRIS_MAX_WIDTH, IRIS_MAX_HEIGHT,
	  139264u, IRIS_MAX_SESSIONS, 11u },
	{ IRIS_CODEC_H264, true,  IRIS_MIN_DIM, IRIS_MIN_DIM, 1920u,          1920u,
	  (1920u * 1088u) / 256u, IRIS_MAX_SESSIONS, 1u },
};

static const struct iris_codec_caps *
iris_find_codec_caps(uint32_t codec_type, bool is_encoder)
{
	for (uint32_t i = 0; i < sizeof(g_iris_codec_caps) / sizeof(g_iris_codec_caps[0]); i++) {
		if (g_iris_codec_caps[i].codec_type == codec_type &&
		    g_iris_codec_caps[i].is_encoder == is_encoder) {
			return &g_iris_codec_caps[i];
		}
	}
	return NULL;
}

static inline uint32_t
iris_calc_mbpf(uint32_t width, uint32_t height)
{
	return ((width + 15u) / 16u) * ((height + 15u) / 16u);
}

static int
iris_validate_open_caps(const struct iris_session_params *params, const struct iris_encoder_params *enc,
    const struct iris_codec_caps **caps_out)
{
	bool is_enc = (enc != NULL);
	const struct iris_codec_caps *caps = iris_find_codec_caps(params->codec_type, is_enc);
	if (caps == NULL) {
		return EINVAL;
	}
	if (params->width < caps->min_width || params->width > caps->max_width ||
	    params->height < caps->min_height || params->height > caps->max_height) {
		return EINVAL;
	}
	if (iris_calc_mbpf(params->width, params->height) > caps->max_mbpf) {
		return EINVAL;
	}
	if (is_enc) {
		if (((params->width | params->height) & 1u) != 0 ||
		    (uint64_t)params->width * params->height > IRIS_AVC_MAX_PIXELS ||
		    enc->fps == 0 || enc->fps > 60u ||
		    enc->bitrate < IRIS_AVC_MIN_BITRATE || enc->bitrate > 50000000u ||
		    enc->key_interval == 0 || enc->key_interval > IRIS_AVC_MAX_INTERVAL) {
			return EINVAL;
		}
	}
	if (caps_out != NULL) {
		*caps_out = caps;
	}
	return 0;
}

static uint64_t
iris_session_admitted_mbps(const struct iris_session *s)
{
	uint32_t rate = (!s->bitrate && !s->fps_measured) ? IRIS_DEFAULT_FPS : s->demand_fps;
	return (uint64_t)s->mbpf * rate;
}

static int
iris_budget_admit(const struct iris_codec_caps *caps, uint32_t width, uint32_t height, uint32_t enc_fps)
{
	uint32_t new_mbpf = iris_calc_mbpf(width, height);
	uint64_t new_mbps = (uint64_t)new_mbpf * (enc_fps != 0 ? enc_fps : IRIS_DEFAULT_FPS);
	uint32_t active_total = 0;
	uint32_t same_kind = 0;
	uint64_t total_mbpf = new_mbpf;
	uint64_t total_mbps = new_mbps;

	for (uint32_t i = 0; i < IRIS_MAX_SESSIONS; i++) {
		const struct iris_session *s = &g_iris.sessions[i];
		if (!s->active) {
			continue;
		}
		active_total++;
		if (s->codec_type == caps->codec_type && ((s->bitrate != 0) == caps->is_encoder)) {
			same_kind++;
		}
		total_mbpf += s->mbpf;
		total_mbps += iris_session_admitted_mbps(s);
	}
	if (active_total >= IRIS_MAX_SESSIONS || same_kind >= caps->max_sessions ||
	    total_mbpf > IRIS_MAX_CORE_MBPF || total_mbps > IRIS_MAX_CORE_MBPS) {
		return EBUSY;
	}
	return 0;
}

/*
 * Linux iris_vpu3x_vpu4x_calculate_frequency() in Hz for SM8750 (4 VPP pipes, stage 1).
 */
static uint64_t
iris_session_cycles(const struct iris_session *s)
{
	const uint64_t rate = s->demand_fps ? s->demand_fps : IRIS_DEFAULT_FPS;
	const uint64_t mbps = (uint64_t)s->mbpf * rate;
	uint64_t vpp = mbps * 200ULL / 4ULL;
	const uint64_t fw_vpp = rate * 66234ULL;
	vpp += (vpp / 20ULL > fw_vpp) ? (vpp / 20ULL) : fw_vpp;
	vpp += vpp * 59ULL / 1000ULL;
	uint64_t vsp = rate * (uint64_t)s->max_input_bytes * 8ULL / 2ULL;
	vsp = vsp * 21ULL / 20ULL;
	/* K90 runs synchronous low-latency HFI_PROP_STAGE = 1. */
	vsp *= 3ULL;
	const uint64_t fw = rate * 489583ULL;
	uint64_t most = vpp > vsp ? vpp : vsp;
	return most > fw ? most : fw;
}

static uint64_t
iris_budget_total_cycles(void)
{
	uint64_t sum = 0;
	for (uint32_t i = 0; i < IRIS_MAX_SESSIONS; i++) {
		if (g_iris.sessions[i].active) {
			sum += iris_session_cycles(&g_iris.sessions[i]);
		}
	}
	return sum;
}

/* SM8750 Iris VPU 3.5 OPP core clock frequencies (Hz): 240..630 MHz (PLL0 / 3). */
static const uint64_t g_iris_opp_hz[IRIS_OPP_COUNT] = {
	240000000ULL,
	338000000ULL,
	420000000ULL,
	444000000ULL,
	533333334ULL,
	570000000ULL,
	630000000ULL,
};

static uint32_t
iris_opp_for_hz(uint64_t hz)
{
	for (uint32_t i = 0; i < IRIS_OPP_COUNT; i++) {
		if (g_iris_opp_hz[i] >= hz) {
			return i;
		}
	}
	return IRIS_OPP_COUNT - 1u;
}

static void
iris_budget_retune(void)
{
	if (!g_iris.hw_ready) {
		return;
	}
	uint32_t target = iris_opp_for_hz(iris_budget_total_cycles());
	(void)iris_hw_set_opp(target);
}

static void
iris_budget_record_input(struct iris_session *s, uint32_t bytes)
{
	bool changed = false;
	if (bytes > s->max_input_bytes) {
		s->max_input_bytes = bytes;
		changed = true;
	}
	if (!s->bitrate) {
		uint64_t now = iris_now_us();
		if (s->fps_counted == 0) {
			s->fps_window_us = now;
		}
		s->fps_counted++;
		if (now >= s->fps_window_us && now - s->fps_window_us >= 1000000ULL) {
			uint32_t measured = s->fps_counted;
			if (measured < IRIS_DEFAULT_FPS) measured = IRIS_DEFAULT_FPS;
			if (measured > IRIS_MAX_FPS) measured = IRIS_MAX_FPS;
			if (measured != s->demand_fps || !s->fps_measured) {
				s->demand_fps = measured;
				s->fps_measured = true;
				changed = true;
			}
			s->fps_counted = 0;
		}
	}
	if (changed) {
		iris_budget_retune();
	}
}
