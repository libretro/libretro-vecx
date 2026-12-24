/*
 * hw_d3d11.c: the Direct3D 11 renderer, on the frontend's device.
 *
 * The shaders are DXBC the tree carries (hw/dxbc) and every state object
 * is made in init.  The vertices are written straight into a mapped
 * buffer.  With version 2 of the render interface the frame is one of a
 * texture per sync index, handed over without a copy, and the immediate
 * context is taken only for the frame's own span; on version 1 the frame
 * is left as the shader resource at pixel shader slot 0.
 */
#if defined(HAVE_HW_D3D11) && defined(_WIN32)

#define COBJMACROS
#define CINTERFACE
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d11.h>

#include "libretro.h"
#include "libretro_d3d11.h"
#include "hw_rhi.h"

#include "dxbc/line_vert.h"
#include "dxbc/line_frag.h"
#include "dxbc/screen_vert.h"
#include "dxbc/encode_frag.h"

#define DX11_SLOTS 8

typedef struct dx11_image
{
   ID3D11Texture2D *tex;
   ID3D11ShaderResourceView *srv;
   ID3D11RenderTargetView *rtv;
} dx11_image_t;

typedef struct dx11_target
{
   dx11_image_t color, out;             /* out: with HDR, color encoded */
   unsigned w, h;
} dx11_target_t;

static struct
{
   const struct retro_hw_render_interface_d3d11 *iface;
   ID3D11Device *dev;
   ID3D11DeviceContext *ctx;
   ID3D11VertexShader *vs, *encode_vs;
   ID3D11PixelShader *ps, *encode_ps;
   ID3D11InputLayout *layout;
   ID3D11Buffer *cbuf, *vb, *ib;
   ID3D11BlendState *blend[VHW_PASSES];
   ID3D11DepthStencilState *no_depth;
   ID3D11RasterizerState *raster;
   ID3D11SamplerState *sampler;
   dx11_image_t dot[VHW_PASSES];
   dx11_target_t target[DX11_SLOTS];
   unsigned cur, cap;                   /* cap: quads vb holds */
   int v2;
} dx;

#define DX11_FREE(p) \
   do { \
      if (p) \
         IUnknown_Release((IUnknown *)(p)); \
      (p) = NULL; \
   } while (0)

static void dx11_lock(void)
{
   if (dx.v2)
      dx.iface->lock_context(dx.iface->handle);
}

static void dx11_unlock(void)
{
   if (dx.v2)
      dx.iface->unlock_context(dx.iface->handle);
}

static void dx11_image_free(dx11_image_t *t)
{
   DX11_FREE(t->rtv);
   DX11_FREE(t->srv);
   DX11_FREE(t->tex);
}

/* device calls are free-threaded: no context is needed here */
static int dx11_image_make(dx11_image_t *t, DXGI_FORMAT format, unsigned w, unsigned h, const void *pixels)
{
   D3D11_TEXTURE2D_DESC td;
   D3D11_SUBRESOURCE_DATA init;
   memset(&td, 0, sizeof(td));
   td.Width              = w;
   td.Height             = h;
   td.MipLevels          = 1;
   td.ArraySize          = 1;
   td.Format             = format;
   td.SampleDesc.Count   = 1;
   td.Usage              = pixels ? D3D11_USAGE_IMMUTABLE : D3D11_USAGE_DEFAULT;
   td.BindFlags          = D3D11_BIND_SHADER_RESOURCE | (pixels ? 0 : D3D11_BIND_RENDER_TARGET);
   init.pSysMem          = pixels;
   init.SysMemPitch      = w;
   init.SysMemSlicePitch = 0;
   return SUCCEEDED(ID3D11Device_CreateTexture2D(dx.dev, &td, pixels ? &init : NULL, &t->tex))
      && SUCCEEDED(ID3D11Device_CreateShaderResourceView(dx.dev, (ID3D11Resource *)t->tex, NULL, &t->srv))
      && (pixels || SUCCEEDED(ID3D11Device_CreateRenderTargetView(dx.dev, (ID3D11Resource *)t->tex,
                  NULL, &t->rtv)));
}

static int dx11_states(void)
{
   D3D11_BLEND_DESC bl;
   D3D11_DEPTH_STENCIL_DESC ds;
   D3D11_RASTERIZER_DESC rs;
   D3D11_SAMPLER_DESC sd;
   int i;
   for (i = 0; i < VHW_PASSES; i++)
   {
      /* the glow fades out as it nears the most it may add, which the
       * alpha it is drawn over counts up to */
      D3D11_BLEND src = i == VHW_GLOW ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_ONE;
      memset(&bl, 0, sizeof(bl));
      bl.RenderTarget[0].BlendEnable           = TRUE;
      bl.RenderTarget[0].SrcBlend              = src;
      bl.RenderTarget[0].SrcBlendAlpha         = src;
      bl.RenderTarget[0].DestBlend             = D3D11_BLEND_ONE;
      bl.RenderTarget[0].DestBlendAlpha        = D3D11_BLEND_ONE;
      bl.RenderTarget[0].BlendOp               = D3D11_BLEND_OP_ADD;
      bl.RenderTarget[0].BlendOpAlpha          = D3D11_BLEND_OP_ADD;
      bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
      if (FAILED(ID3D11Device_CreateBlendState(dx.dev, &bl, &dx.blend[i])))
         return 0;
   }
   memset(&ds, 0, sizeof(ds));
   ds.DepthWriteMask  = D3D11_DEPTH_WRITE_MASK_ZERO;
   ds.DepthFunc       = D3D11_COMPARISON_ALWAYS;
   memset(&rs, 0, sizeof(rs));
   rs.FillMode        = D3D11_FILL_SOLID;
   rs.CullMode        = D3D11_CULL_NONE;
   rs.DepthClipEnable = TRUE;
   memset(&sd, 0, sizeof(sd));
   sd.Filter          = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
   sd.AddressU        = D3D11_TEXTURE_ADDRESS_CLAMP;
   sd.AddressV        = D3D11_TEXTURE_ADDRESS_CLAMP;
   sd.AddressW        = D3D11_TEXTURE_ADDRESS_CLAMP;
   sd.MaxLOD          = D3D11_FLOAT32_MAX;
   sd.ComparisonFunc  = D3D11_COMPARISON_NEVER;
   return SUCCEEDED(ID3D11Device_CreateDepthStencilState(dx.dev, &ds, &dx.no_depth))
      && SUCCEEDED(ID3D11Device_CreateRasterizerState(dx.dev, &rs, &dx.raster))
      && SUCCEEDED(ID3D11Device_CreateSamplerState(dx.dev, &sd, &dx.sampler));
}

static int dx11_init(void)
{
   static const D3D11_INPUT_ELEMENT_DESC elems[3] =
   {
      { "TEXCOORD", 0, DXGI_FORMAT_R16G16_SNORM,   0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
      { "TEXCOORD", 1, DXGI_FORMAT_R16G16_SNORM,   0, 4, D3D11_INPUT_PER_VERTEX_DATA, 0 },
      { "TEXCOORD", 2, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 }
   };
   const struct retro_hw_render_interface_d3d11 *iface = NULL;
   D3D11_BUFFER_DESC bd;
   D3D11_SUBRESOURCE_DATA init;
   unsigned short *indices;
   int i, ok;

   memset(&dx, 0, sizeof(dx));
   if (!vhw_environ(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &iface) || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_D3D11)
      return 0;
   dx.iface = iface;
   dx.dev   = iface->device;
   dx.ctx   = iface->context;
   dx.v2    = iface->interface_version >= RETRO_HW_RENDER_INTERFACE_D3D11_VERSION_2;
   if (FAILED(ID3D11Device_CreateVertexShader(dx.dev, dxbc_line_vert, sizeof(dxbc_line_vert), NULL, &dx.vs))
         || FAILED(ID3D11Device_CreatePixelShader(dx.dev, dxbc_line_frag, sizeof(dxbc_line_frag), NULL, &dx.ps))
         || FAILED(ID3D11Device_CreateInputLayout(dx.dev, elems, 3, dxbc_line_vert, sizeof(dxbc_line_vert), &dx.layout))
         || (vhw_hdr && (FAILED(ID3D11Device_CreateVertexShader(dx.dev, dxbc_screen_vert,
                     sizeof(dxbc_screen_vert), NULL, &dx.encode_vs))
               || FAILED(ID3D11Device_CreatePixelShader(dx.dev, dxbc_encode_frag,
                     sizeof(dxbc_encode_frag), NULL, &dx.encode_ps)))))
   {
      vhw_log("vecx: Direct3D 11 would not take the shaders\n");
      return 0;
   }
   if (!dx11_states())
      return 0;
   memset(&bd, 0, sizeof(bd));
   bd.ByteWidth      = sizeof(vhw_pass_t);
   bd.Usage          = D3D11_USAGE_DYNAMIC;
   bd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
   bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
   if (FAILED(ID3D11Device_CreateBuffer(dx.dev, &bd, NULL, &dx.cbuf)))
      return 0;
   memset(&bd, 0, sizeof(bd));
   bd.ByteWidth = VHW_QUADS_PER_DRAW * 6 * sizeof(unsigned short);
   bd.Usage     = D3D11_USAGE_IMMUTABLE;
   bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
   indices      = (unsigned short *)malloc(bd.ByteWidth);
   if (!indices)
      return 0;
   vhw_fill_indices(indices);
   memset(&init, 0, sizeof(init));
   init.pSysMem = indices;
   ok = SUCCEEDED(ID3D11Device_CreateBuffer(dx.dev, &bd, &init, &dx.ib));
   free(indices);
   for (i = 0; ok && i < VHW_PASSES; i++)
      ok = dx11_image_make(&dx.dot[i], DXGI_FORMAT_R8_UNORM, VHW_DOT_SIZE, VHW_DOT_SIZE, vhw_dot[i]);
   if (ok)
      vhw_log("vecx: Direct3D 11 renderer, render interface version %u\n", iface->interface_version);
   return ok;
}

static void dx11_deinit(void)
{
   int i;
   if (!dx.dev)
      return;
   for (i = 0; i < DX11_SLOTS; i++)
   {
      dx11_image_free(&dx.target[i].color);
      dx11_image_free(&dx.target[i].out);
   }
   for (i = 0; i < VHW_PASSES; i++)
   {
      dx11_image_free(&dx.dot[i]);
      DX11_FREE(dx.blend[i]);
   }
   DX11_FREE(dx.no_depth);
   DX11_FREE(dx.raster);
   DX11_FREE(dx.sampler);
   DX11_FREE(dx.vb);
   DX11_FREE(dx.ib);
   DX11_FREE(dx.cbuf);
   DX11_FREE(dx.layout);
   DX11_FREE(dx.vs);
   DX11_FREE(dx.ps);
   DX11_FREE(dx.encode_vs);
   DX11_FREE(dx.encode_ps);
   memset(&dx, 0, sizeof(dx));
}

/* the frame's size changed: an event */
static int dx11_target_make(dx11_target_t *t, unsigned w, unsigned h)
{
   dx11_image_free(&t->color);
   dx11_image_free(&t->out);
   t->w = t->h = 0;
   if (!dx11_image_make(&t->color, vhw_hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT
            : DXGI_FORMAT_R8G8B8A8_UNORM, w, h, NULL)
         || (vhw_hdr && !dx11_image_make(&t->out, DXGI_FORMAT_R10G10B10A2_UNORM, w, h, NULL)))
      return 0;
   t->w = w;
   t->h = h;
   return 1;
}

static vhw_vertex_t *dx11_frame_begin(unsigned width, unsigned height, unsigned quads)
{
   D3D11_MAPPED_SUBRESOURCE m;
   dx11_target_t *t;

   dx.cur = 0;
   if (dx.v2)
   {
      dx.cur = dx.iface->get_sync_index(dx.iface->handle) % DX11_SLOTS;
      dx.iface->wait_sync_index(dx.iface->handle);
   }
   t = &dx.target[dx.cur];
   if ((t->w != width || t->h != height) && !dx11_target_make(t, width, height))
      return NULL;
   if (quads > dx.cap)
   {
      D3D11_BUFFER_DESC bd;
      DX11_FREE(dx.vb);
      dx.cap = 0;
      quads += quads / 2 + 1024;
      memset(&bd, 0, sizeof(bd));
      bd.ByteWidth      = quads * 4 * (UINT)sizeof(vhw_vertex_t);
      bd.Usage          = D3D11_USAGE_DYNAMIC;
      bd.BindFlags      = D3D11_BIND_VERTEX_BUFFER;
      bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
      if (FAILED(ID3D11Device_CreateBuffer(dx.dev, &bd, NULL, &dx.vb)))
         return NULL;
      dx.cap = quads;
   }
   dx11_lock();
   if (FAILED(ID3D11DeviceContext_Map(dx.ctx, (ID3D11Resource *)dx.vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
   {
      dx11_unlock();
      return NULL;
   }
   return (vhw_vertex_t *)m.pData;
}

static void dx11_constants(const float *v)
{
   D3D11_MAPPED_SUBRESOURCE m;
   if (SUCCEEDED(ID3D11DeviceContext_Map(dx.ctx, (ID3D11Resource *)dx.cbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
   {
      memcpy(m.pData, v, sizeof(vhw_pass_t));
      ID3D11DeviceContext_Unmap(dx.ctx, (ID3D11Resource *)dx.cbuf, 0);
   }
}

static void dx11_frame_end(const vhw_frame_t *f)
{
   static const float factor[4]   = { 0.0f, 0.0f, 0.0f, 0.0f };
   ID3D11ShaderResourceView *none = NULL;
   dx11_target_t *t               = &dx.target[dx.cur];
   dx11_image_t *shown            = vhw_hdr ? &t->out : &t->color;
   UINT stride = sizeof(vhw_vertex_t), offset = 0;
   D3D11_VIEWPORT vp;
   float clear[4];
   unsigned at;
   int i;

   ID3D11DeviceContext_Unmap(dx.ctx, (ID3D11Resource *)dx.vb, 0);

   /* the frontend has had the context: everything is set again */
   vp.TopLeftX = 0.0f;
   vp.TopLeftY = 0.0f;
   vp.Width    = (float)f->width;
   vp.Height   = (float)f->height;
   vp.MinDepth = 0.0f;
   vp.MaxDepth = 1.0f;
   clear[0] = clear[1] = clear[2] = 0.0f;
   clear[3] = f->clear_alpha;
   ID3D11DeviceContext_PSSetShaderResources(dx.ctx, 0, 1, &none);
   ID3D11DeviceContext_OMSetRenderTargets(dx.ctx, 1, &t->color.rtv, NULL);
   ID3D11DeviceContext_ClearRenderTargetView(dx.ctx, t->color.rtv, clear);
   ID3D11DeviceContext_RSSetViewports(dx.ctx, 1, &vp);
   ID3D11DeviceContext_RSSetState(dx.ctx, dx.raster);
   ID3D11DeviceContext_OMSetDepthStencilState(dx.ctx, dx.no_depth, 0);
   ID3D11DeviceContext_IASetInputLayout(dx.ctx, dx.layout);
   ID3D11DeviceContext_IASetPrimitiveTopology(dx.ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   ID3D11DeviceContext_IASetVertexBuffers(dx.ctx, 0, 1, &dx.vb, &stride, &offset);
   ID3D11DeviceContext_IASetIndexBuffer(dx.ctx, dx.ib, DXGI_FORMAT_R16_UINT, 0);
   ID3D11DeviceContext_VSSetShader(dx.ctx, dx.vs, NULL, 0);
   ID3D11DeviceContext_HSSetShader(dx.ctx, NULL, NULL, 0);
   ID3D11DeviceContext_DSSetShader(dx.ctx, NULL, NULL, 0);
   ID3D11DeviceContext_GSSetShader(dx.ctx, NULL, NULL, 0);
   ID3D11DeviceContext_PSSetShader(dx.ctx, dx.ps, NULL, 0);
   ID3D11DeviceContext_VSSetConstantBuffers(dx.ctx, 0, 1, &dx.cbuf);
   ID3D11DeviceContext_PSSetSamplers(dx.ctx, 0, 1, &dx.sampler);

   for (i = f->glow ? VHW_GLOW : VHW_LINE; i < VHW_PASSES; i++)
   {
      ID3D11DeviceContext_OMSetBlendState(dx.ctx, dx.blend[i], factor, 0xffffffffu);
      ID3D11DeviceContext_PSSetShaderResources(dx.ctx, 0, 1, &dx.dot[i].srv);
      dx11_constants(f->pass[i].xform);
      for (at = 0; at < f->num_quads; at += VHW_QUADS_PER_DRAW)
      {
         unsigned n = f->num_quads - at;
         if (n > VHW_QUADS_PER_DRAW)
            n = VHW_QUADS_PER_DRAW;
         ID3D11DeviceContext_DrawIndexed(dx.ctx, n * 6, 0, (INT)(at * 4));
      }
   }

   if (vhw_hdr)
   {
      /* the frame as HDR10, from what was drawn */
      ID3D11DeviceContext_OMSetRenderTargets(dx.ctx, 1, &t->out.rtv, NULL);
      ID3D11DeviceContext_OMSetBlendState(dx.ctx, NULL, factor, 0xffffffffu);
      ID3D11DeviceContext_IASetInputLayout(dx.ctx, NULL);
      ID3D11DeviceContext_VSSetShader(dx.ctx, dx.encode_vs, NULL, 0);
      ID3D11DeviceContext_PSSetShader(dx.ctx, dx.encode_ps, NULL, 0);
      ID3D11DeviceContext_PSSetConstantBuffers(dx.ctx, 0, 1, &dx.cbuf);
      dx11_constants(f->grade);
      ID3D11DeviceContext_PSSetShaderResources(dx.ctx, 0, 1, &t->color.srv);
      ID3D11DeviceContext_Draw(dx.ctx, 3, 0);
   }

   /* the target stops being one before it is read */
   ID3D11DeviceContext_OMSetRenderTargets(dx.ctx, 0, NULL, NULL);
   ID3D11DeviceContext_PSSetShaderResources(dx.ctx, 0, 1, dx.v2 ? &none : &shown->srv);
   if (dx.v2)
      dx.iface->set_texture(dx.iface->handle, shown->tex);
   dx11_unlock();
}

const vhw_backend_t vhw_backend_d3d11 =
{
   "Direct3D 11", 0, 1, dx11_init, dx11_deinit, dx11_frame_begin, dx11_frame_end
};

#endif /* HAVE_HW_D3D11 && _WIN32 */
