/* video_dump - write every decoded video frame of an L96 file, per segment, for building a smooth pack
 * (tools/smooth/). Usage: video_dump FILE.L96 OUTDIR
 * OUTDIR/sNNN/FFFFF.ppm (320x200, padded like chain.c) and OUTDIR/index.tsv:
 *   seg  type  n_groups  n_frames  group_first_frames(comma list)  hashes(comma list, hex)
 * Each segment is decoded with a fresh Cinepak decoder from its group 0, the way a chain enters it.
 * Free-look segments (type 6, no video) are skipped. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir_(p) _mkdir(p)
#else
#define mkdir_(p) mkdir(p, 0755)
#endif

#include "../src/cinepak.h"
#include "../src/l96.h"
#include "../src/smooth.h"

#define W 320
#define H 200

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "usage: video_dump FILE.L96 OUTDIR\n"); return 2; }
    L96File f;
    if (l96_open(&f, argv[1]) != 0) { fprintf(stderr, "cannot open %s\n", argv[1]); return 1; }
    mkdir_(argv[2]);
    char path[2200];
    snprintf(path, sizeof path, "%s/index.tsv", argv[2]);
    FILE *idx = fopen(path, "w");
    if (!idx) { perror(path); return 1; }
    static uint32_t frame[W * H];
    static unsigned char rgb[W * H * 3];
    long total = 0;
    for (uint32_t s = 0; s < f.n_segments; s++) {
        const L96Segment *sg = &f.segments[s];
        if (sg->count <= 0 || sg->type == 6) continue;
        CinepakDecoder dec;
        int ready = 0, nf = 0;
        int *first = calloc((size_t)sg->count, sizeof *first);
        size_t hcap = 64, hn = 0;
        uint32_t *hashes = malloc(hcap * sizeof *hashes);
        char dir[2048];
        snprintf(dir, sizeof dir, "%s/s%03u", argv[2], s);
        for (int k = 0; k < sg->count; k++) {
            first[k] = nf;
            L96Group g;
            if (l96_read_group(&f, (int)s, k, &g) != 0) break;
            for (int v = 0; v < g.n_frames; v++) {
                const uint8_t *d = g.frame[v].data;
                int w = d[4] << 8 | d[5], h = d[6] << 8 | d[7];
                if (!ready || w != dec.width || h != dec.height) {
                    if (ready) cinepak_free(&dec);
                    ready = cinepak_init(&dec, w, h) == 0;
                    if (!ready) break;
                }
                cinepak_decode(&dec, d, g.frame[v].size);
                if (w == W && h == H) memcpy(frame, dec.pixels, sizeof frame);
                else {
                    memset(frame, 0, sizeof frame);
                    for (int y = 0; y < h && y < H; y++)
                        memcpy(frame + (size_t)y * W, dec.pixels + (size_t)y * (size_t)w,
                               (size_t)(w < W ? w : W) * sizeof(uint32_t));
                }
                if (nf == 0) mkdir_(dir);
                if (hn == hcap) hashes = realloc(hashes, (hcap *= 2) * sizeof *hashes);
                hashes[hn++] = smooth_hash(frame, W * H);
                for (int i = 0; i < W * H; i++) {
                    rgb[3 * i] = (unsigned char)(frame[i] >> 16); rgb[3 * i + 1] = (unsigned char)(frame[i] >> 8);
                    rgb[3 * i + 2] = (unsigned char)frame[i];
                }
                snprintf(path, sizeof path, "%s/%05d.ppm", dir, nf);
                FILE *o = fopen(path, "wb");
                if (!o) { perror(path); return 1; }
                fprintf(o, "P6\n%d %d\n255\n", W, H);
                fwrite(rgb, 1, sizeof rgb, o);
                fclose(o);
                nf++;
            }
            l96_group_free(&g);
        }
        if (ready) cinepak_free(&dec);
        if (nf) {
            fprintf(idx, "%u\t%d\t%d\t%d\t", s, sg->type, sg->count, nf);
            for (int k = 0; k < sg->count; k++) fprintf(idx, "%s%d", k ? "," : "", first[k]);
            fputc('\t', idx);
            for (size_t i = 0; i < hn; i++) fprintf(idx, "%s%08x", i ? "," : "", hashes[i]);
            fputc('\n', idx);
            total += nf;
        }
        free(first); free(hashes);
    }
    fclose(idx);
    fprintf(stderr, "%s: %ld video frames\n", argv[1], total);
    l96_close(&f);
    return 0;
}
