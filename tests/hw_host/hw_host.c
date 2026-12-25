/*
 * hw_host.c: a headless libretro frontend for the renderers.
 *
 * It gives the core the context it asks for - OpenGL of any flavour
 * through EGL on Mesa's software rasterizer, Vulkan on lavapipe, built
 * for Windows Direct3D under Wine, and built for it Metal - runs the game that is in the
 * console's own ROM, and measures the frames.
 *
 *   hw_host <core> [frames=N] [out=prefix] [dump=a,b,c] [hash=1]
 *           [against=prefix [near=N] [off=N]] [driver=none|gl|core|vulkan|d3d11|deko3d|metal|...]
 *           [lend=N] [nodupe=1] [no1555=1] [no565=1] [upscale=WxH [follow=N]] [hdr=1] [unread=1]
 *           [without=start of a function's name] [set=key:value@frame ...] [save=N load=N] [press=N]
 *           [lose=N] [again=N] [close=1]
 *           [expect=text in the log] [option=value ...]
 *
 * lose: at that frame the context goes and another comes.  again: every
 * frame is run ahead, N times unseen and once shown, and taken back.  close:
 * against holds a pixel to what is next to it as well, for a GPU that
 * puts an edge a little beside where the other did.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#ifdef HOST_D3D
#include <windows.h>
#define dlopen(path, how) ((void *)LoadLibraryA(path))
#define dlsym(so, name)   ((void *)(uintptr_t)GetProcAddress((HMODULE)(so), name))
#define dlerror()         "it did not load"
#else
#include <dlfcn.h>
#endif
/* Metal's is built alone: a Mac has no EGL */
#if defined(HOST_D3D) || defined(HOST_METAL)
#define HOST_NO_GL
#else
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#endif

#include "hw_host.h"

#define MAX_VARS 32
#define MAX_SETS 8

static struct
{
   void (*init)(void);
   void (*deinit)(void);
   void (*set_environment)(retro_environment_t);
   void (*set_video_refresh)(retro_video_refresh_t);
   void (*set_audio_sample)(retro_audio_sample_t);
   void (*set_audio_sample_batch)(retro_audio_sample_batch_t);
   void (*set_input_poll)(retro_input_poll_t);
   void (*set_input_state)(retro_input_state_t);
   void (*get_system_av_info)(struct retro_system_av_info *);
   bool (*load_game)(const struct retro_game_info *);
   void (*unload_game)(void);
   void (*run)(void);
   size_t (*serialize_size)(void);
   bool (*serialize)(void *, size_t);
   bool (*unserialize)(const void *, size_t);
} core;

static const char *var_key[MAX_VARS], *var_val[MAX_VARS];
static int num_vars, vars_changed;
static struct { char key[64]; const char *val; unsigned at; } sets[MAX_SETS];
static int num_sets;

static struct retro_hw_render_callback hw;
static int have_hw;
static enum retro_pixel_format pixfmt = RETRO_PIXEL_FORMAT_0RGB1555;
static unsigned preferred = RETRO_HW_CONTEXT_DUMMY;
static struct retro_system_av_info av;
static unsigned frame_no, frames = 300, calls, pictures, failures;
static unsigned dumps[16], num_dumps, next_dump, dump_no, compared;
static const char *out_prefix = "frame", *against, *expect, *without;
static int near_enough = 3, off_most, saw_expected, want_hdr, no_dupe, no_1555, no_565, unread, want_hash;
static int press_at = -1, lose_at = -1, again, rehearsal, close_enough;
static uint32_t picture_hash = 2166136261u, sound_hash = 2166136261u;
static unsigned long sound_frames;
static unsigned char hdr_to8[1024];

#ifdef HOST_METAL
static int mtl_shown;       /* the frontend has a picture of the core's */
#endif

/* the memory lent to the software renderer: lend is how much longer than
 * the picture its rows are, in pixels, -1 not at all */
static int lend = -1;
static unsigned lent_w, lent_h, lent_used;
static unsigned char *lent;

/* the stand-in for the temporal upscaler */
static unsigned up_w, up_h, up_from, up_frames, up_bad, up_moving;
static struct retro_hw_upscaler_inputs up_inputs;
static int up_have;
static double up_warped, up_still;
static unsigned char *last_rgb;

static void fail(const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   printf("FAILED: ");
   vprintf(fmt, ap);
   printf("\n");
   va_end(ap);
   failures++;
}

static uint32_t hash_bytes(uint32_t h, const void *data, size_t n)
{
   const unsigned char *p = (const unsigned char *)data;
   while (n--)
      h = (h ^ *p++) * 16777619u;
   return h;
}

static void hdr_tables(void)
{
   int i;
   for (i = 0; i < 1024; i++)
   {
      double p    = pow(i / 1023.0, 1.0 / 78.84375), n = p - 0.8359375;
      double nits = 10000.0 * pow((n > 0.0 ? n : 0.0) / (18.8515625 - 18.6875 * p), 1.0 / 0.1593017578125);
      double v    = 255.0 * pow(nits / 1000.0, 1.0 / 2.4) + 0.5;
      hdr_to8[i]  = (unsigned char)(v > 255.0 ? 255.0 : v);
   }
}

void host_hdr_row(unsigned char *rgb, const void *row, unsigned w)
{
   unsigned x;
   for (x = 0; x < w; x++)
   {
      uint32_t p;
      memcpy(&p, (const char *)row + x * 4u, 4);
      rgb[x * 3]     = hdr_to8[p & 1023];
      rgb[x * 3 + 1] = hdr_to8[(p >> 10) & 1023];
      rgb[x * 3 + 2] = hdr_to8[(p >> 20) & 1023];
   }
}

float host_half(unsigned h)
{
   int e   = (int)(h >> 10) & 31;
   float m = (float)(h & 1023);
   float v = e ? (float)ldexp(1024.0 + m, e - 25) : (float)ldexp(m, -24);
   return (h & 0x8000) ? -v : v;
}

/* --- OpenGL ------------------------------------------------------------- */

#ifndef HOST_NO_GL
static EGLDisplay dpy = EGL_NO_DISPLAY;
static EGLContext ctx;
static GLuint fbo, fbo_tex;
static unsigned fbo_w, fbo_h;
static void (*pglGenFramebuffers)(GLsizei, GLuint *);
static void (*pglBindFramebuffer)(GLenum, GLuint);
static void (*pglFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
static GLenum (*pglCheckFramebufferStatus)(GLenum);
static void (*pglGenTextures)(GLsizei, GLuint *);
static void (*pglBindTexture)(GLenum, GLuint);
static void (*pglTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
static void (*pglTexParameteri)(GLenum, GLenum, GLint);
static void (*pglReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
static GLenum (*pglGetError)(void);
static void (*pglFinish)(void);

static uintptr_t get_fbo(void) { return fbo; }

/* Calls the core may not make while it draws: each asks the context, and
 * with a driver that works on another thread waits for its answer */
static int drawing;
static void (*real_get_integerv)(GLenum, GLint *);
static GLboolean (*real_is_enabled)(GLenum);
static GLenum (*real_get_error)(void);
static void ask_integerv(GLenum e, GLint *v)
{
   if (drawing) fail("glGetIntegerv while drawing");
   real_get_integerv(e, v);
}
static GLboolean ask_enabled(GLenum e)
{
   if (drawing) fail("glIsEnabled while drawing");
   return real_is_enabled(e);
}
static GLenum ask_error(void)
{
   if (drawing) fail("glGetError while drawing");
   return real_get_error();
}

static retro_proc_address_t get_proc(const char *sym)
{
   if (without && !strncmp(sym, without, strlen(without)))
      return NULL;
   if (!strcmp(sym, "glGetIntegerv")) return (retro_proc_address_t)ask_integerv;
   if (!strcmp(sym, "glIsEnabled"))   return (retro_proc_address_t)ask_enabled;
   if (!strcmp(sym, "glGetError"))    return (retro_proc_address_t)ask_error;
   return (retro_proc_address_t)eglGetProcAddress(sym);
}

static int gl_fbo(unsigned w, unsigned h)
{
   /* as RetroArch's: square and a power of two, so larger than the frame */
   unsigned n = 256;
   while (n < w || n < h)
      n *= 2;
   fbo_w = fbo_h = n;
   if (!fbo)
   {
      pglGenTextures(1, &fbo_tex);
      pglGenFramebuffers(1, &fbo);
   }
   pglBindTexture(GL_TEXTURE_2D, fbo_tex);
   pglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   pglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   if (pixfmt == RETRO_PIXEL_FORMAT_HDR10_2101010)
      pglTexImage2D(GL_TEXTURE_2D, 0, 0x8059 /* GL_RGB10_A2 */, (GLsizei)n, (GLsizei)n, 0, GL_RGBA,
            0x8368 /* GL_UNSIGNED_INT_2_10_10_10_REV */, NULL);
   else
      pglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)n, (GLsizei)n, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   pglBindTexture(GL_TEXTURE_2D, 0);
   pglBindFramebuffer(GL_FRAMEBUFFER, fbo);
   pglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbo_tex, 0);
   if (pglCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      return 0;
   while (pglGetError() != GL_NO_ERROR) ;
   return 1;
}

static int gl_start(void)
{
   EGLint cfg_attr[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE };
   EGLint attr[16];
   EGLConfig cfg;
   EGLint n = 0;
   int i = 0, es = 1;

   dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL))
      return 0;
   attr[i++] = EGL_CONTEXT_MAJOR_VERSION;
   switch (hw.context_type)
   {
      case RETRO_HW_CONTEXT_OPENGLES2:
         attr[i++]   = 2;
         cfg_attr[3] = EGL_OPENGL_ES2_BIT;
         break;
      case RETRO_HW_CONTEXT_OPENGLES3:
      case RETRO_HW_CONTEXT_OPENGLES_VERSION:
         attr[i++]   = 3;
         cfg_attr[3] = EGL_OPENGL_ES3_BIT;
         if (hw.context_type == RETRO_HW_CONTEXT_OPENGLES_VERSION)
         {
            attr[i++] = EGL_CONTEXT_MINOR_VERSION;
            attr[i++] = (EGLint)hw.version_minor;
         }
         break;
      case RETRO_HW_CONTEXT_OPENGL_CORE:
         es        = 0;
         attr[i++] = (EGLint)hw.version_major;
         attr[i++] = EGL_CONTEXT_MINOR_VERSION;
         attr[i++] = (EGLint)hw.version_minor;
         attr[i++] = EGL_CONTEXT_OPENGL_PROFILE_MASK;
         attr[i++] = EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT;
         break;
      default:
         es = i = 0;
         attr[i++] = EGL_CONTEXT_OPENGL_PROFILE_MASK;
         attr[i++] = EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT;
         break;
   }
   attr[i] = EGL_NONE;
   eglBindAPI(es ? EGL_OPENGL_ES_API : EGL_OPENGL_API);
   if (!eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || n < 1)
      return 0;
   ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attr);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
      return 0;
#define P(name) *(void **)&p##name = (void *)eglGetProcAddress(#name)
   P(glGenFramebuffers); P(glBindFramebuffer); P(glFramebufferTexture2D);
   P(glCheckFramebufferStatus); P(glGenTextures); P(glBindTexture); P(glTexImage2D);
   P(glTexParameteri); P(glReadPixels); P(glGetError); P(glFinish);
#undef P
   *(void **)&real_get_integerv = (void *)eglGetProcAddress("glGetIntegerv");
   *(void **)&real_is_enabled   = (void *)eglGetProcAddress("glIsEnabled");
   real_get_error = pglGetError;
   return gl_fbo(av.geometry.max_width, av.geometry.max_height);
}

static int gl_read(unsigned char *rgb, unsigned w, unsigned h)
{
   unsigned char *px;
   unsigned x, y;
   int hdr = pixfmt == RETRO_PIXEL_FORMAT_HDR10_2101010;
   GLenum e = pglGetError();
   if (e != GL_NO_ERROR)
      fail("OpenGL error 0x%x at frame %u", (unsigned)e, frame_no);
   if (w > fbo_w || h > fbo_h)
   {
      fail("a %ux%u frame in a %ux%u framebuffer", w, h, fbo_w, fbo_h);
      return 0;
   }
   if (!rgb)
   {
      /* the core drops a frame while the GPU is behind; the rasterizer is
       * given the time, so that every run draws every frame */
      if (!unread)
         pglFinish();
      return 1;
   }
   px = (unsigned char *)malloc((size_t)w * h * 4);
   pglBindFramebuffer(GL_FRAMEBUFFER, fbo);
   pglReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA,
         hdr ? 0x8368 /* GL_UNSIGNED_INT_2_10_10_10_REV */ : GL_UNSIGNED_BYTE, px);
   for (y = 0; y < h; y++)
   {
      const unsigned char *row = px + (size_t)(h - 1 - y) * w * 4;
      if (hdr)
         host_hdr_row(rgb + (size_t)y * w * 3, row, w);
      else
         for (x = 0; x < w; x++)
            memcpy(rgb + ((size_t)y * w + x) * 3, row + x * 4u, 3);
   }
   free(px);
   return 1;
}
#endif

/* --- the upscaler ------------------------------------------------------- */

static bool up_get_request(void *h, struct retro_hw_upscaler_request *r)
{
   memset(r, 0, sizeof(*r));
   r->output_width  = up_w * 2;
   r->output_height = up_h * 2;
   r->render_width  = r->min_render_width  = r->max_render_width  = up_w;
   r->render_height = r->min_render_height = r->max_render_height = up_h;
   r->mip_bias      = -2.0f;
   return true;
}

static void up_set_inputs(void *h, const struct retro_hw_upscaler_inputs *in)
{
   if (in)
      up_inputs = *in;
   up_have = in != NULL;
}

static struct retro_hw_render_upscaler_interface upscaler =
{
   RETRO_HW_RENDER_UPSCALER_INTERFACE_VERSION, NULL, up_get_request, up_set_inputs
};

/* A frame under the upscaler brings its inputs, at its own size.  The
 * motion is right if, from frame follow=N on, following it back finds the last picture more like
 * this one than looking for each pixel where it is now. */
static void check_upscaler(const unsigned char *rgb, unsigned w, unsigned h)
{
   float *mv;
   unsigned x, y, moving = 0;
   int ok;

   if (!up_have || w != up_w || h != up_h
         || up_inputs.motion_vectors.width != w || up_inputs.motion_vectors.height != h
         || up_inputs.depth.width != w || up_inputs.depth.height != h
         || fabs(up_inputs.jitter_x) > 0.5 || fabs(up_inputs.jitter_y) > 0.5
         || (up_inputs.jitter_x == 0.0f && up_inputs.jitter_y == 0.0f)
         || !(up_inputs.flags & RETRO_HW_UPSCALER_RESET) != (up_frames > 0))
   {
      up_bad++;
      return;
   }
   up_have = 0;
   up_frames++;
   mv = (float *)malloc(sizeof(float) * 2 * w * h);
#ifdef HOST_D3D
   ok = host_d3d_motion(&up_inputs, mv, w, h);
#elif defined(HOST_METAL)
   ok = 0;        /* there is no upscaler on Metal */
#else
   ok = host_vk_motion(&up_inputs, mv, w, h);
#endif
   if (!ok)
      up_bad++;
   for (y = 0; ok && frame_no >= up_from && last_rgb && y < h; y++)
      for (x = 0; x < w; x++)
      {
         const float *m = mv + ((size_t)y * w + x) * 2;
         int c, was, there;
         int px, py;
         if (fabs(m[0]) + fabs(m[1]) < 1.0f)
            continue;
         px = (int)floor(x + m[0] + 0.5f);
         py = (int)floor(y + m[1] + 0.5f);
         if (px < 0 || py < 0 || px >= (int)w || py >= (int)h)
            continue;
         c     = rgb[((size_t)y * w + x) * 3];
         was   = last_rgb[((size_t)py * w + (unsigned)px) * 3];
         there = last_rgb[((size_t)y * w + x) * 3];
         up_warped += abs(c - was);
         up_still  += abs(c - there);
         moving++;
      }
   if (moving)
      up_moving++;
   free(mv);
}

/* --- what is asked of a frontend ---------------------------------------- */

static void core_log(enum retro_log_level level, const char *fmt, ...)
{
   char buf[1024];
   va_list ap;
   va_start(ap, fmt);
   vsprintf(buf, fmt, ap);
   va_end(ap);
   if (expect && strstr(buf, expect))
      saw_expected = 1;
   fputs(buf, stderr);
}

static bool accepts(enum retro_hw_context_type type)
{
#ifdef HOST_D3D
   return type == RETRO_HW_CONTEXT_D3D9 || type == RETRO_HW_CONTEXT_D3D11 || type == RETRO_HW_CONTEXT_D3D12;
#elif defined(HOST_METAL)
   return type == RETRO_HW_CONTEXT_METAL && preferred != RETRO_HW_CONTEXT_NONE;
#else
   bool gl = type == RETRO_HW_CONTEXT_OPENGL || type == RETRO_HW_CONTEXT_OPENGL_CORE
      || type == RETRO_HW_CONTEXT_OPENGLES2 || type == RETRO_HW_CONTEXT_OPENGLES3
      || type == RETRO_HW_CONTEXT_OPENGLES_VERSION;
   if (preferred == RETRO_HW_CONTEXT_NONE)
      return false;
   if (preferred == RETRO_HW_CONTEXT_VULKAN)
      return type == RETRO_HW_CONTEXT_VULKAN;
   if (preferred == RETRO_HW_CONTEXT_DEKO3D)
      return type == RETRO_HW_CONTEXT_DEKO3D;
   return gl || type == RETRO_HW_CONTEXT_VULKAN;
#endif
}

static bool environment(unsigned cmd, void *data)
{
   int i;
   switch (cmd)
   {
      case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
         ((struct retro_log_callback *)data)->log = core_log;
         return true;
      case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
         *(unsigned *)data = 2;
         return true;
      case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL:
      {
         /* the option's default is what a frontend with no answer uses */
         const struct retro_core_option_definition *d = ((const struct retro_core_options_intl *)data)->us;
         for (; d->key; d++)
            if (!strcmp(d->key, "vecx_renderer"))
               printf("option %s default %s\n", d->key, d->default_value);
         return true;
      }
      case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY:
      {
         const struct retro_core_option_display *d = (const struct retro_core_option_display *)data;
         printf("option %s %s\n", d->key, d->visible ? "shown" : "hidden");
         return true;
      }
      case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
      {
         enum retro_pixel_format f = *(const enum retro_pixel_format *)data;
         if ((f == RETRO_PIXEL_FORMAT_HDR10_2101010 && !want_hdr)
               || (f == RETRO_PIXEL_FORMAT_0RGB1555 && no_1555)
               || (f == RETRO_PIXEL_FORMAT_RGB565 && no_565))
            return false;
         pixfmt = f;
         return true;
      }
      case RETRO_ENVIRONMENT_GET_HDR_METADATA:
      {
         struct retro_hdr_metadata *m = (struct retro_hdr_metadata *)data;
         if (!want_hdr || m->version != 1 || m->size < sizeof(*m))
            return false;
         m->output_mode      = 1;
         m->source_formats   = RETRO_HDR_SOURCE_FORMAT_HDR10_2101010;
         m->paper_white_nits = 200.0f;
         m->max_nits         = 1000.0f;
         m->passthrough      = true;
         return true;
      }
      case RETRO_ENVIRONMENT_GET_CAN_DUPE:
         *(bool *)data = !no_dupe;
         return true;
      case RETRO_ENVIRONMENT_GET_VARIABLE:
      {
         struct retro_variable *v = (struct retro_variable *)data;
         v->value = NULL;
         for (i = 0; i < num_vars; i++)
            if (!strcmp(var_key[i], v->key))
               v->value = var_val[i];
         return v->value != NULL;
      }
      case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
         *(bool *)data = vars_changed != 0;
         vars_changed  = 0;
         return true;
      case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
         av = *(const struct retro_system_av_info *)data;
         printf("av info %ux%u\n", av.geometry.max_width, av.geometry.max_height);
#ifndef HOST_NO_GL
         if (dpy != EGL_NO_DISPLAY)
         {
            /* the video driver starts again */
            hw.context_destroy();
            gl_fbo(av.geometry.max_width, av.geometry.max_height);
            hw.context_reset();
         }
#endif
         return true;
      case RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER:
      {
         struct retro_framebuffer *fb = (struct retro_framebuffer *)data;
         size_t size = pixfmt == RETRO_PIXEL_FORMAT_RGB565 || pixfmt == RETRO_PIXEL_FORMAT_0RGB1555 ? 2 : 4;
         size_t pitch, bytes;
         if (lend < 0)
            return false;
         pitch  = (fb->width + (size_t)lend) * size;
         bytes  = pitch * fb->height;
         free(lent);
         lent   = (unsigned char *)malloc(bytes);
         memset(lent, 0xa5, bytes);       /* what is in it is nobody's business */
         lent_w = fb->width;
         lent_h = fb->height;
         fb->data   = lent;
         fb->pitch  = pitch;
         fb->format = pixfmt;
         return true;
      }
      case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
         /* a frontend that will not change drivers names its own and
          * returns false */
         *(unsigned *)data = preferred;
         return false;
      case RETRO_ENVIRONMENT_SET_HW_RENDER:
      {
         struct retro_hw_render_callback *cb = (struct retro_hw_render_callback *)data;
         if (!accepts(cb->context_type))
            return false;
#ifndef HOST_NO_GL
         cb->get_current_framebuffer = get_fbo;
         cb->get_proc_address        = get_proc;
#endif
         hw      = *cb;
         have_hw = 1;
         return true;
      }
#ifdef HOST_D3D
      case RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT:
         ((struct retro_hw_render_context_negotiation_interface *)data)->interface_version = 1;
         return true;
      case RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE:
         host_d3d_negotiate(data);
         return true;
#endif
      case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE:
         if (!have_hw)
            return false;
#ifdef HOST_D3D
         *(const struct retro_hw_render_interface **)data = host_d3d_interface();
#elif defined(HOST_METAL)
         *(const struct retro_hw_render_interface **)data = host_mtl_interface();
#else
         *(const struct retro_hw_render_interface **)data = host_vk_interface();
#ifdef HOST_DEKO3D
         if (hw.context_type == RETRO_HW_CONTEXT_DEKO3D)
            *(const struct retro_hw_render_interface **)data = host_dk_interface();
#endif
#endif
         return *(void **)data != NULL;
      case RETRO_ENVIRONMENT_GET_HW_RENDER_UPSCALER_INTERFACE:
         if (!up_w || !have_hw)
            return false;
         *(const struct retro_hw_render_upscaler_interface **)data = &upscaler;
         return true;
      default:
         break;
   }
   return false;
}

/* --- the picture -------------------------------------------------------- */

/* how far a pixel of one is from all there is at and around its place in
 * the other */
static int beside(const unsigned char *a, const unsigned char *b, unsigned w, unsigned h,
      unsigned x, unsigned y, unsigned c)
{
   int v = a[((size_t)y * w + x) * 3 + c], lo = 255, hi = 0;
   unsigned i, j;
   for (j = y ? y - 1 : 0; j <= y + 1 && j < h; j++)
      for (i = x ? x - 1 : 0; i <= x + 1 && i < w; i++)
      {
         int n = b[((size_t)j * w + i) * 3 + c];
         if (n < lo) lo = n;
         if (n > hi) hi = n;
      }
   return v < lo ? lo - v : v > hi ? v - hi : 0;
}

static void compare(const unsigned char *rgb, unsigned w, unsigned h)
{
   char name[256];
   unsigned rw = 0, rh = 0, off = 0;
   size_t i, n = (size_t)w * h * 3;
   unsigned char *ref;
   int worst = 0;
   FILE *f;
   sprintf(name, "%.200s_%04u.ppm", against, dump_no);
   f = fopen(name, "rb");
   if (!f || fscanf(f, "P6 %u %u 255", &rw, &rh) != 2 || rw != w || rh != h || fgetc(f) == EOF)
   {
      fail("no %ux%u frame at %s", w, h, name);
      if (f)
         fclose(f);
      return;
   }
   ref = (unsigned char *)malloc(n);
   if (fread(ref, 1, n, f) != n)
      fail("%s is cut short", name);
   fclose(f);
   for (i = 0; i < n; i++)
   {
      int d = abs((int)rgb[i] - (int)ref[i]);
      if (close_enough && d > near_enough)
      {
         unsigned x = (unsigned)(i / 3 % w), y = (unsigned)(i / 3 / w), c = (unsigned)(i % 3);
         int back = beside(ref, rgb, w, h, x, y, c);
         d        = beside(rgb, ref, w, h, x, y, c);
         if (back > d)
            d = back;
      }
      if (d > worst)
         worst = d;
      if (d > near_enough)
         off++;
   }
   printf("against %u: worst %d, %u over %d\n", dump_no, worst, off, near_enough);
   if (off > (unsigned)off_most)
      fail("frame %u is not the one in %s", dump_no, name);
   free(ref);
   compared++;
}

static void video(const void *data, unsigned w, unsigned h, size_t pitch)
{
   unsigned char *rgb = NULL;
   unsigned x, y;
   int dump = 0;

   calls++;
   if (rehearsal)
      return;        /* a frontend running ahead shows only the last one */
   /* the first new picture from the frame asked for on */
   if (data && next_dump < num_dumps && frame_no >= dumps[next_dump])
   {
      dump     = 1;
      dump_no  = dumps[next_dump++];
   }
   if (data)
      pictures++;
   if (data && (dump || want_hash || up_w))
      rgb = (unsigned char *)malloc((size_t)w * h * 3);
#ifdef HOST_METAL
   if (!data && mtl_shown && !host_mtl_show(NULL, w, h))
      fail("frame %u: the last picture is gone", frame_no);
#endif
#ifdef HOST_DEKO3D
   if (!data && hw.context_type == RETRO_HW_CONTEXT_DEKO3D)
      host_dk_repeat();
#endif
   if (data == RETRO_HW_FRAME_BUFFER_VALID)
   {
      int ok = 0;
#ifdef HOST_D3D
      ok = host_d3d_read(rgb, w, h);
#elif defined(HOST_METAL)
      ok = mtl_shown = host_mtl_show(rgb, w, h);
#else
      drawing = 0;
      if (hw.context_type == RETRO_HW_CONTEXT_VULKAN)
         ok = host_vk_read(rgb, w, h);
#ifdef HOST_DEKO3D
      else if (hw.context_type == RETRO_HW_CONTEXT_DEKO3D)
         ok = host_dk_read(rgb, w, h, hw.bottom_left_origin);
#endif
      else
         ok = gl_read(rgb, w, h);
#endif
      if (!ok)
         fail("frame %u could not be read", frame_no);
      if (up_w && rgb)
         check_upscaler(rgb, w, h);
   }
   else if (data)
   {
      if (data == lent)
      {
         if (w != lent_w || h != lent_h)
            fail("the lent memory is %ux%u and the frame %ux%u", lent_w, lent_h, w, h);
         lent_used++;
      }
      for (y = 0; rgb && y < h; y++)
      {
         const char *row = (const char *)data + (size_t)y * pitch;
         for (x = 0; x < w; x++)
         {
            unsigned char *to = rgb + ((size_t)y * w + x) * 3;
            if (pixfmt == RETRO_PIXEL_FORMAT_RGB565 || pixfmt == RETRO_PIXEL_FORMAT_0RGB1555)
            {
               unsigned p = ((const uint16_t *)(const void *)row)[x];
               unsigned g = pixfmt == RETRO_PIXEL_FORMAT_RGB565 ? (p >> 5 & 63) >> 1 : p >> 5 & 31;
               unsigned r = pixfmt == RETRO_PIXEL_FORMAT_RGB565 ? p >> 11 : p >> 10 & 31;
               unsigned b = p & 31;
               to[0] = (unsigned char)(r << 3 | r >> 2);
               to[1] = (unsigned char)(g << 3 | g >> 2);
               to[2] = (unsigned char)(b << 3 | b >> 2);
            }
            else if (pixfmt == RETRO_PIXEL_FORMAT_HDR10_2101010)
               host_hdr_row(to, row + x * 4u, 1);
            else
            {
               uint32_t p = ((const uint32_t *)(const void *)row)[x];
               to[0] = (unsigned char)(p >> 16);
               to[1] = (unsigned char)(p >> 8);
               to[2] = (unsigned char)p;
            }
         }
      }
      /* a frame's memory is the core's only until the frame is over */
      if (data == lent)
         memset(lent, 0x5a, pitch * h);
   }
   if (!rgb)
      return;
   picture_hash = hash_bytes(picture_hash, rgb, (size_t)w * h * 3);
   if (dump)
   {
      char name[256];
      FILE *f;
      if (against)
         compare(rgb, w, h);
      sprintf(name, "%.200s_%04u.ppm", out_prefix, dump_no);
      f = fopen(name, "wb");
      if (f)
      {
         fprintf(f, "P6\n%u %u\n255\n", w, h);
         fwrite(rgb, 3, (size_t)w * h, f);
         fclose(f);
      }
   }
   free(last_rgb);
   last_rgb = rgb;
}

static size_t sound(const int16_t *data, size_t n)
{
   sound_hash    = hash_bytes(sound_hash, data, n * 4);
   sound_frames += (unsigned long)n;
   return n;
}
static void sound_one(int16_t l, int16_t r) { }
static void poll(void) { }
static int16_t input(unsigned port, unsigned device, unsigned index, unsigned id)
{
   /* a button starts the game; then turn, thrust and fire */
   if (press_at < 0 || port || device != RETRO_DEVICE_JOYPAD || frame_no < (unsigned)press_at)
      return 0;
   if (id == RETRO_DEVICE_ID_JOYPAD_Y)
      return frame_no % 20 < 4;
   if (id == RETRO_DEVICE_ID_JOYPAD_LEFT)
      return frame_no % 100 < 30;
   return id == RETRO_DEVICE_ID_JOYPAD_X && frame_no % 60 < 20;
}

int main(int argc, char **argv)
{
   static const unsigned char no_cart[1] = { 0 };
   struct retro_game_info game;
   void *so, *state = NULL, *again_state = NULL;
   size_t state_size = 0, again_size = 0;
   int i, save_at = -1, load_at = -1;

   if (argc < 2)
      return 2;
   for (i = 2; i < argc; i++)
   {
      char *eq  = strchr(argv[i], '=');
      char *val = eq ? eq + 1 : NULL;
      if (!eq)
         return 2;
      *eq = 0;
      if (!strcmp(argv[i], "frames"))       frames      = (unsigned)atoi(val);
      else if (!strcmp(argv[i], "out"))     out_prefix  = val;
      else if (!strcmp(argv[i], "against")) against     = val;
      else if (!strcmp(argv[i], "near"))    near_enough = atoi(val);
      else if (!strcmp(argv[i], "off"))     off_most    = atoi(val);
      else if (!strcmp(argv[i], "hash"))    want_hash   = atoi(val);
      else if (!strcmp(argv[i], "lend"))    lend        = atoi(val);
      else if (!strcmp(argv[i], "nodupe"))  no_dupe     = atoi(val);
      else if (!strcmp(argv[i], "no1555"))  no_1555     = atoi(val);
      else if (!strcmp(argv[i], "no565"))   no_565      = atoi(val);
      else if (!strcmp(argv[i], "hdr"))     want_hdr    = atoi(val);
      else if (!strcmp(argv[i], "unread"))  unread      = atoi(val);
      else if (!strcmp(argv[i], "without")) without     = val;
      else if (!strcmp(argv[i], "expect"))  expect      = val;
      else if (!strcmp(argv[i], "save"))    save_at     = atoi(val);
      else if (!strcmp(argv[i], "load"))    load_at     = atoi(val);
      else if (!strcmp(argv[i], "lose"))    lose_at     = atoi(val);
      else if (!strcmp(argv[i], "again"))   again       = atoi(val);
      else if (!strcmp(argv[i], "close"))   close_enough = atoi(val);
      else if (!strcmp(argv[i], "press"))   press_at    = atoi(val);
      else if (!strcmp(argv[i], "follow"))  up_from     = (unsigned)atoi(val);
      else if (!strcmp(argv[i], "upscale")) sscanf(val, "%ux%u", &up_w, &up_h);
      else if (!strcmp(argv[i], "driver"))
         preferred = !strcmp(val, "none") ? RETRO_HW_CONTEXT_NONE
            : !strcmp(val, "gl")     ? RETRO_HW_CONTEXT_OPENGL
            : !strcmp(val, "core")   ? RETRO_HW_CONTEXT_OPENGL_CORE
            : !strcmp(val, "vulkan") ? RETRO_HW_CONTEXT_VULKAN
            : !strcmp(val, "d3d9")   ? RETRO_HW_CONTEXT_D3D9
            : !strcmp(val, "d3d11")  ? RETRO_HW_CONTEXT_D3D11
            : !strcmp(val, "d3d12")  ? RETRO_HW_CONTEXT_D3D12
            : !strcmp(val, "deko3d") ? RETRO_HW_CONTEXT_DEKO3D
            : !strcmp(val, "metal")  ? RETRO_HW_CONTEXT_METAL : RETRO_HW_CONTEXT_DUMMY;
      else if (!strcmp(argv[i], "dump"))
      {
         char *p = val;
         while (*p && num_dumps < 16)
         {
            dumps[num_dumps++] = (unsigned)strtoul(p, &p, 10);
            if (*p == ',')
               p++;
         }
      }
      else if (!strcmp(argv[i], "set") && num_sets < MAX_SETS)
      {
         char *colon = strchr(val, ':'), *at = strchr(val, '@');
         if (!colon || !at)
            return 2;
         *colon = *at = 0;
         strcpy(sets[num_sets].key, val);
         sets[num_sets].val  = colon + 1;
         sets[num_sets++].at = (unsigned)atoi(at + 1);
      }
      else if (num_vars < MAX_VARS)
      {
         var_key[num_vars]   = argv[i];
         var_val[num_vars++] = val;
      }
   }
   hdr_tables();

   so = dlopen(argv[1], RTLD_NOW);
   if (!so)
   {
      printf("hw_host: %s: %s\n", argv[1], dlerror());
      return 1;
   }
#define S(name) *(void **)&core.name = dlsym(so, "retro_" #name)
   S(init); S(deinit); S(set_environment); S(set_video_refresh); S(set_audio_sample);
   S(set_audio_sample_batch); S(set_input_poll); S(set_input_state); S(get_system_av_info);
   S(load_game); S(unload_game); S(run); S(serialize_size); S(serialize); S(unserialize);
#undef S
   core.set_environment(environment);
   core.set_video_refresh(video);
   core.set_audio_sample(sound_one);
   core.set_audio_sample_batch(sound);
   core.set_input_poll(poll);
   core.set_input_state(input);
   core.init();
   memset(&game, 0, sizeof(game));
   game.path = "none.vec";
   game.data = no_cart;      /* with no cartridge the console plays its own */
   game.size = sizeof(no_cart);
   if (!core.load_game(&game))
   {
      printf("hw_host: the core would not load the game\n");
      return 1;
   }
   core.get_system_av_info(&av);
   if (have_hw)
   {
      int ok;
#ifdef HOST_D3D
      ok = host_d3d_start(hw.context_type);
#elif defined(HOST_METAL)
      ok = host_mtl_start();
      if (ok < 0)
         return 77;    /* this machine has no Metal device */
#else
#ifdef HOST_DEKO3D
      if (hw.context_type == RETRO_HW_CONTEXT_DEKO3D)
         ok = host_dk_start();
      else
#else
      if (hw.context_type == RETRO_HW_CONTEXT_DEKO3D)
         ok = 1;       /* a frontend with no deko3d in it: the core has to notice */
      else
#endif
      ok = hw.context_type == RETRO_HW_CONTEXT_VULKAN ? host_vk_start() : gl_start();
#endif
      if (!ok)
      {
         printf("hw_host: no context\n");
         return 1;
      }
      hw.context_reset();
   }

   for (frame_no = 0; frame_no < frames; frame_no++)
   {
      unsigned before = calls;
      int j;
      for (i = 0; i < num_sets; i++)
         if (sets[i].at == frame_no)
         {
            for (j = 0; j < num_vars && strcmp(var_key[j], sets[i].key); j++) ;
            if (j == num_vars && num_vars < MAX_VARS)
               var_key[num_vars++] = sets[i].key;
            var_val[j]   = sets[i].val;
            vars_changed = 1;
         }
      if ((int)frame_no == load_at && state && !core.unserialize(state, state_size))
         fail("the state would not load");
      if ((int)frame_no == lose_at && have_hw)
      {
#ifdef HOST_METAL
         mtl_shown = 0;
         host_mtl_leave();
         hw.context_destroy();
         if (!host_mtl_stop() || host_mtl_start() <= 0)
            fail("Metal, as its context went");
#else
         hw.context_destroy();
#endif
         hw.context_reset();
      }
#ifdef HOST_METAL
      if (have_hw)
         host_mtl_draw(want_hash || (next_dump < num_dumps && frame_no >= dumps[next_dump]));
#endif
      if (again)
      {
         /* this frame, unseen, and then those after it */
         rehearsal = 1;
         core.run();
         if (!again_size)
            again_state = malloc(again_size = core.serialize_size());
         if (!core.serialize(again_state, again_size))
            fail("frame %u: the state would not save", frame_no);
         for (j = 1; j < again; j++)
            core.run();
         rehearsal = 0;
         before    = calls;
      }
#ifndef HOST_NO_GL
      drawing = have_hw && hw.context_type != RETRO_HW_CONTEXT_VULKAN && !vars_changed;
#endif
      core.run();
#ifndef HOST_NO_GL
      drawing = 0;
#endif
      if (again && !core.unserialize(again_state, again_size))
         fail("frame %u: the state would not load", frame_no);
      if (calls != before + 1)
         fail("retro_run %u handed over %u frames", frame_no, calls - before);
      if ((int)frame_no == save_at)
      {
         state_size = core.serialize_size();
         state      = malloc(state_size);
         if (!core.serialize(state, state_size))
            fail("the state would not save");
      }
   }

   printf("%u pictures in %u frames\n", pictures, frames);
   if (want_hash)
      printf("picture %08x sound %08x, %lu\n", picture_hash, sound_hash, sound_frames);
   if (against && compared != num_dumps)
      fail("%u frames of %u were compared", compared, num_dumps);
   if (expect && !saw_expected)
      fail("the log never said \"%s\"", expect);
   if (lend >= 0 && !lent_used)
      fail("the lent memory was not drawn into");
   if (up_w)
   {
      printf("upscaler: %u frames with inputs, %u without or wrong, %u with motion, off by %.0f followed, %.0f not\n",
            up_frames, up_bad, up_moving, up_warped, up_still);
      if (!up_frames || up_bad || up_moving < 20 || up_warped * 2.0 > up_still)
         fail("the upscaler's inputs");
   }

#ifdef HOST_METAL
   if (have_hw)
      host_mtl_leave();
#endif
   core.unload_game();
   if (have_hw)
      hw.context_destroy();
   core.deinit();
#ifdef HOST_D3D
   if (have_hw && !host_d3d_stop())
      fail("Direct3D");
#elif defined(HOST_METAL)
   if (have_hw && !host_mtl_stop())
      fail("Metal");
#else
   if (have_hw && hw.context_type == RETRO_HW_CONTEXT_VULKAN && !host_vk_stop())
      fail("Vulkan");
#ifdef HOST_DEKO3D
   if (have_hw && hw.context_type == RETRO_HW_CONTEXT_DEKO3D && !host_dk_stop())
      fail("deko3d");
#endif
#endif
   free(state);
   free(again_state);
   free(lent);
   free(last_rgb);
   return failures ? 1 : 0;
}
