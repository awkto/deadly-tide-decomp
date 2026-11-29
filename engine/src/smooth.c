/* smooth.c - see smooth.h. */
#include "smooth.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "l96.h"
#include "../third_party/tinf/tinf.h"

#define W 320
#define H 200
#define MAX_BLOB (4u << 20)

typedef struct {
    int loaded, n_frames, n_groups;
    uint32_t *first;       /* n_groups */
    uint8_t  *tab;         /* n_frames x 16 bytes */
} SegTab;

struct Smooth {
    int  motion;           /* reads STEM.M60 motion packs (smooth_new_motion) instead of STEM.S60 */
    char dir[1024];
    char stem[16];         /* pack currently open ("" none); tried[] remembers a missing one */
    int  missing;
    L96Reader rd;
    int  open;
    uint64_t size;
    uint32_t n_seg, sub;
    uint8_t *segdir;       /* n_seg x 16 */
    SegTab  *segs;
    uint8_t *blob;
    int n_ready;
    /* motion packs: records kept, each in-between rebuilt when first asked for (smooth_frame) */
    const uint8_t *rec[SMOOTH_MAX_SUB];
    uint8_t recbuf[SMOOTH_MAX_SUB][MOTION_REC];   /* unpacked records */
    int built[SMOOTH_MAX_SUB];
    const uint32_t *f0, *f1;
    uint32_t *frames[SMOOTH_MAX_SUB];
    uint32_t *tmp;
};

static SmoothDecodeFn g_dec;
static unsigned g_stat[6];

void smooth_set_decoder(SmoothDecodeFn fn) { g_dec = fn; }
int smooth_available(void) { return g_dec != NULL; }
unsigned smooth_stat(int i) { return i >= 0 && i < 6 ? g_stat[i] : 0; }

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }

Smooth *smooth_new(const char *data_dir) { return smooth_new_kind(data_dir, 0); }
Smooth *smooth_new_motion(const char *data_dir) { return smooth_new_kind(data_dir, 1); }

Smooth *smooth_new_kind(const char *data_dir, int motion)
{
    Smooth *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->motion = motion;
    snprintf(s->dir, sizeof s->dir, "%s", data_dir ? data_dir : ".");
    for (int i = 0; i < SMOOTH_MAX_SUB; i++) s->frames[i] = malloc(W * H * sizeof(uint32_t));
    s->tmp = malloc(W * H * sizeof(uint32_t));
    return s;
}

static void close_pack(Smooth *s)
{
    if (s->open && s->rd.close) s->rd.close(s->rd.ctx);
    if (s->segs) for (uint32_t i = 0; i < s->n_seg; i++) { free(s->segs[i].first); free(s->segs[i].tab); }
    free(s->segs); free(s->segdir);
    s->segs = NULL; s->segdir = NULL; s->open = 0; s->n_seg = 0;
}

void smooth_free(Smooth *s)
{
    if (!s) return;
    close_pack(s);
    for (int i = 0; i < SMOOTH_MAX_SUB; i++) free(s->frames[i]);
    free(s->tmp); free(s->blob);
    free(s);
}

static int open_pack(Smooth *s, const char *stem)
{
    close_pack(s);
    snprintf(s->stem, sizeof s->stem, "%s", stem);
    s->missing = 1;
    const char *dirs[] = { "", "cd1/", "cd2/", "cd3/", "cd4/", "smooth/" };
    char path[1200];
    int ok = -1;
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs && ok != 0; i++) {
        snprintf(path, sizeof path, "%s/%s%s.%s", s->dir, dirs[i], stem, s->motion ? "M60" : "S60");
        ok = l96_reader_open(path, &s->rd);
    }
    if (ok != 0) return -1;
    s->open = 1;
    s->size = s->rd.size(s->rd.ctx);
    uint8_t h[28];
    if (s->size < sizeof h || s->rd.read_at(s->rd.ctx, 0, h, sizeof h) != 0 || memcmp(h, s->motion ? MOTION_MAGIC : SMOOTH_MAGIC, 8) != 0 ||
        rd32(h + 8) != SMOOTH_VERSION || rd32(h + 20) != W || rd32(h + 24) != H) goto bad;
    s->n_seg = rd32(h + 12); s->sub = rd32(h + 16);
    if (s->sub < 1 || s->sub > SMOOTH_MAX_SUB || s->n_seg > 4096 || 28 + (uint64_t)s->n_seg * 16 > s->size) goto bad;
    s->segdir = malloc((size_t)s->n_seg * 16 + 1);
    s->segs = calloc(s->n_seg + 1, sizeof *s->segs);
    if (!s->segdir || !s->segs || s->rd.read_at(s->rd.ctx, 28, s->segdir, (size_t)s->n_seg * 16) != 0) goto bad;
    s->missing = 0;
    fprintf(stderr, "smooth: using %s (%u segments, %u in-betweens per frame)\n", path, s->n_seg, s->sub);
    return 0;
bad:
    fprintf(stderr, "smooth: %s is not a valid pack\n", path);
    close_pack(s);
    return -1;
}

static SegTab *seg_tab(Smooth *s, int seg)
{
    if (seg < 0 || (uint32_t)seg >= s->n_seg) return NULL;
    SegTab *t = &s->segs[seg];
    if (t->loaded) return t->tab ? t : NULL;
    t->loaded = 1;
    const uint8_t *d = s->segdir + 16 * (size_t)seg;
    uint64_t off = rd64(d);
    uint32_t nf = rd32(d + 8), ng = rd32(d + 12);
    if (!off || !nf || !ng || nf > 1u << 20 || ng > 1u << 16 || off + 4ull * ng + 16ull * nf > s->size) return NULL;
    t->first = malloc(4 * (size_t)ng);
    t->tab = malloc(16 * (size_t)nf);
    uint8_t *tmp = malloc(4 * (size_t)ng);
    if (!t->first || !t->tab || !tmp || s->rd.read_at(s->rd.ctx, off, tmp, 4 * (size_t)ng) != 0 ||
        s->rd.read_at(s->rd.ctx, off + 4ull * ng, t->tab, 16 * (size_t)nf) != 0) {
        free(tmp); free(t->first); free(t->tab); t->first = NULL; t->tab = NULL; return NULL;
    }
    for (uint32_t k = 0; k < ng; k++) t->first[k] = rd32(tmp + 4 * k);
    free(tmp);
    t->n_frames = (int)nf; t->n_groups = (int)ng;
    return t;
}

/* A motion record (smooth.h): RIFE's flow and blend mask on a 40x25 grid. Rebuild the in-between the way
 * RIFE v4 makes it: out = warp(f0, flow 0/1) * mask + warp(f1, flow 2/3) * (1 - mask), with the frames
 * zero-padded to 320x224 (RIFE pads to 32n), bilinear sampling clamped to that area, the grid scaled up
 * bilinearly (pixel centres). Fixed point (1/256 px, two colour channels per multiply): this runs three
 * times a tick, on the browser's main thread too; within a level or two of the float version. */
#define FX_PH 224
static inline uint32_t lerp_px(uint32_t a, uint32_t b, uint32_t w)   /* w = weight of b, 0..256 */
{
    uint32_t rb = ((a & 0xff00ffu) * (256 - w) + (b & 0xff00ffu) * w + 0x800080u) >> 8 & 0xff00ffu;
    uint32_t g  = ((a & 0x00ff00u) * (256 - w) + (b & 0x00ff00u) * w + 0x008000u) >> 8 & 0x00ff00u;
    return rb | g;
}

static uint32_t sample_edge(const uint32_t *img, int sx, int sy)
{
    int x0 = sx >> 8, y0 = sy >> 8;          /* arithmetic shift: floor */
    uint32_t ax = (uint32_t)sx & 255, ay = (uint32_t)sy & 255;
    int x1 = x0 + 1, y1 = y0 + 1;
    x0 = x0 < 0 ? 0 : x0 > W - 1 ? W - 1 : x0; x1 = x1 < 0 ? 0 : x1 > W - 1 ? W - 1 : x1;
    y0 = y0 < 0 ? 0 : y0 > FX_PH - 1 ? FX_PH - 1 : y0; y1 = y1 < 0 ? 0 : y1 > FX_PH - 1 ? FX_PH - 1 : y1;
    const uint32_t *r0 = y0 < H ? img + y0 * W : NULL, *r1 = y1 < H ? img + y1 * W : NULL;
    uint32_t top = r0 ? lerp_px(r0[x0], r0[x1], ax) : 0, bot = r1 ? lerp_px(r1[x0], r1[x1], ax) : 0;
    return lerp_px(top, bot, ay);
}

static inline uint32_t sample_fx(const uint32_t *img, int sx, int sy)
{
    int x0 = sx >> 8, y0 = sy >> 8;
    if ((unsigned)x0 >= W - 1 || (unsigned)y0 >= H - 1) return sample_edge(img, sx, sy);
    const uint32_t *r = img + y0 * W + x0;
    uint32_t ax = (uint32_t)sx & 255;
    return lerp_px(lerp_px(r[0], r[1], ax), lerp_px(r[W], r[W + 1], ax), (uint32_t)sy & 255);
}

static void motion_rebuild(const uint8_t *rec, const uint32_t *f0, const uint32_t *f1, uint32_t *out)
{
    static int cx0[W], cx1[W], cfx[W];       /* grid columns either side of each pixel, weight of the right one 0..256 */
    static int init;
    if (!init) {
        for (int x = 0; x < W; x++) {
            float gx = ((float)x + 0.5f) * ((float)MOTION_GW / W) - 0.5f;
            int g0 = (int)floorf(gx);
            float f = gx - (float)g0;
            g0 = g0 < 0 ? 0 : g0 > MOTION_GW - 1 ? MOTION_GW - 1 : g0;
            cx0[x] = g0; cx1[x] = g0 + 1 > MOTION_GW - 1 ? MOTION_GW - 1 : g0 + 1;
            cfx[x] = (int)((f < 0 ? 0 : f > 1 ? 1 : f) * 256.0f + 0.5f);
        }
        init = 1;
    }
    const uint8_t *fl[4], *mk = rec + 4 * MOTION_GW * MOTION_GH;
    for (int c = 0; c < 4; c++) fl[c] = rec + c * MOTION_GW * MOTION_GH;
    for (int y = 0; y < H; y++) {
        float gy = ((float)y + 0.5f) * ((float)MOTION_GH / H) - 0.5f;
        int gy0 = (int)floorf(gy);
        float fy = gy - (float)gy0;
        gy0 = gy0 < 0 ? 0 : gy0 > MOTION_GH - 1 ? MOTION_GH - 1 : gy0;
        int gy1 = gy0 + 1 > MOTION_GH - 1 ? MOTION_GH - 1 : gy0 + 1;
        int wy = (int)((fy < 0 ? 0 : fy > 1 ? 1 : fy) * 256.0f + 0.5f);
        /* the five planes interpolated along y for this row, once per grid column, times 256: flow in
         * 1/256 px x 64 (it is stored in 1/4 px), mask 0..255 x 256 */
        int row[5][MOTION_GW];
        for (int c = 0; c < 5; c++)
            for (int gx = 0; gx < MOTION_GW; gx++) {
                int a, b;
                if (c < 4) { a = ((const int8_t *)fl[c])[gy0 * MOTION_GW + gx]; b = ((const int8_t *)fl[c])[gy1 * MOTION_GW + gx]; }
                else { a = mk[gy0 * MOTION_GW + gx]; b = mk[gy1 * MOTION_GW + gx]; }
                row[c][gx] = (a * (256 - wy) + b * wy) * (c < 4 ? 64 : 1);
            }
        int py = y << 8;
        uint32_t *o = out + y * W;
        for (int x = 0; x < W; x++) {
            int g0 = cx0[x], g1 = cx1[x], w = cfx[x], v = 256 - w, px = x << 8;
            /* (.. + 32768) >> 16: round the two 256x weights away */
            uint32_t a = sample_fx(f0, px + ((row[0][g0] * v + row[0][g1] * w + 32768) >> 16), py + ((row[1][g0] * v + row[1][g1] * w + 32768) >> 16));
            uint32_t b = sample_fx(f1, px + ((row[2][g0] * v + row[2][g1] * w + 32768) >> 16), py + ((row[3][g0] * v + row[3][g1] * w + 32768) >> 16));
            int m = (row[4][g0] * v + row[4][g1] * w + 32768) >> 16;   /* 0..255 */
            m += m >> 7;                                                /* 0..256 */
            o[x] = lerp_px(b, a, (uint32_t)m);
        }
    }
}

/* A stored motion record: MOTION_REC bytes as is, or (any other length) raw deflate of the record with
 * each plane delta coded (every byte minus its left neighbour, the first column minus the one above). */
static int motion_unpack(const uint8_t *src, uint32_t n, uint8_t *rec)
{
    if (n == MOTION_REC) { memcpy(rec, src, MOTION_REC); return 0; }
    unsigned len = MOTION_REC;
    if (tinf_uncompress(rec, &len, src, n) != TINF_OK || len != MOTION_REC) return -1;
    for (int c = 0; c < 5; c++) {
        uint8_t *a = rec + c * MOTION_GW * MOTION_GH;
        for (int y = 0; y < MOTION_GH; y++) {
            uint8_t *r = a + y * MOTION_GW;
            if (y) r[0] = (uint8_t)(r[0] + r[-MOTION_GW]);
            for (int x = 1; x < MOTION_GW; x++) r[x] = (uint8_t)(r[x] + r[x - 1]);
        }
    }
    return 0;
}

int smooth_prepare(Smooth *s, const char *stem, int valid, int seg, int group, int vf, int next_same,
                   const uint32_t *video, const uint32_t *next_video)
{
    if (!s) return 0;
    s->n_ready = 0;
    if (s->motion ? !next_video : !g_dec) return 0;
    g_stat[0]++;
    if (!valid || !next_same || !stem || !stem[0]) { g_stat[3]++; return 0; }
    if (strcmp(stem, s->stem) != 0) open_pack(s, stem);
    if (!s->open) { g_stat[3]++; return 0; }
    SegTab *t = seg_tab(s, seg);
    if (!t || group < 0 || group >= t->n_groups) { g_stat[3]++; return 0; }
    uint32_t i = t->first[group] + (uint32_t)vf;
    if (i >= (uint32_t)t->n_frames) { g_stat[3]++; return 0; }
    const uint8_t *e = t->tab + 16 * (size_t)i;
    uint32_t size = rd32(e + 4);
    uint64_t off = rd64(e + 8);
    if (!size) { g_stat[3]++; return 0; }
    if (rd32(e) != smooth_hash(video, W * H)) { g_stat[2]++; return 0; }
    if (size > MAX_BLOB || off + size > s->size) { g_stat[4]++; return 0; }
    uint8_t *b = realloc(s->blob, size);
    if (!b) { g_stat[4]++; return 0; }
    s->blob = b;
    if (s->rd.read_at(s->rd.ctx, off, b, size) != 0) { g_stat[4]++; return 0; }
    size_t p = 0;
    for (uint32_t j = 0; j < s->sub; j++) {
        if (p + 4 > size) { g_stat[4]++; return 0; }
        uint32_t n = rd32(b + p); p += 4;
        if (n > size - p) { g_stat[4]++; return 0; }
        if (s->motion) {
            if (motion_unpack(b + p, n, s->recbuf[j]) != 0) { g_stat[4]++; return 0; }
            s->rec[j] = s->recbuf[j]; s->built[j] = 0;
            p += n;
            continue;
        } else if (g_dec(b + p, n, s->tmp) != 0) { g_stat[4]++; return 0; }
        p += n;
        memcpy(s->frames[j], s->tmp, sizeof(uint32_t) * W * H);
    }
    s->f0 = video; s->f1 = next_video;   /* valid until the next tick (chain_video_tick) */
    s->n_ready = (int)s->sub;
    g_stat[1]++;
    return s->n_ready;
}

int smooth_motion_mesh(const Smooth *s, int j, MotionVert *v, const uint32_t **f0, const uint32_t **f1)
{
    if (!s || !s->motion || j < 1 || j > s->n_ready) return 0;
    const uint8_t *rec = s->rec[j - 1];
    const int8_t *fl = (const int8_t *)rec;
    const uint8_t *mk = rec + 4 * MOTION_GW * MOTION_GH;
    for (int my = 0; my < MOTION_MH; my++) {
        float y = my == 0 ? 0.0f : my == MOTION_MH - 1 ? (float)H : ((float)(my - 1) + 0.5f) * ((float)H / MOTION_GH);
        int gy = my - 1 < 0 ? 0 : my - 1 > MOTION_GH - 1 ? MOTION_GH - 1 : my - 1;
        for (int mx = 0; mx < MOTION_MW; mx++) {
            float x = mx == 0 ? 0.0f : mx == MOTION_MW - 1 ? (float)W : ((float)(mx - 1) + 0.5f) * ((float)W / MOTION_GW);
            int gx = mx - 1 < 0 ? 0 : mx - 1 > MOTION_GW - 1 ? MOTION_GW - 1 : mx - 1;
            int i = gy * MOTION_GW + gx, n = MOTION_GW * MOTION_GH;
            MotionVert *o = &v[my * MOTION_MW + mx];
            o->x = x; o->y = y;
            o->u0 = (x + (float)fl[i] * 0.25f) / W;         o->v0 = (y + (float)fl[n + i] * 0.25f) / H;
            o->u1 = (x + (float)fl[2 * n + i] * 0.25f) / W; o->v1 = (y + (float)fl[3 * n + i] * 0.25f) / H;
            o->a = (float)mk[i] / 255.0f;
        }
    }
    *f0 = s->f0; *f1 = s->f1;
    return 1;
}

int smooth_is_motion(const Smooth *s) { return s && s->motion; }

void smooth_build(Smooth *s, int j)
{
    if (!s || !s->motion || j < 1 || j > s->n_ready || s->built[j - 1]) return;
    motion_rebuild(s->rec[j - 1], s->f0, s->f1, s->frames[j - 1]);
    s->built[j - 1] = 1;
}

const uint32_t *smooth_frame(Smooth *s, int j)
{
    if (!s || j < 1 || j > s->n_ready) return NULL;
    smooth_build(s, j);
    g_stat[5]++;
    return s->frames[j - 1];
}
