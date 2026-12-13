/*
 * ouil_render.c -- layout and software-framebuffer painting.
 *
 * Paints palette indices (ouil.h) into a caller-owned framebuffer.
 * Original terminal visuals: thin borders, chunky 8x8 bitmap text
 * (public-domain font8x8_basic, see font8x8_basic.h) in modal mode
 * and the compact 5x7 mini-HUD font (font5x7_basic.h) with
 * translucent OUIL_P_GLASS backs in HUD mode, industrial
 * tactical theme (gunmetal/slate, warm amber, crimson, phosphor
 * green, bone text) chosen to quantize cleanly onto the DOOM
 * PLAYPAL. The DOOM host maps indices to the nearest
 * PLAYPAL colour before presentation; nothing here knows about SDL
 * or the engine.
 */
#include "ouil.h"
#include "ouil_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "font8x8_basic.h"
#include "font5x7_basic.h"

/* ------------------------------------------------------------------ */
/* palette                                                             */

static const unsigned char theme_rgb[OUIL_P_COUNT][3] = {
    { 18,  21,  23},  /* BG: gunmetal ink */
    { 29,  34,  38},  /* PANEL: slate */
    { 40,  47,  53},  /* PANEL2: raised steel */
    { 98, 108, 116},  /* BORDER: steel hairline */
    { 232, 224, 203}, /* TEXT: bone */
    { 168, 164, 146}, /* DIM: worn bone */
    { 110, 117, 124}, /* FAINT: cold grey */
    { 255, 170,  60}, /* PINK slot: warm amber accent */
    { 92, 214, 124},  /* CYAN slot: phosphor green readout */
    { 255, 198,  84}, /* GOLD: bright amber */
    { 84, 196, 108},  /* GREEN: phosphor */
    { 216,  44,  44}, /* RED: crimson alert */
    { 96, 128, 172},  /* BLUE: steel blue */
    {255, 250, 238},  /* WHITE: bone white */
    {  6,   6,   7},  /* BLACK: near-black bevel */
    { 46,  54,  60},  /* BUTTON: slate face */
    { 96,  60,  20},  /* BUTTON_HOT: amber-lit face */
    {255, 170,  60},  /* BAR1: amber */
    { 92, 214, 124},  /* BAR2: phosphor */
    { 96, 128, 172},  /* BAR3: steel blue */
    {216,  64,  52},  /* BAR4: crimson */
    { 34,  39,  43},  /* TRACK: dark trough */
    { 44,  36,  22}   /* BADGE: tarnished brass */
};

void ouil_palette_rgb(int index, unsigned char *r, unsigned char *g,
                      unsigned char *b) {
    unsigned char rr, gg, bb;
    if (index < 0) index = 0;
    if (index > 255) index = 255;
    if (index == OUIL_P_GLASS) {
        /* sentinel: representative slate for RGB test harnesses; the
         * DOOM host never maps this through the palette LUT */
        rr = theme_rgb[OUIL_P_PANEL][0];
        gg = theme_rgb[OUIL_P_PANEL][1];
        bb = theme_rgb[OUIL_P_PANEL][2];
    } else if (index == OUIL_P_TRANSPARENT) {
        rr = gg = bb = 0;
    } else if (index < OUIL_P_COUNT) {
        rr = theme_rgb[index][0];
        gg = theme_rgb[index][1];
        bb = theme_rgb[index][2];
    } else {
        unsigned v = (unsigned)(index - OUIL_P_COUNT) * 255u /
                     (unsigned)(255 - OUIL_P_COUNT + 1);
        rr = gg = bb = (unsigned char)v;
    }
    if (r) *r = rr;
    if (g) *g = gg;
    if (b) *b = bb;
}

int ouil_palette_theme_count(void) { return OUIL_P_COUNT; }

/* ------------------------------------------------------------------ */
/* paint context                                                       */

typedef struct {
    ouil_t *o;
    unsigned char *fb;
    int w, h;
    int top, bottom;      /* visible content band [top, h-bottom) */
    int scroll;
    int paint;            /* 0 = measure only */
    int hud;              /* IRIS compact corner-HUD mode */
} rctx_t;

static void px(rctx_t *c, int x, int y, int col) {
    if (!c->paint) return;
    if (x < 0 || y < 0 || x >= c->w || y >= c->h) return;
    if (y < c->top || y >= c->h - c->bottom) return;
    c->fb[y * c->w + x] = (unsigned char)col;
}

static void fill_rect(rctx_t *c, int x, int y, int w, int h, int col) {
    int xx, yy;
    if (!c->paint) return;
    /* HUD translucency: panel/button/track backs become OUIL_P_GLASS
     * (the host darkens the 3D scene behind them); borders, badges,
     * bars and text keep their crisp opaque palette colours. */
    if (c->hud && (col == OUIL_P_BG || col == OUIL_P_PANEL ||
                   col == OUIL_P_PANEL2 || col == OUIL_P_BUTTON ||
                   col == OUIL_P_TRACK || col == OUIL_P_BLACK))
        col = OUIL_P_GLASS;
    for (yy = y; yy < y + h; yy++)
        for (xx = x; xx < x + w; xx++)
            px(c, xx, yy, col);
}

static void border_rect(rctx_t *c, int x, int y, int w, int h, int col) {
    int i;
    if (w <= 0 || h <= 0) return;
    for (i = x; i < x + w; i++) { px(c, i, y, col); px(c, i, y + h - 1, col); }
    for (i = y; i < y + h; i++) { px(c, x, i, col); px(c, x + w - 1, i, col); }
}

static int glyph_px(unsigned char ch, int gx, int gy) {
    unsigned char rowbits;
    if (ch >= 128) ch = '?';
    rowbits = (unsigned char)font8x8_basic[ch][gy & 7];
    return (rowbits >> (gx & 7)) & 1;
}

/* Character cell width at a scale: HUD 5x7 font in a 6px cell
 * (5px glyph + 1px gap); modal 8x8 font in an 8px cell. */
static int cell_w(rctx_t *c, int scale) {
    return (c && c->hud ? 6 : 8) * scale;
}

static void draw_char(rctx_t *c, int x, int y, unsigned char ch, int scale,
                      int col) {
    int gx, gy, sx, sy;
    if (!c->paint) return;
    if (c->hud) {
        /* 5x7 mini-HUD font: glyphs 5 wide, 7 tall, 6px advance */
        int idx = (int)ch - 32;
        if (idx < 0 || idx > 94) idx = '?' - 32;
        for (gy = 0; gy < 7; gy++)
            for (gx = 0; gx < 5; gx++) {
                if (!((font5x7_basic[idx][gy] >> gx) & 1)) continue;
                for (sy = 0; sy < scale; sy++)
                    for (sx = 0; sx < scale; sx++)
                        px(c, x + gx * scale + sx, y + gy * scale + sy, col);
            }
        return;
    }
    if (ch >= 128) ch = '?';
    for (gy = 0; gy < 8; gy++)
        for (gx = 0; gx < 8; gx++) {
            if (!glyph_px(ch, gx, gy)) continue;
            for (sy = 0; sy < scale; sy++)
                for (sx = 0; sx < scale; sx++)
                    px(c, x + gx * scale + sx, y + gy * scale + sy, col);
        }
}

static int text_width(rctx_t *c, const char *s, int scale) {
    int n = 0;
    if (!s) return 0;
    while (s[n] && s[n] != '\n') n++;
    return n * cell_w(c, scale);
}

/* Word-wrap iterator shared by measure and paint so both agree. */
typedef struct {
    const char *s;
    int pos;
    int max_chars;     /* chars per line at this scale/width */
    int scale;
} wrap_t;

/* Fetch the next line: sets start/len (in bytes), returns 1 if a
 * line exists. Word-wrap greedy; explicit newlines break; words
 * longer than a line are hard-broken. Shared by measure and paint. */
static int wrap_next(wrap_t *w, int *start, int *len) {
    const char *s = w->s;
    int i = w->pos;
    int line_start, cur_len = 0, word_start, word_len;
    if (!s[i]) return 0;
    line_start = i;
    if (s[i] == '\n') {
        *start = i; *len = 0; w->pos = i + 1;
        return 1;
    }
    while (s[i] && s[i] != '\n') {
        /* measure one word */
        word_start = i;
        while (s[i] && s[i] != '\n' && s[i] != ' ') i++;
        word_len = i - word_start;
        if (cur_len == 0) {
            if (word_len <= w->max_chars) {
                cur_len = word_len;
            } else {
                /* hard-break an over-long word */
                *start = line_start;
                *len = w->max_chars;
                w->pos = line_start + w->max_chars;
                return 1;
            }
        } else if (cur_len + 1 + word_len <= w->max_chars) {
            cur_len += 1 + word_len;
        } else {
            break; /* word does not fit: emit current line */
        }
        if (s[i] == ' ') {
            if (cur_len + 1 > w->max_chars) break;
            i++; /* consume the single separating space */
        }
    }
    *start = line_start;
    *len = cur_len;
    if (s[i] == '\n' && cur_len > 0) {
        /* emit through the last included word; skip to after newline
         * only when the newline directly follows the emitted text */
        int upto = line_start + cur_len;
        int j = upto;
        while (s[j] == ' ') j++;
        w->pos = (s[j] == '\n') ? j + 1 : upto;
        if (s[j] != '\n') {
            /* spaces before the next word are consumed by next call:
             * advance past them now to keep line starts clean */
            while (s[w->pos] == ' ') w->pos++;
        }
    } else {
        w->pos = i;
        while (s[w->pos] == ' ') w->pos++;
    }
    if (*len == 0) { /* safety: always progress */
        w->pos = line_start + 1;
        return wrap_next(w, start, len);
    }
    return 1;
}

static int line_height(int scale) { return scale == 2 ? 18 : 10; }

static int line_height_c(const rctx_t *c, int scale) {
    if (c->hud) return scale == 2 ? 16 : 8;
    return line_height(scale);
}

/* Paint wrapped text; returns height used. */
static int paint_text(rctx_t *c, int x, int y, int maxw, const char *s,
                      int scale, int col) {
    wrap_t w;
    int st, ln, lines = 0;
    if (!s) s = "";
    w.s = s; w.pos = 0; w.scale = scale;
    w.max_chars = maxw / cell_w(c, scale);
    if (w.max_chars < 1) w.max_chars = 1;
    while (wrap_next(&w, &st, &ln)) {
        int cx = x, k;
        for (k = 0; k < ln; k++) {
            unsigned char ch = (unsigned char)s[st + k];
            if (ch == '\t') ch = ' ';
            draw_char(c, cx, y + lines * line_height_c(c, scale), ch, scale, col);
            cx += cell_w(c, scale);
        }
        lines++;
    }
    if (lines == 0) lines = 1;
    return lines * line_height_c(c, scale);
}

static int paint_text1(rctx_t *c, int x, int y, const char *s, int col) {
    int i;
    if (!s) return 0;
    for (i = 0; s[i]; i++)
        draw_char(c, x + i * cell_w(c, 1), y, (unsigned char)s[i], 1, col);
    return i * cell_w(c, 1);
}

/* ------------------------------------------------------------------ */
/* component layout + paint                                            */

static int paint_value(rctx_t *c, const ouil_value_t *v, int x, int y, int w);
static int paint_comp(rctx_t *c, const ouil_value_t *v, int x, int y, int w);

static const char *prop_str(ouil_t *o, const ouil_value_t *v, const char *key) {
    const ouil_value_t *p = ouil_value_get(v, key);
    if (!p) return "";
    if (ouil_value_kind(p) == V_STR) return ouil_value_str(p);
    return ouil_value_tostring(o, p);
}

static int tag_color(const char *name) {
    if (!name || !*name) return OUIL_P_FAINT;
    if (strcmp(name, "green") == 0) return OUIL_P_GREEN;
    if (strcmp(name, "red") == 0) return OUIL_P_RED;
    if (strcmp(name, "pink") == 0) return OUIL_P_PINK;
    if (strcmp(name, "cyan") == 0) return OUIL_P_CYAN;
    if (strcmp(name, "gold") == 0) return OUIL_P_GOLD;
    if (strcmp(name, "blue") == 0) return OUIL_P_BLUE;
    return OUIL_P_FAINT;
}

static int paint_children(rctx_t *c, const ouil_value_t *children,
                          int x, int y, int w, int gap) {
    int i, cy = y;
    if (!children) return 0;
    if (c->hud && gap > 1) gap = 1; /* tightest IRIS card spacing */
    if (ouil_value_kind(children) == V_ARR) {
        for (i = 0; i < ouil_value_len(children); i++) {
            const ouil_value_t *item = ouil_value_item(children, i);
            int hh = paint_value(c, item, x, cy, w);
            cy += hh + (hh > 0 ? gap : 0);
        }
        return cy - gap - y > 0 ? cy - gap - y : 0;
    }
    return paint_value(c, children, x, y, w);
}

static int paint_barchart(rctx_t *c, const ouil_value_t *v, int x, int y,
                          int w) {
    const ouil_value_t *labels = ouil_value_get(v, "labels");
    const ouil_value_t *series = ouil_value_get(v, "series");
    const ouil_value_t *hp = ouil_value_get(v, "height");
    int plot_h = 52, ncat = labels ? ouil_value_len(labels) : 0;
    int nser = series ? ouil_value_len(series) : 0;
    int cy = y, i, j;
    double vmax = 0;
    static const int bar_cols[4] = {OUIL_P_BAR1, OUIL_P_BAR2, OUIL_P_BAR3,
                                    OUIL_P_BAR4};

    if (series) {
        for (i = 0; i < nser; i++) {
            const ouil_value_t *s = ouil_value_item(series, i);
            const ouil_value_t *vals = NULL;
            if (s && ouil_value_kind(s) == V_COMP)
                vals = ouil_value_get(s, "values");
            else if (s && ouil_value_kind(s) == V_ARR)
                vals = s;
            if (vals) {
                for (j = 0; j < ouil_value_len(vals); j++) {
                    const ouil_value_t *num = ouil_value_item(vals, j);
                    double d = num ? ouil_value_num(num) : 0;
                    if (num && ouil_value_kind(num) == V_STR)
                        d = atof(ouil_value_str(num));
                    if (d > vmax) vmax = d;
                }
            }
        }
    }
    if (hp && ouil_value_kind(hp) == V_NUM) {
        plot_h = (int)ouil_value_num(hp);
        if (plot_h < 16) plot_h = 16;
        if (plot_h > 110) plot_h = 110;
    }
    /* legend: series categories on their own row(s) */
    if (nser > 0) {
        int lx = x;
        for (i = 0; i < nser; i++) {
            const ouil_value_t *s = ouil_value_item(series, i);
            const char *cat = "series";
            int tw;
            if (s && ouil_value_kind(s) == V_COMP) {
                const ouil_value_t *cp = ouil_value_get(s, "category");
                if (cp) cat = ouil_value_tostring(c->o, cp);
            }
            tw = text_width(c, cat, 1);
            if (lx + 8 + tw + 12 > x + w && lx > x) {
                lx = x;
                cy += 11;
            }
            fill_rect(c, lx, cy + 1, 7, 7, bar_cols[i % 4]);
            paint_text1(c, lx + 10, cy, cat, OUIL_P_DIM);
            lx += 10 + tw + 10;
        }
        cy += 11;
    }
    if (ncat == 0 || vmax <= 0) {
        paint_text1(c, x, cy + 2, "(no data)", OUIL_P_FAINT);
        return (cy - y) + 12;
    }
    {
        int plot_y = cy, axis_y = plot_y + plot_h;
        int slot = w / (ncat > 0 ? ncat : 1);
        int bw = nser > 0 ? slot / nser : slot;
        if (bw < 1) bw = 1;
        if (bw > 18) bw = 18;
        /* gridlines */
        for (i = 1; i <= 3; i++) {
            int gy = axis_y - plot_h * i / 4;
            int gx;
            for (gx = x; gx < x + w; gx += 3) px(c, gx, gy, OUIL_P_TRACK);
        }
        for (i = 0; i < ncat; i++) {
            const ouil_value_t *lab = ouil_value_item(labels, i);
            const char *ls = lab ? ouil_value_tostring(c->o, lab) : "";
            int cx = x + i * slot;
            for (j = 0; j < nser; j++) {
                const ouil_value_t *s = ouil_value_item(series, j);
                const ouil_value_t *vals = NULL;
                double d = 0;
                int bh, bx;
                if (s && ouil_value_kind(s) == V_COMP)
                    vals = ouil_value_get(s, "values");
                else if (s && ouil_value_kind(s) == V_ARR)
                    vals = s;
                if (vals && i < ouil_value_len(vals)) {
                    const ouil_value_t *num = ouil_value_item(vals, i);
                    if (num) {
                        d = ouil_value_num(num);
                        if (ouil_value_kind(num) == V_STR)
                            d = atof(ouil_value_str(num));
                    }
                }
                bh = (int)(d / vmax * (plot_h - 10) + 0.5);
                bx = cx + (slot - bw * nser) / 2 + j * bw;
                if (bh > 0) {
                    fill_rect(c, bx, axis_y - bh, bw, bh, bar_cols[j % 4]);
                    fill_rect(c, bx, axis_y - bh, bw, 1, OUIL_P_WHITE);
                }
                if (bw >= 14) {
                    char vb[24];
                    int vw;
                    if (fabs(d) >= 10000)
                        snprintf(vb, sizeof(vb), "%gk", d / 1000.0);
                    else if (fabs(d) >= 1000)
                        snprintf(vb, sizeof(vb), "%.1gk", d / 1000.0);
                    else
                        snprintf(vb, sizeof(vb), "%g", d);
                    vw = text_width(c, vb, 1);
                    paint_text1(c, bx + bw / 2 - vw / 2, axis_y - bh - 9,
                                vb, OUIL_P_DIM);
                }
            }
            /* category label, truncated to the slot */
            {
                char tb[32];
                int tl = (int)strlen(ls);
                int maxch = slot / cell_w(c, 1);
                int vw;
                if (maxch < 1) maxch = 1;
                if (tl > maxch) tl = maxch;
                memcpy(tb, ls, (size_t)tl);
                tb[tl] = 0;
                vw = text_width(c, tb, 1);
                paint_text1(c, cx + slot / 2 - vw / 2, axis_y + 3, tb,
                            OUIL_P_DIM);
            }
        }
        fill_rect(c, x, axis_y, w, 1, OUIL_P_BORDER);
        return (axis_y + 13) - y;
    }
}

static int paint_table(rctx_t *c, const ouil_value_t *v, int x, int y, int w) {
    const ouil_value_t *cols = ouil_value_get(v, "columns");
    int ncol = cols ? ouil_value_len(cols) : 0;
    int nrow = 0, i, j, cy = y;
    if (ncol == 0) return 0;
    for (i = 0; i < ncol; i++) {
        const ouil_value_t *col = ouil_value_item(cols, i);
        const ouil_value_t *data = col ? ouil_value_get(col, "data") : NULL;
        if (data && ouil_value_len(data) > nrow) nrow = ouil_value_len(data);
    }
    {
        int cw = w / ncol;
        /* header */
        fill_rect(c, x, cy, w, 12, OUIL_P_PANEL2);
        fill_rect(c, x, cy + 11, w, 1, OUIL_P_BORDER);
        for (i = 0; i < ncol; i++) {
            const ouil_value_t *col = ouil_value_item(cols, i);
            const char *lab = prop_str(c->o, col, "label");
            int maxch = cw / cell_w(c, 1) - 1;
            char tb[40];
            int tl;
            if (maxch < 1) maxch = 1;
            tl = (int)strlen(lab);
            if (tl > maxch) tl = maxch;
            memcpy(tb, lab, (size_t)tl); tb[tl] = 0;
            if (c->paint) paint_text1(c, x + i * cw + 4, cy + 2, tb, OUIL_P_GOLD);
        }
        cy += 12;
        for (j = 0; j < nrow; j++) {
            if (j % 2 == 0) fill_rect(c, x, cy, w, 11, OUIL_P_PANEL);
            for (i = 0; i < ncol; i++) {
                const ouil_value_t *col = ouil_value_item(cols, i);
                const ouil_value_t *data = col ? ouil_value_get(col, "data") : NULL;
                int maxch = cw / cell_w(c, 1) - 1;
                char tb[40];
                const char *cell = "";
                int tl;
                if (data && j < ouil_value_len(data)) {
                    const ouil_value_t *cv = ouil_value_item(data, j);
                    cell = cv ? ouil_value_tostring(c->o, cv) : "";
                }
                if (maxch < 1) maxch = 1;
                tl = (int)strlen(cell);
                if (tl > maxch) tl = maxch;
                memcpy(tb, cell, (size_t)tl); tb[tl] = 0;
                if (c->paint) paint_text1(c, x + i * cw + 4, cy + 2, tb, OUIL_P_TEXT);
            }
            cy += 11;
        }
        border_rect(c, x, y, w, cy - y, OUIL_P_BORDER);
    }
    return cy - y;
}

static int focus_is_next(rctx_t *c) {
    return ouil_interactive_count(c->o) == ouil_focus_index(c->o);
}

static int paint_comp(rctx_t *c, const ouil_value_t *v, int x, int y, int w) {
    const char *type = ouil_value_comp(v);
    if (!type || !*type) return 0;

    if (strcmp(type, "Separator") == 0) {
        int i;
        for (i = x; i < x + w; i += 4) px(c, i, y + 3, OUIL_P_FAINT);
        return 7;
    }
    if (strcmp(type, "Series") == 0 || strcmp(type, "SelectItem") == 0)
        return 0;
    if (strcmp(type, "Stack") == 0 || strcmp(type, "Row") == 0) {
        const ouil_value_t *ch = ouil_value_get(v, "children");
        const char *dir = strcmp(type, "Row") == 0
                              ? "row"
                              : prop_str(c->o, v, "direction");
        if (strcmp(dir, "row") == 0 && ch && ouil_value_kind(ch) == V_ARR) {
            int n = ouil_value_len(ch), i, maxh = 0;
            int rgap = c->hud ? 2 : 5;
            int cw = n > 0 ? (w - (n - 1) * rgap) / n : w;
            if (cw < 16) cw = 16;
            for (i = 0; i < n; i++) {
                int hh = paint_value(c, ouil_value_item(ch, i),
                                     x + i * (cw + rgap), y, cw);
                if (hh > maxh) maxh = hh;
            }
            return maxh;
        }
        return paint_children(c, ch, x, y, w, 3);
    }
    if (strcmp(type, "Card") == 0) {
        const ouil_value_t *title = ouil_value_get(v, "title");
        const ouil_value_t *ch = ouil_value_get(v, "children");
        int pad = c->hud ? 3 : 7, cy = y + (c->hud ? 2 : 6), hh;
        int title_h = c->hud ? 10 : 13;
        /* measure first so the panel box covers the full height */
        {
            rctx_t m = *c;
            int inner_h = 0;
            m.paint = 0;
            if (title) inner_h += title_h;
            if (ch) inner_h += paint_children(&m, ch, x + pad, cy + 14 +
                                              (title ? title_h : 0),
                                              w - pad * 2, 5);
            hh = (c->hud ? 2 : 6) + inner_h + (c->hud ? 2 : 6);
            fill_rect(c, x, y, w, hh, OUIL_P_PANEL);
            border_rect(c, x, y, w, hh, OUIL_P_BORDER);
            fill_rect(c, x, y, w, c->hud ? 1 : 2, OUIL_P_PINK);
            if (title) {
                const char *ts = ouil_value_tostring(c->o, title);
                paint_text1(c, x + pad, y + (c->hud ? 2 : 5), ts,
                            OUIL_P_GOLD);
                fill_rect(c, x + 1, y + (c->hud ? 9 : 13), w - 2, 1,
                          OUIL_P_BORDER);
                cy = y + (c->hud ? 10 : 16);
            }
            if (ch) paint_children(c, ch, x + pad, cy, w - pad * 2, 5);
            return hh;
        }
    }
    if (strcmp(type, "Header") == 0) {
        const char *t = prop_str(c->o, v, "title");
        const ouil_value_t *sub = ouil_value_get(v, "subtitle");
        int scale = text_width(c, t, 2) <= w ? 2 : 1;
        int hh = paint_text(c, x, y, w, t, scale, OUIL_P_TEXT);
        if (sub) {
            hh += 2 + paint_text(c, x, y + hh + 2, w,
                                 ouil_value_tostring(c->o, sub), 1, OUIL_P_DIM);
        }
        return hh + 2;
    }
    if (strcmp(type, "Text") == 0 || strcmp(type, "TextContent") == 0) {
        const char *t = prop_str(c->o, v, "text");
        const char *var = prop_str(c->o, v, "variant");
        int heading = strcmp(var, "heading") == 0;
        int scale = heading && text_width(c, t, 2) <= w * 2 ? 2 : 1;
        return paint_text(c, x, y, w, t, scale,
                          heading ? OUIL_P_TEXT : OUIL_P_TEXT);
    }
    if (strcmp(type, "Tag") == 0) {
        const char *t = prop_str(c->o, v, "text");
        int col = tag_color(prop_str(c->o, v, "color"));
        int tw = text_width(c, t, 1);
        int bw = tw + (c->hud ? 6 : 10), bh = c->hud ? 9 : 12;
        fill_rect(c, x, y, bw, bh, OUIL_P_PANEL2);
        border_rect(c, x, y, bw, bh, col);
        paint_text1(c, x + (c->hud ? 3 : 5), y + (c->hud ? 1 : 2), t, col);
        return c->hud ? bh : bh + 2;
    }
    if (strcmp(type, "Metric") == 0) {
        const char *lab = prop_str(c->o, v, "label");
        const ouil_value_t *val = ouil_value_get(v, "value");
        char vb[64];
        const char *vs = val ? ouil_value_tostring(c->o, val) : "";
        snprintf(vb, sizeof(vb), "%s", vs);
        paint_text1(c, x, y, lab, OUIL_P_DIM);
        if (c->hud) {
            /* compact HUD metric: one 5x7 value line under the label */
            paint_text(c, x, y + 8, w, vb, 1, OUIL_P_GOLD);
            return 16;
        }
        return 11 + paint_text(c, x, y + 11, w, vb, 2, OUIL_P_GOLD);
    }
    if (strcmp(type, "Button") == 0) {
        const char *lab = prop_str(c->o, v, "label");
        const ouil_value_t *act = ouil_value_get(v, "action");
        const char *var = prop_str(c->o, v, "variant");
        int focused = c->paint && focus_is_next(c);
        int bh = c->hud ? 11 : 16;
        int face = focused ? OUIL_P_BUTTON_HOT : OUIL_P_BUTTON;
        int bord = focused ? OUIL_P_PINK :
                   strcmp(var, "primary") == 0 ? OUIL_P_PINK : OUIL_P_BORDER;
        int tcol = focused || strcmp(var, "primary") == 0
                   ? OUIL_P_WHITE : OUIL_P_TEXT;
        fill_rect(c, x, y, w, bh, face);
        border_rect(c, x, y, w, bh, bord);
        if (c->hud) {
            /* tight label offset so an 18-char "[F] EQUIP ..." label
             * fits the 122px content width without clipping */
            paint_text1(c, x + 3, y + 2, lab, tcol);
        } else {
            if (focused) paint_text1(c, x + 4, y + 4, ">", OUIL_P_PINK);
            paint_text1(c, x + 13, y + 4, lab, tcol);
        }
        if (c->paint)
            ouil_register_interactive(c->o, x, y, x + w, y + bh, lab, act,
                                      0, NULL, NULL);
        return c->hud ? bh : bh + 3;
    }
    if (strcmp(type, "Progress") == 0) {
        /* labelled bar on one line: "HP 28" + trough/fill. The fill
         * colour warns at low fractions (crimson, amber, phosphor). */
        const char *lab = prop_str(c->o, v, "label");
        const ouil_value_t *vv = ouil_value_get(v, "value");
        const ouil_value_t *mv = ouil_value_get(v, "max");
        double val = vv ? ouil_value_num(vv) : 0;
        double maxv = mv ? ouil_value_num(mv) : 100;
        double frac;
        int lw = text_width(c, lab, 1);
        int bx = x + lw + (lw > 0 ? 4 : 0);
        int bw = x + w - bx;
        int bh = c->hud ? 5 : 6;
        int by = y + (c->hud ? 1 : 3);
        int fill, col;
        if (maxv <= 0) maxv = 100;
        frac = val / maxv;
        if (frac < 0) frac = 0;
        if (frac > 1) frac = 1;
        if (bw < 8) bw = 8;
        fill = (int)(bw * frac + 0.5);
        col = frac < 0.35 ? OUIL_P_BAR4 : frac < 0.7 ? OUIL_P_BAR1 : OUIL_P_BAR2;
        paint_text1(c, x, y + (c->hud ? 0 : 2), lab, OUIL_P_DIM);
        fill_rect(c, bx, by, bw, bh, OUIL_P_TRACK);
        if (fill > 0) fill_rect(c, bx, by, fill, bh, col);
        border_rect(c, bx, by, bw, bh, OUIL_P_BORDER);
        return c->hud ? 8 : 13;
    }
    if (strcmp(type, "BarChart") == 0)
        return paint_barchart(c, v, x, y, w) + 2;
    if (strcmp(type, "Table") == 0)
        return paint_table(c, v, x, y, w) + 2;
    if (strcmp(type, "Form") == 0)
        return paint_children(c, ouil_value_get(v, "children"), x, y, w, 5);
    if (strcmp(type, "FormControl") == 0) {
        const char *lab = prop_str(c->o, v, "label");
        const ouil_value_t *ctl = ouil_value_get(v, "control");
        int lw = 74;
        paint_text1(c, x, y + 4, lab, OUIL_P_DIM);
        return paint_value(c, ctl, x + lw, y, w - lw);
    }
    if (strcmp(type, "Input") == 0) {
        const ouil_value_t *val = ouil_value_get(v, "value");
        const ouil_value_t *ph = ouil_value_get(v, "placeholder");
        const ouil_value_t *bindv = ouil_value_get(v, "\x01bind");
        const char *bind = bindv ? ouil_value_str(bindv) : NULL;
        int focused = c->paint && focus_is_next(c);
        int bh = c->hud ? 11 : 15, txtx = x + 5;
        char shown[132];
        int col;
        const char *ts;
        fill_rect(c, x, y, w, bh, OUIL_P_BLACK);
        border_rect(c, x, y, w, bh, focused ? OUIL_P_CYAN : OUIL_P_BORDER);
        if (val && ouil_value_kind(val) == V_STR && ouil_value_str(val)[0]) {
            ts = ouil_value_str(val);
            col = OUIL_P_TEXT;
        } else if (val && ouil_value_kind(val) != V_NULL) {
            ts = ouil_value_tostring(c->o, val);
            col = OUIL_P_TEXT;
        } else {
            ts = ph ? ouil_value_tostring(c->o, ph) : "";
            col = OUIL_P_FAINT;
        }
        snprintf(shown, sizeof(shown), "%s", ts);
        {
            int maxch = w / cell_w(c, 1) - 2;
            int tl = (int)strlen(shown);
            if (tl > maxch) {
                /* keep the tail visible while typing */
                memmove(shown, shown + (tl - maxch), (size_t)maxch);
                shown[maxch] = 0;
            }
        }
        paint_text1(c, txtx, y + (c->hud ? 2 : 4), shown, col);
        if (focused && (ouil_frame_counter(c->o) / 18) % 2 == 0) {
            int tl = (int)strlen(shown);
            fill_rect(c, txtx + tl * cell_w(c, 1) + 1, y + (c->hud ? 2 : 4),
                      cell_w(c, 1) - 2, c->hud ? 7 : 8, OUIL_P_CYAN);
        }
        if (c->paint)
            ouil_register_interactive(c->o, x, y, x + w, y + bh,
                                      prop_str(c->o, v, "name"), NULL, 2,
                                      bind, NULL);
        return bh + 3;
    }
    if (strcmp(type, "Select") == 0) {
        const ouil_value_t *items = ouil_value_get(v, "items");
        const ouil_value_t *val = ouil_value_get(v, "value");
        const ouil_value_t *bindv = ouil_value_get(v, "\x01bind");
        const char *bind = bindv ? ouil_value_str(bindv) : NULL;
        const char *cur = val ? ouil_value_tostring(c->o, val) : "";
        const char *show = cur;
        int focused = c->paint && focus_is_next(c);
        int bh = c->hud ? 11 : 15, i;
        if (items && ouil_value_kind(items) == V_ARR) {
            for (i = 0; i < ouil_value_len(items); i++) {
                const ouil_value_t *it = ouil_value_item(items, i);
                const ouil_value_t *vv = it ? ouil_value_get(it, "value") : NULL;
                const ouil_value_t *lv = it ? ouil_value_get(it, "label") : NULL;
                if (vv && strcmp(ouil_value_tostring(c->o, vv), cur) == 0) {
                    show = lv ? ouil_value_tostring(c->o, lv) : cur;
                    break;
                }
            }
        }
        fill_rect(c, x, y, w, bh, OUIL_P_BUTTON);
        border_rect(c, x, y, w, bh, focused ? OUIL_P_CYAN : OUIL_P_BORDER);
        paint_text1(c, x + 5, y + (c->hud ? 2 : 4), show, OUIL_P_TEXT);
        paint_text1(c, x + w - (c->hud ? 15 : 20), y + (c->hud ? 2 : 4),
                    "<>", OUIL_P_DIM);
        if (c->paint)
            ouil_register_interactive(c->o, x, y, x + w, y + bh,
                                      prop_str(c->o, v, "name"), NULL, 1,
                                      bind, items);
        return bh + 3;
    }
    /* unknown component kinds paint nothing (dropped at eval) */
    return 0;
}

static int paint_value(rctx_t *c, const ouil_value_t *v, int x, int y, int w) {
    int k;
    if (!v) return 0;
    k = ouil_value_kind(v);
    if (k == V_COMP) return paint_comp(c, v, x, y, w);
    if (k == V_ARR) return paint_children(c, v, x, y, w, 3);
    if (k == V_STR || k == V_NUM || k == V_BOOL)
        return paint_text(c, x, y, w, ouil_value_tostring(c->o, v), 1,
                          OUIL_P_TEXT);
    return 0;
}

/* ------------------------------------------------------------------ */
/* chrome: top brand bar + bottom status bar                           */

#define TOP_H 15
#define BOT_H 13
#define HUD_TOP_H 7 /* one 5x7 glyph row: square + IRIS + mode + bytes */

static void draw_text_right(rctx_t *c, int xright, int y, const char *s,
                            int col) {
    int tw = text_width(c, s, 1);
    paint_text1(c, xright - tw, y, s, col);
}

static void truncate_to(char *buf, size_t cap, const char *s, int maxchars) {
    size_t n = strlen(s);
    if ((int)n > maxchars) n = (size_t)maxchars;
    if (n >= cap) n = cap - 1;
    memcpy(buf, s, n);
    buf[n] = 0;
}

/* IRIS compact header: pink square glyph, "IRIS <MODE>" tag and the
 * streamed byte count when it fits. No bottom help footer in HUD
 * mode -- the whole point is that gameplay keys stay live. */
static void paint_hud_chrome(rctx_t *c) {
    const char *mode = ouil_mode_str(c->o);
    int badge_col = OUIL_P_DIM;
    char left[40];
    char info[24];
    int info_w, left_w;
    if (strcmp(mode, "LIVE") == 0) badge_col = OUIL_P_CYAN;
    else if (strcmp(mode, "REPLAY") == 0) badge_col = OUIL_P_GOLD;
    else if (strcmp(mode, "EVENT") == 0) badge_col = OUIL_P_PINK;
    else if (strcmp(mode, "ENDED") == 0) badge_col = OUIL_P_FAINT;

    /* 7px header row (fill maps to OUIL_P_GLASS in HUD mode): pink
     * square, IRIS + mode, byte count. No full-height frame here --
     * a bottom border at row h-1 would defeat the host's vertical
     * auto-tightening of the painted card height. */
    fill_rect(c, 0, 0, c->w, HUD_TOP_H, OUIL_P_PANEL2);
    fill_rect(c, 0, HUD_TOP_H - 1, c->w, 1, OUIL_P_BORDER);
    fill_rect(c, 3, 0, 7, 7, OUIL_P_PINK); /* the "■" glyph */
    paint_text1(c, 12, 0, "IRIS", OUIL_P_WHITE);
    snprintf(left, sizeof(left), " %s", mode[0] ? mode : "LIVE");
    left_w = 12 + 4 * cell_w(c, 1);
    paint_text1(c, left_w, 0, left, badge_col);
    snprintf(info, sizeof(info), "%zuB", ouil_input_bytes(c->o));
    info_w = text_width(c, info, 1);
    if (left_w + text_width(c, left, 1) + 8 + info_w <= c->w - 3)
        paint_text1(c, c->w - 3 - info_w, 0, info, OUIL_P_FAINT);
    if (ouil_oversized(c->o)) {
        fill_rect(c, 0, HUD_TOP_H, c->w, 8, OUIL_P_RED);
        paint_text1(c, 3, HUD_TOP_H, "OVERSIZED", OUIL_P_WHITE);
    }
}

static void paint_chrome(rctx_t *c) {
    const char *mode = ouil_mode_str(c->o);
    if (c->hud) { paint_hud_chrome(c); return; }
    int badge_col = OUIL_P_DIM;
    if (strcmp(mode, "LIVE") == 0) badge_col = OUIL_P_CYAN;
    else if (strcmp(mode, "REPLAY") == 0) badge_col = OUIL_P_GOLD;
    else if (strcmp(mode, "ENDED") == 0) badge_col = OUIL_P_FAINT;

    fill_rect(c, 0, 0, c->w, TOP_H, OUIL_P_PANEL2);
    fill_rect(c, 0, TOP_H - 1, c->w, 1, OUIL_P_BORDER);
    fill_rect(c, 5, 4, 7, 7, OUIL_P_PINK);
    paint_text1(c, 15, 4, "OPENUI", OUIL_P_WHITE);
    paint_text1(c, 15 + 6 * 8 + 6, 4, "doomui", OUIL_P_DIM);

    /* badge: [ MODE ] */
    {
        char badge[48];
        snprintf(badge, sizeof(badge), "[ %s ]", mode);
        draw_text_right(c, c->w - 5, 4, badge, badge_col);
    }
    {
        char info[64];
        int tw;
        snprintf(info, sizeof(info), "%zuB", ouil_input_bytes(c->o));
        tw = text_width(c, info, 1);
        paint_text1(c, c->w - 5 - text_width(c, "[ REPLAY ]", 1) - tw - 12, 4,
                    info, OUIL_P_FAINT);
    }

    if (ouil_oversized(c->o)) {
        fill_rect(c, 0, TOP_H, c->w, 11, OUIL_P_RED);
        paint_text1(c, 5, TOP_H + 2, "INPUT OVERSIZED - SHOWING RETAINED PREFIX",
                    OUIL_P_WHITE);
    }

    /* bottom status strip */
    {
        int by = c->h - BOT_H;
        const char *hint;
        int kind = ouil_focused_kind(c->o);
        char line[96];
        fill_rect(c, 0, by, c->w, BOT_H, OUIL_P_PANEL2);
        fill_rect(c, 0, by, c->w, 1, OUIL_P_BORDER);
        if (kind == 1) hint = "[l/r] choose  [up/dn] move  [`] close";
        else if (kind == 2) hint = "type to edit  [bksp] del  [`] close";
        else if (kind == 0) hint = "[enter] go  [up/dn] move  [`] close";
        else hint = "[up/dn]+[enter] navigate  [`] close";
        paint_text1(c, 5, by + 3, hint, OUIL_P_DIM);
        /* right side: error takes precedence, else last host event;
         * truncated to the space the hint leaves free */
        {
            int hintw = text_width(c, hint, 1);
            int avail = (c->w - 5 - hintw - 14) / cell_w(c, 1);
            if (avail > 10) {
                if (ouil_error_count(c->o) > 0) {
                    truncate_to(line, sizeof(line), ouil_error_line(c->o, 0),
                                avail);
                    draw_text_right(c, c->w - 5, by + 3, line, OUIL_P_RED);
                } else if (ouil_last_event(c->o)) {
                    truncate_to(line, sizeof(line), ouil_last_event(c->o),
                                avail);
                    draw_text_right(c, c->w - 5, by + 3, line, OUIL_P_CYAN);
                }
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* entry points                                                        */

void ouil_render(ouil_t *o, unsigned char *fb, int w, int h) {
    rctx_t c;
    int iter;
    if (!o || !fb || w <= 0 || h <= 0) return;
    memset(&c, 0, sizeof(c));
    c.o = o; c.fb = fb; c.w = w; c.h = h;
    c.hud = ouil_hud_mode(o);
    if (c.hud) {
        c.top = HUD_TOP_H + (ouil_oversized(o) ? 8 : 0);
        c.bottom = 0; /* no modal bottom help footer in HUD mode */
    } else {
        c.top = TOP_H + (ouil_oversized(o) ? 11 : 0);
        c.bottom = BOT_H;
    }
    c.paint = 1;

    for (iter = 0; iter < 3; iter++) {
        int is_comp = 0;
        const ouil_value_t *root = ouil_prepare_root(o, &is_comp);
        int margin = c.hud ? 1 : 6;
        int content_w = w - margin * 2;
        int view_h = h - c.top - c.bottom;
        int total_h, max_scroll, y0;
        rctx_t m;

        /* background: opaque gunmetal in modal mode; fully
         * see-through in HUD mode (cards paint GLASS backs) */
        {
            int i;
            unsigned char bg = c.hud ? OUIL_P_TRANSPARENT : OUIL_P_BG;
            for (i = 0; i < w * h; i++) fb[i] = bg;
        }

        if (!is_comp || !root) {
            c.scroll = 0;
            ouil_set_scroll_y(o, 0);
            if (ouil_input_bytes(o) == 0) {
                paint_text(&c, margin, c.top + 24, content_w,
                           "Waiting for an OpenUI program.\n"
                           "Live:  cat prog.openui | chocolate-doom -openui-live\n"
                           "Replay (offline demo): chocolate-doom -openui demo.openui",
                           1, OUIL_P_DIM);
            } else if (!ouil_at_stream_end(o)) {
                paint_text(&c, margin, c.top + 24, content_w,
                           "Streaming... root component not arrived yet.",
                           1, OUIL_P_DIM);
            } else {
                paint_text(&c, margin, c.top + 24, content_w,
                           "No root component. The stream ended without a\n"
                           "renderable entry; see the error at bottom right.",
                           1, OUIL_P_DIM);
            }
            break;
        }

        /* measure total height (no registration, no painting) */
        m = c;
        m.paint = 0;
        total_h = paint_value(&m, root, margin, 0, content_w);

        max_scroll = total_h - view_h;
        if (max_scroll < 0) max_scroll = 0;
        if (c.scroll > max_scroll) c.scroll = max_scroll;
        if (c.scroll < 0) c.scroll = 0;
        ouil_set_scroll_y(o, c.scroll);

        y0 = c.top - c.scroll + (ouil_oversized(o) ? 0 : 0);
        /* content paints at y0..; px() clips outside the band */
        paint_value(&c, root, margin, y0, content_w);

        /* ensure the focused control is visible; repaint if scrolled */
        {
            int fx0, fy0, fx1, fy1;
            if (ouil_focus_rect(o, &fx0, &fy0, &fx1, &fy1)) {
                int changed = 0;
                if (fy0 < c.top) { c.scroll -= (c.top - fy0); changed = 1; }
                else if (fy1 > h - c.bottom) {
                    c.scroll += fy1 - (h - c.bottom); changed = 1;
                }
                if (c.scroll < 0) c.scroll = 0;
                if (c.scroll > max_scroll) c.scroll = max_scroll;
                if (changed && iter < 2) {
                    ouil_set_scroll_y(o, c.scroll);
                    continue;
                }
            }
        }
        break;
    }
    ouil_clamp_focus(o);
    c.top = 0;
    c.bottom = 0;
    paint_chrome(&c);
    c.paint = 1;
}

void ouil_render_rgb(ouil_t *o, unsigned char *rgb, int w, int h,
                     unsigned char *scratch_idx) {
    int i;
    if (!o || !rgb || !scratch_idx || w <= 0 || h <= 0) return;
    ouil_render(o, scratch_idx, w, h);
    for (i = 0; i < w * h; i++) {
        unsigned char r, g, b;
        ouil_palette_rgb(scratch_idx[i], &r, &g, &b);
        rgb[i * 3] = r; rgb[i * 3 + 1] = g; rgb[i * 3 + 2] = b;
    }
}


