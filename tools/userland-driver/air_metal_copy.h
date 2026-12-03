#ifndef AIR_METAL_COPY_H
#define AIR_METAL_COPY_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct rwa_device;
struct rwa_buffer;
struct rwa_texture;
struct rwa_texture_shape;

/* Memory a shader can read and write, and the processor can too. The mapping is write
 * combined, as the kernel makes it, so a driver has nothing to flush.
 *
 * It is also what an index buffer is (rwa_draw.index_buffer): Metal has one buffer
 * object and the application decides at the draw what the bytes in it are, so this makes
 * memory that can be any of them rather than asking what it will be used for. */
struct rwa_buffer *rwa_buffer_create(struct rwa_device *device, size_t size,
				     char *why, size_t why_size);
void *rwa_buffer_map(struct rwa_buffer *buffer);
size_t rwa_buffer_size(struct rwa_buffer *buffer);
void rwa_buffer_destroy(struct rwa_buffer *buffer);

/* Copies execute on the resources' context and wait for its fence. Nonzero regions
 * only; resources must belong to one device. Buffer copies reject argument-buffer
 * encodings and overlapping ranges. Texture copies accept matching-format,
 * single-sample 2D or 2D-array color resources, with disjoint regions if aliased.
 * Returns 0 after completion, or -1 with a diagnostic in why. */
int rwa_buffer_copy(struct rwa_buffer *src, size_t src_offset,
                    struct rwa_buffer *dst, size_t dst_offset, size_t size,
                    char *why, size_t why_size);
int rwa_buffer_copy_nowait(struct rwa_buffer *src, size_t src_offset,
                           struct rwa_buffer *dst, size_t dst_offset, size_t size,
                           char *why, size_t why_size);
/* Fill each byte of a bounded buffer range, in context order, and wait for completion.
 * An empty range is a no-op. Argument-buffer encodings are rejected like buffer copies. */
int rwa_buffer_fill(struct rwa_buffer *dst, size_t offset, size_t size, uint8_t value,
                    char *why, size_t why_size);
int rwa_buffer_fill_nowait(struct rwa_buffer *dst, size_t offset, size_t size, uint8_t value,
                           char *why, size_t why_size);
int rwa_texture_copy(struct rwa_texture *src, unsigned src_level, unsigned src_slice,
                     const unsigned src_origin[3], struct rwa_texture *dst,
                     unsigned dst_level, unsigned dst_slice, const unsigned dst_origin[3],
                     const unsigned size[3], char *why, size_t why_size);
int rwa_texture_copy_nowait(struct rwa_texture *src, unsigned src_level, unsigned src_slice,
                            const unsigned src_origin[3], struct rwa_texture *dst,
                            unsigned dst_level, unsigned dst_slice, const unsigned dst_origin[3],
                            const unsigned size[3], char *why, size_t why_size);

/* Rotate single-level BGRA8 attachments between transposed dimensions on one context.
 * Store maps logical (x, y) to storage (y, height - 1 - x). Load is its inverse. */
int rwa_texture_rotate(struct rwa_texture *logical, struct rwa_texture *storage,
                       bool load, char *why, size_t why_size);

/* Downsamples level 0 into each level above it, for every layer. The blits are recorded on
 * the device's context in the order they are asked for, which is what makes the level 0
 * content visible to them; returns 0, or -1 with a diagnostic in why. */
int rwa_texture_generate_mipmaps(struct rwa_texture *texture, char *why, size_t why_size);

/* A texture laid over a buffer the caller holds, as -newTextureWithDescriptor:offset:
 * bytesPerRow: asks for: the bytes are copied out of the buffer at this call and again at
 * every rwa_buffer_textures_refresh; once the texture has been written they are copied back
 * into the buffer, at the next refresh or at rwa_buffer_textures_writeback. */
struct rwa_texture *rwa_texture_from_buffer(struct rwa_device *device,
                                            const struct rwa_texture_shape *shape,
                                            struct rwa_buffer *source, size_t offset,
                                            unsigned row_bytes, char *why, size_t why_size);
void rwa_buffer_textures_refresh(struct rwa_device *device);
void rwa_buffer_textures_writeback(struct rwa_device *device);

/* A w x h nearest-texel sample of the first level as 8-bit RGBA, clamped; -1 for a depth,
 * stencil, multisample or compressed texture. Waits for the work that writes the texture. */
int rwa_texture_thumbnail(struct rwa_texture *texture, unsigned w, unsigned h, uint8_t *rgba);

/* The caller's memory of a no-copy buffer: textures over the buffer read their bytes from it and
 * write their results back into it as well as into the buffer. NULL turns it off. */
void rwa_buffer_set_mirror(struct rwa_buffer *buffer, void *mirror);

/* A buffer that is the caller's memory itself (whole 4 KB pages), wired and entered into the GPU's
 * address space by the kernel; NULL, and why, when the kernel will not, and a copy is made instead. */
struct rwa_buffer *rwa_buffer_from_memory(struct rwa_device *device, void *bytes, size_t size,
					  char *why, size_t why_size);

/* A buffer backed directly by a shareable IOSurface (kAnnibaleSurface / drmPrimeFDToHandle). */
struct rwa_buffer *rwa_buffer_from_surface(struct rwa_device *device, int surface_id, size_t size,
					   char *why, size_t why_size);

/* A second texture over the same resource, read and rendered as mtl_format: Metal's
 * -newTextureViewWithPixelFormat:. Every level and slice; texels of the same size. */
struct rwa_texture *rwa_texture_view(struct rwa_texture *texture, unsigned mtl_format,
                                     unsigned first_level, unsigned num_levels,
                                     char *why, size_t why_size);
void rwa_texture_set_swizzle(struct rwa_texture *texture, uint8_t r, uint8_t g, uint8_t b, uint8_t a);

/*
 * A function linked into a stage at pipeline time (MTLLinkedFunctions): a call of a function
 * the stage's module only declares, under the name its air.visible_function_reference gives,
 * runs `nodes` in dependency order and takes node `output`'s result. Each node is a call of
 * `function` in the module `bitcode`; argument i is the linked call's argument args[i] when
 * args[i] >= 0, and the result of node -1 - args[i] otherwise; with args NULL, argument i is
 * the call's argument i. A stitching graph
 * (MTLFunctionStitchingGraph) maps onto this node for node; a visible function linked as it is,
 * is one node taking the call's own arguments. The modules are read during the call and not
 * kept.
 */
struct rwa_stitch_node {
	const void *bitcode;
	size_t size;
	const char *function;
	unsigned num_args;
	const int *args;
	unsigned num_after;     /* controlDependencies: nodes that run first */
	const unsigned *after;
};
struct rwa_linked_function {
	const char *name;
	unsigned num_nodes;
	const struct rwa_stitch_node *nodes;
	unsigned output;
};

/* GraphSPI inputs refer to Metal binding slots. A buffer address is constant memory;
 * dereference applies the callee's air.stitching_info copy/load helpers. */
enum rwa_stitch_input_kind {
   RWA_STITCH_TEXTURE,
   RWA_STITCH_SAMPLER,
   RWA_STITCH_BUFFER_ADDRESS,
   RWA_STITCH_THREAD_POSITION,
};
struct rwa_stitch_input {
   unsigned kind;
   unsigned binding;
   uint64_t byte_offset;
   unsigned dereference;
};
/* A kernel graph has output UINT_MAX. An EarlyReturnNode has no bitcode/function,
 * one argument naming its boolean condition, and no value for later nodes to read.
 * The existing linked-function layout remains unchanged. Arrays are read only
 * during creation; the returned compute owns all translated state. */
struct rwa_stitched_kernel {
   struct rwa_linked_function graph;
   unsigned num_inputs;
   const struct rwa_stitch_input *inputs;
};
struct rwa_compute;
struct rwa_compute_info;
__attribute__((visibility("default")))
struct rwa_compute *rwa_compute_create_stitched(struct rwa_device *device,
   const struct rwa_stitched_kernel *kernel, struct rwa_compute_info *info,
   char *why, size_t why_size);
__attribute__((visibility("default")))
struct rwa_compute *rwa_compute_create_deferred(struct rwa_device *device, const void *bitcode,
   size_t size, const char *entry, struct rwa_compute_info *info, char *why, size_t why_size);
__attribute__((visibility("default")))
int rwa_compute_materialize(struct rwa_compute *compute, struct rwa_compute_info *info,
   char *why, size_t why_size);

#ifdef __cplusplus
}
#endif
#endif
