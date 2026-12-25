/*
 * boot-arg log_keep=SECONDS (part of loader_return.c): the log's tail goes to darwin_nvram that often while the kernel
 * runs, for a phone that stops without a panic: what it said last is in /private/var/db/panic.log after the next start.
 * Each time also a word on the panel and on what keeps the chip awake. 0, the default, keeps nothing.
 *
 * It costs a write of 256 KB each time and wakes a sleeping phone: for a hunt, not for every day.
 */
static TUNABLE(uint32_t, log_keep, "log_keep", 0);

extern void MiniIOMobileFramebufferPanelNote(void);             /* iokit/Kernel/MiniFramebufferDCS.inc */
extern size_t annibale_rest_line(char *text, size_t size);      /* bsd/dev/annibale/annibale_rest.c */
extern int annibale_nvram_flush(void);                          /* bsd/dev/annibale/annibale_nvram.inc */

__attribute__((noreturn))
static void
loader_log_keep(void *buf, __unused wait_result_t w)
{
	char line[512];

	for (uint32_t seq = 1;; seq++) {
		MiniIOMobileFramebufferPanelNote();
		(void)annibale_rest_line(line, sizeof(line));
		printf("log_keep: %u: chip %s\n", seq, line);
		if (!loader_panicked) {
			uint64_t len = loader_log_compose(buf, "kept while running", 0, seq);

			/* (a panic since then writes its own, after this one or instead of it) */
			if (annibale_klog_write(buf, len) == 0) {
				(void)annibale_nvram_flush();
			}
		}
		delay_for_interval(log_keep, NSEC_PER_SEC);
	}
}

/* From the heartbeat: the first comes before there is a disk, the second 10 seconds later. */
static void
loader_log_keep_start(void)
{
	thread_t thread;
	void *buf;

	if (log_keep == 0 || loader_live.heartbeat != 1) {
		return;
	}
	buf = kalloc_data(LOADER_PANIC_BUF_SIZE, Z_WAITOK | Z_ZERO);
	if (buf != NULL && kernel_thread_start(loader_log_keep, buf, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
