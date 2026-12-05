/* Host fixture for the 23G90 notifier registration and connection-close paths. */
#include <array>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
using io_user_reference_t = uint64_t;
using OSAsyncReference64 = uint64_t[8];
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnBadArgument, kIOReturnNoMemory, kIOReturnNotOpen,
       kIOReturnInternalError, kIOReturnNotFound, kIOReturnNoResources };
enum { MACH_PORT_NULL, THREAD_UNINT, kIOAsyncCalloutRefconIndex, kIOUserNotifyOptionCanDrop };

static std::atomic<unsigned> nodes{}, adds{}, releases{};
template<class T> static T *allocate() { ++nodes; ++adds; return new T{}; }
#define IONewZero(type, count) allocate<type>()
#define IODelete(node, type, count) do { --nodes; delete node; } while (0)
#define OSSafeReleaseNULL(obj) assert((obj) == nullptr)

static std::mutex mutex;
static auto *gSurfaceLock = &mutex;
static std::condition_variable changed;
static void IOLockLock(std::mutex *m) { m->lock(); }
static void IOLockUnlock(std::mutex *m) { m->unlock(); }
static void IOLockWakeup(std::mutex *, bool *, bool) { changed.notify_all(); }
static void IOLockSleep(std::mutex *m, bool *, int) {
    std::unique_lock<std::mutex> held(*m, std::adopt_lock);
    changed.wait(held);
    held.release();
}

struct MiniIOSurface {
    uint32_t sid;
    MiniIOSurface *useParent;
    MiniIOSurface *nextZero = nullptr;
    struct { bool prohibitUseCount = false; } info;
    uint32_t useCount[2] = {};
    unsigned holders = 1;
    struct Shared { uint64_t useCount = 0; } sh;
    Shared *shared() { return &sh; }
};
static void surfaceHold(MiniIOSurface *s) { ++s->holders; }
static void surfaceUnhold(MiniIOSurface *s) { assert(s->holders); --s->holders; }

struct IOExternalMethodArguments {
    uint64_t *structureInput;
    size_t structureInputSize;
    uint64_t *asyncReference;
    unsigned asyncWakePort, asyncReferenceCount;
    unsigned scalarInputCount = 0, scalarOutputCount = 0, structureOutputSize = 0;
    void *structureInputDescriptor = nullptr, *structureOutputDescriptor = nullptr;
};
struct minisurf_client_ref {
    MiniIOSurface *surface;
    bool detached;
    uint32_t use[2];
    void *map = nullptr, *pixelMap = nullptr;
};
struct IOSurfaceRootUserClient {
    minisurf_client_ref fRefs[4]{};
    unsigned fRefCount = 0;
    bool fClosing = false;
    minisurf_client_ref *findRef(uint32_t, bool);
    void dropRef(minisurf_client_ref *);
    IOReturn methodSurfaceNotify(IOExternalMethodArguments *, bool);
    IOReturn useCountCommon(uint32_t, uint32_t, int);
    static void deliverZeroUses();
    void closeSurfaceRefs();

    void open(MiniIOSurface *s) {
        fRefs[fRefCount++].surface = s;
        surfaceHold(s);
    }
    static void setAsyncReference64(OSAsyncReference64 dst, unsigned port, uint64_t fn, uint64_t key) {
        dst[0] = port; dst[1] = fn; dst[2] = key;
    }
    static void releaseAsyncReference64(OSAsyncReference64 ref) { assert(ref[0]); ++releases; }
    static void sendAsyncResult64WithOptions(OSAsyncReference64 ref, int status,
                                             uint64_t *args, unsigned size, unsigned options);
};
#include "MiniIOSurfaceNotifier.inc"
#include "notifier-ref-methods.inc"

static std::vector<std::array<uint64_t, 3>> deliveries;
static std::mutex dispatchMutex;
static std::condition_variable dispatchChanged;
static bool sending, proceed;
void IOSurfaceRootUserClient::sendAsyncResult64WithOptions(OSAsyncReference64 ref, int status,
                                                           uint64_t *args, unsigned size, unsigned options) {
    assert(!status && size == 2 && !args[0] && options == kIOUserNotifyOptionCanDrop);
    std::unique_lock<std::mutex> held(dispatchMutex);
    sending = true;
    dispatchChanged.notify_all();
    dispatchChanged.wait(held, []{ return proceed; });
    deliveries.push_back({ref[0], ref[2], args[1]});
}
static int registration(IOSurfaceRootUserClient &c, bool add, unsigned port, uint64_t key) {
    uint64_t input[3]{0x10, key, 0}, async[3]{port, 0, 0};
    IOExternalMethodArguments args{input, sizeof(input), add ? async : nullptr, add ? port : 0, add ? 3u : 0u};
    return c.methodSurfaceNotify(&args, add);
}
int main() {
    MiniIOSurface parent{1, nullptr}, child{2, &parent}, unrelated{3, nullptr};
    IOSurfaceRootUserClient user, observer, other;
    user.open(&child);
    observer.open(&child);
    observer.open(&parent);
    other.open(&unrelated);
    assert(!registration(user, true, 11, 30));
    assert(!registration(observer, true, 12, 30));
    assert(registration(observer, true, 13, 30) == kIOReturnInternalError);
    assert(!registration(other, true, 14, 30));
    assert(registration(other, false, 0, 5) == kIOReturnBadArgument);
    assert(nodes == 3 && releases == 0);

    assert(!user.useCountCommon(2, 0, 1));
    assert(!user.useCountCommon(2, 0, 1));
    assert(!user.useCountCommon(2, 1, 1));
    assert(parent.sh.useCount == (1ULL << 32) + 1);
    assert(!user.useCountCommon(2, 0, -1));
    assert(!user.useCountCommon(2, 0, -1));
    assert(parent.sh.useCount == (1ULL << 32) && deliveries.empty());

    unsigned before = adds;
    std::thread close([&]{ user.closeSurfaceRefs(); });
    {
        std::unique_lock<std::mutex> held(dispatchMutex);
        dispatchChanged.wait(held, []{ return sending; });
    }
    std::thread invalidate([&]{ assert(!registration(observer, false, 0, 30)); });
    {
        std::lock_guard<std::mutex> held(dispatchMutex);
        proceed = true;
    }
    dispatchChanged.notify_all();
    close.join();
    invalidate.join();
    assert(adds == before && releases == 2);
    assert(parent.sh.useCount == 0 && child.sh.useCount == 0);
    assert((deliveries == decltype(deliveries){{12, 30, 2}, {12, 30, 1}}));
    assert(parent.holders == 2 && child.holders == 2);
    observer.closeSurfaceRefs();
    other.closeSurfaceRefs();
    assert(nodes == 0 && releases == 3 && parent.holders == 1 && child.holders == 1);
}
