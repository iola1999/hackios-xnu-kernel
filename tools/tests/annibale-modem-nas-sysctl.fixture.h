#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

struct sysctl_req {
	user_addr_t newptr;
	size_t newlen;
	void *oldptr;
	size_t oldlen;
};
#define SYSCTL_HANDLER_ARGS (void *oidp, void *arg1, int arg2, struct sysctl_req *req)
#define SYSCTL_PROC(...)

static int
test_sysctl_in(struct sysctl_req *req, void *p, size_t n)
{
	assert(req->newptr && req->newlen == n);
	memcpy(p, (const void *)(uintptr_t)req->newptr, n);
	return 0;
}

static int
test_sysctl_out(struct sysctl_req *req, const void *p, size_t n)
{
	assert(req->oldptr && req->oldlen == n);
	memcpy(req->oldptr, p, n);
	return 0;
}

#define SYSCTL_IN test_sysctl_in
#define SYSCTL_OUT test_sysctl_out
