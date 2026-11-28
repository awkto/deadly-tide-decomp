/* between_dump - check chain_draw_between: play a level headless (no combat) and write each tick and
 * its in-betweens as PPM. Video ticks use the tick's own bare frame as the background (no smooth
 * pack needed): the background stands still and only the sprites move.
 *
 *   between_dump DATADIR LEVEL FROM_SEG TICKS OUTDIR [SUB] [LOOK_SCRIPT|-] [spray]
 * spray: combat on, fire held at the centre (god mode): combat effects move too (game_draw_effects).
 * writes OUTDIR/TTTTT_J.ppm (J = 0 the tick, 1..SUB the in-betweens) and prints one line per tick. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chain.h"
#include "game.h"
#include "input.h"

static void ppm(const char *path, const uint32_t *px)
{
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(1); }
    fprintf(f, "P6\n%d %d\n255\n", CHAIN_W, CHAIN_H);
    for (int i = 0; i < CHAIN_W * CHAIN_H; i++) {
        unsigned char b[3] = { (unsigned char)(px[i] >> 16), (unsigned char)(px[i] >> 8), (unsigned char)px[i] };
        fwrite(b, 1, 3, f);
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    if (argc < 6) { fprintf(stderr, "usage: between_dump DATADIR LEVEL FROM_SEG TICKS OUTDIR [SUB] [LOOK_SCRIPT]\n"); return 2; }
    int ticks = atoi(argv[4]), sub = argc > 6 ? atoi(argv[6]) : 3;
    ChainOpts o;
    memset(&o, 0, sizeof o);
    o.data_dir = argv[1]; o.level = argv[2]; o.from_seg = atoi(argv[3]); o.one_level = 1; o.seed = 1; o.auto_look = 1;
    Game *g = NULL;
    if (argc > 8 && !strcmp(argv[8], "spray")) {
        GameOpts go;
        memset(&go, 0, sizeof go);
        go.god = 1; go.input = input_spray;
        g = game_new(&go);
        o.game = g;
    }
    Chain *c = chain_open(&o);
    if (!c) return 1;
    if (argc > 7 && strcmp(argv[7], "-") && chain_set_look_script(c, argv[7]) != 0) { fprintf(stderr, "bad look script\n"); return 2; }
    static uint32_t out[CHAIN_W * CHAIN_H], bg[CHAIN_W * CHAIN_H];
    char path[4096];
    int nb[3] = { 0, 0, 0 };
    for (int t = 0; t < ticks; t++) {
        int img = 0, r = chain_step(c, &img, NULL, NULL);
        if (r <= 0) break;
        if (chain_fill(c, 4, NULL, NULL) != 0) break;
        if (!img) continue;
        int kind = chain_between_kind(c);
        nb[kind]++;
        snprintf(path, sizeof path, "%s/%05d_0.ppm", argv[5], t);
        ppm(path, chain_scene(c));
        ChainVideoTick vt;
        chain_video_tick(c, &vt);
        if (vt.valid) memcpy(bg, vt.video, sizeof bg);
        int tracers = g && game_effects_active(g);
        for (int j = 1; j <= sub && (kind || tracers); j++) {
            double ft = (double)j / (sub + 1);
            if (!kind || !chain_draw_between(c, ft, vt.valid ? bg : NULL, out)) {
                if (!tracers) break;
                memcpy(out, game_scene_base(g), sizeof out);
            }
            if (g && game_scene_base(g)) game_draw_effects(g, out, ft);
            snprintf(path, sizeof path, "%s/%05d_%d.ppm", argv[5], t, j);
            ppm(path, out);
        }
        int t0diff = -1;   /* spray: pixels where base + effects at t = 0 differ from the tick's scene */
        if (g && game_scene_base(g)) {
            memcpy(out, game_scene_base(g), sizeof out);
            game_draw_effects(g, out, 0);
            const uint32_t *sc = chain_scene(c);
            t0diff = 0;
            for (int q = 0; q < CHAIN_W * CHAIN_H; q++) t0diff += ((out[q] ^ sc[q]) & 0xFFFFFFu) != 0;
            if (t0diff) {
                snprintf(path, sizeof path, "%s/%05d_t0.ppm", argv[5], t);
                ppm(path, out);
            }
        }
        printf("%d %s:%d kind %d t0diff %d\n", t, chain_level(c), chain_segment(c), kind, t0diff);
    }
    fprintf(stderr, "ticks with a picture: %d none, %d video, %d free-look\n", nb[0], nb[1], nb[2]);
    chain_close(c);
    game_free(g);
    return 0;
}
