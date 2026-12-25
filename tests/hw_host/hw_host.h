/* hw_host.h: what hw_host.c and its Vulkan and Direct3D sides share. */
#ifndef HW_HOST_H
#define HW_HOST_H

#include "libretro.h"

/* a row of HDR10 as 8-bit pixels, the peak at 255 */
void host_hdr_row(unsigned char *rgb, const void *row, unsigned w);
/* a half float */
float host_half(unsigned h);

/* The Vulkan frontend with no window: the render interface, a read back
 * of the image handed over (NULL: the frame is let go by, unread), and of
 * the upscaler's motion vectors, two floats a pixel */
int  host_vk_start(void);
int  host_vk_stop(void);
const struct retro_hw_render_interface *host_vk_interface(void);
int  host_vk_read(unsigned char *rgb, unsigned w, unsigned h);
int  host_vk_motion(const struct retro_hw_upscaler_inputs *in, float *to, unsigned w, unsigned h);

/* The Direct3D one, for 9, 11 and 12.  Built with mingw-w64, it runs
 * under Wine on Mesa's software rasterizers. */
int  host_d3d_start(enum retro_hw_context_type type);
int  host_d3d_stop(void);
void host_d3d_negotiate(const void *negotiation);
const struct retro_hw_render_interface *host_d3d_interface(void);
int  host_d3d_read(unsigned char *rgb, unsigned w, unsigned h);
int  host_d3d_motion(const struct retro_hw_upscaler_inputs *in, float *to, unsigned w, unsigned h);

/* Metal: on Metal itself on a Mac, and elsewhere on the stand-in for it
 * in metal/, going about frames as RetroArch's driver does
 * (gfx/drivers/metal.m).  Built in with HOST_METAL, alone. */
/* 1, 0 when it failed, -1 when the machine has no Metal device */
int  host_mtl_start(void);
/* before the core's context goes: nothing of the frontend's is on the GPU */
void host_mtl_leave(void);
int  host_mtl_stop(void);
const struct retro_hw_render_interface *host_mtl_interface(void);
/* what is drawn from now on is to be looked at, soon */
void host_mtl_draw(int on);
/* video_refresh with a picture, or with none: the last is shown again.
 * rgb: where the frame goes, or NULL.  0 when there was none to read. */
int  host_mtl_show(unsigned char *rgb, unsigned w, unsigned h);

/* deko3d, with devkitPro's own library and OpenGL for the GPU.  Built in
 * with HOST_DEKO3D. */
int  host_dk_start(void);
int  host_dk_stop(void);
const struct retro_hw_render_interface *host_dk_interface(void);
int  host_dk_read(unsigned char *rgb, unsigned w, unsigned h, int bottom_left);
/* the frontend shows again what it has */
void host_dk_repeat(void);

#endif
