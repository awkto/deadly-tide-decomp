/*
 * smooth.h - optional "smooth pack" playback: precomputed in-between video frames (e.g. RIFE, 15 -> 60 fps)
 * shown between the 15 Hz ticks. Non-original and never shipped: a pack is made from the user's own game
 * data (tools/smooth/). Format "DTS60" v1, little-endian, one file per level (LEVEL01.S60):
 *   header   char magic[8] = "DTS60\0\0\0"; u32 version = 1; u32 n_segments (the L96's); u32 sub (in-betweens
 *            per frame, 3); u32 width (320); u32 height (200)
 *   seg dir  n_segments x { u64 offset of the segment's table (0 = none); u32 n_frames; u32 n_groups }
 *   segment  n_groups x u32 first frame index of group k; then n_frames x { u32 hash of frame i; u32 size;
 *            u64 offset } where the blob is `sub` images (u32 length each, then WebP data) between frame i and
 *            frame i+1 at t = 1/(sub+1) .. sub/(sub+1); size 0 = none (last frame of a segment, cuts).
 * hash: smooth_hash() of the decoded 320x200 video frame (before sprites), so a frame the engine decoded
 * differently (another decoder state) is never smoothed with pictures that do not belong to it.
 */
#ifndef DT_SMOOTH_H
#define DT_SMOOTH_H

#include <stddef.h>
#include <stdint.h>

#define SMOOTH_MAGIC "DTS60\0\0\0"
#define SMOOTH_VERSION 1
#define SMOOTH_MAX_SUB 7

/* FNV-1a over the RGB bytes (alpha ignored) of n XRGB pixels. */
static inline uint32_t smooth_hash(const uint32_t *px, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        uint32_t p = px[i];
        h = (h ^ (p & 255)) * 16777619u;
        h = (h ^ (p >> 8 & 255)) * 16777619u;
        h = (h ^ (p >> 16 & 255)) * 16777619u;
    }
    return h;
}

struct Smooth;
typedef struct Smooth Smooth;

/* Decodes one WebP image into 320x200 XRGB8888; 0 = ok. Platform supplied (the browser decodes WebP
 * natively); without one smoothing is off. */
typedef int (*SmoothDecodeFn)(const uint8_t *data, size_t n, uint32_t *xrgb);
void smooth_set_decoder(SmoothDecodeFn fn);
int  smooth_available(void);

Smooth *smooth_new(const char *data_dir);
/* Motion packs (STEM.M60, MOTION_MAGIC; otherwise the same layout): each in-between is a MOTION_REC-byte
 * record, RIFE's flow and blend mask on a MOTION_GW x MOTION_GH grid (4 planes of int8 flow in 1/4 px:
 * frame-0 x, y, frame-1 x, y; then 1 plane of uint8 mask, 255 = all frame 0). The engine rebuilds the
 * picture from the tick's frame and the next one (smooth_prepare's next_video). No image data inside.
 * A record of any other stored length is packed: raw deflate of the record with each plane delta coded
 * (byte minus its left neighbour; the first column minus the byte above). */
#define MOTION_MAGIC "DTM60\0\0\0"
#define MOTION_GW 40
#define MOTION_GH 25
#define MOTION_REC (5 * MOTION_GW * MOTION_GH)
Smooth *smooth_new_motion(const char *data_dir);
/* GPU rebuild of a motion in-between: a (MOTION_GW + 2) x (MOTION_GH + 2) vertex grid over the 320x200 frame
 * (grid sample centres plus the frame edges). u0/v0 and u1/v1: where each vertex samples the tick's frame and
 * the next one (normalised 0..1); a: the blend mask (weight of the tick's frame). Draw the next frame's
 * mesh opaque, then the tick's frame's mesh with alpha a. f0 / f1: the two frames. 0 when not available. */
#define MOTION_MW (MOTION_GW + 2)
#define MOTION_MH (MOTION_GH + 2)
typedef struct { float x, y, u0, v0, u1, v1, a; } MotionVert;
int smooth_motion_mesh(const Smooth *s, int j, MotionVert *v, const uint32_t **f0, const uint32_t **f1);
Smooth *smooth_new_kind(const char *data_dir, int motion);
void    smooth_free(Smooth *s);

/* After a tick that showed a picture: prepare the in-betweens of the bare video that follow it (sprites
 * go on top with chain_draw_between). `video` is that tick's decoded frame (checked against the pack's
 * hash). Returns the number of in-betweens ready (0 = none: no pack for the
 * level, no entry, a hash mismatch, a cut, or the next tick leaves the segment). */
int smooth_prepare(Smooth *s, const char *stem, int valid, int seg, int group, int vf, int next_same,
                   const uint32_t *video, const uint32_t *next_video);
const uint32_t *smooth_frame(Smooth *s, int j);
/* Motion packs: rebuild in-between j now (smooth_frame does it when first asked). The player calls it right
 * after a present for the next one, so the work is done in the slack before it is due. */
void smooth_build(Smooth *s, int j);
int smooth_is_motion(const Smooth *s);   /* j = 1..n: in-between j of n+1 steps */

/* Counters: 0 ticks asked, 1 smoothed, 2 hash mismatches, 3 no entry / cut / last frame, 4 errors,
 * 5 in-betweens handed out (smooth_frame). */
unsigned smooth_stat(int i);

#endif
