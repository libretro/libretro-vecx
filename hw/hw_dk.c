/*
 * hw_dk.c: the deko3d renderer, for the Nintendo Switch, on the
 * frontend's device and a queue of its own.
 *
 * There is an image for each of the frontend's sync indices.  The one of
 * the index that is current is the core's to draw into: the frontend has
 * waited until nothing reads it.  What else a frame writes - its commands,
 * its parameters, its vertices - belongs to a slot with a fence of its
 * own, for the index stands still while the frontend skips frames, and
 * then says nothing of the core's own work.  A slot is written again only
 * when its fence has been passed.  Nothing waits for the GPU outside
 * teardown; with no slot free a frame is not drawn.
 *
 * The vertices are written straight into memory the GPU reads, and the
 * image is handed over as it is.  What every frame draws with is bound
 * once, in init: a queue keeps its state.  The shaders are DKSH, the GPU's
 * own code, that the tree carries: Maxwell's for the Switch (hw/dksh) and
 * Ampere's for the Switch 2 (hw/dksh2).
 *
 * deko3d is a library, linked with the frontend.  One built without its
 * deko3d driver has none, so the functions are weak here, and where they
 * are missing the renderer does not start.  It ends the process where it
 * finds no memory, so what it is given is allocated here.
 */
#ifdef HAVE_HW_DEKO3D

#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <malloc.h>

#include "libretro_deko3d.h"
#include "hw_rhi.h"

/* the same for either console's GPU */
#ifdef __SWITCH2__
#include "dksh2/line_vert.h"
#include "dksh2/line_frag.h"
#else
#include "dksh/line_vert.h"
#include "dksh/line_frag.h"
#endif

#define DKF_LIST \
   DKF(dkMemBlockCreate) DKF(dkMemBlockDestroy) DKF(dkMemBlockGetCpuAddr) DKF(dkMemBlockGetGpuAddr) \
   DKF(dkFenceWait) DKF(dkCmdBufCreate) DKF(dkCmdBufDestroy) DKF(dkCmdBufAddMemory) \
   DKF(dkCmdBufFinishList) DKF(dkCmdBufClear) DKF(dkCmdBufBarrier) DKF(dkCmdBufBindShaders) \
   DKF(dkCmdBufBindUniformBuffers) DKF(dkCmdBufBindTextures) DKF(dkCmdBufBindImageDescriptorSet) \
   DKF(dkCmdBufBindSamplerDescriptorSet) DKF(dkCmdBufBindRenderTargets) \
   DKF(dkCmdBufBindRasterizerState) DKF(dkCmdBufBindColorState) DKF(dkCmdBufBindColorWriteState) \
   DKF(dkCmdBufBindBlendStates) DKF(dkCmdBufBindDepthStencilState) DKF(dkCmdBufBindVtxAttribState) \
   DKF(dkCmdBufBindVtxBufferState) DKF(dkCmdBufBindVtxBuffers) DKF(dkCmdBufBindIdxBuffer) \
   DKF(dkCmdBufSetViewports) DKF(dkCmdBufSetScissors) DKF(dkCmdBufClearColor) \
   DKF(dkCmdBufDrawIndexed) DKF(dkCmdBufCopyBufferToImage) DKF(dkQueueCreate) DKF(dkQueueDestroy) \
   DKF(dkQueueSignalFence) DKF(dkQueueSubmitCommands) DKF(dkQueueFlush) DKF(dkQueueWaitIdle) \
   DKF(dkShaderInitialize) DKF(dkShaderIsValid) DKF(dkImageLayoutInitialize) DKF(dkImageLayoutGetSize) \
   DKF(dkImageInitialize) DKF(dkImageDescriptorInitialize) \
   DKF(dkSamplerDescriptorInitialize)

#pragma weak dkMemBlockCreate
#pragma weak dkMemBlockDestroy
#pragma weak dkMemBlockGetCpuAddr
#pragma weak dkMemBlockGetGpuAddr
#pragma weak dkFenceWait
#pragma weak dkCmdBufCreate
#pragma weak dkCmdBufDestroy
#pragma weak dkCmdBufAddMemory
#pragma weak dkCmdBufFinishList
#pragma weak dkCmdBufClear
#pragma weak dkCmdBufBarrier
#pragma weak dkCmdBufBindShaders
#pragma weak dkCmdBufBindUniformBuffers
#pragma weak dkCmdBufBindTextures
#pragma weak dkCmdBufBindImageDescriptorSet
#pragma weak dkCmdBufBindSamplerDescriptorSet
#pragma weak dkCmdBufBindRenderTargets
#pragma weak dkCmdBufBindRasterizerState
#pragma weak dkCmdBufBindColorState
#pragma weak dkCmdBufBindColorWriteState
#pragma weak dkCmdBufBindBlendStates
#pragma weak dkCmdBufBindDepthStencilState
#pragma weak dkCmdBufBindVtxAttribState
#pragma weak dkCmdBufBindVtxBufferState
#pragma weak dkCmdBufBindVtxBuffers
#pragma weak dkCmdBufBindIdxBuffer
#pragma weak dkCmdBufSetViewports
#pragma weak dkCmdBufSetScissors
#pragma weak dkCmdBufClearColor
#pragma weak dkCmdBufDrawIndexed
#pragma weak dkCmdBufCopyBufferToImage
#pragma weak dkQueueCreate
#pragma weak dkQueueDestroy
#pragma weak dkQueueSignalFence
#pragma weak dkQueueSubmitCommands
#pragma weak dkQueueFlush
#pragma weak dkQueueWaitIdle
#pragma weak dkShaderInitialize
#pragma weak dkShaderIsValid
#pragma weak dkImageLayoutInitialize
#pragma weak dkImageLayoutGetSize
#pragma weak dkImageInitialize
#pragma weak dkImageDescriptorInitialize
#pragma weak dkSamplerDescriptorInitialize

#define DKR_SLOTS   4
#define DKR_IMAGES  8                    /* sync indices there may be */
#define DKR_CMD     16384u               /* a frame's commands take under 1 KB */
#define DKR_DOTS    (VHW_DOT_SIZE * VHW_DOT_SIZE)

/* What lies where in the block that is made once: a slot's commands and
 * its passes' parameters, then what every frame reads */
#define DKR_SLOT_SIZE   (DKR_CMD + VHW_PASSES * DK_UNIFORM_BUF_ALIGNMENT)
#define DKR_SETUP_AT    (DKR_SLOTS * DKR_SLOT_SIZE)
#define DKR_IMAGESET_AT (DKR_SETUP_AT + DKR_CMD)
#define DKR_SAMPLER_AT  (DKR_IMAGESET_AT + VHW_PASSES * sizeof(DkImageDescriptor))
#define DKR_DOTS_AT     (DKR_IMAGESET_AT + 256u)
#define DKR_INDEX_AT    (DKR_DOTS_AT + VHW_PASSES * DKR_DOTS)
#define DKR_FIXED_SIZE  (DKR_INDEX_AT + VHW_QUADS_PER_DRAW * 6u * sizeof(unsigned short))

typedef struct dkr_block
{
   DkMemBlock mem;
   void *storage;
   unsigned char *map;
   DkGpuAddr addr;
} dkr_block_t;

typedef struct dkr_image
{
   DkMemBlock mem;
   void *storage;
   DkImage image;
   unsigned w, h;
} dkr_image_t;

typedef struct dkr_slot
{
   DkCmdBuf cmd;
   DkFence fence;
   dkr_block_t vb;
   unsigned cap;                         /* quads vb holds */
   int flying;                           /* submitted, not yet seen finished */
} dkr_slot_t;

static struct
{
   const struct retro_hw_render_interface_deko3d *iface;
   DkDevice dev;
   DkQueue queue;
   DkCmdBuf setup;
   dkr_block_t fixed, code;
   DkShader shader[2];
   dkr_image_t dot[VHW_PASSES];
   dkr_image_t target[DKR_IMAGES];       /* by sync index */
   dkr_slot_t slot[DKR_SLOTS];
   unsigned cur, index;
} dkr;

/* --- what a device has to have ------------------------------------------ */

static int dkr_linked(void)
{
#define DKF(name) if (!name) return 0;
   DKF_LIST
#undef DKF
   return 1;
}

static DkMemBlock dkr_alloc(void **storage, unsigned bytes, unsigned flags)
{
   DkMemBlockMaker m;
   DkMemBlock mem;
   bytes    = (bytes + DK_MEMBLOCK_ALIGNMENT - 1u) & ~(DK_MEMBLOCK_ALIGNMENT - 1u);
   *storage = memalign(DK_MEMBLOCK_ALIGNMENT, bytes);
   if (!*storage)
      return NULL;
   dkMemBlockMakerDefaults(&m, dkr.dev, bytes);
   m.flags   = DkMemBlockFlags_GpuCached | flags;
   m.storage = *storage;
   mem       = dkMemBlockCreate(&m);
   if (!mem)
   {
      free(*storage);
      *storage = NULL;
   }
   return mem;
}

static int dkr_memory(dkr_block_t *b, unsigned bytes, unsigned flags)
{
   b->mem  = dkr_alloc(&b->storage, bytes, DkMemBlockFlags_CpuUncached | flags);
   if (!b->mem)
      return 0;
   b->map  = (unsigned char *)dkMemBlockGetCpuAddr(b->mem);
   b->addr = dkMemBlockGetGpuAddr(b->mem);
   return 1;
}

static void dkr_memory_free(dkr_block_t *b)
{
   if (b->mem)
      dkMemBlockDestroy(b->mem);
   free(b->storage);
   memset(b, 0, sizeof(*b));
}

static int dkr_image_make(dkr_image_t *im, DkImageFormat format, unsigned w, unsigned h, unsigned flags)
{
   DkImageLayoutMaker lm;
   DkImageLayout layout;

   dkImageLayoutMakerDefaults(&lm, dkr.dev);
   lm.flags         = flags;
   lm.format        = format;
   lm.dimensions[0] = w;
   lm.dimensions[1] = h;
   dkImageLayoutInitialize(&layout, &lm);
   im->mem = dkr_alloc(&im->storage, (unsigned)dkImageLayoutGetSize(&layout), DkMemBlockFlags_Image);
   if (!im->mem)
      return 0;
   dkImageInitialize(&im->image, &layout, im->mem, 0);
   im->w = w;
   im->h = h;
   return 1;
}

static void dkr_image_free(dkr_image_t *im)
{
   if (im->mem)
      dkMemBlockDestroy(im->mem);
   free(im->storage);
   memset(im, 0, sizeof(*im));
}

static int dkr_commands(DkCmdBuf *cmd, unsigned at)
{
   DkCmdBufMaker m;
   dkCmdBufMakerDefaults(&m, dkr.dev);
   *cmd = dkCmdBufCreate(&m);
   if (!*cmd)
      return 0;
   dkCmdBufAddMemory(*cmd, dkr.fixed.mem, at, DKR_CMD);
   return 1;
}

static int dkr_shaders(void)
{
   DkShaderMaker m;
   unsigned at = (sizeof(dksh_line_vert) + DK_SHADER_CODE_ALIGNMENT - 1u) & ~(DK_SHADER_CODE_ALIGNMENT - 1u);
   /* the end of a block of code is out of the hardware's reach */
   if (!dkr_memory(&dkr.code, at + sizeof(dksh_line_frag) + DK_SHADER_CODE_UNUSABLE_SIZE, DkMemBlockFlags_Code))
      return 0;
   memcpy(dkr.code.map, dksh_line_vert, sizeof(dksh_line_vert));
   memcpy(dkr.code.map + at, dksh_line_frag, sizeof(dksh_line_frag));
   dkShaderMakerDefaults(&m, dkr.code.mem, 0);
   dkShaderInitialize(&dkr.shader[0], &m);
   dkShaderMakerDefaults(&m, dkr.code.mem, at);
   dkShaderInitialize(&dkr.shader[1], &m);
   return dkShaderIsValid(&dkr.shader[0]) && dkShaderIsValid(&dkr.shader[1]);
}

/* the dots, a copy the GPU makes once, and the descriptors they are
 * sampled by */
static int dkr_dots(void)
{
   DkSampler s;
   int i;
   for (i = 0; i < VHW_PASSES; i++)
   {
      DkImageView view;
      DkCopyBuf from;
      DkImageRect rect;
      unsigned at = DKR_DOTS_AT + (unsigned)i * DKR_DOTS;
      if (!dkr_image_make(&dkr.dot[i], DkImageFormat_R8_Unorm, VHW_DOT_SIZE, VHW_DOT_SIZE, 0))
         return 0;
      memcpy(dkr.fixed.map + at, vhw_dot[i], DKR_DOTS);
      memset(&from, 0, sizeof(from));
      from.addr   = dkr.fixed.addr + at;
      memset(&rect, 0, sizeof(rect));
      rect.width  = VHW_DOT_SIZE;
      rect.height = VHW_DOT_SIZE;
      rect.depth  = 1;
      dkImageViewDefaults(&view, &dkr.dot[i].image);
      dkCmdBufCopyBufferToImage(dkr.setup, &from, &view, &rect, 0);
      dkImageDescriptorInitialize((DkImageDescriptor *)(dkr.fixed.map + DKR_IMAGESET_AT) + i, &view, false, false);
   }
   dkSamplerDefaults(&s);
   s.minFilter   = s.magFilter = DkFilter_Linear;
   s.wrapMode[0] = s.wrapMode[1] = s.wrapMode[2] = DkWrapMode_ClampToEdge;
   dkSamplerDescriptorInitialize((DkSamplerDescriptor *)(dkr.fixed.map + DKR_SAMPLER_AT), &s);
   dkCmdBufBarrier(dkr.setup, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
   return 1;
}

/* everything that is the same in every frame, on the queue from now on */
static void dkr_bind(void)
{
   const DkShader *shaders[2];
   DkRasterizerState rs;
   DkColorState cs;
   DkColorWriteState cw;
   DkDepthStencilState ds;
   DkVtxAttribState at[3];
   DkVtxBufferState vb;

   shaders[0] = &dkr.shader[0];
   shaders[1] = &dkr.shader[1];
   dkCmdBufBindShaders(dkr.setup, DkStageFlag_GraphicsMask, shaders, 2);
   dkRasterizerStateDefaults(&rs);
   rs.cullMode = DkFace_None;
   dkCmdBufBindRasterizerState(dkr.setup, &rs);
   dkColorStateDefaults(&cs);
   dkColorStateSetBlendEnable(&cs, 0, true);
   dkCmdBufBindColorState(dkr.setup, &cs);
   dkColorWriteStateDefaults(&cw);
   dkCmdBufBindColorWriteState(dkr.setup, &cw);
   dkDepthStencilStateDefaults(&ds);
   ds.depthTestEnable  = 0;
   ds.depthWriteEnable = 0;
   dkCmdBufBindDepthStencilState(dkr.setup, &ds);

   memset(at, 0, sizeof(at));
   at[0].offset = offsetof(vhw_vertex_t, x);
   at[0].size   = DkVtxAttribSize_2x16;
   at[0].type   = DkVtxAttribType_Snorm;
   at[1].offset = offsetof(vhw_vertex_t, ox);
   at[1].size   = DkVtxAttribSize_2x16;
   at[1].type   = DkVtxAttribType_Snorm;
   at[2].offset = offsetof(vhw_vertex_t, intensity);
   at[2].size   = DkVtxAttribSize_4x8;
   at[2].type   = DkVtxAttribType_Unorm;
   dkCmdBufBindVtxAttribState(dkr.setup, at, 3);
   vb.stride    = sizeof(vhw_vertex_t);
   vb.divisor   = 0;
   dkCmdBufBindVtxBufferState(dkr.setup, &vb, 1);
   dkCmdBufBindIdxBuffer(dkr.setup, DkIdxFormat_Uint16, dkr.fixed.addr + DKR_INDEX_AT);
   dkCmdBufBindImageDescriptorSet(dkr.setup, dkr.fixed.addr + DKR_IMAGESET_AT, VHW_PASSES);
   dkCmdBufBindSamplerDescriptorSet(dkr.setup, dkr.fixed.addr + DKR_SAMPLER_AT, 1);
}

static int dk_init(void)
{
   const struct retro_hw_render_interface_deko3d *iface = NULL;
   DkQueueMaker qm;
   int i;

   memset(&dkr, 0, sizeof(dkr));
   if (!dkr_linked())
   {
      vhw_log("vecx: the frontend was built without deko3d\n");
      return 0;
   }
   if (!vhw_environ(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &iface) || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_DEKO3D
         || iface->interface_version < RETRO_HW_RENDER_INTERFACE_DEKO3D_VERSION)
      return 0;
   dkr.iface = iface;
   dkr.dev   = iface->device;

   dkQueueMakerDefaults(&qm, dkr.dev);
   qm.flags  = DkQueueFlags_Graphics | DkQueueFlags_DisableZcull;
   dkr.queue = dkQueueCreate(&qm);
   if (!dkr.queue || !dkr_memory(&dkr.fixed, DKR_FIXED_SIZE, 0) || !dkr_shaders()
         || !dkr_commands(&dkr.setup, DKR_SETUP_AT))
      return 0;
   for (i = 0; i < DKR_SLOTS; i++)
      if (!dkr_commands(&dkr.slot[i].cmd, (unsigned)i * DKR_SLOT_SIZE))
         return 0;
   vhw_fill_indices((unsigned short *)(void *)(dkr.fixed.map + DKR_INDEX_AT));
   if (!dkr_dots())
      return 0;
   dkr_bind();
   dkQueueSubmitCommands(dkr.queue, dkCmdBufFinishList(dkr.setup));
   dkQueueFlush(dkr.queue);
   vhw_log("vecx: deko3d renderer\n");
   return 1;
}

static void dk_deinit(void)
{
   int i;
   if (!dkr.dev)
      return;
   /* teardown is the one place the GPU is waited for, the frontend's
    * reading included */
   dkr.iface->set_image(dkr.iface->handle, NULL, NULL);
   dkr.iface->wait_sync_index(dkr.iface->handle);
   if (dkr.queue)
      dkQueueWaitIdle(dkr.queue);
   for (i = 0; i < DKR_SLOTS; i++)
   {
      if (dkr.slot[i].cmd)
         dkCmdBufDestroy(dkr.slot[i].cmd);
      dkr_memory_free(&dkr.slot[i].vb);
   }
   if (dkr.setup)
      dkCmdBufDestroy(dkr.setup);
   if (dkr.queue)
      dkQueueDestroy(dkr.queue);
   for (i = 0; i < DKR_IMAGES; i++)
      dkr_image_free(&dkr.target[i]);
   for (i = 0; i < VHW_PASSES; i++)
      dkr_image_free(&dkr.dot[i]);
   dkr_memory_free(&dkr.code);
   dkr_memory_free(&dkr.fixed);
   memset(&dkr, 0, sizeof(dkr));
}

/* --- the frame ---------------------------------------------------------- */

/* a look at the slot's fence: a wait of no time */
static int dkr_free(dkr_slot_t *s)
{
   if (s->flying && dkFenceWait(&s->fence, 0) == DkResult_Success)
      s->flying = 0;
   return !s->flying;
}

/* The frame's size changed: an event.  A skipped frame may have left work
 * of the core's own on the image, so none may be under way; and from here
 * the frame is sure to be drawn, so that the frontend is given the new
 * image before it looks at the one it had. */
static int dkr_resize(dkr_image_t *im, unsigned w, unsigned h)
{
   dkr_image_t to;
   int i;
   for (i = 0; i < DKR_SLOTS; i++)
      if (!dkr_free(&dkr.slot[i]))
         return 0;
   memset(&to, 0, sizeof(to));
   if (!dkr_image_make(&to, DkImageFormat_RGBA8_Unorm, w, h,
            DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine))
      return 0;
   dkr_image_free(im);
   *im = to;
   return 1;
}

static vhw_vertex_t *dk_frame_begin(unsigned width, unsigned height, unsigned quads)
{
   unsigned next = (dkr.cur + 1) % DKR_SLOTS;
   dkr_slot_t *s = &dkr.slot[next];
   dkr_image_t *im;

   if (!dkr_free(s))
      return NULL;
   if (quads > s->cap)
   {
      dkr_memory_free(&s->vb);
      s->cap = 0;
      quads += quads / 2 + 1024;
      if (!dkr_memory(&s->vb, quads * 4 * sizeof(vhw_vertex_t), 0))
         return NULL;
      s->cap = quads;
   }
   dkr.index = dkr.iface->get_sync_index(dkr.iface->handle) % DKR_IMAGES;
   im        = &dkr.target[dkr.index];
   if ((im->w != width || im->h != height) && !dkr_resize(im, width, height))
      return NULL;
   dkr.cur = next;
   return (vhw_vertex_t *)(void *)s->vb.map;
}

static void dkr_pass(dkr_slot_t *s, int i, const vhw_pass_t *p, unsigned count)
{
   unsigned at = dkr.cur * DKR_SLOT_SIZE + DKR_CMD + (unsigned)i * DK_UNIFORM_BUF_ALIGNMENT;
   DkBlendState bl;
   DkBufExtents ub;
   DkResHandle tex = dkMakeTextureHandle((uint32_t)i, 0);
   unsigned from;

   memcpy(dkr.fixed.map + at, p, sizeof(*p));
   ub.addr = dkr.fixed.addr + at;
   ub.size = DK_UNIFORM_BUF_ALIGNMENT;
   dkCmdBufBindUniformBuffers(s->cmd, DkStage_Vertex, 0, &ub, 1);
   dkCmdBufBindTextures(s->cmd, DkStage_Fragment, 0, &tex, 1);

   /* the glow adds up to a most and no further: alpha counts it */
   dkBlendStateDefaults(&bl);
   bl.srcColorBlendFactor = i == VHW_GLOW ? DkBlendFactor_InvDstAlpha : DkBlendFactor_One;
   bl.srcAlphaBlendFactor = bl.srcColorBlendFactor;
   bl.dstColorBlendFactor = DkBlendFactor_One;
   bl.dstAlphaBlendFactor = DkBlendFactor_One;
   dkCmdBufBindBlendStates(s->cmd, 0, &bl, 1);
   for (from = 0; from < count; from += VHW_QUADS_PER_DRAW)
   {
      unsigned n = count - from;
      if (n > VHW_QUADS_PER_DRAW)
         n = VHW_QUADS_PER_DRAW;
      dkCmdBufDrawIndexed(s->cmd, DkPrimitive_Triangles, n * 6, 1, 0, (int32_t)(from * 4), 0);
   }
}

static void dk_frame_end(const vhw_frame_t *f)
{
   dkr_slot_t *s   = &dkr.slot[dkr.cur];
   dkr_image_t *im = &dkr.target[dkr.index];
   struct retro_deko3d_image out;
   DkImageView view;
   const DkImageView *views[1];
   DkViewport vp;
   DkScissor sc;
   DkBufExtents vb;
   float clear[4];
   int i;

   dkCmdBufClear(s->cmd);
   dkImageViewDefaults(&view, &im->image);
   views[0]  = &view;
   dkCmdBufBindRenderTargets(s->cmd, views, 1, NULL);
   vp.x      = 0.0f;
   vp.y      = 0.0f;
   vp.width  = (float)f->width;
   vp.height = (float)f->height;
   vp.near   = 0.0f;
   vp.far    = 1.0f;
   dkCmdBufSetViewports(s->cmd, 0, &vp, 1);
   sc.x      = 0;
   sc.y      = 0;
   sc.width  = f->width;
   sc.height = f->height;
   dkCmdBufSetScissors(s->cmd, 0, &sc, 1);
   clear[0]  = clear[1] = clear[2] = 0.0f;
   clear[3]  = f->clear_alpha;
   dkCmdBufClearColor(s->cmd, 0, DkColorMask_RGBA, clear);
   vb.addr   = s->vb.addr;
   vb.size   = s->cap * 4 * (unsigned)sizeof(vhw_vertex_t);
   dkCmdBufBindVtxBuffers(s->cmd, 0, &vb, 1);
   for (i = f->glow ? VHW_GLOW : VHW_LINE; i < VHW_PASSES; i++)
      dkr_pass(s, i, &f->pass[i], f->num_quads);

   dkQueueSubmitCommands(dkr.queue, dkCmdBufFinishList(s->cmd));
   dkQueueSignalFence(dkr.queue, &s->fence, true);
   dkQueueFlush(dkr.queue);
   s->flying = 1;

   out.image        = &im->image;
   out.x            = 0;
   out.y            = 0;
   out.width        = f->width;
   out.height       = f->height;
   out.image_width  = im->w;
   out.image_height = im->h;
   dkr.iface->set_image(dkr.iface->handle, &out, &s->fence);
}

const vhw_backend_t vhw_backend_dk =
{
   "deko3d", 0, 0, dk_init, dk_deinit, dk_frame_begin, dk_frame_end
};

#endif /* HAVE_HW_DEKO3D */
