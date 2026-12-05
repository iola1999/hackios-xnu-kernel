#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <stdio.h>

typedef void (*Notify)(void *, uint32_t, uint64_t, uint64_t);

struct Observed {
    IOSurfaceID parent;
    IOSurfaceID child;
    unsigned parentEdges;
    unsigned childEdges;
    dispatch_semaphore_t seen;
};

static void
notified(void *context, uint32_t sid, uint64_t unused0, uint64_t unused1)
{
    struct Observed *o = context;
    if (sid == o->parent) {
        ++o->parentEdges;
    } else if (sid == o->child) {
        ++o->childEdges;
    } else {
        return;
    }
    dispatch_semaphore_signal(o->seen);
}

static bool
received(dispatch_semaphore_t seen, unsigned ms)
{
    return !dispatch_semaphore_wait(seen, dispatch_time(DISPATCH_TIME_NOW, ms * NSEC_PER_MSEC));
}

int
main(void)
{
    @autoreleasepool {
        CFTypeRef (*create)(Notify, uintptr_t, void *) = dlsym(RTLD_DEFAULT, "IOSurfaceNotifierCreate");
        void (*setQueue)(CFTypeRef, dispatch_queue_t) = dlsym(RTLD_DEFAULT, "IOSurfaceNotifierSetDispatchQueue");
        void (*invalidate)(CFTypeRef) = dlsym(RTLD_DEFAULT, "IOSurfaceNotifierInvalidate");
        IOSurfaceRef (*createChild)(IOSurfaceRef, CFDictionaryRef) = dlsym(RTLD_DEFAULT, "IOSurfaceCreateChildSurface");
        if (!create || !setQueue || !invalidate || !createChild) {
            fputs("IOSurface notifier or child API unavailable\n", stderr);
            return 2;
        }
        NSDictionary *props = @{ (id)kIOSurfaceWidth: @32, (id)kIOSurfaceHeight: @32,
                                 (id)kIOSurfaceBytesPerElement: @4 };
        IOSurfaceRef parent = IOSurfaceCreate((CFDictionaryRef)props);
        IOSurfaceRef child = parent ? createChild(parent, (CFDictionaryRef)props) : NULL;
        if (!child) {
            if (parent) CFRelease(parent);
            fputs("could not create the surface pair\n", stderr);
            return 2;
        }
        struct Observed o = { .parent = IOSurfaceGetID(parent), .child = IOSurfaceGetID(child),
                              .seen = dispatch_semaphore_create(0) };
        CFTypeRef notifier = create(notified, 0, &o);
        if (!notifier) {
            CFRelease(child);
            CFRelease(parent);
            dispatch_release(o.seen);
            fputs("could not register the surface notifier\n", stderr);
            return 3;
        }
        dispatch_queue_t queue = dispatch_queue_create("surface-notifications", DISPATCH_QUEUE_SERIAL);
        setQueue(notifier, queue);
        IOSurfaceIncrementUseCount(child);
        IOSurfaceIncrementUseCount(child);
        bool inUse = IOSurfaceIsInUse(parent) && IOSurfaceIsInUse(child);
        IOSurfaceDecrementUseCount(child);
        bool early = received(o.seen, 200);
        IOSurfaceDecrementUseCount(child);
        bool first = received(o.seen, 2000);
        bool second = received(o.seen, 2000);
        bool idle = !IOSurfaceIsInUse(parent) && !IOSurfaceIsInUse(child);

        invalidate(notifier);
        IOSurfaceIncrementUseCount(parent);
        IOSurfaceDecrementUseCount(parent);
        bool late = received(o.seen, 200);
        dispatch_sync(queue, ^{});
        bool ok = o.child != o.parent && inUse && idle && !early && first && second && !late &&
                  o.parentEdges == 1 && o.childEdges == 1;
        printf("in_use=%d idle=%d early=%d parent_edges=%u child_edges=%u after_invalidate=%d\n",
               inUse, idle, early, o.parentEdges, o.childEdges, late);
        CFRelease(notifier);
        dispatch_release(queue);
        dispatch_release(o.seen);
        CFRelease(child);
        CFRelease(parent);
        return ok ? 0 : 1;
    }
}
