#ifndef EWUI_FONT_DRAW_HH
#define EWUI_FONT_DRAW_HH

/* EWUI extended text drawing: bold (1px double draw) and italic (row-sheared
 * glyph bitmap top-left at x+left, baseline y) built on the public font API
 * (font_get_glyph_info), so the system font library remains unmodified. */

#include <font/font.h>
#include <graph/graph.h>

namespace Ewok {

void graph_draw_unicode_font_ex(graph_t* g, int32_t x, int32_t y, uint32_t c,
		font_t* font, uint32_t size, uint32_t color, int bold, int italic,
		uint32_t* w, uint32_t* h);

}

#endif
