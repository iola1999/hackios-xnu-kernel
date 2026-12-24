/*
 * /dev/annibale-ir: the infrared LED of the REDMI K90, for remote controls (bsd/dev/annibale/annibale_ir.c).
 *
 * A caller gives a carrier and the light's on and off times; what they mean to a television is the
 * caller's business. The kernel makes the waveform and returns when the last of it has been sent.
 * This header is shared with userland (hackios-xnu-userland: userland/src/apps/annibale_ir.h).
 */
#ifndef _SYS_ANNIBALE_IR_H_
#define _SYS_ANNIBALE_IR_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define ANNIBALE_IR_DEVICE       "/dev/annibale-ir"

#define ANNIBALE_IR_CARRIER_MIN  30000u         /* Hz: the range the phone's own Android driver announces */
#define ANNIBALE_IR_CARRIER_MAX  56000u
#define ANNIBALE_IR_TIMES_MAX    512u
#define ANNIBALE_IR_TIME_MIN     6u             /* us */
#define ANNIBALE_IR_MARK_MAX     10000u         /* us: the longest the light may stay on; NEC opens with 9000 */
#define ANNIBALE_IR_TOTAL_MAX    600000u        /* us */

struct annibale_ir_frame {
	uint32_t carrier_hz;
	uint32_t count;                         /* times used */
	uint32_t times_us[ANNIBALE_IR_TIMES_MAX];       /* on, off, on, ... */
};

/* Why the last attempt to use the serial engine ended (annibale_ir_status.step). */
enum annibale_ir_step {
	ANNIBALE_IR_STEP_NONE,                  /* not tried yet */
	ANNIBALE_IR_STEP_OK,
	ANNIBALE_IR_STEP_MAP,                   /* its registers could not be mapped */
	ANNIBALE_IR_STEP_BUS_CLOCK,             /* QUP wrapper 2's bus clocks stay off */
	ANNIBALE_IR_STEP_PROTOCOL,              /* the engine's firmware is not SPI */
	ANNIBALE_IR_STEP_DMA,                   /* the engine's own DMA is switched off */
	ANNIBALE_IR_STEP_BUSY,                  /* somebody else's command is running */
	ANNIBALE_IR_STEP_RATE,                  /* no source clock divides into the sample rate */
	ANNIBALE_IR_STEP_ENGINE_CLOCK,          /* the engine's own clock stays off */
	ANNIBALE_IR_STEP_MEMORY,                /* no memory for the waveform, or no way to it for the engine */
	ANNIBALE_IR_STEP_TIMEOUT,               /* the transfer did not end */
	ANNIBALE_IR_STEP_TRANSFER,              /* the engine reported an error */
	ANNIBALE_IR_STEP_STUCK,                 /* ... or would not stop: no more sending until the next boot */
};

struct annibale_ir_status {
	uint32_t step;
	uint32_t frames, errors;
	/* the hardware as found, before anything was changed */
	uint32_t pins[4];                       /* GPIO28 to 31, control registers */
	uint32_t clock_vote;                    /* GCC 0x52010 */
	uint32_t firmware;
	uint32_t fifo_off, dma_on;              /* this phone's firmware leaves the engine 1 and 1 */
	uint32_t source_hz[8];                  /* the engine clock's presets */
	/* the last frame */
	uint32_t engine_hz, divider;
	uint32_t period, high;                  /* samples of a carrier cycle, and of its lit part */
	uint32_t samples, words;
	uint32_t dma_status, irq_status;
	uint32_t elapsed_us;
};

#define ANNIBALE_IR_SEND         _IOW('i', 1, struct annibale_ir_frame)
#define ANNIBALE_IR_STATUS       _IOR('i', 2, struct annibale_ir_status)
#define ANNIBALE_IR_PROBE        _IOR('i', 3, struct annibale_ir_status)  /* clocks on, look, clocks off; no light */

#ifdef KERNEL
void annibale_ir_init(void);            /* boot-arg ir=0: not at all */
void annibale_ir_quiesce(void);         /* the light off: at the run's end and on a panic's way out */
#endif

#endif /* _SYS_ANNIBALE_IR_H_ */
