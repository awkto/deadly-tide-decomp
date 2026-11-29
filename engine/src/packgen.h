/*
 * packgen.h - build motion packs (STEM.M60, smooth.h) from the player's own game files: the engine decodes
 * every video frame, runs RIFE (rife-ncnn-vulkan with tools/smooth/rife-flow-dump.patch, shipped as rife/
 * next to the executable) to get the interpolator's flow and blend mask, averages them to the 40x25 grid,
 * and writes the pack. Uses a real GPU (Vulkan) when there is one, otherwise several CPU processes.
 *
 * Native builds only (it starts processes). packgen_run blocks: call it on a thread (plat_thread) and read
 * the progress fields from the UI; set cancel to stop after the running segments.
 */
#ifndef DT_PACKGEN_H
#define DT_PACKGEN_H

#include <stddef.h>

#define PACKGEN_MAX_STEMS 32

enum { PG_IDLE, PG_RUNNING, PG_DONE, PG_FAILED, PG_CANCELLED };
enum { PG_AUTO, PG_CPU, PG_GPU };   /* backend wish */

typedef struct {
    /* settings (before packgen_run) */
    char data_dir[1024];       /* where the .L96 files are (also cd1..cd4/) */
    char out_dir[1024];        /* where the packs go; "" = DATA/smooth */
    char rife_dir[1024];       /* folder with rife-ncnn-vulkan and rife-v4.6/; "" = packgen_find_rife */
    char tmp_dir[1024];        /* scratch (frames, flow dumps); "" = OUT/.packgen-tmp */
    int  backend;              /* PG_AUTO / PG_CPU / PG_GPU */
    int  jobs;                 /* CPU processes (0 = cores / 2) */
    char stems[PACKGEN_MAX_STEMS][16];
    int  n_stems;
    /* progress (written by packgen_run, read by anyone) */
    volatile int  state;
    volatile int  cancel;
    volatile int  stem_i;      /* file being built, 0-based */
    volatile int  stems_done;
    volatile long frames_done, frames_total;   /* of the current file */
    char backend_name[96];     /* e.g. "GPU  NVIDIA GeForce RTX 3060" or "CPU  6 processes" */
    char msg[256];             /* last status line / the error */
} PackGen;

/* The rife folder next to the executable (or $DT_RIFE). 0 when found. */
int packgen_find_rife(char *dir, size_t n);
/* Every file that can carry a pack and exists in data_dir: LOGOS, INTRO, ... LEVEL15, EPILOG. Returns
 * the count; have[i] = 1 where STEM.M60 is already there. */
int packgen_list(const char *data_dir, char stems[][16], int *have, int max);
/* Build the packs for pg->stems. Blocking. 0 = all done. */
int packgen_run(PackGen *pg);

#endif
