/* packgen.c - see packgen.h. */
#include "packgen.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cinepak.h"
#include "l96.h"
#include "platform.h"
#include "smooth.h"

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wformat-truncation"   /* paths are bounded by the caller's buffers */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif
#define SDEFL_IMPLEMENTATION
#include "../third_party/sdefl/sdefl.h"   /* vurtun/lib sdefl.h, public domain / MIT */
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#ifdef _WIN32
#include <direct.h>
#define mkdir_(p) _mkdir(p)
#define rmdir_(p) _rmdir(p)
#define DEVNULL "NUL"
#define SEP "\\"
#else
#include <unistd.h>
#define mkdir_(p) mkdir(p, 0755)
#define rmdir_(p) rmdir(p)
#define DEVNULL "/dev/null"
#define SEP "/"
int setenv(const char *name, const char *value, int overwrite);   /* POSIX; hidden under -std=c11 */
#endif

#define W 320
#define H 200
#define SUB 3
#define CUT_DIFF 28.0         /* mean abs difference (0..255) above which a pair is a camera cut */
#define MAX_WORKERS 64

#ifdef _WIN32
#define RIFE_EXE "rife-ncnn-vulkan.exe"
#else
#define RIFE_EXE "rife-ncnn-vulkan"
#endif
#define RIFE_MODEL "rife-v4.6"

static const char *const k_stems[] = { "LOGOS", "INTRO", "INTROB", "LEVEL00", "LEVEL01", "LEVEL02", "LEVEL03",
    "LEVEL04", "LEVEL05", "LEVEL06", "LEVEL07", "LEVEL08", "LEVEL09", "LEVEL10", "LEVEL11", "LEVEL12", "LEVEL13",
    "LEVEL14", "LEVEL15", "EPILOG" };

static int file_exists(const char *p) { FILE *f = fopen(p, "rb"); if (!f) return 0; fclose(f); return 1; }

static int find_l96(const char *dir, const char *stem, char *out, size_t n)
{
    const char *sub[] = { "", "cd1" SEP, "cd2" SEP, "cd3" SEP, "cd4" SEP, "CD1" SEP, "CD2" SEP, "CD3" SEP, "CD4" SEP };
    for (size_t i = 0; i < sizeof sub / sizeof *sub; i++) {
        snprintf(out, n, "%s" SEP "%s%s.L96", dir, sub[i], stem);
        if (file_exists(out)) return 0;
        char low[16]; size_t k = 0;
        for (; stem[k] && k < sizeof low - 1; k++) low[k] = (char)(stem[k] >= 'A' && stem[k] <= 'Z' ? stem[k] + 32 : stem[k]);
        low[k] = 0;
        snprintf(out, n, "%s" SEP "%s%s.l96", dir, sub[i], low);
        if (file_exists(out)) return 0;
    }
    return -1;
}

static void out_dir_of(const PackGen *pg, char *o, size_t n)
{
    if (pg->out_dir[0]) snprintf(o, n, "%s", pg->out_dir);
    else snprintf(o, n, "%s" SEP "smooth", pg->data_dir);
}

int packgen_find_rife(char *dir, size_t n)
{
    const char *env = getenv("DT_RIFE");
    char p[1400];
    if (env && env[0]) {
        snprintf(dir, n, "%s", env);
        snprintf(p, sizeof p, "%s" SEP RIFE_EXE, dir);
        if (file_exists(p)) return 0;
    }
    snprintf(dir, n, "%srife", plat_base_dir());
    snprintf(p, sizeof p, "%s" SEP RIFE_EXE, dir);
    return file_exists(p) ? 0 : -1;
}

int packgen_list(const char *data_dir, char stems[][16], int *have, int max)
{
    int n = 0;
    char p[1400], o[1400];
    for (size_t i = 0; i < sizeof k_stems / sizeof *k_stems && n < max; i++) {
        if (find_l96(data_dir, k_stems[i], p, sizeof p) != 0) continue;
        snprintf(stems[n], 16, "%s", k_stems[i]);
        snprintf(o, sizeof o, "%s" SEP "smooth" SEP "%s.M60", data_dir, k_stems[i]);
        int h = file_exists(o);
        if (!h) { snprintf(o, sizeof o, "%s" SEP "%s.M60", data_dir, k_stems[i]); h = file_exists(o); }
        if (have) have[n] = h;
        n++;
    }
    return n;
}

/* ---- one segment ---------------------------------------------------------------------------------- */

typedef struct {
    int       seg, n_groups, n_frames;
    uint32_t *first;          /* n_groups */
    uint32_t *hash;           /* n_frames */
    uint8_t **blob;           /* n_frames: SUB x (u32 len + record), NULL = no in-betweens */
    uint32_t *blob_len;
} SegOut;

typedef struct {
    PackGen    *pg;
    const char *l96_path, *stem;
    char        rife[1100], model[1100], gpu_arg[16], jobs_arg[24];
    int         id;
    SegOut     *segs;
    int        *mine; int n_mine;   /* segment slots this worker does */
    long        done;               /* frames finished */
    long       *all_done; int n_workers;
    int         failed;
    char        err[200];
} Worker;

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* delta code the planes, raw deflate (smooth.c motion_unpack); stored as is when not smaller */
static uint32_t pack_record(struct sdefl *z, const uint8_t *rec, uint8_t *out)
{
    uint8_t d[MOTION_REC];
    for (int c = 0; c < 5; c++)
        for (int y = 0; y < MOTION_GH; y++)
            for (int x = 0; x < MOTION_GW; x++) {
                int i = c * MOTION_GW * MOTION_GH + y * MOTION_GW + x;
                int pred = x ? rec[i - 1] : y ? rec[i - MOTION_GW] : 0;
                d[i] = (uint8_t)(rec[i] - pred);
            }
    int n = sdeflate(z, out, d, MOTION_REC, 8);
    if (n <= 0 || n >= MOTION_REC) { memcpy(out, rec, MOTION_REC); return MOTION_REC; }
    return (uint32_t)n;
}

/* RIFE's .flow dump -> the 40x25 record (compact.py) */
static int compact_flow(const char *path, uint8_t *rec)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    int32_t h[4];
    int ok = fread(h, 4, 4, f) == 4 && h[0] >= W && h[1] >= H && h[2] == 4 && h[3] == 1;
    float *v = NULL;
    size_t plane = ok ? (size_t)h[0] * (size_t)h[1] : 0;
    if (ok) {
        v = malloc(plane * 5 * sizeof(float));
        ok = v && fread(v, sizeof(float), plane * 5, f) == plane * 5;
    }
    fclose(f);
    if (!ok) { free(v); return -1; }
    for (int c = 0; c < 5; c++) {
        const float *p = v + (size_t)c * plane;
        for (int gy = 0; gy < MOTION_GH; gy++)
            for (int gx = 0; gx < MOTION_GW; gx++) {
                double s = 0;
                for (int y = 0; y < 8; y++)
                    for (int x = 0; x < 8; x++) s += p[(size_t)(gy * 8 + y) * (size_t)h[0] + (size_t)(gx * 8 + x)];
                float m = (float)(s / 64.0);
                uint8_t *o = rec + c * MOTION_GW * MOTION_GH + gy * MOTION_GW + gx;
                if (c < 4) { float q = nearbyintf(m * 4); q = q < -127 ? -127 : q > 127 ? 127 : q; *o = (uint8_t)(int8_t)q; }
                else       { float q = nearbyintf(m * 255); q = q < 0 ? 0 : q > 255 ? 255 : q; *o = (uint8_t)q; }
            }
    }
    free(v);
    return 0;
}

static int run(const char *cmd)
{
#ifdef _WIN32
    char w[4400];
    snprintf(w, sizeof w, "\"%s\"", cmd);   /* cmd.exe strips one pair of quotes around the whole line */
    return system(w);
#else
    return system(cmd);
#endif
}

static void write_ppm(const char *path, const uint32_t *px, uint8_t *rgb)
{
    for (int i = 0; i < W * H; i++) { rgb[3 * i] = (uint8_t)(px[i] >> 16); rgb[3 * i + 1] = (uint8_t)(px[i] >> 8); rgb[3 * i + 2] = (uint8_t)px[i]; }
    FILE *o = fopen(path, "wb");
    if (!o) return;
    fprintf(o, "P6\n%d %d\n255\n", W, H);
    fwrite(rgb, 1, (size_t)W * H * 3, o);
    fclose(o);
}

static int do_segment(Worker *wk, L96File *f, SegOut *so, struct sdefl *z, uint8_t *pairflag, uint32_t *frame, uint32_t *prev, uint8_t *rgb)
{
    PackGen *pg = wk->pg;
    char dir[1300], in[1400], out[1400], p[1600], cmd[4200];
    snprintf(dir, sizeof dir, "%s" SEP "%s-s%03d", pg->tmp_dir, wk->stem, so->seg);
    snprintf(in, sizeof in, "%s" SEP "in", dir);
    snprintf(out, sizeof out, "%s" SEP "out", dir);
    mkdir_(dir); mkdir_(in); mkdir_(out);
    /* decode the segment from group 0, the way a chain enters it (video_dump) */
    const L96Segment *sg = &f->segments[so->seg];
    CinepakDecoder dec;
    int ready = 0, nf = 0;
    for (int k = 0; k < sg->count; k++) {
        so->first[k] = (uint32_t)nf;
        L96Group g;
        if (l96_read_group(f, so->seg, k, &g) != 0) break;
        for (int v = 0; v < g.n_frames && nf < so->n_frames; v++) {
            const uint8_t *d = g.frame[v].data;
            int w = d[4] << 8 | d[5], h = d[6] << 8 | d[7];
            if (!ready || w != dec.width || h != dec.height) {
                if (ready) cinepak_free(&dec);
                ready = cinepak_init(&dec, w, h) == 0;
                if (!ready) break;
            }
            cinepak_decode(&dec, d, g.frame[v].size);
            if (w == W && h == H) memcpy(frame, dec.pixels, sizeof(uint32_t) * W * H);
            else {
                memset(frame, 0, sizeof(uint32_t) * W * H);
                for (int y = 0; y < h && y < H; y++)
                    memcpy(frame + (size_t)y * W, dec.pixels + (size_t)y * (size_t)w, (size_t)(w < W ? w : W) * sizeof(uint32_t));
            }
            so->hash[nf] = smooth_hash(frame, W * H);
            if (nf > 0) {   /* the pair (nf-1, nf): identical, a cut, or worth in-betweens */
                long s = 0;
                for (int i = 0; i < W * H; i++)
                    for (int c = 0; c < 24; c += 8) { int a = (int)(prev[i] >> c & 255), b = (int)(frame[i] >> c & 255); s += a > b ? a - b : b - a; }
                double m = (double)s / (W * H * 3);
                pairflag[nf - 1] = s == 0 ? 0 : m > CUT_DIFF ? 0 : 1;
            }
            memcpy(prev, frame, sizeof(uint32_t) * W * H);
            snprintf(p, sizeof p, "%s" SEP "%05d.ppm", in, nf);
            write_ppm(p, frame, rgb);
            nf++;
        }
        l96_group_free(&g);
    }
    if (ready) cinepak_free(&dec);
    so->n_frames = nf;
    int rc = 0;
    if (nf >= 2 && !pg->cancel) {
        snprintf(cmd, sizeof cmd, "\"%s\" -i \"%s\" -o \"%s\" -m \"%s\" -n %d -g %s -j %s >" DEVNULL " 2>" DEVNULL,
                 wk->rife, in, out, wk->model, nf * 4, wk->gpu_arg, wk->jobs_arg);
        if (run(cmd) != 0 && !pg->cancel) { snprintf(wk->err, sizeof wk->err, "%s segment %d: RIFE failed", wk->stem, so->seg); rc = -1; }
        uint8_t rec[MOTION_REC], packed[SUB][MOTION_REC];
        uint32_t plen[SUB];
        for (int i = 0; i + 1 < nf && rc == 0; i++) {
            int got = 0;
            for (int j = 1; j <= SUB; j++) {
                snprintf(p, sizeof p, "%s" SEP "%08d.png.flow", out, 4 * i + j + 1);
                if (pairflag[i] && compact_flow(p, rec) == 0) { plen[j - 1] = pack_record(z, rec, packed[j - 1]); got++; }
                remove(p);
            }
            if (got == SUB) {
                uint32_t n = 0;
                for (int j = 0; j < SUB; j++) n += 4 + plen[j];
                uint8_t *b = malloc(n);
                if (b) {
                    uint32_t o = 0;
                    for (int j = 0; j < SUB; j++) { put32(b + o, plen[j]); memcpy(b + o + 4, packed[j], plen[j]); o += 4 + plen[j]; }
                    so->blob[i] = b; so->blob_len[i] = n;
                }
            }
        }
    }
    /* clean up: frames, RIFE's pictures, whatever flow is left */
    for (int i = 0; i < nf; i++) { snprintf(p, sizeof p, "%s" SEP "%05d.ppm", in, i); remove(p); }
    for (int i = 1; i <= nf * 4; i++) {
        snprintf(p, sizeof p, "%s" SEP "%08d.png", out, i); remove(p);
        snprintf(p, sizeof p, "%s" SEP "%08d.png.flow", out, i); remove(p);
    }
    rmdir_(in); rmdir_(out); rmdir_(dir);
    return rc;
}

static void worker_main(void *arg)
{
    Worker *wk = arg;
    L96File f;
    if (l96_open(&f, wk->l96_path) != 0) { wk->failed = 1; snprintf(wk->err, sizeof wk->err, "cannot open %s", wk->l96_path); return; }
    struct sdefl *z = calloc(1, sizeof *z);
    uint8_t *flags = malloc(1u << 16), *rgb = malloc((size_t)W * H * 3);
    uint32_t *frame = malloc(sizeof(uint32_t) * W * H), *prev = malloc(sizeof(uint32_t) * W * H);
    for (int k = 0; k < wk->n_mine && z && flags && rgb && frame && prev && !wk->pg->cancel; k++) {
        SegOut *so = &wk->segs[wk->mine[k]];
        memset(flags, 0, 1u << 16);
        long nf = so->n_frames;
        if (do_segment(wk, &f, so, z, flags, frame, prev, rgb) != 0) { wk->failed = 1; break; }
        wk->done += nf;
        long s = 0;
        for (int i = 0; i < wk->n_workers; i++) s += wk->all_done[i] = (i == wk->id ? wk->done : wk->all_done[i]);
        wk->pg->frames_done = s;
    }
    free(z); free(flags); free(rgb); free(frame); free(prev);
    l96_close(&f);
}

/* ---- the pack file -------------------------------------------------------------------------------- */

static int write_pack(const char *path, uint32_t n_seg, SegOut *segs, int n_slots)
{
    char tmp[1500];
    snprintf(tmp, sizeof tmp, "%s.part", path);
    FILE *o = fopen(tmp, "wb");
    if (!o) return -1;
    uint8_t hdr[28];
    memcpy(hdr, MOTION_MAGIC, 8); put32(hdr + 8, 1); put32(hdr + 12, n_seg); put32(hdr + 16, SUB); put32(hdr + 20, W); put32(hdr + 24, H);
    fwrite(hdr, 1, sizeof hdr, o);
    /* tables first, then the blobs in (segment, frame) order */
    uint64_t pos = 28 + 16ull * n_seg, blob_pos;
    uint64_t *seg_off = calloc(n_seg + 1, sizeof *seg_off);
    for (int k = 0; k < n_slots; k++) if (segs[k].n_frames) { seg_off[segs[k].seg] = pos; pos += 4ull * (uint64_t)segs[k].n_groups + 16ull * (uint64_t)segs[k].n_frames; }
    blob_pos = pos;
    for (uint32_t s = 0; s < n_seg; s++) {
        uint8_t e[16] = { 0 };
        for (int k = 0; k < n_slots; k++)
            if ((uint32_t)segs[k].seg == s && segs[k].n_frames) {
                put32(e, (uint32_t)seg_off[s]); put32(e + 4, (uint32_t)(seg_off[s] >> 32));
                put32(e + 8, (uint32_t)segs[k].n_frames); put32(e + 12, (uint32_t)segs[k].n_groups);
            }
        fwrite(e, 1, 16, o);
    }
    for (int k = 0; k < n_slots; k++) {
        SegOut *so = &segs[k];
        if (!so->n_frames) continue;
        uint8_t b[16];
        for (int g = 0; g < so->n_groups; g++) { put32(b, so->first[g]); fwrite(b, 1, 4, o); }
        for (int i = 0; i < so->n_frames; i++) {
            uint32_t n = so->blob[i] ? so->blob_len[i] : 0;
            put32(b, so->hash[i]); put32(b + 4, n);
            put32(b + 8, n ? (uint32_t)blob_pos : 0); put32(b + 12, n ? (uint32_t)(blob_pos >> 32) : 0);
            fwrite(b, 1, 16, o);
            blob_pos += n;
        }
    }
    for (int k = 0; k < n_slots; k++)
        for (int i = 0; i < segs[k].n_frames; i++) if (segs[k].blob[i]) fwrite(segs[k].blob[i], 1, segs[k].blob_len[i], o);
    free(seg_off);
    int bad = ferror(o);
    if (fclose(o) != 0 || bad) { remove(tmp); return -1; }
    remove(path);
    return rename(tmp, path);
}

/* ---- backend -------------------------------------------------------------------------------------- */

/* Try RIFE on the GPU with two frames: 0 when a real GPU worked (name filled). Software Vulkan (llvmpipe,
 * lavapipe, SwiftShader) does not count unless the GPU was asked for. */
static int probe_gpu(PackGen *pg, const char *rife, const char *model, char *name, size_t n)
{
    char dir[1200], in[1300], out[1300], p[1400], log[1300], cmd[4200];
    snprintf(dir, sizeof dir, "%s" SEP "probe", pg->tmp_dir);
    snprintf(in, sizeof in, "%s" SEP "in", dir); snprintf(out, sizeof out, "%s" SEP "out", dir);
    snprintf(log, sizeof log, "%s" SEP "probe.log", pg->tmp_dir);
    mkdir_(dir); mkdir_(in); mkdir_(out);
    uint32_t *px = malloc(sizeof(uint32_t) * W * H);
    uint8_t *rgb = malloc((size_t)W * H * 3);
    for (int k = 0; k < 2 && px && rgb; k++) {
        for (int i = 0; i < W * H; i++) px[i] = (uint32_t)((i % W + k * 7) & 255) * 0x010101u;
        snprintf(p, sizeof p, "%s" SEP "%05d.ppm", in, k); write_ppm(p, px, rgb);
    }
    free(px); free(rgb);
    snprintf(cmd, sizeof cmd, "\"%s\" -i \"%s\" -o \"%s\" -m \"%s\" -n 8 -g 0 -j 1:1:1 >\"%s\" 2>&1", rife, in, out, model, log);
    int rc = run(cmd);
    snprintf(p, sizeof p, "%s" SEP "%08d.png.flow", out, 3);
    int ok = rc == 0 && file_exists(p);
    name[0] = 0;
    FILE *f = fopen(log, "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f))
            if (line[0] == '[' && line[1] == '0' && line[2] == ' ') {
                char *e = strchr(line + 3, ']');
                if (e) *e = 0;
                snprintf(name, n, "%s", line + 3);
                break;
            }
        fclose(f);
    }
    for (int i = 0; i < 2; i++) { snprintf(p, sizeof p, "%s" SEP "%05d.ppm", in, i); remove(p); }
    for (int i = 1; i <= 8; i++) { snprintf(p, sizeof p, "%s" SEP "%08d.png", out, i); remove(p); snprintf(p, sizeof p, "%s" SEP "%08d.png.flow", out, i); remove(p); }
    rmdir_(in); rmdir_(out); rmdir_(dir); remove(log);
    if (!ok) return -1;
    int soft = strstr(name, "llvmpipe") || strstr(name, "lavapipe") || strstr(name, "SwiftShader");
    return soft && pg->backend != PG_GPU ? -1 : 0;
}

/* ---- entry ---------------------------------------------------------------------------------------- */

static int build_one(PackGen *pg, const char *stem, const char *rife, const char *model, int gpu, int workers)
{
    char l96[1400], outp[1400], od[1100];
    if (find_l96(pg->data_dir, stem, l96, sizeof l96) != 0) { snprintf(pg->msg, sizeof pg->msg, "%s.L96 not found", stem); return -1; }
    L96File f;
    if (l96_open(&f, l96) != 0) { snprintf(pg->msg, sizeof pg->msg, "cannot open %s", l96); return -1; }
    /* the segments with video, biggest first, dealt out to the workers */
    int n_slots = 0;
    SegOut *segs = calloc(f.n_segments + 1, sizeof *segs);
    long total = 0;
    for (uint32_t s = 0; s < f.n_segments; s++) {
        const L96Segment *sg = &f.segments[s];
        if (sg->count <= 0 || sg->type == 6) continue;
        int nf = 0;
        for (int k = 0; k < sg->count; k++) { L96Group g; if (l96_read_group(&f, (int)s, k, &g) != 0) break; nf += g.n_frames; l96_group_free(&g); }
        if (!nf) continue;
        SegOut *so = &segs[n_slots++];
        so->seg = (int)s; so->n_groups = sg->count; so->n_frames = nf;
        so->first = calloc((size_t)sg->count, sizeof *so->first);
        so->hash = calloc((size_t)nf, sizeof *so->hash);
        so->blob = calloc((size_t)nf, sizeof *so->blob);
        so->blob_len = calloc((size_t)nf, sizeof *so->blob_len);
        total += nf;
    }
    uint32_t n_seg = f.n_segments;
    l96_close(&f);
    pg->frames_total = total; pg->frames_done = 0;

    if (workers > n_slots) workers = n_slots > 0 ? n_slots : 1;
    Worker wk[MAX_WORKERS];
    long done[MAX_WORKERS] = { 0 };
    long load[MAX_WORKERS] = { 0 };
    int *order = malloc(sizeof(int) * (size_t)(n_slots + 1));
    for (int k = 0; k < n_slots; k++) order[k] = k;
    for (int a = 0; a < n_slots; a++)
        for (int b = a + 1; b < n_slots; b++)
            if (segs[order[b]].n_frames > segs[order[a]].n_frames) { int t = order[a]; order[a] = order[b]; order[b] = t; }
    for (int w = 0; w < workers; w++) {
        memset(&wk[w], 0, sizeof wk[w]);
        wk[w].pg = pg; wk[w].l96_path = l96; wk[w].stem = stem; wk[w].id = w; wk[w].segs = segs;
        wk[w].mine = malloc(sizeof(int) * (size_t)(n_slots + 1));
        wk[w].all_done = done; wk[w].n_workers = workers;
        snprintf(wk[w].rife, sizeof wk[w].rife, "%s", rife);
        snprintf(wk[w].model, sizeof wk[w].model, "%s", model);
        snprintf(wk[w].gpu_arg, sizeof wk[w].gpu_arg, "%s", gpu ? "0" : "-1");
        snprintf(wk[w].jobs_arg, sizeof wk[w].jobs_arg, "%s", gpu ? "1:2:2" : "2:1:2");   /* the CPU dump needs one proc thread */
    }
    for (int k = 0; k < n_slots; k++) {   /* greedy: the next biggest segment to the least loaded worker */
        int best = 0;
        for (int w = 1; w < workers; w++) if (load[w] < load[best]) best = w;
        wk[best].mine[wk[best].n_mine++] = order[k];
        load[best] += segs[order[k]].n_frames;
    }
    void *th[MAX_WORKERS];
    for (int w = 0; w < workers; w++) th[w] = plat_thread_start(worker_main, &wk[w]);
    for (int w = 0; w < workers; w++) plat_thread_join(th[w]);
    int failed = 0;
    for (int w = 0; w < workers; w++) {
        if (wk[w].failed && !failed) { failed = 1; snprintf(pg->msg, sizeof pg->msg, "%s", wk[w].err); }
        free(wk[w].mine);
    }
    free(order);
    int rc = -1;
    if (!failed && !pg->cancel) {
        out_dir_of(pg, od, sizeof od);
        mkdir_(od);
        snprintf(outp, sizeof outp, "%s" SEP "%s.M60", od, stem);
        rc = write_pack(outp, n_seg, segs, n_slots);
        if (rc != 0) snprintf(pg->msg, sizeof pg->msg, "cannot write %s", outp);
        else snprintf(pg->msg, sizeof pg->msg, "%s.M60 written", stem);
    }
    for (int k = 0; k < n_slots; k++) {
        for (int i = 0; i < segs[k].n_frames; i++) free(segs[k].blob[i]);
        free(segs[k].first); free(segs[k].hash); free(segs[k].blob); free(segs[k].blob_len);
    }
    free(segs);
    return rc;
}

int packgen_run(PackGen *pg)
{
    pg->state = PG_RUNNING; pg->stems_done = 0; pg->stem_i = 0; pg->msg[0] = 0;
    char rife_dir[1100], rife[1300], model[1300], od[1100];
    if (pg->rife_dir[0]) snprintf(rife_dir, sizeof rife_dir, "%s", pg->rife_dir);
    else if (packgen_find_rife(rife_dir, sizeof rife_dir) != 0) {
        snprintf(pg->msg, sizeof pg->msg, "RIFE not found: put the rife folder from the release next to the game (or set DT_RIFE)");
        pg->state = PG_FAILED;
        return -1;
    }
    snprintf(rife, sizeof rife, "%s" SEP RIFE_EXE, rife_dir);
    snprintf(model, sizeof model, "%s" SEP RIFE_MODEL, rife_dir);
    out_dir_of(pg, od, sizeof od);
    mkdir_(od);
    if (!pg->tmp_dir[0]) snprintf(pg->tmp_dir, sizeof pg->tmp_dir, "%s" SEP ".packgen-tmp", od);
    mkdir_(pg->tmp_dir);
#ifdef _WIN32
    _putenv("FLOW_DUMP=1");
#else
    setenv("FLOW_DUMP", "1", 1);
#endif
    char gname[200];
    int gpu = pg->backend != PG_CPU && probe_gpu(pg, rife, model, gname, sizeof gname) == 0;
    if (pg->backend == PG_GPU && !gpu) {
        snprintf(pg->msg, sizeof pg->msg, "no usable Vulkan GPU");
        pg->state = PG_FAILED; rmdir_(pg->tmp_dir);
        return -1;
    }
    int workers = 1;
    if (gpu) snprintf(pg->backend_name, sizeof pg->backend_name, "GPU  %s", gname[0] ? gname : "Vulkan device 0");
    else {
        workers = pg->jobs > 0 ? pg->jobs : plat_cpu_count() / 2;
        if (workers < 1) workers = 1;
        if (workers > MAX_WORKERS) workers = MAX_WORKERS;
        snprintf(pg->backend_name, sizeof pg->backend_name, "CPU  %d processes", workers);
    }
    fprintf(stderr, "packgen: %s, %d file(s) -> %s\n", pg->backend_name, pg->n_stems, od);
    int rc = 0;
    for (int i = 0; i < pg->n_stems && !pg->cancel; i++) {
        pg->stem_i = i;
        snprintf(pg->msg, sizeof pg->msg, "%s", pg->stems[i]);
        if (build_one(pg, pg->stems[i], rife, model, gpu, workers) != 0) { if (!pg->cancel) { rc = -1; break; } }
        else { pg->stems_done++; fprintf(stderr, "packgen: %s\n", pg->msg); }
    }
    rmdir_(pg->tmp_dir);
    pg->state = pg->cancel ? PG_CANCELLED : rc ? PG_FAILED : PG_DONE;
    if (rc) fprintf(stderr, "packgen: failed: %s\n", pg->msg);
    return rc;
}
