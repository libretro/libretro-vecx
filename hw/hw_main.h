/* hw_main.h: the hardware renderers, as libretro.c sees them. */
#ifndef VHW_MAIN_H
#define VHW_MAIN_H

#include "libretro.h"
#include "../vecx.h"

/* what the core options say; read at every frame */
typedef struct vhw_settings
{
   float scale_x, scale_y, shift_x, shift_y;
   float line_width;          /* in the Vectrex's units */
   float line_brightness;     /* 255 draws the brightest vector at half */
   float glow_width;          /* times the line's */
   float glow_max;            /* the most the glow may add, 0 to 1; 0 is off */
   float tint[3];
   unsigned width, height;    /* the frame, unless an upscaler asks otherwise */
} vhw_settings_t;

extern vhw_settings_t vhw_settings;

/* In retro_load_game: asks the frontend for the context of the renderer
 * the option names.  0: software draws. */
int  vhw_negotiate(retro_environment_t environ_cb, retro_log_printf_t log, const char *renderer);
/* Whether the one selected can draw HDR10, and that it is to */
int  vhw_can_hdr(void);
void vhw_set_hdr(float paper_white, float peak, unsigned gamut);
/* A renderer was selected: retro_run is to hand over hardware frames once
 * the context is up, which it is unless vhw_failed() */
int  vhw_selected(void);
int  vhw_failed(void);
/* Draws the list.  The lists are the emulator's own, read where they lie:
 * the one just finished, and the one before it for what has moved.
 * 0: there is no new frame. */
int  vhw_draw(const vector_t *list, long count, const vector_t *before, long before_count);
/* The size of the frame vhw_draw drew last */
void vhw_frame_size(unsigned *width, unsigned *height);
/* The frontend's upscaler set that size */
int  vhw_upscaling(void);
/* Nothing of the last frame applies to the next: a reset, a state load */
void vhw_cut(void);
/* The game is gone */
void vhw_unload(void);

#endif
