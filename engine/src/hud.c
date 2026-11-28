/* hud.c - see hud.h. All coordinates in vg design units (1280 x 800). */
#include "hud.h"

#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <stdio.h>
#include <string.h>

#define DW 1280.0f
#define DH 800.0f

static uint32_t A(uint32_t rgb, float a) { return vg_rgba(rgb, a); }

static const char *msg_text(int id)
{
    switch (id) {
    case 1: return "LASER OVERHEAT";
    case 2: return "LASER READY";
    case 3: return "HULL CRITICAL";
    case 5: return "WARNING";
    default: return NULL;
    }
}

/* Corner brackets around a box (design units), l = arm length. */
static void corners(Vg *g, float x0, float y0, float x1, float y1, float l, float w, uint32_t c)
{
    float p[4][6] = {
        { x0, y0 + l, x0, y0, x0 + l, y0 }, { x1 - l, y0, x1, y0, x1, y0 + l },
        { x1, y1 - l, x1, y1, x1 - l, y1 }, { x0 + l, y1, x0, y1, x0, y1 - l } };
    for (int i = 0; i < 4; i++) vg_stroke(g, p[i], 3, 0, w, c);
}

/* ---- Classic HD --------------------------------------------------------------------------------- */

#define C_FRAME 0x41e36du
#define C_DIM   0x1d2a55u
#define C_AMMO  0xffd23du
#define C_MSG   0xff5a3du

static void pill(Vg *g, float x, float y, uint32_t c) { vg_rrect(g, x, y, 18, 7, 3.5f, c); }

static void classic_gauges(Vg *g, const HudState *hs)
{
    if (hs->gauges == 1 && hs->heat_bar) {
        float f[8] = { 44, 560, 30, 560, 30, 760, 44, 760 };
        vg_stroke(g, f, 4, 0, 3, A(C_FRAME, 1));
        if (hs->heat_shown)
            for (int i = 0; i < 10; i++)
                pill(g, 36, 744 - (float)i * 18, A(i < hs->heat_n ? hs->heat_rgb : hs->heat_off_rgb, 1));   /* heat built up, then what is left */
    }
    if (hs->gauges == 1)
        for (int i = 0; i < hs->act_max && i < 12; i++)
            vg_rrect(g, 64 + (float)i * 14, 738, 8, 22, 4, A(C_AMMO, i < hs->act ? 1.0f : 0.25f));
    float f[8] = { 1236, 400, 1250, 400, 1250, 760, 1236, 760 };
    vg_stroke(g, f, 4, 0, 3, A(C_FRAME, 1));
    int np = hs->hull / 5;
    for (int i = 0; i < 20; i++) pill(g, 1226, 744 - (float)i * 17.6f, i < np ? A(hs->hull_rgb, 1) : A(C_DIM, .6f));
    vg_line(g, 1000, 772, 1210, 772, 3, A(C_FRAME, 1));
    const char *m = msg_text(hs->msg);
    if (m) vg_text(g, VG_FONT_DISPLAY, 30, DW / 2, 120, VG_CENTER, 3, A(C_MSG, 1), m);
}

static void classic_xhair(Vg *g, float x, float y, int on)
{
    uint32_t col = on ? A(0xff6a3du, 1) : A(C_FRAME, 1), ring = on ? A(0xffb27au, 1) : A(0x5fd7ffu, 1);
    vg_arc(g, x, y, 15, 0, 360, 2, ring);
    for (int i = 0; i < 4; i++) {
        float a = (float)i * 90.0f * (float)M_PI / 180.0f, ca = cosf(a), sa = sinf(a);
        /* triangle pointing out: tip at 27, base at 20 (+-5), as the original's diamond */
        float t[6] = { x + sa * 27, y - ca * 27, x + sa * 20 + ca * 5, y - ca * 20 + sa * 5, x + sa * 20 - ca * 5, y - ca * 20 - sa * 5 };
        vg_fill(g, t, 3, col);
    }
    vg_circle(g, x, y, 1.8f, col);
}

/* ---- Alt ------------------------------------------------------------------------------------------ */

#define T_UI    0x62f0cfu
#define T_LOCK  0xffbf47u
#define T_WARN  0xffb347u
#define T_CRIT  0xff5050u
#define T_BR    0x9be8ffu

static void gauge(Vg *g, float x, float top, float bot, float frac, uint32_t col, const char *label,
                  const char *val, int right, int show_fill)
{
    float h = bot - top;
    vg_rrect_stroke(g, x, top, 10, h, 0, 1.2f, A(T_UI, .6f));
    for (int i = 0; i <= 10; i++) {
        float ty = top + h * (float)i / 10, len = i % 5 ? 5.0f : 9.0f, tx = right ? x - 4 : x + 14;
        vg_line(g, tx, ty, right ? tx - len : tx + len, ty, 1, A(T_UI, .5f));
    }
    if (show_fill && frac > 0) vg_rect(g, x + 2, bot - (h - 4) * frac - 2, 6, (h - 4) * frac, A(col, 1));
    float lx = right ? x + 10 : x;
    int al = right ? VG_RIGHT : VG_LEFT;
    vg_text(g, VG_FONT_MONO, 12, lx, top - 26, al, 2, A(T_UI, .8f), label);
    vg_text(g, VG_FONT_MONO, 17, lx, top - 8, al, 0, A(col, 1), val);
}

static uint32_t alt_hull_col(int hull) { return hull > 50 ? T_UI : hull > 20 ? T_WARN : T_CRIT; }

static void alt_gauges(Vg *g, const HudState *hs)
{
    char buf[16];
    if (hs->gauges == 1 && hs->heat_bar) {
        if (hs->locked) snprintf(buf, sizeof buf, "LOCK");
        else snprintf(buf, sizeof buf, "%03d%%", hs->heat_n * 10);
        gauge(g, 40, 560, 760, hs->locked ? 1.0f : (float)hs->heat_n / 10.0f, hs->locked ? T_CRIT : hs->heat_n >= 8 ? T_WARN : T_UI, "LASER", buf, 0,
              hs->heat_shown);
    }
    snprintf(buf, sizeof buf, "%03d", hs->hull);
    gauge(g, 1230, 560, 760, (float)hs->hull / 100.0f, alt_hull_col(hs->hull), "HULL", buf, 1, 1);
    if (hs->gauges == 1 && hs->act_max > 0) {
        vg_text(g, VG_FONT_MONO, 12, 1214, 784, VG_RIGHT, 2, A(T_UI, .8f), "ACT");
        for (int i = 0; i < hs->act_max && i < 12; i++) {
            float bx = 1150 - (float)i * 14;
            if (i < hs->act) vg_rect(g, bx, 774, 9, 12, A(T_WARN, 1));
            vg_rrect_stroke(g, bx, 774, 9, 12, 0, 1.2f, A(T_WARN, i < hs->act ? 1.0f : .5f));
        }
    }
    const char *m = msg_text(hs->msg);
    if (m) {
        float w = vg_text_width(g, VG_FONT_DISPLAY, 18, 3, m) / 2 + 28;
        float b[8] = { DW / 2 - w, 46, DW / 2 + w, 46, DW / 2 + w - 16, 78, DW / 2 - w + 16, 78 };
        vg_fill(g, b, 4, A(0x2a0707u, .8f));
        vg_stroke(g, b, 4, 1, 1.5f, A(T_CRIT, 1));
        vg_text(g, VG_FONT_DISPLAY, 18, DW / 2, 68, VG_CENTER, 3, A(T_CRIT, 1), m);
    }
}

static void alt_xhair(Vg *g, float x, float y, int on)
{
    uint32_t col = A(on ? T_LOCK : T_UI, 1);
    for (int i = 0; i < 4; i++) {
        float a = (float)i * 90.0f;
        vg_arc(g, x, y, 16, a + 18, a + 72, 2, col);
        float r = a * (float)M_PI / 180.0f;
        vg_line(g, x + sinf(r) * 20, y - cosf(r) * 20, x + sinf(r) * 26, y - cosf(r) * 26, 2, col);
    }
    if (on) vg_arc(g, x, y, 4, 0, 360, 2, col);
    else vg_circle(g, x, y, 1.8f, col);
}

static void alt_bracket(Vg *g, float x0, float y0, float x1, float y1, int on)
{
    float p = on ? 2.0f : 6.0f;
    corners(g, x0 - p, y0 - p, x1 + p, y1 + p, 7, 1.8f, on ? A(T_LOCK, 1) : A(T_BR, .7f));
}

/* ---- entry ---------------------------------------------------------------------------------------- */

void hud_draw(Vg *g, const HudView *v)
{
    const HudState *hs = v->hs;
    if (hs && v->mode != GAME_HUD_PIXEL) {
        for (int i = 0; i < hs->n_br; i++) {
            float ox = v->br_off ? v->br_off[2 * i] : 0, oy = v->br_off ? v->br_off[2 * i + 1] : 0;
            float x0 = ((float)hs->br[i].x0 + ox) * VG_DESIGN, y0 = ((float)hs->br[i].y0 + oy) * VG_DESIGN;
            float x1 = ((float)hs->br[i].x1 + 1 + ox) * VG_DESIGN, y1 = ((float)hs->br[i].y1 + 1 + oy) * VG_DESIGN;
            if (v->mode == GAME_HUD_ALT) alt_bracket(g, x0, y0, x1, y1, hs->br[i].on);
            else corners(g, x0, y0, x1, y1, 10, 2.5f, A(hs->br[i].on ? 0xff6a3du : C_FRAME, 1));
        }
        if (hs->gauges) {
            if (v->mode == GAME_HUD_ALT) alt_gauges(g, hs);
            else classic_gauges(g, hs);
        }
        if (hs->xhair) {
            float x = v->aim_x * VG_DESIGN, y = v->aim_y * VG_DESIGN;
            if (v->mode == GAME_HUD_ALT) alt_xhair(g, x, y, hs->on_target);
            else classic_xhair(g, x, y, hs->on_target);
        }
    }
    if (v->toast) {
        float w = vg_text_width(g, VG_FONT_MONO, 16, 2, v->toast);
        vg_rrect(g, DW / 2 - w / 2 - 18, 150, w + 36, 34, 4, A(0x04121au, .6f));
        vg_text(g, VG_FONT_MONO, 16, DW / 2, 173, VG_CENTER, 2, A(0xd9e8ecu, .9f), v->toast);
    }
    if (v->skip_hint) {
        uint32_t c = A(0xd9e8ecu, .75f);
        float w = vg_text_width(g, VG_FONT_MONO, 15, 2, "ENTER  SKIP");
        vg_rrect(g, DW - 40 - w - 16, DH - 62, w + 32, 32, 4, A(0x04121au, .45f));
        vg_text(g, VG_FONT_MONO, 15, DW - 40, DH - 40, VG_RIGHT, 2, c, "ENTER  SKIP");
    }
}

int hud_mode_from_name(const char *s)
{
    if (!s) return -1;
    if (!strcmp(s, "classic")) return GAME_HUD_CLASSIC;
    if (!strcmp(s, "alt")) return GAME_HUD_ALT;
    if (!strcmp(s, "original") || !strcmp(s, "pixel")) return GAME_HUD_PIXEL;
    return -1;
}

const char *hud_mode_name(int mode)
{
    return mode == GAME_HUD_ALT ? "alt" : mode == GAME_HUD_PIXEL ? "original" : "classic";
}
