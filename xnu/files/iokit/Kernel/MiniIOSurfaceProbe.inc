/* Logging helpers and the surfprobe implementation, included by MiniIOSurface.cpp. */
extern "C" void annibale_tl(const char * format, ...) __printflike(1, 2);

/* A line about a traced surface: IOLog lands in the loader's log through
 * console_write, where it outlives the kernel's own, short log. */
static void traceLine(const char * format, ...) __printflike(1, 2);
static void
traceLine(const char * format, ...)
{
	char line[256];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	IOLog("%s", line);
}

/*
 * surfprobe: a bounded observability probe for the surfaces video decoding hands to Metal.
 * Boot-arg surfprobe selects the surfaces: 1 is the S11 target set (large two-plane 4:2:0,
 * shorter edge at least 1400 pixels), 2 every two-plane 4:2:0 surface, 3 every surface of at
 * least 1 MiB, 4 every surface. surfprobe_of=NAME narrows the process; surfprobe_ro=1 includes
 * read-only locks and unlocks. The event budget is surfprobe_eps a second across the system
 * (0: unlimited) and surfprobe_per events of each kind per surface (0: unlimited); the defaults
 * keep an unexpected camera or compositor path from filling the loader log.
 */
static TUNABLE(uint32_t, gSurfaceProbe, "surfprobe", 0);
static TUNABLE(uint32_t, gSurfaceProbeEventsPerSecond, "surfprobe_eps", 8);
static TUNABLE(uint32_t, gSurfaceProbePerSurface, "surfprobe_per", 8);
static TUNABLE(uint32_t, gSurfaceProbeReadOnly, "surfprobe_ro", 0);
static char             gSurfaceProbeOf[32];
static IOLock *         gSurfaceProbeLock;
static uint64_t         gSurfaceProbeSecond;
static uint32_t         gSurfaceProbeUsed;
static uint32_t         gSurfaceProbeDropped;

struct minisurf_probe_sample {
	uint32_t firstNZ;
	uint32_t firstSize;
	uint32_t hash;
	uint32_t nz;
	uint32_t steps;
	uint32_t sum;
	uint32_t max;
};

static void
probeSampleBytes(const uint8_t * bytes, uint64_t size64, struct minisurf_probe_sample * sample)
{
	uint64_t size = size64;

	bzero(sample, sizeof(*sample));
	if (bytes == NULL || size == 0) {
		return;
	}
	if (size > 0xffffffffu) {
		size = 0xffffffffu;
	}
	sample->firstSize = size < 16 ? (uint32_t) size : 16;
	sample->hash = 2166136261u;
	for (uint32_t i = 0; i < sample->firstSize; i++) {
		sample->firstNZ += bytes[i] != 0;
		sample->hash = (sample->hash ^ bytes[i]) * 16777619u;
	}
	sample->steps = size < 64 ? (uint32_t) size : 64;
	for (uint32_t i = 0; i < sample->steps; i++) {
		uint64_t at = sample->steps == 1 ? 0 : (uint64_t) i * (size - 1) / (sample->steps - 1);
		uint8_t value = bytes[at];

		sample->nz += value != 0;
		sample->sum += value;
		if (value > sample->max) {
			sample->max = value;
		}
	}
}

static bool
probeVideo420(uint32_t format)
{
	return format == '420f' || format == '420v' || format == 'x420' || format == 'xf20' ||
	    format == 'x422' || format == 'xf22';
}

static bool
probeWanted(MiniIOSurface * s, uint32_t event, uint32_t options)
{
	if (gSurfaceProbe == 0 || event > MINISURF_PROBE_IMPORT) {
		return false;
	}
	if ((event == MINISURF_PROBE_LOCK || event == MINISURF_PROBE_UNLOCK) &&
	    (options & kSurfaceLockReadOnly) != 0 && !gSurfaceProbeReadOnly) {
		return false;
	}
	if (gSurfaceProbeOf[0] != 0) {
		char procname[32] = "?";

		proc_selfname(procname, sizeof(procname));
		if (strncmp(procname, gSurfaceProbeOf, strlen(gSurfaceProbeOf)) != 0) {
			return false;
		}
	}

	uint32_t width = s->info.width != 0 ? s->info.width : s->planes[0].width;
	uint32_t height = s->info.height != 0 ? s->info.height : s->planes[0].height;
	uint32_t shorter = width < height ? width : height;
	bool video = s->info.planeCount == 2 && probeVideo420(s->info.pixelFormat);

	switch (gSurfaceProbe) {
	case 1:
		return video && shorter >= 1400 && s->info.allocSize >= (2u << 20);
	case 2:
		return video;
	case 3:
		return s->info.allocSize >= (1u << 20);
	case 4:
		return true;
	default:
		return false;
	}
}

static bool
probeBudget(MiniIOSurface * s, uint32_t event)
{
	uint32_t reportDropped = 0;
	bool allowed = false;

	if (gSurfaceProbeLock == NULL) {
		return false;
	}
	IOLockLock(gSurfaceProbeLock);
	if ((gSurfaceProbePerSurface == 0 || s->probeCount[event] < gSurfaceProbePerSurface) &&
	    gSurfaceProbeEventsPerSecond == 0) {
		s->probeCount[event]++;
		allowed = true;
	} else if (gSurfaceProbePerSurface == 0 || s->probeCount[event] < gSurfaceProbePerSurface) {
		uint64_t now, second;

		absolutetime_to_nanoseconds(mach_absolute_time(), &now);
		second = now / NSEC_PER_SEC;
		if (second != gSurfaceProbeSecond) {
			reportDropped = gSurfaceProbeDropped;
			gSurfaceProbeSecond = second;
			gSurfaceProbeUsed = 0;
			gSurfaceProbeDropped = 0;
		}
		if (gSurfaceProbeUsed < gSurfaceProbeEventsPerSecond) {
			gSurfaceProbeUsed++;
			s->probeCount[event]++;
			allowed = true;
		} else {
			gSurfaceProbeDropped++;
		}
	}
	IOLockUnlock(gSurfaceProbeLock);
	if (reportDropped != 0) {
		annibale_tl("surfprobe: %u events over the per-second budget not printed\n", reportDropped);
	}
	return allowed;
}

static void
probeFormatText(uint32_t format, char text[5])
{
	for (unsigned i = 0; i < 4; i++) {
		uint8_t c = (uint8_t) (format >> (24 - i * 8));

		text[i] = c >= 0x20 && c <= 0x7e ? (char) c : '?';
	}
	text[4] = 0;
}

void
MiniIOSurfaceProbe(MiniIOSurface * s, uint32_t event, uint32_t options)
{
	static const char * const names[] = { "create", "lock", "unlock", "import" };
	struct minisurf_probe_sample base;
	char procname[32] = "?";
	char format[5];
	char deltaText[24] = "?";
	const char * backingKind;
	uint8_t * pixelBytes = s != NULL ? s->kpixels : NULL;
	uint32_t planeCount;

	if (s == NULL || !probeWanted(s, event, options) || !probeBudget(s, event)) {
		return;
	}
	proc_selfname(procname, sizeof(procname));
	probeFormatText(s->info.pixelFormat, format);
	backingKind = s->backing != NULL ? "child" : s->client != NULL ? "client" : "root";
	if (s->client == NULL) {
		IOMemoryDescriptor * storage = s->backing != NULL ? s->backing : s->memory;
		IOBufferMemoryDescriptor * storageBuffer = OSDynamicCast(IOBufferMemoryDescriptor, storage);
		uint8_t * storageBytes = storageBuffer != NULL ? (uint8_t *) storageBuffer->getBytesNoCopy() : NULL;

		if (storageBytes != NULL) {
			uint64_t storageLength = storageBuffer->getLength();

			if (s->backingOffset <= storageLength && s->info.allocSize <= storageLength - s->backingOffset) {
				pixelBytes = storageBytes + s->backingOffset;
			}
			if (s->kpixels != NULL) {
				int64_t delta = (int64_t) ((uint64_t) (uintptr_t) s->kpixels -
				    ((uint64_t) (uintptr_t) storageBytes + s->backingOffset));

				snprintf(deltaText, sizeof(deltaText), "%lld", (long long) delta);
			}
		}
	}
	probeSampleBytes(pixelBytes, s->info.allocSize, &base);
	annibale_tl("surfprobe: %s %s[%d] sid %u seed %u opt %#x %ux%u '%s' alloc %u pl %u ioff %u %s bo %llu bl %llu kd %s "
	    "base f %u/%u h %08x nz %u/%u sum %u mx %u\n", names[event], procname, proc_selfpid(), s->sid,
	    s->shared() != NULL ? s->shared()->seed : 0, options, s->info.width, s->info.height, format,
	    s->info.allocSize, s->info.planeCount, s->info.offset, backingKind,
	    (unsigned long long) s->backingOffset, (unsigned long long) s->backingLength, deltaText,
	    base.firstNZ, base.firstSize, base.hash, base.nz, base.steps, base.sum, base.max);

	planeCount = s->info.planeCount != 0 ? s->info.planeCount : 1;
	for (uint32_t i = 0; i < planeCount && i < MINISURF_MAX_PLANES; i++) {
		struct minisurf_plane * plane = &s->planes[i];
		struct minisurf_probe_sample sample;
		uint64_t available = 0;
		uint64_t size = plane->size;

		if ((uint64_t) plane->offset < s->info.allocSize) {
			available = s->info.allocSize - plane->offset;
		}
		if (size > available) {
			size = available;
		}
		probeSampleBytes(pixelBytes != NULL ? pixelBytes + plane->offset : NULL, size, &sample);
		annibale_tl("surfprobe: %s %s[%d] sid %u p%u %ux%u off %u row %u sz %u f %u/%u h %08x nz %u/%u sum %u mx %u\n",
		    names[event], procname, proc_selfpid(), s->sid, i, plane->width, plane->height, plane->offset,
		    plane->bytesPerRow, plane->size, sample.firstNZ, sample.firstSize, sample.hash, sample.nz, sample.steps,
		    sample.sum, sample.max);
	}
}
