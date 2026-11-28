/*
 * vg.h - tiny anti-aliased vector drawing for the HUD (hud.h): shapes and text become triangle lists
 * that the platform draws over the game picture at the window's own resolution (plat_present_layers).
 *
 * Coordinates are design units: the 320x200 frame times VG_DESIGN (1280x800). Anti-aliasing is a
 * one-output-pixel alpha fringe around every shape, so vg_begin needs the output scale. Text uses
 * stb_truetype glyphs rasterised at the exact output size into one alpha atlas, which also holds a
 * white block the untextured shapes sample. Colours are 0xAARRGGBB.
 *
 * Platform free, no I/O.
 */
#ifndef DT_VG_H
#define DT_VG_H

#include <stddef.h>
#include <stdint.h>

#define VG_DESIGN   4                       /* design units per frame pixel */
#define VG_ATLAS_W  1024
#define VG_ATLAS_H  1024

typedef struct { float x, y; uint32_t argb; float u, v; } VgVert;   /* x, y in frame pixels */

enum { VG_FONT_DISPLAY, VG_FONT_MONO, VG_NFONTS };        /* Chakra Petch Bold, IBM Plex Mono Medium */
enum { VG_LEFT, VG_CENTER, VG_RIGHT };

typedef struct {
    VgVert *v;  int nv, vcap;
    int    *ix; int ni, icap;
    float   k;                  /* design units -> frame pixels */
    float   aa;                 /* one output pixel, in frame pixels */
    float   s;                  /* output pixels per frame pixel */
    float   alpha;              /* global opacity 0..1 */
} Vg;

/* Start a frame: s = output pixels per frame pixel (plat_hud_scale). Keeps the buffers. */
void vg_begin(Vg *g, float s);
void vg_free(Vg *g);

/* Filled convex polygon (points in design units, either winding). */
void vg_fill(Vg *g, const float *xy, int n, uint32_t argb);
/* Stroked polyline of width w (design units); closed joins the last point to the first. */
void vg_stroke(Vg *g, const float *xy, int n, int closed, float w, uint32_t argb);
void vg_line(Vg *g, float x0, float y0, float x1, float y1, float w, uint32_t argb);
void vg_rect(Vg *g, float x, float y, float w, float h, uint32_t argb);
void vg_rrect(Vg *g, float x, float y, float w, float h, float r, uint32_t argb);
void vg_rrect_stroke(Vg *g, float x, float y, float w, float h, float r, float lw, uint32_t argb);
void vg_circle(Vg *g, float cx, float cy, float r, uint32_t argb);
/* Arc of radius r from angle a0 to a1 (degrees, 0 = right, clockwise on screen), stroke width w. */
void vg_arc(Vg *g, float cx, float cy, float r, float a0, float a1, float w, uint32_t argb);

/* Text: size = font pixel height in design units, (x, y) = baseline anchor, spacing = extra advance per
 * glyph (design units). ASCII only. Returns the advance width (design units). */
float vg_text(Vg *g, int font, float size, float x, float y, int align, float spacing, uint32_t argb, const char *str);
float vg_text_width(Vg *g, int font, float size, float spacing, const char *str);

/* The glyph atlas (alpha, VG_ATLAS_W x VG_ATLAS_H) and a counter that changes whenever it was redrawn. */
const uint8_t *vg_atlas(unsigned *generation);

uint32_t vg_rgba(uint32_t rgb, float alpha);   /* 0xRRGGBB + alpha 0..1 -> 0xAARRGGBB */

#endif
