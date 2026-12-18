/*
 * Layer split for the Mega Drive 3D frontend.
 *
 * The VDP composites Plane B, Plane A (or the Window, which takes Plane A's
 * place on the columns it covers) and the sprites into one line.  To push each
 * of those back by its own amount in stereo, the frontend needs them apart, so
 * vdp_render.c is patched to keep a copy of each one before it is merged.
 *
 * Output, for every displayed line, is one RGB565 row and one coverage row per
 * layer.  Coverage is zero where the layer is transparent; elsewhere it is the
 * pixel's place in the VDP's own priority order, so the highest value at a
 * pixel is the one the real hardware would show:
 *
 *     backdrop  <  B low  <  A low  <  sprite low  <  B high  <  A high  <  sprite high
 *
 * The Window uses Plane A's values, since it is drawn in Plane A's place.
 */

#ifndef VR_LAYERS_H
#define VR_LAYERS_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

enum
{
  VR_LAYER_B = 0,
  VR_LAYER_A,
  VR_LAYER_WINDOW,
  VR_LAYER_SPRITES,
  VR_LAYER_COUNT
};

#define VR_COVER_B_LOW       10
#define VR_COVER_A_LOW       20
#define VR_COVER_SPRITE_LOW  30
#define VR_COVER_B_HIGH      40
#define VR_COVER_A_HIGH      50
#define VR_COVER_SPRITE_HIGH 60

#define VR_MAX_LINES 256

typedef struct
{
  /* Set by the frontend. */
  int enabled;
  int pitch;                       /* pixels per row of every buffer below */
  int max_lines;                   /* rows available */
  uint16 *rgb[VR_LAYER_COUNT];
  uint8  *cover[VR_LAYER_COUNT];
  uint8  *depth;                   /* winning cover value of the composite */

  /* Set by the core, per frame.  Cleared by the frontend before each frame. */
  int frame_ok;                    /* every displayed line could be split */
  int used[VR_LAYER_COUNT];        /* pixels each layer covered */

  /* Horizontal scroll of each displayed line, Plane A and Plane B, as the
     game wrote it.  Games draw their parallax by scrolling bands of lines at
     different speeds, so how fast a line scrolls against the rest says how
     far away the game means it to be. */
  uint16 scroll_a[VR_MAX_LINES];
  uint16 scroll_b[VR_MAX_LINES];
} vr_layers_t;

extern vr_layers_t vr_layers;

#ifdef __cplusplus
}
#endif

#endif /* VR_LAYERS_H */
