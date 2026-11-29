/*
 * record_sdl.c - gameplay recorder for the native SDL build (F9): every presented frame, read back at
 * the window's own resolution (sharp HUD included), piped to ffmpeg at a constant 60 fps, and the device's
 * final mix (soundtrack + SFX, SDL's postmix callback) written to a WAV beside it. On stop ffmpeg muxes
 * the two into DIR/deadlytide-YYYYMMDD-HHMMSS.mp4. Needs ffmpeg on PATH. Included by platform.c.
 *
 * Frames are repeated or dropped against the wall clock so the video keeps time with the audio
 * whatever the display rate. The window size is fixed at the start; a resize stops the recording.
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifdef _WIN32
#define popen _popen
#define pclose _pclose
#define REC_POPEN_MODE "wb"
#else
FILE *popen(const char *cmd, const char *mode);   /* POSIX; not declared under -std=c11 */
int pclose(FILE *f);
#define REC_POPEN_MODE "w"
#endif

#define REC_FPS 60

static struct {
    int       on;
    FILE     *video;              /* ffmpeg's stdin */
    FILE     *wav;
    SDL_Mutex *lock;
    float    *abuf; size_t an, acap;   /* postmix samples not yet written (audio thread -> main) */
    int       chans, rate;
    uint64_t  audio_bytes;
    uint64_t  t0;                 /* SDL_GetTicksNS at the start */
    uint64_t  frames;
    int       w, h;
    char      base[1200];         /* DIR/deadlytide-STAMP (no extension) */
    char      msg[160];
} g_rec;

static void SDLCALL rec_postmix(void *ud, const SDL_AudioSpec *spec, float *buf, int buflen)
{
    (void)ud;
    if (!g_rec.on || !g_rec.lock) return;
    SDL_LockMutex(g_rec.lock);
    if (!g_rec.chans) { g_rec.chans = spec->channels; g_rec.rate = spec->freq; }
    size_t n = (size_t)buflen / sizeof(float);
    if (g_rec.an + n > g_rec.acap) {
        size_t cap = (g_rec.an + n) * 2;
        float *b = SDL_realloc(g_rec.abuf, cap * sizeof(float));
        if (b) { g_rec.abuf = b; g_rec.acap = cap; }
    }
    if (g_rec.an + n <= g_rec.acap) { SDL_memcpy(g_rec.abuf + g_rec.an, buf, n * sizeof(float)); g_rec.an += n; }
    SDL_UnlockMutex(g_rec.lock);
}

static void wav_header(FILE *f, int chans, int rate, uint64_t bytes)
{
    uint32_t data = bytes > 0xffffffd0u ? 0xffffffd0u : (uint32_t)bytes;
    uint8_t h[44];
    uint32_t v[] = { 36 + data, 16, 0, (uint32_t)rate, (uint32_t)(rate * chans * 4), 0, data };
    SDL_memcpy(h, "RIFF", 4); SDL_memcpy(h + 4, &v[0], 4); SDL_memcpy(h + 8, "WAVEfmt ", 8); SDL_memcpy(h + 16, &v[1], 4);
    uint16_t fmt = 3, ch = (uint16_t)chans, align = (uint16_t)(chans * 4), bits = 32;   /* IEEE float */
    SDL_memcpy(h + 20, &fmt, 2); SDL_memcpy(h + 22, &ch, 2); SDL_memcpy(h + 24, &v[3], 4); SDL_memcpy(h + 28, &v[4], 4);
    SDL_memcpy(h + 32, &align, 2); SDL_memcpy(h + 34, &bits, 2); SDL_memcpy(h + 36, "data", 4); SDL_memcpy(h + 40, &v[6], 4);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, f);
    fseek(f, 0, SEEK_END);
}

static void rec_drain_audio(void)
{
    if (!g_rec.wav) return;
    SDL_LockMutex(g_rec.lock);
    if (g_rec.an) {
        fwrite(g_rec.abuf, sizeof(float), g_rec.an, g_rec.wav);
        g_rec.audio_bytes += g_rec.an * sizeof(float);
        g_rec.an = 0;
    }
    SDL_UnlockMutex(g_rec.lock);
}

static int rec_have_ffmpeg(void)
{
#ifdef _WIN32
    return system("ffmpeg -version >NUL 2>&1") == 0;
#else
    return system("ffmpeg -version >/dev/null 2>&1") == 0;
#endif
}

static void rec_stop(void);

static int rec_start(const char *dir)
{
    if (g_rec.on) return 0;
    int w = 0, h = 0;
    if (!SDL_GetCurrentRenderOutputSize(g_ren, &w, &h) || w < 16 || h < 16) return -1;
    if (!rec_have_ffmpeg()) { SDL_snprintf(g_rec.msg, sizeof g_rec.msg, "RECORDING NEEDS FFMPEG"); return -1; }
    w &= ~1; h &= ~1;               /* yuv420p wants even sizes */
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    char stamp[32];
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", tm);
    SDL_snprintf(g_rec.base, sizeof g_rec.base, "%sdeadlytide-%s", dir, stamp);
    char path[1300], cmd[1700];
    SDL_snprintf(path, sizeof path, "%s.wav", g_rec.base);
    g_rec.wav = fopen(path, "wb");
    if (!g_rec.wav) return -1;
    uint8_t zero[44] = { 0 };
    fwrite(zero, 1, sizeof zero, g_rec.wav);
    SDL_snprintf(cmd, sizeof cmd, "ffmpeg -y -loglevel error -f rawvideo -pix_fmt rgb24 -s %dx%d -r %d -i - "
                 "-c:v libx264 -preset veryfast -crf 16 -pix_fmt yuv420p \"%s.video.mkv\"", w, h, REC_FPS, g_rec.base);
    g_rec.video = popen(cmd, REC_POPEN_MODE);
    if (!g_rec.video) { fclose(g_rec.wav); g_rec.wav = NULL; remove(path); return -1; }
    if (!g_rec.lock) g_rec.lock = SDL_CreateMutex();
    g_rec.w = w; g_rec.h = h; g_rec.frames = 0; g_rec.audio_bytes = 0; g_rec.an = 0; g_rec.chans = 0;
    g_rec.t0 = SDL_GetTicksNS();
    g_rec.on = 1;
    if (g_audio_dev) SDL_SetAudioPostmixCallback(g_audio_dev, rec_postmix, NULL);
    g_rec.msg[0] = 0;               /* no toast: it would be in the recording; the window title says it */
    if (g_win) SDL_SetWindowTitle(g_win, "Deadly Tide  [REC  F9 stops]");
    fprintf(stderr, "record: %s (%dx%d)\n", g_rec.base, w, h);
    return 1;
}

/* Called with the finished picture in the renderer, just before SDL_RenderPresent. */
static void rec_frame(void)
{
    if (!g_rec.on) return;
    rec_drain_audio();
    uint64_t due = (SDL_GetTicksNS() - g_rec.t0) * REC_FPS / 1000000000ull + 1;
    if (g_rec.frames >= due) return;                       /* ahead of the clock: drop this present */
    int w = 0, h = 0;
    SDL_GetCurrentRenderOutputSize(g_ren, &w, &h);
    if ((w & ~1) != g_rec.w || (h & ~1) != g_rec.h) { rec_stop(); return; }
    /* read the whole output: the logical presentation is undone for the readback */
    int lw, lh; SDL_RendererLogicalPresentation mode;
    SDL_GetRenderLogicalPresentation(g_ren, &lw, &lh, &mode);
    SDL_SetRenderLogicalPresentation(g_ren, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
    SDL_Rect r = { 0, 0, g_rec.w, g_rec.h };
    SDL_Surface *s = SDL_RenderReadPixels(g_ren, &r);
    SDL_SetRenderLogicalPresentation(g_ren, lw, lh, mode);
    if (!s) return;
    SDL_Surface *c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_RGB24);
    SDL_DestroySurface(s);
    if (!c) return;
    while (g_rec.frames < due) {                           /* behind: repeat this picture */
        for (int y = 0; y < c->h; y++)
            if (fwrite((const uint8_t *)c->pixels + (size_t)y * (size_t)c->pitch, 3, (size_t)c->w, g_rec.video) != (size_t)c->w) {
                SDL_DestroySurface(c); rec_stop(); return;
            }
        g_rec.frames++;
    }
    SDL_DestroySurface(c);
}

static void rec_stop(void)
{
    if (!g_rec.on) return;
    g_rec.on = 0;
    if (g_win) SDL_SetWindowTitle(g_win, g_title);
    if (g_audio_dev) SDL_SetAudioPostmixCallback(g_audio_dev, NULL, NULL);
    rec_drain_audio();
    wav_header(g_rec.wav, g_rec.chans ? g_rec.chans : 2, g_rec.rate ? g_rec.rate : 44100, g_rec.audio_bytes);
    fclose(g_rec.wav); g_rec.wav = NULL;
    pclose(g_rec.video); g_rec.video = NULL;
    char cmd[4000];
    SDL_snprintf(cmd, sizeof cmd, "ffmpeg -y -loglevel error -i \"%s.video.mkv\" -i \"%s.wav\" -c:v copy -c:a aac -b:a 192k "
                 "-movflags +faststart \"%s.mp4\"", g_rec.base, g_rec.base, g_rec.base);
    int rc = system(cmd);
    char p[1300];
    if (rc == 0) {
        SDL_snprintf(p, sizeof p, "%s.video.mkv", g_rec.base); remove(p);
        SDL_snprintf(p, sizeof p, "%s.wav", g_rec.base); remove(p);
        fprintf(stderr, "record: saved %s.mp4 (%.1f s)\n", g_rec.base, (double)g_rec.frames / REC_FPS);
        SDL_snprintf(g_rec.msg, sizeof g_rec.msg, "SAVED  %s.MP4", SDL_strrchr(g_rec.base, '-') ? SDL_strrchr(g_rec.base, '-') + 1 : "");
    } else {
        fprintf(stderr, "record: mux failed (%d); kept %s.video.mkv and %s.wav\n", rc, g_rec.base, g_rec.base);
        SDL_snprintf(g_rec.msg, sizeof g_rec.msg, "RECORDING SAVE FAILED");
    }
}
