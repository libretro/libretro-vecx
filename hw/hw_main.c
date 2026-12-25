/*
 * hw_main.c: what every hardware renderer shares.  It picks the renderer
 * and asks the frontend for its context, turns the Vectrex's vectors into
 * quads in the memory the renderer lends, and keeps up with the
 * frontend's temporal upscaler: its render size, the jitter and how far
 * each vector has moved.
 *
 * A line is a quad with a round cap at each end that no other line goes
 * on from; where one does, by 90 degrees or less, the two share a mitred
 * edge.  Nothing is copied on the way: the emulator's lists are read in
 * place and each vertex is written once, where the GPU reads it.
 */
#ifdef HAVE_HW_RENDER

#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdio.h>
#include <math.h>

#include "hw_main.h"
#include "hw_rhi.h"
#include "../dots.h"

/* The furthest a vector's two ends may have gone between frames, added
 * up, to be taken for the same one: some 4% of the screen each */
#define MOVED_MOST  6000
/* What looking for them may cost in a frame, in vectors looked at */
#define MOVED_TRIES 1000000L

vhw_settings_t vhw_settings =
{
   1.0f, 1.0f, 0.0f, 0.0f,
   75.0f, 216.0f, 8.0f, 0.2f,
   { 1.0f, 1.0f, 1.0f },
   824, 1024
};

struct retro_hw_render_callback vhw_render_cb;
const struct retro_hw_render_upscaler_interface *vhw_upscaler;
int vhw_hdr;
enum vhw_renderer vhw_gl_mode = VHW_ES2;
const unsigned char *const vhw_dot[VHW_PASSES] = { BloomImage, DotImage };

static retro_environment_t environ_cb;
static retro_log_printf_t log_cb;
static const vhw_backend_t *backend;
static enum vhw_renderer renderer;
static int context_up, context_failed;
static float hdr_grade[16];

static int upscaling;          /* the last frame's size was the upscaler's */
static int cut = 1;
static unsigned jitter_count;
static unsigned frame_w = 824, frame_h = 1024;

int vhw_environ(unsigned cmd, void *data)
{
   return environ_cb && environ_cb(cmd, data);
}

void vhw_log(const char *fmt, ...)
{
   char line[512];
   va_list ap;
   if (!log_cb)
      return;
   va_start(ap, fmt);
   vsprintf(line, fmt, ap);
   va_end(ap);
   log_cb(RETRO_LOG_INFO, "%s", line);
}

void vhw_fill_indices(unsigned short *to)
{
   unsigned i;
   for (i = 0; i < VHW_QUADS_PER_DRAW; i++, to += 6)
   {
      unsigned v = i * 4;
      to[0] = (unsigned short)v;
      to[1] = (unsigned short)(v + 1);
      to[2] = (unsigned short)(v + 2);
      to[3] = (unsigned short)(v + 2);
      to[4] = (unsigned short)(v + 1);
      to[5] = (unsigned short)(v + 3);
   }
}

/* --- the context -------------------------------------------------------- */

static void context_reset(void)
{
   context_failed = 0;
   vhw_upscaler   = NULL;
   if (!backend)
      return;
   if (!backend->init())
   {
      backend->deinit();
      if (log_cb)
         log_cb(RETRO_LOG_WARN, "vecx: the %s renderer could not start; drawing in software.\n",
               backend->name);
      context_up     = 0;
      context_failed = 1;
      return;
   }
   context_up = 1;
   cut        = 1;
   if (backend->upscaler)
   {
      const struct retro_hw_render_upscaler_interface *up = NULL;
      if (vhw_environ(RETRO_ENVIRONMENT_GET_HW_RENDER_UPSCALER_INTERFACE, &up) && up
            && up->interface_version >= 1)
         vhw_upscaler = up;
   }
}

static void context_destroy(void)
{
   if (backend && context_up)
      backend->deinit();
   context_up   = 0;
   vhw_upscaler = NULL;
   upscaling    = 0;
}

static int select_renderer(enum vhw_renderer r)
{
   renderer = r;
   backend  = NULL;
   switch (r)
   {
#ifdef HAVE_HW_GL
      case VHW_GL1: case VHW_ARB2: case VHW_ES2: case VHW_ES3: case VHW_ES31:
         backend = &vhw_backend_gl;
         break;
#endif
#ifdef HAVE_HW_VULKAN
      case VHW_VULKAN:
         backend = &vhw_backend_vk;
         break;
#endif
#ifdef HAVE_HW_D3D9
      case VHW_D3D9:
         backend = &vhw_backend_d3d9;
         break;
#endif
#ifdef HAVE_HW_D3D11
      case VHW_D3D11:
         backend = &vhw_backend_d3d11;
         break;
#endif
#ifdef HAVE_HW_D3D12
      case VHW_D3D12:
         backend = &vhw_backend_d3d12;
         break;
#endif
#ifdef HAVE_HW_DEKO3D
      case VHW_DEKO3D:
         backend = &vhw_backend_dk;
         break;
#endif
#ifdef HAVE_HW_METAL
      case VHW_METAL:
         backend = &vhw_backend_metal;
         break;
#endif
      default:
         break;
   }
   if (!backend)
      renderer = VHW_SOFTWARE;
   return backend != NULL;
}

/* Direct3D's: which version of the render interface the core knows, for
 * the frame to be handed over without a copy.  Both have this layout. */
typedef struct vhw_negotiation
{
   enum retro_hw_render_context_negotiation_interface_type interface_type;
   unsigned interface_version;
   unsigned max_render_interface_version;
} vhw_negotiation_t;

static void negotiate_interface(enum retro_hw_render_context_negotiation_interface_type type)
{
   static vhw_negotiation_t ours;
   struct retro_hw_render_context_negotiation_interface probe;
   probe.interface_type    = type;
   probe.interface_version = 0;
   if (!vhw_environ(RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT, &probe)
         || probe.interface_version < 1)
      return;
   ours.interface_type               = type;
   ours.interface_version            = 1;
   ours.max_render_interface_version = 2;
   vhw_environ(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, &ours);
}

static int try_renderer(enum vhw_renderer r)
{
   if (!select_renderer(r))
      return 0;
   memset(&vhw_render_cb, 0, sizeof(vhw_render_cb));
   vhw_render_cb.context_reset      = context_reset;
   vhw_render_cb.context_destroy    = context_destroy;
   vhw_render_cb.bottom_left_origin = true;
   switch (r)
   {
#ifdef HAVE_OPENGLES
      case VHW_ES2:
         vhw_render_cb.context_type  = RETRO_HW_CONTEXT_OPENGLES2;
         break;
      case VHW_ES3:
         vhw_render_cb.context_type  = RETRO_HW_CONTEXT_OPENGLES3;
         break;
      case VHW_ES31:
         vhw_render_cb.context_type  = RETRO_HW_CONTEXT_OPENGLES_VERSION;
         vhw_render_cb.version_major = 3;
         vhw_render_cb.version_minor = 1;
         break;
#else
      case VHW_GL1:
      case VHW_ARB2:
      case VHW_ES2:
         vhw_render_cb.context_type  = RETRO_HW_CONTEXT_OPENGL;
         break;
      case VHW_ES3:
         vhw_render_cb.context_type  = RETRO_HW_CONTEXT_OPENGL_CORE;
         vhw_render_cb.version_major = 3;
         vhw_render_cb.version_minor = 3;
         break;
      case VHW_ES31:
         vhw_render_cb.context_type  = RETRO_HW_CONTEXT_OPENGL_CORE;
         vhw_render_cb.version_major = 4;
         vhw_render_cb.version_minor = 3;
         break;
#endif
      case VHW_VULKAN:
         vhw_render_cb.context_type  = RETRO_HW_CONTEXT_VULKAN;
         vhw_render_cb.version_major = 1u << 22;     /* Vulkan 1.0 */
         break;
      case VHW_D3D9:
         vhw_render_cb.context_type  = RETRO_HW_CONTEXT_D3D9;
         vhw_render_cb.version_major = 9;
         break;
      case VHW_D3D11:
         vhw_render_cb.context_type  = RETRO_HW_CONTEXT_D3D11;
         vhw_render_cb.version_major = 11;
         break;
      case VHW_D3D12:
         vhw_render_cb.context_type  = RETRO_HW_CONTEXT_D3D12;
         vhw_render_cb.version_major = 12;
         break;
      case VHW_DEKO3D:
         vhw_render_cb.context_type  = RETRO_HW_CONTEXT_DEKO3D;
         vhw_render_cb.version_major = 1;
         /* the device's origin is the upper left: libretro_deko3d.h */
         vhw_render_cb.bottom_left_origin = false;
         break;
      case VHW_METAL:
         vhw_render_cb.context_type       = RETRO_HW_CONTEXT_METAL;
         /* the first row of a texture is the top one: libretro_metal.h */
         vhw_render_cb.bottom_left_origin = false;
         /* a frontend that restarts its video keeps the device and the
          * queue, and all that was made on them */
         vhw_render_cb.cache_context      = true;
         break;
      default:
         select_renderer(VHW_SOFTWARE);
         return 0;
   }
   vhw_gl_mode = r;
   if (!vhw_environ(RETRO_ENVIRONMENT_SET_HW_RENDER, &vhw_render_cb))
   {
      select_renderer(VHW_SOFTWARE);
      return 0;
   }
   if (r == VHW_D3D11)
      negotiate_interface(RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D11);
   else if (r == VHW_D3D12)
      negotiate_interface(RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_D3D12);
   if (backend->upscaler)
   {
      /* tells the frontend to make the context for its upscaler */
      const struct retro_hw_render_upscaler_interface *up = NULL;
      vhw_environ(RETRO_ENVIRONMENT_GET_HW_RENDER_UPSCALER_INTERFACE, &up);
   }
   return 1;
}

int vhw_negotiate(retro_environment_t cb, retro_log_printf_t log, const char *name)
{
   static const struct { const char *name; enum vhw_renderer r; } names[] =
   {
      { "gl1",    VHW_GL1 },    { "arb2",  VHW_ARB2 },  { "es2",   VHW_ES2 },
      { "es3",    VHW_ES3 },    { "es31",  VHW_ES31 },  { "vulkan", VHW_VULKAN },
      { "d3d9",   VHW_D3D9 },   { "d3d11", VHW_D3D11 }, { "d3d12", VHW_D3D12 },
      { "deko3d", VHW_DEKO3D }, { "metal", VHW_METAL }
   };
   enum vhw_renderer want = VHW_SOFTWARE;
   int is_auto = !strcmp(name, "auto");
   unsigned i;

   environ_cb     = cb;
   log_cb         = log;
   context_up     = 0;
   context_failed = 0;
   upscaling      = 0;
   jitter_count   = 0;
   cut            = 1;
   vhw_hdr        = 0;
   vhw_upscaler   = NULL;
   select_renderer(VHW_SOFTWARE);
   if (!strcmp(name, "software"))
      return 0;
   for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
      if (!strcmp(name, names[i].name))
         want = names[i].r;
   if (is_auto)
   {
      /* The one for the frontend's video driver: asking for another could
       * make it change drivers.  The answer counts whatever the call
       * returns, for a frontend that will not change drivers names its
       * own and returns false.  One that does not answer at all is asked
       * for OpenGL, newest first. */
      unsigned pref = RETRO_HW_CONTEXT_DUMMY;
      vhw_environ(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &pref);
      switch (pref)
      {
         case RETRO_HW_CONTEXT_DUMMY:
         case RETRO_HW_CONTEXT_OPENGL_CORE:      want = VHW_ES31;   break;
         case RETRO_HW_CONTEXT_OPENGL:
         case RETRO_HW_CONTEXT_OPENGLES2:        want = VHW_ES2;    break;
         case RETRO_HW_CONTEXT_OPENGLES3:
         case RETRO_HW_CONTEXT_OPENGLES_VERSION: want = VHW_ES31;   break;
         case RETRO_HW_CONTEXT_VULKAN:           want = VHW_VULKAN; break;
         case RETRO_HW_CONTEXT_D3D9:             want = VHW_D3D9;   break;
         case RETRO_HW_CONTEXT_D3D11:            want = VHW_D3D11;  break;
         case RETRO_HW_CONTEXT_D3D12:            want = VHW_D3D12;  break;
         case RETRO_HW_CONTEXT_DEKO3D:           want = VHW_DEKO3D; break;
         case RETRO_HW_CONTEXT_METAL:            want = VHW_METAL;  break;
         default: break;
      }
   }
   if (want != VHW_SOFTWARE)
   {
      if (try_renderer(want))
         return 1;
      /* an OpenGL mode there is no context for steps down */
      if (want <= VHW_ES31)
         while (want > VHW_GL1)
         {
            want = (enum vhw_renderer)(want - 1);
            if (try_renderer(want))
               return 1;
         }
   }
   if (log_cb)
   {
      if (is_auto)
         log_cb(RETRO_LOG_INFO, "vecx: no hardware renderer for this video driver; drawing in software.\n");
      else
         log_cb(RETRO_LOG_WARN, "vecx: renderer '%s' is not available here; drawing in software.\n", name);
   }
   return 0;
}

int vhw_can_hdr(void)
{
#ifdef HAVE_OPENGLES
   if (renderer <= VHW_ES31)
      return 0;
#endif
   return backend && backend->hdr && renderer != VHW_GL1 && renderer != VHW_ARB2
      && renderer != VHW_ES2;
}

/* The matrices are the ones the frontend turns SDR pictures by for its
 * Colour Boost setting, so a colour is the same either way */
void vhw_set_hdr(float paper_white, float peak, unsigned gamut)
{
   static const float turn[4][9] =
   {
      { 0.6274040f, 0.0690970f, 0.0163916f,  0.3292820f, 0.9195400f, 0.0880132f,
        0.0433136f, 0.0113612f, 0.8955950f },                       /* Rec. 2020 */
      { 0.6274040f, 0.0457456f, -0.00121055f, 0.3292820f, 0.9417770f, 0.0176041f,
        0.0433136f, 0.0124772f, 0.9836070f },                       /* expanded */
      { 0.8215873f, 0.0328261f, 0.0188038f,  0.1763479f, 0.9695096f, 0.0725063f,
        0.0020641f, -0.0023367f, 0.9086907f },                      /* P3 */
      { 1.0f, 0.0f, 0.0f,  0.0f, 1.0f, 0.0f,  0.0f, 0.0f, 1.0f }    /* as it is */
   };
   int i, j;
   vhw_hdr = 1;
   for (i = 0; i < 3; i++)
      for (j = 0; j < 3; j++)
         hdr_grade[i * 4 + j] = turn[gamut & 3][i * 3 + j];
   if (paper_white <= 0.0f)
      paper_white = 200.0f;
   hdr_grade[3]  = paper_white;
   if (peak > paper_white)
   {
      hdr_grade[7]  = 0.5f * (paper_white + peak);           /* the roll-off's knee */
      hdr_grade[11] = peak - hdr_grade[7];                   /* and what is above it */
      hdr_grade[12] = 100.0f;                                /* the brightest signal taken */
   }
   else
   {
      /* no room above white, or none known: it ends there */
      hdr_grade[7]  = 1.0e6f;
      hdr_grade[11] = 1.0f;
      hdr_grade[12] = 1.0f;
   }
   hdr_grade[13] = hdr_grade[14] = hdr_grade[15] = 0.0f;
}

int  vhw_selected(void)  { return backend != NULL; }
int  vhw_failed(void)    { return context_failed; }
int  vhw_upscaling(void) { return upscaling; }
void vhw_cut(void)       { cut = 1; }

void vhw_frame_size(unsigned *width, unsigned *height)
{
   *width  = frame_w;
   *height = frame_h;
}

void vhw_unload(void)
{
   /* the frontend destroys the context itself, before or after this */
   cut = 1;
}

/* --- the picture -------------------------------------------------------- */

typedef struct vhw_way
{
   float x, y;
} vhw_way_t;

typedef struct vhw_moved
{
   short x0, y0, x1, y1;
} vhw_moved_t;

static long next_lit(const vector_t *list, long count, long i)
{
   for (i++; i < count; i++)
      if (list[i].color > 0 && list[i].color < VECTREX_COLORS)
         break;
   return i;
}

/* The one to draw after i.  A point where one line ends and the next
 * begins is the beam at rest on its way round a corner, and left out. */
static long next_drawn(const vector_t *list, long count, long i)
{
   long x = list[i].x1, y = list[i].y1;
   i = next_lit(list, count, i);
   while (i < count && list[i].x0 == x && list[i].y0 == y && list[i].x1 == x && list[i].y1 == y)
   {
      long after = next_lit(list, count, i);
      if (after >= count || list[after].x0 != x || list[after].y0 != y)
         break;
      i = after;
   }
   return i;
}

static void direction(vhw_way_t *d, const vector_t *v)
{
   float dx  = (float)(v->x1 - v->x0);
   float dy  = (float)(v->y1 - v->y0);
   float len = (float)sqrt(dx * dx + dy * dy);
   if (len < 1.0f)
      len = 1.0f;
   d->x = dx / len;
   d->y = dy / len;
}

/* Where the vector was a frame ago: the one of that frame whose ends are
 * nearest to its own.  What has not moved is found at once, next after
 * the last one's; a frame of very many looks only around where it would
 * be if both lists went on alike. */
static void find_moved(vhw_moved_t *m, const vector_t *v, long i, long count,
      const vector_t *before, long n, long *last)
{
   long from = 0, to = n, best = MOVED_MOST + 1, at = -1, j = *last + 1;

   m->x0 = m->y0 = m->x1 = m->y1 = 0;
   if (j < n && before[j].x0 == v->x0 && before[j].y0 == v->y0
         && before[j].x1 == v->x1 && before[j].y1 == v->y1)
   {
      *last = j;
      return;
   }
   if (n > MOVED_TRIES / count)
   {
      long reach = MOVED_TRIES / count / 2 + 1;
      long mid   = (long)((double)i * (double)n / (double)count);
      from = mid > reach ? mid - reach : 0;
      to   = mid + reach < n ? mid + reach : n;
   }
   for (j = from; j < to; j++)
   {
      long far;
      if (!before[j].color)
         continue;
      far  = labs(before[j].x0 - v->x0) + labs(before[j].y0 - v->y0);
      if (far >= best)
         continue;
      far += labs(before[j].x1 - v->x1) + labs(before[j].y1 - v->y1);
      if (far < best)
      {
         best = far;
         at   = j;
         if (!far)
            break;
      }
   }
   if (at < 0)
      return;
   *last = at;
   m->x0 = (short)(before[at].x0 - v->x0);
   m->y0 = (short)(before[at].y0 - v->y0);
   m->x1 = (short)(before[at].x1 - v->x1);
   m->y1 = (short)(before[at].y1 - v->y1);
}

/* A corner.  The memory may be the GPU's: written once, in order, never
 * read. */
#define CORNER(px, py, outx, outy, side, along, movedx, movedy) \
   do { \
      to->x         = (px); \
      to->y         = (py); \
      to->ox        = (short)(outx); \
      to->oy        = (short)(outy); \
      to->intensity = v->color; \
      to->u         = (side); \
      to->v         = (along); \
      to->pad       = 0; \
      to->mx        = (movedx); \
      to->my        = (movedy); \
      to++; \
   } while (0)

/* Three quads a vector at most */
static unsigned build(vhw_vertex_t *to, const vector_t *list, long count,
      const vector_t *before, long before_count)
{
   vhw_vertex_t *start = to;
   vhw_way_t d, nd;
   long last  = -1, i;
   int joined = 0;
   int inx = 0, iny = 0;         /* the edge the line starts on, in VHW_OFFSETs */

   d.x  = d.y  = 0.0f;
   nd.x = nd.y = 0.0f;
   i    = next_lit(list, count, -1);
   while (i < count)
   {
      const vector_t *v = &list[i];
      long next         = next_drawn(list, count, i);
      short x0          = (short)(v->x0 - VHW_CENTRE);
      short y0          = (short)(v->y0 - VHW_CENTRE);
      short x1          = (short)(v->x1 - VHW_CENTRE);
      short y1          = (short)(v->y1 - VHW_CENTRE);
      vhw_moved_t m;
      int outx, outy, alongx, alongy;

      if (before_count)
         find_moved(&m, v, i, count, before, before_count, &last);
      else
         m.x0 = m.y0 = m.x1 = m.y1 = 0;

      if (x0 == x1 && y0 == y1)
      {
         const int one = (int)VHW_OFFSET;
         CORNER(x0, y0, -one,  one, 0, 2, m.x0, m.y0);
         CORNER(x0, y0,  one,  one, 2, 2, m.x0, m.y0);
         CORNER(x0, y0, -one, -one, 0, 0, m.x0, m.y0);
         CORNER(x0, y0,  one, -one, 2, 0, m.x0, m.y0);
         joined = 0;
         i      = next;
         continue;
      }

      if (joined)
         d = nd;
      else
         direction(&d, v);
      alongx = (int)(d.x * VHW_OFFSET);
      alongy = (int)(d.y * VHW_OFFSET);
      if (!joined)
      {
         /* the near cap */
         inx = -alongy;
         iny =  alongx;
         CORNER(x0, y0,  inx - alongx,  iny - alongy, 2, 0, m.x0, m.y0);
         CORNER(x0, y0, -inx - alongx, -iny - alongy, 2, 2, m.x0, m.y0);
         CORNER(x0, y0,  inx,  iny, 1, 0, m.x0, m.y0);
         CORNER(x0, y0, -inx, -iny, 1, 2, m.x0, m.y0);
      }

      outx   = -alongy;
      outy   =  alongx;
      joined = 0;
      if (next < count && list[next].x0 == v->x1 && list[next].y0 == v->y1
            && (list[next].x1 != v->x1 || list[next].y1 != v->y1))
      {
         float dot;
         direction(&nd, &list[next]);
         dot = d.x * nd.x + d.y * nd.y;
         if (dot >= 0.0f)
         {
            /* the edge both lines end on, half way between their own */
            float share = VHW_OFFSET / (1.0f + dot);
            outx        = (int)(-(d.y + nd.y) * share);
            outy        = (int)((d.x + nd.x) * share);
            joined      = 1;
         }
      }

      CORNER(x0, y0,  inx,   iny,  1, 0, m.x0, m.y0);
      CORNER(x0, y0, -inx,  -iny,  1, 2, m.x0, m.y0);
      CORNER(x1, y1,  outx,  outy, 1, 0, m.x1, m.y1);
      CORNER(x1, y1, -outx, -outy, 1, 2, m.x1, m.y1);
      if (!joined)
      {
         /* the far cap */
         CORNER(x1, y1,  outx,  outy, 1, 0, m.x1, m.y1);
         CORNER(x1, y1, -outx, -outy, 1, 2, m.x1, m.y1);
         CORNER(x1, y1,  outx + alongx,  outy + alongy, 0, 0, m.x1, m.y1);
         CORNER(x1, y1, -outx + alongx, -outy + alongy, 0, 2, m.x1, m.y1);
      }
      inx = outx;
      iny = outy;
      i   = next;
   }
   return (unsigned)(to - start) / 4;
}

/* --- the frame ---------------------------------------------------------- */

static float halton(unsigned i, unsigned base)
{
   float f = 1.0f, r = 0.0f;
   while (i)
   {
      f /= (float)base;
      r += f * (float)(i % base);
      i /= base;
   }
   return r;
}

int vhw_draw(const vector_t *list, long count, const vector_t *before, long before_count)
{
   const vhw_settings_t *s = &vhw_settings;
   vhw_frame_t f;
   vhw_vertex_t *v;
   unsigned w = s->width, h = s->height;
   int i;

   if (!context_up)
      return 0;
   memset(&f, 0, sizeof(f));
   if (vhw_upscaler)
   {
      struct retro_hw_upscaler_request req;
      memset(&req, 0, sizeof(req));
      if (vhw_upscaler->get_request(vhw_upscaler->handle, &req)
            && req.render_width && req.render_height)
      {
         /* the further the output is from what is drawn, the more places
          * in a pixel are taken in turn: 8 * ratio squared, 8 to 64 */
         float ratio    = (float)req.output_width / (float)req.render_width;
         unsigned turns = (unsigned)(8.0f * ratio * ratio + 0.999f);
         if (turns < 8)  turns = 8;
         if (turns > 64) turns = 64;
         w           = req.render_width;
         h           = req.render_height;
         f.upscale   = 1;
         f.jitter_x  = halton(jitter_count % turns, 2) - 0.5f;
         f.jitter_y  = halton(jitter_count % turns, 3) - 0.5f;
      }
   }
   f.upscale_reset = cut || !upscaling || w != frame_w || h != frame_h;

   v = backend->frame_begin(w, h, count > 0 ? (unsigned)count * 3u : 1u);
   if (!v)
      return 0;
   if (!f.upscale || f.upscale_reset)
      before_count = 0;
   f.num_quads   = build(v, list, count, before, before_count);
   f.width       = w;
   f.height      = h;
   f.glow        = s->glow_max > 0.0f;
   f.clear_alpha = 1.0f - s->glow_max;
   for (i = 0; i < VHW_PASSES; i++)
   {
      vhw_pass_t *p    = &f.pass[i];
      float width      = s->line_width * (i == VHW_GLOW ? s->glow_width : 1.0f);
      float brightness = (i == VHW_GLOW ? 200.0f : s->line_brightness) / 127.0f;
      /* a unit of the Vectrex's in clip space, whose y goes up */
      float ux =  2.0f * s->scale_x / (float)ALG_MAX_X;
      float uy = -2.0f * s->scale_y / (float)ALG_MAX_Y;
      p->xform[0]  = ux * 32767.0f;
      p->xform[1]  = uy * 32767.0f;
      p->xform[2]  = ux * (float)VHW_CENTRE + 2.0f * s->shift_x - 1.0f + 2.0f * f.jitter_x / (float)w;
      p->xform[3]  = uy * (float)VHW_CENTRE + 1.0f - 2.0f * s->shift_y - 2.0f * f.jitter_y / (float)h;
      p->width[0]  = ux * width * (32767.0f / VHW_OFFSET);
      p->width[1]  = uy * width * (32767.0f / VHW_OFFSET);
      p->width[2]  = i == VHW_GLOW ? 0.75f : 0.5f;
      p->color[0]  = s->tint[0] * brightness;
      p->color[1]  = s->tint[1] * brightness;
      p->color[2]  = s->tint[2] * brightness;
      p->color[3]  = brightness;
      p->motion[0] = 32767.0f * s->scale_x * (float)w / (float)ALG_MAX_X;
      p->motion[1] = 32767.0f * s->scale_y * (float)h / (float)ALG_MAX_Y;
   }
   memcpy(f.grade, hdr_grade, sizeof(f.grade));
   backend->frame_end(&f);
   upscaling = f.upscale;
   frame_w   = w;
   frame_h   = h;
   cut       = 0;
   jitter_count++;
   return 1;
}

#endif /* HAVE_HW_RENDER */
