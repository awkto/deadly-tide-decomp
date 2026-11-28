/*
 * hud.h - the sharp HUDs (not in the original): Classic HD (the original's layout and colours as
 * vector shapes) and Alt (instrument gauges, split-ring crosshair, light brackets). Drawn with vg.h at
 * the window's resolution from the game's HudState, at display rate (the crosshair follows the live aim).
 *
 * Platform free.
 */
#ifndef DT_HUD_H
#define DT_HUD_H

#include "game.h"
#include "vg.h"

typedef struct {
    int             mode;        /* GAME_HUD_*; PIXEL draws only the skip hint */
    const HudState *hs;          /* NULL: no HUD this frame */
    float           aim_x, aim_y;/* crosshair, top-down 320x200 (live aim) */
    const float    *br_off;      /* per bracket dx, dy since the tick (frame pixels), NULL none */
    int             skip_hint;   /* show "ENTER  SKIP" (a cinematic is on screen) */
    const char     *toast;       /* a short notice at the top centre, NULL none */
} HudView;

void hud_draw(Vg *g, const HudView *v);

/* Settings names: "classic", "alt", "original". -1 when unknown. */
int  hud_mode_from_name(const char *s);
const char *hud_mode_name(int mode);

#endif
