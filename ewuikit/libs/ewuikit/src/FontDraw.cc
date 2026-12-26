/* EWUI extended text drawing (bold / italic) on top of the public libfont API. */
#include <ewui/FontDraw.h>
#include <stdlib.h>
#include <string.h>
#include <map>

using namespace std;

namespace Ewok {

namespace {

struct GlyphKey {
	font_t* font;
	uint32_t size;
	uint32_t c;
	bool operator<(const GlyphKey& o) const {
		if(font != o.font)
			return font < o.font;
		if(size != o.size)
			return size < o.size;
		return c < o.c;
	}
};

struct CachedGlyph {
	bool valid;
	int width;
	int rows;
	int rowBytes;
	int left;
	int top;
	int advance;
	int asc;
	int height;
	uint8_t* buffer;
	CachedGlyph(): valid(false), width(0), rows(0), rowBytes(0), left(0),
		top(0), advance(0), asc(0), height(0), buffer(NULL) {}
	~CachedGlyph() { if(buffer != NULL) free(buffer); }
};

static map<GlyphKey, CachedGlyph*>& glyphCache() {
	static map<GlyphKey, CachedGlyph*> cache;
	return cache;
}

static void clearGlyphCache() {
	map<GlyphKey, CachedGlyph*>& cache = glyphCache();
	for(map<GlyphKey, CachedGlyph*>::iterator it = cache.begin(); it != cache.end(); ++it)
		delete it->second;
	cache.clear();
}

static const CachedGlyph* glyphFor(font_t* font, uint32_t size, uint32_t c) {
	if(font == NULL || size == 0)
		return NULL;
	GlyphKey key = { font, size, c };
	map<GlyphKey, CachedGlyph*>& cache = glyphCache();
	map<GlyphKey, CachedGlyph*>::iterator it = cache.find(key);
	if(it != cache.end())
		return it->second;
	if(cache.size() > 8192)
		clearGlyphCache();

	CachedGlyph* cg = new CachedGlyph();
	FT_GlyphSlotRec slot;
	memset(&slot, 0, sizeof(slot));
	if(font_get_glyph_info(font, size, c, &slot) == 0) {
		cg->valid = true;
		face_info_t* fi = (face_info_t*)slot.other;
		if(fi != NULL) {
			cg->asc = fi->ascender / 64;
			cg->height = (int)(fi->height / 64);
		}
		if(cg->height == 0)
			cg->height = (int)size;
		if(cg->asc == 0)
			cg->asc = (int)(size * 4 / 5);
		if(c == '\t') {
			uint32_t w = slot.bitmap.width * 2;
			cg->advance = (int)(w == 0 ? size : w);
		}
		else {
			uint32_t w = slot.metrics.horiAdvance / 64;
			cg->advance = (int)(w == 0 ? size / 2 : w);
		}
		cg->width = (int)slot.bitmap.width;
		cg->rows = (int)slot.bitmap.rows;
		cg->left = slot.bitmap_left;
		cg->top = slot.bitmap_top;
		int pitch = slot.bitmap.pitch;
		cg->rowBytes = pitch < 0 ? -pitch : pitch;
		if(cg->width > 0 && cg->rows > 0 && cg->rowBytes > 0 && slot.bitmap.buffer != NULL) {
			size_t n = (size_t)cg->rowBytes * (size_t)cg->rows;
			cg->buffer = (uint8_t*)malloc(n);
			if(cg->buffer != NULL)
				memcpy(cg->buffer, slot.bitmap.buffer, n);
			else
				cg->width = cg->rows = 0;
		}
		if(slot.bitmap.buffer != NULL)
			free(slot.bitmap.buffer);
		if(slot.other != NULL)
			free(slot.other);
	}
	cache[key] = cg;
	return cg;
}

static void glyphBlit(graph_t* g, int32_t x, int32_t y, const CachedGlyph* cg, uint32_t color) {
	if(g == NULL || cg == NULL || cg->buffer == NULL || cg->width <= 0 || cg->rows <= 0)
		return;
	int32_t cx0 = 0, cy0 = 0, cx1 = g->w, cy1 = g->h;
	if(g->clip.w != 0 && g->clip.h != 0) {
		cx0 = g->clip.x;
		cy0 = g->clip.y;
		cx1 = cx0 + g->clip.w;
		cy1 = cy0 + g->clip.h;
		if(cx0 < 0) cx0 = 0;
		if(cy0 < 0) cy0 = 0;
		if(cx1 > g->w) cx1 = g->w;
		if(cy1 > g->h) cy1 = g->h;
	}
	int32_t bw = cg->width;
	int32_t bh = cg->rows;
	int32_t sx0 = (x < cx0) ? cx0 - x : 0;
	int32_t sy0 = (y < cy0) ? cy0 - y : 0;
	int32_t sx1 = (x + bw > cx1) ? cx1 - x : bw;
	int32_t sy1 = (y + bh > cy1) ? cy1 - y : bh;
	if(sx0 >= sx1 || sy0 >= sy1)
		return;

	uint32_t ca = (color >> 24) & 0xff;
	uint32_t cr = (color >> 16) & 0xff;
	uint32_t cg2 = (color >> 8) & 0xff;
	uint32_t cb = color & 0xff;
	uint32_t solid = 0xff000000 | (cr << 16) | (cg2 << 8) | cb;
	uint32_t rgb = (cr << 16) | (cg2 << 8) | cb;
	int32_t n = sx1 - sx0;

	for(int32_t j = sy0; j < sy1; j++) {
		const uint8_t* src = cg->buffer + (uint32_t)j * cg->rowBytes + sx0;
		uint32_t* dst = g->buffer + (y + j) * g->w + (x + sx0);
		for(int32_t i = 0; i < n; i++) {
			uint32_t a = ca & src[i];
			if(a == 0)
				continue;
			if(a == 0xff) {
				dst[i] = solid;
				continue;
			}
			uint32_t oc = dst[i];
			uint32_t oa = oc >> 24;
			if(oa == 0) {
				dst[i] = (a << 24) | rgb;
				continue;
			}
			uint32_t inv_a = 255 - a;
			uint32_t na = oa + (255 - oa) * a / 255;
			uint32_t nr = (cr * a + ((oc >> 16) & 0xff) * inv_a) / 255;
			uint32_t ng = (cg2 * a + ((oc >> 8) & 0xff) * inv_a) / 255;
			uint32_t nb = (cb * a + (oc & 0xff) * inv_a) / 255;
			dst[i] = (na << 24) | (nr << 16) | (ng << 8) | nb;
		}
	}
}

static void glyphBlitSlanted(graph_t* g, int32_t x, int32_t y,
		const CachedGlyph* cg, uint32_t color, int32_t slant) {
	if(g == NULL || cg == NULL || cg->buffer == NULL || cg->width <= 0 ||
			cg->rows <= 0 || slant <= 0)
		return;
	int32_t cx0 = 0, cy0 = 0, cx1 = g->w, cy1 = g->h;
	if(g->clip.w != 0 && g->clip.h != 0) {
		cx0 = g->clip.x;
		cy0 = g->clip.y;
		cx1 = cx0 + g->clip.w;
		cy1 = cy0 + g->clip.h;
		if(cx0 < 0) cx0 = 0;
		if(cy0 < 0) cy0 = 0;
		if(cx1 > g->w) cx1 = g->w;
		if(cy1 > g->h) cy1 = g->h;
	}
	int32_t bw = cg->width;
	int32_t bh = cg->rows;
	int32_t sy0 = (y < cy0) ? cy0 - y : 0;
	int32_t sy1 = (y + bh > cy1) ? cy1 - y : bh;
	if(sy0 >= sy1)
		return;

	uint32_t ca = (color >> 24) & 0xff;
	uint32_t cr = (color >> 16) & 0xff;
	uint32_t cg2 = (color >> 8) & 0xff;
	uint32_t cb = color & 0xff;
	uint32_t solid = 0xff000000 | (cr << 16) | (cg2 << 8) | cb;
	uint32_t rgb = (cr << 16) | (cg2 << 8) | cb;

	for(int32_t j = sy0; j < sy1; j++) {
		int32_t shift = ((bh - 1 - j) * slant) / bh;
		int32_t rowx = x + shift;
		int32_t sx0 = (rowx < cx0) ? cx0 - rowx : 0;
		int32_t sx1 = (rowx + bw > cx1) ? cx1 - rowx : bw;
		if(sx0 >= sx1)
			continue;
		const uint8_t* src = cg->buffer + (uint32_t)j * cg->rowBytes + sx0;
		uint32_t* dst = g->buffer + (y + j) * g->w + (rowx + sx0);
		int32_t n = sx1 - sx0;
		for(int32_t i = 0; i < n; i++) {
			uint32_t a = ca & src[i];
			if(a == 0)
				continue;
			if(a == 0xff) {
				dst[i] = solid;
				continue;
			}
			uint32_t oc = dst[i];
			uint32_t oa = oc >> 24;
			if(oa == 0) {
				dst[i] = (a << 24) | rgb;
				continue;
			}
			uint32_t inv_a = 255 - a;
			uint32_t na = oa + (255 - oa) * a / 255;
			uint32_t nr = (cr * a + ((oc >> 16) & 0xff) * inv_a) / 255;
			uint32_t ng = (cg2 * a + ((oc >> 8) & 0xff) * inv_a) / 255;
			uint32_t nb = (cb * a + (oc & 0xff) * inv_a) / 255;
			dst[i] = (na << 24) | (nr << 16) | (ng << 8) | nb;
		}
	}
}

} /* anonymous namespace */

void graph_draw_unicode_font_ex(graph_t* g, int32_t x, int32_t y, uint32_t c,
		font_t* font, uint32_t size, uint32_t color, int bold, int italic,
		uint32_t* w, uint32_t* h) {
	const CachedGlyph* cg = glyphFor(font, size, c);
	if(cg == NULL || !cg->valid) {
		if(w != NULL) *w = size / 2;
		if(h != NULL) *h = size;
		return;
	}
	int32_t slant = italic ? (int32_t)(size / 4) : 0;
	if(slant < 1)
		slant = 0;
	int dx_max = bold ? 1 : 0;
	if(c != '\t' && cg->buffer != NULL) {
		for(int dx = 0; dx <= dx_max; dx++) {
			int32_t gx = x + cg->left + dx;
			int32_t gy = y - cg->top + cg->asc;
			if(slant > 0)
				glyphBlitSlanted(g, gx, gy, cg, color, slant);
			else
				glyphBlit(g, gx, gy, cg, color);
		}
	}
	if(w != NULL) *w = (uint32_t)cg->advance;
	if(h != NULL) *h = (uint32_t)cg->height;
}

} /* namespace Ewok */
