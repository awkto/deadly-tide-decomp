/* platform.c - SDL3 backend for platform.h. */
#include "platform.h"
#include "vg.h"
#include "upscale.h"

#include <SDL3/SDL.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
#include <stdio.h>

static SDL_Window      *g_win;
static SDL_Renderer    *g_ren;
static char             g_title[128];
static SDL_Texture     *g_tex;
static int              g_tex_w, g_tex_h;
static int              g_lw, g_lh;         /* logical presentation size currently set */
static int              g_filter = PLAT_FILTER_SMOOTH, g_vsync;
static SDL_Texture     *g_stex, *g_otex;    /* scene layer / overlay layer */
static int              g_stex_w, g_stex_h, g_stex_filter = -1, g_otex_w, g_otex_h;
static const uint32_t  *g_last_scene;
static uint32_t        *g_up, *g_up_tmp;    /* smooth upscale output / scratch */
static SDL_AudioStream *g_audio;
static SDL_AudioDeviceID g_audio_dev;
static int              g_skip, g_act, g_any_input;
static uint32_t         g_keys;
static int              g_frame_w = 320, g_frame_h = 200;
static SDL_Joystick    *g_joy;
static SDL_Gamepad     *g_pad;          /* first SDL_Gamepad (hot-plugged) */
static int              g_pad_active;   /* the pad has taken over from the mouse (until it moves) */
static int              g_pad_btn_prev; /* A, for the menu click edges */
static int              g_warp_pending; /* mouse-motion events caused by our own warps */
static int              g_menu_mode;    /* plat_text_input(1): the launcher screen is up */
static int              g_fullscreen;
static float            g_cur_x, g_cur_y;   /* menu cursor in picture coordinates */
#define PAD_DEAD 6500   /* ~20% of the stick range */
static int              g_closed, g_vol = 255;
static char             g_text[64];
static unsigned         g_mkeys;
static int              g_mpress, g_mrel, g_mdown;
static uint64_t         g_btn_at[3];    /* plat_time_ms of the last left / right / middle press (plat_take_presses) */

/* SFX mixer: a second stream on the same device, filled on demand from a few voices. */
#define N_VOICES 16
typedef struct { uint8_t *buf; size_t cap, n, pos; int gl, gr; } Voice;
static SDL_AudioStream *g_sfx;
static Voice            g_voice[N_VOICES];

static void SDLCALL sfx_fill(void *ud, SDL_AudioStream *s, int additional, int total)
{
    (void)ud; (void)total;
    int16_t buf[512 * 2];
    int frames = additional / 4;
    while (frames > 0) {
        int k = frames > 512 ? 512 : frames;
        for (int i = 0; i < k; i++) {
            int l = 0, r = 0;
            for (int v = 0; v < N_VOICES; v++) {
                Voice *vc = &g_voice[v];
                if (vc->pos >= vc->n) continue;
                int smp = ((int)vc->buf[vc->pos++] - 128) << 8;
                l += smp * vc->gl / 256; r += smp * vc->gr / 256;
            }
            buf[2 * i]     = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
            buf[2 * i + 1] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
        }
        SDL_PutAudioStreamData(s, buf, k * 4);
        frames -= k;
    }
}

#ifndef __EMSCRIPTEN__
#include "record_sdl.c"
#else
static void rec_frame(void) {}
#endif

/* Open the first connected gamepad if none is open. */
static void pad_open_first(void)
{
    if (g_pad) return;
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    if (ids && n > 0) g_pad = SDL_OpenGamepad(ids[0]);
    SDL_free(ids);
}

/* TEST ONLY: DT_TEST_VPAD=1 attaches a virtual gamepad and drives a scripted stick/button
 * sequence from plat_quit_requested() (used to verify the gamepad path without hardware). */
static SDL_Joystick *g_vpad;
static void test_vpad_attach(void)
{
    if (!SDL_getenv("DT_TEST_VPAD")) return;
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
    d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    d.name = "DT test pad";
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    if (id) g_vpad = SDL_OpenJoystick(id);
}
static void test_vpad_script(void)
{
    if (!g_vpad) return;
    static uint64_t t0;
    if (!t0) t0 = SDL_GetTicks();
    unsigned s = (unsigned)((SDL_GetTicks() - t0) / 1000);   /* seconds since first poll */
    int lx = 0, ly = 0, a = 0, rt = -32768, b = 0;   /* triggers rest at the axis minimum */
    if (s >= 2 && s < 4) lx = 32767;                         /* stick right */
    if (s >= 4 && s < 6) { lx = -32768; ly = -32768; a = s == 5; }   /* up-left, A fires */
    if (s >= 6 && s < 8) { lx = 32767; ly = 32767; rt = 32767; }     /* down-right, RT fires */
    if (s >= 8 && s < 10) b = 1;                             /* B = ACT */
    SDL_SetJoystickVirtualAxis(g_vpad, SDL_GAMEPAD_AXIS_LEFTX, (Sint16)lx);
    SDL_SetJoystickVirtualAxis(g_vpad, SDL_GAMEPAD_AXIS_LEFTY, (Sint16)ly);
    SDL_SetJoystickVirtualAxis(g_vpad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, (Sint16)rt);
    SDL_SetJoystickVirtualAxis(g_vpad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, (Sint16)-32768);
    SDL_SetJoystickVirtualButton(g_vpad, SDL_GAMEPAD_BUTTON_SOUTH, a != 0);
    SDL_SetJoystickVirtualButton(g_vpad, SDL_GAMEPAD_BUTTON_EAST, b != 0);
    if (s == 11) SDL_SetJoystickVirtualButton(g_vpad, SDL_GAMEPAD_BUTTON_START, true);
}

int plat_init(int w, int h, int scale, int audio_rate, const char *title)
{
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return -1;
    }
    SDL_snprintf(g_title, sizeof g_title, "%s", title ? title : "");
    if (!SDL_CreateWindowAndRenderer(title, w * scale, h * scale, SDL_WINDOW_RESIZABLE, &g_win, &g_ren)) {
        fprintf(stderr, "window: %s\n", SDL_GetError());
        return -1;
    }
    /* Integer-scaled nearest-neighbour presentation of the logical frame. */
    SDL_SetRenderLogicalPresentation(g_ren, w, h, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    g_lw = w; g_lh = h;
#ifndef __EMSCRIPTEN__
    g_vsync = SDL_SetRenderVSync(g_ren, 1) ? 1 : 0;   /* the web loop paces itself (emscripten_sleep) */
#endif
    if (g_fullscreen) SDL_SetWindowFullscreen(g_win, true);
    SDL_HideCursor();   /* the game draws its own crosshair; the original hides the OS cursor */

    /* One logical device with two bound streams: the video soundtrack (U8 stereo) and the SFX
     * mixer (S16 stereo). A device opened by SDL_OpenAudioDeviceStream refuses extra bindings. */
    SDL_AudioSpec spec = { SDL_AUDIO_U8, 2, audio_rate };
    g_audio_dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, NULL);
    g_audio = g_audio_dev ? SDL_CreateAudioStream(&spec, NULL) : NULL;
    if (!g_audio || !SDL_BindAudioStream(g_audio_dev, g_audio)) {
        fprintf(stderr, "audio: %s\n", SDL_GetError());
        return -1;
    }
    SDL_AudioSpec sspec = { SDL_AUDIO_S16, 2, audio_rate };
    g_sfx = SDL_CreateAudioStream(&sspec, NULL);
    if (!g_sfx || !SDL_BindAudioStream(g_audio_dev, g_sfx) ||
        !SDL_SetAudioStreamGetCallback(g_sfx, sfx_fill, NULL)) {
        fprintf(stderr, "sfx: %s (continuing without sound effects)\n", SDL_GetError());
        if (g_sfx) SDL_DestroyAudioStream(g_sfx);
        g_sfx = NULL;
    }
    SDL_ResumeAudioDevice(g_audio_dev);
    plat_set_volume(g_vol);
    g_frame_w = w; g_frame_h = h;

    if (SDL_InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD)) {
        int n = 0;
        SDL_JoystickID *ids = SDL_GetJoysticks(&n);
        for (int i = 0; ids && i < n && !g_joy; i++)      /* gamepads go through SDL_Gamepad */
            if (!SDL_IsGamepad(ids[i])) g_joy = SDL_OpenJoystick(ids[i]);
        SDL_free(ids);
        pad_open_first();
        test_vpad_attach();
    }
    return 0;
}

void plat_shutdown(void)
{
#ifndef __EMSCRIPTEN__
    rec_stop();
#endif
    if (g_sfx) SDL_DestroyAudioStream(g_sfx);
    g_sfx = NULL;
    for (int i = 0; i < N_VOICES; i++) { SDL_free(g_voice[i].buf); g_voice[i] = (Voice){ 0 }; }
    if (g_joy) SDL_CloseJoystick(g_joy);
    g_joy = NULL;
    if (g_pad) SDL_CloseGamepad(g_pad);
    g_pad = NULL;
    if (g_vpad) SDL_CloseJoystick(g_vpad);
    g_vpad = NULL;
    if (g_audio) SDL_DestroyAudioStream(g_audio);
    if (g_audio_dev) SDL_CloseAudioDevice(g_audio_dev);
    g_audio_dev = 0;
    if (g_tex) SDL_DestroyTexture(g_tex);
    if (g_stex) SDL_DestroyTexture(g_stex);
    if (g_otex) SDL_DestroyTexture(g_otex);
    g_stex = g_otex = NULL; g_stex_filter = -1; g_stex_w = g_stex_h = g_otex_w = g_otex_h = g_lw = g_lh = 0;
    SDL_free(g_up); SDL_free(g_up_tmp);
    g_up = g_up_tmp = NULL;
    if (g_ren) SDL_DestroyRenderer(g_ren);
    if (g_win) SDL_DestroyWindow(g_win);
    g_audio = NULL; g_tex = NULL; g_ren = NULL; g_win = NULL;
    SDL_Quit();
}

/* Letterbox the logical size w x h (and tell the web page its aspect). */
static void set_logical(int w, int h)
{
    if (w == g_lw && h == g_lh) return;
    g_lw = w; g_lh = h;
    g_frame_w = w; g_frame_h = h;
    SDL_SetRenderLogicalPresentation(g_ren, w, h, SDL_LOGICAL_PRESENTATION_LETTERBOX);
#ifdef __EMSCRIPTEN__
    {   /* tell the page the picture size (4:3 launcher vs 8:5 game) so it can fit the canvas */
        char js[96];
        snprintf(js, sizeof js, "if (Module.onFrameSize) Module.onFrameSize(%d,%d)", w, h);
        emscripten_run_script(js);
    }
#endif
}

void plat_present(const uint32_t *xrgb, int w, int h)
{
    if (!g_tex || w != g_tex_w || h != g_tex_h) {
        if (g_tex) SDL_DestroyTexture(g_tex);
        g_tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
        if (!g_tex) { fprintf(stderr, "texture: %s\n", SDL_GetError()); return; }
        SDL_SetTextureScaleMode(g_tex, SDL_SCALEMODE_NEAREST);
        g_tex_w = w; g_tex_h = h;
    }
    set_logical(w, h);
    SDL_UpdateTexture(g_tex, NULL, xrgb, w * (int)sizeof(uint32_t));
    SDL_RenderClear(g_ren);
    SDL_RenderTexture(g_ren, g_tex, NULL, NULL);
    rec_frame();
    SDL_RenderPresent(g_ren);
}

void plat_set_filter(int filter) { g_filter = filter < 0 ? 0 : filter > PLAT_FILTER_SMOOTH ? PLAT_FILTER_SMOOTH : filter; }
int  plat_vsync(void) { return g_vsync; }

/* ---- sharp HUD (vg.h geometry) ---- */
static const VgVert   *g_hv;
static const int      *g_hix;
static int             g_hnv, g_hni;
static SDL_Texture    *g_atex;
static unsigned        g_atex_gen;
static SDL_Vertex     *g_sv;
static int             g_sv_cap;

void plat_set_hud(const void *verts, int nv, const int *ix, int ni, const uint8_t *atlas, unsigned atlas_gen)
{
    g_hv = verts; g_hnv = nv; g_hix = ix; g_hni = ni;
    if (!g_ren || !atlas || (g_atex && atlas_gen == g_atex_gen)) return;
    if (!g_atex) {
        g_atex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, VG_ATLAS_W, VG_ATLAS_H);
        if (!g_atex) { fprintf(stderr, "hud atlas: %s\n", SDL_GetError()); return; }
        SDL_SetTextureBlendMode(g_atex, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(g_atex, SDL_SCALEMODE_LINEAR);
    }
    uint32_t *px = SDL_malloc((size_t)VG_ATLAS_W * VG_ATLAS_H * sizeof *px);
    if (!px) return;
    for (int i = 0; i < VG_ATLAS_W * VG_ATLAS_H; i++) px[i] = (uint32_t)atlas[i] << 24 | 0xFFFFFFu;
    SDL_UpdateTexture(g_atex, NULL, px, VG_ATLAS_W * (int)sizeof *px);
    SDL_free(px);
    g_atex_gen = atlas_gen;
}

float plat_hud_scale(void)
{
    SDL_FRect r;
    if (!g_ren || g_lw <= 0 || !SDL_GetRenderLogicalPresentationRect(g_ren, &r) || r.w <= 0) return 1.0f;
    return r.w / (float)g_lw;
}

static SDL_Texture *g_itex;
static int          g_itex_w, g_itex_h, g_img_on;
static unsigned     g_itex_gen;
static SDL_FRect    g_img_dst;

void plat_set_hud_image(const uint32_t *argb, int w, int h, unsigned gen, float x, float y, float dw, float dh)
{
    g_img_on = 0;
    if (!g_ren || !argb || w <= 0 || h <= 0) return;
    if (!g_itex || w != g_itex_w || h != g_itex_h) {
        if (g_itex) SDL_DestroyTexture(g_itex);
        g_itex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
        if (!g_itex) return;
        SDL_SetTextureBlendMode(g_itex, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(g_itex, SDL_SCALEMODE_LINEAR);
        g_itex_w = w; g_itex_h = h; g_itex_gen = gen - 1;
    }
    if (gen != g_itex_gen) { SDL_UpdateTexture(g_itex, NULL, argb, w * (int)sizeof(uint32_t)); g_itex_gen = gen; }
    g_img_dst.x = x; g_img_dst.y = y; g_img_dst.w = dw; g_img_dst.h = dh;
    g_img_on = 1;
}

static void draw_hud(void)
{
    if (g_img_on && g_itex) SDL_RenderTexture(g_ren, g_itex, NULL, &g_img_dst);
    if (!g_hnv || !g_hni || !g_atex) return;
    if (g_hnv > g_sv_cap) {
        SDL_Vertex *p = SDL_realloc(g_sv, (size_t)g_hnv * sizeof *p);
        if (!p) return;
        g_sv = p; g_sv_cap = g_hnv;
    }
    for (int i = 0; i < g_hnv; i++) {
        const VgVert *v = &g_hv[i];
        g_sv[i].position.x = v->x; g_sv[i].position.y = v->y;
        g_sv[i].color.r = (float)(v->argb >> 16 & 255) / 255.0f;
        g_sv[i].color.g = (float)(v->argb >> 8 & 255) / 255.0f;
        g_sv[i].color.b = (float)(v->argb & 255) / 255.0f;
        g_sv[i].color.a = (float)(v->argb >> 24) / 255.0f;
        g_sv[i].tex_coord.x = v->u; g_sv[i].tex_coord.y = v->v;
    }
    if (!SDL_RenderGeometry(g_ren, g_atex, g_sv, g_hnv, g_hix, g_hni)) fprintf(stderr, "hud: %s\n", SDL_GetError());
}

/* ---- GPU in-betweens (motion packs) ---- */
static SDL_Texture *g_vtex[2], *g_ltex;
static int          g_vtex_w, g_vtex_h, g_vtex_filter;
static unsigned     g_vtex_gen = ~0u;
static uint32_t    *g_vup, *g_vup_tmp;
static SDL_Vertex  *g_mv;
static int         *g_mi, g_mv_cap, g_mi_n;

static SDL_Texture *stream_tex(SDL_Texture *t, SDL_PixelFormat fmt, int w, int h, SDL_ScaleMode sm)
{
    if (t) {
        float tw, th;
        if (SDL_GetTextureSize(t, &tw, &th) && (int)tw == w && (int)th == h) { SDL_SetTextureScaleMode(t, sm); return t; }
        SDL_DestroyTexture(t);
    }
    t = SDL_CreateTexture(g_ren, fmt, SDL_TEXTUREACCESS_STREAMING, w, h);
    if (t) SDL_SetTextureScaleMode(t, sm);
    return t;
}

void plat_present_warp(const uint32_t *f0, const uint32_t *f1, unsigned gen, const float *mesh, int mw, int mh,
                       const uint32_t *layer, const uint32_t *ovl, int w, int h)
{
    if (!g_ren) return;
    int up = g_filter == PLAT_FILTER_SMOOTH, tw = up ? 2 * w : w, th = up ? 2 * h : h;
    SDL_ScaleMode sm = g_filter == PLAT_FILTER_NEAREST ? SDL_SCALEMODE_NEAREST : SDL_SCALEMODE_LINEAR;
    if (gen != g_vtex_gen || tw != g_vtex_w || th != g_vtex_h || g_filter != g_vtex_filter) {
        for (int i = 0; i < 2; i++) {
            g_vtex[i] = stream_tex(g_vtex[i], SDL_PIXELFORMAT_XRGB8888, tw, th, sm);
            if (!g_vtex[i]) return;
            SDL_SetTextureBlendMode(g_vtex[i], SDL_BLENDMODE_BLEND);
        }
        if (up && !g_vup) { g_vup = SDL_malloc((size_t)tw * th * 4); g_vup_tmp = SDL_malloc((size_t)tw * h * 4); }
        for (int i = 0; i < 2; i++) {
            const uint32_t *src = i ? f1 : f0;
            if (up && g_vup && g_vup_tmp) { upscale2x_catmull(src, w, h, g_vup, g_vup_tmp); SDL_UpdateTexture(g_vtex[i], NULL, g_vup, tw * 4); }
            else SDL_UpdateTexture(g_vtex[i], NULL, src, w * 4);
        }
        g_vtex_gen = gen; g_vtex_w = tw; g_vtex_h = th; g_vtex_filter = g_filter;
    }
    int nv = mw * mh;
    if (nv > g_mv_cap) {
        SDL_Vertex *v = SDL_realloc(g_mv, (size_t)nv * sizeof *v);
        int *ix = SDL_realloc(g_mi, (size_t)(mw - 1) * (mh - 1) * 6 * sizeof *ix);
        if (!v || !ix) return;
        g_mv = v; g_mi = ix; g_mv_cap = nv; g_mi_n = 0;
        for (int y = 0; y + 1 < mh; y++)
            for (int x = 0; x + 1 < mw; x++) {
                int a = y * mw + x;
                g_mi[g_mi_n++] = a; g_mi[g_mi_n++] = a + 1; g_mi[g_mi_n++] = a + mw + 1;
                g_mi[g_mi_n++] = a; g_mi[g_mi_n++] = a + mw + 1; g_mi[g_mi_n++] = a + mw;
            }
    }
    if (!g_ltex || g_otex_w != w) { g_ltex = stream_tex(g_ltex, SDL_PIXELFORMAT_ARGB8888, w, h, sm); if (!g_ltex) return; SDL_SetTextureBlendMode(g_ltex, SDL_BLENDMODE_BLEND); }
    SDL_SetTextureScaleMode(g_ltex, sm);
    SDL_UpdateTexture(g_ltex, NULL, layer, w * 4);
    if (!g_otex || g_otex_w != w || g_otex_h != h) {
        if (g_otex) SDL_DestroyTexture(g_otex);
        g_otex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
        if (!g_otex) return;
        SDL_SetTextureScaleMode(g_otex, SDL_SCALEMODE_NEAREST);
        SDL_SetTextureBlendMode(g_otex, SDL_BLENDMODE_BLEND);
        g_otex_w = w; g_otex_h = h;
    }
    set_logical(w, h);
    SDL_UpdateTexture(g_otex, NULL, ovl, w * 4);
    SDL_RenderClear(g_ren);
    for (int pass = 0; pass < 2; pass++) {       /* the next frame, then the tick's frame over it */
        for (int i = 0; i < nv; i++) {
            const float *m = mesh + 7 * i;
            g_mv[i].position.x = m[0]; g_mv[i].position.y = m[1];
            g_mv[i].tex_coord.x = pass ? m[2] : m[4]; g_mv[i].tex_coord.y = pass ? m[3] : m[5];
            g_mv[i].color.r = g_mv[i].color.g = g_mv[i].color.b = 1.0f;
            g_mv[i].color.a = pass ? m[6] : 1.0f;
        }
        SDL_RenderGeometry(g_ren, g_vtex[pass ? 0 : 1], g_mv, nv, g_mi, g_mi_n);
    }
    SDL_RenderTexture(g_ren, g_ltex, NULL, NULL);
    SDL_RenderTexture(g_ren, g_otex, NULL, NULL);
    draw_hud();
    rec_frame();
    SDL_RenderPresent(g_ren);
}

void plat_present_layers(const uint32_t *scene, const uint32_t *ovl, int w, int h)
{
    int sw = g_filter == PLAT_FILTER_SMOOTH ? w * 2 : w, sh = g_filter == PLAT_FILTER_SMOOTH ? h * 2 : h;
    if (!g_stex || sw != g_stex_w || sh != g_stex_h || g_filter != g_stex_filter) {
        if (g_stex) SDL_DestroyTexture(g_stex);
        g_stex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, sw, sh);
        if (!g_stex) { fprintf(stderr, "texture: %s\n", SDL_GetError()); return; }
        SDL_SetTextureScaleMode(g_stex, g_filter == PLAT_FILTER_NEAREST ? SDL_SCALEMODE_NEAREST : SDL_SCALEMODE_LINEAR);
        g_stex_w = sw; g_stex_h = sh; g_stex_filter = g_filter;
        SDL_free(g_up); SDL_free(g_up_tmp);
        g_up = g_up_tmp = NULL;
        if (g_filter == PLAT_FILTER_SMOOTH) {
            g_up = SDL_malloc((size_t)sw * (size_t)sh * sizeof(uint32_t));
            g_up_tmp = SDL_malloc((size_t)sw * (size_t)h * sizeof(uint32_t));
            if (!g_up || !g_up_tmp) { fprintf(stderr, "upscale: out of memory\n"); return; }
        }
        if (!scene) scene = g_last_scene;     /* new texture: it needs the picture again */
    }
    if (scene) g_last_scene = scene;
    if (!g_otex || g_otex_w != w || g_otex_h != h) {
        if (g_otex) SDL_DestroyTexture(g_otex);
        g_otex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
        if (!g_otex) { fprintf(stderr, "texture: %s\n", SDL_GetError()); return; }
        SDL_SetTextureScaleMode(g_otex, SDL_SCALEMODE_NEAREST);
        SDL_SetTextureBlendMode(g_otex, SDL_BLENDMODE_BLEND);
        g_otex_w = w; g_otex_h = h;
    }
    set_logical(w, h);
    if (scene) {
        if (g_filter == PLAT_FILTER_SMOOTH && g_up && g_up_tmp) {
            upscale2x_catmull(scene, w, h, g_up, g_up_tmp);
            SDL_UpdateTexture(g_stex, NULL, g_up, sw * (int)sizeof(uint32_t));
        } else {
            SDL_UpdateTexture(g_stex, NULL, scene, w * (int)sizeof(uint32_t));
        }
    }
    SDL_UpdateTexture(g_otex, NULL, ovl, w * (int)sizeof(uint32_t));
    SDL_RenderClear(g_ren);
    SDL_RenderTexture(g_ren, g_stex, NULL, NULL);
    SDL_RenderTexture(g_ren, g_otex, NULL, NULL);
    draw_hud();
    rec_frame();
    SDL_RenderPresent(g_ren);
}

int plat_quit_requested(void)
{
    SDL_Event ev;
    int quit = 0;
    int warps = g_warp_pending;     /* motion events our own SDL_WarpMouseInWindow() will cause */
    g_warp_pending = 0;
    test_vpad_script();
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_EVENT_MOUSE_MOTION) {
            if (warps > 0) warps--; else g_pad_active = 0;     /* the mouse takes back over */
        }
        if (ev.type == SDL_EVENT_GAMEPAD_ADDED) pad_open_first();
        if (ev.type == SDL_EVENT_GAMEPAD_REMOVED && g_pad && SDL_GetGamepadID(g_pad) == ev.gdevice.which) {
            SDL_CloseGamepad(g_pad);
            g_pad = NULL; g_pad_active = 0;
            pad_open_first();
        }
        if (g_pad && ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && ev.gbutton.which == SDL_GetGamepadID(g_pad)) {
            g_pad_active = 1; g_any_input = 1;
            if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_START) g_skip = 1;
            if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_BACK) g_keys |= PLAT_KEY_F2;
            if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_NORTH) g_keys |= PLAT_KEY_SKIP;
            if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_UP) g_mkeys |= PLAT_MK_UP;
            if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_DPAD_DOWN) g_mkeys |= PLAT_MK_DOWN;
        }
        if (g_pad && ev.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && ev.gaxis.which == SDL_GetGamepadID(g_pad) &&
            (ev.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || ev.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) &&
            (ev.gaxis.value > PAD_DEAD || ev.gaxis.value < -PAD_DEAD))
            g_pad_active = 1;
        if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat &&
            (ev.key.key == SDLK_F11 || ((ev.key.key == SDLK_RETURN || ev.key.key == SDLK_KP_ENTER) && (ev.key.mod & SDL_KMOD_ALT)))) {
            plat_set_fullscreen(!g_fullscreen);
            continue;               /* not a menu Enter / any-key */
        }
        if (ev.type == SDL_EVENT_QUIT) { quit = 1; g_closed = 1; }
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_Q && !(g_win && SDL_TextInputActive(g_win)))
            quit = 1;
        if (ev.type == SDL_EVENT_TEXT_INPUT) SDL_strlcat(g_text, ev.text.text, sizeof g_text);
        if (ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat) {
            if (ev.key.key == SDLK_RETURN || ev.key.key == SDLK_KP_ENTER) g_mkeys |= PLAT_MK_ENTER;
            if (ev.key.key == SDLK_ESCAPE) g_mkeys |= PLAT_MK_ESC;
            if (ev.key.key == SDLK_UP) g_mkeys |= PLAT_MK_UP;
            if (ev.key.key == SDLK_DOWN) g_mkeys |= PLAT_MK_DOWN;
            if (ev.key.key == SDLK_F8) g_mkeys |= PLAT_MK_F8;
        }
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_BACKSPACE) g_mkeys |= PLAT_MK_BACKSPACE; /* repeats too */
        if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev.button.button == SDL_BUTTON_LEFT) { g_mpress = 1; g_mdown = 1; }
        if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            int i = ev.button.button == SDL_BUTTON_LEFT ? 0 : ev.button.button == SDL_BUTTON_RIGHT ? 1
                  : ev.button.button == SDL_BUTTON_MIDDLE ? 2 : -1;
            if (i >= 0) g_btn_at[i] = plat_time_ms() | 1;
        }
        if (ev.type == SDL_EVENT_MOUSE_BUTTON_UP && ev.button.button == SDL_BUTTON_LEFT) { g_mrel = 1; g_mdown = 0; }
        if ((ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat) || ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
            g_any_input = 1;
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_ESCAPE && !ev.key.repeat) g_skip = 1;
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_SPACE && !ev.key.repeat) g_act = 1;
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_F2 && !ev.key.repeat) g_keys |= PLAT_KEY_F2;
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_F5 && !ev.key.repeat) g_keys |= PLAT_KEY_F5;
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_F1 && !ev.key.repeat) g_keys |= PLAT_KEY_F1;
        if (ev.type == SDL_EVENT_KEY_DOWN && (ev.key.key == SDLK_PAUSE || ev.key.key == SDLK_F3) && !ev.key.repeat)
            g_keys |= PLAT_KEY_PAUSE;
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_F4 && !ev.key.repeat) g_keys |= PLAT_KEY_F4;
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_F12 && !ev.key.repeat) g_keys |= PLAT_KEY_F12;
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_F6 && !ev.key.repeat) g_keys |= PLAT_KEY_F6;
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_F7 && !ev.key.repeat) g_keys |= PLAT_KEY_F7;
        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_F9 && !ev.key.repeat) g_keys |= PLAT_KEY_F9;
        if (ev.type == SDL_EVENT_KEY_DOWN && (ev.key.key == SDLK_RETURN || ev.key.key == SDLK_KP_ENTER) && !ev.key.repeat &&
            !(ev.key.mod & SDL_KMOD_ALT))   /* Alt+Enter is fullscreen */
            g_keys |= PLAT_KEY_SKIP;
        if (ev.type == SDL_EVENT_WINDOW_FOCUS_LOST) g_keys |= PLAT_KEY_PAUSE;
    }
    return quit;
}

int plat_audio_queue(const uint8_t *data, size_t n)
{
    return SDL_PutAudioStreamData(g_audio, data, (int)n) ? 0 : -1;
}

size_t plat_audio_queued(void)
{
    int q = SDL_GetAudioStreamQueued(g_audio);
    return q < 0 ? 0 : (size_t)q;
}

int plat_skip_requested(void)
{
    int s = g_skip;
    g_skip = 0;
    return s;
}

void plat_audio_flush(void) { SDL_FlushAudioStream(g_audio); }

void plat_audio_clear(void) { SDL_ClearAudioStream(g_audio); }

int plat_act_requested(void)
{
    int a = g_act;
    g_act = 0;
    return a;
}

int plat_any_input(void)
{
    int a = g_any_input;
    g_any_input = 0;
    return a;
}

uint32_t plat_take_presses(unsigned max_age_ms)
{
    uint32_t b = 0;
    uint64_t now = plat_time_ms();
    for (int i = 0; i < 3; i++) {
        if (g_btn_at[i] && now - g_btn_at[i] <= max_age_ms) b |= 1u << i;
        g_btn_at[i] = 0;
    }
    return b;
}

int plat_mouse(int *x, int *y, uint32_t *buttons)
{
    if (!g_ren) return 0;
    float wx, wy, lx, ly;
    SDL_MouseButtonFlags b = SDL_GetMouseState(&wx, &wy);
    if (!SDL_RenderCoordinatesFromWindow(g_ren, wx, wy, &lx, &ly)) return 0;
    int ix = (int)lx, iy = (int)ly;
    *x = ix < 0 ? 0 : ix >= g_frame_w ? g_frame_w - 1 : ix;
    *y = iy < 0 ? 0 : iy >= g_frame_h ? g_frame_h - 1 : iy;
    *buttons = ((b & SDL_BUTTON_LMASK) ? 1u : 0u) | ((b & SDL_BUTTON_RMASK) ? 2u : 0u) |
               ((b & SDL_BUTTON_MMASK) ? 4u : 0u);
    return 1;
}

/* One deadzoned stick axis: 0 inside the zone, rescaled to the full range outside. */
static int pad_axis(SDL_GamepadAxis a)
{
    int v = SDL_GetGamepadAxis(g_pad, a);
    if (v > -PAD_DEAD && v < PAD_DEAD) return 0;
    int m = v < 0 ? -v : v;
    m = (m - PAD_DEAD) * 32767 / (32767 - PAD_DEAD);
    if (m > 32767) m = 32767;
    return v < 0 ? -m : m;
}

int plat_gamepad(int *x, int *y, uint32_t *buttons)
{
    if (!g_pad || !g_pad_active) return 0;
    *x = pad_axis(SDL_GAMEPAD_AXIS_LEFTX);
    *y = pad_axis(SDL_GAMEPAD_AXIS_LEFTY);
    uint32_t b = 0;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_SOUTH) ||
        SDL_GetGamepadAxis(g_pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000) b |= 1u;
    if (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_EAST) || SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_WEST) ||
        SDL_GetGamepadAxis(g_pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000) b |= 4u;
    *buttons = b;
    return 1;
}

void plat_set_fullscreen(int on)
{
    g_fullscreen = on != 0;
    if (g_win) SDL_SetWindowFullscreen(g_win, g_fullscreen);   /* borderless desktop fullscreen */
}

int plat_joystick(int *x, int *y, uint32_t *buttons)
{
    if (!g_joy) return 0;
    *x = SDL_GetJoystickAxis(g_joy, 0);
    *y = SDL_GetJoystickAxis(g_joy, 1);
    *buttons = 0;
    for (int i = 0; i < 3; i++) if (SDL_GetJoystickButton(g_joy, i)) *buttons |= 1u << i;
    return 1;
}

void plat_sfx_play(const uint8_t *pcm, size_t n, int vol, int pan)
{
    if (!g_sfx || !pcm || !n) return;
    SDL_LockAudioStream(g_sfx);
    int best = 0;
    size_t left = (size_t)-1;
    for (int i = 0; i < N_VOICES; i++) {      /* a free voice, else the one closest to its end */
        size_t rem = g_voice[i].n - g_voice[i].pos;
        if (rem < left) { left = rem; best = i; }
    }
    Voice *v = &g_voice[best];
    if (v->cap < n) {
        uint8_t *b = SDL_realloc(v->buf, n);
        if (!b) { SDL_UnlockAudioStream(g_sfx); return; }
        v->buf = b; v->cap = n;
    }
    SDL_memcpy(v->buf, pcm, n);
    v->n = n; v->pos = 0;
    v->gl = vol * (pan > 0 ? 256 - pan : 256) / 256;
    v->gr = vol * (pan < 0 ? 256 + pan : 256) / 256;
    SDL_UnlockAudioStream(g_sfx);
}

void plat_delay_ms(uint32_t ms) { SDL_Delay(ms); }
int  plat_virtual_audio(int on) { (void)on; return -1; }

uint32_t plat_take_keys(void)
{
    /* TEST ONLY: DT_TEST_REC="A,B" presses F9 A and B seconds after the first call (recorder test). */
    static int rec_test = -1;
    static uint64_t rec_t0;
    static double rec_at[2];
    if (rec_test < 0) {
        const char *e = SDL_getenv("DT_TEST_REC");
        rec_test = e && SDL_sscanf(e, "%lf,%lf", &rec_at[0], &rec_at[1]) == 2 ? 0 : 2;
        rec_t0 = SDL_GetTicks();
    }
    if (rec_test < 2 && (double)(SDL_GetTicks() - rec_t0) >= rec_at[rec_test] * 1000.0) { g_keys |= PLAT_KEY_F9; rec_test++; }
    uint32_t k = g_keys;
    g_keys = 0;
    return k;
}

int plat_ctrl_held(void) { return (SDL_GetModState() & SDL_KMOD_CTRL) != 0; }

const char *plat_user_dir(void)
{
    static char dir[1024];
    if (!dir[0]) {
        char *p = SDL_GetPrefPath("DeadlyTide", "deadlytide");
        if (p) { SDL_strlcpy(dir, p, sizeof dir); SDL_free(p); }
    }
    return dir;
}

void plat_show_cursor(int show) { if (show) SDL_ShowCursor(); else SDL_HideCursor(); }

void plat_audio_pause(int paused)
{
    if (!g_audio_dev) return;
    if (paused) SDL_PauseAudioDevice(g_audio_dev); else SDL_ResumeAudioDevice(g_audio_dev);
}

int plat_get_volume(void) { return g_vol; }

int plat_save_bmp(const uint32_t *xrgb, int w, int h, const char *path)
{
    SDL_Surface *s = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_XRGB8888, (void *)xrgb, w * (int)sizeof(uint32_t));
    if (!s) return -1;
    int ok = SDL_SaveBMP(s, path);
    SDL_DestroySurface(s);
    return ok ? 0 : -1;
}

void plat_set_volume(int vol)
{
    g_vol = vol < 0 ? 0 : vol > 255 ? 255 : vol;
    float gain = (float)g_vol / 255.0f;
    if (g_audio) SDL_SetAudioStreamGain(g_audio, gain);
    if (g_sfx) SDL_SetAudioStreamGain(g_sfx, gain);
}

void plat_text_input(int on)
{
    if (!g_win) return;
    if (on) SDL_StartTextInput(g_win); else SDL_StopTextInput(g_win);
    g_menu_mode = on;
    g_text[0] = 0; g_mkeys = 0; g_mpress = g_mrel = 0;
#ifdef __EMSCRIPTEN__
    emscripten_run_script(on ? "Module.textInput=true" : "Module.textInput=false");   /* index.html key handling */
#endif
}

void plat_take_menu_input(char *text, size_t n, unsigned *keys, int *pressed, int *released, int *down)
{
    if (g_menu_mode && g_pad && g_ren) {
        /* Gamepad in the launcher: the left stick moves the (real) mouse cursor at a rate, A clicks. */
        int sx = pad_axis(SDL_GAMEPAD_AXIS_LEFTX), sy = pad_axis(SDL_GAMEPAD_AXIS_LEFTY);
        int a = SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_SOUTH) != 0;
        if (sx || sy) {
            float wx, wy;
            SDL_GetMouseState(&wx, &wy);
            if (!SDL_RenderCoordinatesFromWindow(g_ren, wx, wy, &g_cur_x, &g_cur_y)) g_cur_x = g_cur_y = 0;
            g_cur_x += (float)sx / 32767.0f * 10.0f;       /* up to 10 picture px per tick */
            g_cur_y += (float)sy / 32767.0f * 10.0f;
            g_cur_x = g_cur_x < 0 ? 0 : g_cur_x > (float)(g_frame_w - 1) ? (float)(g_frame_w - 1) : g_cur_x;
            g_cur_y = g_cur_y < 0 ? 0 : g_cur_y > (float)(g_frame_h - 1) ? (float)(g_frame_h - 1) : g_cur_y;
            if (SDL_RenderCoordinatesToWindow(g_ren, g_cur_x, g_cur_y, &wx, &wy)) {
                SDL_WarpMouseInWindow(g_win, wx, wy);
                g_warp_pending++;
            }
        }
        if (a && !g_pad_btn_prev) { g_mpress = 1; g_mdown = 1; }
        if (!a && g_pad_btn_prev) { g_mrel = 1; g_mdown = 0; }
        g_pad_btn_prev = a;
    }
    if (n) SDL_strlcpy(text, g_text, n);
    g_text[0] = 0;
    *keys = g_mkeys; g_mkeys = 0;
    *pressed = g_mpress; *released = g_mrel; *down = g_mdown;
    g_mpress = 0;
    if (*pressed && *released) { g_mrel = 1; *released = 0; *down = 1; }   /* release next call */
    else g_mrel = 0;
}

int plat_close_requested(void) { return g_closed; }
uint64_t plat_time_ms(void) { return SDL_GetTicks(); }
int plat_is_up(void) { return g_win != NULL; }

typedef struct { const char *name; char *out; size_t n; int found; } FindCtx;

static SDL_EnumerationResult SDLCALL find_cb(void *ud, const char *dirname, const char *fname)
{
    FindCtx *f = ud;
    if (SDL_strcasecmp(fname, f->name) != 0) return SDL_ENUM_CONTINUE;
    size_t dl = SDL_strlen(dirname);
    SDL_snprintf(f->out, f->n, "%s%s%s", dirname, (dl && dirname[dl - 1] != '/' && dirname[dl - 1] != '\\') ? "/" : "", fname);
    f->found = 1;
    return SDL_ENUM_SUCCESS;
}

int plat_find_file(const char *dir, const char *name, char *out, size_t n)
{
    FindCtx f = { name, out, n, 0 };
    SDL_EnumerateDirectory(dir, find_cb, &f);
    return f.found;
}

const char *plat_base_dir(void)
{
    const char *b = SDL_GetBasePath();   /* owned by SDL, ends in a separator */
    return b ? b : "";
}

void plat_message(const char *title, const char *text)
{
    if (!SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, title, text, NULL))
        fprintf(stderr, "%s\n%s\n", title, text);   /* no GUI: at least say it on the console */
}

#ifndef __EMSCRIPTEN__
typedef struct { volatile int done; int ok; char path[1024]; } DirPick;

static void SDLCALL dir_cb(void *ud, const char *const *list, int filter)
{
    (void)filter;
    DirPick *d = ud;
    if (list && list[0]) { SDL_strlcpy(d->path, list[0], sizeof d->path); d->ok = 1; }
    d->done = 1;
}

int plat_choose_folder(const char *start, char *out, size_t n)
{
    static DirPick d;
    SDL_zero(d);
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) return 0;
    SDL_ShowOpenFolderDialog(dir_cb, &d, NULL, start && start[0] ? start : NULL, false);
    Uint64 t0 = SDL_GetTicks();
    while (!d.done && SDL_GetTicks() - t0 < 30u * 60u * 1000u) {
        SDL_PumpEvents();
        SDL_Delay(20);
    }
    if (!d.done) return 0;
    if (d.ok) SDL_strlcpy(out, d.path, n);
    return d.ok;
}
#else
int plat_choose_folder(const char *start, char *out, size_t n) { (void)start; (void)out; (void)n; return 0; }
#endif

int plat_record_toggle(void)
{
#ifdef __EMSCRIPTEN__
    emscripten_run_script("if (Module.toggleRecord) Module.toggleRecord()");
    return 0;
#else
    if (g_rec.on) { rec_stop(); return 0; }
    return rec_start(plat_user_dir());
#endif
}

const char *plat_record_msg(void)
{
#ifdef __EMSCRIPTEN__
    return NULL;
#else
    return g_rec.msg[0] ? g_rec.msg : NULL;
#endif
}

#ifdef __EMSCRIPTEN__
static int g_web_rec;
EMSCRIPTEN_KEEPALIVE void dt_set_recording(int on) { g_web_rec = on != 0; }
int plat_recording(void) { return g_web_rec; }
#else
int plat_recording(void) { return g_rec.on; }
#endif

typedef struct { void (*fn)(void *); void *arg; } ThreadStart;
static int SDLCALL thread_entry(void *p) { ThreadStart t = *(ThreadStart *)p; SDL_free(p); t.fn(t.arg); return 0; }
void *plat_thread_start(void (*fn)(void *), void *arg)
{
    ThreadStart *t = SDL_malloc(sizeof *t);
    if (!t) { fn(arg); return NULL; }
    t->fn = fn; t->arg = arg;
    SDL_Thread *th = SDL_CreateThread(thread_entry, "dt-worker", t);
    if (!th) { SDL_free(t); fn(arg); }
    return th;
}
void plat_thread_join(void *t) { if (t) SDL_WaitThread((SDL_Thread *)t, NULL); }
int plat_cpu_count(void) { return SDL_GetNumLogicalCPUCores(); }
