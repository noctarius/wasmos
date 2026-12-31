/* vello_scene.h - the Vello playground's welcome scene, drawn through
 * libvector (wasmos/libvector.h). Built into vello_anim on WASMOS and into its
 * host oracle (LIBVECTOR_HOST), so both draw the same frame for the same
 * time. */
#ifndef VELLO_SCENE_H
#define VELLO_SCENE_H

#include <stdint.h>

#include "wasmos/libvector.h"

/* Draw the scene at `time_s` seconds into a `width` x `height` canvas and
 * render it: a vertical gradient, a ring of twelve circles turning at three
 * radians per second, a translucent rounded card with an outline, and
 * "Hello, Vello!" centred on it in `font` at 30 px. */
void vello_scene_draw(wasmos_vector_canvas_t* c, const wasmos_vector_font_t* font, double width,
                      double height, double time_s);

/* FNV-1a (32-bit) over `n` bytes. */
uint32_t vello_scene_fnv1a(const uint8_t* p, unsigned long n);

#endif /* VELLO_SCENE_H */
