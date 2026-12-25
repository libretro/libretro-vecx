/*
 * hw_rhi.h: the line between what turns the Vectrex's list of vectors
 * into quads (hw_main.c) and the renderers that draw them (hw_gl.c,
 * hw_vk.c, hw_d3d9.c, hw_d3d11.c, hw_d3d12.c, hw_dk.c, hw_metal.c).
 *
 * A frame is one stream of quads, written straight into memory the
 * renderer lends, drawn twice: wide and dim for the glow, then narrow
 * for the lines.  How wide is the vertex shader's doing, so both come
 * from the same vertices.
 */
#ifndef VHW_RHI_H
#define VHW_RHI_H

#ifdef __cplusplus
extern "C" {
#endif

/* 16 bytes, four to a quad: triangles 0 1 2 and 2 1 3.  Every field is
 * normalized when a shader reads it. */
typedef struct vhw_vertex
{
   short x, y;                /* where the beam was, in the Vectrex's units less VHW_CENTRE */
   short ox, oy;              /* the way out to the quad's corner, VHW_OFFSET to a half width */
   unsigned char intensity;   /* 1..127 */
   unsigned char u, v;        /* 0, 1 or 2: near side, middle, far side of the dot */
   unsigned char pad;
   short mx, my;              /* where this end was a frame ago, less where it is */
} vhw_vertex_t;

#define VHW_CENTRE 20480
#define VHW_OFFSET 16384.0f

/* Indices are 16 bit: more quads than this are drawn in pieces.  A test
 * asks for fewer. */
#ifndef VHW_QUADS_PER_DRAW
#define VHW_QUADS_PER_DRAW 16384u
#endif

/* what the shaders are given for a pass, as it lies in their block */
typedef struct vhw_pass
{
   float xform[4];            /* normalized position to clip space: scale xy, offset zw */
   float width[4];            /* normalized offset to clip space: scale xy; depth; 0 */
   float color[4];            /* normalized intensity to colour; what alpha takes */
   float motion[4];           /* normalized motion to pixels: scale xy */
} vhw_pass_t;

enum { VHW_GLOW = 0, VHW_LINE, VHW_PASSES };

typedef struct vhw_frame
{
   unsigned width, height;
   unsigned num_quads;
   int glow;                  /* 0: the glow is switched off */
   float clear_alpha;         /* 1 less the most the glow may add */
   vhw_pass_t pass[VHW_PASSES];   /* clip space +y up */
   float grade[16];           /* with vhw_hdr: encode.frag's */
   int upscale;               /* depth and motion go to the frontend's upscaler */
   int upscale_reset;
   float jitter_x, jitter_y;  /* pixels, +y down, already in xform */
} vhw_frame_t;

typedef struct vhw_backend
{
   const char *name;
   int upscaler;              /* can hand over depth and motion */
   int hdr;                   /* can draw HDR10, in the modes HW_CanHDR allows */
   /* the context is up: everything a draw needs is made here */
   int  (*init)(void);
   void (*deinit)(void);
   /* lend the frame's vertices, room for this many quads.  NULL: skip
    * the frame.  A stream too small is made again, an event that a
    * picture with more vectors than any before it brings about. */
   vhw_vertex_t *(*frame_begin)(unsigned width, unsigned height, unsigned quads);
   /* draw, and hand the image over.  video_refresh is the caller's. */
   void (*frame_end)(const vhw_frame_t *frame);
} vhw_backend_t;

/* which renderer, and for OpenGL which mode */
enum vhw_renderer
{
   VHW_SOFTWARE = 0,
   VHW_GL1,                   /* fixed function, client arrays */
   VHW_ARB2,                  /* ARB vertex and fragment programs */
   VHW_ES2,                   /* GLSL 1.10 / GLSL ES 1.00 */
   VHW_ES3,                   /* GLSL 3.30 core / GLSL ES 3.00 */
   VHW_ES31,                  /* GL 4.3 core / GLES 3.1: persistent stream */
   VHW_VULKAN,
   VHW_D3D9,
   VHW_D3D11,
   VHW_D3D12,
   VHW_DEKO3D,
   VHW_METAL
};

extern const vhw_backend_t vhw_backend_gl;
extern const vhw_backend_t vhw_backend_vk;
extern const vhw_backend_t vhw_backend_d3d9;
extern const vhw_backend_t vhw_backend_d3d11;
extern const vhw_backend_t vhw_backend_d3d12;
extern const vhw_backend_t vhw_backend_dk;
extern const vhw_backend_t vhw_backend_metal;

/* --- hw_main.c, for the renderers --------------------------------------- */

struct retro_hw_render_callback;
struct retro_hw_render_upscaler_interface;
extern struct retro_hw_render_callback vhw_render_cb;
extern const struct retro_hw_render_upscaler_interface *vhw_upscaler;
/* the frame goes out as HDR10: drawn into half floats and encoded */
extern int vhw_hdr;
/* OpenGL: the mode the context was made for, and what it turned out to be */
extern enum vhw_renderer vhw_gl_mode;
int  vhw_environ(unsigned cmd, void *data);
void vhw_log(const char *fmt, ...);
/* the indices of VHW_QUADS_PER_DRAW quads, six each */
void vhw_fill_indices(unsigned short *to);
/* the beam's dot, VHW_DOT_SIZE a side, one byte a pixel: [VHW_GLOW] is
 * the glow's softer one */
#define VHW_DOT_SIZE 32
extern const unsigned char *const vhw_dot[VHW_PASSES];

#ifdef __cplusplus
}
#endif

#endif
