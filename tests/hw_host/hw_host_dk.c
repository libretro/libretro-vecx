/*
 * hw_host_dk.c: see hw_host.h.  deko3d without a Switch.
 *
 * The core is linked to devkitPro's own library, built with its checks on
 * over a stand-in for libnx (deko3d/), so a call it would refuse on the
 * console ends the run here.  The functions that draw are stood in front
 * of: each is noted down on its way through, and when the GPU gets to the
 * list it was in, OpenGL draws the same, with the shaders the DKSH was
 * made from.
 *
 * The GPU is as late as it may be: it does nothing until the frontend
 * waits for a frame.  What a list was to read is looked at when it is
 * submitted and again when it is run, and memory given back is held up
 * against the lists still to run and the image the frontend holds.  With
 * HOST_DK_SKIP=n the frontend looks at every n-th frame alone, and its
 * sync index stands still meanwhile; with HOST_DK_NOMEM=n the core's n-th
 * allocation for the GPU fails.  Built with __SWITCH2__ the device is that
 * console's, with its origin at the upper left.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>

#include "libretro_deko3d.h"
#include "switch.h"
#include "hw_host.h"

/* the library's own, under these names (deko3d/build.sh reads this list) */
void      real_dkMemBlockDestroy(DkMemBlock); /* REAL */
void      real_dkImageLayoutInitialize(DkImageLayout *, DkImageLayoutMaker const *); /* REAL */
void      real_dkImageInitialize(DkImage *, DkImageLayout const *, DkMemBlock, uint32_t); /* REAL */
void      real_dkImageDescriptorInitialize(DkImageDescriptor *, DkImageView const *, bool, bool); /* REAL */
void      real_dkSamplerDescriptorInitialize(DkSamplerDescriptor *, DkSampler const *); /* REAL */
void      real_dkShaderInitialize(DkShader *, DkShaderMaker const *); /* REAL */
DkCmdList real_dkCmdBufFinishList(DkCmdBuf); /* REAL */
void      real_dkCmdBufClear(DkCmdBuf); /* REAL */
void      real_dkCmdBufBindShaders(DkCmdBuf, uint32_t, DkShader const *const *, uint32_t); /* REAL */
void      real_dkCmdBufBindUniformBuffers(DkCmdBuf, DkStage, uint32_t, DkBufExtents const *, uint32_t); /* REAL */
void      real_dkCmdBufBindTextures(DkCmdBuf, DkStage, uint32_t, DkResHandle const *, uint32_t); /* REAL */
void      real_dkCmdBufBindImageDescriptorSet(DkCmdBuf, DkGpuAddr, uint32_t); /* REAL */
void      real_dkCmdBufBindSamplerDescriptorSet(DkCmdBuf, DkGpuAddr, uint32_t); /* REAL */
void      real_dkCmdBufBindRenderTargets(DkCmdBuf, DkImageView const *const *, uint32_t, DkImageView const *); /* REAL */
void      real_dkCmdBufBindRasterizerState(DkCmdBuf, DkRasterizerState const *); /* REAL */
void      real_dkCmdBufBindColorState(DkCmdBuf, DkColorState const *); /* REAL */
void      real_dkCmdBufBindBlendStates(DkCmdBuf, uint32_t, DkBlendState const *, uint32_t); /* REAL */
void      real_dkCmdBufBindDepthStencilState(DkCmdBuf, DkDepthStencilState const *); /* REAL */
void      real_dkCmdBufBindVtxAttribState(DkCmdBuf, DkVtxAttribState const *, uint32_t); /* REAL */
void      real_dkCmdBufBindVtxBufferState(DkCmdBuf, DkVtxBufferState const *, uint32_t); /* REAL */
void      real_dkCmdBufBindVtxBuffers(DkCmdBuf, uint32_t, DkBufExtents const *, uint32_t); /* REAL */
void      real_dkCmdBufBindIdxBuffer(DkCmdBuf, DkIdxFormat, DkGpuAddr); /* REAL */
void      real_dkCmdBufSetViewports(DkCmdBuf, uint32_t, DkViewport const *, uint32_t); /* REAL */
void      real_dkCmdBufSetScissors(DkCmdBuf, uint32_t, DkScissor const *, uint32_t); /* REAL */
void      real_dkCmdBufClearColor(DkCmdBuf, uint32_t, uint32_t, const void *); /* REAL */
void      real_dkCmdBufDrawIndexed(DkCmdBuf, DkPrimitive, uint32_t, uint32_t, uint32_t, int32_t, uint32_t); /* REAL */
void      real_dkCmdBufCopyBufferToImage(DkCmdBuf, DkCopyBuf const *, DkImageView const *, DkImageRect const *, uint32_t); /* REAL */
void      real_dkQueueSubmitCommands(DkQueue, DkCmdList); /* REAL */

/* RetroArch's device: libretro_deko3d.h */
#ifdef __SWITCH2__
#define DEVICE_LOWER_LEFT 0
#else
#define DEVICE_LOWER_LEFT 1
#endif

#define SYNC_INDICES 3
#define MAX_MAPS  256
#define MAX_KICKS 64
#define MAX_ENTRIES 256
#define MAX_LISTS 64
#define MAX_OPS   64

uint32_t __nx_applet_exit_mode;

static int failed, frontend_waits;
static unsigned most_words;

/* the core's: nothing else here asks for memory this way */
void *memalign(size_t align, size_t size)
{
   static int count;
   void *p = NULL;
   if (getenv("HOST_DK_NOMEM") && ++count == atoi(getenv("HOST_DK_NOMEM")))
      return NULL;
   return posix_memalign(&p, align, size) ? NULL : p;
}

static void bad(const char *what)
{
   if (failed++ < 8)
      fprintf(stderr, "hw_host: deko3d: %s\n", what);
}

/* --- libnx: memory ------------------------------------------------------ */

typedef struct { u64 iova; u32 id, size; unsigned char *cpu; } map_t;
static map_t maps[MAX_MAPS];
static NvMap objs[MAX_MAPS];
static u64 next_iova = 0x10000000;

Result nvInitialize(void) { return 0; }
void   nvExit(void) { }
Result nvGpuInit(void) { return 0; }
void   nvGpuExit(void) { }
Result nvFenceInit(void) { return 0; }
void   nvFenceExit(void) { }
Result nvMapInit(void) { return 0; }
void   nvMapExit(void) { }
u32    nvGpuGetZcullCtxSize(void) { return 0x20000; }
Result nvGpuGetTimestamp(u64 *t) { *t = 0; return 0; }
const nvioctl_gpu_characteristics *nvGpuGetCharacteristics(void)
{
   static const nvioctl_gpu_characteristics c = { 1, 2, 128, 0x20000 };
   return &c;
}
const nvioctl_zcull_info *nvGpuGetZcullInfo(void)
{
   static const nvioctl_zcull_info z = { 0x20, 0x20, 0x400, 0x800, 0x20, 0x20, 0xc0, 0x20, 0x40, 0x10 };
   return &z;
}

Result nvMapCreate(NvMap *m, void *cpu, u32 size, u32 align, NvKind kind, bool cached)
{
   u32 i;
   (void)align; (void)kind; (void)cached;
   for (i = 1; i < MAX_MAPS && objs[i].has_init; i++) ;
   if (i == MAX_MAPS)
      return 1;
   m->has_init = true;
   m->id       = i;
   m->size     = size;
   m->cpu_addr = cpu;
   objs[i]     = *m;
   return 0;
}
void nvMapClose(NvMap *m) { objs[m->id].has_init = false; m->has_init = false; }

Result nvAddressSpaceCreate(NvAddressSpace *a, u32 page_size) { (void)page_size; a->has_init = true; return 0; }
void   nvAddressSpaceClose(NvAddressSpace *a) { a->has_init = false; }
Result nvAddressSpaceAlloc(NvAddressSpace *a, bool sparse, u64 size, u64 *iova)
{
   (void)a; (void)sparse; (void)size;
   *iova = (u64)0x4000 << 24;
   return 0;
}
Result nvAddressSpaceFree(NvAddressSpace *a, u64 iova, u64 size) { (void)a; (void)iova; (void)size; return 0; }
Result nvAddressSpaceMapFixed(NvAddressSpace *a, u32 handle, bool cached, NvKind kind, u64 iova)
{
   int i;
   (void)a; (void)cached; (void)kind;
   for (i = 0; i < MAX_MAPS && maps[i].cpu; i++) ;
   if (i == MAX_MAPS)
      return 1;
   maps[i].iova = iova;
   maps[i].id   = handle;
   maps[i].size = objs[handle].size;
   maps[i].cpu  = (unsigned char *)objs[handle].cpu_addr;
   return 0;
}
Result nvAddressSpaceMap(NvAddressSpace *a, u32 handle, bool cached, NvKind kind, u64 *iova)
{
   /* no address comes round again, so an old one is found out */
   *iova      = next_iova;
   next_iova += (objs[handle].size + 0x1ffffu) & ~(u64)0xffff;
   return nvAddressSpaceMapFixed(a, handle, cached, kind, *iova);
}
Result nvAddressSpaceModify(NvAddressSpace *a, u64 iova, u64 offset, u64 size, NvKind kind)
{
   (void)a; (void)iova; (void)offset; (void)size; (void)kind;
   return 0;
}
Result nvAddressSpaceUnmap(NvAddressSpace *a, u64 iova)
{
   int i;
   (void)a;
   for (i = 0; i < MAX_MAPS; i++)
      if (maps[i].cpu && maps[i].iova == iova)
         maps[i].cpu = NULL;
   return 0;
}

/* what the GPU has at an address, and that there is as much of it */
static unsigned char *at_iova(u64 iova, u64 size)
{
   int i;
   for (i = 0; i < MAX_MAPS; i++)
      if (maps[i].cpu && iova >= maps[i].iova && iova + size <= maps[i].iova + maps[i].size)
         return maps[i].cpu + (iova - maps[i].iova);
   return NULL;
}

static u32 hash(const unsigned char *p, u64 n)
{
   u32 h = 2166136261u;
   while (p && n--)
      h = (h ^ *p++) * 16777619u;
   return h;
}

/* --- what the lists hold ------------------------------------------------ */

enum
{
   OP_SHADERS, OP_UBO, OP_TEX, OP_IMAGES, OP_SAMPLERS, OP_TARGET, OP_RASTER, OP_COLOR, OP_BLEND,
   OP_DEPTH, OP_ATTRIB, OP_STRIDE, OP_VB, OP_IB, OP_VIEWPORT, OP_SCISSOR, OP_CLEAR, OP_DRAW, OP_COPY
};

typedef struct
{
   int kind;
   u64 addr, size;                       /* what the GPU reads or draws into */
   u32 seen;                             /* its hash as it was submitted */
   unsigned n, m;
   int base;
   union
   {
      DkRasterizerState rs; DkColorState cs; DkBlendState bl; DkDepthStencilState ds;
      DkVtxAttribState at[8]; DkViewport vp; DkScissor sc; float clear[4]; DkResHandle tex;
   } u;
} op_t;

typedef struct
{
   DkCmdBuf cmd;
   DkCmdList list;                       /* 0 while it is recorded */
   op_t op[MAX_OPS];
   unsigned n;
   unsigned waiting;                     /* submissions still to run */
} list_t;

static list_t *lists[MAX_LISTS];
static list_t *jobs[MAX_KICKS];
static unsigned num_jobs, jobs_done;

typedef struct { u64 iova; DkImageFormat format; unsigned w, h, flags; GLuint tex; int drawn, handed; } image_t;
static image_t images[MAX_MAPS];
static struct { const DkImageDescriptor *at; u64 iova; } descs[8];
static struct { const DkSamplerDescriptor *at; DkSampler s; } samplers[8];
static struct { const DkShader *obj; DkStage stage; } shaders[8];
static DkImageLayoutMaker last_layout;

static list_t *recording(DkCmdBuf cmd)
{
   int i, empty = -1;
   for (i = 0; i < MAX_LISTS; i++)
      if (!lists[i])
         empty = empty < 0 ? i : empty;
      else if (lists[i]->cmd == cmd && !lists[i]->list)
         return lists[i];
   if (empty < 0)
   {
      bad("too many command lists");
      exit(1);
   }
   lists[empty]      = (list_t *)calloc(1, sizeof(list_t));
   lists[empty]->cmd = cmd;
   return lists[empty];
}

static op_t *note(DkCmdBuf cmd, int kind)
{
   list_t *l = recording(cmd);
   if (l->n == MAX_OPS)
   {
      bad("more commands in a list than this has room for");
      exit(1);
   }
   l->op[l->n].kind = kind;
   return &l->op[l->n++];
}

/* --- the GPU ------------------------------------------------------------ */

typedef struct { u64 iova; u32 words, seen; } entry_t;
static struct { entry_t e[MAX_ENTRIES]; unsigned n, jobs; } kicks[MAX_KICKS];
static unsigned num_kicks, kicks_done;
static entry_t entries[MAX_ENTRIES];
static unsigned num_entries;

static EGLDisplay dpy = EGL_NO_DISPLAY;
static GLuint program, vao, fbo, gl_vb, gl_ib, gl_ub;
static struct
{
   int shaders, depth_off, blend_on, viewport, scissor;
   u64 ubo, images, samplers, vb, vb_size, ib;
   u32 ubo_size, num_images, num_samplers, stride, num_attribs;
   DkResHandle tex;
   DkVtxAttribState at[8];
   image_t *target;
} st;

static image_t *image_at(u64 iova)
{
   int i;
   for (i = 0; i < MAX_MAPS; i++)
      if (images[i].iova == iova && iova)
         return &images[i];
   return NULL;
}

static GLenum factor(DkBlendFactor f)
{
   switch (f)
   {
      case DkBlendFactor_Zero:        return GL_ZERO;
      case DkBlendFactor_One:         return GL_ONE;
      case DkBlendFactor_InvDstAlpha: return GL_ONE_MINUS_DST_ALPHA;
      default: break;
   }
   bad("a blend factor this does not know");
   return GL_ZERO;
}

static void run_draw(const op_t *o)
{
   const DkImageDescriptor *d = NULL;
   const DkSamplerDescriptor *s = NULL;
   unsigned image = st.tex & 0xfffff, sampler = st.tex >> 20, i;
   unsigned char *ib = at_iova(st.ib, (u64)o->n * 2), *vb = at_iova(st.vb, st.vb_size), *ub = at_iova(st.ubo, st.ubo_size);
   image_t *tex = NULL;
   const DkSampler *samp = NULL;

   if (!st.shaders || !st.depth_off || !st.blend_on || !st.viewport || !st.scissor || !st.target)
   {
      bad("a draw with something not set");
      return;
   }
   if (image < st.num_images)
      d = (const DkImageDescriptor *)at_iova(st.images + image * sizeof(*d), sizeof(*d));
   if (sampler < st.num_samplers)
      s = (const DkSamplerDescriptor *)at_iova(st.samplers + sampler * sizeof(*s), sizeof(*s));
   for (i = 0; i < 8; i++)
   {
      if (d && descs[i].at == d)
         tex = image_at(descs[i].iova);
      if (s && samplers[i].at == s)
         samp = &samplers[i].s;
   }
   if (!tex || !tex->tex || !samp || !ib || !vb || !ub)
   {
      bad("a draw reads what is not there");
      return;
   }
   glUseProgram(program);
   glBindVertexArray(vao);
   glBindBuffer(GL_UNIFORM_BUFFER, gl_ub);
   glBufferData(GL_UNIFORM_BUFFER, st.ubo_size, ub, GL_STREAM_DRAW);
   glBindBufferBase(GL_UNIFORM_BUFFER, 0, gl_ub);
   glBindBuffer(GL_ARRAY_BUFFER, gl_vb);
   glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)st.vb_size, vb, GL_STREAM_DRAW);
   glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gl_ib);
   glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)o->n * 2, ib, GL_STREAM_DRAW);
   for (i = 0; i < 8; i++)
   {
      const DkVtxAttribState *a = &st.at[i];
      GLint size  = a->size == DkVtxAttribSize_4x8 ? 4 : 2;
      GLenum type = a->size == DkVtxAttribSize_4x8 ? GL_UNSIGNED_BYTE : GL_SHORT;
      if (i >= st.num_attribs)
      {
         glDisableVertexAttribArray(i);
         continue;
      }
      if ((a->size != DkVtxAttribSize_4x8 || a->type != DkVtxAttribType_Unorm)
            && (a->size != DkVtxAttribSize_2x16 || a->type != DkVtxAttribType_Snorm))
         bad("a vertex attribute this does not know");
      glEnableVertexAttribArray(i);
      glVertexAttribPointer(i, size, type, GL_TRUE, (GLsizei)st.stride, (const void *)(uintptr_t)a->offset);
   }
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, tex->tex);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, samp->minFilter == DkFilter_Linear ? GL_LINEAR : GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, samp->magFilter == DkFilter_Linear ? GL_LINEAR : GL_NEAREST);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, samp->wrapMode[0] == DkWrapMode_ClampToEdge ? GL_CLAMP_TO_EDGE : GL_REPEAT);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, samp->wrapMode[1] == DkWrapMode_ClampToEdge ? GL_CLAMP_TO_EDGE : GL_REPEAT);
   glDrawElementsBaseVertex(GL_TRIANGLES, (GLsizei)o->n, GL_UNSIGNED_SHORT, NULL, o->base);
}

static void run_op(const op_t *o)
{
   image_t *im;
   switch (o->kind)
   {
      case OP_SHADERS:  st.shaders = 1; break;
      case OP_UBO:      st.ubo = o->addr; st.ubo_size = (u32)o->size; break;
      case OP_TEX:      st.tex = o->u.tex; break;
      case OP_IMAGES:   st.images = o->addr; st.num_images = o->n; break;
      case OP_SAMPLERS: st.samplers = o->addr; st.num_samplers = o->n; break;
      case OP_RASTER:
         if (o->u.rs.cullMode != DkFace_None)
            bad("the core culls");
         break;
      case OP_COLOR:    st.blend_on = o->u.cs.blendEnableMask & 1; break;
      case OP_DEPTH:    st.depth_off = !o->u.ds.depthTestEnable && !o->u.ds.depthWriteEnable; break;
      case OP_ATTRIB:   memcpy(st.at, o->u.at, sizeof(st.at)); st.num_attribs = o->n; break;
      case OP_STRIDE:   st.stride = o->n; break;
      case OP_VB:       st.vb = o->addr; st.vb_size = o->size; break;
      case OP_IB:       st.ib = o->addr; break;
      case OP_BLEND:
         glEnable(GL_BLEND);
         glBlendFuncSeparate(factor(o->u.bl.srcColorBlendFactor), factor(o->u.bl.dstColorBlendFactor),
               factor(o->u.bl.srcAlphaBlendFactor), factor(o->u.bl.dstAlphaBlendFactor));
         break;
      case OP_TARGET:
         im = image_at(o->addr);
         if (!im || !(im->flags & DkImageFlags_UsageRender))
         {
            bad("a target that is none");
            break;
         }
         if (!im->tex)
         {
            glGenTextures(1, &im->tex);
            glBindTexture(GL_TEXTURE_2D, im->tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)im->w, (GLsizei)im->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
         }
         im->drawn = 1;
         st.target = im;
         glBindFramebuffer(GL_FRAMEBUFFER, fbo);
         glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, im->tex, 0);
         break;
      case OP_VIEWPORT:
         st.viewport = 1;
         glViewport((GLint)o->u.vp.x, (GLint)o->u.vp.y, (GLsizei)o->u.vp.width, (GLsizei)o->u.vp.height);
         break;
      case OP_SCISSOR:
         st.scissor = 1;
         glEnable(GL_SCISSOR_TEST);
         glScissor((GLint)o->u.sc.x, (GLint)o->u.sc.y, (GLsizei)o->u.sc.width, (GLsizei)o->u.sc.height);
         break;
      case OP_CLEAR:
         glClearColor(o->u.clear[0], o->u.clear[1], o->u.clear[2], o->u.clear[3]);
         glClear(GL_COLOR_BUFFER_BIT);
         break;
      case OP_COPY:
         im = image_at(((u64)o->n << 32) | o->m);
         if (!im || im->format != DkImageFormat_R8_Unorm)
         {
            bad("a copy to an image that is none");
            break;
         }
         glGenTextures(1, &im->tex);
         glBindTexture(GL_TEXTURE_2D, im->tex);
         glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
         glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, (GLsizei)im->w, (GLsizei)im->h, 0, GL_RED, GL_UNSIGNED_BYTE,
               at_iova(o->addr, o->size));
         break;
      case OP_DRAW:     run_draw(o); break;
   }
}

static int reads_memory(const op_t *o)
{
   return o->kind == OP_UBO || o->kind == OP_VB || o->kind == OP_COPY;
}

static void run_job(void)
{
   list_t *l = jobs[jobs_done++ % MAX_KICKS];
   unsigned i;
   for (i = 0; i < l->n; i++)
      if (reads_memory(&l->op[i]) && hash(at_iova(l->op[i].addr, l->op[i].size), l->op[i].size) != l->op[i].seen)
         bad("memory was written that the GPU had still to read");
   for (i = 0; i < l->n; i++)
      run_op(&l->op[i]);
   if (glGetError() != GL_NO_ERROR)
      bad("OpenGL will not draw it");
   l->waiting--;
}

/* the next kickoff there is, as far as it goes: its lists, then the
 * fences it signals.  0: there is none */
static int run_kick(void)
{
   unsigned i;
   if (kicks_done == num_kicks)
      return 0;
   while (jobs_done < kicks[kicks_done % MAX_KICKS].jobs)
      run_job();
   for (i = 0; i < kicks[kicks_done % MAX_KICKS].n; i++)
   {
      const entry_t *e = &kicks[kicks_done % MAX_KICKS].e[i];
      const u32 *w = (const u32 *)(void *)at_iova(e->iova, (u64)e->words * 4), *end = w + e->words;
      if (!w || hash((const unsigned char *)w, (u64)e->words * 4) != e->seen)
      {
         bad("commands were written over that the GPU had still to read");
         continue;
      }
      while (w < end)
      {
         u32 head = *w++, count = (head >> 16) & 0x1fff;
         if ((head >> 29) == 4)
            continue;                    /* the data is in the word */
         if ((head >> 29) == 1 && (head & 0x1fff) == 0x6c0 && !((head >> 13) & 7) && count == 4 && !(w[3] & 3))
         {
            u32 *to = (u32 *)(void *)at_iova(((u64)w[0] << 32) | w[1], 4);
            if (to)
               *to = w[2];
         }
         w += count;
      }
   }
   kicks_done++;
   return 1;
}

Result nvGpuChannelCreate(NvGpuChannel *c, NvAddressSpace *a, NvChannelPriority p) { (void)a; (void)p; c->has_init = true; return 0; }
void   nvGpuChannelClose(NvGpuChannel *c) { c->has_init = false; }
Result nvGpuChannelZcullBind(NvGpuChannel *c, u64 iova) { (void)c; (void)iova; return 0; }
Result nvGpuChannelAppendEntry(NvGpuChannel *c, u64 iova, size_t cmds, u32 flags, u32 threshold)
{
   (void)flags; (void)threshold;
   if (num_entries == MAX_ENTRIES)
      return 1;
   entries[num_entries].iova    = iova;
   entries[num_entries].words   = (u32)cmds;
   entries[num_entries++].seen  = hash(at_iova(iova, (u64)cmds * 4), (u64)cmds * 4);
   c->num_entries++;
   return 0;
}
Result nvGpuChannelKickoff(NvGpuChannel *c)
{
   unsigned k = num_kicks % MAX_KICKS;
   if (num_kicks - kicks_done == MAX_KICKS)
   {
      bad("the GPU is left behind without end");
      run_kick();
   }
   memcpy(kicks[k].e, entries, num_entries * sizeof(entry_t));
   kicks[k].n    = num_entries;
   kicks[k].jobs = num_jobs;
   num_kicks++;
   num_entries    = 0;
   c->num_entries = 0;
   return 0;
}
Result nvGpuChannelGetErrorNotification(NvGpuChannel *c, NvNotification *n) { (void)c; memset(n, 0, sizeof(*n)); return 0; }
Result nvGpuChannelGetErrorInfo(NvGpuChannel *c, NvError *e) { (void)c; memset(e, 0, sizeof(*e)); return 0; }
u32    nvGpuChannelGetSyncpointId(NvGpuChannel *c) { (void)c; return 1; }
void   nvGpuChannelGetFence(NvGpuChannel *c, NvFence *f) { *f = c->fence; }
void   nvGpuChannelIncrFence(NvGpuChannel *c) { c->fence.value++; }
Result nvFenceWait(NvFence *f, s32 timeout_us)
{
   (void)f; (void)timeout_us;
   if (!frontend_waits)
      bad("the core waits for the GPU");
   if (!run_kick())
   {
      bad("a wait for what was never handed to the GPU");
      exit(1);
   }
   return 0;
}
Result nvMultiFenceCreate(NvMultiFence *m, const NvFence *f) { m->num_fences = 1; m->fences[0] = *f; return 0; }
Result nvMultiFenceWait(NvMultiFence *m, s32 timeout_us) { (void)m; (void)timeout_us; return 0; }

/* --- in front of the library -------------------------------------------- */

static unsigned sync_index;
static struct { DkImage image; unsigned w, h, x, y, full_w, full_h; DkFence acquire; int have, fenced, fresh, gone; } shown;

static int within(DkMemBlock mem, u64 iova)
{
   u64 base = dkMemBlockGetGpuAddr(mem);
   int i;
   if (iova >= base && iova < base + dkMemBlockGetSize(mem))
      return 1;
   /* an image has other addresses for the same memory */
   for (i = 0; i < MAX_MAPS; i++)
      if (maps[i].cpu && maps[i].iova <= iova && iova < maps[i].iova + maps[i].size)
      {
         int j;
         for (j = 0; j < MAX_MAPS; j++)
            if (maps[j].cpu && maps[j].iova == base && maps[j].id == maps[i].id)
               return 1;
      }
   return 0;
}

void dkMemBlockDestroy(DkMemBlock mem)
{
   unsigned i, j;
   for (j = jobs_done; j < num_jobs; j++)
      for (i = 0; i < jobs[j % MAX_KICKS]->n; i++)
      {
         const op_t *o = &jobs[j % MAX_KICKS]->op[i];
         if (o->addr && within(mem, o->addr))
         {
            bad("memory was given back that the GPU had still to use");
            j = num_jobs;
            break;
         }
      }
   if (shown.have && within(mem, dkImageGetGpuAddr(&shown.image)))
      shown.gone = 1;
   for (i = 0; i < MAX_MAPS; i++)
      if (images[i].iova && within(mem, images[i].iova))
      {
         if (images[i].tex)
            glDeleteTextures(1, &images[i].tex);
         memset(&images[i], 0, sizeof(images[i]));
      }
   real_dkMemBlockDestroy(mem);
}

void dkImageLayoutInitialize(DkImageLayout *o, DkImageLayoutMaker const *m)
{
   last_layout = *m;
   real_dkImageLayoutInitialize(o, m);
}

void dkImageInitialize(DkImage *o, DkImageLayout const *l, DkMemBlock mem, uint32_t offset)
{
   int i;
   if ((u64)offset + dkImageLayoutGetSize(l) > dkMemBlockGetSize(mem))
      bad("an image larger than its memory");
   if (offset % dkImageLayoutGetAlignment(l))
      bad("an image out of line");
   real_dkImageInitialize(o, l, mem, offset);
   for (i = 0; i < MAX_MAPS && images[i].iova; i++) ;
   images[i].iova   = dkImageGetGpuAddr(o);
   images[i].format = last_layout.format;
   images[i].flags  = last_layout.flags;
   images[i].w      = last_layout.dimensions[0];
   images[i].h      = last_layout.dimensions[1];
}

void dkImageDescriptorInitialize(DkImageDescriptor *o, DkImageView const *v, bool store, bool decay)
{
   int i;
   for (i = 0; i < 7 && descs[i].at && descs[i].at != o; i++) ;
   descs[i].at   = o;
   descs[i].iova = dkImageGetGpuAddr(v->pImage);
   real_dkImageDescriptorInitialize(o, v, store, decay);
}

void dkSamplerDescriptorInitialize(DkSamplerDescriptor *o, DkSampler const *s)
{
   int i;
   for (i = 0; i < 7 && samplers[i].at && samplers[i].at != o; i++) ;
   samplers[i].at = o;
   samplers[i].s  = *s;
   real_dkSamplerDescriptorInitialize(o, s);
}

void dkShaderInitialize(DkShader *o, DkShaderMaker const *m)
{
   int i;
   real_dkShaderInitialize(o, m);
   for (i = 0; i < 7 && shaders[i].obj && shaders[i].obj != o; i++) ;
   shaders[i].obj   = o;
   shaders[i].stage = dkShaderGetStage(o);
}

DkCmdList dkCmdBufFinishList(DkCmdBuf cmd)
{
   list_t *l = recording(cmd);
   l->list   = real_dkCmdBufFinishList(cmd);
   if (!l->list)
      bad("a list with nothing in it");
   return l->list;
}

void dkCmdBufClear(DkCmdBuf cmd)
{
   int i;
   for (i = 0; i < MAX_LISTS; i++)
      if (lists[i] && lists[i]->cmd == cmd)
      {
         if (lists[i]->waiting)
         {
            bad("commands were cleared that the GPU had still to run");
            continue;
         }
         free(lists[i]);
         lists[i] = NULL;
      }
   real_dkCmdBufClear(cmd);
}

void dkCmdBufBindShaders(DkCmdBuf c, uint32_t mask, DkShader const *const *s, uint32_t n)
{
   uint32_t i, j, got = 0;
   for (i = 0; i < n; i++)
      for (j = 0; j < 8; j++)
         if (shaders[j].obj == s[i])
            got |= 1u << shaders[j].stage;
   if (got != (DkStageFlag_Vertex | DkStageFlag_Fragment))
      bad("not a vertex and a fragment shader");
   note(c, OP_SHADERS);
   real_dkCmdBufBindShaders(c, mask, s, n);
}

void dkCmdBufBindUniformBuffers(DkCmdBuf c, DkStage stage, uint32_t id, DkBufExtents const *b, uint32_t n)
{
   op_t *o = note(c, OP_UBO);
   if (stage != DkStage_Vertex || id || n != 1)
      bad("a uniform buffer no shader has");
   o->addr = b->addr;
   o->size = b->size;
   real_dkCmdBufBindUniformBuffers(c, stage, id, b, n);
}

void dkCmdBufBindTextures(DkCmdBuf c, DkStage stage, uint32_t id, DkResHandle const *h, uint32_t n)
{
   if (stage != DkStage_Fragment || id || n != 1)
      bad("a texture no shader has");
   note(c, OP_TEX)->u.tex = *h;
   real_dkCmdBufBindTextures(c, stage, id, h, n);
}

void dkCmdBufBindImageDescriptorSet(DkCmdBuf c, DkGpuAddr a, uint32_t n)
{
   op_t *o = note(c, OP_IMAGES);
   o->addr = a;
   o->n    = n;
   real_dkCmdBufBindImageDescriptorSet(c, a, n);
}

void dkCmdBufBindSamplerDescriptorSet(DkCmdBuf c, DkGpuAddr a, uint32_t n)
{
   op_t *o = note(c, OP_SAMPLERS);
   o->addr = a;
   o->n    = n;
   real_dkCmdBufBindSamplerDescriptorSet(c, a, n);
}

void dkCmdBufBindRenderTargets(DkCmdBuf c, DkImageView const *const *v, uint32_t n, DkImageView const *depth)
{
   note(c, OP_TARGET)->addr = dkImageGetGpuAddr(v[0]->pImage);
   real_dkCmdBufBindRenderTargets(c, v, n, depth);
}

void dkCmdBufBindRasterizerState(DkCmdBuf c, DkRasterizerState const *s)
{
   note(c, OP_RASTER)->u.rs = *s;
   real_dkCmdBufBindRasterizerState(c, s);
}
void dkCmdBufBindColorState(DkCmdBuf c, DkColorState const *s)
{
   note(c, OP_COLOR)->u.cs = *s;
   real_dkCmdBufBindColorState(c, s);
}
void dkCmdBufBindBlendStates(DkCmdBuf c, uint32_t id, DkBlendState const *s, uint32_t n)
{
   note(c, OP_BLEND)->u.bl = *s;
   real_dkCmdBufBindBlendStates(c, id, s, n);
}
void dkCmdBufBindDepthStencilState(DkCmdBuf c, DkDepthStencilState const *s)
{
   note(c, OP_DEPTH)->u.ds = *s;
   real_dkCmdBufBindDepthStencilState(c, s);
}
void dkCmdBufBindVtxAttribState(DkCmdBuf c, DkVtxAttribState const *s, uint32_t n)
{
   op_t *o = note(c, OP_ATTRIB);
   memcpy(o->u.at, s, n * sizeof(*s));
   o->n    = n;
   real_dkCmdBufBindVtxAttribState(c, s, n);
}
void dkCmdBufBindVtxBufferState(DkCmdBuf c, DkVtxBufferState const *s, uint32_t n)
{
   note(c, OP_STRIDE)->n = s->stride;
   real_dkCmdBufBindVtxBufferState(c, s, n);
}
void dkCmdBufBindVtxBuffers(DkCmdBuf c, uint32_t id, DkBufExtents const *b, uint32_t n)
{
   op_t *o = note(c, OP_VB);
   o->addr = b->addr;
   o->size = b->size;
   real_dkCmdBufBindVtxBuffers(c, id, b, n);
}
void dkCmdBufBindIdxBuffer(DkCmdBuf c, DkIdxFormat f, DkGpuAddr a)
{
   if (f != DkIdxFormat_Uint16)
      bad("indices this does not know");
   note(c, OP_IB)->addr = a;
   real_dkCmdBufBindIdxBuffer(c, f, a);
}
void dkCmdBufSetViewports(DkCmdBuf c, uint32_t id, DkViewport const *v, uint32_t n)
{
   note(c, OP_VIEWPORT)->u.vp = *v;
   real_dkCmdBufSetViewports(c, id, v, n);
}
void dkCmdBufSetScissors(DkCmdBuf c, uint32_t id, DkScissor const *s, uint32_t n)
{
   note(c, OP_SCISSOR)->u.sc = *s;
   real_dkCmdBufSetScissors(c, id, s, n);
}
void dkCmdBufClearColor(DkCmdBuf c, uint32_t id, uint32_t mask, const void *data)
{
   memcpy(note(c, OP_CLEAR)->u.clear, data, sizeof(float) * 4);
   real_dkCmdBufClearColor(c, id, mask, data);
}
void dkCmdBufDrawIndexed(DkCmdBuf c, DkPrimitive p, uint32_t n, uint32_t instances, uint32_t first, int32_t base, uint32_t first_instance)
{
   op_t *o = note(c, OP_DRAW);
   if (p != DkPrimitive_Triangles || instances != 1 || first || first_instance)
      bad("a draw this does not know");
   o->n    = n;
   o->base = base;
   real_dkCmdBufDrawIndexed(c, p, n, instances, first, base, first_instance);
}
void dkCmdBufCopyBufferToImage(DkCmdBuf c, DkCopyBuf const *b, DkImageView const *v, DkImageRect const *r, uint32_t flags)
{
   op_t *o = note(c, OP_COPY);
   u64 to  = dkImageGetGpuAddr(v->pImage);
   o->addr = b->addr;
   o->size = (u64)r->width * r->height;
   o->n    = (unsigned)(to >> 32);
   o->m    = (unsigned)to;
   real_dkCmdBufCopyBufferToImage(c, b, v, r, flags);
}

void dkQueueSubmitCommands(DkQueue q, DkCmdList list)
{
   unsigned i, words = num_entries;
   list_t *l = NULL;
   for (i = 0; i < MAX_LISTS; i++)
      if (lists[i] && lists[i]->list == list)
         l = lists[i];
   if (!l || num_jobs - jobs_done == MAX_KICKS)
   {
      bad("a list that is none, or one too many");
      return;
   }
   for (i = 0; i < l->n; i++)
      if (reads_memory(&l->op[i]))
      {
         const unsigned char *p = at_iova(l->op[i].addr, l->op[i].size);
         if (!p)
            bad("a list reads what is not there");
         l->op[i].seen = hash(p, l->op[i].size);
      }
      else if (l->op[i].kind == OP_TARGET)
      {
         /* it is the core's again when its index is */
         const image_t *im = image_at(l->op[i].addr);
         if (im && im->handed && im->handed != (int)sync_index + 1)
            bad("the core draws into an image the frontend may be reading");
      }
   l->waiting++;
   real_dkQueueSubmitCommands(q, list);
   jobs[num_jobs++ % MAX_KICKS] = l;
   for (i = 0; words < num_entries; words++)
      i += entries[words].words;
   if (i > most_words)
      most_words = i;
}

/* --- the frontend ------------------------------------------------------- */

static struct retro_hw_render_interface_deko3d iface;
static unsigned skip_every = 1, skip_count;

static void set_image(void *h, const struct retro_deko3d_image *im, const DkFence *acquire)
{
   (void)h;
   memset(&shown, 0, sizeof(shown));
   if (!im)
   {
      frontend_waits = 1;                /* the core is taking itself down */
      return;
   }
   shown.image  = *im->image;
   shown.x      = im->x;
   shown.y      = im->y;
   shown.w      = im->width;
   shown.h      = im->height;
   shown.full_w = im->image_width;
   shown.full_h = im->image_height;
   shown.have   = shown.fresh = 1;
   if (image_at(dkImageGetGpuAddr(im->image)))
      image_at(dkImageGetGpuAddr(im->image))->handed = (int)sync_index + 1;
   if (acquire)
   {
      shown.acquire = *acquire;
      shown.fenced  = 1;
   }
}
static uint32_t get_sync_index(void *h) { (void)h; return sync_index; }
static uint32_t get_sync_index_mask(void *h) { (void)h; return (1u << SYNC_INDICES) - 1; }
static void wait_sync_index(void *h) { (void)h; }

static GLuint shader(GLenum type, const char *path)
{
   static char src[65536];
   const char *text = src;
   GLuint s = glCreateShader(type);
   GLint ok = 0;
   char *set;
   FILE *f  = fopen(path, "rb");
   size_t n = f ? fread(src, 1, sizeof(src) - 1, f) : 0;
   if (f)
      fclose(f);
   src[n] = 0;
   while ((set = strstr(src, "set = ")) != NULL)
      memcpy(set, "        ", 8);        /* "set = 0," */
   glShaderSource(s, 1, &text, NULL);
   glCompileShader(s);
   glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok)
   {
      char log[1024];
      glGetShaderInfoLog(s, sizeof(log), NULL, log);
      fprintf(stderr, "hw_host: %s: %s\n", path, log);
      return 0;
   }
   return s;
}

int host_dk_start(void)
{
   static const EGLint cfg_attr[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE };
   static const EGLint attr[] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5,
      EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
   DkDeviceMaker m;
   EGLConfig cfg;
   EGLContext ctx;
   GLuint vs, fs;
   EGLint n = 0;

   if (getenv("HOST_DK_SKIP"))
      skip_every = (unsigned)atoi(getenv("HOST_DK_SKIP"));
   dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
   if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_API)
         || !eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || n < 1)
      return 0;
   ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attr);
   if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
      return 0;
   vs = shader(GL_VERTEX_SHADER, "../../hw/shaders/line.vert");
   fs = shader(GL_FRAGMENT_SHADER, "../../hw/shaders/line.frag");
   if (!vs || !fs)
      return 0;
   program = glCreateProgram();
   glAttachShader(program, vs);
   glAttachShader(program, fs);
   glLinkProgram(program);
   glGenVertexArrays(1, &vao);
   glGenFramebuffers(1, &fbo);
   glGenBuffers(1, &gl_vb);
   glGenBuffers(1, &gl_ib);
   glGenBuffers(1, &gl_ub);
   glClipControl(DEVICE_LOWER_LEFT ? GL_LOWER_LEFT : GL_UPPER_LEFT, GL_ZERO_TO_ONE);

   /* as RetroArch makes it */
   dkDeviceMakerDefaults(&m);
   m.flags                   = DkDeviceFlags_DepthZeroToOne
                             | (DEVICE_LOWER_LEFT ? DkDeviceFlags_OriginLowerLeft : DkDeviceFlags_OriginUpperLeft);
   iface.interface_type      = RETRO_HW_RENDER_INTERFACE_DEKO3D;
   iface.interface_version   = RETRO_HW_RENDER_INTERFACE_DEKO3D_VERSION;
   iface.device              = dkDeviceCreate(&m);
   iface.set_image           = set_image;
   iface.get_sync_index      = get_sync_index;
   iface.get_sync_index_mask = get_sync_index_mask;
   iface.wait_sync_index     = wait_sync_index;
   return iface.device != NULL;
}

const struct retro_hw_render_interface *host_dk_interface(void)
{
   return iface.device ? (const struct retro_hw_render_interface *)&iface : NULL;
}

void host_dk_repeat(void)
{
   if (shown.have && shown.gone)
      bad("the frontend shows an image again that is gone");
}

int host_dk_read(unsigned char *rgb, unsigned w, unsigned h, int bottom_left)
{
   image_t *im;
   unsigned char *px;
   unsigned x, y;
   if (++skip_count % skip_every)
      return 1;                          /* not looked at: the index stays */
   if (!shown.have || !shown.fresh || shown.gone || !shown.fenced)
      return 0;
   shown.fresh    = 0;
   sync_index     = (sync_index + 1) % SYNC_INDICES;
   frontend_waits = 1;
   dkFenceWait(&shown.acquire, -1);
   frontend_waits = 0;
   im = image_at(dkImageGetGpuAddr(&shown.image));
   if (!im || !im->drawn || !(im->flags & DkImageFlags_Usage2DEngine) || !bottom_left != !DEVICE_LOWER_LEFT
         || shown.w != w || shown.h != h || shown.x || shown.y || im->w != shown.full_w || im->h != shown.full_h)
      return 0;
   if (!rgb)
      return 1;
   px = (unsigned char *)malloc((size_t)w * h * 4);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, im->tex, 0);
   glPixelStorei(GL_PACK_ALIGNMENT, 1);
   glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, px);
   for (y = 0; y < h; y++)
      for (x = 0; x < w; x++)
         memcpy(rgb + ((size_t)y * w + x) * 3, px + ((size_t)(bottom_left ? h - 1 - y : y) * w + x) * 4, 3);
   free(px);
   /* the target is bound again by the next list, as the queue has it */
   return 1;
}

int host_dk_stop(void)
{
   /* the library ends the run itself if there is a queue or a block of
    * memory left */
   if (iface.device)
      dkDeviceDestroy(iface.device);
   printf("deko3d: %u words of commands at most\n", most_words);
   return !failed;
}
