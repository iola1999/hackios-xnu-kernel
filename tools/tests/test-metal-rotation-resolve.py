#!/usr/bin/env python3
"""Check production Metal recording and AIR resolve/rotation calls with host fixtures."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source-root', type=Path, default=Path(__file__).resolve().parents[2])
parser.add_argument('--air-source', type=Path, default=Path(__file__).resolve().parents[3] /
                    'hackios-xnu-userland/tools/mesa/air')
args = parser.parse_args()
k = args.source_root / 'tools/userland-driver'
b = (k / 'annibalemetal_blit.inc').read_text()
s = (k / 'annibalemetal_renderencoder_spi.inc').read_text()
r = (k / 'annibalemetal_renderencoder.inc').read_text()
blit = b[b.index('static void\nrw_record_resolve_blits('):].split('\n}', 1)[0] + '\n}\n'
end = s[s.index('- (void)endEncoding\n'):].split('\n}', 1)[0] + '\n}\n'
rot = r[r.index('- (void)recordRotatedColor:(id)texture load:(BOOL)load\n'):].split('\n}', 1)[0] + '\n}\n'
imported = r[r.index('- (void)recordImportedColorPass:'):].split('\n}', 1)[0] + '\n}\n'
clear = r[r.index('- (void)recordPassClear'):].split('\n}', 1)[0] + '\n}\n'
main = r'''
static void run(bool msaa, bool rotates, bool accept, bool alias, bool absent, bool clearOnly) {
  unsigned n0 = destroyed;
  AnnibaleMetalCommandBuffer *cb = [AnnibaleMetalCommandBuffer new];
  cb->accept = accept; cb->jobs = [NSMutableArray new];
  Enc *e = [Enc new]; e->_commandBuffer = cb;
  AnnibaleMetalTexture *from = [AnnibaleMetalTexture new];
  AnnibaleMetalTexture *to = alias ? [from retain] : [AnnibaleMetalTexture new];
  if (!alias) to->rotates = rotates;
  e->_colorCount = 1;
  e->_clears = clearOnly;
  e->_color[0] = absent ? nil : from;
  if (msaa) e->_resolve[0] = [to retain]; else e->_resolveTo[0] = [to retain];
  [to release];
  rotates = rotates && !alias;
  [e endEncoding]; [e endEncoding];
  assert(e->_resolveTo[0] == nil);
  bool resolveOnly = msaa && rotates && !absent;
  NSUInteger want = !accept ? 0 : (clearOnly || resolveOnly) + (absent ? 0 : (!msaa + rotates));
  assert([cb->jobs count] == want);
  if (want && (clearOnly || resolveOnly)) {
    AnnibaleMetalWork *first = cb->jobs[0];
    assert(first->copyKind == RW_COPY_CLEAR);
    if (msaa && rotates) assert(first->resolve[0] == e->_resolve[0]);
  }
  if (want && !absent && !msaa) assert(((AnnibaleMetalWork *)cb->jobs[clearOnly])->copyKind == RW_BLIT_TEXTURE);
  if (want && !absent && rotates) assert(((AnnibaleMetalWork *)[cb->jobs lastObject])->copyKind == RW_COPY_ROTATION_STORE);
  [e->_resolve[0] release]; [e release]; [from release]; [cb release];
  assert(destroyed - n0 == (alias ? 1 : 2));
}
static void imported_order(unsigned action, bool rotates, bool draws) {
  AnnibaleMetalCommandBuffer *cb = [AnnibaleMetalCommandBuffer new];
  cb->accept = true; cb->jobs = [NSMutableArray new];
  Enc *e = [Enc new]; e->_commandBuffer = cb;
  AnnibaleMetalTexture *color = [AnnibaleMetalTexture new]; color->rotates = rotates;
  e->_color[0] = color; e->_colorCount = 1; e->_loadAction[0] = action;
  e->_clears = (action == MTLLoadActionClear);
  assert([cb->jobs count] == 0);
  if (draws) {
    [e recordPassClearBeforeEnding:NO]; [e recordImportedColorPass:YES];
    AnnibaleMetalWork *draw = [AnnibaleMetalWork new]; draw->copyKind = FIXTURE_DRAW;
    [cb recordWork:draw]; [draw release];
  }
  [e endEncoding]; [e endEncoding];
  bool clear = action == MTLLoadActionClear;
  bool load = rotates && draws && action == MTLLoadActionLoad;
  bool store = rotates && (draws || clear);
  assert([cb->jobs count] == clear + load + draws + store);
  unsigned i = 0;
  if (clear || load) assert(((AnnibaleMetalWork *)cb->jobs[i++])->copyKind ==
                            (clear ? RW_COPY_CLEAR : RW_COPY_ROTATION_LOAD));
  if (draws) assert(((AnnibaleMetalWork *)cb->jobs[i++])->copyKind == FIXTURE_DRAW);
  if (store) assert(((AnnibaleMetalWork *)cb->jobs[i])->copyKind == RW_COPY_ROTATION_STORE);
  [e release]; [color release]; [cb release];
}
int main(void) { @autoreleasepool {
  for (int msaa=0; msaa<2; msaa++) for (int rotate=0; rotate<2; rotate++)
    for (int accept=0; accept<2; accept++) for (int alias=0; alias<2; alias++)
      for (int absent=0; absent<2; absent++) run(msaa, rotate, accept, alias, absent, false);
  run(true, true, true, false, false, true);
  run(false, true, true, false, false, true);
  for (unsigned action = MTLLoadActionDontCare; action <= MTLLoadActionClear; action++)
    for (int rotates = 0; rotates < 2; rotates++)
      for (int draws = 0; draws < 2; draws++) imported_order(action, rotates, draws);
} }
'''
pre = r'''
#import <Foundation/Foundation.h>
#include <assert.h>
#include <stdbool.h>
enum { RW_BLIT_TEXTURE, RW_COPY_ROTATION_LOAD, RW_COPY_ROTATION_STORE, RW_COPY_CLEAR, RW_COPY_RGB2P_BEGIN, RW_COPY_RGB2P_END, FIXTURE_DRAW };
enum { MTLLoadActionDontCare, MTLLoadActionLoad, MTLLoadActionClear };
@protocol MTLTexture
- (NSUInteger)width;
- (NSUInteger)height;
- (id)parentTexture;
@end
static unsigned destroyed;
@interface AnnibaleMetalTexture : NSObject<MTLTexture> { @public bool rotates; } @end
@implementation AnnibaleMetalTexture
- (NSUInteger)width { return 80; }
- (NSUInteger)pixelFormat { return 80; }
- (NSUInteger)height { return 48; }
- (id)parentTexture { return nil; }
- (void *)annibaleRotationStorage { return rotates ? self : NULL; }
- (void)dealloc { destroyed++; [super dealloc]; }
@end
@interface AnnibaleMetalWork : NSObject { @public
  unsigned copyKind, textureCount, copyLevels[2], copySlices[2], copySize[3];
  id textures[2], color[8], resolve[8], depth, depthStencilState;
  unsigned colorCount, discards; float clearColor[8][4], clearDepth;
  unsigned clearStencil; BOOL clears, clearsDepth, clearsStencil;
  bool retained;
}
@end
@implementation AnnibaleMetalWork
- (void)retainResources { retained = true; for (unsigned i=0;i<textureCount;i++) [textures[i] retain]; }
- (void)dealloc { if (retained) for (unsigned i=0;i<textureCount;i++) [textures[i] release]; [super dealloc]; }
@end
@interface AnnibaleMetalCommandBuffer : NSObject { @public NSMutableArray *jobs; bool accept; }
- (void)recordWork:(AnnibaleMetalWork *)w;
@end
@implementation AnnibaleMetalCommandBuffer
- (void)recordWork:(AnnibaleMetalWork *)w { if (accept) { [w retainResources]; [jobs addObject:w]; } }
- (void)dealloc { [jobs release]; [super dealloc]; }
@end
@interface Base : NSObject
- (void)endEncoding;
@end
@implementation Base
- (void)endEncoding {}
@end
@interface Enc : Base { @public
  AnnibaleMetalCommandBuffer *_commandBuffer;
  unsigned _colorCount, _colorLevel[8], _colorSlice[8], _resolveLevel[8], _resolveSlice[8];
  id _color[8], _resolve[8], _resolveTo[8], _depth, _depthStencilState;
  unsigned _discards, _clearStencil; float _clearColor[8][4], _clearDepth;
  unsigned _loadAction[8];
  BOOL _ended, _clears, _clearsDepth, _clearsStencil, _importedColorPassBegun;
}
@end
'''
backend = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#define RWA_LOCKED
#define DIV_ROUND_UP(n,d) (((n)+(d)-1)/(d))
#define say snprintf
enum { PIPE_BIND_SHADER_IMAGE=1, PIPE_IMAGE_ACCESS_READ=1, PIPE_IMAGE_ACCESS_WRITE=2,
       PIPE_BARRIER_FRAMEBUFFER=1, PIPE_BARRIER_IMAGE=2, PIPE_BARRIER_TEXTURE=4,
       MESA_SHADER_COMPUTE=1, PIPE_SHADER_IR_NIR=1, PIPE_MASK_RGBA=15, PIPE_TEX_FILTER_NEAREST=0,
       PIPE_FORMAT_B8G8R8A8_UNORM=1, PIPE_TEXTURE_2D=0 };
struct pipe_resource { unsigned nr_samples, width0, height0, format, bind, target, last_level; };
struct box { int x,y,z,width,height,depth; };
struct end { struct pipe_resource *resource; unsigned level, format; struct box box; };
struct pipe_blit_info { struct end src,dst; unsigned mask, filter; };
struct pipe_image_view { struct pipe_resource *resource; unsigned format, access, shader_access; };
struct pipe_grid_info { unsigned work_dim, block[3], grid[3]; };
struct pipe_compute_state { unsigned ir_type; void *prog; };
struct pipe_context {
    void (*blit)(struct pipe_context *, const struct pipe_blit_info *);
    void (*memory_barrier)(struct pipe_context *, unsigned);
    void (*bind_compute_state)(struct pipe_context *, void *);
    void *(*create_compute_state)(struct pipe_context *, const struct pipe_compute_state *);
    void (*set_shader_images)(struct pipe_context *, unsigned, unsigned, unsigned, unsigned, const struct pipe_image_view *);
    void (*launch_grid)(struct pipe_context *, const struct pipe_grid_info *);
};
struct rwa_device { struct pipe_context *pipe; void *rotation_csos[2], *nir_options, *screen; };
struct rwa_texture { struct rwa_device *device; struct pipe_resource *res; unsigned first_level; };
struct rwa_draw { struct rwa_texture **color, **resolve; unsigned color_count; };
typedef int nir_shader;
static int shaders[2];
static bool reject_compile, reading;
static char seq[64]; static unsigned used;
static void step(char c) { seq[used++] = c; seq[used] = 0; }
static void reset(void) { used=0; seq[0]=0; }
static nir_shader *rotation_shader(void *options, bool load) { (void)options; return &shaders[load]; }
static void finalize_for_gallium(nir_shader *s, void *screen) { (void)s; (void)screen; }
static bool texture_require_backing(struct rwa_texture *t, const char *kind, char *why, size_t n) {
    (void)kind; (void)why; (void)n; return t->res != NULL;
}
static void texture_written(struct rwa_texture *t) { assert(t->res); step('W'); }
static void blit(struct pipe_context *p, const struct pipe_blit_info *b) {
    (void)p; assert(b->src.resource->nr_samples == 4 && b->dst.resource->nr_samples == 1);
    assert(b->src.box.width == 19 && b->dst.box.height == 13 && b->mask == PIPE_MASK_RGBA);
    step('R');
}
static void barrier(struct pipe_context *p, unsigned mask) { (void)p; assert(mask==7); step('B'); }
static void bind(struct pipe_context *p, void *cso) {
    (void)p; if (cso) assert(cso == &shaders[reading]); step(cso ? 'S' : 's');
}
static void *create(struct pipe_context *p, const struct pipe_compute_state *s) {
    (void)p; assert(s->prog == &shaders[reading]); return reject_compile ? NULL : s->prog;
}
static void images(struct pipe_context *p, unsigned shader, unsigned start, unsigned n, unsigned unbind,
                   const struct pipe_image_view *v) {
    (void)p; assert(shader == MESA_SHADER_COMPUTE && start == 0);
    if (!v) { assert(!n && unbind == 2); step('i'); return; }
    assert(n == 2 && !unbind && v[0].resource->width0 == 19 && v[1].resource->width0 == 13);
    assert(v[0].access == (reading ? PIPE_IMAGE_ACCESS_WRITE : PIPE_IMAGE_ACCESS_READ));
    assert(v[1].access == (reading ? PIPE_IMAGE_ACCESS_READ : PIPE_IMAGE_ACCESS_WRITE));
    assert(v[0].access == v[0].shader_access && v[1].access == v[1].shader_access);
    step('I');
}
static void launch(struct pipe_context *p, const struct pipe_grid_info *g) {
    (void)p; assert(g->work_dim == 2 && g->block[0] == 8 && g->block[1] == 8 && g->block[2] == 1);
    assert(g->grid[0] == 2 && g->grid[1] == 3 && g->grid[2] == 1); step('D');
}
"""
backend_main = r"""
int main(void) {
    struct pipe_context p={blit,barrier,bind,create,images,launch}; struct rwa_device d={.pipe=&p};
    struct pipe_resource ms={4,19,13,1,0}, ls={1,19,13,1,1}, ps={1,13,19,1,1};
    struct rwa_texture multi={&d,&ms,0}, logical={&d,&ls,0}, physical={&d,&ps,0};
    struct rwa_texture *src[]={&multi}, *dst[]={&logical};
    struct rwa_draw draw={src,dst,1}; char why[128];
    assert(!resolve_color_attachments(&p,&draw,why,sizeof(why)) && !strcmp(seq,"WR"));
    assert(!rwa_texture_rotate(&logical,&physical,false,why,sizeof(why)) && !strcmp(seq,"WRBSIDBisW"));
    reset(); reading=true;
    assert(!rwa_texture_rotate(&logical,&physical,true,why,sizeof(why)) && !strcmp(seq,"BSIDBisW"));
    reset(); draw.resolve=NULL;
    assert(!resolve_color_attachments(&p,&draw,why,sizeof(why)) && !used);
    draw.resolve=dst; ms.nr_samples=1;
    assert(!resolve_color_attachments(&p,&draw,why,sizeof(why)) && !used);
    ms.nr_samples=4; ls.width0=20;
    assert(resolve_color_attachments(&p,&draw,why,sizeof(why)) == -1 && !used);
    assert(rwa_texture_rotate(&logical,&physical,true,why,sizeof(why)) == -1 && !used);
    ls.width0=19; d.rotation_csos[1]=NULL; reject_compile=true;
    assert(rwa_texture_rotate(&logical,&physical,true,why,sizeof(why)) == -1 && !used);
}
"""

def extract(path, marker):
    source = path.read_text()
    return source[source.index(marker):].split('\n}', 1)[0] + '\n}\n'


with tempfile.TemporaryDirectory() as d:
    c = Path(d) / 'test.m'
    c.write_text(pre + blit + '\n@implementation Enc\n' + rot + imported + clear + end + '\n@end\n' + main)
    exe = c.with_suffix('')
    subprocess.run(['clang', '-fno-objc-arc', '-fsanitize=address,undefined', '-framework', 'Foundation', str(c), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    c = Path(d) / 'backend.c'
    c.write_text(backend + extract(args.air_source / 'air_metal_clear.inc',
                                   'static int\nresolve_color_attachments(') +
                 extract(args.air_source / 'air_metal_copy.inc', 'int\nrwa_texture_rotate(') + backend_main)
    exe = c.with_suffix('')
    subprocess.run(['clang', '-fsanitize=address,undefined', str(c), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print('PASS: 32 production resolve recording/lifetime combinations and clear-only MSAA; load/clear/dont-care ordering')
print('PASS: AIR resolve/rotation call order, image bindings, dispatch geometry and refusal controls')
