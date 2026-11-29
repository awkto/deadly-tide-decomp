/* web_entry.inc - Emscripten entry points, included at the end of main.c (needs Player,
 * play_init/tick/finish, g_cx and the CombatOpts/SaveData types). JS registers the user's .L96
 * File objects in Module.l96Files (read lazily, never copied), then calls dt_start() from a click handler (browsers only
 * allow audio after a user gesture). */
#include <emscripten.h>

static Player g_player;
static int g_running;
static SaveData g_web_save;   /* in-memory pilot (save path ""), as main.c's --save none */

/* Lazy .L96 access: JS keeps name -> File in Module.l96Files; reads are File.slice().arrayBuffer()
 * (async, via Asyncify), so nothing is copied into MEMFS. */
EM_JS(int, js_l96_open, (const char *path), {
    var p = UTF8ToString(path), base = p.split('/').pop().toUpperCase();
    var f = Module.l96Files && Module.l96Files[base];
    if (!f) return -1;
    Module.l96Handles = Module.l96Handles || [];
    for (var i = 0; i < Module.l96Handles.length; i++)
        if (!Module.l96Handles[i]) { Module.l96Handles[i] = f; return i; }
    Module.l96Handles.push(f);
    return Module.l96Handles.length - 1;
})
EM_JS(double, js_l96_size, (int h), { return Module.l96Handles[h].size; })
EM_JS(void, js_l96_close, (int h), { Module.l96Handles[h] = null; })
/* Reads go through a block cache with sequential read-ahead: with server-hosted files (data/manifest.json) every
 * File.slice() is an HTTP Range request, and the game loop waits on it, so per-group reads stalled on network
 * round trips. Blocks are BLK bytes, fetched as runs in one request; after each read the next AHEAD blocks are
 * fetched in the background. LRU-capped at CAP bytes. Module.l96Stats counts reads, requests and wait time. */
EM_ASYNC_JS(int, js_l96_read, (int h, double off, void *buf, double n), {
    var BLK = 262144, AHEAD = 8, CAP = 96 * 1048576;
    var f = Module.l96Handles[h];
    var C = Module.l96Cache = Module.l96Cache || { map: new Map(), inflight: new Map(), bytes: 0, ids: 0 };
    var st = Module.l96Stats = Module.l96Stats || { reads: 0, requests: 0, bytes: 0, waitMs: 0, maxWaitMs: 0 };
    if (f.__dtId === undefined) f.__dtId = ++C.ids;
    var nblk = Math.ceil(f.size / BLK);
    function key(i) { return f.__dtId + ':' + i; }
    function fetchRun(i0, i1) {          /* blocks [i0, i1) in one request */
        var a = i0 * BLK, b = Math.min(i1 * BLK, f.size);
        st.requests++; st.bytes += b - a;
        var p = f.slice(a, b).arrayBuffer().then(function (ab) {
            if (ab.byteLength !== b - a) throw new Error('short read');
            for (var i = i0; i < i1; i++) {
                var o = (i - i0) * BLK, blk = new Uint8Array(ab.slice(o, Math.min(o + BLK, ab.byteLength)));
                C.map.set(key(i), blk); C.bytes += blk.length;
            }
            while (C.bytes > CAP && C.map.size) { var k = C.map.keys().next().value; C.bytes -= C.map.get(k).length; C.map.delete(k); }
        }).finally(function () { for (var i = i0; i < i1; i++) C.inflight.delete(key(i)); });
        for (var i = i0; i < i1; i++) C.inflight.set(key(i), p);
        return p;
    }
    function ensure(i0, i1) {            /* start fetches for missing blocks; return the promises to wait on */
        var waits = [], run = -1;
        for (var i = i0; i <= i1; i++) {
            var k = key(i), have = i < i1 && (C.map.has(k) || C.inflight.has(k));
            if (i < i1 && !have) { if (run < 0) run = i; continue; }
            if (run >= 0) { waits.push(fetchRun(run, i)); run = -1; }
            if (i < i1 && C.inflight.has(k)) waits.push(C.inflight.get(k));
        }
        return waits;
    }
    try {
        st.reads++;
        if (n <= 0) return 0;
        if (off + n > f.size) return -1;
        var first = Math.floor(off / BLK), last = Math.floor((off + n - 1) / BLK);
        var waits = ensure(first, last + 1);
        ensure(last + 1, Math.min(last + 1 + AHEAD, nblk)).forEach(function (p) { p.catch(function () {}); });
        if (waits.length) {
            var t0 = performance.now();
            await Promise.all(waits);
            var dt = performance.now() - t0; st.waitMs += dt; if (dt > st.maxWaitMs) st.maxWaitMs = dt;
        }
        for (var i = first, pos = 0; i <= last; i++) {
            var blk = C.map.get(key(i));
            if (!blk) { await fetchRun(i, i + 1); blk = C.map.get(key(i)); }   /* evicted meanwhile */
            C.map.delete(key(i)); C.map.set(key(i), blk);                     /* LRU touch */
            var s0 = i === first ? off - i * BLK : 0, s1 = Math.min(blk.length, off + n - i * BLK);
            HEAPU8.set(blk.subarray(s0, s1), buf + pos); pos += s1 - s0;
        }
        return 0;
    } catch (e) { console.error('l96 read failed', e); return -1; }
})

static int web_rd_read(void *ctx, uint64_t off, void *buf, size_t n)
{
    if (n == 0) return 0;
    return js_l96_read((int)(intptr_t)ctx, (double)off, buf, (double)n);
}
static uint64_t web_rd_size(void *ctx) { return (uint64_t)js_l96_size((int)(intptr_t)ctx); }
static void web_rd_close(void *ctx) { js_l96_close((int)(intptr_t)ctx); }

static int web_l96_open(const char *path, L96Reader *out)
{
    int h = js_l96_open(path);
    if (h < 0) return -1;
    out->ctx = (void *)(intptr_t)h;
    out->read_at = web_rd_read;
    out->size = web_rd_size;
    out->close = web_rd_close;
    return 0;
}

/* Smooth pack in-betweens are WebP: the browser decodes them (createImageBitmap), straight into XRGB. */
EM_ASYNC_JS(int, js_webp_decode, (const uint8_t *src, int n, uint32_t *dst), {
    var t0 = performance.now();
    try {
        var bmp = await createImageBitmap(new Blob([HEAPU8.slice(src, src + n)], { type: 'image/webp' }),
                                          { colorSpaceConversion: 'none', premultiplyAlpha: 'none' });
        if (bmp.width !== 320 || bmp.height !== 200) { bmp.close(); return -1; }
        var cv = Module.smCanvas || (Module.smCanvas = new OffscreenCanvas(320, 200));
        var cx = Module.smCtx || (Module.smCtx = cv.getContext('2d', { willReadFrequently: true }));
        cx.drawImage(bmp, 0, 0); bmp.close();
        var d = cx.getImageData(0, 0, 320, 200).data, o = HEAPU32, q = dst >> 2;
        for (var i = 0; i < 64000; i++) o[q + i] = (0xFF000000 | d[4 * i] << 16 | d[4 * i + 1] << 8 | d[4 * i + 2]) >>> 0;
        var st = Module.smStats || (Module.smStats = { n: 0, ms: 0, max: 0 }), dt = performance.now() - t0;
        st.n++; st.ms += dt; if (dt > st.max) st.max = dt;
        return 0;
    } catch (e) { console.error('webp decode failed', e); return -1; }
})
static int web_webp_decode(const uint8_t *data, size_t n, uint32_t *xrgb) { return js_webp_decode(data, (int)n, xrgb); }

/* 1 = show smooth-pack in-betweens (STEM.S60 among the files) from the next start. */
EMSCRIPTEN_KEEPALIVE
void dt_set_smooth(int on) { g_smooth = on != 0; smooth_set_decoder(web_webp_decode); }

/* Smooth counters (smooth_stat): 0 ticks, 1 smoothed, 2 hash mismatches, 3 none, 4 errors. */
EMSCRIPTEN_KEEPALIVE
unsigned dt_smooth_stat(int i) { return i == 6 ? g_between : smooth_stat(i); }   /* 6: in-between scenes shown */

EMSCRIPTEN_KEEPALIVE
void dt_set_smooth_src(int src) { g_smooth_src_req = (src >= 0 && src <= 2 ? src : 1) + 1; }   /* applied by play_tick (live) */

EMSCRIPTEN_KEEPALIVE
void dt_set_hud(int mode) { g_hud = mode >= GAME_HUD_PIXEL && mode <= GAME_HUD_ALT ? mode : -1; if (g_hud >= 0) g_hud_req = g_hud + 1; }

EMSCRIPTEN_KEEPALIVE
void dt_skip(void) { g_skip_req = 1; }   /* the page's Skip button: as Enter */

EMSCRIPTEN_KEEPALIVE
int dt_can_skip(void) { return g_can_skip; }

EMSCRIPTEN_KEEPALIVE
unsigned dt_frames(void) { return g_presented; }

/* Display-rate presents (scene + UI layer redraws), for measuring. */
EMSCRIPTEN_KEEPALIVE
unsigned dt_presents(void) { return g_presents; }

/* Scene filter: 0 nearest, 1 linear, 2 smooth; -1 = follow the launcher's GRAPHIC QUALITY. */
EMSCRIPTEN_KEEPALIVE
void dt_set_filter(int f)
{
    g_filter_cli = f < -1 ? -1 : f > 2 ? 2 : f;
    if (g_filter_cli >= 0) plat_set_filter(g_filter_cli);
}

EMSCRIPTEN_KEEPALIVE
int dt_segment_count(const char *path)
{
    l96_set_open_fn(web_l96_open);
    L96File f;
    if (l96_open(&f, path) != 0) return -1;
    int n = (int)f.n_segments;
    l96_close(&f);
    return n;
}

/* Start a windowed run, set up exactly like main()'s native path: combat on, SDL mouse input,
 * the default pilot "Player", an in-memory save, and the registry difficulty (0 easy, 1 normal,
 * 2 hard -- see --difficulty). `level` is a file stem/name (e.g. LEVEL01 or LOGOS); it is used
 * only when start_mode is 0.
 *
 * start_mode: 0 = play `level` from segment `seg`; 1 = the full game from LOGOS; 2 = demo
 * (attract mode, if main.c has --demo: LOGOS, bot + god, any key/click ends it). */
EMSCRIPTEN_KEEPALIVE
int dt_start(const char *level, int seg, int difficulty, int start_mode)
{
    if (g_running) return -1;
    if (difficulty < 0 || difficulty > 2) difficulty = 1;
    if (start_mode < 0 || start_mode > 2) start_mode = 0;

    /* CombatOpts: off, bot, idle, spray, god, demo, difficulty, max_deaths, verbose. */
    g_cx = (CombatOpts){ 0, 0, 0, 0, 0, 0, difficulty, 0, 0 };

    static char lvl[64];
    const char *stem = level;
    int from = seg;
    if (start_mode == 1 || start_mode == 2) { stem = "LOGOS"; from = 0; }
    if (start_mode == 2) { g_cx.demo = 1; g_cx.god = 1; g_cx.bot = 1; }
    snprintf(lvl, sizeof lvl, "%s", stem);

    /* main.c's headless-only helpers/counters are compiled into this translation unit but have
     * no web use; reference them so the web build stays warning-free. */
    (void)parse_keys;
    (void)stop_level_reached;
    (void)g_demo_loops;

    ChainOpts co;
    memset(&co, 0, sizeof co);
    co.data_dir = "";
    co.level = lvl;
    co.from_seg = from;
    co.one_level = 0;
    co.seed = (uint32_t)emscripten_get_now();
    co.demo = g_cx.demo;

    /* Pilot progress in memory: no persistence, but the chain still reads it for the hub lock
     * and save points, exactly as main() does with --save none. */
    save_load(&g_web_save, "", "Player");
    g_web_save.difficulty = difficulty;
    co.save = g_cx.demo ? NULL : &g_web_save;   /* attract mode is not the pilot's progress */

    l96_set_open_fn(web_l96_open);
    if (play_init(&g_player, &co, 2, 0, 1) != 0) return -2;
    g_running = 1;
    /* Asyncify: L96 reads suspend the wasm stack, so no set_main_loop; yield to the browser each
     * tick instead. Frame pacing is driven by the audio clock inside play_tick, as natively. */
    while (!play_tick(&g_player)) emscripten_sleep(1);
    int rc = play_finish(&g_player);
    g_running = 0;
    char js[96];
    snprintf(js, sizeof js, "if (Module.onPlayerDone) Module.onPlayerDone(%d)", rc);
    emscripten_run_script(js);   /* EM_ASM needs gnu mode; we build -std=c11 */
    return rc;
}

/* ---- Launcher (the original "Pilot Control Center", menu.c) ------------------------------
 * Pilots live in an INI in MEMFS (/save/deadlytide.ini, the same file the native build uses);
 * every successful save.c rewrite copies it to localStorage, and it is restored before the menu loads. */
#define WEB_SAVE_PATH "/save/deadlytide.ini"

EM_JS(void, js_save_restore, (const char *path), {
    var p = UTF8ToString(path);
    try { FS.mkdir('/save'); } catch (e) {}
    try {
        var v = localStorage.getItem('dt_save_ini');
        if (v) FS.writeFile(p, v); else { try { FS.unlink(p); } catch (e) {} }
    } catch (e) { console.warn('save restore failed', e); }
})
EM_JS(void, js_save_persist, (const char *path), {
    try { localStorage.setItem('dt_save_ini', FS.readFile(UTF8ToString(path), { encoding: 'utf8' })); }
    catch (e) { console.warn('save persist failed', e); }
})

/* Read a whole registered File (e.g. DT.EXE) into a malloc'd buffer; NULL if not registered / unreadable. */
static uint8_t *web_slurp(const char *name, size_t *n)
{
    L96Reader r;
    if (web_l96_open(name, &r) != 0) return NULL;
    size_t sz = (size_t)web_rd_size(r.ctx);
    uint8_t *b = sz ? malloc(sz) : NULL;
    if (b && web_rd_read(r.ctx, 0, b, sz) != 0) { free(b); b = NULL; }
    web_rd_close(r.ctx);
    *n = b ? sz : 0;
    return b;
}

/* Run the launcher until EXIT -> YES (menu -> game -> menu, as native run_menu). Returns 0, or <0 on
 * error (-1 busy, -2 DT.EXE missing, -3 launcher failed). */
EMSCRIPTEN_KEEPALIVE
int dt_launcher(void)
{
    if (g_running) return -1;
    size_t n;
    uint8_t *exe = web_slurp("DT.EXE", &n);
    if (!exe) return -2;
    (void)parse_keys;
    (void)stop_level_reached;
    (void)g_demo_loops;
    g_running = 1;
    l96_set_open_fn(web_l96_open);
    js_save_restore(WEB_SAVE_PATH);
    save_set_hook(js_save_persist);
    ChainOpts co;
    memset(&co, 0, sizeof co);
    co.data_dir = "";
    co.seed = (uint32_t)emscripten_get_now();
    int rc = menu_session(&co, exe, n, WEB_SAVE_PATH, 2, 0, 1);
    free(exe);
    g_running = 0;
    emscripten_run_script("if (Module.onLauncherDone) Module.onLauncherDone()");
    return rc ? -3 : 0;
}

int main(void) { return 0; }   /* runtime stays alive; JS drives dt_start() */
