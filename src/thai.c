// Thai text support.
//
// The engine draws text one byte at a time through the font VID's glyph method (0x416860), which blits
// palettised glyph frames in software into the locked Direct3D back buffer, then advances by a fixed cell width.
// Thai text is stored as single-byte TIS-620 (0xA1..0xFB), which passes through the engine unchanged. The
// recompiler hooks the glyph call (0x448f4d): Latin bytes go to the game's font as before; Thai bytes are
// rasterised from a TrueType font and alpha-blended into the same buffer, coloured with the game font's own
// vertical gradient (learned by drawing an 'H' with the game font and diffing the pixels it changed).
// Combining vowels and tone marks are drawn over the previous character and take no cell.
#include "host.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "../third_src/stb_truetype.h"

// engine globals (see the decompiled glyph blitter at 0x416860)
#define APP_PTR     0x00490738u   // app object: +80/+84 = camera x/y
#define GFX_PTR     0x004B2C64u   // graphics object
#define GFX_FLAGS   (13 * 4)      // bit 1: 32-bit back buffer
#define GFX_BITS    (143 * 4)     // locked back buffer pointer (0 = not locked yet)
#define GFX_PITCH   (146 * 4)     // pitch in pixels
#define GFX_SURFACE (904 * 4)     // IDirect3DSurface8 of the back buffer
#define CLIP_LEFT   0x00490744u
#define CLIP_RIGHT  0x00482AC0u
#define CLIP_TOP    0x00490748u
#define CLIP_BOTTOM 0x00482AC4u

static stbtt_fontinfo font;
static unsigned char *font_data;
static int font_state;          // 0 = not tried, 1 = ok, -1 = unavailable

static int load_font(void) {
    if (font_state) return font_state > 0;
    font_state = -1;
    const char *cands[] = { getenv("PORT_THAI_FONT"), "/port/fonts/Kanit-Bold.ttf", "fonts/Kanit-Bold.ttf",
                            "../fonts/Kanit-Bold.ttf", "../../fonts/Kanit-Bold.ttf" };
    for (size_t i = 0; i < sizeof cands / sizeof *cands; i++) {
        if (!cands[i]) continue;
        FILE *f = fopen(cands[i], "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        font_data = malloc(n);
        if (fread(font_data, 1, n, f) == (size_t)n && stbtt_InitFont(&font, font_data, 0)) {
            fclose(f);
            font_state = 1;
            host_log("thai: font %s\n", cands[i]);
            return 1;
        }
        fclose(f); free(font_data); font_data = NULL;
    }
    host_log("thai: no Thai font found, Thai text will not render\n");
    return 0;
}

static int is_above(uint32_t u) { return u == 0x0E31 || (u >= 0x0E34 && u <= 0x0E37) || u == 0x0E47; }
static int is_tone(uint32_t u) { return u >= 0x0E48 && u <= 0x0E4E; }
static int is_below(uint32_t u) { return u >= 0x0E38 && u <= 0x0E3A; }
static int is_mark(uint32_t u) { return is_above(u) || is_tone(u) || is_below(u); }

// ---------------------------------------------------------------- back buffer access
typedef struct { uint32_t bits, pitch, bpp; int cl, cr, ct, cb; } Target;

static int get_target(Target *t) {
    uint32_t gfx = R32(GFX_PTR);
    if (!gfx) return 0;
    t->bpp = (R32(gfx + GFX_FLAGS) & 2) ? 4 : 2;
    if (!R32(gfx + GFX_BITS)) {
        // lock the back buffer the same way the engine's blitter does
        static uint32_t lr;
        if (!lr) lr = guest_static_alloc(8);
        uint32_t surf = R32(gfx + GFX_SURFACE);
        if (!surf) return 0;
        if ((int32_t)guest_call(R32(R32(surf) + 36), 4, surf, lr, 0, 0) < 0) return 0;
        W32(gfx + GFX_BITS, R32(lr + 4));
        W32(gfx + GFX_PITCH, R32(lr) / t->bpp);
    }
    t->bits = R32(gfx + GFX_BITS);
    t->pitch = R32(gfx + GFX_PITCH);
    t->cl = (int32_t)R32(CLIP_LEFT); t->cr = (int32_t)R32(CLIP_RIGHT);
    t->ct = (int32_t)R32(CLIP_TOP); t->cb = (int32_t)R32(CLIP_BOTTOM);
    return t->bits != 0;
}
static void px_get(const Target *t, int x, int y, uint8_t rgb[3]) {
    uint32_t a = t->bits + ((uint32_t)y * t->pitch + (uint32_t)x) * t->bpp;
    if (t->bpp == 4) { uint32_t v = R32(a); rgb[0] = (uint8_t)(v >> 16); rgb[1] = (uint8_t)(v >> 8); rgb[2] = (uint8_t)v; }
    else { uint32_t v = R16(a); rgb[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31); rgb[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63); rgb[2] = (uint8_t)((v & 31) * 255 / 31); }
}
static void px_put(const Target *t, int x, int y, const uint8_t rgb[3]) {
    uint32_t a = t->bits + ((uint32_t)y * t->pitch + (uint32_t)x) * t->bpp;
    if (t->bpp == 4) W32(a, 0xff000000u | ((uint32_t)rgb[0] << 16) | ((uint32_t)rgb[1] << 8) | rgb[2]);
    else W16(a, ((rgb[0] >> 3) << 11) | ((rgb[1] >> 2) << 5) | (rgb[2] >> 3));
}

// ---------------------------------------------------------------- per-font reference
typedef struct {
    uint32_t vid;
    float bx0, by0, bx1, by1;     // 'H' pixel box relative to the pen (screen space)
    int nrows; uint8_t (*grad)[3];
    float scale;                  // TrueType units -> pixels
    float line_h;                 // taller line height for small fonts in Thai mode (0 = unchanged)
} FontRef;
#define MAXREF 32
static FontRef refs[MAXREF];
static int nrefs;

static void pen_pos(uint32_t a1, float *px, float *py) {
    uint32_t app = R32(APP_PTR);
    *px = (float)(F32(a1 + 48) - F32(app + 80));
    *py = (float)(F32(a1 + 52) - F32(a1 + 56) - F32(app + 84));
}

static FontRef *font_ref(uint32_t vid, uint32_t a1, const Target *t) {
    for (int i = 0; i < nrefs; i++) if (refs[i].vid == vid) return &refs[i];
    if (nrefs >= MAXREF) return &refs[0];
    FontRef *r = &refs[nrefs++];
    memset(r, 0, sizeof *r);
    r->vid = vid;
    float px, py; pen_pos(a1, &px, &py);
    int w = (int16_t)R16(vid + 758), h = (int16_t)R16(vid + 760);
    if (w <= 0 || w > 256) w = 32;
    if (h <= 0 || h > 256) h = 32;
    int x0 = (int)px - w - 2, x1 = (int)px + w + 2, y0 = (int)py - h - 2, y1 = (int)py + h + 2;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 > (int)t->pitch) x1 = t->pitch;
    if (y1 > t->cb) y1 = t->cb;
    int W = x1 - x0, H = y1 - y0;
    int found = 0, bx0 = 1 << 30, by0 = 1 << 30, bx1 = -1, by1 = -1;
    if (W > 0 && H > 0) {
        // draw 'H' with the game font and diff the pixels it touched, then restore them
        uint8_t *before = malloc((size_t)W * H * 3), *after = malloc((size_t)W * H * 3);
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) px_get(t, x0 + x, y0 + y, before + ((size_t)y * W + x) * 3);
        uint32_t saved = R32(a1 + 12);
        W32(a1 + 12, 'H');
        guest_call_this(R32(R32(vid) + 12), vid, 1, a1);
        W32(a1 + 12, saved);
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
            uint8_t *b = before + ((size_t)y * W + x) * 3, *a = after + ((size_t)y * W + x) * 3;
            px_get(t, x0 + x, y0 + y, a);
            if (memcmp(a, b, 3)) { found = 1; if (x < bx0) bx0 = x; if (x > bx1) bx1 = x; if (y < by0) by0 = y; if (y > by1) by1 = y; }
            px_put(t, x0 + x, y0 + y, b);
        }
        if (found) {
            r->bx0 = x0 + bx0 - px; r->bx1 = x0 + bx1 + 1 - px; r->by0 = y0 + by0 - py; r->by1 = y0 + by1 + 1 - py;
            // vertical colour gradient of the glyph's fill. Only bright pixels count (the game fonts have a
            // dark outline); rows with no fill pixels (outline rows) copy the nearest filled row.
            r->nrows = by1 - by0 + 1;
            r->grad = calloc(r->nrows, 3);
            int maxl = 0;
            for (int y = by0; y <= by1; y++) for (int x = bx0; x <= bx1; x++) {
                uint8_t *a = after + ((size_t)y * W + x) * 3, *b = before + ((size_t)y * W + x) * 3;
                if (memcmp(a, b, 3)) { int l = a[0] + a[1] + a[2]; if (l > maxl) maxl = l; }
            }
            int *valid = calloc(r->nrows, sizeof(int));
            for (int y = by0; y <= by1; y++) {
                long s[3] = { 0, 0, 0 }, n = 0;
                for (int x = bx0; x <= bx1; x++) {
                    uint8_t *a = after + ((size_t)y * W + x) * 3, *b = before + ((size_t)y * W + x) * 3;
                    if (memcmp(a, b, 3) && (a[0] + a[1] + a[2]) * 100 >= maxl * 55) { s[0] += a[0]; s[1] += a[1]; s[2] += a[2]; n++; }
                }
                if (n) { valid[y - by0] = 1; for (int k = 0; k < 3; k++) r->grad[y - by0][k] = (uint8_t)(s[k] / n); }
            }
            for (int i = 0; i < r->nrows; i++) {
                if (valid[i]) continue;
                int best = -1;
                for (int d = 1; d < r->nrows && best < 0; d++) {
                    if (i - d >= 0 && valid[i - d]) best = i - d;
                    else if (i + d < r->nrows && valid[i + d]) best = i + d;
                }
                if (best >= 0) memcpy(r->grad[i], r->grad[best], 3);
                else { r->grad[i][0] = 240; r->grad[i][1] = 200; r->grad[i][2] = 140; }
            }
            free(valid);
        }
        free(before); free(after);
    }
    if (!found) {
        float cw = (float)F32(vid + 28), ch = (float)F32(vid + 32);
        r->bx0 = -cw / 2; r->bx1 = cw / 2; r->by0 = -ch / 2; r->by1 = ch / 2;
        r->nrows = 1; r->grad = calloc(1, 3); r->grad[0][0] = 240; r->grad[0][1] = 200; r->grad[0][2] = 140;
    }
    int gx0, gy0, gx1, gy1;
    stbtt_GetCodepointBox(&font, 'H', &gx0, &gy0, &gx1, &gy1);
    float cap = r->by1 - r->by0;
    // Small game fonts (about 9 px capitals, 10 px lines) are too tight for Thai, which stacks vowels and tone
    // marks above and below the letters. Draw Thai slightly larger there (still inside the cell width) and ask
    // for taller lines; host_text_glyph re-applies the line height, because screens recreate their fonts.
    float ch = (float)F32(vid + 32);
    if (cap < 11.0f && ch > 0 && ch < 14.0f) {
        float k = 10.0f / (cap > 1 ? cap : 1);
        if (k > 1.15f) k = 1.15f;
        if (k > 1.0f) { r->by0 = r->by1 - cap * k; cap *= k; }
        r->line_h = ch * 1.6f;
    }
    r->scale = cap / (float)(gy1 - gy0 > 0 ? gy1 - gy0 : 1);
    host_log("thai: font vid %08x cell %.0f H box %.1f,%.1f-%.1f,%.1f %s scale %.4f\n", vid, F32(vid + 28),
             r->bx0, r->by0, r->bx1, r->by1, found ? "(measured)" : "(guessed)", r->scale);
    return r;
}

// ---------------------------------------------------------------- glyph cache
typedef struct { uint32_t vid, cp; int raise; uint8_t *rgba; int w, h, xoff, yoff; float adv; } Glyph;
#define MAXGLYPH 2048
static Glyph glyphs[MAXGLYPH];
static int nglyphs;

static Glyph *get_glyph(FontRef *r, uint32_t cp, int raise) {
    for (int i = 0; i < nglyphs; i++)
        if (glyphs[i].vid == r->vid && glyphs[i].cp == cp && glyphs[i].raise == raise) return &glyphs[i];
    if (nglyphs >= MAXGLYPH) { for (int i = 0; i < nglyphs; i++) free(glyphs[i].rgba); nglyphs = 0; }
    Glyph *g = &glyphs[nglyphs++];
    memset(g, 0, sizeof *g);
    g->vid = r->vid; g->cp = cp; g->raise = raise;
    int adv, lsb;
    stbtt_GetCodepointHMetrics(&font, cp, &adv, &lsb);
    g->adv = adv * r->scale;
    int w = 0, h = 0, xo = 0, yo = 0;
    unsigned char *bm = stbtt_GetCodepointBitmap(&font, r->scale, r->scale, cp, &w, &h, &xo, &yo);
    // 1 px dark outline keeps the text readable on busy backgrounds, like the game's own fonts
    int W = w + 2, H = h + 2;
    uint8_t *rgba = calloc((size_t)W * H, 4);
    float capt = r->by0, capb = r->by1;
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        int sx = x - 1, sy = y - 1, a = 0, o = 0;
        if (sx >= 0 && sy >= 0 && sx < w && sy < h) a = bm[sy * w + sx];
        for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
            int ux = sx + dx, uy = sy + dy;
            if (ux >= 0 && uy >= 0 && ux < w && uy < h && bm[uy * w + ux] > o) o = bm[uy * w + ux];
        }
        float py = capb + yo + sy - raise;            // pixel y relative to the pen, baseline at cap bottom
        float t = (py - capt) / (capb - capt > 1 ? capb - capt : 1);
        int row = (int)(t * (r->nrows - 1) + 0.5f);
        if (row < 0) row = 0; if (row >= r->nrows) row = r->nrows - 1;
        uint8_t *d = rgba + ((size_t)y * W + x) * 4;
        float fa = a / 255.0f, fo = o / 255.0f * 0.85f;
        float alpha = fa + fo * (1 - fa);
        if (alpha > 0) {
            for (int k = 0; k < 3; k++) d[k] = (uint8_t)(r->grad[row][k] * fa / alpha);
            d[3] = (uint8_t)(alpha * 255);
        }
    }
    if (bm) stbtt_FreeBitmap(bm, NULL);
    g->rgba = rgba; g->w = W; g->h = H; g->xoff = xo - 1; g->yoff = yo - 1;
    return g;
}

static void blit(const Target *t, const Glyph *g, int gx, int gy) {
    for (int y = 0; y < g->h; y++) {
        int sy = gy + y;
        if (sy < t->ct || sy >= t->cb) continue;
        for (int x = 0; x < g->w; x++) {
            int sx = gx + x;
            if (sx < t->cl || sx >= t->cr) continue;
            const uint8_t *s = g->rgba + ((size_t)y * g->w + x) * 4;
            if (!s[3]) continue;
            uint8_t d[3];
            px_get(t, sx, sy, d);
            for (int k = 0; k < 3; k++) d[k] = (uint8_t)((s[k] * s[3] + d[k] * (255 - s[3])) / 255);
            px_put(t, sx, sy, d);
        }
    }
}

// ---------------------------------------------------------------- drawing
// previous Thai glyph in the current string, for attaching marks
static uint32_t last_vid; static float last_pen, last_adv, last_base_y; static int last_upper;

static void draw_thai(uint32_t vid, uint32_t a1, uint32_t code) {
    Target t;
    if (!get_target(&t)) return;
    uint32_t cp = 0x0E00 + (code - 0xA0);
    FontRef *r = font_ref(vid, a1, &t);
    float px, py; pen_pos(a1, &px, &py);
    float cw = (float)F32(vid + 28);
    float base_y = py + r->by1;                       // baseline = bottom of the Latin capitals
    if (is_mark(cp) && last_vid == vid) {
        int raise = (is_tone(cp) && last_upper) ? (int)((r->by1 - r->by0) * 0.28f + 0.5f) : 0;
        Glyph *g = get_glyph(r, cp, raise);
        float pen = last_pen + last_adv;
        static int traced;
        int bx = (int)floorf(pen + g->xoff + 0.5f), by = (int)floorf(last_base_y + g->yoff - raise + 0.5f);
        blit(&t, g, bx, by);
        if (traced < 40 && getenv("PORT_THAI_TRACE") && last_base_y > 430) {
            traced++;
            int opaque = 0, changed = 0;
            for (int y = 0; y < g->h; y++) for (int x = 0; x < g->w; x++) if (g->rgba[((size_t)y * g->w + x) * 4 + 3] > 200) {
                opaque++;
                uint8_t c[3]; px_get(&t, bx + x, by + y, c);
                if (abs(c[0] - g->rgba[((size_t)y * g->w + x) * 4]) < 24) changed++;
            }
            host_log("thai: mark %04x at %d,%d glyph %dx%d opaque %d matching %d clip %d..%d x %d..%d\n", cp, bx, by, g->w, g->h, opaque, changed, t.ct, t.cb, t.cl, t.cr);
        }
        if (is_above(cp)) last_upper = 1;
        WF32(a1 + 48, F32(a1 + 48) - cw);             // marks take no cell
        return;
    }
    Glyph *g = get_glyph(r, cp, 0);
    float pen;
    if (cp == 0x0E33 && last_vid == vid) pen = last_pen + last_adv;    // sara am hugs the previous consonant
    else pen = px + r->bx0 + ((r->bx1 - r->bx0) - g->adv) * 0.5f;
    blit(&t, g, (int)floorf(pen + g->xoff + 0.5f), (int)floorf(base_y + g->yoff + 0.5f));
    last_vid = vid; last_pen = pen; last_adv = g->adv; last_base_y = base_y; last_upper = 0;
}

// ---------------------------------------------------------------- free text (co-op name labels)
static uint32_t utf8_next(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t c = *p++;
    if (c >= 0xF0 && p[0] && p[1] && p[2]) { c = ((c & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63); p += 3; }
    else if (c >= 0xE0 && p[0] && p[1]) { c = ((c & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
    else if (c >= 0xC0 && p[0]) { c = ((c & 31) << 6) | (p[0] & 63); p += 1; }
    *s = (const char *)p;
    return c;
}

// Render UTF-8 text (Latin and Thai) with a dark outline into a new RGBA image. Returns 0 if no font.
int text_render(const char *utf8, float px_height, const uint8_t rgb[3], uint8_t **out, int *ow, int *oh) {
    if (!load_font()) return 0;
    float scale = stbtt_ScaleForPixelHeight(&font, px_height);
    int asc, desc, gap;
    stbtt_GetFontVMetrics(&font, &asc, &desc, &gap);
    int base = (int)(asc * scale) + 2, H = (int)((asc - desc) * scale) + 4;
    // measure
    float pen = 0; const char *s = utf8;
    while (*s) { uint32_t c = utf8_next(&s); int adv, lsb; stbtt_GetCodepointHMetrics(&font, c, &adv, &lsb); pen += adv * scale; }
    int W = (int)pen + 6;
    float *alpha = calloc((size_t)W * H, sizeof(float));
    pen = 2; s = utf8;
    while (*s) {
        uint32_t c = utf8_next(&s);
        int adv, lsb, w, h, xo, yo;
        stbtt_GetCodepointHMetrics(&font, c, &adv, &lsb);
        unsigned char *bm = stbtt_GetCodepointBitmap(&font, scale, scale, c, &w, &h, &xo, &yo);
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            int X = (int)pen + xo + x, Y = base + yo + y;
            if (X >= 0 && Y >= 0 && X < W && Y < H) { float a = bm[y * w + x] / 255.0f; if (a > alpha[Y * W + X]) alpha[Y * W + X] = a; }
        }
        if (bm) stbtt_FreeBitmap(bm, NULL);
        pen += adv * scale;
    }
    uint8_t *img = calloc((size_t)W * H, 4);
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        float a = alpha[y * W + x], o = 0;
        for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
            int X = x + dx, Y = y + dy;
            if (X >= 0 && Y >= 0 && X < W && Y < H && alpha[Y * W + X] > o) o = alpha[Y * W + X];
        }
        float A = a + o * 0.9f * (1 - a);
        uint8_t *d = img + ((size_t)y * W + x) * 4;
        if (A > 0) { for (int k = 0; k < 3; k++) d[k] = (uint8_t)(rgb[k] * a / A); d[3] = (uint8_t)(A * 255); }
    }
    free(alpha);
    *out = img; *ow = W; *oh = H;
    return 1;
}

// recompiler hook at 0x448f4d: "call [edx+0xc]" with ecx = font VID and the glyph state pushed
void host_text_glyph(void) {
    uint32_t vid = R.ecx, a1 = R32(R.esp);
    uint32_t code = R32(a1 + 12) & 0xff;
    static int traced;
    if (code >= 0x80 && traced < 400 && getenv("PORT_THAI_TRACE")) {
        float px, py; pen_pos(a1, &px, &py);
        if (py > 190 && py < 420 && px < 320 && host_frame_count() > 1500) { traced++; host_log("thai: code %02x vid %08x pen %.1f,%.1f last_vid %08x frame %u\n", code, vid, px, py, last_vid, host_frame_count()); }
    }
    extern char g_lang_dir[512];
    if (g_lang_dir[0] && load_font()) {
        // Thai mode: measure and adjust every font the first time it draws anything, so text boxes that lay
        // out their lines in advance already see the Thai-friendly metrics.
        FontRef *known = NULL;
        for (int i = 0; i < nrefs; i++) if (refs[i].vid == vid) { known = &refs[i]; break; }
        Target t;
        if (!known && code != 'H' && get_target(&t)) known = font_ref(vid, a1, &t);
        // the renderer reads the line height at every newline, so this takes effect within the same string
        if (known && known->line_h > 0 && F32(vid + 32) < known->line_h - 0.5) WF32(vid + 32, known->line_h);
    }
    if (code >= 0xA1 && code <= 0xFB && load_font()) {
        draw_thai(vid, a1, code);
    } else {
        last_vid = 0;
        guest_call_this(R32(R32(vid) + 12), vid, 1, a1);
    }
    R.esp += 4;   // the callee is __thiscall with one stack argument
}
