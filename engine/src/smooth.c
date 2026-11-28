/* smooth.c - see smooth.h. */
#include "smooth.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "l96.h"

#define W 320
#define H 200
#define MAX_BLOB (4u << 20)

typedef struct {
    int loaded, n_frames, n_groups;
    uint32_t *first;       /* n_groups */
    uint8_t  *tab;         /* n_frames x 16 bytes */
} SegTab;

struct Smooth {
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

Smooth *smooth_new(const char *data_dir)
{
    Smooth *s = calloc(1, sizeof *s);
    if (!s) return NULL;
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
        snprintf(path, sizeof path, "%s/%s%s.S60", s->dir, dirs[i], stem);
        ok = l96_reader_open(path, &s->rd);
    }
    if (ok != 0) return -1;
    s->open = 1;
    s->size = s->rd.size(s->rd.ctx);
    uint8_t h[28];
    if (s->size < sizeof h || s->rd.read_at(s->rd.ctx, 0, h, sizeof h) != 0 || memcmp(h, SMOOTH_MAGIC, 8) != 0 ||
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

int smooth_prepare(Smooth *s, const char *stem, int valid, int seg, int group, int vf, int next_same,
                   const uint32_t *video, const uint32_t *scene)
{
    s->n_ready = 0;
    if (!g_dec || !s) return 0;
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
        if (n > size - p || g_dec(b + p, n, s->tmp) != 0) { g_stat[4]++; return 0; }
        p += n;
        uint32_t *o = s->frames[j];
        for (int q = 0; q < W * H; q++)
            o[q] = ((scene[q] ^ video[q]) & 0xFFFFFFu) ? scene[q] : ((s->tmp[q] & 0xFFFFFFu) | (video[q] & 0xFF000000u));
    }
    s->n_ready = (int)s->sub;
    g_stat[1]++;
    return s->n_ready;
}

const uint32_t *smooth_frame(const Smooth *s, int j)
{
    if (!s || j < 1 || j > s->n_ready) return NULL;
    g_stat[5]++;
    return s->frames[j - 1];
}
