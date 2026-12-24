/*
 * The resting Dynamic Island of iPhone18,3, black where frames go to the panel.
 *
 * On an iPhone with the island, iOS draws nothing there at rest. SpringBoard gives the container the
 * rendering style "No Content" while no element shows on the main display of a device that is not
 * virtual (-[SBSARenderingAndCloningPreferencesProvider preferencesFromContext:], 0x2242a9c80 in the
 * 23G90__iPhone18,3 cache); that style sets the CAGainMapLayer's render mode to "none" and hides the
 * black substitute view (-[_SBSystemApertureGainMapView setRenderingConfiguration:], 0x2242b1d44).
 * The black pill on the glass is the sensor cut-outs and the display hardware between them. The K90
 * has one round camera hole, so the kernel blackens the sensor region on the frames it sends to the
 * panel, in the hardware's place: iOS's screenshots, screen recordings and IOSurfaces do not have it,
 * the scanout buffers (and the loader's screenshots of them) do.
 *
 * The region, as SpringBoard lays out the island around it (SpringBoardUIServices,
 * -[SBUISystemApertureLayoutMetrics ...]):
 *   sensorRegionSize, 0x1ab8dc26c: 125.333 x 36.667 points, the native pixel width being even
 *     (_screenPixelWidthIsEven, 0x1ab8dc2a4; 125 points wide when odd); constants at 0x1ab993148 and
 *     0x1ab993150;
 *   _minimumScreenEdgeInset, 0x1ab8dc5e4: 14 points from the top for ArtworkDeviceSubType 2622
 *     (constant at 0x1ab9931a8);
 *   -[SBSystemApertureViewController _frameForSensorRegionInBounds:] (SpringBoard, 0x2242e6590): that
 *     size centred across the screen (UIRectCenteredXInRectScale) at that inset;
 *   the inert container is a capsule, its corner radius half its height.
 * At 3 pixels a point on the 1206 x 2622 display, iOS's sensorRegionSize is 415, 42, 376 x 110.
 * Active compact Dynamic Island pills render at ~108 px height (y=42.7..151.0) with leading and
 * trailing content starting outside the 376 px sensor region. Keeping the standard 376 px width
 * while insetting top by 2 display px (y=44, panel 42.12, so panel row 41 is not darkened twice
 * over the active pill's top antialiased edge) and bottom by 1 display px (y=151, panel 144.55)
 * yields 415, 44, 376 x 107, radius 53.5. Other displays (the 1125 x 2436 default has a notch,
 * not an island) get no mask.
 *
 * Coordinates: a mask is made for a grid of gw x gh pixels laid over the whole display (the panel, or
 * the copy the display controller scales). Each grid pixel is sampled 16 x 16 times about its middle,
 * (2i + 1) * W / (2 gw) of the display, where sample_at() in MiniFramebufferRows.inc puts it. Integer
 * arithmetic only (the kernel has no floating point), in display pixels times 4096.
 *
 * Kept apart from the driver so that the host can build it as it is (tools/tests/test-fb-island.py).
 */
#ifndef _MINI_FRAMEBUFFER_ISLAND_H
#define _MINI_FRAMEBUFFER_ISLAND_H

#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#define FB_ISLAND_DISPLAY_WIDTH         1206u   /* ArtworkDeviceSubType 2622, 3 pixels a point */
#define FB_ISLAND_DISPLAY_HEIGHT        2622u
#define FB_ISLAND_TOP_INSET             2       /* 2 display px below y=42 to clear active top AA row */
#define FB_ISLAND_BOTTOM_INSET          1       /* 1 display px above y=152 to match active bottom */
#define FB_ISLAND_WIDTH                 376     /* 125.333 pt (sensorRegionSize width) */
#define FB_ISLAND_HEIGHT                (110 - FB_ISLAND_TOP_INSET - FB_ISLAND_BOTTOM_INSET) /* 107 px */
#define FB_ISLAND_TOP                   (42 + FB_ISLAND_TOP_INSET)                           /* 44 px */

/*
 * The K90's camera hole: its bounding rectangle in panel pixels (1156 x 2510), as Android's
 * DisplayCutout gives it, joined to the island where it reaches out of it (a circle in that
 * rectangle). 待 Android dumpsys display 实测: until it is measured the rectangle is empty and the mask
 * is the island alone.
 */
#define FB_ISLAND_HOLE_PANEL_WIDTH      1156u
#define FB_ISLAND_HOLE_PANEL_HEIGHT     2510u
#ifndef FB_ISLAND_HOLE_RIGHT
#define FB_ISLAND_HOLE_LEFT             0
#define FB_ISLAND_HOLE_TOP              0
#define FB_ISLAND_HOLE_RIGHT            0
#define FB_ISLAND_HOLE_BOTTOM           0
#endif

#define FB_ISLAND_Q                     4096    /* display pixels to the units below */
#define FB_ISLAND_SUB                   16      /* samples a grid pixel, each way */

/* A capsule (corner radius half the shorter side) in display pixels * FB_ISLAND_Q; r <= l: none. */
struct fb_island_capsule {
	int64_t         l, t, r, b, radius;
};

struct fb_island_shape {
	struct fb_island_capsule island, hole;
};

/* A mask on a grid: the box it covers and, for each pixel of the box, how much of it is black (of 255). */
struct fb_island_mask {
	uint32_t        gw, gh;                 /* the grid it was made for */
	int32_t         x0, y0, w, h;           /* the box within the grid; h = 0: no mask */
	uint8_t *       cover;                  /* w * h */
	uint16_t *      span;                   /* per row of the box: nz0, nz1, f0, f1 (fb_island_build) */
};

static inline struct fb_island_capsule
fb_island_capsule_of(int64_t l, int64_t t, int64_t r, int64_t b)
{
	struct fb_island_capsule c = { l, t, r, b, (r - l < b - t ? r - l : b - t) / 2 };

	return c;
}

/* The shape on a display of W x H pixels; false where iOS has no island there. */
static inline bool
fb_island_shape_for_display(uint32_t W, uint32_t H, struct fb_island_shape * s)
{
	int64_t x = ((int64_t) W - FB_ISLAND_WIDTH) / 2;

	if (W != FB_ISLAND_DISPLAY_WIDTH || H != FB_ISLAND_DISPLAY_HEIGHT) {
		return false;
	}
	s->island = fb_island_capsule_of(x * FB_ISLAND_Q, (int64_t) FB_ISLAND_TOP * FB_ISLAND_Q,
	    (x + FB_ISLAND_WIDTH) * FB_ISLAND_Q, (int64_t) (FB_ISLAND_TOP + FB_ISLAND_HEIGHT) * FB_ISLAND_Q);
	/* the panel shows the whole display: panel pixel edge p is at p * W / panel width of it */
	s->hole = fb_island_capsule_of(
	    (int64_t) FB_ISLAND_HOLE_LEFT * W * FB_ISLAND_Q / FB_ISLAND_HOLE_PANEL_WIDTH,
	    (int64_t) FB_ISLAND_HOLE_TOP * H * FB_ISLAND_Q / FB_ISLAND_HOLE_PANEL_HEIGHT,
	    (int64_t) FB_ISLAND_HOLE_RIGHT * W * FB_ISLAND_Q / FB_ISLAND_HOLE_PANEL_WIDTH,
	    (int64_t) FB_ISLAND_HOLE_BOTTOM * H * FB_ISLAND_Q / FB_ISLAND_HOLE_PANEL_HEIGHT);
	return true;
}

/*
 * Sample u (of FB_ISLAND_SUB) across grid pixel i of n over `in` display pixels, in display pixels *
 * FB_ISLAND_Q. The samples sit evenly about (2i + 1) * in / (2n), the middle sample_at() gives the pixel.
 */
static inline int64_t
fb_island_sample(int64_t i, int64_t u, int64_t in, int64_t n)
{
	return ((i * FB_ISLAND_SUB + u) * 2 + 1) * in * FB_ISLAND_Q / (2 * FB_ISLAND_SUB * n);
}

static inline bool
fb_island_in(const struct fb_island_capsule * c, int64_t x, int64_t y)
{
	int64_t dx, dy;

	if (c->r <= c->l || x < c->l || x > c->r || y < c->t || y > c->b) {
		return false;
	}
	dx = x < c->l + c->radius ? c->l + c->radius - x : (x > c->r - c->radius ? x - (c->r - c->radius) : 0);
	dy = y < c->t + c->radius ? c->t + c->radius - y : (y > c->b - c->radius ? y - (c->b - c->radius) : 0);
	return dx * dx + dy * dy <= c->radius * c->radius;
}

/* The box of grid pixels the shape touches; false if none. */
static inline bool
fb_island_box(const struct fb_island_shape * s, uint32_t W, uint32_t H, uint32_t gw, uint32_t gh,
    int32_t * x0, int32_t * y0, int32_t * w, int32_t * h)
{
	int64_t l = s->island.l, t = s->island.t, r = s->island.r, b = s->island.b;
	int64_t gx0, gy0, gx1, gy1;

	if (s->hole.r > s->hole.l && s->hole.b > s->hole.t) {
		l = s->hole.l < l ? s->hole.l : l;
		t = s->hole.t < t ? s->hole.t : t;
		r = s->hole.r > r ? s->hole.r : r;
		b = s->hole.b > b ? s->hole.b : b;
	}
	gx0 = l * gw / ((int64_t) W * FB_ISLAND_Q);
	gy0 = t * gh / ((int64_t) H * FB_ISLAND_Q);
	gx1 = (r * gw + (int64_t) W * FB_ISLAND_Q - 1) / ((int64_t) W * FB_ISLAND_Q);
	gy1 = (b * gh + (int64_t) H * FB_ISLAND_Q - 1) / ((int64_t) H * FB_ISLAND_Q);
	gx0 = gx0 < 0 ? 0 : gx0;
	gy0 = gy0 < 0 ? 0 : gy0;
	gx1 = gx1 > (int64_t) gw ? (int64_t) gw : gx1;
	gy1 = gy1 > (int64_t) gh ? (int64_t) gh : gy1;
	if (gx1 <= gx0 || gy1 <= gy0) {
		return false;
	}
	*x0 = (int32_t) gx0;
	*y0 = (int32_t) gy0;
	*w = (int32_t) (gx1 - gx0);
	*h = (int32_t) (gy1 - gy0);
	return true;
}

/* How much of grid pixel (gx, gy) is in the shape, of 255. */
static inline uint8_t
fb_island_cover(const struct fb_island_shape * s, uint32_t W, uint32_t H, uint32_t gw, uint32_t gh, int64_t gx, int64_t gy)
{
	int64_t xl = gx * W * FB_ISLAND_Q / gw, xr = (gx + 1) * W * FB_ISLAND_Q / gw;
	int64_t yt = gy * H * FB_ISLAND_Q / gh, yb = (gy + 1) * H * FB_ISLAND_Q / gh;
	const struct fb_island_capsule * c[2] = { &s->island, &s->hole };
	unsigned inside = 0;

	/* a capsule is convex: with the four corners in it, so is the pixel */
	for (unsigned k = 0; k < 2; k++) {
		if (fb_island_in(c[k], xl, yt) && fb_island_in(c[k], xr, yt) && fb_island_in(c[k], xl, yb) &&
		    fb_island_in(c[k], xr, yb)) {
			return 255;
		}
	}
	for (int64_t v = 0; v < FB_ISLAND_SUB; v++) {
		int64_t y = fb_island_sample(gy, v, H, gh);

		for (int64_t u = 0; u < FB_ISLAND_SUB; u++) {
			int64_t x = fb_island_sample(gx, u, W, gw);

			inside += fb_island_in(&s->island, x, y) || fb_island_in(&s->hole, x, y);
		}
	}
	return (uint8_t) ((inside * 255 + FB_ISLAND_SUB * FB_ISLAND_SUB / 2) / (FB_ISLAND_SUB * FB_ISLAND_SUB));
}

/* Where a mask of a w x h box keeps its rows' spans, after its cover; and the bytes it keeps in all. */
static inline uint64_t
fb_island_span_at(int32_t w, int32_t h)
{
	return ((uint64_t) w * (uint64_t) h + 7u) & ~(uint64_t) 7u;
}

static inline uint64_t
fb_island_bytes(int32_t w, int32_t h)
{
	return fb_island_span_at(w, h) + (uint64_t) h * 4u * sizeof(uint16_t);
}

/*
 * The mask of `s` on a gw x gh grid over a W x H display, box from fb_island_box(), into `store`
 * (fb_island_bytes of the box, 8-byte aligned). Each row keeps where cover is above 0 (nz0..nz1) and
 * its first run of 255 (f0..f1; f0 = f1 = nz1 without one).
 */
static inline void
fb_island_build(struct fb_island_mask * m, const struct fb_island_shape * s, uint32_t W, uint32_t H, uint32_t gw,
    uint32_t gh, int32_t x0, int32_t y0, int32_t w, int32_t h, uint8_t * store)
{
	m->gw = gw;
	m->gh = gh;
	m->x0 = x0;
	m->y0 = y0;
	m->w = w;
	m->h = h;
	m->cover = store;
	m->span = (uint16_t *) (void *) (store + fb_island_span_at(w, h));
	for (int32_t y = 0; y < h; y++) {
		uint8_t * row = m->cover + (uint64_t) y * (uint64_t) w;
		uint16_t * span = m->span + 4 * y;
		int32_t nz0 = w, nz1 = 0, f0, f1;

		for (int32_t x = 0; x < w; x++) {
			row[x] = fb_island_cover(s, W, H, gw, gh, x0 + x, y0 + y);
			if (row[x] != 0) {
				nz0 = x < nz0 ? x : nz0;
				nz1 = x + 1;
			}
		}
		nz0 = nz0 > nz1 ? nz1 : nz0;
		for (f0 = nz0; f0 < nz1 && row[f0] != 255; f0++) {
		}
		for (f1 = f0; f1 < nz1 && row[f1] == 255; f1++) {
		}
		span[0] = (uint16_t) nz0;
		span[1] = (uint16_t) nz1;
		span[2] = (uint16_t) f0;
		span[3] = (uint16_t) f1;
	}
}

/* A pixel `keep` of 255 as bright: BGRA8888 or l10r (BGR10A2), alpha kept. */
static inline uint32_t
fb_island_dim(uint32_t p, uint32_t keep, bool l10r)
{
	if (l10r) {
		uint32_t b = ((p & 0x3ffu) * keep + 127u) / 255u;
		uint32_t g = ((p >> 10 & 0x3ffu) * keep + 127u) / 255u;
		uint32_t r = ((p >> 20 & 0x3ffu) * keep + 127u) / 255u;

		return (p & 0xc0000000u) | r << 20 | g << 10 | b;
	}
	uint32_t b = ((p & 0xffu) * keep + 127u) / 255u;
	uint32_t g = ((p >> 8 & 0xffu) * keep + 127u) / 255u;
	uint32_t r = ((p >> 16 & 0xffu) * keep + 127u) / 255u;

	return (p & 0xff000000u) | r << 16 | g << 8 | b;
}

/*
 * Grid row `y` of the mask onto `row`, the grid's row y (pixel 0 at row[0]). Only for a row just
 * written from the frame: a pixel of the edge darkened twice would be darker than the edge.
 */
static inline void
fb_island_row(const struct fb_island_mask * m, int32_t y, uint32_t * row, bool l10r)
{
	int32_t r = y - m->y0;

	if ((uint32_t) r >= (uint32_t) m->h) {
		return;
	}
	const uint8_t * cover = m->cover + (uint64_t) r * (uint64_t) m->w;
	const uint16_t * span = m->span + 4 * r;
	uint32_t * to = row + m->x0;
	uint32_t alpha = l10r ? 0xc0000000u : 0xff000000u;
	int32_t x;

	for (x = span[0]; x < span[2]; x++) {
		to[x] = fb_island_dim(to[x], 255u - cover[x], l10r);
	}
	for (; x < span[3]; x++) {
		to[x] &= alpha;
	}
	for (; x < span[1]; x++) {
		to[x] = cover[x] == 255 ? to[x] & alpha : fb_island_dim(to[x], 255u - cover[x], l10r);
	}
}

#endif /* _MINI_FRAMEBUFFER_ISLAND_H */
