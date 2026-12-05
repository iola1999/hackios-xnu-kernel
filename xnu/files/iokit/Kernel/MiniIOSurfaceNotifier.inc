/* Only clients with a live reference to a surface receive its zero-use edge. */
struct minisurf_notifier {
	IOSurfaceRootUserClient * owner;
	OSAsyncReference64 async;
	struct minisurf_notifier * next;
};

static struct minisurf_notifier * gNotifiers;
static MiniIOSurface * gZeroHead;
static MiniIOSurface * gZeroTail;
static bool gSendingZeroUses;

/* Freeze registration and reference membership across out-of-lock Mach sends. */
static void
lockSurfaceRefs(void)
{
	IOLockLock(gSurfaceLock);
	while (gSendingZeroUses) {
		IOLockSleep(gSurfaceLock, &gSendingZeroUses, THREAD_UNINT);
	}
}

static void
changeSurfaceUse(MiniIOSurface * surface, uint32_t category, int delta)
{
	for (MiniIOSurface * s = surface; s != NULL && !s->info.prohibitUseCount; s = s->useParent) {
		s->useCount[category] += delta;
		uint64_t uses = (uint64_t) s->useCount[1] << 32 | s->useCount[0];
		s->shared()->useCount = uses;
		if (uses == 0 && gNotifiers != NULL) {
			/* A decrement-only close batch reaches zero at most once per surface. */
			surfaceHold(s);
			s->nextZero = NULL;
			if (gZeroTail != NULL) {
				gZeroTail->nextZero = s;
			} else {
				gZeroHead = s;
			}
			gZeroTail = s;
		}
	}
}

/* Called with gSurfaceLock held. No recipient or message arrays are allocated. */
void
IOSurfaceRootUserClient::deliverZeroUses(void)
{
	if (gZeroHead == NULL) {
		return;
	}
	gSendingZeroUses = true;
	IOLockUnlock(gSurfaceLock);
	for (MiniIOSurface * s = gZeroHead; s != NULL; s = s->nextZero) {
		io_user_reference_t payload[2] = { 0, s->sid };
		for (minisurf_notifier * n = gNotifiers; n != NULL; n = n->next) {
			if (n->owner->findRef(s->sid, false) != NULL) {
				sendAsyncResult64WithOptions(n->async, kIOReturnSuccess, payload, 2,
				    kIOUserNotifyOptionCanDrop);
			}
		}
	}
	IOLockLock(gSurfaceLock);
	while (gZeroHead != NULL) {
		MiniIOSurface * s = gZeroHead;
		gZeroHead = s->nextZero;
		s->nextZero = NULL;
		surfaceUnhold(s);
	}
	gZeroTail = NULL;
	gSendingZeroUses = false;
	IOLockWakeup(gSurfaceLock, &gSendingZeroUses, false);
}

IOReturn
IOSurfaceRootUserClient::methodSurfaceNotify(IOExternalMethodArguments * args, bool add)
{
	uint64_t input[3];
	if (args->structureInput == NULL || args->structureInputSize != sizeof(input) ||
	    args->structureInputDescriptor != NULL || args->scalarInputCount || args->scalarOutputCount ||
	    args->structureOutputSize || args->structureOutputDescriptor != NULL ||
	    (add && (args->asyncWakePort == MACH_PORT_NULL || args->asyncReferenceCount < 3 ||
	    args->asyncReference == NULL)) || (!add && args->asyncWakePort != MACH_PORT_NULL)) {
		return kIOReturnBadArgument;
	}
	memcpy(input, args->structureInput, sizeof(input));
	minisurf_notifier * node = NULL;
	if (add) {
		node = IONewZero(minisurf_notifier, 1);
		if (node == NULL) {
			return kIOReturnNoMemory;
		}
		node->owner = this;
		node->async[0] = args->asyncReference[0];
		setAsyncReference64(node->async, args->asyncWakePort, input[0], input[1]);
	}
	lockSurfaceRefs();
	minisurf_notifier ** slot = &gNotifiers;
	while (*slot != NULL && ((*slot)->owner != this ||
	    (*slot)->async[kIOAsyncCalloutRefconIndex] != input[1])) {
		slot = &(*slot)->next;
	}
	IOReturn ret = kIOReturnSuccess;
	if (fClosing) {
		ret = kIOReturnNotOpen;
	} else if (add && *slot != NULL) {
		ret = kIOReturnInternalError;
	} else if (add) {
		node->next = gNotifiers;
		gNotifiers = node;
		node = NULL;
	} else if (*slot == NULL) {
		ret = kIOReturnBadArgument;
	} else {
		node = *slot;
		*slot = node->next;
	}
	IOLockUnlock(gSurfaceLock);
	if (node != NULL) {
		if (!add) {
			releaseAsyncReference64(node->async);
		}
		/* MIG disposes of the incoming send right on a failed registration. */
		IODelete(node, minisurf_notifier, 1);
	}
	return ret;
}

void
IOSurfaceRootUserClient::closeSurfaceRefs(void)
{
	minisurf_notifier * removed = NULL;
	lockSurfaceRefs();
	fClosing = true;
	minisurf_notifier ** slot = &gNotifiers;
	while (*slot != NULL) {
		minisurf_notifier * n = *slot;
		if (n->owner == this) {
			*slot = n->next;
			n->next = removed;
			removed = n;
		} else {
			slot = &n->next;
		}
	}
	while (fRefCount != 0) {
		dropRef(&fRefs[fRefCount - 1]);
	}
	deliverZeroUses();
	IOLockUnlock(gSurfaceLock);
	while (removed != NULL) {
		minisurf_notifier * n = removed;
		removed = n->next;
		releaseAsyncReference64(n->async);
		IODelete(n, minisurf_notifier, 1);
	}
}
