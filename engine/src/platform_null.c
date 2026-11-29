/*
 * platform_null.c - platform backend with no window and no audio device.
 * Used by the DT_HEADLESS build (cmake -DDT_HEADLESS=ON): no SDL, so the engine can be
 * built and its headless modes (--headless, --dump-frames) run on machines without SDL3,
 * e.g. CI or a quick check. Windowed playback just reports that it isn't available.
 */
#define _POSIX_C_SOURCE 199309L
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>

#include "platform.h"

/* --av-check: a simulated device. Time is advanced only by plat_delay_ms (no real sleeping); the device
 * consumes queued bytes at exactly 22050 Hz * 2 B/s of that time. */
static int g_virt, g_virt_up;
static uint64_t g_sim_ms, g_virt_queued, g_virt_eaten;

int plat_virtual_audio(int on) { g_virt = on; return 0; }

int plat_init(int w, int h, int scale, int audio_rate, const char *title)
{
    if (g_virt) { g_virt_up = 1; return 0; }
    (void)w; (void)h; (void)scale; (void)audio_rate; (void)title;
    fprintf(stderr, "platform: headless build, no window/audio (use --headless or --dump-frames)\n");
    return -1;
}

void plat_shutdown(void) {}
void plat_present(const uint32_t *xrgb, int w, int h) { (void)xrgb; (void)w; (void)h; }
void plat_set_filter(int filter) { (void)filter; }
int  plat_vsync(void) { return 0; }
void plat_set_hud(const void *verts, int nv, const int *ix, int ni, const uint8_t *atlas, unsigned atlas_gen)
{
    (void)verts; (void)nv; (void)ix; (void)ni; (void)atlas; (void)atlas_gen;
}
float plat_hud_scale(void) { return 1.0f; }
void plat_present_warp(const uint32_t *f0, const uint32_t *f1, unsigned gen, const float *mesh, int mw, int mh,
                       const uint32_t *layer, const uint32_t *ovl, int w, int h)
{
    (void)f0; (void)f1; (void)gen; (void)mesh; (void)mw; (void)mh; (void)layer; (void)ovl; (void)w; (void)h;
}
void plat_set_hud_image(const uint32_t *argb, int w, int h, unsigned gen, float x, float y, float dw, float dh)
{
    (void)argb; (void)w; (void)h; (void)gen; (void)x; (void)y; (void)dw; (void)dh;
}

void plat_present_layers(const uint32_t *scene, const uint32_t *ovl, int w, int h)
{
    (void)scene; (void)ovl; (void)w; (void)h;
}
int  plat_quit_requested(void) { return !g_virt; }
int  plat_skip_requested(void) { return 0; }
int  plat_audio_queue(const uint8_t *data, size_t n) { (void)data; g_virt_queued += n; return 0; }
size_t plat_audio_queued(void) { return (size_t)g_virt_queued; }
void plat_audio_flush(void) {}
void plat_audio_clear(void) { g_virt_queued = 0; }

int  plat_gamepad(int *x, int *y, uint32_t *buttons) { (void)x; (void)y; (void)buttons; return 0; }
void plat_set_fullscreen(int on) { (void)on; }
int  plat_mouse(int *x, int *y, uint32_t *buttons) { (void)x; (void)y; (void)buttons; return 0; }
int  plat_joystick(int *x, int *y, uint32_t *buttons) { (void)x; (void)y; (void)buttons; return 0; }
int  plat_act_requested(void) { return 0; }
uint32_t plat_take_presses(unsigned max_age_ms) { (void)max_age_ms; return 0; }
int  plat_any_input(void) { return 0; }
void plat_sfx_play(const uint8_t *pcm_u8_mono, size_t n, int vol, int pan)
{
    (void)pcm_u8_mono; (void)n; (void)vol; (void)pan;
}

void plat_delay_ms(uint32_t ms)
{
    if (g_virt) {
        g_sim_ms += ms;
        uint64_t due = g_sim_ms * 22050 * 2 / 1000 - g_virt_eaten;   /* bytes the device would play */
        g_virt_eaten += due;
        g_virt_queued -= due < g_virt_queued ? due : g_virt_queued;   /* an empty queue underruns */
        return;
    }
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

uint32_t plat_take_keys(void) { return 0; }
int plat_ctrl_held(void) { return 0; }
void plat_audio_pause(int paused) { (void)paused; }
int  plat_get_volume(void) { return 255; }
int  plat_save_bmp(const uint32_t *xrgb, int w, int h, const char *path)
{
    (void)xrgb; (void)w; (void)h; (void)path;
    return -1;
}

/* $XDG_DATA_HOME/deadlytide/ or ~/.local/share/deadlytide/ (created on first use). */
const char *plat_user_dir(void)
{
    static char dir[1024];
    if (dir[0]) return dir;
    const char *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
    char base[900];
    if (x && *x) snprintf(base, sizeof base, "%s", x);
    else if (h && *h) {
        snprintf(base, sizeof base, "%s/.local", h); mkdir(base, 0755);
        snprintf(base, sizeof base, "%s/.local/share", h); mkdir(base, 0755);
    } else return "";
    snprintf(dir, sizeof dir, "%s/deadlytide", base);
    mkdir(dir, 0755);
    snprintf(dir, sizeof dir, "%s/deadlytide/", base);
    return dir;
}

void plat_show_cursor(int show) { (void)show; }
void plat_set_volume(int vol) { (void)vol; }
void plat_text_input(int on) { (void)on; }
void plat_take_menu_input(char *text, size_t n, unsigned *keys, int *pressed, int *released, int *down)
{
    if (n) text[0] = 0;
    *keys = 0; *pressed = *released = *down = 0;
}
int plat_close_requested(void) { return 1; }
int plat_is_up(void) { return g_virt_up; }
uint64_t plat_time_ms(void)
{
    if (g_virt) return g_sim_ms;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
/* No menu in the headless build: report "not found". */
int plat_find_file(const char *dir, const char *name, char *out, size_t n)
{
    (void)dir; (void)name; (void)out; (void)n;
    return 0;
}

/* No dialogs in the headless build. */
const char *plat_base_dir(void) { return ""; }
void plat_message(const char *title, const char *text) { fprintf(stderr, "%s\n%s\n", title, text); }
int plat_choose_folder(const char *start, char *out, size_t n) { (void)start; (void)out; (void)n; return 0; }

int plat_record_toggle(void) { return -1; }
const char *plat_record_msg(void) { return NULL; }
int plat_recording(void) { return 0; }
void *plat_thread_start(void (*fn)(void *), void *arg) { fn(arg); return NULL; }
void plat_thread_join(void *t) { (void)t; }
int plat_cpu_count(void) { return 1; }
