/* Blit calls only record work. The command buffer executes these entries in the
 * same list as draws and dispatches, with the same resource ownership. */
static int
rw_run_copy(AnnibaleMetalWork *work, char *why, size_t why_size)
{
	if (work->copyKind == RW_COPY_FILL) {
		if (mesa.buffer_fill_nowait != NULL && !rw_sync_draws())
			return mesa.buffer_fill_nowait([work->buffers[0] mesaBuffer], work->copyOffsets[0],
			    work->copyLength, (uint8_t)work->copySize[0], why, why_size);
		if (mesa.buffer_fill)
			return mesa.buffer_fill([work->buffers[0] mesaBuffer], work->copyOffsets[0],
			    work->copyLength, (uint8_t)work->copySize[0], why, why_size);
		snprintf(why, why_size, "AIR library lacks buffer fill support");
		return -1;
	}
	if (work->copyKind == RW_COPY_RGB2P_BEGIN || work->copyKind == RW_COPY_RGB2P_END) {
		if (mesa.texture_rgb2p_pass)
			return mesa.texture_rgb2p_pass([work->textures[0] mesaTexture],
			    work->copyKind == RW_COPY_RGB2P_BEGIN, why, why_size);
		snprintf(why, why_size, "AIR library lacks RGB2P render-pass support");
		return -1;
	}
	if (work->copyKind == RW_COPY_ROTATION_LOAD || work->copyKind == RW_COPY_ROTATION_STORE) {
		AnnibaleMetalTexture *texture = work->textures[0];
		return mesa.texture_rotate([texture mesaTexture], [texture annibaleRotationStorage],
		    work->copyKind == RW_COPY_ROTATION_LOAD, why, why_size);
	}
	if (work->copyKind == RW_COPY_CLEAR) {
		struct rwa_texture *color[8] = { 0 }, *resolve[8] = { 0 };
		id owner = work->depth;
		for (unsigned i = 0; i < work->colorCount; i++) {
			color[i] = [work->color[i] mesaTexture];
			resolve[i] = [work->resolve[i] mesaTexture];
			if (work->color[i]) owner = work->color[i];
		}
		struct rwa_texture *depth = [work->depth mesaTexture];
		if (work->depth && !depth) {
			snprintf(why, why_size, "clear depth attachment is not an AIR texture");
			return -1;
		}
		struct rwa_draw pass = { .color = color, .color_count = work->colorCount, .resolve = resolve,
			.clear_color = work->clears ? &work->clearColor[0][0] : NULL,
			.discard = work->discards, .depth = depth,
			.clear_depth = work->clearsDepth ? &work->clearDepth : NULL,
			.clear_stencil = work->clearsStencil ? &work->clearStencil : NULL };
		if (mesa.render_clear)
			return mesa.render_clear([[owner device] mesaDevice], &pass, why, why_size);
		snprintf(why, why_size, "AIR library lacks render-pass clear support");
		return -1;
	}
	if (work->copyKind == RW_COPY_ERROR) {
		snprintf(why, why_size, "%s", work->copyError);
		return -1;
	}
	if (work->copyKind == RW_COPY_BUFFER) {
		if (mesa.buffer_copy_nowait != NULL && !rw_sync_draws()) {
			return mesa.buffer_copy_nowait([work->buffers[0] mesaBuffer], work->copyOffsets[0],
				[work->buffers[1] mesaBuffer], work->copyOffsets[1], work->copyLength,
				why, why_size);
		}
		if (mesa.buffer_copy) {
			return mesa.buffer_copy([work->buffers[0] mesaBuffer], work->copyOffsets[0],
				[work->buffers[1] mesaBuffer], work->copyOffsets[1], work->copyLength,
				why, why_size);
		}
	}
	if (work->copyKind == RW_COPY_MIPMAP) {
		if (mesa.texture_generate_mipmaps == NULL) {
			snprintf(why, why_size, "this compiler library does not generate mipmaps");
			return -1;
		}
		return mesa.texture_generate_mipmaps([work->textures[0] mesaTexture], why,
						     why_size);
	}
	/* Written by the processor from the buffer's memory when the command buffer reaches it,
	 * which is how -replaceRegion: fills a texture; MercuryPosterExtension uploads its KTX
	 * textures this way. */
	if (work->copyKind == RW_COPY_BUFFER_TEXTURE && mesa.texture_write) {
		id owner = work->textures[0] ? (id)work->textures[0] : (id)work->buffers[0];
		if (mesa.finish != NULL) {
			if (mesa.finish([[owner device] mesaDevice], why, why_size) != 0)
				return -1;
		}
		const char *bytes = [work->buffers[0] contents];

		return mesa.texture_write([work->textures[0] mesaTexture], work->copyLevels[1],
			work->copySlices[1], work->copyOrigins[1], work->copySize,
			bytes ? bytes + work->copyOffsets[0] : NULL, work->copyLength, why, why_size);
	}
	if (work->copyKind == RW_COPY_TEXTURE) {
		if (mesa.texture_copy_nowait != NULL && !rw_sync_draws()) {
			return mesa.texture_copy_nowait([work->textures[0] mesaTexture], work->copyLevels[0],
				work->copySlices[0], work->copyOrigins[0], [work->textures[1] mesaTexture],
				work->copyLevels[1], work->copySlices[1], work->copyOrigins[1],
				work->copySize, why, why_size);
		}
		if (mesa.texture_copy) {
			return mesa.texture_copy([work->textures[0] mesaTexture], work->copyLevels[0],
				work->copySlices[0], work->copyOrigins[0], [work->textures[1] mesaTexture],
				work->copyLevels[1], work->copySlices[1], work->copyOrigins[1],
				work->copySize, why, why_size);
		}
	}
	snprintf(why, why_size, "this compiler library does not implement the requested copy");
	return -1;
}

#include <objc/runtime.h>

/* A selector nobody answers aborts the process, and backboardd died fifteen times in one run on
 * -generateMipmapsForTexture: before anything was drawn. What a protocol of this encoder declares
 * is answered by forwarding: one log line each, so a single run shows every gap instead of only the
 * first. A selector no protocol declares still aborts. The protocols are looked up by name because
 * this file also builds into a host test that does not link Metal. */
static BOOL
protocol_declares(const char *name, SEL selector, struct objc_method_description *out)
{
	Protocol *protocol = objc_getProtocol(name);

	if (protocol == NULL) {
		return NO;
	}
	*out = protocol_getMethodDescription(protocol, selector, YES, YES);
	if (out->types == NULL) {
		*out = protocol_getMethodDescription(protocol, selector, NO, YES);
	}
	return out->types != NULL;
}

@interface AnnibaleMetalBlitEncoder : _MTLCommandEncoder {
	AnnibaleMetalCommandBuffer *_commandBuffer;
	BOOL _ended;
}
- (instancetype)initWithAnnibaleCommandBuffer:(AnnibaleMetalCommandBuffer *)commandBuffer;
@end

@implementation AnnibaleMetalBlitEncoder
- (instancetype)initWithAnnibaleCommandBuffer:(AnnibaleMetalCommandBuffer *)commandBuffer
{
	self = [super initWithCommandBuffer:commandBuffer];
	if (self) _commandBuffer = commandBuffer;
	return self;
}

- (id)device { return [_commandBuffer device]; }

- (void)rejectCopy:(const char *)reason
{
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_ERROR;
	snprintf(work->copyError, sizeof(work->copyError), "%s", reason);
	[_commandBuffer recordWork:work];
	[work release];
}

- (BOOL)acceptSource:(id)source destination:(id)destination resourceClass:(Class)cls
{
	if (_ended) {
		[NSException raise:NSInternalInconsistencyException format:@"copy after endEncoding"];
		return NO;
	}
	if (![source isKindOfClass:cls] || ![destination isKindOfClass:cls] ||
	    [source device] != [self device] || [destination device] != [self device]) {
		[self rejectCopy:"copy requires an active encoder and resources from its device"];
		return NO;
	}
	return YES;
}

- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value
{
	if (![self acceptSource:buffer destination:buffer resourceClass:[AnnibaleMetalBuffer class]])
		return;
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_FILL;
	work->count = 1;
	work->buffers[0] = buffer;
	work->copyOffsets[0] = range.location;
	work->copyLength = range.length;
	work->copySize[0] = value;
	[_commandBuffer recordWork:work];
	[work release];
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)sourceOffset
	      toBuffer:(id)destination destinationOffset:(NSUInteger)destinationOffset
		  size:(NSUInteger)size
{
	if (![self acceptSource:source destination:destination resourceClass:[AnnibaleMetalBuffer class]])
		return;
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_BUFFER;
	work->count = 2;
	work->buffers[0] = source;
	work->buffers[1] = destination;
	work->copyOffsets[0] = sourceOffset;
	work->copyOffsets[1] = destinationOffset;
	work->copyLength = size;
	[_commandBuffer recordWork:work];
	[work release];
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)bytesPerRow sourceBytesPerImage:(NSUInteger)bytesPerImage
	    sourceSize:(MTLSize)size toTexture:(id)destination
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)origin
{
	(void)bytesPerImage;   /* rwa_texture_write takes a 3D region's slices as packed rows */
	if (_ended || ![source isKindOfClass:[AnnibaleMetalBuffer class]] ||
	    ![destination isKindOfClass:[AnnibaleMetalTexture class]] ||
	    [source device] != [self device] || [destination device] != [self device]) {
		[self rejectCopy:"buffer-to-texture copy requires an active encoder and a buffer and "
				 "a texture of its device"];
		return;
	}
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_BUFFER_TEXTURE;
	work->count = 1;
	work->buffers[0] = source;
	work->textureCount = 1;
	work->textures[0] = destination;
	work->copyOffsets[0] = sourceOffset;
	work->copyLength = bytesPerRow;
	work->copyLevels[1] = (unsigned)level;
	work->copySlices[1] = (unsigned)slice;
	unsigned to[3] = { origin.x, origin.y, origin.z };
	unsigned extent[3] = { size.width, size.height, size.depth };
	memcpy(work->copyOrigins[1], to, sizeof(to));
	memcpy(work->copySize, extent, sizeof(extent));
	[_commandBuffer recordWork:work];
	[work release];
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)bytesPerRow sourceBytesPerImage:(NSUInteger)bytesPerImage
	    sourceSize:(MTLSize)size toTexture:(id)destination
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)origin options:(NSUInteger)options
{
	/* MTLBlitOptionRowLinearPVRTC needs nothing here: a non-zero sourceBytesPerRow reaches
	 * rwa_texture_write as rows of blocks, which is how an Apple GPU reads a PVRTC copy from a
	 * buffer with or without the option. */
	(void)options;
	[self copyFromBuffer:source sourceOffset:sourceOffset sourceBytesPerRow:bytesPerRow
	 sourceBytesPerImage:bytesPerImage sourceSize:size toTexture:destination
	    destinationSlice:slice destinationLevel:level destinationOrigin:origin];
}

- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)sourceSlice
	   sourceLevel:(NSUInteger)sourceLevel sourceOrigin:(MTLOrigin)sourceOrigin
	    sourceSize:(MTLSize)size toTexture:(id)destination
      destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
{
	if (![self acceptSource:source destination:destination resourceClass:[AnnibaleMetalTexture class]])
		return;
	if (sourceSlice > UINT32_MAX || sourceLevel > UINT32_MAX ||
	    destinationSlice > UINT32_MAX || destinationLevel > UINT32_MAX ||
	    sourceOrigin.x > UINT32_MAX || sourceOrigin.y > UINT32_MAX || sourceOrigin.z > UINT32_MAX ||
	    destinationOrigin.x > UINT32_MAX || destinationOrigin.y > UINT32_MAX || destinationOrigin.z > UINT32_MAX ||
	    size.width > UINT32_MAX || size.height > UINT32_MAX || size.depth > UINT32_MAX) {
		[self rejectCopy:"texture copy parameters exceed the 32-bit resource contract"];
		return;
	}
	/* Still-capture triage: name an IOSurface a copy writes to (A1 first-shot dark). */
	static unsigned said_blit;
	void *sf = [destination respondsToSelector:sel_registerName("iosurface")] ?
	    ((void *(*)(id, SEL))objc_msgSend)(destination, sel_registerName("iosurface")) : NULL;
	if (sf != NULL && said_blit++ < 96) {
		rw_print("blit targets surface %u plane %lu\n", ann_surface_id(sf),
			 (unsigned long)((NSUInteger(*)(id, SEL))objc_msgSend)(
			     destination, sel_registerName("iosurfacePlane")));
	}
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_TEXTURE;
	work->textureCount = 2;
	work->textures[0] = source;
	work->textures[1] = destination;
	work->copyLevels[0] = sourceLevel;
	work->copyLevels[1] = destinationLevel;
	work->copySlices[0] = sourceSlice;
	work->copySlices[1] = destinationSlice;
	unsigned from[3] = { sourceOrigin.x, sourceOrigin.y, sourceOrigin.z };
	unsigned to[3] = { destinationOrigin.x, destinationOrigin.y, destinationOrigin.z };
	unsigned extent[3] = { size.width, size.height, size.depth };
	memcpy(work->copyOrigins[0], from, sizeof(from));
	memcpy(work->copyOrigins[1], to, sizeof(to));
	memcpy(work->copySize, extent, sizeof(extent));
	[_commandBuffer recordWork:work];
	[work release];
}

/* Whole levels and slices, recorded as one region copy each. */
- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)sourceSlice
	   sourceLevel:(NSUInteger)sourceLevel toTexture:(id)destination
      destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
	    sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount
{
	if (![self acceptSource:source destination:destination resourceClass:[AnnibaleMetalTexture class]])
		return;
	id<MTLTexture> from = source;

	for (NSUInteger l = 0; l < levelCount; l++) {
		NSUInteger level = sourceLevel + l;
		MTLSize size = MTLSizeMake(MAX([from width] >> level, 1), MAX([from height] >> level, 1),
					   MAX([from depth] >> level, 1));

		for (NSUInteger s = 0; s < sliceCount; s++)
			[self copyFromTexture:source sourceSlice:sourceSlice + s sourceLevel:level
				 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:size toTexture:destination
			     destinationSlice:destinationSlice + s destinationLevel:destinationLevel + l
			    destinationOrigin:MTLOriginMake(0, 0, 0)];
	}
}

- (void)copyFromTexture:(id)source toTexture:(id)destination
{
	if (![self acceptSource:source destination:destination resourceClass:[AnnibaleMetalTexture class]])
		return;
	id<MTLTexture> from = source, to = destination;
	MTLTextureType fromType = [from textureType], toType = [to textureType];
	NSUInteger fromSlices = [from arrayLength] *
	    (fromType == MTLTextureTypeCube || fromType == MTLTextureTypeCubeArray ? 6u : 1u);
	NSUInteger toSlices = [to arrayLength] *
	    (toType == MTLTextureTypeCube || toType == MTLTextureTypeCubeArray ? 6u : 1u);
	NSUInteger slices = MIN(fromSlices, toSlices);
	NSUInteger levels = MIN([from mipmapLevelCount], [to mipmapLevelCount]);

	[self copyFromTexture:source sourceSlice:0 sourceLevel:0 toTexture:destination
	     destinationSlice:0 destinationLevel:0 sliceCount:slices levelCount:levels];
}

- (void)generateMipmapsForTexture:(id)texture
{
	if (_ended) {
		[NSException raise:NSInternalInconsistencyException format:@"copy after endEncoding"];
		return;
	}
	if (![texture isKindOfClass:[AnnibaleMetalTexture class]] || [texture device] != [self device]) {
		[self rejectCopy:"mipmap generation requires a texture of this device"];
		return;
	}
	/* Recorded, not run: level 0 is written by whatever this command buffer drew into it
	 * earlier, and the downsample has to happen after that and before whatever samples the
	 * higher levels. The command buffer runs its work in the order it was recorded.
	 */
	AnnibaleMetalWork *work = [[AnnibaleMetalWork alloc] init];
	work->copyKind = RW_COPY_MIPMAP;
	work->textures[0] = texture;
	work->textureCount = 1;
	[_commandBuffer recordWork:work];
	[work release];
}

/* Texture contents live in one layout in memory the GPU and the CPU read alike, so there is
 * no migration for these four to record: the access-optimization they exist to arrange is
 * already the only state a texture here has. They must still be implemented, because
 * _MTLCommandEncoder answers them with a raise of doesNotRecognizeSelector, and a raise the
 * superclass implementation performs never reaches methodSignatureForSelector below -- the
 * object aborts where a protocol-declared gap would only log. smoba (Unity) sends
 * -optimizeContentsForGPUAccess: while it uploads its first textures, two seconds into
 * launch, and died of exactly that on 2026-12-08. */
- (void)optimizeContentsForGPUAccess:(id)texture
{
	(void)texture;
}

- (void)optimizeContentsForGPUAccess:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
	(void)texture; (void)slice; (void)level;
}

- (void)optimizeContentsForCPUAccess:(id)texture
{
	(void)texture;
}

- (void)optimizeContentsForCPUAccess:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
	(void)texture; (void)slice; (void)level;
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector
{
	NSMethodSignature *signature = [super methodSignatureForSelector:selector];
	struct objc_method_description description;

	if (signature == NULL &&
	    (protocol_declares("MTLBlitCommandEncoder", selector, &description) ||
	     protocol_declares("MTLCommandEncoder", selector, &description))) {
		signature = [NSMethodSignature signatureWithObjCTypes:description.types];
	}
	return signature;
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
	static const char none[32];
	NSUInteger length = invocation.methodSignature.methodReturnLength;

	rw_print("blit selector %s is not implemented\n", sel_getName(invocation.selector));
	if (length > 0 && length <= sizeof(none)) {
		[invocation setReturnValue:(void *)none];
	}
}

- (void)endEncoding
{
	if (_ended) {
		[NSException raise:NSInternalInconsistencyException format:@"blit encoder already ended"];
		return;
	}
	_ended = YES;
	[super endEncoding];
	_commandBuffer = nil;
}
@end

static void
rw_record_resolve_blits(AnnibaleMetalCommandBuffer *cb, unsigned colorCount, id color[8],
    id resolveTo[8], const unsigned colorLevel[8], const unsigned colorSlice[8],
    const unsigned resolveLevel[8], const unsigned resolveSlice[8])
{
	for (unsigned i = 0; i < colorCount && i < 8; i++) {
		id from = color[i], to = resolveTo[i];
		if (from == nil || to == nil) continue;
		AnnibaleMetalWork *w = [[AnnibaleMetalWork alloc] init];
		unsigned fw = (unsigned)MAX([(id<MTLTexture>)from width], 1ul);
		unsigned fh = (unsigned)MAX([(id<MTLTexture>)from height], 1ul);
		unsigned tw = (unsigned)MAX([(id<MTLTexture>)to width] >> resolveLevel[i], 1ul);
		unsigned th = (unsigned)MAX([(id<MTLTexture>)to height] >> resolveLevel[i], 1ul);
		BOOL hasParent = [from respondsToSelector:@selector(parentTexture)] && [from parentTexture] != nil;

		w->copyKind = RW_BLIT_TEXTURE;
		w->textureCount = 2;
		w->textures[0] = from;
		w->textures[1] = to;
		w->copyLevels[0] = hasParent ? 0 : colorLevel[i];
		w->copyLevels[1] = resolveLevel[i];
		w->copySlices[0] = hasParent ? 0 : colorSlice[i];
		w->copySlices[1] = resolveSlice[i];
		w->copySize[0] = MIN(fw, tw);
		w->copySize[1] = MIN(fh, th);
		w->copySize[2] = 1;
		[cb recordWork:w];
		[w release];
	}
}
