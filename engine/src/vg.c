/* vg.c - see vg.h. */
#include "vg.h"

#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <stdlib.h>
#include <string.h>

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wdouble-promotion"
#pragma GCC diagnostic ignored "-Wcast-qual"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wfloat-conversion"
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif
#include "../third_party/stb_truetype.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

/* Fonts embedded at build time (fonts_data.c, generated from third_party/fonts). */
extern const unsigned char dt_font_display[], dt_font_mono[];
extern const size_t dt_font_display_size, dt_font_mono_size;

#define PACK_H   (VG_ATLAS_H - 4)              /* the bottom 4 rows hold the white block */
#define WHITE_U  (1.5f / VG_ATLAS_W)
#define WHITE_V  ((VG_ATLAS_H - 2.5f) / VG_ATLAS_H)
#define MAX_SIZES 24
#define FIRST_CH 32
#define N_CH     95

typedef struct { int font, px; stbtt_packedchar ch[N_CH]; float ascent; } Size;

static uint8_t  g_atlas[VG_ATLAS_W * VG_ATLAS_H];
static unsigned g_gen;
static Size     g_sizes[MAX_SIZES];
static int      g_nsizes;

uint32_t vg_rgba(uint32_t rgb, float a)
{
    if (a < 0) a = 0;
    if (a > 1) a = 1;
    return (uint32_t)(a * 255.0f + 0.5f) << 24 | (rgb & 0xFFFFFFu);
}

static uint32_t fade(const Vg *g, uint32_t argb, float f)
{
    float a = (float)(argb >> 24) / 255.0f * f * g->alpha;
    return vg_rgba(argb, a);
}

void vg_begin(Vg *g, float s)
{
    g->nv = g->ni = 0;
    g->k = 1.0f / VG_DESIGN;
    g->s = s > 0.01f ? s : 1.0f;
    g->aa = 1.0f / g->s;
    g->alpha = 1.0f;
}

void vg_free(Vg *g)
{
    free(g->v); free(g->ix);
    memset(g, 0, sizeof *g);
}

static int reserve(Vg *g, int nv, int ni)
{
    if (g->nv + nv > g->vcap) {
        int cap = g->vcap ? g->vcap : 1024;
        while (cap < g->nv + nv) cap *= 2;
        VgVert *p = realloc(g->v, (size_t)cap * sizeof *p);
        if (!p) return 0;
        g->v = p; g->vcap = cap;
    }
    if (g->ni + ni > g->icap) {
        int cap = g->icap ? g->icap : 2048;
        while (cap < g->ni + ni) cap *= 2;
        int *p = realloc(g->ix, (size_t)cap * sizeof *p);
        if (!p) return 0;
        g->ix = p; g->icap = cap;
    }
    return 1;
}

static int vert(Vg *g, float x, float y, uint32_t argb)
{
    VgVert *v = &g->v[g->nv];
    v->x = x; v->y = y; v->argb = argb; v->u = WHITE_U; v->v = WHITE_V;
    return g->nv++;
}

static void tri(Vg *g, int a, int b, int c) { g->ix[g->ni++] = a; g->ix[g->ni++] = b; g->ix[g->ni++] = c; }
static void quad(Vg *g, int a, int b, int c, int d) { tri(g, a, b, c); tri(g, a, c, d); }

/* Unit normal of p0->p1, rotated to the left in screen space (y down). */
static void normal(float x0, float y0, float x1, float y1, float *nx, float *ny)
{
    float dx = x1 - x0, dy = y1 - y0, l = sqrtf(dx * dx + dy * dy);
    if (l < 1e-6f) { *nx = 0; *ny = 0; return; }
    *nx = dy / l; *ny = -dx / l;
}

/* Joint direction at a vertex from the normals of the two segments meeting there (miter, clamped). */
static void miter(float ax, float ay, float bx, float by, float *mx, float *my)
{
    float x = ax + bx, y = ay + by, l = sqrtf(x * x + y * y);
    if (l < 1e-6f) { *mx = ax; *my = ay; return; }
    x /= l; y /= l;
    float d = x * ax + y * ay;
    if (d < 0.25f) d = 0.25f;
    *mx = x / d; *my = y / d;
}

#define MAXP 512

void vg_fill(Vg *g, const float *xy, int n, uint32_t argb)
{
    if (n < 3 || n > MAXP || !reserve(g, 2 * n, 3 * n + 6 * n)) return;
    float p[MAXP][2], nx[MAXP], ny[MAXP];
    for (int i = 0; i < n; i++) { p[i][0] = xy[2 * i] * g->k; p[i][1] = xy[2 * i + 1] * g->k; }
    float area = 0;
    for (int i = 0; i < n; i++) { int j = (i + 1) % n; area += p[i][0] * p[j][1] - p[j][0] * p[i][1]; }
    float sgn = area > 0 ? -1.0f : 1.0f;            /* make the normals point outward */
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        normal(p[i][0], p[i][1], p[j][0], p[j][1], &nx[i], &ny[i]);
        nx[i] *= sgn; ny[i] *= sgn;
    }
    uint32_t c = fade(g, argb, 1), c0 = c & 0xFFFFFFu;
    int base = g->nv;
    for (int i = 0; i < n; i++) {
        int pi = (i + n - 1) % n;
        float mx, my;
        miter(nx[pi], ny[pi], nx[i], ny[i], &mx, &my);
        float o = g->aa * 0.5f;
        vert(g, p[i][0] - mx * o, p[i][1] - my * o, c);
        vert(g, p[i][0] + mx * o, p[i][1] + my * o, c0);
    }
    for (int i = 1; i + 1 < n; i++) tri(g, base, base + 2 * i, base + 2 * (i + 1));
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        quad(g, base + 2 * i, base + 2 * i + 1, base + 2 * j + 1, base + 2 * j);
    }
}

void vg_stroke(Vg *g, const float *xy, int n, int closed, float w, uint32_t argb)
{
    if (n < 2 || n > MAXP || !reserve(g, 4 * n, 18 * n)) return;
    float p[MAXP][2], nx[MAXP], ny[MAXP];
    for (int i = 0; i < n; i++) { p[i][0] = xy[2 * i] * g->k; p[i][1] = xy[2 * i + 1] * g->k; }
    int ns = closed ? n : n - 1;
    for (int i = 0; i < ns; i++) { int j = (i + 1) % n; normal(p[i][0], p[i][1], p[j][0], p[j][1], &nx[i], &ny[i]); }
    float wf = w * g->k, hw = wf * 0.5f, ha = g->aa * 0.5f;
    float ci = hw - ha > 0 ? hw - ha : 0, co = (hw > ha ? hw : ha) + ha;
    float f = wf < g->aa ? wf / g->aa : 1.0f;       /* hairlines: fainter instead of thinner */
    uint32_t c = fade(g, argb, f), c0 = c & 0xFFFFFFu;
    int base = g->nv;
    for (int i = 0; i < n; i++) {
        float mx, my;
        if (closed) { int pi = (i + n - 1) % n; miter(nx[pi], ny[pi], nx[i], ny[i], &mx, &my); }
        else if (i == 0) { mx = nx[0]; my = ny[0]; }
        else if (i == n - 1) { mx = nx[n - 2]; my = ny[n - 2]; }
        else miter(nx[i - 1], ny[i - 1], nx[i], ny[i], &mx, &my);
        float x = p[i][0], y = p[i][1];
        if (!closed && (i == 0 || i == n - 1)) {     /* extend the open ends by the fringe */
            int a = i == 0 ? 0 : n - 2, b = a + 1;
            float dx = p[b][0] - p[a][0], dy = p[b][1] - p[a][1], l = sqrtf(dx * dx + dy * dy);
            if (l > 1e-6f) { float e = i == 0 ? -ha : ha; x += dx / l * e; y += dy / l * e; }
        }
        vert(g, x - mx * co, y - my * co, c0);
        vert(g, x - mx * ci, y - my * ci, c);
        vert(g, x + mx * ci, y + my * ci, c);
        vert(g, x + mx * co, y + my * co, c0);
    }
    for (int i = 0; i < ns; i++) {
        int a = base + 4 * i, b = base + 4 * ((i + 1) % n);
        quad(g, a, a + 1, b + 1, b);
        quad(g, a + 1, a + 2, b + 2, b + 1);
        quad(g, a + 2, a + 3, b + 3, b + 2);
    }
}

void vg_line(Vg *g, float x0, float y0, float x1, float y1, float w, uint32_t argb)
{
    float xy[4] = { x0, y0, x1, y1 };
    vg_stroke(g, xy, 2, 0, w, argb);
}

void vg_rect(Vg *g, float x, float y, float w, float h, uint32_t argb)
{
    float xy[8] = { x, y, x + w, y, x + w, y + h, x, y + h };
    vg_fill(g, xy, 4, argb);
}

static int segs_for(const Vg *g, float r_design, float deg)
{
    float px = r_design * g->k * g->s * (float)M_PI * fabsf(deg) / 180.0f;   /* arc length in output px */
    int n = (int)(px / 3.0f) + 2;
    return n < 2 ? 2 : n > MAXP / 4 ? MAXP / 4 : n;
}

static int rrect_pts(const Vg *g, float x, float y, float w, float h, float r, float *xy)
{
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r <= 0) { float q[8] = { x, y, x + w, y, x + w, y + h, x, y + h }; memcpy(xy, q, sizeof q); return 4; }
    int m = segs_for(g, r, 90), n = 0;
    const float cx[4] = { x + w - r, x + w - r, x + r, x + r }, cy[4] = { y + r, y + h - r, y + h - r, y + r };
    for (int c = 0; c < 4; c++)
        for (int i = 0; i <= m; i++) {
            float a = ((float)c * 90.0f - 90.0f + 90.0f * (float)i / (float)m) * (float)M_PI / 180.0f;
            xy[2 * n] = cx[c] + r * cosf(a); xy[2 * n + 1] = cy[c] + r * sinf(a); n++;
        }
    return n;
}

void vg_rrect(Vg *g, float x, float y, float w, float h, float r, uint32_t argb)
{
    float xy[2 * MAXP];
    vg_fill(g, xy, rrect_pts(g, x, y, w, h, r, xy), argb);
}

void vg_rrect_stroke(Vg *g, float x, float y, float w, float h, float r, float lw, uint32_t argb)
{
    float xy[2 * MAXP];
    vg_stroke(g, xy, rrect_pts(g, x, y, w, h, r, xy), 1, lw, argb);
}

void vg_circle(Vg *g, float cx, float cy, float r, uint32_t argb)
{
    int n = segs_for(g, r, 360);
    if (n < 8) n = 8;
    float xy[2 * MAXP];
    for (int i = 0; i < n; i++) {
        float a = 2.0f * (float)M_PI * (float)i / (float)n;
        xy[2 * i] = cx + r * cosf(a); xy[2 * i + 1] = cy + r * sinf(a);
    }
    vg_fill(g, xy, n, argb);
}

void vg_arc(Vg *g, float cx, float cy, float r, float a0, float a1, float w, uint32_t argb)
{
    float span = a1 - a0;
    int full = fabsf(span) >= 359.99f, n = segs_for(g, r, span);
    if (full) n = n < 8 ? 8 : n;
    float xy[2 * MAXP];
    int m = full ? n : n + 1;
    for (int i = 0; i < m; i++) {
        float a = (a0 + span * (float)i / (float)n) * (float)M_PI / 180.0f;
        xy[2 * i] = cx + r * cosf(a); xy[2 * i + 1] = cy + r * sinf(a);
    }
    vg_stroke(g, xy, m, full, w, argb);
}

/* ---- text ---------------------------------------------------------------------- */

static const unsigned char *font_data(int font) { return font == VG_FONT_MONO ? dt_font_mono : dt_font_display; }

static void repack(void)
{
    memset(g_atlas, 0, sizeof g_atlas);
    for (int y = VG_ATLAS_H - 4; y < VG_ATLAS_H; y++)
        for (int x = 0; x < 4; x++) g_atlas[y * VG_ATLAS_W + x] = 255;
    stbtt_pack_context pc;
    if (!stbtt_PackBegin(&pc, g_atlas, VG_ATLAS_W, PACK_H, VG_ATLAS_W, 1, NULL)) return;
    stbtt_PackSetOversampling(&pc, 1, 1);
    for (int i = 0; i < g_nsizes; i++) {
        Size *z = &g_sizes[i];
        const unsigned char *d = font_data(z->font);
        if (!stbtt_PackFontRange(&pc, d, 0, (float)z->px, FIRST_CH, N_CH, z->ch)) memset(z->ch, 0, sizeof z->ch);
        stbtt_fontinfo fi;
        if (stbtt_InitFont(&fi, d, stbtt_GetFontOffsetForIndex(d, 0))) {
            int asc, desc, gap;
            stbtt_GetFontVMetrics(&fi, &asc, &desc, &gap);
            z->ascent = (float)asc * stbtt_ScaleForPixelHeight(&fi, (float)z->px);
        }
    }
    stbtt_PackEnd(&pc);
    g_gen++;
}

static Size *size_for(int font, int px)
{
    if (px < 4) px = 4;
    if (px > 200) px = 200;
    for (int i = 0; i < g_nsizes; i++) if (g_sizes[i].font == font && g_sizes[i].px == px) return &g_sizes[i];
    if (g_nsizes == MAX_SIZES) g_nsizes = 0;        /* window resized many times: start over */
    Size *z = &g_sizes[g_nsizes++];
    memset(z, 0, sizeof *z);
    z->font = font; z->px = px;
    repack();
    return z;
}

const uint8_t *vg_atlas(unsigned *generation)
{
    if (!g_gen) repack();
    *generation = g_gen;
    return g_atlas;
}

float vg_text_width(Vg *g, int font, float size, float spacing, const char *str)
{
    int px = (int)lroundf(size * g->k * g->s);
    Size *z = size_for(font, px);
    float w = 0;   /* output px */
    int n = 0;
    for (const char *c = str; *c; c++) {
        int ch = (unsigned char)*c - FIRST_CH;
        if (ch < 0 || ch >= N_CH) continue;
        w += z->ch[ch].xadvance;
        n++;
    }
    if (n > 1) w += spacing * g->k * g->s * (float)(n - 1);
    return w / (g->k * g->s);
}

float vg_text(Vg *g, int font, float size, float x, float y, int align, float spacing, uint32_t argb, const char *str)
{
    int px = (int)lroundf(size * g->k * g->s);
    Size *z = size_for(font, px);
    float wd = vg_text_width(g, font, size, spacing, str);
    if (align == VG_CENTER) x -= wd / 2;
    else if (align == VG_RIGHT) x -= wd;
    /* lay out in output pixels relative to the frame origin, snapped for crisp glyphs */
    float S = g->k * g->s, ox = roundf(x * S), oy = roundf(y * S), sp = spacing * S;
    uint32_t c = fade(g, argb, 1);
    size_t len = strlen(str);
    if (!reserve(g, 4 * (int)len, 6 * (int)len)) return wd;
    for (const char *ch = str; *ch; ch++) {
        int i = (unsigned char)*ch - FIRST_CH;
        if (i < 0 || i >= N_CH) continue;
        stbtt_aligned_quad q;
        float cx = ox, cy = oy;
        stbtt_GetPackedQuad(z->ch, VG_ATLAS_W, VG_ATLAS_H, i, &cx, &cy, &q, 1);
        int a = g->nv;
        float inv = 1.0f / g->s;
        VgVert *v = &g->v[g->nv];
        v[0] = (VgVert){ q.x0 * inv, q.y0 * inv, c, q.s0, q.t0 };
        v[1] = (VgVert){ q.x1 * inv, q.y0 * inv, c, q.s1, q.t0 };
        v[2] = (VgVert){ q.x1 * inv, q.y1 * inv, c, q.s1, q.t1 };
        v[3] = (VgVert){ q.x0 * inv, q.y1 * inv, c, q.s0, q.t1 };
        g->nv += 4;
        quad(g, a, a + 1, a + 2, a + 3);
        ox = cx + sp;
    }
    return wd;
}
