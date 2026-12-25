/*
 * hw_metal.c: the Metal renderer, for macOS, iOS and tvOS, on the
 * frontend's device and command queue.
 *
 * Metal has no C interface: this sends its objects their messages through
 * the Objective-C runtime, and links to that alone.  The shaders are AIR
 * the tree carries (hw/air, made by tools/hw_shaders/compile.sh): no
 * Metal source exists in the core and nothing is compiled.  Every
 * pipeline state is made in init, never at a draw.
 *
 * What the CPU writes for a frame - its parameters and its vertices - is
 * one buffer of a slot, and a slot is written again only once the command
 * buffer of its last frame has completed, which is asked and never waited
 * for.  The picture is one of a ring of textures.  The frontend draws
 * from it on the queue the frame was drawn on, where work runs in the
 * order it was committed, so there is no fence: a texture is drawn into
 * again when the frontend's sync index says its frames with it are
 * committed (mtl_target_pick).  With no slot or no picture free a frame
 * is not drawn.  It is handed over without a copy.  Command buffers keep
 * what they use, so what is retired is released at once.
 *
 * A frame is one pass that clears what it draws into.  There is no depth:
 * what is drawn adds up.  With HDR it goes into half floats that a second
 * pass encodes.
 */
#ifdef HAVE_HW_METAL

#include <stddef.h>
#include <string.h>

#include <TargetConditionals.h>
#include <objc/message.h>
#include <objc/runtime.h>

#include "libretro_metal.h"
#include "hw_rhi.h"

#include "air/line_vert.h"
#include "air/line_frag.h"
#include "air/screen_vert.h"
#include "air/encode_frag.h"

/* Of libdispatch.  Its header has this only where the compiler has
 * blocks.  Without a destructor the data is copied. */
extern id dispatch_data_create(const void *buffer, size_t size, void *queue,
      void *destructor);

typedef unsigned long mtl_uint;   /* NSUInteger */

/* From Metal's headers */
#define MTL_FORMAT_R8             10
#define MTL_FORMAT_RGBA8          70
#define MTL_FORMAT_RGB10A2        90
#define MTL_FORMAT_RGBA16F        115
#define MTL_STORAGE_SHARED        0
#define MTL_STORAGE_PRIVATE       2
#define MTL_RESOURCE_STORAGE(m)   ((mtl_uint)(m) << 4)
#define MTL_USAGE_SHADER_READ     1
#define MTL_USAGE_RENDER_TARGET   4
#define MTL_VERTEX_UCHAR4_NORM    9
#define MTL_VERTEX_SHORT2_NORM    22
#define MTL_BLEND_ONE             1
#define MTL_BLEND_INV_DST_ALPHA   9
#define MTL_FILTER_LINEAR         1
#define MTL_PRIMITIVE_TRIANGLE    3
#define MTL_INDEX_UINT16          0
#define MTL_LOAD_DONT_CARE        0
#define MTL_LOAD_CLEAR            2
#define MTL_STORE                 1
#define MTL_STATUS_COMPLETED      4

typedef struct { mtl_uint width, height, depth; } mtl_size_t;
typedef struct { mtl_uint x, y, z; } mtl_origin_t;
typedef struct { double red, green, blue, alpha; } mtl_color_t;

/* where the shaders have them (tools/hw_shaders/gen_air.py) */
#define MTL_VB_STREAM    0     /* vertex function: the vertices */
#define MTL_VB_BLOCK     1     /* and its parameters */
#define MTL_FB_BLOCK     0     /* fragment function: its parameters */
#define MTL_TEX          0     /* and its texture and sampler */

#define MTL_SLOTS        9
#define MTL_TARGETS      8
#define MTL_PSO_ENC      VHW_PASSES
/* a slot's buffer: the parameters of the passes and of the encoder, at
 * offsets any GPU takes, then the vertices */
#define MTL_BLOCK_AT(i)  ((mtl_uint)(i) * 256u)
#define MTL_STREAM_AT    1024u
/* what there is room for from the start: some 2700 vectors, more than the
 * console's processor can have the beam draw in a frame.  A test asks for
 * less. */
#ifndef MTL_QUADS
#define MTL_QUADS        8192u
#endif
/* what is made once: the dots, then the indices */
#define MTL_DOT          (VHW_DOT_SIZE * VHW_DOT_SIZE)
#define MTL_INDICES_AT   (VHW_PASSES * MTL_DOT)
#define MTL_INDICES_SIZE (VHW_QUADS_PER_DRAW * 6u * sizeof(unsigned short))

typedef struct mtl_slot
{
   id buf;
   char *map;
   unsigned cap;   /* quads buf holds */
   id flown;       /* the command buffer of its last frame, kept */
} mtl_slot_t;

/* a picture: given is the turn it was handed over in, taken the one in
 * which another took its place */
typedef struct mtl_target
{
   id tex;
   unsigned given, taken, order;
   int lent;
} mtl_target_t;

static struct
{
   const struct retro_hw_render_interface_metal *iface;
   id dev, queue;
   id pso[VHW_PASSES + 1];
   id sampler;
   id dot[VHW_PASSES];
   id indices;
   id scene;                  /* with HDR, what is drawn into */
   mtl_slot_t slot[MTL_SLOTS];
   mtl_target_t target[MTL_TARGETS];
   unsigned w, h;             /* the pictures' size */
   unsigned nslots, ntargets, cur;
   int drawn, shown;          /* targets: this frame's, the one handed over */
   unsigned nindex, index, turn, order;     /* the sync index */
} mtl;

/* --- messages, by what they take and return ---------------------------- */

/* objc_msgSend() goes on to the method with the arguments as they are:
 * it has to be called as what the method is, never as what it is
 * declared. */
static void (*mtl_message)(void) = (void (*)(void))objc_msgSend;

#define MTL_SEL(name) sel_registerName(name)

static id mtl_send(id object, const char *name)
{
   return ((id (*)(id, SEL))mtl_message)(object, MTL_SEL(name));
}

static id mtl_send_uint(id object, const char *name, mtl_uint value)
{
   return ((id (*)(id, SEL, mtl_uint))mtl_message)(object, MTL_SEL(name), value);
}

static id mtl_send_id(id object, const char *name, id value)
{
   return ((id (*)(id, SEL, id))mtl_message)(object, MTL_SEL(name), value);
}

static void mtl_set(id object, const char *name, mtl_uint value)
{
   ((void (*)(id, SEL, mtl_uint))mtl_message)(object, MTL_SEL(name), value);
}

static void mtl_set_id(id object, const char *name, id value)
{
   ((void (*)(id, SEL, id))mtl_message)(object, MTL_SEL(name), value);
}

static void mtl_buffer_at(id object, const char *name, id buffer, mtl_uint offset, mtl_uint index)
{
   ((void (*)(id, SEL, id, mtl_uint, mtl_uint))mtl_message)(object, MTL_SEL(name),
         buffer, offset, index);
}

static void mtl_id_at(id object, const char *name, id value, mtl_uint index)
{
   ((void (*)(id, SEL, id, mtl_uint))mtl_message)(object, MTL_SEL(name), value, index);
}

/* the caller's to release */
static id mtl_new(const char *name)
{
   return mtl_send((id)objc_getClass(name), "new");
}

static void mtl_release(id *object)
{
   if (*object)
      mtl_send(*object, "release");
   *object = NULL;
}

/* What the calls hand out without a reference goes with this.  Every
 * entry that sends more than a question has one. */
static id mtl_pool_new(void)
{
   return mtl_new("NSAutoreleasePool");
}

static void mtl_pool_drain(id pool)
{
   mtl_send(pool, "drain");
}

static void mtl_log_error(const char *what, id error)
{
   id text = error ? mtl_send(error, "localizedDescription") : NULL;
   vhw_log("vecx: Metal: %.40s: %.400s\n", what,
         text ? (const char *)mtl_send(text, "UTF8String") : "no reason given");
}

/* --- buffers and textures ---------------------------------------------- */

static id mtl_buffer_new(mtl_uint size, mtl_uint storage)
{
   return ((id (*)(id, SEL, mtl_uint, mtl_uint))mtl_message)(mtl.dev,
         MTL_SEL("newBufferWithLength:options:"), size, MTL_RESOURCE_STORAGE(storage));
}

static id mtl_texture_new(mtl_uint format, unsigned w, unsigned h, mtl_uint usage)
{
   id tex;
   id desc = mtl_new("MTLTextureDescriptor");
   mtl_set(desc, "setPixelFormat:", format);
   mtl_set(desc, "setWidth:", w);
   mtl_set(desc, "setHeight:", h);
   mtl_set(desc, "setStorageMode:", MTL_STORAGE_PRIVATE);
   mtl_set(desc, "setUsage:", usage);
   tex = mtl_send_id(mtl.dev, "newTextureWithDescriptor:", desc);
   mtl_release(&desc);
   return tex;
}

/* room for this many quads */
static int mtl_slot_room(mtl_slot_t *s, unsigned quads)
{
   mtl_release(&s->buf);
   s->map = NULL;
   s->cap = 0;
   s->buf = mtl_buffer_new(MTL_STREAM_AT + (mtl_uint)quads * 4 * sizeof(vhw_vertex_t),
         MTL_STORAGE_SHARED);
   if (!s->buf || !(s->map = (char *)mtl_send(s->buf, "contents")))
      return 0;
   s->cap = quads;
   return 1;
}

/* the GPU has read all the slot's frame gave it; asked, never waited for */
static int mtl_slot_done(mtl_slot_t *s)
{
   if (!s->flown)
      return 1;
   if (((mtl_uint (*)(id, SEL))mtl_message)(s->flown, MTL_SEL("status")) < MTL_STATUS_COMPLETED)
      return 0;
   mtl_release(&s->flown);
   return 1;
}

/* The dots and the indices, which nothing but the GPU reads and which
 * never change: a copy it makes ahead of the first frame, on its queue */
static int mtl_init_fixed(void)
{
   mtl_origin_t zero;
   mtl_size_t size;
   id from = mtl_buffer_new(MTL_INDICES_AT + MTL_INDICES_SIZE, MTL_STORAGE_SHARED);
   char *map = from ? (char *)mtl_send(from, "contents") : NULL;
   id cmd  = mtl_send(mtl.queue, "commandBuffer");
   id blit;
   int i, ok = map && cmd;

   for (i = 0; ok && i < VHW_PASSES; i++)
      ok = (mtl.dot[i] = mtl_texture_new(MTL_FORMAT_R8, VHW_DOT_SIZE, VHW_DOT_SIZE,
               MTL_USAGE_SHADER_READ)) != NULL;
   if (ok)
      ok = (mtl.indices = mtl_buffer_new(MTL_INDICES_SIZE, MTL_STORAGE_PRIVATE)) != NULL;
   if (ok)
   {
      memset(&zero, 0, sizeof(zero));
      size.width  = VHW_DOT_SIZE;
      size.height = VHW_DOT_SIZE;
      size.depth  = 1;
      blit = mtl_send(cmd, "blitCommandEncoder");
      for (i = 0; i < VHW_PASSES; i++)
      {
         memcpy(map + i * MTL_DOT, vhw_dot[i], MTL_DOT);
         ((void (*)(id, SEL, id, mtl_uint, mtl_uint, mtl_uint, mtl_size_t, id,
               mtl_uint, mtl_uint, mtl_origin_t))mtl_message)(blit,
               MTL_SEL("copyFromBuffer:sourceOffset:sourceBytesPerRow:"
                  "sourceBytesPerImage:sourceSize:toTexture:destinationSlice:"
                  "destinationLevel:destinationOrigin:"),
               from, (mtl_uint)i * MTL_DOT, VHW_DOT_SIZE, MTL_DOT, size, mtl.dot[i], 0, 0, zero);
      }
      vhw_fill_indices((unsigned short *)(void *)(map + MTL_INDICES_AT));
      ((void (*)(id, SEL, id, mtl_uint, id, mtl_uint, mtl_uint))mtl_message)(blit,
            MTL_SEL("copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:"),
            from, MTL_INDICES_AT, mtl.indices, 0, MTL_INDICES_SIZE);
      mtl_send(blit, "endEncoding");
      mtl_send(cmd, "commit");
   }
   mtl_release(&from);
   return ok;
}

/* --- pipeline states: all of them, at init ----------------------------- */

static id mtl_function(const unsigned char *air, size_t size, const char *name)
{
   id error = NULL, function = NULL;
   id data  = dispatch_data_create(air, size, NULL, NULL);
   id lib   = ((id (*)(id, SEL, id, id *))mtl_message)(mtl.dev,
         MTL_SEL("newLibraryWithData:error:"), data, &error);
   mtl_release(&data);
   if (!lib)
   {
      mtl_log_error(name, error);
      return NULL;
   }
   function = mtl_send_id(lib, "newFunctionWithName:",
         ((id (*)(id, SEL, const char *))mtl_message)((id)objc_getClass("NSString"),
            MTL_SEL("stringWithUTF8String:"), name));
   mtl_release(&lib);
   if (!function)
      vhw_log("vecx: Metal: no function %s in its library\n", name);
   return function;
}

static void mtl_attribute(id desc, unsigned location, mtl_uint format, mtl_uint offset)
{
   id a = mtl_send_uint(mtl_send(desc, "attributes"), "objectAtIndexedSubscript:", location);
   mtl_set(a, "setFormat:", format);
   mtl_set(a, "setOffset:", offset);
   mtl_set(a, "setBufferIndex:", MTL_VB_STREAM);
}

static int mtl_pso(int which, id vs, id fs, id layout)
{
   id error = NULL, color;
   id desc  = mtl_new("MTLRenderPipelineDescriptor");

   mtl_set_id(desc, "setVertexFunction:", vs);
   mtl_set_id(desc, "setFragmentFunction:", fs);
   color = mtl_send_uint(mtl_send(desc, "colorAttachments"), "objectAtIndexedSubscript:", 0);
   if (which == MTL_PSO_ENC)
      mtl_set(color, "setPixelFormat:", MTL_FORMAT_RGB10A2);
   else
   {
      /* the glow fades out as it nears the most it may add, which the
       * alpha it is drawn over counts up to */
      mtl_uint src = which == VHW_GLOW ? MTL_BLEND_INV_DST_ALPHA : MTL_BLEND_ONE;
      mtl_set_id(desc, "setVertexDescriptor:", layout);
      mtl_set(color, "setPixelFormat:", vhw_hdr ? MTL_FORMAT_RGBA16F : MTL_FORMAT_RGBA8);
      ((void (*)(id, SEL, BOOL))mtl_message)(color, MTL_SEL("setBlendingEnabled:"), 1);
      mtl_set(color, "setSourceRGBBlendFactor:", src);
      mtl_set(color, "setSourceAlphaBlendFactor:", src);
      mtl_set(color, "setDestinationRGBBlendFactor:", MTL_BLEND_ONE);
      mtl_set(color, "setDestinationAlphaBlendFactor:", MTL_BLEND_ONE);
   }
   mtl.pso[which] = ((id (*)(id, SEL, id, id *))mtl_message)(mtl.dev,
         MTL_SEL("newRenderPipelineStateWithDescriptor:error:"), desc, &error);
   mtl_release(&desc);
   if (!mtl.pso[which])
      mtl_log_error("a pipeline state", error);
   return mtl.pso[which] != NULL;
}

static int mtl_init_pipelines(void)
{
   id layout, l0, desc;
   id vs = mtl_function(air_line_vert, sizeof(air_line_vert), "line_vert");
   id fs = mtl_function(air_line_frag, sizeof(air_line_frag), "line_frag");
   int i, ok = vs && fs;

   layout = mtl_send((id)objc_getClass("MTLVertexDescriptor"), "vertexDescriptor");
   mtl_attribute(layout, 0, MTL_VERTEX_SHORT2_NORM, offsetof(vhw_vertex_t, x));
   mtl_attribute(layout, 1, MTL_VERTEX_SHORT2_NORM, offsetof(vhw_vertex_t, ox));
   mtl_attribute(layout, 2, MTL_VERTEX_UCHAR4_NORM, offsetof(vhw_vertex_t, intensity));
   l0 = mtl_send_uint(mtl_send(layout, "layouts"), "objectAtIndexedSubscript:", MTL_VB_STREAM);
   mtl_set(l0, "setStride:", sizeof(vhw_vertex_t));
   for (i = 0; ok && i < VHW_PASSES; i++)
      ok = mtl_pso(i, vs, fs, layout);
   mtl_release(&vs);
   mtl_release(&fs);
   if (ok && vhw_hdr)
   {
      vs = mtl_function(air_screen_vert, sizeof(air_screen_vert), "screen_vert");
      fs = mtl_function(air_encode_frag, sizeof(air_encode_frag), "encode_frag");
      ok = vs && fs && mtl_pso(MTL_PSO_ENC, vs, fs, NULL);
      mtl_release(&vs);
      mtl_release(&fs);
   }
   if (!ok)
      return 0;
   /* a new one clamps to the edge */
   desc = mtl_new("MTLSamplerDescriptor");
   mtl_set(desc, "setMinFilter:", MTL_FILTER_LINEAR);
   mtl_set(desc, "setMagFilter:", MTL_FILTER_LINEAR);
   mtl.sampler = mtl_send_id(mtl.dev, "newSamplerStateWithDescriptor:", desc);
   mtl_release(&desc);
   return mtl.sampler != NULL;
}

/* --- the pictures ------------------------------------------------------ */

/* How far the frontend's sync index has gone round since it was last
 * looked at: no less than this.  It stands still while the frontend
 * skips frames. */
static void mtl_turn(void)
{
   unsigned now = mtl.iface->get_sync_index(mtl.iface->handle);
   if (now >= mtl.nindex)
      return;
   mtl.turn += (now + mtl.nindex - mtl.index) % mtl.nindex;
   mtl.index = now;
}

/* A target no frame of the frontend's still to be committed reads.  When
 * its index comes to a value, the frontend has committed what it drew
 * from the picture handed over under it, and it draws from a picture
 * until the next takes its place: so one is free once the index has gone
 * all the way round since that.  One replaced in the very turn it was
 * given in was never drawn from at all, and is taken where there is no
 * other.  The one handed over last is the frontend's.  With none there
 * is no frame. */
static int mtl_target_pick(void)
{
   unsigned i;
   int sure = -1, skipped = -1;
#define MTL_OLDER(t, than) ((than) < 0 || (int)((t)->order - mtl.target[than].order) < 0)
   for (i = 0; i < mtl.ntargets; i++)
   {
      mtl_target_t *t = &mtl.target[i];
      if ((int)i == mtl.shown)
         continue;
      if (!t->lent || mtl.turn - t->taken >= mtl.nindex)
      {
         t->lent = 0;
         if (MTL_OLDER(t, sure))
            sure = (int)i;
      }
      else if (t->given == t->taken && MTL_OLDER(t, skipped))
         skipped = (int)i;
   }
#undef MTL_OLDER
   return sure >= 0 ? sure : skipped;
}

/* The frame's size changed: an event, and all the pictures are made for
 * it at once.  The frontend keeps the one it has for as long as it needs
 * it.  Where there is no memory for the new ones the old ones stay. */
static int mtl_resize(unsigned w, unsigned h)
{
   const mtl_uint usage = MTL_USAGE_RENDER_TARGET | MTL_USAGE_SHADER_READ;
   id tex[MTL_TARGETS], scene = NULL;
   unsigned i;
   int ok = 1;

   memset(tex, 0, sizeof(tex));
   if (vhw_hdr)
      ok = (scene = mtl_texture_new(MTL_FORMAT_RGBA16F, w, h, usage)) != NULL;
   for (i = 0; ok && i < mtl.ntargets; i++)
      ok = (tex[i] = mtl_texture_new(vhw_hdr ? MTL_FORMAT_RGB10A2 : MTL_FORMAT_RGBA8,
               w, h, usage)) != NULL;
   if (!ok)
   {
      mtl_release(&scene);
      for (i = 0; i < mtl.ntargets; i++)
         mtl_release(&tex[i]);
      return 0;
   }
   mtl_release(&mtl.scene);
   mtl.scene = scene;
   for (i = 0; i < mtl.ntargets; i++)
   {
      mtl_release(&mtl.target[i].tex);
      memset(&mtl.target[i], 0, sizeof(mtl.target[i]));
      mtl.target[i].tex = tex[i];
   }
   mtl.order = 0;
   mtl.shown = -1;
   mtl.w     = w;
   mtl.h     = h;
   return 1;
}

/* --- init -------------------------------------------------------------- */

/* The context outlives the frontend's video driver (cache_context), so
 * the interface is asked for again at every frame */
static int mtl_fetch(void)
{
   const struct retro_hw_render_interface_metal *iface = NULL;
   if (!vhw_environ(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &iface) || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_METAL
         || iface->interface_version < RETRO_HW_RENDER_INTERFACE_METAL_VERSION
         || !iface->device || !iface->command_queue)
      return 0;
   /* a context that was kept goes on with the device it has */
   if (mtl.dev && (mtl.dev != (id)iface->device || mtl.queue != (id)iface->command_queue))
      return 0;
   mtl.iface = iface;
   mtl.dev   = (id)iface->device;
   mtl.queue = (id)iface->command_queue;
   return 1;
}

static int mtl_init(void)
{
   unsigned i, mask;
   int ok;
   id pool;

   memset(&mtl, 0, sizeof(mtl));
   if (!mtl_fetch())
   {
      vhw_log("vecx: Metal: the frontend has no render interface for it\n");
      return 0;
   }
   mtl.shown = -1;
   mask      = mtl.iface->get_sync_index_mask(mtl.iface->handle);
   for (i = 0; i < 32; i++)
      if (mask & (1u << i))
         mtl.nindex = i + 1;
   /* One more slot than the frontend has frames in flight, and two for the
    * frames it throws away when it runs ahead, which come in a burst.  Two
    * more pictures than it has indices: the one it holds, and one for the
    * turn round; what was thrown away is drawn over. */
   if (!mtl.nindex)
      mtl.nindex = 1;
   if (mtl.nindex > MTL_TARGETS - 2)
      mtl.nindex = MTL_TARGETS - 2;
   mtl.nslots   = mtl.nindex + 3;
   mtl.ntargets = mtl.nindex + 2;
   mtl.index    = mtl.iface->get_sync_index(mtl.iface->handle);
   if (mtl.index >= mtl.nindex)
      mtl.index = 0;

   pool = mtl_pool_new();
   ok   = mtl_init_pipelines() && mtl_init_fixed();
   for (i = 0; ok && i < mtl.nslots; i++)
      ok = mtl_slot_room(&mtl.slot[i], MTL_QUADS);
   mtl_pool_drain(pool);
   if (ok)
      vhw_log("vecx: Metal renderer, %u frame slots, %u pictures\n", mtl.nslots, mtl.ntargets);
   return ok;
}

/* Nothing is waited for: the command buffers in flight keep what they
 * use until they are done. */
static void mtl_deinit(void)
{
   unsigned i;
   id pool;
   if (!mtl.dev)
      return;
   pool = mtl_pool_new();
   mtl.iface->set_texture(mtl.iface->handle, NULL);
   for (i = 0; i < MTL_SLOTS; i++)
   {
      mtl_release(&mtl.slot[i].buf);
      mtl_release(&mtl.slot[i].flown);
   }
   for (i = 0; i < MTL_TARGETS; i++)
      mtl_release(&mtl.target[i].tex);
   for (i = 0; i < VHW_PASSES; i++)
      mtl_release(&mtl.dot[i]);
   for (i = 0; i <= MTL_PSO_ENC; i++)
      mtl_release(&mtl.pso[i]);
   mtl_release(&mtl.scene);
   mtl_release(&mtl.indices);
   mtl_release(&mtl.sampler);
   mtl_pool_drain(pool);
   memset(&mtl, 0, sizeof(mtl));
}

/* --- the frame --------------------------------------------------------- */

static vhw_vertex_t *mtl_frame_begin(unsigned width, unsigned height, unsigned quads)
{
   mtl_slot_t *s = NULL;
   unsigned i;
   int ok = 1;

   if (!mtl_fetch())
      return NULL;
   for (i = 1; i <= mtl.nslots && !s; i++)
      if (mtl_slot_done(&mtl.slot[(mtl.cur + i) % mtl.nslots]))
         s = &mtl.slot[(mtl.cur + i) % mtl.nslots];
   if (!s)
      return NULL;
   mtl_turn();
   if (quads > s->cap || mtl.w != width || mtl.h != height)
   {
      id pool = mtl_pool_new();
      if (quads > s->cap)
         ok = mtl_slot_room(s, quads + quads / 2 + 1024);
      if (ok && (mtl.w != width || mtl.h != height))
         ok = mtl_resize(width, height);
      mtl_pool_drain(pool);
   }
   if (!ok || (mtl.drawn = mtl_target_pick()) < 0)
      return NULL;
   mtl.cur = (unsigned)(s - mtl.slot);
   return (vhw_vertex_t *)(void *)(s->map + MTL_STREAM_AT);
}

/* a pass over the whole of a picture, cleared first where that says to
 * what alpha */
static id mtl_pass_begin(id cmd, id color, const float *clear_alpha)
{
   id a;
   id desc = mtl_send((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
   a = mtl_send_uint(mtl_send(desc, "colorAttachments"), "objectAtIndexedSubscript:", 0);
   mtl_set_id(a, "setTexture:", color);
   mtl_set(a, "setLoadAction:", clear_alpha ? MTL_LOAD_CLEAR : MTL_LOAD_DONT_CARE);
   mtl_set(a, "setStoreAction:", MTL_STORE);
   if (clear_alpha)
   {
      mtl_color_t black;
      black.red   = black.green = black.blue = 0.0;
      black.alpha = *clear_alpha;
      ((void (*)(id, SEL, mtl_color_t))mtl_message)(a, MTL_SEL("setClearColor:"), black);
   }
   return mtl_send_id(cmd, "renderCommandEncoderWithDescriptor:", desc);
}

static void mtl_draw_quads(id enc, unsigned count)
{
   SEL draw = MTL_SEL("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:");
   SEL move = MTL_SEL("setVertexBufferOffset:atIndex:");
   unsigned from;
   for (from = 0; from < count; from += VHW_QUADS_PER_DRAW)
   {
      unsigned n = count - from;
      if (n > VHW_QUADS_PER_DRAW)
         n = VHW_QUADS_PER_DRAW;
      /* by the buffer's offset: not every GPU adds to an index */
      if (count > VHW_QUADS_PER_DRAW)
         ((void (*)(id, SEL, mtl_uint, mtl_uint))mtl_message)(enc, move,
               MTL_STREAM_AT + (mtl_uint)from * 4 * sizeof(vhw_vertex_t), MTL_VB_STREAM);
      ((void (*)(id, SEL, mtl_uint, mtl_uint, mtl_uint, id, mtl_uint))mtl_message)(enc, draw,
            MTL_PRIMITIVE_TRIANGLE, (mtl_uint)n * 6, MTL_INDEX_UINT16, mtl.indices, 0);
   }
}

/* the picture is the frontend's to show, and the last one is not */
static void mtl_hand_over(void)
{
   mtl_target_t *t = &mtl.target[mtl.drawn];
   mtl.iface->set_texture(mtl.iface->handle, t->tex);
   if (mtl.shown >= 0)
   {
      mtl.target[mtl.shown].taken = mtl.turn;
      mtl.target[mtl.shown].order = ++mtl.order;
   }
   t->lent   = 1;
   t->given  = t->taken = mtl.turn;
   mtl.shown = mtl.drawn;
}

static void mtl_frame_end(const vhw_frame_t *f)
{
   mtl_slot_t *s = &mtl.slot[mtl.cur];
   id out        = mtl.target[mtl.drawn].tex;
   id pool       = mtl_pool_new();
   id cmd        = mtl_send(mtl.queue, "commandBuffer");
   id enc;
   int i;

   if (!cmd)
   {
      mtl_pool_drain(pool);
      return;
   }
   if ((enc = mtl_pass_begin(cmd, vhw_hdr ? mtl.scene : out, &f->clear_alpha)))
   {
      if (f->num_quads)
      {
         mtl_buffer_at(enc, "setVertexBuffer:offset:atIndex:", s->buf, MTL_STREAM_AT, MTL_VB_STREAM);
         mtl_id_at(enc, "setFragmentSamplerState:atIndex:", mtl.sampler, MTL_TEX);
         for (i = f->glow ? VHW_GLOW : VHW_LINE; i < VHW_PASSES; i++)
         {
            memcpy(s->map + MTL_BLOCK_AT(i), &f->pass[i], sizeof(f->pass[i]));
            mtl_set_id(enc, "setRenderPipelineState:", mtl.pso[i]);
            mtl_buffer_at(enc, "setVertexBuffer:offset:atIndex:", s->buf, MTL_BLOCK_AT(i), MTL_VB_BLOCK);
            mtl_id_at(enc, "setFragmentTexture:atIndex:", mtl.dot[i], MTL_TEX);
            mtl_draw_quads(enc, f->num_quads);
         }
      }
      mtl_send(enc, "endEncoding");
   }
   if (vhw_hdr && (enc = mtl_pass_begin(cmd, out, NULL)))
   {
      /* the frame as HDR10, from what was drawn */
      memcpy(s->map + MTL_BLOCK_AT(MTL_PSO_ENC), f->grade, sizeof(f->grade));
      mtl_set_id(enc, "setRenderPipelineState:", mtl.pso[MTL_PSO_ENC]);
      mtl_buffer_at(enc, "setFragmentBuffer:offset:atIndex:", s->buf, MTL_BLOCK_AT(MTL_PSO_ENC), MTL_FB_BLOCK);
      mtl_id_at(enc, "setFragmentTexture:atIndex:", mtl.scene, MTL_TEX);
      mtl_id_at(enc, "setFragmentSamplerState:atIndex:", mtl.sampler, MTL_TEX);
      ((void (*)(id, SEL, mtl_uint, mtl_uint, mtl_uint))mtl_message)(enc,
            MTL_SEL("drawPrimitives:vertexStart:vertexCount:"), MTL_PRIMITIVE_TRIANGLE, 0, 3);
      mtl_send(enc, "endEncoding");
   }

   /* before video_refresh: the frontend's work on the queue comes after */
   mtl_send(cmd, "commit");
   s->flown = mtl_send(cmd, "retain");
   mtl_hand_over();
   mtl_pool_drain(pool);
}

const vhw_backend_t vhw_backend_metal =
{
   "Metal", 0, 1, mtl_init, mtl_deinit, mtl_frame_begin, mtl_frame_end
};

#endif /* HAVE_HW_METAL */
