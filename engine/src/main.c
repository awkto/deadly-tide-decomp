/*
 * main.c - Deadly Tide front end.
 *
 *   deadlytide --data DIR --level LEVEL01 [--from-seg N] [--scale 3] [--count N]
 *   deadlytide --data DIR --level LEVEL01 --from-seg 5 --dump-frames OUTDIR [--count N] [--every K]
 *   deadlytide --data DIR --file LEVEL01.L96 --segment N        (one segment, legacy)
 *
 * The first form plays the scene chain from segment N (video paced to the audio
 * clock; Esc = the game's skip key, Q = quit). The second is headless (no window,
 * no audio) and writes composited frames as PPM files. See usage() for options.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "chain.h"
#include "smooth.h"
#include "hud.h"
#include "upscale.h"
#include "vg.h"
#include "game.h"
#include "input.h"
#include "l96.h"
#include "menu.h"
#include "platform.h"
#include "save.h"
#ifndef __EMSCRIPTEN__
#include "packgen.h"
#endif

/* ---- Combat options --------------------------------------------------------
 * --difficulty takes the registry value DifficultyLevel (COMBAT_SPEC §11): 1 (default) -> index 0
 * "normal", 2 -> index 2 "hard", anything else (0) -> index 1 "easy". */
typedef struct {
    int off, bot, idle, spray, god, demo, difficulty, max_deaths, verbose;
} CombatOpts;

static CombatOpts g_cx = { 0, 0, 0, 0, 0, 0, 1, 0, 0 };

/* Launcher settings (native menu): UseJoystick (-1 = no menu: a joystick, if present, is used) and
 * FlipControl. */
static int g_use_joy = -1, g_flip;
static int g_live_aim;        /* the human aim (input_mouse) drives the game: the crosshair may follow it live */
static int g_hud = -1;        /* --hud / dt_set_hud: GAME_HUD_*, -1 = default (Classic HD windowed, pixel headless) */
static int g_hud_on;          /* the HUD mode of the running game */
static SaveData *g_hud_save;  /* the pilot whose Hud setting applies (F6 stores it) */
static double g_scene_t;      /* fraction of a tick the scene on screen is past its tick (in-betweens), 0 = the tick */
static const char *g_toast;   /* a short notice drawn by the HUD (F6), until g_toast_ms */
static uint64_t g_toast_ms;
static int g_skip_req;        /* the web page's Skip button (dt_skip) */
static int g_can_skip;        /* a cinematic is on screen (chain_can_skip), for the page's Skip button */
static int g_smooth_src_req, g_hud_req;   /* web page settings changed (value + 1), applied by play_tick */
static int g_smooth_src = 1;  /* smooth video source: 0 pre-rendered (STEM.S60), 1 motion pack rebuilt on the CPU, 2 motion
                               * pack warped on the GPU (STEM.M60; both fall back to S60) */
/* GPU in-between for the next present_game (plat_present_warp) */
static struct { const uint32_t *f0, *f1; unsigned gen; float mesh[7 * MOTION_MW * MOTION_MH]; uint32_t layer[CHAIN_W * CHAIN_H]; int on; } g_warp;
static int g_smooth = 1;      /* display-rate frames between ticks (--no-smooth / dt_set_smooth turn it off) */
static int g_filter_cli = -1; /* --filter / dt_set_filter: -1 = from the pilot's GRAPHIC QUALITY, else PLAT_FILTER_* */

static int difficulty_index(int reg) { return reg == 1 ? 0 : reg == 2 ? 2 : 1; }

/* Windowed input: absolute mouse mapped onto the 320x200 frame; left = fire, right = alt,
 * middle = ACT; Space = ACT request. A joystick, if present, overrides the mouse position. */
static void aim_read(InputState *io);
static void input_mouse(void *ud, const Game *g, const FgBlock *objs, InputState *io)
{
    (void)ud; (void)g; (void)objs;
    aim_read(io);
    /* A click shorter than a tick (66 ms) can fall between two polls: count it as held. Presses older
     * than a tick and a bit (a click during a film, on a menu or to resume) are dropped. */
    io->buttons |= plat_take_presses(100);
    if (plat_act_requested()) io->act = 1;
}

/* The aim as the devices report it right now (mouse, joystick or gamepad). Shared by the 15 Hz
 * input poll (input_mouse) and the display-rate crosshair redraw, which only looks. */
static void aim_read(InputState *io)
{
    int x, y; uint32_t b;
    if (plat_mouse(&x, &y, &b)) { io->x = x; io->y = g_flip ? CHAIN_H - 1 - y : y; io->buttons = b; }
    if (plat_ctrl_held()) io->buttons |= IN_CTRL;
    if (g_use_joy != 0 && plat_joystick(&x, &y, &b)) {
        /* Flight-style default (§3.1): push forward -> crosshair goes down; FlipControl inverts Y. */
        io->x = (x + 32768) * CHAIN_W / 65536;
        io->y = (y + 32768) * CHAIN_H / 65536;
        if (!g_flip) io->y = CHAIN_H - 1 - io->y;
        io->buttons |= b;
    }
    if (plat_gamepad(&x, &y, &b)) {
        /* Gamepad: like the original joystick the stick maps ABSOLUTELY onto the frame (§3.1: no
         * rate, centre = middle of the screen), with a deadzone. Unlike the original's flight-style
         * default, up is up; FlipControl restores the flight-style inversion. */
        io->x = (x + 32768) * CHAIN_W / 65536;
        io->y = (y + 32768) * CHAIN_H / 65536;
        if (g_flip) io->y = CHAIN_H - 1 - io->y;
        io->buttons = (io->buttons & IN_CTRL) | b;
    }
}

/* DirectSound volume (hundredths of a dB) and pan -> linear 0..256 gain and -256..256 balance. */
static int db100_to_lin(int db) { double v = 256.0; for (int i = 0; i < -db / 100 && i < 100; i++) v *= 0.891251; return (int)v; }

static void sfx_out(void *ud, const uint8_t *pcm, size_t n, int vol, int pan)
{
    (void)ud;
    int p = pan > 0 ? 256 - db100_to_lin(-pan) : pan < 0 ? db100_to_lin(pan) - 256 : 0;
    plat_sfx_play(pcm, n, db100_to_lin(vol), p);
}

static Game *combat_new(int windowed)
{
    if (g_cx.off) return NULL;
    GameOpts go = { 0 };
    go.difficulty = difficulty_index(g_cx.difficulty);
    go.god = g_cx.god;
    go.verbose = g_cx.verbose;
    go.hud = g_hud >= 0 ? g_hud : !windowed ? GAME_HUD_PIXEL : g_hud_save ? g_hud_save->hud : GAME_HUD_CLASSIC;
    g_hud_on = go.hud;
    g_live_aim = 0;
    if (g_cx.idle) go.input = input_idle;
    else if (g_cx.spray) go.input = input_spray;
    else if (g_cx.bot || !windowed) go.input = input_bot;    /* headless default: the bot */
    else { go.input = input_mouse; g_live_aim = 1; }
    if (windowed) go.sfx = sfx_out;
    Game *g = game_new(&go);
    if (!g) fprintf(stderr, "out of memory\n");
    return g;
}

/* ---- Player ---------------------------------------------------------------
 * The scene chain (chain.c) does the streaming, branching and compositing; this
 * loop only paces it against the audio clock. Structured as init / update /
 * finish so it can later become an Emscripten main-loop callback. */

static const char *g_look_script;   /* --look-script: scripted free-look camera */
static const char *g_stop_level;    /* --stop-level: end the run when the chain enters this file */
static long g_demo_loops;           /* --demo-loops: headless stop after N attract passes (0 = never) */

/* --keys "F5@300,F2@900,ESC@1200": headless function-key presses at the given ticks. */
#define MAX_KEYS 64
static struct { long tick; int key; } g_keys[MAX_KEYS];
static int g_nkeys;

static int parse_keys(const char *s)
{
    while (*s && g_nkeys < MAX_KEYS) {
        int k, l = 3;
        if (!strncmp(s, "F2@", 3)) k = 2; else if (!strncmp(s, "F5@", 3)) k = 5;
        else if (!strncmp(s, "ESC@", 4)) { k = 1; l = 4; }
        else if (!strncmp(s, "SKIP@", 5)) { k = 3; l = 5; } else return -1;
        char *e;
        g_keys[g_nkeys].tick = strtol(s + l, &e, 10);
        if (e == s + l) return -1;
        g_keys[g_nkeys++].key = k;
        s = *e == ',' ? e + 1 : e;
        if (*e && *e != ',') return -1;
    }
    return 0;
}

/* Esc (the game's skip key) scripted for this tick. */
static int esc_key(long tick)
{
    for (int i = 0; i < g_nkeys; i++)
        if (g_keys[i].tick == tick && g_keys[i].key == 1) return 1;
    return 0;
}

/* F2 / F5 for this tick (windowed: the keyboard; headless: --keys). 1 = the chain jumped. */
static int fkeys(Chain *c, long tick, uint32_t plat)
{
    int j = 0;
    for (int i = 0; i < g_nkeys; i++)
        if (g_keys[i].tick == tick)
            plat |= g_keys[i].key == 1 ? 0 : g_keys[i].key == 2 ? PLAT_KEY_F2 : g_keys[i].key == 3 ? PLAT_KEY_SKIP : PLAT_KEY_F5;
    if (plat & PLAT_KEY_SKIP) j |= chain_skip_scene(c);
    if (plat & PLAT_KEY_F5) j |= chain_restart_level(c);
    if (plat & PLAT_KEY_F2) j |= chain_to_hub(c);
    return j;
}

static int stop_level_reached(const Chain *c)
{
    return g_stop_level && !strcmp(chain_level(c), g_stop_level);
}

#define AHEAD 10   /* groups read ahead of the one on screen (~3.3 s of audio) */

typedef struct {
    uint64_t audio_put;        /* bytes of audio handed to the platform since the last flush */
    uint64_t clock_base_ms;    /* audio clock origin: video time of the first frame after the last flush */
    const long *frame_no;      /* next video tick to be shown */
    int pace;
} AudioSink;

/* --av-check: A/V sync measured against the (virtual) audio device, see av_sample(). */
static int g_av_check;
static struct { long frames, flushes; double min, max, jmax; int since; } g_av;

/* Audio is emitted when a group is read. A jump (branch, skip, F2/F5) drops the ring; chain_fill then
 * calls this with pcm == NULL right before the first new group's audio: drop what is queued and restart
 * the audio clock at the video tick that group starts on (the ring is empty, so that is the next tick
 * to show). Frames and audio then stay in step exactly across jumps, with no drift. */
static void sink_audio(void *ud, const uint8_t *pcm, size_t n)
{
    AudioSink *a = ud;
    if (!a->pace) return;
    if (!pcm) {
        plat_audio_clear();
        a->audio_put = 0;
        a->clock_base_ms = (uint64_t)*a->frame_no * 1000 / L96_VIDEO_FPS;
        g_av.flushes++; g_av.since = 0;
        return;
    }
    plat_audio_queue(pcm, n);
    a->audio_put += n;
}

typedef struct {
    Chain *c;
    Game  *game;
    AudioSink sink;
    long frame_no, max_frames;
    int pace, rc, drain_ticks, ended;
    int paused, help;          /* Pause/F3/focus loss; F1 help page over the paused frame */
    unsigned pause_tick;
    int have_scene;            /* a scene layer has been shown (display-rate redraws may start) */
    Smooth *sm;                /* smooth pack reader (g_smooth), NULL when off */
    Smooth *smm;               /* motion pack reader (STEM.M60) */
    int sm_n, sm_j;            /* in-betweens ready after the shown tick, the one on screen (0 = the tick) */
    int sm_kind;               /* chain_between_kind of the shown tick (NONE when nothing to draw) */
    Smooth *sm_cur;            /* the reader that prepared the in-betweens on screen (sm or smm) */
    double sm_ph;              /* phase of the last moving redraw (0..1 of a tick) */
    int sm_tracers;            /* combat effects move until the next tick (game_draw_effects) */
    uint64_t sm_shown_ms;      /* wall time the shown tick reached the screen */
    uint64_t last_present_ms, start_ms;
} Player;

/* ---- Pause / help overlays, F4 mute, F12 screenshot (WM_KEYDOWN F1/F3/F4/F12 + WM_ACTIVATEAPP) ---- */
static int g_muted, g_unmuted_vol = 255;

static void toggle_mute(void)
{
    if (!g_muted) { g_unmuted_vol = plat_get_volume(); plat_set_volume(0); g_muted = 1; }
    else { plat_set_volume(g_unmuted_vol > 0 ? g_unmuted_vol : 255); g_muted = 0; }
    fprintf(stderr, "sound %s\n", g_muted ? "muted" : "on");
}

static void screenshot(const uint32_t *frame)
{
    char path[1100];
    for (int n = 0; n < 10000; n++) {
        snprintf(path, sizeof path, "%sdump%04d.bmp", plat_user_dir(), n);
        FILE *f = fopen(path, "rb");
        if (!f) break;
        fclose(f);
    }
    if (plat_save_bmp(frame, CHAIN_W, CHAIN_H, path) == 0) fprintf(stderr, "screenshot: %s\n", path);
    else fprintf(stderr, "screenshot failed: %s\n", path);
}

static void overlay_line(uint32_t *fb, int y, const char *s, uint32_t c, int scale)
{
    int w = (int)strlen(s) * 6 * scale - scale;
    menu_draw_text(fb, CHAIN_W, CHAIN_H, (CHAIN_W - w) / 2, y, s, c, scale);
}

static void draw_pause(const Player *p)
{
    static uint32_t fb[CHAIN_W * CHAIN_H], ov[CHAIN_W * CHAIN_H];
    const uint32_t *src = chain_frame(p->c);
    for (int i = 0; i < CHAIN_W * CHAIN_H; i++) fb[i] = (src[i] >> 1) & 0x7F7F7Fu;
    memset(ov, 0, sizeof ov);      /* the text is the UI layer; the dimmed picture is the scene */
    if (!p->help) {
        overlay_line(ov, 84, "PAUSED", 0xFFFFFFFFu, 4);
        overlay_line(ov, 124, "F1 HELP    ANY KEY RESUMES", 0xFFC0C0C0u, 1);
    } else {
        static const char *const L[] = {
            "MOUSE / STICK  AIM", "LEFT CLICK / A  FIRE", "SPACE / B / X  ACT WEAPON",
            "ENTER / Y  SKIP CINEMATIC", "F6  HUD LOOK", "F7  SMOOTH VIDEO SOURCE", "F9  RECORD GAMEPLAY", "ESC / START  ORIGINAL SKIP", "F2 / BACK  HUB", "F5  RESTART LEVEL", "PAUSE / F3  PAUSE",
            "F4  MUTE", "F11 / ALT+ENTER  FULLSCREEN", "F12  SCREENSHOT", "Q  QUIT" };
        overlay_line(ov, 8, "CONTROLS", 0xFFFFFFFFu, 2);
        for (int i = 0; i < (int)(sizeof L / sizeof *L); i++) overlay_line(ov, 28 + i * 10, L[i], 0xFFE0E0E0u, 1);
        overlay_line(ov, 184, "ANY KEY RESUMES", 0xFFC0C0C0u, 1);
    }
    plat_set_hud(NULL, 0, NULL, 0, NULL, 0);
    plat_set_hud_image(NULL, 0, 0, 0, 0, 0, 0, 0);
    plat_present_layers(fb, ov, CHAIN_W, CHAIN_H);
}

/* Present the game: the scene layer when a new picture arrived (`fresh`), the UI layer every call with
 * the crosshair at the CURRENT aim. Purely cosmetic: the game's own aim, hit tests and RNG stay on the
 * 15 Hz tick. */
static unsigned g_presents;   /* plat_present_layers calls (dt_presents() on the web) */

/* New HUDs: the level's own HUD sprites (cockpit monitor, gauges) smoothed: Scale2x twice, then drawn at
 * MON_SCALE of their size toward the nearest screen corner, filtered at the window's resolution. */
#define MON_SCALE 0.75f
static void monitor_present(const HudState *hs)
{
    static uint32_t a[4 * CHAIN_W * CHAIN_H], b[16 * CHAIN_W * CHAIN_H];
    static unsigned done;
    if (!hs || !hs->mon_valid) { plat_set_hud_image(NULL, 0, 0, 0, 0, 0, 0, 0); return; }
    int x0 = hs->mon_x0, y0 = hs->mon_y0, w = hs->mon_x1 - x0, h = hs->mon_y1 - y0;
    if (done != hs->mon_gen) {
        upscale_scale2x(hs->mon + y0 * CHAIN_W + x0, w, h, CHAIN_W, a);
        upscale_scale2x(a, 2 * w, 2 * h, 2 * w, b);
        done = hs->mon_gen;
    }
    float ax = x0 + w / 2 < CHAIN_W / 2 ? 0.0f : (float)CHAIN_W, ay = y0 + h / 2 < CHAIN_H / 2 ? 0.0f : (float)CHAIN_H;
    float fx0 = ax + ((float)x0 - ax) * MON_SCALE, fy0 = ay + ((float)y0 - ay) * MON_SCALE;
    plat_set_hud_image(b, 4 * w, 4 * h, hs->mon_gen, fx0, fy0, (float)w * MON_SCALE, (float)h * MON_SCALE);
}
static unsigned g_between;    /* in-between scenes presented (--smooth) */
static void present_game(Player *p, int fresh, const uint32_t *scene)
{
    static uint32_t ov[CHAIN_W * CHAIN_H];
    memcpy(ov, chain_overlay(p->c), sizeof ov);
    int hx = 0, hy = 0;
    if (p->game) {
        GameState gs;
        game_fill_state(p->game, &gs);
        int x = gs.xhair_x, y = gs.xhair_y;
        if (g_live_aim) {
            InputState in;
            memset(&in, 0, sizeof in);
            in.x = x; in.y = y;
            aim_read(&in);
            x = in.x; y = in.y;
        }
        game_draw_crosshair_at(p->game, ov, x, y);
        hx = x; hy = y;
    }
    const uint32_t *sc = scene ? scene : fresh ? chain_scene(p->c) : NULL;
    /* the sharp HUD (Classic HD / Alt) and the skip hint, at the window's resolution */
    static Vg vg;
    vg_begin(&vg, plat_hud_scale());
    HudView hv;
    memset(&hv, 0, sizeof hv);
    hv.mode = g_hud_on;
    hv.hs = p->game && g_hud_on != GAME_HUD_PIXEL ? game_hud(p->game) : NULL;
    hv.aim_x = (float)hx; hv.aim_y = (float)hy;
    hv.skip_hint = g_can_skip && !g_cx.demo && !plat_recording();
    static float br_off[2 * HUD_MAX_BRACKETS];
    if (fresh && !scene) g_scene_t = 0;
    if (hv.hs && hv.hs->n_br && g_scene_t > 0) {   /* brackets follow their enemy into the in-between */
        for (int i = 0; i < hv.hs->n_br; i++)
            chain_between_offset(p->c, hv.hs->br[i].actor, g_scene_t, &br_off[2 * i], &br_off[2 * i + 1]);
        hv.br_off = br_off;
    }
    hv.toast = g_toast && plat_time_ms() < g_toast_ms ? g_toast : NULL;
    hud_draw(&vg, &hv);
    monitor_present(hv.hs);
    unsigned gen;
    const uint8_t *atlas = vg_atlas(&gen);
    plat_set_hud(vg.v, vg.nv, vg.ix, vg.ni, atlas, gen);
    if (g_warp.on) {
        g_warp.on = 0;
        plat_present_warp(g_warp.f0, g_warp.f1, g_warp.gen, g_warp.mesh, MOTION_MW, MOTION_MH, g_warp.layer, ov, CHAIN_W, CHAIN_H);
    } else plat_present_layers(sc, ov, CHAIN_W, CHAIN_H);
    p->have_scene = 1;
    p->last_present_ms = plat_time_ms();
    g_presents++;
}

/* The scene to show a fraction t (0..1) of a tick after the shown one (--smooth): the in-between
 * (kind VIDEO: background bg at fraction tb), else the tick's scene, with the combat effects drawn at t
 * (game_draw_effects: ACT, tracers, enemy shots, tint, shake). NULL: show the tick's scene as it is. */
static const uint32_t *scene_at(Player *p, double tb, const uint32_t *bg, double t)
{
    static uint32_t buf[CHAIN_W * CHAIN_H];
    const uint32_t *base = p->game ? game_scene_base(p->game) : NULL;
    int between = p->sm_kind != CHAIN_BETWEEN_NONE && (tb > 0 || p->sm_kind == CHAIN_BETWEEN_FREELOOK) &&
                  chain_draw_between(p->c, tb, bg, buf);
    g_scene_t = between ? tb : 0;
    if (!between) {
        if (!base || !game_effects_active(p->game)) return NULL;
        memcpy(buf, base, sizeof buf);
    }
    if (base) game_draw_effects(p->game, buf, t);
    return buf;
}

/* GPU motion in-between j (fraction tb, effects at ph): the sprite / combat layer on the CPU, the video as
 * two warped meshes (plat_present_warp). */
static int gpu_between(Player *p, double tb, int j, double ph)
{
    MotionVert *mv = (MotionVert *)(void *)g_warp.mesh;
    if (!smooth_motion_mesh(p->sm_cur, j, mv, &g_warp.f0, &g_warp.f1)) return 0;
    if (!chain_between_layer(p->c, tb, g_warp.f0, g_warp.layer)) return 0;
    if (p->game) game_draw_effects(p->game, g_warp.layer, ph);
    for (int q = 0; q < CHAIN_W * CHAIN_H; q++)
        g_warp.layer[q] = ((g_warp.layer[q] ^ g_warp.f0[q]) & 0xFFFFFFu) ? g_warp.layer[q] | 0xFF000000u : 0;   /* untouched: see the video */
    g_warp.gen = (unsigned)p->frame_no;
    g_warp.on = 1;
    g_scene_t = tb;
    return 1;
}

static void set_paused(Player *p, int on)
{
    p->paused = on; p->help = 0; p->pause_tick = 0;
    plat_audio_pause(on);
    if (on) { draw_pause(p); fprintf(stderr, "paused\n"); }
    else {
        if (p->have_scene) present_game(p, 1, NULL);
        fprintf(stderr, "resumed\n");
    }
}

static int play_init(Player *p, const ChainOpts *co, int scale, long max_frames, int pace)
{
    memset(p, 0, sizeof *p);
    ChainOpts o = *co;
    g_hud_save = co->save;
    p->game = o.game = combat_new(1);
    p->c = chain_open(&o);
    if (p->c && g_smooth && pace) chain_set_decode_ahead(p->c, g_smooth_src >= 1);
    if (p->c && g_look_script && chain_set_look_script(p->c, g_look_script) != 0) {
        fprintf(stderr, "bad --look-script %s\n", g_look_script); chain_close(p->c); p->c = NULL;
    }
    if (!p->c) { game_free(p->game); p->game = NULL; return 1; }
    if (!plat_is_up() && plat_init(CHAIN_W, CHAIN_H, scale, L96_AUDIO_RATE, "Deadly Tide") != 0) {
        chain_close(p->c); p->c = NULL; game_free(p->game); p->game = NULL; return 1;
    }
    plat_show_cursor(0);   /* the game draws its own crosshair; the original hides the OS cursor */
    if (g_filter_cli >= 0) plat_set_filter(g_filter_cli);
    plat_text_input(0);
    plat_skip_requested(); plat_act_requested(); plat_any_input(); plat_take_keys();
    p->start_ms = plat_time_ms();
    if (g_smooth && pace) {
        p->sm = smooth_new(co->data_dir);   /* without a WebP decoder: free-look only */
        p->smm = smooth_new_motion(co->data_dir);
    }
    p->sink.pace = pace;
    p->sink.frame_no = &p->frame_no;
    p->pace = pace;
    p->max_frames = max_frames;
    return 0;
}

/* One iteration of the player. Returns nonzero when playback is over. */
static unsigned g_presented;   /* video frames handed to plat_present (dt_frames() on the web) */

/* For the frame just shown: where the device is in the played stream (bytes since the last flush) minus
 * where the frame belongs (its group's start plus its tick within the group, 5 ticks per 1/3 s group). */
static void av_sample(const Player *p)
{
    int gi, vf;
    chain_shown(p->c, &gi, &vf);
    double want = (gi * L96_FRAMES_PER_GROUP + vf) * 1000.0 / L96_VIDEO_FPS;
    double have = (double)(p->sink.audio_put - plat_audio_queued()) * 1000.0 / (L96_AUDIO_RATE * 2);
    double d = have - want;
    if (!g_av.frames || d < g_av.min) g_av.min = d;
    if (!g_av.frames || d > g_av.max) g_av.max = d;
    if (g_av.since++ < 30 && (d > g_av.jmax || -d > g_av.jmax)) g_av.jmax = d > 0 ? d : -d;   /* first 2 s after a jump */
    g_av.frames++;
}

static int play_tick(Player *p)
{
    Chain *c = p->c;
    if (plat_quit_requested()) return 1;
    uint32_t pk = plat_take_keys();
    if (pk & PLAT_KEY_F4) toggle_mute();
    if (pk & PLAT_KEY_F12) screenshot(chain_frame(c));
    if ((pk & PLAT_KEY_F6) && p->game) {   /* cycle the HUD: Classic HD -> Alt -> original pixel art */
        int m = g_hud_on == GAME_HUD_CLASSIC ? GAME_HUD_ALT : g_hud_on == GAME_HUD_ALT ? GAME_HUD_PIXEL : GAME_HUD_CLASSIC;
        g_hud_on = m;
        game_set_hud(p->game, m);
        if (g_hud >= 0) g_hud = m;
        if (g_hud_save) { g_hud_save->hud = m; save_store(g_hud_save); }
        g_toast = m == GAME_HUD_CLASSIC ? "HUD  CLASSIC HD" : m == GAME_HUD_ALT ? "HUD  ALT" : "HUD  ORIGINAL";
        g_toast_ms = plat_time_ms() + 1500;
        fprintf(stderr, "hud: %s\n", hud_mode_name(m));
#ifdef __EMSCRIPTEN__
        char js[80];
        snprintf(js, sizeof js, "if (Module.onHudChange) Module.onHudChange(%d)", m);
        emscripten_run_script(js);
#endif
    }
    if (pk & PLAT_KEY_F9) {   /* gameplay recorder */
        plat_record_toggle();
        const char *msg = plat_record_msg();
        if (msg) { g_toast = msg; g_toast_ms = plat_time_ms() + 1500; }
    }
    if (g_smooth_src_req) {   /* the web page's video source: applied live, like F7 */
        g_smooth_src = g_smooth_src_req - 1; g_smooth_src_req = 0;
        chain_set_decode_ahead(c, g_smooth && g_smooth_src >= 1);
        fprintf(stderr, "smooth source: %s (page)\n", g_smooth_src == 2 ? "motion (gpu)" : g_smooth_src ? "motion" : "pre-rendered");
    }
    if (g_hud_req && p->game) {   /* the web page's HUD choice */
        g_hud_on = g_hud_req - 1; g_hud_req = 0;
        game_set_hud(p->game, g_hud_on);
    }
    if ((pk & PLAT_KEY_F7) && g_smooth) {   /* flip the smooth video source: motion pack <-> pre-rendered */
        g_smooth_src = (g_smooth_src + 1) % 3;
        chain_set_decode_ahead(c, g_smooth_src >= 1);
        g_toast = g_smooth_src == 2 ? "VIDEO  MOTION PACK (GPU)" : g_smooth_src ? "VIDEO  MOTION PACK (CPU)" : "VIDEO  PRE-RENDERED";
        g_toast_ms = plat_time_ms() + 1500;
        fprintf(stderr, "smooth source: %s\n", g_smooth_src == 2 ? "motion (gpu)" : g_smooth_src ? "motion" : "pre-rendered");
#ifdef __EMSCRIPTEN__
        char js2[80];
        snprintf(js2, sizeof js2, "if (Module.onSmoothSrc) Module.onSmoothSrc(%d)", g_smooth_src);
        emscripten_run_script(js2);
#endif
    }
    if (p->paused) {
        if (pk & PLAT_KEY_F1) { p->help = 1; draw_pause(p); plat_any_input(); }
        else if (plat_any_input() && !(pk & (PLAT_KEY_F4 | PLAT_KEY_F12))) set_paused(p, 0);
        else if (++p->pause_tick % 20 == 0) draw_pause(p);   /* keep the window repainted */
        plat_skip_requested(); plat_act_requested();
        return 0;
    }
    if (!g_cx.demo && !p->ended && (pk & (PLAT_KEY_PAUSE | PLAT_KEY_F1))) {
        p->help = (pk & PLAT_KEY_F1) != 0;
        set_paused(p, 1);
        p->help = (pk & PLAT_KEY_F1) != 0;
        if (p->help) draw_pause(p);
        plat_any_input(); plat_skip_requested(); plat_act_requested();
        return 0;
    }
    if (g_cx.demo && plat_any_input()) return 1;   /* any key / click ends the attract loop */
    if (plat_skip_requested() || esc_key(p->frame_no)) {
        if (chain_skip(c) == 2) return 1;
    }
    if (g_skip_req) { g_skip_req = 0; pk |= PLAT_KEY_SKIP; }
    g_can_skip = chain_can_skip(c);
    fkeys(c, p->frame_no, pk);
    if (!p->ended && chain_fill(c, AHEAD, sink_audio, &p->sink) != 0) { p->rc = 1; return 1; }
    if (p->max_frames && p->frame_no >= p->max_frames) return 1;   /* --count: stop right there */

    if (p->ended) {
        /* Chain over: flush and let the tail of the audio drain (bounded). */
        if (!p->pace) return 1;
        plat_audio_flush();
        return plat_audio_queued() == 0 || ++p->drain_ticks > 300;
    }
    /* Audio clock: bytes the device has consumed, in milliseconds. */
    uint64_t played = p->sink.audio_put - plat_audio_queued();
    uint64_t clock_ms = p->sink.clock_base_ms + played * 1000 / (L96_AUDIO_RATE * 2);

    /* Decode every tick that is due (late ones are decoded, only the newest shown). */
    int shown = 0;
    while ((!p->pace || (uint64_t)p->frame_no * 1000 / L96_VIDEO_FPS <= clock_ms) &&
           !(p->max_frames && p->frame_no >= p->max_frames)) {
        int img = 0, r = chain_step(c, &img, sink_audio, &p->sink);
        if (r < 0) { p->rc = 1; break; }
        if (r == 0) { p->ended = 1; break; }
        chain_take_jump(c);
        if (g_av_check && p->pace) av_sample(p);
        p->frame_no++;
        if (p->game && g_cx.max_deaths && game_stats(p->game)->deaths >= g_cx.max_deaths) { p->ended = 1; break; }
        if (img) shown = 1;
        if (!p->pace) break;
        if (chain_fill(c, AHEAD, sink_audio, &p->sink) != 0) { p->rc = 1; break; }
    }
    if (shown) {
        p->sm_n = 0; p->sm_j = 0; p->sm_ph = 0; p->sm_kind = CHAIN_BETWEEN_NONE;
        p->sm_tracers = g_smooth && p->pace && p->game && game_effects_active(p->game);
        present_game(p, 1, p->sm_tracers ? scene_at(p, 0, NULL, 0) : NULL); g_presented++;
        p->sm_shown_ms = plat_time_ms();
        if (p->sm && p->pace) {   /* after the present: decoding the in-betweens must not delay the tick */
            p->sm_kind = chain_between_kind(c);
            if (p->sm_kind == CHAIN_BETWEEN_VIDEO) {
                ChainVideoTick vt;
                chain_video_tick(c, &vt);
                p->sm_n = 0;
                p->sm_cur = p->sm;
                if (g_smooth_src >= 1 && p->smm) {
                    p->sm_n = smooth_prepare(p->smm, vt.stem, vt.valid, vt.seg, vt.group, vt.vf, vt.next_same, vt.video, vt.next_video);
                    if (p->sm_n) p->sm_cur = p->smm;
                }
                if (!p->sm_n)
                    p->sm_n = smooth_prepare(p->sm, vt.stem, vt.valid, vt.seg, vt.group, vt.vf, vt.next_same, vt.video, NULL);
                if (!p->sm_n) p->sm_kind = CHAIN_BETWEEN_NONE;
            }
        }
    }
    else if (p->have_scene) {
        /* display rate: the crosshair moves; with --smooth the scene moves on too, timed from when the
         * tick reached the screen (wall clock: the audio clock advances in device-buffer steps, tens of ms
         * in a browser, too coarse to place them). Video: the pack's in-betweens, each one as soon as it
         * is due. Free-look camera and the gun's tracers: a redraw every present. Crosshair-only redraws
         * keep the old rate limit. */
        double ph = (double)(plat_time_ms() - p->sm_shown_ms) * L96_VIDEO_FPS / 1000.0;
        if (ph < 0) ph = 0;
        if (ph > 1) ph = 1;
        int gate = plat_time_ms() - p->last_present_ms >= (plat_vsync() ? 2u : 15u);
        int j = 0;
        if (p->sm_kind == CHAIN_BETWEEN_VIDEO) {
            j = (int)(ph * (p->sm_n + 1));
            if (j > p->sm_n) j = p->sm_n;
        }
        int moving = p->sm_kind == CHAIN_BETWEEN_FREELOOK || p->sm_tracers;
        if (j > p->sm_j || (moving && ph > p->sm_ph && gate)) {
            double tb = p->sm_kind == CHAIN_BETWEEN_VIDEO ? (double)j / (p->sm_n + 1) : ph;
            const uint32_t *sc;
            if (g_smooth_src == 2 && j > 0 && smooth_is_motion(p->sm_cur) && p->sm_kind == CHAIN_BETWEEN_VIDEO &&
                !(p->game && game_fx_fullframe(p->game, ph)) && gpu_between(p, tb, j, ph))
                sc = g_warp.layer;              /* present_game draws the warped video under it */
            else sc = scene_at(p, tb, j > 0 ? smooth_frame(p->sm_cur, j) : NULL, ph);
            if (j > p->sm_j) p->sm_j = j;
            p->sm_ph = ph;
            if (sc) g_between++;
            present_game(p, 1, sc);
        } else if (gate) present_game(p, 0, NULL);
    }
    /* look ahead: the next motion in-between is built in the slack after this present, not when it is due */
    if (p->sm_kind == CHAIN_BETWEEN_VIDEO && g_smooth_src == 1 && smooth_is_motion(p->sm_cur) && p->sm_j < p->sm_n)
        smooth_build(p->sm_cur, p->sm_j + 1);
    return p->rc != 0;
}

static int g_keep_window;   /* native menu: the window outlives a game (menu -> game -> menu) */

static int play_finish(Player *p)
{
    fprintf(stderr, "sequence: %s\n", chain_history(p->c));
    if (g_av_check)
        fprintf(stderr, "av-check: %ld frames, %ld audio flushes (jumps), audio position minus frame time: "
                "min %.1f ms, max %.1f ms (frame = 66.7 ms), worst within 2 s of a jump %.1f ms\n",
                g_av.frames, g_av.flushes, g_av.min, g_av.max, g_av.jmax);
    if (p->have_scene) {
        double secs = (double)(plat_time_ms() - p->start_ms) / 1000.0;
        fprintf(stderr, "present: %u display presents, %u video frames in %.1f s (%.1f presents/s, %.1f video fps)\n",
                g_presents, g_presented, secs, (double)g_presents / secs, (double)g_presented / secs);
    }
    if (p->game) game_print_stats(p->game, stderr);
    if (p->sm) {
        fprintf(stderr, "smooth: %u ticks, %u smoothed, %u hash mismatches, %u without in-betweens, %u errors, "
                "%u in-between scenes shown\n",
                smooth_stat(0), smooth_stat(1), smooth_stat(2), smooth_stat(3), smooth_stat(4), g_between);
        smooth_free(p->sm); p->sm = NULL;
        smooth_free(p->smm); p->smm = NULL;
    }
    chain_close(p->c);
    game_free(p->game);
    if (!g_keep_window) plat_shutdown();
    return p->rc;
}

/* Pacing sleep: the browser build must yield to the event loop (Asyncify); native just sleeps. */
static void wait_ms(uint32_t ms)
{
#ifdef __EMSCRIPTEN__
    emscripten_sleep(ms);
#else
    plat_delay_ms(ms);
#endif
}

static int is_demo_pilot(const char *s)
{
    const char *d = "demo";
    for (; *d; d++, s++) if ((*s | 0x20) != *d) return 0;
    return *s == 0;
}

#ifndef __EMSCRIPTEN__
/* ---- 60 fps video packs: build STEM.M60 from the player's own files (packgen.h) ---------------------- */

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"   /* short stems in fixed buffers */
#endif
static const char *g_packs_data;    /* the data folder (menu_session) */

static void packs_fill(PackGen *pg, const char *data, const char *list, int backend, int jobs)
{
    memset(pg, 0, sizeof *pg);
    snprintf(pg->data_dir, sizeof pg->data_dir, "%s", data);
    pg->backend = backend; pg->jobs = jobs;
    char stems[PACKGEN_MAX_STEMS][16];
    int have[PACKGEN_MAX_STEMS];
    int n = packgen_list(data, stems, have, PACKGEN_MAX_STEMS);
    for (int i = 0; i < n; i++) {
        int want = !strcmp(list, "all") || (!strcmp(list, "missing") && !have[i]);
        if (!want) {   /* comma list of stems */
            const char *q = list;
            size_t l = strlen(stems[i]);
            while (*q) {
                if (!strncmp(q, stems[i], l) && (q[l] == ',' || q[l] == 0)) { want = 1; break; }
                q = strchr(q, ',');
                if (!q) break;
                q++;
            }
        }
        if (want) snprintf(pg->stems[pg->n_stems++], 16, "%s", stems[i]);
    }
}

static void packs_thread(void *arg) { packgen_run(arg); }

/* --make-packs LIST: build from the command line, progress on stderr. */
static int packs_cli(const char *data, const char *list, int backend, int jobs)
{
    static PackGen pg;
    packs_fill(&pg, data, list, backend, jobs);
    if (!pg.n_stems) { fprintf(stderr, "--make-packs: no matching .L96 files in %s (LIST: all, missing, or e.g. LEVEL01,LEVEL02)\n", data); return 2; }
    void *t = plat_thread_start(packs_thread, &pg);
    long last = -1;
    uint64_t t0 = plat_time_ms();
    while (t && pg.state <= PG_RUNNING) {
        long pct = pg.frames_total ? pg.frames_done * 100 / pg.frames_total : 0;
        if (pct != last) {
            fprintf(stderr, "packgen: %s (%d/%d) %ld%%  [%s]  %.0f s\n", pg.stems[pg.stem_i], pg.stem_i + 1, pg.n_stems, pct, pg.backend_name,
                    (double)(plat_time_ms() - t0) / 1000.0);
            last = pct;
        }
        plat_delay_ms(1000);
    }
    plat_thread_join(t);
    fprintf(stderr, "packgen: %d of %d file(s) built%s%s\n", pg.stems_done, pg.n_stems, pg.state == PG_DONE ? "" : ": ", pg.state == PG_DONE ? "" : pg.msg);
    return pg.state == PG_DONE ? 0 : 1;
}

/* The launcher's F8 page. Pixel font on the 640x480 launcher frame, like the launcher itself. */
static void packs_page(void)
{
    static uint32_t fb[MENU_W * MENU_H];
    static PackGen pg;
    char stems[PACKGEN_MAX_STEMS][16];
    int have[PACKGEN_MAX_STEMS], sel[PACKGEN_MAX_STEMS] = { 0 };
    int n = packgen_list(g_packs_data ? g_packs_data : ".", stems, have, PACKGEN_MAX_STEMS);
    for (int i = 0; i < n; i++) sel[i] = !have[i];
    char rife[1100];
    int rife_ok = packgen_find_rife(rife, sizeof rife) == 0;
    int cur = 0, backend = PG_AUTO;
    void *th = NULL;
    uint64_t t_start = 0;
    const uint32_t C_T = 0xFF62F0CFu, C_I = 0xFFD6E6EEu, C_D = 0xFF7F9AABu, C_A = 0xFFFFBF47u, C_E = 0xFFFF5A3Du;
    for (;;) {
        if (plat_quit_requested() && plat_close_requested()) { pg.cancel = 1; break; }
        char text[64];
        unsigned keys;
        int pressed, released, down;
        plat_take_menu_input(text, sizeof text, &keys, &pressed, &released, &down);
        int running = th && pg.state == PG_RUNNING;
        if (th && !running) { plat_thread_join(th); th = NULL; n = packgen_list(g_packs_data, stems, have, PACKGEN_MAX_STEMS); }
        if (keys & PLAT_MK_ESC) { if (running) pg.cancel = 1; else break; }
        if (!running && n) {
            if (keys & PLAT_MK_UP) cur = (cur + n - 1) % n;
            if (keys & PLAT_MK_DOWN) cur = (cur + 1) % n;
            for (const char *q = text; *q; q++) {
                if (*q == ' ') sel[cur] = !sel[cur];
                if (*q == 'a' || *q == 'A') { int all = 1; for (int i = 0; i < n; i++) all &= sel[i]; for (int i = 0; i < n; i++) sel[i] = !all; }
                if (*q == 'm' || *q == 'M') for (int i = 0; i < n; i++) sel[i] = !have[i];
                if (*q == 'g' || *q == 'G') backend = (backend + 1) % 3;
            }
            if ((keys & PLAT_MK_ENTER) && rife_ok) {
                memset(&pg, 0, sizeof pg);
                snprintf(pg.data_dir, sizeof pg.data_dir, "%s", g_packs_data);
                pg.backend = backend;
                for (int i = 0; i < n; i++) if (sel[i]) snprintf(pg.stems[pg.n_stems++], 16, "%s", stems[i]);
                if (pg.n_stems) { pg.state = PG_RUNNING; t_start = plat_time_ms(); th = plat_thread_start(packs_thread, &pg); }
            }
        }
        /* draw */
        for (int i = 0; i < MENU_W * MENU_H; i++) fb[i] = 0xFF060D14u;
        menu_draw_text(fb, MENU_W, MENU_H, 24, 20, "60 FPS VIDEO PACKS", C_T, 3);
        menu_draw_text(fb, MENU_W, MENU_H, 24, 52, "MOTION DATA FOR SMOOTH VIDEO, MADE FROM YOUR OWN GAME FILES WITH RIFE.", C_D, 1);
        menu_draw_text(fb, MENU_W, MENU_H, 24, 62, "THE GAME FINDS THEM IN THE SMOOTH FOLDER OF YOUR DATA FOLDER.", C_D, 1);
        if (!rife_ok) {
            menu_draw_text(fb, MENU_W, MENU_H, 24, 80, "RIFE NOT FOUND. PUT THE RIFE FOLDER FROM THE RELEASE ZIP", C_E, 1);
            menu_draw_text(fb, MENU_W, MENU_H, 24, 90, "NEXT TO THE GAME (OR SET DT_RIFE). SEE README.", C_E, 1);
        } else {
            char b[160];
            snprintf(b, sizeof b, "PROCESSOR: %s   (G CHANGES)", backend == PG_AUTO ? "GPU IF AVAILABLE, ELSE CPU" : backend == PG_GPU ? "GPU ONLY" : "CPU ONLY");
            menu_draw_text(fb, MENU_W, MENU_H, 24, 80, b, C_I, 1);
        }
        for (int i = 0; i < n; i++) {
            int col = i / 10, row = i % 10, x = 24 + col * 300, y = 104 + row * 18;
            char b[80];
            int busy = (running || pg.state != PG_IDLE) && pg.n_stems;
            const char *st = have[i] ? "READY" : "MISSING";
            uint32_t c = have[i] ? C_T : C_D;
            if (busy) for (int k = 0; k < pg.n_stems; k++) if (!strcmp(pg.stems[k], stems[i])) {
                if (k < pg.stems_done) { st = "BUILT"; c = C_T; }
                else if (k == pg.stem_i && running) { st = "BUILDING"; c = C_A; }
                else if (running) { st = "QUEUED"; c = C_I; }
            }
            snprintf(b, sizeof b, "%s %-8s %s", sel[i] ? "[X]" : "[ ]", stems[i], st);
            if (i == cur && !running) for (int yy = y - 3; yy < y + 11; yy++) for (int xx = x - 6; xx < x + 280; xx++) fb[yy * MENU_W + xx] = 0xFF122331u;
            menu_draw_text(fb, MENU_W, MENU_H, x, y, b, c, 1);
        }
        int py = 300;
        if (running || pg.state > PG_RUNNING) {
            char b[200];
            long pct = pg.frames_total ? pg.frames_done * 100 / pg.frames_total : 0;
            if (running) {
                snprintf(b, sizeof b, "BUILDING %s  (%d OF %d)  %ld%%", pg.stems[pg.stem_i], pg.stem_i + 1, pg.n_stems, pct);
                menu_draw_text(fb, MENU_W, MENU_H, 24, py, b, C_A, 2);
                int bw = 592, fill = (int)(bw * pct / 100);
                for (int yy = py + 22; yy < py + 30; yy++) for (int xx = 24; xx < 24 + bw; xx++) fb[yy * MENU_W + xx] = xx < 24 + fill ? C_A : 0xFF1F3A4Du;
                double el = (double)(plat_time_ms() - t_start) / 1000.0;
                snprintf(b, sizeof b, "%s   %d MIN %02d S ELAPSED   ESC CANCELS (AFTER THE RUNNING PARTS)", pg.backend_name[0] ? pg.backend_name : "STARTING", (int)el / 60, (int)el % 60);
                menu_draw_text(fb, MENU_W, MENU_H, 24, py + 38, b, C_D, 1);
            } else {
                snprintf(b, sizeof b, "%s: %d OF %d BUILT. %s", pg.state == PG_DONE ? "DONE" : pg.state == PG_CANCELLED ? "CANCELLED" : "FAILED",
                         pg.stems_done, pg.n_stems, pg.state == PG_FAILED ? pg.msg : "");
                for (char *q = b; *q; q++) if (*q >= 'a' && *q <= 'z') *q = (char)(*q - 32);
                menu_draw_text(fb, MENU_W, MENU_H, 24, py, b, pg.state == PG_DONE ? C_T : C_E, 1);
            }
        }
        menu_draw_text(fb, MENU_W, MENU_H, 24, 440, running ? "ESC  CANCEL" : "UP/DOWN  MOVE    SPACE  PICK    A  ALL    M  MISSING ONLY    ENTER  BUILD    ESC  BACK", C_D, 1);
        menu_draw_text(fb, MENU_W, MENU_H, 24, 454, "A LEVEL TAKES ABOUT 2 TO 10 MINUTES ON A GPU, 30 TO 90 ON A CPU.", C_D, 1);
        plat_present(fb, MENU_W, MENU_H);
        if (getenv("DT_TEST_PACKS_SHOT")) { plat_save_bmp(fb, MENU_W, MENU_H, getenv("DT_TEST_PACKS_SHOT")); break; }   /* TEST ONLY */
        wait_ms(30);
    }
    if (th) { pg.cancel = 1; plat_thread_join(th); }
}
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#endif

/* Run the menu until START or quit. 0 = START (res filled), 1 = quit. */
static int menu_run(Menu *m, MenuResult *res)
{
    static uint32_t fb[MENU_W * MENU_H];
    int jx, jy;
    uint32_t jb;
    plat_show_cursor(1);
    plat_text_input(1);
    menu_set_joystick_available(m, plat_joystick(&jx, &jy, &jb));
#ifndef __EMSCRIPTEN__
    if (getenv("DT_TEST_PACKS_SHOT")) { packs_page(); return 1; }   /* TEST ONLY: draw the F8 page once */
#endif
    uint64_t t0 = plat_time_ms();
    long done = 0;
    for (;;) {
        if (plat_quit_requested() && plat_close_requested()) return 1;   /* Q is typed text here */
        long due = (long)((plat_time_ms() - t0) * MENU_TICK_HZ / 1000);
        if (due - done > 6) done = due - 6;            /* after a stall: do not fast-forward */
        int redraw = 0;
        while (done < due) {
            char text[64];
            unsigned keys;
            int pressed, released, down, mx = 0, my = 0;
            uint32_t b;
            plat_take_menu_input(text, sizeof text, &keys, &pressed, &released, &down);
            plat_mouse(&mx, &my, &b);    /* picture coordinates: the last frame presented is 640x480 */
            MenuInput in = { mx, my, down, pressed, released, text[0] ? text : NULL, 0 };
            if (keys & PLAT_MK_ENTER) in.keys |= MENU_KEY_ENTER;
            if (keys & PLAT_MK_BACKSPACE) in.keys |= MENU_KEY_BACKSPACE;
            if (keys & PLAT_MK_ESC) in.keys |= MENU_KEY_ESC;
            if (keys & PLAT_MK_UP) in.keys |= MENU_KEY_UP;
            if (keys & PLAT_MK_DOWN) in.keys |= MENU_KEY_DOWN;
#ifndef __EMSCRIPTEN__
            if (keys & PLAT_MK_F8) { packs_page(); t0 = plat_time_ms(); done = 0; break; }
#endif
            *res = menu_update(m, &in);
            done++;
            redraw = 1;
            if (res->action == MENU_START) return 0;
            if (res->action == MENU_QUIT) return 1;
        }
        if (redraw) {
            menu_draw(m, fb);
#ifndef __EMSCRIPTEN__
            menu_draw_text(fb, MENU_W, MENU_H, MENU_W - 6 * 23 - 8, MENU_H - 14, "F8  60 FPS VIDEO PACKS", 0xFFB8C8D0u, 1);
#endif
            plat_present(fb, MENU_W, MENU_H);
        }
        wait_ms(4);
    }
}

/* Apply the chosen pilot's settings and set up the run. The menu has already stored them in the INI. */
static void menu_apply(const MenuResult *r, const char *path, SaveData *sv, ChainOpts *co)
{
    save_load(sv, path, r->pilot);
    save_set_current(path, sv->pilot);
    g_cx = (CombatOpts){ 0, 0, 0, 0, 0, 0, sv->difficulty, 0, 0 };
    g_use_joy = sv->use_joystick;
    g_flip = sv->flip;
    plat_set_volume(sv->volume);
    g_muted = 0;
    /* Quality I/II/III (GraphicQuality) picks a DirectDraw video mode in the original; here it picks the
     * scene filter instead: nearest / linear / smooth (--filter overrides). */
    if (g_filter_cli < 0) plat_set_filter(sv->quality);
    int demo = is_demo_pilot(sv->pilot);
    if (demo) { g_cx.demo = 1; g_cx.god = 1; g_cx.bot = 1; }
    co->level = (demo || sv->highest_level == 0) ? "LOGOS" : "LEVEL00";   /* as Game_Main */
    co->from_seg = 0;
    co->single = 0;
    co->demo = g_cx.demo;
    co->save = demo ? NULL : sv;
}

/* menu -> game -> menu until quit (or EXIT). The window is created here and closed on return. */
static int menu_session(const ChainOpts *co0, const uint8_t *exe, size_t n, const char *path, int scale, long max_frames, int pace)
{
    if (plat_init(CHAIN_W, CHAIN_H, scale, L96_AUDIO_RATE, "Deadly Tide") != 0) return 1;
    g_keep_window = 1;
#ifndef __EMSCRIPTEN__
    g_packs_data = co0->data_dir;
#endif
    int rc = 0;
    for (;;) {
        Menu *m = menu_create(exe, n, path);      /* fresh each time: the game changed the pilot's progress */
        if (!m) { fprintf(stderr, "cannot load the launcher art from DT.EXE\n"); rc = 1; break; }
        MenuResult res;
        int quit = menu_run(m, &res);
        menu_free(m);
        if (quit) break;
        static SaveData sv;
        ChainOpts co = *co0;
        menu_apply(&res, path, &sv, &co);
        Player p;
        if (play_init(&p, &co, scale, max_frames, pace) != 0) { rc = 1; break; }
        while (!play_tick(&p)) wait_ms(p.ended ? 10 : p.pace ? 2 : 1);
        plat_audio_pause(0);
        play_finish(&p);
        plat_audio_clear();
        if (plat_close_requested()) break;
    }
    g_keep_window = 0;
    plat_shutdown();
    return rc;
}

#ifndef __EMSCRIPTEN__
static int play(const ChainOpts *co, int scale, long max_frames, int pace)
{
    Player p;
    if (play_init(&p, co, scale, max_frames, pace) != 0) return 1;
    while (!play_tick(&p)) plat_delay_ms(p.ended ? 10 : p.pace ? 2 : 1);
    return play_finish(&p);
}

/* ---- First run: find the game data without --data ---------------------------------------
 * Order: remembered folder (datadir.txt in the user dir), the executable's folder, the current
 * directory; else explain and ask with a folder dialog (--choose-data forces it). */
static int dir_has_data(const char *dir)
{
    static const char *subs[] = { "", "cd1/", "cd2/", "cd3/", "cd4/" };
    static const char *names[] = { "LOGOS.L96", "LEVEL01.L96" };
    char p[1100];
    for (size_t i = 0; i < sizeof subs / sizeof *subs; i++)
        for (size_t j = 0; j < sizeof names / sizeof *names; j++) {
            snprintf(p, sizeof p, "%s/%s%s", dir, subs[i], names[j]);
            if (l96_exists(p)) return 1;
        }
    return 0;
}

static void conf_path(char *out, size_t n) { snprintf(out, n, "%sdatadir.txt", plat_user_dir()); }

static int conf_load(char *out, size_t n)
{
    char p[1100];
    conf_path(p, sizeof p);
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    size_t k = fread(out, 1, n - 1, f);
    fclose(f);
    out[k] = 0;
    while (k && (out[k - 1] == '\n' || out[k - 1] == '\r' || out[k - 1] == ' ')) out[--k] = 0;
    return k > 0;
}

static void conf_save(const char *dir)
{
    char p[1100];
    conf_path(p, sizeof p);
    FILE *f = fopen(p, "wb");
    if (!f) { fprintf(stderr, "warning: cannot remember the data folder in %s\n", p); return; }
    fprintf(f, "%s\n", dir);
    fclose(f);
}

/* Fills out with a folder that has game data; 0 = none (user quit or no dialog). */
static int resolve_data(char *out, size_t n, int force_choose, int interactive)
{
    if (!force_choose) {
        if (conf_load(out, n) && dir_has_data(out)) return 1;
        snprintf(out, n, "%s", plat_base_dir());
        if (out[0] && dir_has_data(out)) return 1;
        snprintf(out, n, ".");
        if (dir_has_data(out)) return 1;
    }
    if (!interactive) return 0;
    if (!force_choose)
        plat_message("Deadly Tide - game files needed",
            "Deadly Tide needs the game files from your original CDs.\n\n"
            "Copy all the .L96 files and DT.EXE from the 4 CDs into one folder\n"
            "(or keep the CDs as cd1, cd2, cd3 and cd4 subfolders),\n"
            "then pick that folder on the next screen.\n\n"
            "The choice is remembered for next time.");
    for (;;) {
        if (!plat_choose_folder(plat_base_dir(), out, n)) return 0;
        if (dir_has_data(out)) { conf_save(out); return 1; }
        plat_message("Deadly Tide - not the right folder",
            "No game files (LOGOS.L96 or LEVEL01.L96) were found in that folder\n"
            "or its cd1..cd4 subfolders.\n\n"
            "You will be asked to pick a folder again; cancel the dialog to quit.");
    }
}

/* ---- Launcher screen (native windowed build) ---------------------------------------------
 * The original DT.EXE launcher ("Pilot Control Center", docs/LAUNCHER.md) is drawn by menu.c at
 * 640x480; START applies the pilot's settings and plays the game, which returns to the menu when
 * it ends. Closing the window quits everything; so does EXIT -> YES. */

/* DT.EXE in the data dir or its cd1/ (any case); 1 = found. */
static int find_dt_exe(const char *data, char *out, size_t n)
{
    char sub[1100];
    if (plat_find_file(data, "DT.EXE", out, n)) return 1;
    snprintf(sub, sizeof sub, "%s/cd1", data);
    if (plat_find_file(sub, "DT.EXE", out, n)) return 1;
    snprintf(sub, sizeof sub, "%s/CD1", data);
    return plat_find_file(sub, "DT.EXE", out, n);
}

static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *b = NULL;
    long l = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (l > 0 && fseek(f, 0, SEEK_SET) == 0 && (b = malloc((size_t)l)) != NULL && fread(b, 1, (size_t)l, f) != (size_t)l) {
        free(b); b = NULL;
    }
    fclose(f);
    *n = b ? (size_t)l : 0;
    return b;
}

/* Native launcher entry: read DT.EXE, then the shared menu session. */
static int run_menu(const ChainOpts *co0, const char *dt_exe, const char *path, int scale, long max_frames, int pace)
{
    size_t n;
    uint8_t *exe = slurp(dt_exe, &n);
    if (!exe) { fprintf(stderr, "cannot read %s\n", dt_exe); return 1; }
    int rc = menu_session(co0, exe, n, path, scale, max_frames, pace);
    free(exe);
    return rc;
}

/* ---- Headless frame dump ---------------------------------------------- */

static int write_ppm(const char *path, const uint32_t *px, int w, int h)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    fprintf(fp, "P6\n%d %d\n255\n", w, h);
    uint8_t *row = malloc((size_t)w * 3);
    if (!row) { fclose(fp); return -1; }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t v = px[(size_t)y * (size_t)w + (size_t)x];
            row[x * 3] = (uint8_t)(v >> 16); row[x * 3 + 1] = (uint8_t)(v >> 8); row[x * 3 + 2] = (uint8_t)v;
        }
        fwrite(row, 3, (size_t)w, fp);
    }
    free(row);
    return fclose(fp);
}

/* Headless: run the chain without a window or audio. With an output dir, every
 * `every`-th tick that has a picture is written as frame_NNNNNN.ppm (NNNNNN = tick). */
static int run_headless(const ChainOpts *co0, const char *outdir, long max_frames, int every)
{
    ChainOpts o = *co0;
    const ChainOpts *co = &o;
    Game *game = o.game = combat_new(0);
    if (!g_cx.off && !game) return 1;
    Chain *c = chain_open(co);
    if (c && g_look_script && chain_set_look_script(c, g_look_script) != 0) {
        fprintf(stderr, "bad --look-script %s\n", g_look_script); chain_close(c); game_free(game); return 2;
    }
    if (!c) { game_free(game); return 1; }
    long tick = 0, written = 0;
    int rc = 0;
    while (!(max_frames && tick >= max_frames)) {
        fkeys(c, tick, 0);
        if (esc_key(tick)) chain_skip(c);
        int img = 0, r = chain_step(c, &img, NULL, NULL);
        if (r < 0) { rc = 1; break; }
        if (r == 0) break;
        chain_take_jump(c);
        if (game && g_cx.max_deaths && game_stats(game)->deaths >= g_cx.max_deaths) {
            fprintf(stderr, "stopping after %d deaths\n", g_cx.max_deaths);
            tick++;
            break;
        }
        if (stop_level_reached(c)) { fprintf(stderr, "reached %s, stopping\n", g_stop_level); tick++; break; }
        if (g_demo_loops && chain_demo_loops(c) >= g_demo_loops && !strcmp(chain_level(c), "LOGOS")) {
            fprintf(stderr, "demo: %d attract loop(s) done\n", chain_demo_loops(c));
            tick++;
            break;
        }
        if (outdir && tick % every == 0) {
            char path[1024];
            snprintf(path, sizeof path, "%s/frame_%06ld.ppm", outdir, tick);
            if (write_ppm(path, chain_frame(c), CHAIN_W, CHAIN_H) != 0) {
                fprintf(stderr, "cannot write %s\n", path); rc = 1; break;
            }
            written++;
        }
        tick++;
    }
    fprintf(stderr, "ticks %ld, wrote %ld frames\n", tick, written);
    printf("sequence: %s\n", chain_history(c));
    if (game) game_print_stats(game, stdout);
    chain_close(c);
    game_free(game);
    return rc;
}

/* ---- CLI ---------------------------------------------------------------- */

static void usage(void)
{
    fprintf(stderr,
        "usage: deadlytide [--data DIR] --level LEVEL01 [--from-seg N] [options]   play the scene chain\n"
        "       deadlytide --data DIR --file NAME.L96 --segment N [options]      play one segment\n"
        "options:\n"
        "  --menu             show the launcher screen (needs DT.EXE in DIR or DIR/cd1); default when no\n"
        "                     --level/--file/--demo and DT.EXE is found\n"
        "  --no-menu          never show the launcher screen\n"
        "  --choose-data      pick the game folder with a dialog (remembered for later runs); without --data\n"
        "                     the folder is the remembered one, else the exe's folder, else the current dir\n"
        "  --scale S          window scale (default 3)\n"
        "  --count N          stop after N ticks (1/15 s each)\n"
        "  --hud H            HUD look: classic (sharp, the original layout; default), alt (instrument\n"
        "                     gauges), original (the 1996 pixel HUD; default headless)\n"
        "  --make-packs LIST  build 60 fps motion packs from your files and exit: all, missing, or e.g.\n"
        "                     LEVEL01,LEVEL02 (needs the rife folder next to the game; also F8 in the\n"
        "                     launcher). --packs-on auto|gpu|cpu (default auto), --jobs N (CPU processes)\n"
        "  --no-smooth        only draw the 15 Hz ticks. By default frames are drawn between them: the\n"
        "                     free-look camera, sprites, shots and effects move at display rate, and video\n"
        "                     too where a motion pack (STEM.M60 in the data folder or smooth/) is found\n"
        "  --dump-frames DIR  headless: write composited frames as PPM\n"
        "  --every N          with --dump-frames: write every Nth tick only\n"
        "  --headless         run the chain with no window, audio or output (prints the sequence)\n"
        "  --av-check         headless build: paced run against a simulated audio device, reports the A/V offset\n"
        "  --no-pace          windowed: run as fast as possible, no audio\n"
        "  --one-level        stop when the chain leaves the starting file\n"
        "  --chain            with --file: follow the scene graph after the segment\n"
        "  --seed N           branch PRNG seed (default 1)\n"
        "  --verbose          print each segment as it starts\n"
        "  --auto-look        look-choice segments take their first window without a pick\n"
        "  --save FILE        progress file (default <user dir>/dt_save.ini; \"none\" = in memory)\n"
        "  --pilot NAME       pilot (save section, the registry's CurrentPlayer), default Player\n"
        "  --highest N        set the pilot's HighestLevel (hub lock) before starting\n"
        "  --save-point N     set the pilot's SavePoint before starting\n"
        "  --hub-between-levels  a finished level returns to the hub (default: next level, as the original)\n"
        "  --stop-level STEM  stop when the chain enters file STEM (e.g. LEVEL02)\n"
        "  --keys LIST        headless key presses, e.g. \"F5@300,F2@900,SKIP@40,ESC@60\" (ticks)\n"
        "  --demo             attract mode: start at LOGOS, bot + god, loop LEVEL01 back to LOGOS\n"
        "                     (windowed: any key or click quits; headless: see --demo-loops)\n"
        "  --demo-loops N     headless demo: stop after N passes back to LOGOS (default 1)\n"
        "  --filter F         scene filter: nearest | linear | smooth (default smooth; the launcher's\n"
        "                     GRAPHIC QUALITY I/II/III picks nearest/linear/smooth unless this is given)\n"
        "  --fullscreen       start in borderless fullscreen (F11 / Alt+Enter toggle)\n"
        "combat:\n"
        "  --bot              aimbot input (default when headless)\n"
        "  --idle             never fire\n"
        "  --spray            hold fire at the screen centre (heat lockout test)\n"
        "  --god              attract-mode regeneration: the player cannot die\n"
        "  --difficulty R     registry DifficultyLevel 0..2: 1 normal (default), 0 easy, 2 hard\n"
        "  --max-deaths N     stop after N deaths (headless default 3, 0 = never)\n"
        "  --no-combat        no gameplay layer (branches see a perfect player)\n"
        "  --combat-log       log deaths, kill branches and lockouts\n\n"
        "  --look-script S    free-look camera: \"yaw,pitch[,roll];...\" (pose per frame, last held)\n"
        "                     or \"pan[:RATE]\" (yaw += RATE units/frame; 2496 units = 360 deg)\n");
}

int main(int argc, char **argv)
{
    char data_buf[1100] = ".";
    const char *data = data_buf, *file = NULL, *level = NULL, *dump = NULL;
    int seg = 0, scale = 3, every = 1, headless = 0, pace = 1, one_level = 0, chain = 0, verbose = 0, auto_look = 0;
    int fullscreen = 0, data_given = 0, choose_data = 0;
    int menu_flag = 0;   /* 1 --menu, -1 --no-menu */
    int hub_between = 0, set_highest = -1, set_sp = -1, diff_given = 0;
    const char *save_path = NULL, *pilot = "Player";
    long count = 0, demo_loops = -1;
    const char *make_packs = NULL;
    int packs_backend = 0, packs_jobs = 0;
    unsigned long seed = 1;
    int max_deaths = -1;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int more = i + 1 < argc;
        if (!strcmp(a, "--data") && more) { snprintf(data_buf, sizeof data_buf, "%s", argv[++i]); data_given = 1; }
        else if (!strcmp(a, "--choose-data")) choose_data = 1;
        else if (!strcmp(a, "--file") && more) file = argv[++i];
        else if (!strcmp(a, "--level") && more) level = argv[++i];
        else if ((!strcmp(a, "--segment") || !strcmp(a, "--from-seg")) && more) seg = atoi(argv[++i]);
        else if (!strcmp(a, "--fullscreen")) fullscreen = 1;
        else if (!strcmp(a, "--filter") && more) {
            const char *f = argv[++i];
            g_filter_cli = !strcmp(f, "nearest") ? PLAT_FILTER_NEAREST : !strcmp(f, "linear") ? PLAT_FILTER_LINEAR
                         : !strcmp(f, "smooth") ? PLAT_FILTER_SMOOTH : -2;
            if (g_filter_cli == -2) { usage(); return 2; }
        }
        else if (!strcmp(a, "--scale") && more) scale = atoi(argv[++i]);
        else if (!strcmp(a, "--count") && more) count = atol(argv[++i]);
        else if (!strcmp(a, "--dump-frames") && more) dump = argv[++i];
        else if (!strcmp(a, "--smooth")) g_smooth = 1;
        else if (!strcmp(a, "--no-smooth")) g_smooth = 0;
        else if (!strcmp(a, "--make-packs") && more) make_packs = argv[++i];
        else if (!strcmp(a, "--packs-on") && more) {
            const char *b = argv[++i];
            packs_backend = !strcmp(b, "cpu") ? 1 : !strcmp(b, "gpu") ? 2 : !strcmp(b, "auto") ? 0 : -1;
            if (packs_backend < 0) { usage(); return 2; }
        }
        else if (!strcmp(a, "--jobs") && more) packs_jobs = atoi(argv[++i]);
        else if (!strcmp(a, "--hud") && more) {
            g_hud = hud_mode_from_name(argv[++i]);
            if (g_hud < 0) { usage(); return 2; }
        }
        else if (!strcmp(a, "--every") && more) every = atoi(argv[++i]);
        else if (!strcmp(a, "--seed") && more) seed = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--menu")) menu_flag = 1;
        else if (!strcmp(a, "--no-menu")) menu_flag = -1;
        else if (!strcmp(a, "--headless")) headless = 1;
        else if (!strcmp(a, "--no-pace")) pace = 0;
        else if (!strcmp(a, "--av-check")) {
            if (plat_virtual_audio(1) != 0) { fprintf(stderr, "--av-check needs the headless (DT_HEADLESS) build\n"); return 2; }
            g_av_check = 1;
        }
        else if (!strcmp(a, "--one-level")) one_level = 1;
        else if (!strcmp(a, "--chain")) chain = 1;
        else if (!strcmp(a, "--verbose")) verbose = 1;
        else if (!strcmp(a, "--auto-look")) auto_look = 1;
        else if (!strcmp(a, "--no-auto-look")) auto_look = 0;      /* old spelling: now the default */
        else if (!strcmp(a, "--save") && more) save_path = argv[++i];
        else if (!strcmp(a, "--pilot") && more) pilot = argv[++i];
        else if (!strcmp(a, "--highest") && more) set_highest = atoi(argv[++i]);
        else if (!strcmp(a, "--save-point") && more) set_sp = atoi(argv[++i]);
        else if (!strcmp(a, "--hub-between-levels")) hub_between = 1;
        else if (!strcmp(a, "--stop-level") && more) g_stop_level = argv[++i];
        else if (!strcmp(a, "--keys") && more) { if (parse_keys(argv[++i]) != 0) { usage(); return 2; } }
        else if (!strcmp(a, "--demo")) { g_cx.demo = 1; g_cx.god = 1; g_cx.bot = 1; }
        else if (!strcmp(a, "--demo-loops") && more) demo_loops = atol(argv[++i]);
        else if (!strcmp(a, "--bot")) g_cx.bot = 1;
        else if (!strcmp(a, "--idle")) g_cx.idle = 1;
        else if (!strcmp(a, "--spray")) g_cx.spray = 1;
        else if (!strcmp(a, "--god")) g_cx.god = 1;
        else if (!strcmp(a, "--no-combat")) g_cx.off = 1;
        else if (!strcmp(a, "--combat-log")) g_cx.verbose++;
        else if (!strcmp(a, "--difficulty") && more) { g_cx.difficulty = atoi(argv[++i]); diff_given = 1; }
        else if (!strcmp(a, "--max-deaths") && more) max_deaths = atoi(argv[++i]);
        else if (!strcmp(a, "--look-script") && more) g_look_script = argv[++i];
        else { usage(); return 2; }
    }
    /* No --data: remembered folder / next to the exe / current dir / ask (windowed runs only). */
    if (!data_given) {
        int ask = !dump && !headless;
        if (!resolve_data(data_buf, sizeof data_buf, choose_data && ask, ask)) {
            if (ask) { fprintf(stderr, "no game data folder chosen; use --data DIR\n"); return 1; }
            snprintf(data_buf, sizeof data_buf, ".");
        }
    }
    if (make_packs) {
#ifndef __EMSCRIPTEN__
        return packs_cli(data, make_packs, packs_backend, packs_jobs);
#else
        return 2;
#endif
    }
    if (fullscreen) plat_set_fullscreen(1);   /* applied when the window opens */
    /* Launcher screen: windowed, no explicit level/file/demo. */
    char dt_exe[1100] = "";
    int want_menu = 0;
    if (menu_flag >= 0 && !file && !level && !g_cx.demo && !dump && !headless) {
        if (find_dt_exe(data, dt_exe, sizeof dt_exe)) want_menu = 1;
        else if (menu_flag > 0) { fprintf(stderr, "--menu: DT.EXE not found in %s or %s/cd1\n", data, data); return 1; }
        else {
            fprintf(stderr, "note: DT.EXE not found in %s (no launcher screen); starting at LOGOS\n", data);
            level = "LOGOS";
        }
    } else if (menu_flag > 0) {
        fprintf(stderr, "--menu cannot be combined with --level/--file/--demo/--headless/--dump-frames\n");
        return 2;
    }
    if (want_menu) level = "LOGOS";   /* placeholder so the checks below pass; the menu picks the start */
    if (g_cx.demo && !file && !level) level = "LOGOS";   /* the attract loop starts at the logo films */
    if ((!file && !level) || scale < 1 || every < 1) { usage(); return 2; }

    ChainOpts co;
    memset(&co, 0, sizeof co);
    co.data_dir = data;
    co.level = level ? level : file;
    co.from_seg = seg;
    co.single = !level && !chain;     /* legacy --file/--segment plays just that segment */
    co.one_level = one_level;
    co.seed = (uint32_t)seed;
    co.verbose = verbose;
    co.auto_look = auto_look;
    co.hub_between_levels = hub_between;
    co.demo = g_cx.demo;
    if (g_cx.difficulty < 0 || g_cx.difficulty > 2) { usage(); return 2; }

    /* Pilot progress (the registry values, save.h). */
    static SaveData sv;
    char path[1200];
    if (save_path && !strcmp(save_path, "none")) path[0] = 0;
    else if (save_path) snprintf(path, sizeof path, "%s", save_path);
    else snprintf(path, sizeof path, "%sdt_save.ini", plat_user_dir());
    save_load(&sv, path, pilot);
    if (diff_given) sv.difficulty = g_cx.difficulty; else g_cx.difficulty = sv.difficulty;
    if (set_highest >= 0) sv.highest_level = set_highest > 20 ? 20 : set_highest;
    if (set_sp >= 0) sv.save_point = set_sp;
    if (!co.single && !want_menu && save_store(&sv) != 0) fprintf(stderr, "warning: cannot write %s\n", sv.path);
    if (verbose || set_highest >= 0)
        fprintf(stderr, "pilot %s: HighestLevel %d SavePoint %d ACTNum %d DifficultyLevel %d (%s)\n", sv.pilot,
                sv.highest_level, sv.save_point, sv.act_num, sv.difficulty, sv.path[0] ? sv.path : "not saved");
    co.save = co.single ? NULL : &sv;
    if (g_cx.demo) co.save = NULL;   /* attract mode is not the pilot's progress */
    g_cx.max_deaths = max_deaths >= 0 ? max_deaths : (dump || headless) ? 3 : 0;
    g_demo_loops = g_cx.demo ? (demo_loops >= 0 ? demo_loops : (headless ? 1 : 0)) : 0;
    if (want_menu) {
        if (!co.save) return 1;
        g_cx.max_deaths = 0;
        return run_menu(&co, dt_exe, path, scale, count, pace);
    }
    if (dump || headless) return run_headless(&co, dump, count, every);
    return play(&co, scale, count, pace);
}
#endif /* !__EMSCRIPTEN__ */

#ifdef __EMSCRIPTEN__
#include "web_entry.inc"
#endif
