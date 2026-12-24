/*
 * hw_d3d9.c: the Direct3D 9 renderer, on the frontend's device.
 *
 * Its two shaders are HLSL, which the frontend's D3DCompile makes shader
 * model 2 of in init; nothing is compiled at a draw.  They are kept equal
 * to shaders/line.vert and line.frag by hand.  The device is the
 * frontend's and is used only between lock_context and unlock_context,
 * creating and releasing included; the frame is one of a render target
 * texture per sync index, handed over without a copy.  Everything is in
 * D3DPOOL_DEFAULT, so it works on a Direct3D9Ex device, and all of it is
 * released in deinit, which is what a device reset needs.
 */
#if defined(HAVE_HW_D3D9) && defined(_WIN32)

#define COBJMACROS
#define CINTERFACE
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d9.h>
#include <d3dcommon.h>

#include "libretro.h"
#include "libretro_d3d9.h"
#include "hw_rhi.h"

#define DX9_SLOTS 8

typedef struct dx9_target
{
   IDirect3DTexture9 *tex;
   unsigned w, h;
} dx9_target_t;

static struct
{
   const struct retro_hw_render_interface_d3d9 *iface;
   IDirect3DDevice9 *dev;
   IDirect3DVertexShader9 *vs;
   IDirect3DPixelShader9 *ps;
   IDirect3DVertexDeclaration9 *decl;
   IDirect3DVertexBuffer9 *vb;
   IDirect3DIndexBuffer9 *ib;
   IDirect3DTexture9 *dot[VHW_PASSES];
   dx9_target_t target[DX9_SLOTS];
   unsigned cur, cap;                   /* cap: quads vb holds */
} dx;

#define DX9_LOCK()   dx.iface->lock_context(dx.iface->handle)
#define DX9_UNLOCK() dx.iface->unlock_context(dx.iface->handle)
#define DX9_FREE(p) \
   do { \
      if (p) \
         IUnknown_Release((IUnknown *)(p)); \
      (p) = NULL; \
   } while (0)

static const char hlsl_vs[] =
   "float4 xform : register(c0);\n"
   "float4 width : register(c1);\n"
   "float4 tint  : register(c2);\n"
   "float4 texel : register(c3);\n"          /* half a pixel in clip space */
   "struct corner { float4 pos : POSITION; float2 uv : TEXCOORD0; float4 color : TEXCOORD1; };\n"
   "corner main(float2 pos : TEXCOORD0, float2 offset : TEXCOORD1, float4 beam : TEXCOORD2)\n"
   "{\n"
   "   corner o;\n"
   "   o.pos   = float4(pos * xform.xy + xform.zw + offset * (beam.x + 0.5) * width.xy + texel.xy, 0.0, 1.0);\n"
   "   o.uv    = beam.yz * 127.5;\n"
   "   o.color = tint * beam.x;\n"
   "   return o;\n"
   "}\n";

static const char hlsl_ps[] =
   "sampler dot_tex : register(s0);\n"
   "float4 main(float2 uv : TEXCOORD0, float4 color : TEXCOORD1) : COLOR\n"
   "{\n"
   "   return color * tex2D(dot_tex, uv).r;\n"
   "}\n";

/* the bytecode of a shader, or NULL */
static ID3DBlob *dx9_compile(const char *source, const char *target)
{
   void *code = NULL, *errors = NULL;
   HRESULT hr = dx.iface->D3DCompile(source, strlen(source), NULL, NULL, NULL, "main", target,
         0, 0, &code, &errors);
   if (FAILED(hr) && errors)
      vhw_log("vecx: Direct3D 9 %s: %.300s\n", target,
            (const char *)((ID3DBlob *)errors)->lpVtbl->GetBufferPointer((ID3DBlob *)errors));
   if (errors)
      ((ID3DBlob *)errors)->lpVtbl->Release((ID3DBlob *)errors);
   return SUCCEEDED(hr) ? (ID3DBlob *)code : NULL;
}

static int dx9_shaders(void)
{
   ID3DBlob *vs, *ps;
   int ok = 0;
   if (!dx.iface->D3DCompile)
   {
      vhw_log("vecx: the frontend found no Direct3D shader compiler\n");
      return 0;
   }
   vs = dx9_compile(hlsl_vs, "vs_2_0");
   ps = dx9_compile(hlsl_ps, "ps_2_0");
   if (vs && ps)
      ok = SUCCEEDED(IDirect3DDevice9_CreateVertexShader(dx.dev,
               (const DWORD *)vs->lpVtbl->GetBufferPointer(vs), &dx.vs))
         && SUCCEEDED(IDirect3DDevice9_CreatePixelShader(dx.dev,
               (const DWORD *)ps->lpVtbl->GetBufferPointer(ps), &dx.ps));
   DX9_FREE(vs);
   DX9_FREE(ps);
   return ok;
}

static int dx9_make(void)
{
   static const D3DVERTEXELEMENT9 elems[4] =
   {
      { 0, 0, D3DDECLTYPE_SHORT2N, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
      { 0, 4, D3DDECLTYPE_SHORT2N, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1 },
      { 0, 8, D3DDECLTYPE_UBYTE4N, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 2 },
      D3DDECL_END()
   };
   const DWORD types = D3DDTCAPS_SHORT2N | D3DDTCAPS_UBYTE4N;
   D3DCAPS9 caps;
   void *to = NULL;
   int i;

   memset(&caps, 0, sizeof(caps));
   IDirect3DDevice9_GetDeviceCaps(dx.dev, &caps);
   if (caps.VertexShaderVersion < D3DVS_VERSION(2, 0) || caps.PixelShaderVersion < D3DPS_VERSION(2, 0)
         || (caps.DeclTypes & types) != types)
   {
      vhw_log("vecx: the Direct3D 9 renderer needs shader model 2\n");
      return 0;
   }
   if (!dx9_shaders()
         || FAILED(IDirect3DDevice9_CreateVertexDeclaration(dx.dev, elems, &dx.decl))
         || FAILED(IDirect3DDevice9_CreateIndexBuffer(dx.dev, VHW_QUADS_PER_DRAW * 6 * sizeof(unsigned short),
               D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &dx.ib, NULL))
         || FAILED(IDirect3DIndexBuffer9_Lock(dx.ib, 0, 0, &to, 0)))
      return 0;
   vhw_fill_indices((unsigned short *)to);
   IDirect3DIndexBuffer9_Unlock(dx.ib);
   for (i = 0; i < VHW_PASSES; i++)
   {
      D3DLOCKED_RECT lr;
      unsigned x, y;
      /* dynamic and in the default pool: lockable on a Direct3D9Ex device too */
      if (FAILED(IDirect3DDevice9_CreateTexture(dx.dev, VHW_DOT_SIZE, VHW_DOT_SIZE, 1, D3DUSAGE_DYNAMIC,
                  D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &dx.dot[i], NULL))
            || FAILED(IDirect3DTexture9_LockRect(dx.dot[i], 0, &lr, NULL, D3DLOCK_DISCARD)))
         return 0;
      for (y = 0; y < VHW_DOT_SIZE; y++)
      {
         DWORD *row = (DWORD *)(void *)((char *)lr.pBits + (size_t)y * (size_t)lr.Pitch);
         for (x = 0; x < VHW_DOT_SIZE; x++)
            row[x] = 0xff000000u | (DWORD)vhw_dot[i][y * VHW_DOT_SIZE + x] * 0x010101u;
      }
      IDirect3DTexture9_UnlockRect(dx.dot[i], 0);
   }
   return 1;
}

static int dx9_init(void)
{
   const struct retro_hw_render_interface_d3d9 *iface = NULL;
   int ok;

   memset(&dx, 0, sizeof(dx));
   if (!vhw_environ(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &iface) || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_D3D9 || iface->interface_version < 1)
      return 0;
   dx.iface = iface;
   dx.dev   = iface->device;
   DX9_LOCK();
   ok = dx9_make();
   DX9_UNLOCK();
   if (ok)
      vhw_log("vecx: Direct3D 9 renderer\n");
   return ok;
}

static void dx9_deinit(void)
{
   int i;
   if (!dx.iface)
      return;
   DX9_LOCK();
   for (i = 0; i < DX9_SLOTS; i++)
      DX9_FREE(dx.target[i].tex);
   for (i = 0; i < VHW_PASSES; i++)
      DX9_FREE(dx.dot[i]);
   DX9_FREE(dx.vb);
   DX9_FREE(dx.ib);
   DX9_FREE(dx.decl);
   DX9_FREE(dx.vs);
   DX9_FREE(dx.ps);
   DX9_UNLOCK();
   memset(&dx, 0, sizeof(dx));
}

static vhw_vertex_t *dx9_frame_begin(unsigned width, unsigned height, unsigned quads)
{
   dx9_target_t *t;
   void *to = NULL;

   dx.cur = dx.iface->get_sync_index(dx.iface->handle) % DX9_SLOTS;
   /* not with the device held: the frontend needs it to finish */
   dx.iface->wait_sync_index(dx.iface->handle);
   DX9_LOCK();
   t = &dx.target[dx.cur];
   if (t->w != width || t->h != height)
   {
      /* the frame's size changed: an event.  With alpha, which the glow
       * is measured by */
      DX9_FREE(t->tex);
      t->w = t->h = 0;
      if (FAILED(IDirect3DDevice9_CreateTexture(dx.dev, width, height, 1, D3DUSAGE_RENDERTARGET,
                  D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &t->tex, NULL)))
         goto fail;
      t->w = width;
      t->h = height;
   }
   if (quads > dx.cap)
   {
      DX9_FREE(dx.vb);
      dx.cap = 0;
      quads += quads / 2 + 1024;
      if (FAILED(IDirect3DDevice9_CreateVertexBuffer(dx.dev, quads * 4 * (UINT)sizeof(vhw_vertex_t),
                  D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &dx.vb, NULL)))
         goto fail;
      dx.cap = quads;
   }
   if (SUCCEEDED(IDirect3DVertexBuffer9_Lock(dx.vb, 0, 0, &to, D3DLOCK_DISCARD)))
      return (vhw_vertex_t *)to;
fail:
   DX9_UNLOCK();
   return NULL;
}

static void dx9_states(void)
{
   static const DWORD states[][2] =
   {
      { D3DRS_ZENABLE, D3DZB_FALSE },         { D3DRS_ZWRITEENABLE, FALSE },
      { D3DRS_ALPHATESTENABLE, FALSE },       { D3DRS_STENCILENABLE, FALSE },
      { D3DRS_SCISSORTESTENABLE, FALSE },     { D3DRS_FOGENABLE, FALSE },
      { D3DRS_CULLMODE, D3DCULL_NONE },       { D3DRS_FILLMODE, D3DFILL_SOLID },
      { D3DRS_COLORWRITEENABLE, 0xf },        { D3DRS_SRGBWRITEENABLE, FALSE },
      { D3DRS_SEPARATEALPHABLENDENABLE, FALSE },
      { D3DRS_ALPHABLENDENABLE, TRUE },       { D3DRS_BLENDOP, D3DBLENDOP_ADD },
      { D3DRS_DESTBLEND, D3DBLEND_ONE }
   };
   static const DWORD samplers[][2] =
   {
      { D3DSAMP_MINFILTER, D3DTEXF_LINEAR },  { D3DSAMP_MAGFILTER, D3DTEXF_LINEAR },
      { D3DSAMP_MIPFILTER, D3DTEXF_NONE },    { D3DSAMP_SRGBTEXTURE, FALSE },
      { D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP }, { D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP }
   };
   unsigned i;
   for (i = 0; i < sizeof(states) / sizeof(states[0]); i++)
      IDirect3DDevice9_SetRenderState(dx.dev, (D3DRENDERSTATETYPE)states[i][0], states[i][1]);
   for (i = 0; i < sizeof(samplers) / sizeof(samplers[0]); i++)
      IDirect3DDevice9_SetSamplerState(dx.dev, 0, (D3DSAMPLERSTATETYPE)samplers[i][0], samplers[i][1]);
}

static void dx9_frame_end(const vhw_frame_t *f)
{
   dx9_target_t *t         = &dx.target[dx.cur];
   IDirect3DSurface9 *surf = NULL;
   D3DVIEWPORT9 vp;
   float half[4];
   unsigned at;
   int i;

   IDirect3DVertexBuffer9_Unlock(dx.vb);
   if (FAILED(IDirect3DTexture9_GetSurfaceLevel(t->tex, 0, &surf)))
   {
      DX9_UNLOCK();
      return;
   }
   /* the frontend has had the device: every state is set again */
   IDirect3DDevice9_SetRenderTarget(dx.dev, 0, surf);
   IDirect3DDevice9_SetDepthStencilSurface(dx.dev, NULL);
   vp.X      = 0;
   vp.Y      = 0;
   vp.Width  = f->width;
   vp.Height = f->height;
   vp.MinZ   = 0.0f;
   vp.MaxZ   = 1.0f;
   IDirect3DDevice9_SetViewport(dx.dev, &vp);
   dx9_states();
   IDirect3DDevice9_Clear(dx.dev, 0, NULL, D3DCLEAR_TARGET,
         (DWORD)(f->clear_alpha * 255.0f + 0.5f) << 24, 1.0f, 0);
   if (SUCCEEDED(IDirect3DDevice9_BeginScene(dx.dev)))
   {
      IDirect3DDevice9_SetVertexDeclaration(dx.dev, dx.decl);
      IDirect3DDevice9_SetStreamSource(dx.dev, 0, dx.vb, 0, sizeof(vhw_vertex_t));
      IDirect3DDevice9_SetIndices(dx.dev, dx.ib);
      IDirect3DDevice9_SetVertexShader(dx.dev, dx.vs);
      IDirect3DDevice9_SetPixelShader(dx.dev, dx.ps);
      /* vertex constants: c0-c2 the pass, c3 half a pixel in clip space */
      half[0] = -1.0f / (float)f->width;
      half[1] = 1.0f / (float)f->height;
      half[2] = half[3] = 0.0f;
      IDirect3DDevice9_SetVertexShaderConstantF(dx.dev, 3, half, 1);
      for (i = f->glow ? VHW_GLOW : VHW_LINE; i < VHW_PASSES; i++)
      {
         /* the glow fades out as it nears the most it may add, which the
          * alpha it is drawn over counts up to */
         IDirect3DDevice9_SetRenderState(dx.dev, D3DRS_SRCBLEND,
               i == VHW_GLOW ? D3DBLEND_INVDESTALPHA : D3DBLEND_ONE);
         IDirect3DDevice9_SetTexture(dx.dev, 0, (IDirect3DBaseTexture9 *)dx.dot[i]);
         IDirect3DDevice9_SetVertexShaderConstantF(dx.dev, 0, f->pass[i].xform, 3);
         for (at = 0; at < f->num_quads; at += VHW_QUADS_PER_DRAW)
         {
            unsigned n = f->num_quads - at;
            if (n > VHW_QUADS_PER_DRAW)
               n = VHW_QUADS_PER_DRAW;
            IDirect3DDevice9_DrawIndexedPrimitive(dx.dev, D3DPT_TRIANGLELIST, (INT)(at * 4),
                  0, n * 4, 0, n * 2);
         }
      }
      IDirect3DDevice9_EndScene(dx.dev);
      IDirect3DDevice9_SetTexture(dx.dev, 0, NULL);
   }
   IDirect3DSurface9_Release(surf);
   dx.iface->set_texture(dx.iface->handle, t->tex);
   DX9_UNLOCK();
}

const vhw_backend_t vhw_backend_d3d9 =
{
   "Direct3D 9", 0, 0, dx9_init, dx9_deinit, dx9_frame_begin, dx9_frame_end
};

#endif /* HAVE_HW_D3D9 && _WIN32 */
