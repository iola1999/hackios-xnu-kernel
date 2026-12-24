/*
 * Lightweight on-device arm64e verification probe for XNU microarch / ABI / fast-trap / UFS / sleep.
 *
 * Build for K90 iOS 26 (arm64e):
 *   xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=26.0 -O2 \
 *       -Wall -Wextra -Werror tools/tests/xnu-perf-probe-native.c -o xnu-perf-probe
 *   codesign -s - --force xnu-perf-probe
 *
 * Run on device (as root via annsh / rsh.py):
 *   ./xnu-perf-probe
 */
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define SYS_ANN_PERSONA             494u
#define SYS_ANN_WORK_INTERVAL_CTL   499u

#define WI_OP_DESTROY               2u
#define WI_OP_CREATE2               4u
#define WI_OP_START                 6u
#define WI_OP_UPDATE                7u
#define WI_OP_FINISH                8u
#define WI_TYPE_COREAUDIO           (0x1u << 28)

struct wi_create_params {
	uint64_t wicp_id;
	uint32_t wicp_port;
	uint32_t wicp_create_flags;
};

struct wi_instance_params {
	uint64_t wiip_work_interval_id;
	uint64_t wiip_instance_id;
	uint64_t wiip_start;
	uint64_t wiip_finish;
	uint64_t wiip_deadline;
	uint64_t wiip_complexity;
	uint32_t wiip_create_flags;
	uint32_t _pad;
};
_Static_assert(sizeof(struct wi_instance_params) == 0x38, "wi_instance_params size");

#define PERSONA_INFO_V1             1u
#define PERSONA_OP_PIDINFO          6u
#define PERSONA_OP_PIDINFO_AUDIT    10u

struct kpersona_info_abi {
	uint32_t persona_info_version;
	uint32_t persona_id;
	int32_t  persona_type;
	uint32_t persona_gid;
	uint32_t persona_ngroups;
	uint32_t persona_groups[16];
	uint32_t persona_gmuid;
	char     persona_name[256];
	uint32_t persona_uid;
} __attribute__((packed));
_Static_assert(sizeof(struct kpersona_info_abi) == 348, "kpersona_info_abi size");

static int64_t
raw_bsd_syscall(uint32_t num, uint64_t a0, uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t a4, uint64_t a5, int *out_errno)
{
#if defined(__aarch64__)
	register uint64_t x0 __asm__("x0") = a0;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	register uint64_t x4 __asm__("x4") = a4;
	register uint64_t x5 __asm__("x5") = a5;
	register uint64_t x16 __asm__("x16") = num;
	uint32_t err_flag = 0;

	__asm__ volatile (
		"svc #0x80\n"
		"cset %w[ef], cs\n"
		: "+r"(x0), "+r"(x1), [ef] "=r"(err_flag)
		: "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16)
		: "cc", "memory"
	);
	if (err_flag) {
		*out_errno = (int)x0;
		return -1;
	}
	*out_errno = 0;
	return (int64_t)x0;
#else
	(void)num; (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
	*out_errno = ENOTSUP;
	return -1;
#endif
}

static uint64_t
ticks_to_ns(uint64_t ticks, const mach_timebase_info_data_t *tb)
{
	return (ticks / tb->denom) * tb->numer + ((ticks % tb->denom) * tb->numer) / tb->denom;
}

static bool
read_sysctl_int(const char *name, int *out)
{
	size_t sz = sizeof(*out);
	*out = -1;
	return sysctlbyname(name, out, &sz, NULL, 0) == 0;
}

static bool
read_sysctl_u64(const char *name, uint64_t *out)
{
	size_t sz = sizeof(*out);
	*out = 0;
	return sysctlbyname(name, out, &sz, NULL, 0) == 0;
}

static bool
read_sysctl_str(const char *name, char *buf, size_t cap)
{
	size_t sz = cap - 1;
	buf[0] = '\0';
	if (sysctlbyname(name, buf, &sz, NULL, 0) != 0) {
		return false;
	}
	buf[sz < cap ? sz : cap - 1] = '\0';
	return true;
}

/*
 * Store-to-load bypass microbenchmark: an unresolved store address followed by
 * an independent load stalls behind the store when PSTATE.SSBS=0 and bypasses
 * when PSTATE.SSBS=1.
 */
static uint64_t __attribute__((noinline))
ssbs_bench_ns(uint32_t iters, const mach_timebase_info_data_t *tb)
{
	static uint64_t slots[64] __attribute__((aligned(64)));
	for (uint32_t i = 0; i < 64; i++) {
		slots[i] = i + 1u;
	}
	volatile uint64_t *p = slots;
	uint64_t idx = 1, acc = 0;
	uint64_t t0 = mach_absolute_time();
	for (uint32_t i = 0; i < iters; i++) {
		/* Slow address dependency chain for store, independent load immediately after. */
		idx = idx * 6364136223846793005ULL + 1442695040888963407ULL;
		uint64_t st_idx = (idx >> 59) & 31u;
		p[st_idx] = acc ^ i;
		acc += p[32u + (i & 31u)];
	}
	uint64_t t1 = mach_absolute_time();
	slots[0] = acc;
	return ticks_to_ns(t1 - t0, tb);
}

static int
probe_c1_microarch(const mach_timebase_info_data_t *tb)
{
	int aes = 0, pmull = 0, sha1 = 0, sha256 = 0, ssbs = 0;
	bool ok = true;

	read_sysctl_int("hw.optional.arm.FEAT_AES", &aes);
	read_sysctl_int("hw.optional.arm.FEAT_PMULL", &pmull);
	read_sysctl_int("hw.optional.arm.FEAT_SHA1", &sha1);
	read_sysctl_int("hw.optional.arm.FEAT_SHA256", &sha256);
	read_sysctl_int("hw.optional.arm.FEAT_SSBS", &ssbs);
	if (aes != 1 || pmull != 1 || sha1 != 1 || sha256 != 1) {
		ok = false;
	}

	uint64_t ssbs_reg = 0;
	int ssbs_bit = -1;
	uint64_t ssb_default_ns = ssbs_bench_ns(2000000u, tb);
	uint64_t ssb_off_ns = 0;
#if defined(__aarch64__)
	if (ssbs >= 1) {
		__asm__ volatile ("mrs %0, S3_3_C4_C2_6" : "=r"(ssbs_reg));
		ssbs_bit = (int)((ssbs_reg >> 12) & 1u);
		if (ssbs_bit != 1) {
			ok = false;
		}
		/* Brief A/B comparison with SSBS=0, then restore original value. */
		uint64_t zero = 0;
		__asm__ volatile ("msr S3_3_C4_C2_6, %0\nisb" : : "r"(zero) : "memory");
		ssb_off_ns = ssbs_bench_ns(2000000u, tb);
		__asm__ volatile ("msr S3_3_C4_C2_6, %0\nisb" : : "r"(ssbs_reg) : "memory");
	}
#endif

	/* AES-128-CBC and SHA-256 throughput over 16 MiB. */
	const size_t len = 16u * 1024u * 1024u;
	uint8_t *buf = (uint8_t *)malloc(len + 16u);
	uint8_t *out = (uint8_t *)malloc(len + 16u);
	double aes_mbs = 0.0, sha_mbs = 0.0;
	if (buf != NULL && out != NULL) {
		memset(buf, 0x5a, len);
		uint8_t key[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
		uint8_t iv[16] = { 0 };
		size_t out_len = 0;

		uint64_t t0 = mach_absolute_time();
		CCCryptorStatus st = CCCrypt(kCCEncrypt, kCCAlgorithmAES128, 0, key, sizeof(key),
		    iv, buf, len, out, len + 16u, &out_len);
		uint64_t t1 = mach_absolute_time();
		uint64_t aes_ns = ticks_to_ns(t1 - t0, tb);
		if (st != kCCSuccess || out_len != len || aes_ns == 0) {
			ok = false;
		} else {
			aes_mbs = (16.0 * 1e9) / (double)aes_ns;
		}

		uint8_t digest[CC_SHA256_DIGEST_LENGTH];
		t0 = mach_absolute_time();
		CC_SHA256(buf, (CC_LONG)len, digest);
		t1 = mach_absolute_time();
		uint64_t sha_ns = ticks_to_ns(t1 - t0, tb);
		if (sha_ns == 0) {
			ok = false;
		} else {
			sha_mbs = (16.0 * 1e9) / (double)sha_ns;
		}
	} else {
		ok = false;
	}
	free(out);
	free(buf);

	printf("C1 %s: FEAT_AES=%d FEAT_PMULL=%d FEAT_SHA1=%d FEAT_SHA256=%d FEAT_SSBS=%d "
	    "el0_ssbs=%d ssb_2M_default=%.2fms ssb_2M_off=%.2fms aes128=%.1fMB/s sha256=%.1fMB/s\n",
	    ok ? "PASS" : "FAIL", aes, pmull, sha1, sha256, ssbs, ssbs_bit,
	    (double)ssb_default_ns / 1e6, (double)ssb_off_ns / 1e6, aes_mbs, sha_mbs);
	return ok ? 0 : 1;
}

static int
probe_c4_abi(const mach_timebase_info_data_t *tb)
{
	bool wi_ok = true;
	int err = 0;

	/*
	 * XNU requires TH_MODE_REALTIME to join WORK_INTERVAL_TYPE_COREAUDIO
	 * (osfmk/kern/work_interval.c:909). Enter time-constraint mode for this
	 * subtest, then restore standard policy immediately after DESTROY.
	 */
	uint64_t ms_ticks = (1000000ULL * tb->denom) / tb->numer;
	thread_time_constraint_policy_data_t rt_pol = {
		.period = (uint32_t)(10u * ms_ticks),
		.computation = (uint32_t)(1u * ms_ticks),
		.constraint = (uint32_t)(5u * ms_ticks),
		.preemptible = 1,
	};
	kern_return_t rt_kr = thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY,
	    (thread_policy_t)&rt_pol, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
	uint32_t wi_flags = (rt_kr == KERN_SUCCESS) ? WI_TYPE_COREAUDIO : 0u;

	/* 1. Work interval op 6/7/8 (CoreAudio real-time interval) + negative id=0 check. */
	struct wi_create_params cp = { .wicp_id = 0, .wicp_port = 0, .wicp_create_flags = wi_flags };
	int64_t rc_create = raw_bsd_syscall(SYS_ANN_WORK_INTERVAL_CTL, WI_OP_CREATE2, 0,
	    (uint64_t)(uintptr_t)&cp, sizeof(cp), 0, 0, &err);
	int err_create = err;

	int err_zero = 0, err_start = 0, err_upd = 0, err_fin = 0, err_dest = 0;
	uint64_t inst_id = 0;
	if (rc_create == 0 && cp.wicp_id != 0) {
		uint64_t now = mach_absolute_time();
		struct {
			struct wi_instance_params p;
			uint8_t telemetry[0x28];
		} full;
		_Static_assert(sizeof(full) == 0x60, "libsystem_kernel wi instance size");
		memset(&full, 0, sizeof(full));
		full.p.wiip_start = now;
		full.p.wiip_deadline = now + 10u * ms_ticks;
		full.p.wiip_create_flags = wi_flags;

		/* Negative check: work_interval_id == 0 must return EINVAL. */
		int64_t rc_zero = raw_bsd_syscall(SYS_ANN_WORK_INTERVAL_CTL, WI_OP_START, 0,
		    (uint64_t)(uintptr_t)&full, sizeof(full), 0, 0, &err_zero);
		if (rc_zero != -1 || err_zero != EINVAL) {
			wi_ok = false;
		}

		full.p.wiip_work_interval_id = cp.wicp_id;
		int64_t rc_start = raw_bsd_syscall(SYS_ANN_WORK_INTERVAL_CTL, WI_OP_START, cp.wicp_id,
		    (uint64_t)(uintptr_t)&full, sizeof(full), 0, 0, &err_start);
		inst_id = full.p.wiip_instance_id;
		if (rc_start != 0 || inst_id == 0) {
			wi_ok = false;
		}

		full.p.wiip_deadline = now + 20u * ms_ticks;
		int64_t rc_upd = raw_bsd_syscall(SYS_ANN_WORK_INTERVAL_CTL, WI_OP_UPDATE, cp.wicp_id,
		    (uint64_t)(uintptr_t)&full, sizeof(full), 0, 0, &err_upd);
		if (rc_upd != 0) {
			wi_ok = false;
		}

		full.p.wiip_finish = mach_absolute_time();
		int64_t rc_fin = raw_bsd_syscall(SYS_ANN_WORK_INTERVAL_CTL, WI_OP_FINISH, cp.wicp_id,
		    (uint64_t)(uintptr_t)&full, sizeof(full), 0, 0, &err_fin);
		if (rc_fin != 0) {
			wi_ok = false;
		}

		(void)raw_bsd_syscall(SYS_ANN_WORK_INTERVAL_CTL, WI_OP_DESTROY, cp.wicp_id, 0, 0, 0, 0, &err_dest);
	} else {
		wi_ok = false;
	}
	if (rt_kr == KERN_SUCCESS) {
		thread_standard_policy_data_t std_pol = { 0 };
		(void)thread_policy_set(mach_thread_self(), THREAD_STANDARD_POLICY,
		    (thread_policy_t)&std_pol, THREAD_STANDARD_POLICY_COUNT);
	}

	/* 2. PERSONA_OP_PIDINFO_AUDIT_TOKEN (op 10) vs PERSONA_OP_PIDINFO (op 6). */
	bool persona_ok = true;
	audit_token_t tok;
	mach_msg_type_number_t cnt = TASK_AUDIT_TOKEN_COUNT;
	kern_return_t kr = task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&tok, &cnt);
	struct kpersona_info_abi info_pid, info_tok;
	memset(&info_pid, 0, sizeof(info_pid));
	memset(&info_tok, 0, sizeof(info_tok));
	info_pid.persona_info_version = PERSONA_INFO_V1;
	info_tok.persona_info_version = PERSONA_INFO_V1;

	pid_t self_pid = getpid();
	int err_pid = 0, err_tok = 0, err_bogus = 0;
	int64_t rc_pid = raw_bsd_syscall(SYS_ANN_PERSONA, PERSONA_OP_PIDINFO, 0,
	    (uint64_t)(uintptr_t)&info_pid, (uint64_t)(uintptr_t)&self_pid, 0, 0, &err_pid);
	int64_t rc_tok = -1;
	if (kr == KERN_SUCCESS) {
		rc_tok = raw_bsd_syscall(SYS_ANN_PERSONA, PERSONA_OP_PIDINFO_AUDIT, 0,
		    (uint64_t)(uintptr_t)&info_tok, (uint64_t)(uintptr_t)&tok, 0, 0, &err_tok);
	} else {
		persona_ok = false;
	}
	if (err_tok == ENOSYS) {
		persona_ok = false;
	}
	if (rc_pid == 0) {
		if (rc_tok != 0 || info_tok.persona_id != info_pid.persona_id ||
		    info_tok.persona_type != info_pid.persona_type) {
			persona_ok = false;
		}
	} else if (rc_tok != rc_pid || err_tok != err_pid) {
		persona_ok = false;
	}

	audit_token_t bogus;
	memset(&bogus, 0, sizeof(bogus));
	bogus.val[5] = 0x7fffffffu;
	struct kpersona_info_abi info_bogus;
	memset(&info_bogus, 0, sizeof(info_bogus));
	info_bogus.persona_info_version = PERSONA_INFO_V1;
	int64_t rc_bogus = raw_bsd_syscall(SYS_ANN_PERSONA, PERSONA_OP_PIDINFO_AUDIT, 0,
	    (uint64_t)(uintptr_t)&info_bogus, (uint64_t)(uintptr_t)&bogus, 0, 0, &err_bogus);
	if (rc_bogus != -1 || err_bogus != ESRCH) {
		persona_ok = false;
	}

	bool ok = wi_ok && persona_ok;
	printf("C4 %s: wi(rt_kr=%d flags=%#x create=%d wi_id=%llu zero_err=%d start_err=%d inst_id=%llu upd_err=%d fin_err=%d) "
	    "persona(op6_rc=%lld/err=%d op10_rc=%lld/err=%d id=%u type=%d bogus_err=%d)\n",
	    ok ? "PASS" : "FAIL", (int)rt_kr, wi_flags, err_create, (unsigned long long)cp.wicp_id, err_zero, err_start,
	    (unsigned long long)inst_id, err_upd, err_fin, (long long)rc_pid, err_pid,
	    (long long)rc_tok, err_tok, info_tok.persona_id, info_tok.persona_type, err_bogus);
	return ok ? 0 : 1;
}

static int
probe_c8_timebase(const mach_timebase_info_data_t *tb)
{
	const uint32_t iters = 1000000u;
	bool mono_abs = true, mono_cont = true;

	uint64_t a0 = mach_absolute_time();
	uint64_t prev = a0;
	for (uint32_t i = 0; i < iters; i++) {
		uint64_t cur = mach_absolute_time();
		if (cur < prev) {
			mono_abs = false;
		}
		prev = cur;
	}
	uint64_t a1 = mach_absolute_time();
	uint64_t abs_ns = ticks_to_ns(a1 - a0, tb);

	uint64_t c0 = mach_continuous_time();
	prev = c0;
	for (uint32_t i = 0; i < iters; i++) {
		uint64_t cur = mach_continuous_time();
		if (cur < prev) {
			mono_cont = false;
		}
		prev = cur;
	}
	uint64_t c1 = mach_continuous_time();
	uint64_t cont_ns = ticks_to_ns(c1 - c0, tb);

	uint64_t now_abs = mach_absolute_time();
	uint64_t now_cont = mach_continuous_time();
	bool tb_ok = (tb->numer == 125u && tb->denom == 3u);
	bool order_ok = (now_cont >= now_abs) && (a1 > a0) && (c1 > c0);
	bool ok = tb_ok && mono_abs && mono_cont && order_ok;

	printf("C8 %s: timebase=%u/%u abs_1M=%.1fns/call cont_1M=%.1fns/call mono_abs=%d mono_cont=%d cont>=abs=%d\n",
	    ok ? "PASS" : "FAIL", tb->numer, tb->denom,
	    (double)abs_ns / (double)iters, (double)cont_ns / (double)iters,
	    mono_abs, mono_cont, now_cont >= now_abs);
	return ok ? 0 : 1;
}

static int
probe_c9_ufs(void)
{
	char h8_before[256], h8_after[256];
	uint64_t req0 = 0, req1 = 0, wr0 = 0, wr1 = 0;

	if (!read_sysctl_str("kern.annibale.ufs_native_hibern8", h8_before, sizeof(h8_before))) {
		printf("C9 SKIP: kern.annibale.ufs_native_hibern8 not present (non-K90 host)\n");
		return 0;
	}
	read_sysctl_u64("kern.annibale.ufs_native_requests", &req0);
	read_sysctl_u64("kern.annibale.ufs_native_writes", &wr0);

	const char *path = "/private/var/tmp/xnu_perf_ufs_probe.tmp";
	const size_t sz = 65536u;
	uint8_t *wbuf = (uint8_t *)malloc(sz);
	uint8_t *rbuf = (uint8_t *)malloc(sz);
	bool io_ok = (wbuf != NULL && rbuf != NULL);
	if (io_ok) {
		for (size_t i = 0; i < sz; i++) {
			wbuf[i] = (uint8_t)((i * 37u) ^ 0xa5u);
		}
		int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
		if (fd < 0) {
			io_ok = false;
		} else {
			(void)fcntl(fd, F_NOCACHE, 1);
			ssize_t nw = write(fd, wbuf, sz);
			int sf = fsync(fd);
			usleep(120000); /* > 50 ms AHIT so Auto-Hibern8 enters cleanly */
			off_t sk = lseek(fd, 0, SEEK_SET);
			ssize_t nr = read(fd, rbuf, sz);
			close(fd);
			unlink(path);
			if (nw != (ssize_t)sz || sf != 0 || sk != 0 || nr != (ssize_t)sz ||
			    memcmp(wbuf, rbuf, sz) != 0) {
				io_ok = false;
			}
		}
	}
	free(rbuf);
	free(wbuf);

	bool after_ok = read_sysctl_str("kern.annibale.ufs_native_hibern8", h8_after, sizeof(h8_after));
	read_sysctl_u64("kern.annibale.ufs_native_requests", &req1);
	read_sysctl_u64("kern.annibale.ufs_native_writes", &wr1);

	bool ah8_zero = after_ok && (strstr(h8_after, "ah8_err=0") != NULL);
	bool ok = io_ok && after_ok && ah8_zero;
	printf("C9 %s: io_ok=%d d_req=%llu d_wr=%llu before=[%s] after=[%s]\n",
	    ok ? "PASS" : "FAIL", io_ok,
	    (unsigned long long)(req1 - req0), (unsigned long long)(wr1 - wr0),
	    h8_before, h8_after);
	return ok ? 0 : 1;
}

static void
probe_c6_sleep_diag(void)
{
	char buf[1536];
	if (read_sysctl_str("kern.annibale.soc_sleep", buf, sizeof(buf))) {
		printf("C6 soc_sleep: %s\n", buf);
	}
	if (read_sysctl_str("kern.annibale.subsystem_sleep", buf, sizeof(buf))) {
		printf("C6 subsystem_sleep: %s\n", buf);
	}
	if (read_sysctl_str("kern.annibale.ddr_stats", buf, sizeof(buf))) {
		printf("C6 ddr_stats: %s\n", buf);
	}
	if (read_sysctl_str("kern.annibale.rpmh_sleep_tcs", buf, sizeof(buf))) {
		printf("C6 rpmh_sleep_tcs:\n%s\n", buf);
	}
}

int
main(void)
{
	mach_timebase_info_data_t tb = { 0, 0 };
	mach_timebase_info(&tb);
	int rc = 0;

	rc |= probe_c1_microarch(&tb);
	rc |= probe_c4_abi(&tb);
	rc |= probe_c8_timebase(&tb);
	rc |= probe_c9_ufs();
	probe_c6_sleep_diag();
	printf("SUMMARY: %s\n", rc == 0 ? "ALL PASS" : "FAIL");
	return rc;
}
