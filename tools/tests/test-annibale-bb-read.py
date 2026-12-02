#!/usr/bin/env python3
"""Compile the bridge's IOKit read paths with deterministic scheduling stubs."""
import subprocess
import sys
import tempfile
from pathlib import Path

IOKIT = Path(__file__).resolve().parents[2] / "xnu/files/iokit/Kernel"

STUBS = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
using IOReturn = int;
using io_user_reference_t = uint64_t;
using OSAsyncReference64 = io_user_reference_t[8];
using thread_call_param_t = void *;
enum { kIOReturnSuccess, kIOReturnBadArgument, kIOReturnVMError, kIOReturnOverrun,
       kIOReturnAborted, kIOReturnNoResources, kIOReturnNotOpen, kIOReturnTimeout };
enum { THREAD_AWAKENED, THREAD_TIMED_OUT, THREAD_INTERRUPTIBLE, kSecondScale, kIODirectionIn };
constexpr uint32_t BBB_CHANNEL_COUNT = 1;
static bool held;
static void (*on_sleep)(), (*on_prepare)();
static unsigned sleep_calls, live_memory, pending_completions;
static IOReturn async_status;
static uint64_t async_length;
static unsigned scheduled;
static int *bb_lock, *bb_complete_call;
static void IOLockLock(int *) { assert(!held); held = true; }
static void IOLockUnlock(int *) { assert(held); held = false; }
static void IOLockWakeup(int *, void *, bool) { assert(held); }
static int IOLockSleepDeadline(int *lock, void *, uint64_t, int) {
    auto action = on_sleep;
    on_sleep = nullptr;
    ++sleep_calls;
    if (!action) return THREAD_TIMED_OUT;
    IOLockUnlock(lock);
    action();
    IOLockLock(lock);
    return THREAD_AWAKENED;
}
static void clock_interval_to_deadline(uint32_t seconds, int, uint64_t *out) { *out = seconds; }
static void thread_call_enter(int *) { assert(held); ++scheduled; }
static void IOFreeData(void *p, uint32_t) { assert(!held); free(p); }

struct IOMemoryDescriptor {
    uint8_t *buffer;
    static IOMemoryDescriptor *withAddressRange(uint64_t addr, uint32_t, int, void *) {
        assert(!held);
        ++live_memory;
        return new IOMemoryDescriptor{reinterpret_cast<uint8_t *>(addr)};
    }
    IOReturn prepare() {
        auto action = on_prepare;
        on_prepare = nullptr;
        if (action) action();
        return kIOReturnSuccess;
    }
    uint32_t writeBytes(unsigned offset, const void *data, uint32_t n) {
        memcpy(buffer + offset, data, n);
        return n;
    }
    void complete() { assert(!held); }
    void release() { assert(!held); --live_memory; delete this; }
};
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)
struct IOExternalMethodArguments {
    bool async;
    uint32_t scalarInputCount;
    uint64_t scalarInput[2];
    uint8_t *output;
};
struct AnnibaleBBAsync {
    static void send(OSAsyncReference64, IOReturn status, io_user_reference_t *args, uint32_t count) {
        assert(!held && count == 1);
        ++pending_completions;
        async_status = status;
        async_length = args[0];
    }
};
static bool bb_is_async(IOExternalMethodArguments *args) { return args->async; }
static void bb_copy_reference(OSAsyncReference64, IOExternalMethodArguments *) {}
static IOReturn bb_copy_out(IOExternalMethodArguments *args, const uint8_t *data, uint32_t n) {
    assert(!held);
    memcpy(args->output, data, n);
    return kIOReturnSuccess;
}
class AppleBasebandPCIUserClient {
    uint32_t fChannel = 0;
    void *fTask = nullptr;
public:
    void closeChannel();
    IOReturn read(IOExternalMethodArguments *args);
};
'''

CASES = r'''
static AppleBasebandPCIUserClient first, second;
static bb_channel &channel = bb_ch[0];
static uint8_t output[128];
static IOExternalMethodArguments sync_read{false, 0, {}, output};
static IOExternalMethodArguments async_read{true, 2, {reinterpret_cast<uint64_t>(output), sizeof(output)}, output};
static void enqueue_frame() {
    auto *data = static_cast<uint8_t *>(malloc(1));
    *data = 0x5a;
    channel.frames[(channel.head + channel.count++) % BB_QUEUE] = {1, data};
}
static void abort_first() { bb_cancel_reads(0, &first, false); }

int main() {
    channel.owner = &first;
    enqueue_frame();
    assert(second.read(&sync_read) == kIOReturnNotOpen && channel.count == 1);
    assert(second.read(&async_read) == kIOReturnNotOpen && live_memory == 0);
    assert(first.read(&sync_read) == kIOReturnSuccess && channel.count == 0 && output[0] == 0x5a);

    sleep_calls = 0;
    on_sleep = abort_first;
    assert(first.read(&sync_read) == kIOReturnAborted && sleep_calls == 1 && channel.owner == &first);
    assert(first.read(&sync_read) == kIOReturnTimeout);

    on_sleep = [] { first.closeChannel(); channel.owner = &second; enqueue_frame(); };
    assert(first.read(&sync_read) == kIOReturnAborted && channel.count == 1);
    assert(second.read(&sync_read) == kIOReturnSuccess && channel.count == 0);
    second.closeChannel();

    channel.owner = &first;
    on_prepare = [] { first.closeChannel(); channel.owner = &first; };
    assert(first.read(&async_read) == kIOReturnAborted);
    assert(channel.reads_waiting == 0 && live_memory == 0 && pending_completions == 0);

    assert(first.read(&async_read) == kIOReturnSuccess && channel.reads_waiting == 1);
    second.closeChannel();
    assert(channel.reads_waiting == 1 && channel.owner == &first);
    abort_first();
    assert(pending_completions == 1 && async_status == kIOReturnAborted && async_length == 0);
    assert(channel.owner == &first && live_memory == 0);
    enqueue_frame();
    assert(first.read(&async_read) == kIOReturnSuccess && scheduled == 1);
    bb_complete(nullptr, nullptr);
    assert(pending_completions == 2 && async_status == kIOReturnSuccess && async_length == 1 && output[0] == 0x5a);
    assert(channel.reads_waiting == 0 && channel.count == 0 && live_memory == 0);

    enqueue_frame();
    abort_first();
    assert(channel.count == 1);
    first.closeChannel();
    assert(channel.count == 1 && channel.owner == nullptr);
    channel.owner = &second;
    assert(second.read(&sync_read) == kIOReturnSuccess && channel.count == 0 && output[0] == 0x5a);
    second.closeChannel();
}
'''


def excerpt(source, start, end):
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


def main():
    bridge = (IOKIT / "AnnibaleBaseband.cpp").read_text()
    clients = (IOKIT / "AnnibaleBasebandClients.inc").read_text()
    code = "\n".join((STUBS,
                      excerpt(bridge, "#define BB_FRAME_MAX", "namespace {"),
                      excerpt(bridge, "struct bb_frame {", "struct bb_tx {"),
                      "static bb_channel bb_ch[BBB_CHANNEL_COUNT];",
                      excerpt(bridge, "static bb_frame\nbb_pop", "static uint32_t\nbb_qmux_channel"),
                      excerpt(bridge, "static void\nbb_finish_read", "/* ------------------------------------------------------------------ user memory"),
                      excerpt(clients, "void\nAppleBasebandPCIUserClient::closeChannel", "IOReturn\nAppleBasebandPCIUserClient::clientClose"),
                      excerpt(clients, "IOReturn\nAppleBasebandPCIUserClient::read(", "/* IOABPClass::readRegister"),
                      CASES))
    with tempfile.TemporaryDirectory() as tmp:
        unit = Path(tmp) / "bridge-read.cpp"
        binary = Path(tmp) / "test"

        def run(source):
            unit.write_text(source)
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            str(unit), "-o", str(binary)], check=True)
            return subprocess.run([str(binary)], capture_output=True, text=True)

        result = run(code)
        if result.returncode != 0:
            sys.exit(result.stderr)
        print("baseband read lifecycle: passed")
        if "--mutations" in sys.argv:
            for old, new in (("ch->read_epoch++;", "(void)ch->read_epoch;"),
                             ("if (ch->read_epoch != epoch)", "if (ch->owner != this)")):
                assert old in code
                result = run(code.replace(old, new, 1))
                assert result.returncode != 0 and "assertion failed" in result.stderr.lower(), result.stderr
            print("baseband read lifecycle: both mutations rejected")


if __name__ == "__main__":
    main()
