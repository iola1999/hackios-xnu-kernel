/*
 * The waveform of an infrared frame: one bit a sample at 1.92 MHz, bit 31 of a word first, 1 = lit.
 * The arithmetic is that of the phone's own consumerir.qcom.so (docs/plan/2026-12-20-nonstandard-
 * peripherals-design.md, 3.1), so a carrier comes out as Android's does. No kernel interfaces here:
 * tools/tests/test-annibale-ir.py compiles this file as it is.
 */
#ifndef _ANNIBALE_IR_WAVE_H_
#define _ANNIBALE_IR_WAVE_H_

#define IR_SAMPLE_HZ            1920000u
#define IR_FIRST_EARLY_US       5u              /* the vendor's: every edge comes 5 us early, the first one apart */

struct ir_wave {
	uint32_t period, high;          /* samples of a carrier cycle, and of its lit part (40%) */
	uint32_t samples;
	uint32_t words;                 /* with at least one dark sample after the last one */
};

/* 0, or the errno a frame is refused with. */
static int
ir_wave_plan(const struct annibale_ir_frame *frame, struct ir_wave *wave)
{
	uint32_t length = 0;

	if (frame->carrier_hz < ANNIBALE_IR_CARRIER_MIN || frame->carrier_hz > ANNIBALE_IR_CARRIER_MAX ||
	    frame->count == 0 || frame->count > ANNIBALE_IR_TIMES_MAX) {
		return EINVAL;
	}
	for (uint32_t i = 0; i < frame->count; i++) {
		uint32_t us = frame->times_us[i];

		if (us < ANNIBALE_IR_TIME_MIN) {
			return EINVAL;
		}
		if (us > ANNIBALE_IR_TOTAL_MAX - length || ((i & 1) == 0 && us > ANNIBALE_IR_MARK_MAX)) {
			return EMSGSIZE;
		}
		length += us;
	}
	wave->period = (IR_SAMPLE_HZ + frame->carrier_hz / 2) / frame->carrier_hz;
	wave->high = 10 * wave->period / 25;
	wave->samples = (length - IR_FIRST_EARLY_US) * 48 / 25;
	wave->words = wave->samples / 32 + 1;
	return 0;
}

/* `words` has room for wave->words. */
static void
ir_wave_render(const struct annibale_ir_frame *frame, const struct ir_wave *wave, uint32_t *words)
{
	uint32_t segment = 0, end = frame->times_us[0] - IR_FIRST_EARLY_US, phase = 0;

	memset(words, 0, wave->words * sizeof(*words));
	for (uint32_t i = 0; i < wave->samples; i++) {
		while (end < i * 25 / 48) {
			end += frame->times_us[++segment];
		}
		if (segment & 1) {
			phase = 0;
			continue;
		}
		if (phase < wave->high) {
			words[i / 32] |= 0x80000000u >> (i % 32);
		}
		phase = phase + 1 == wave->period ? 0 : phase + 1;
	}
}

#endif /* _ANNIBALE_IR_WAVE_H_ */
