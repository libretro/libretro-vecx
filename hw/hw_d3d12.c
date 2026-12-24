/*
 * hw_d3d12.c: the Direct3D 12 renderer, on the frontend's device and
 * queue.
 *
 * What a frame writes - its command list, its vertices, its textures -
 * belongs to a slot.  A slot is written again only when the fence has
 * passed a later frame: by then the queue is done with all that came
 * before it, the frontend's own reading of the slot's texture included.
 * The frontend's sync index is not asked, for it stands still while the
 * frontend skips frames.  Nothing waits for the GPU outside teardown;
 * with no slot free a frame is not drawn.
 *
 * The vertices are written straight into memory the GPU reads.  A pass's
 * parameters are root constants.  The shaders are DXIL the tree carries
 * (hw/dxil), every pipeline state is made in init, and the core imports
 * nothing.
 *
 * For the frontend's temporal upscaler the lines are drawn once more, as
 * depth and as how far each has moved.
 */
#if defined(HAVE_HW_D3D12) && defined(_WIN32)

#define COBJMACROS
#define CINTERFACE
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d12.h>

#include "libretro.h"
#include "libretro_d3d12.h"
#include "hw_rhi.h"

#include "dxil/line_vert.h"
#include "dxil/line_frag.h"
#include "dxil/motion_vert.h"
#include "dxil/motion_frag.h"
#include "dxil/screen_vert.h"
#include "dxil/encode_frag.h"

/* the interface ids, here so that no import library is needed for them */
static const GUID dx12_IID_ID3D12Fence =
   { 0x0a753dcf, 0xc4d8, 0x4b91, { 0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76 } };
static const GUID dx12_IID_ID3D12RootSignature =
   { 0xc54a6b66, 0x72df, 0x4ee8, { 0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14 } };
static const GUID dx12_IID_ID3D12GraphicsCommandList =
   { 0x5b160d0f, 0xac1b, 0x4185, { 0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55 } };
static const GUID dx12_IID_ID3D12CommandAllocator =
   { 0x6102dee4, 0xaf59, 0x4b09, { 0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24 } };
static const GUID dx12_IID_ID3D12DescriptorHeap =
   { 0x8efb471d, 0x616c, 0x4f49, { 0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51 } };
static const GUID dx12_IID_ID3D12PipelineState =
   { 0x765a30f3, 0xf624, 0x4c6f, { 0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45 } };
static const GUID dx12_IID_ID3D12Resource =
   { 0x696442be, 0xa72e, 0x4059, { 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad } };

#define DX12_SLOTS 8
enum { DX12_PSO_GLOW = 0, DX12_PSO_LINE, DX12_PSO_MOTION, DX12_PSO_ENCODE, DX12_PSOS };

/* what is drawn into, and with HDR what is handed over */
#define DX12_SCENE_FORMAT (vhw_hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM)
#define DX12_SHOWN_FORMAT (vhw_hdr ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM)
/* descriptors: the dots, then each slot's scene; three render targets a slot */
#define DX12_SRV_SCENE(slot) (VHW_PASSES + (slot))
#define DX12_RTV(slot, i)    ((slot) * 3 + (i))
/* the rows of a dot, at the pitch a copy wants */
#define DX12_DOT_PITCH 256u
#define DX12_READ D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE

typedef struct dx12_buf
{
   ID3D12Resource *res;
   void *map;
} dx12_buf_t;

typedef struct dx12_slot
{
   UINT64 fence_value;                 /* of the last frame it was drawn for, 0 none */
   ID3D12CommandAllocator *alloc;
   ID3D12GraphicsCommandList *list;
   dx12_buf_t vb;
   ID3D12Resource *color, *out, *motion, *depth;    /* out: with HDR, color encoded */
   unsigned cap;                       /* quads vb holds */
   unsigned w, h;
} dx12_slot_t;

static struct
{
   UINT64 fence_next;
   const struct retro_hw_render_interface_d3d12 *iface;
   ID3D12Device *dev;
   ID3D12CommandQueue *queue;
   ID3D12RootSignature *root;
   ID3D12PipelineState *pso[DX12_PSOS];
   ID3D12DescriptorHeap *srv_heap, *rtv_heap, *dsv_heap;
   ID3D12Fence *fence;
   ID3D12Resource *dot[VHW_PASSES];
   dx12_buf_t dot_pixels, ib;
   dx12_slot_t slot[DX12_SLOTS];
   struct retro_hw_upscaler_inputs inputs;
   UINT srv_size, rtv_size, dsv_size;
   unsigned cur, nslots;
   int v2, dots_sent;
} dx;

#define DX12_FREE(p) \
   do { \
      if (p) \
         IUnknown_Release((IUnknown *)(p)); \
      (p) = NULL; \
   } while (0)

/* --- memory ------------------------------------------------------------- */

static D3D12_CPU_DESCRIPTOR_HANDLE dx12_cpu(ID3D12DescriptorHeap *heap, UINT size, unsigned index)
{
   D3D12_CPU_DESCRIPTOR_HANDLE h;
   /* a method that returns a struct takes it as a hidden second argument;
    * the C declarations do not all say so, hence the cast */
   ((void (STDMETHODCALLTYPE *)(ID3D12DescriptorHeap *, D3D12_CPU_DESCRIPTOR_HANDLE *))
      (void (*)(void))heap->lpVtbl->GetCPUDescriptorHandleForHeapStart)(heap, &h);
   h.ptr += (SIZE_T)size * index;
   return h;
}

static D3D12_GPU_DESCRIPTOR_HANDLE dx12_srv(unsigned index)
{
   D3D12_GPU_DESCRIPTOR_HANDLE h;
   ((void (STDMETHODCALLTYPE *)(ID3D12DescriptorHeap *, D3D12_GPU_DESCRIPTOR_HANDLE *))
      (void (*)(void))dx.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart)(dx.srv_heap, &h);
   h.ptr += (UINT64)dx.srv_size * index;
   return h;
}

/* an upload heap buffer, mapped for its whole life */
static int dx12_buf_make(dx12_buf_t *b, UINT64 size)
{
   D3D12_HEAP_PROPERTIES hp;
   D3D12_RESOURCE_DESC rd;
   D3D12_RANGE none;

   memset(&hp, 0, sizeof(hp));
   hp.Type = D3D12_HEAP_TYPE_UPLOAD;
   memset(&rd, 0, sizeof(rd));
   rd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
   rd.Width            = size;
   rd.Height           = 1;
   rd.DepthOrArraySize = 1;
   rd.MipLevels        = 1;
   rd.SampleDesc.Count = 1;
   rd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
   if (FAILED(ID3D12Device_CreateCommittedResource(dx.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
               D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &dx12_IID_ID3D12Resource, (void **)&b->res)))
      return 0;
   none.Begin = none.End = 0;
   return SUCCEEDED(ID3D12Resource_Map(b->res, 0, &none, &b->map));
}

static int dx12_tex_make(ID3D12Resource **res, unsigned w, unsigned h, DXGI_FORMAT format,
      D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear)
{
   D3D12_HEAP_PROPERTIES hp;
   D3D12_RESOURCE_DESC rd;
   memset(&hp, 0, sizeof(hp));
   hp.Type = D3D12_HEAP_TYPE_DEFAULT;
   memset(&rd, 0, sizeof(rd));
   rd.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   rd.Width            = w;
   rd.Height           = h;
   rd.DepthOrArraySize = 1;
   rd.MipLevels        = 1;
   rd.Format           = format;
   rd.SampleDesc.Count = 1;
   rd.Flags            = flags;
   return SUCCEEDED(ID3D12Device_CreateCommittedResource(dx.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            state, clear, &dx12_IID_ID3D12Resource, (void **)res));
}

static void dx12_transition(ID3D12GraphicsCommandList *list, ID3D12Resource *res,
      D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
   D3D12_RESOURCE_BARRIER b;
   if (from == to)
      return;
   memset(&b, 0, sizeof(b));
   b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   b.Transition.pResource   = res;
   b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
   b.Transition.StateBefore = from;
   b.Transition.StateAfter  = to;
   ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
}

/* --- what init makes ----------------------------------------------------- */

typedef HRESULT (WINAPI *dx12_serialize_t)(const D3D12_ROOT_SIGNATURE_DESC *,
      D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);

/* The root signature:
 *   0: a pass's sixteen constants, b0
 *   1: table of one shader resource view, t0 of space 1
 *   s0 of space 1 is a static sampler
 * serialized by the d3d12.dll the frontend made the device with. */
static int dx12_root(void)
{
   D3D12_ROOT_PARAMETER params[2];
   D3D12_DESCRIPTOR_RANGE srv;
   D3D12_STATIC_SAMPLER_DESC samp;
   D3D12_ROOT_SIGNATURE_DESC rd;
   dx12_serialize_t serialize = NULL;
   ID3DBlob *blob = NULL, *err = NULL;
   HMODULE d3d12  = GetModuleHandleA("d3d12.dll");
   FARPROC proc   = d3d12 ? GetProcAddress(d3d12, "D3D12SerializeRootSignature") : NULL;
   int ok         = 0;

   if (!proc)
      return 0;
   memcpy(&serialize, &proc, sizeof(proc));
   memset(params, 0, sizeof(params));
   params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
   params[0].Constants.Num32BitValues = sizeof(vhw_pass_t) / 4;
   params[0].ShaderVisibility         = D3D12_SHADER_VISIBILITY_ALL;
   memset(&srv, 0, sizeof(srv));
   srv.RangeType      = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
   srv.NumDescriptors = 1;
   srv.RegisterSpace  = 1;     /* the texture is in the shaders' set 1 */
   params[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
   params[1].DescriptorTable.NumDescriptorRanges = 1;
   params[1].DescriptorTable.pDescriptorRanges   = &srv;
   params[1].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_PIXEL;
   memset(&samp, 0, sizeof(samp));
   samp.Filter           = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
   samp.AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
   samp.AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
   samp.AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
   samp.ComparisonFunc   = D3D12_COMPARISON_FUNC_NEVER;
   samp.MaxLOD           = D3D12_FLOAT32_MAX;
   samp.RegisterSpace    = 1;
   samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
   memset(&rd, 0, sizeof(rd));
   rd.NumParameters     = 2;
   rd.pParameters       = params;
   rd.NumStaticSamplers = 1;
   rd.pStaticSamplers   = &samp;
   rd.Flags             = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
   if (SUCCEEDED(serialize(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) && blob)
      ok = SUCCEEDED(ID3D12Device_CreateRootSignature(dx.dev, 0,
               blob->lpVtbl->GetBufferPointer(blob), blob->lpVtbl->GetBufferSize(blob),
               &dx12_IID_ID3D12RootSignature, (void **)&dx.root));
   DX12_FREE(blob);
   DX12_FREE(err);
   return ok;
}

static int dx12_pso(int which)
{
   static const D3D12_INPUT_ELEMENT_DESC elems[4] =
   {
      { "TEXCOORD", 0, DXGI_FORMAT_R16G16_SNORM,   0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
      { "TEXCOORD", 1, DXGI_FORMAT_R16G16_SNORM,   0, 4,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
      { "TEXCOORD", 2, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 8,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
      { "TEXCOORD", 3, DXGI_FORMAT_R16G16_SNORM,   0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 }
   };
   D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
   D3D12_RENDER_TARGET_BLEND_DESC *b = &d.BlendState.RenderTarget[0];

   memset(&d, 0, sizeof(d));
   d.pRootSignature                 = dx.root;
   d.InputLayout.pInputElementDescs = elems;
   d.InputLayout.NumElements        = 3;
   b->RenderTargetWriteMask         = D3D12_COLOR_WRITE_ENABLE_ALL;
   b->SrcBlend                      = D3D12_BLEND_ONE;
   b->SrcBlendAlpha                 = D3D12_BLEND_ONE;
   b->DestBlend                     = D3D12_BLEND_ONE;
   b->DestBlendAlpha                = D3D12_BLEND_ONE;
   b->BlendOp                       = D3D12_BLEND_OP_ADD;
   b->BlendOpAlpha                  = D3D12_BLEND_OP_ADD;
   b->LogicOp                       = D3D12_LOGIC_OP_NOOP;
   d.DepthStencilState.DepthFunc    = D3D12_COMPARISON_FUNC_LESS_EQUAL;
   switch (which)
   {
      case DX12_PSO_MOTION:
         d.VS.pShaderBytecode      = dxil_motion_vert;
         d.VS.BytecodeLength       = sizeof(dxil_motion_vert);
         d.PS.pShaderBytecode      = dxil_motion_frag;
         d.PS.BytecodeLength       = sizeof(dxil_motion_frag);
         d.InputLayout.NumElements = 4;
         d.RTVFormats[0]           = DXGI_FORMAT_R16G16_FLOAT;
         d.DSVFormat               = DXGI_FORMAT_D32_FLOAT;
         d.DepthStencilState.DepthEnable    = TRUE;
         d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
         break;
      case DX12_PSO_ENCODE:
         d.VS.pShaderBytecode      = dxil_screen_vert;
         d.VS.BytecodeLength       = sizeof(dxil_screen_vert);
         d.PS.pShaderBytecode      = dxil_encode_frag;
         d.PS.BytecodeLength       = sizeof(dxil_encode_frag);
         d.InputLayout.NumElements = 0;
         d.RTVFormats[0]           = DX12_SHOWN_FORMAT;
         break;
      default:
         d.VS.pShaderBytecode      = dxil_line_vert;
         d.VS.BytecodeLength       = sizeof(dxil_line_vert);
         d.PS.pShaderBytecode      = dxil_line_frag;
         d.PS.BytecodeLength       = sizeof(dxil_line_frag);
         d.RTVFormats[0]           = DX12_SCENE_FORMAT;
         b->BlendEnable            = TRUE;
         /* the glow fades out as it nears the most it may add, which the
          * alpha it is drawn over counts up to */
         if (which == DX12_PSO_GLOW)
         {
            b->SrcBlend            = D3D12_BLEND_INV_DEST_ALPHA;
            b->SrcBlendAlpha       = D3D12_BLEND_INV_DEST_ALPHA;
         }
         break;
   }
   d.SampleMask                      = 0xffffffffu;
   d.RasterizerState.FillMode        = D3D12_FILL_MODE_SOLID;
   d.RasterizerState.CullMode        = D3D12_CULL_MODE_NONE;
   d.RasterizerState.DepthClipEnable = TRUE;
   d.PrimitiveTopologyType           = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
   d.NumRenderTargets                = 1;
   d.SampleDesc.Count                = 1;
   return SUCCEEDED(ID3D12Device_CreateGraphicsPipelineState(dx.dev, &d,
            &dx12_IID_ID3D12PipelineState, (void **)&dx.pso[which]));
}

static int dx12_heap(D3D12_DESCRIPTOR_HEAP_TYPE type, unsigned count, D3D12_DESCRIPTOR_HEAP_FLAGS flags,
      ID3D12DescriptorHeap **heap, UINT *size)
{
   D3D12_DESCRIPTOR_HEAP_DESC hd;
   memset(&hd, 0, sizeof(hd));
   hd.Type           = type;
   hd.NumDescriptors = count;
   hd.Flags          = flags;
   *size = ID3D12Device_GetDescriptorHandleIncrementSize(dx.dev, type);
   return SUCCEEDED(ID3D12Device_CreateDescriptorHeap(dx.dev, &hd,
            &dx12_IID_ID3D12DescriptorHeap, (void **)heap));
}

static int dx12_slot_make(dx12_slot_t *s)
{
   if (FAILED(ID3D12Device_CreateCommandAllocator(dx.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
               &dx12_IID_ID3D12CommandAllocator, (void **)&s->alloc))
         || FAILED(ID3D12Device_CreateCommandList(dx.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, s->alloc,
               NULL, &dx12_IID_ID3D12GraphicsCommandList, (void **)&s->list)))
      return 0;
   ID3D12GraphicsCommandList_Close(s->list);
   return 1;
}

static int dx12_init(void)
{
   const struct retro_hw_render_interface_d3d12 *iface = NULL;
   unsigned i, x, y;

   memset(&dx, 0, sizeof(dx));
   if (!vhw_environ(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &iface) || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_D3D12)
      return 0;
   dx.iface = iface;
   dx.dev   = iface->device;
   dx.queue = iface->queue;
   dx.v2    = iface->interface_version >= RETRO_HW_RENDER_INTERFACE_D3D12_VERSION_2;
   if (!dx12_root())
      return 0;
   for (i = 0; i < DX12_PSOS; i++)
      if ((i != DX12_PSO_ENCODE || vhw_hdr) && !dx12_pso((int)i))
      {
         vhw_log("vecx: Direct3D 12 would not take pipeline state %u\n", i);
         return 0;
      }
   if (!dx12_heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, DX12_SRV_SCENE(DX12_SLOTS),
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, &dx.srv_heap, &dx.srv_size)
         || !dx12_heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, DX12_RTV(DX12_SLOTS, 0),
            D3D12_DESCRIPTOR_HEAP_FLAG_NONE, &dx.rtv_heap, &dx.rtv_size)
         || !dx12_heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, DX12_SLOTS,
            D3D12_DESCRIPTOR_HEAP_FLAG_NONE, &dx.dsv_heap, &dx.dsv_size)
         || FAILED(ID3D12Device_CreateFence(dx.dev, 0, D3D12_FENCE_FLAG_NONE,
               &dx12_IID_ID3D12Fence, (void **)&dx.fence)))
      return 0;

   if (!dx12_buf_make(&dx.ib, VHW_QUADS_PER_DRAW * 6 * sizeof(unsigned short))
         || !dx12_buf_make(&dx.dot_pixels, VHW_PASSES * VHW_DOT_SIZE * DX12_DOT_PITCH))
      return 0;
   vhw_fill_indices((unsigned short *)dx.ib.map);
   for (i = 0; i < VHW_PASSES; i++)
   {
      char *to = (char *)dx.dot_pixels.map + i * VHW_DOT_SIZE * DX12_DOT_PITCH;
      for (y = 0; y < VHW_DOT_SIZE; y++, to += DX12_DOT_PITCH)
         for (x = 0; x < VHW_DOT_SIZE; x++)
            to[x] = (char)vhw_dot[i][y * VHW_DOT_SIZE + x];
      if (!dx12_tex_make(&dx.dot[i], VHW_DOT_SIZE, VHW_DOT_SIZE, DXGI_FORMAT_R8_UNORM,
               D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL))
         return 0;
      ID3D12Device_CreateShaderResourceView(dx.dev, dx.dot[i], NULL,
            dx12_cpu(dx.srv_heap, dx.srv_size, i));
   }

   /* one more than the frontend has sync indices: the one whose texture
    * it holds is never the one drawn into */
   dx.nslots = 1;
   if (dx.v2)
   {
      unsigned mask = iface->get_sync_index_mask(iface->handle);
      for (; mask; mask >>= 1)
         dx.nslots += mask & 1;
   }
   if (dx.nslots < 4)
      dx.nslots = 4;
   if (dx.nslots > DX12_SLOTS)
      dx.nslots = DX12_SLOTS;
   for (i = 0; i < dx.nslots; i++)
      if (!dx12_slot_make(&dx.slot[i]))
         return 0;
   vhw_log("vecx: Direct3D 12 renderer, render interface version %u, %u frame slots\n",
         iface->interface_version, dx.nslots);
   return 1;
}

static void dx12_target_free(dx12_slot_t *s)
{
   DX12_FREE(s->color);
   DX12_FREE(s->out);
   DX12_FREE(s->motion);
   DX12_FREE(s->depth);
   s->w = s->h = 0;
}

static void dx12_deinit(void)
{
   int i;
   if (!dx.dev)
      return;
   /* teardown is the one place the GPU is waited for */
   if (dx.fence)
   {
      UINT64 v = ++dx.fence_next;
      if (SUCCEEDED(ID3D12CommandQueue_Signal(dx.queue, dx.fence, v)))
         ID3D12Fence_SetEventOnCompletion(dx.fence, v, NULL);
   }
   for (i = 0; i < DX12_SLOTS; i++)
   {
      dx12_slot_t *s = &dx.slot[i];
      dx12_target_free(s);
      DX12_FREE(s->vb.res);
      DX12_FREE(s->list);
      DX12_FREE(s->alloc);
   }
   for (i = 0; i < VHW_PASSES; i++)
      DX12_FREE(dx.dot[i]);
   DX12_FREE(dx.dot_pixels.res);
   DX12_FREE(dx.ib.res);
   for (i = 0; i < DX12_PSOS; i++)
      DX12_FREE(dx.pso[i]);
   DX12_FREE(dx.root);
   DX12_FREE(dx.srv_heap);
   DX12_FREE(dx.rtv_heap);
   DX12_FREE(dx.dsv_heap);
   DX12_FREE(dx.fence);
   memset(&dx, 0, sizeof(dx));
}

/* --- the frame ---------------------------------------------------------- */

/* the frame's size changed: an event */
static int dx12_target_make(dx12_slot_t *s, unsigned index, unsigned w, unsigned h)
{
   D3D12_CLEAR_VALUE cv;

   dx12_target_free(s);
   /* what it is cleared to moves with the glow's option, so the usual */
   memset(&cv, 0, sizeof(cv));
   cv.Format   = DX12_SCENE_FORMAT;
   cv.Color[3] = 0.8f;
   if (!dx12_tex_make(&s->color, w, h, DX12_SCENE_FORMAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
            vhw_hdr ? DX12_READ : dx.iface->required_state, &cv))
      return 0;
   ID3D12Device_CreateRenderTargetView(dx.dev, s->color, NULL,
         dx12_cpu(dx.rtv_heap, dx.rtv_size, DX12_RTV(index, 0)));
   if (vhw_hdr)
   {
      if (!dx12_tex_make(&s->out, w, h, DX12_SHOWN_FORMAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
               dx.iface->required_state, NULL))
         return 0;
      ID3D12Device_CreateRenderTargetView(dx.dev, s->out, NULL,
            dx12_cpu(dx.rtv_heap, dx.rtv_size, DX12_RTV(index, 1)));
      ID3D12Device_CreateShaderResourceView(dx.dev, s->color, NULL,
            dx12_cpu(dx.srv_heap, dx.srv_size, DX12_SRV_SCENE(index)));
   }
   s->w = w;
   s->h = h;
   return 1;
}

static vhw_vertex_t *dx12_frame_begin(unsigned width, unsigned height, unsigned quads)
{
   unsigned next  = (dx.cur + 1) % dx.nslots;
   dx12_slot_t *s = &dx.slot[next];

   /* the slots go round in turn: this one's frame is the oldest */
   if (s->fence_value && ID3D12Fence_GetCompletedValue(dx.fence) <= s->fence_value)
      return NULL;
   if (quads > s->cap)
   {
      DX12_FREE(s->vb.res);
      s->cap = 0;
      quads += quads / 2 + 1024;
      if (!dx12_buf_make(&s->vb, (UINT64)quads * 4 * sizeof(vhw_vertex_t)))
      {
         DX12_FREE(s->vb.res);
         return NULL;
      }
      s->cap = quads;
   }
   if ((s->w != width || s->h != height) && !dx12_target_make(s, next, width, height))
   {
      dx12_target_free(s);
      return NULL;
   }
   dx.cur = next;
   return (vhw_vertex_t *)s->vb.map;
}

/* the dots' pixels, with the first frame */
static void dx12_send_dots(ID3D12GraphicsCommandList *list)
{
   int i;
   for (i = 0; i < VHW_PASSES; i++)
   {
      D3D12_TEXTURE_COPY_LOCATION dst, src;
      memset(&dst, 0, sizeof(dst));
      dst.pResource = dx.dot[i];
      dst.Type      = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      memset(&src, 0, sizeof(src));
      src.pResource                          = dx.dot_pixels.res;
      src.Type                               = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      src.PlacedFootprint.Offset             = (UINT64)i * VHW_DOT_SIZE * DX12_DOT_PITCH;
      src.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8_UNORM;
      src.PlacedFootprint.Footprint.Width    = VHW_DOT_SIZE;
      src.PlacedFootprint.Footprint.Height   = VHW_DOT_SIZE;
      src.PlacedFootprint.Footprint.Depth    = 1;
      src.PlacedFootprint.Footprint.RowPitch = DX12_DOT_PITCH;
      ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
      dx12_transition(list, dx.dot[i], D3D12_RESOURCE_STATE_COPY_DEST, DX12_READ);
   }
   dx.dots_sent = 1;
}

static void dx12_vertices(dx12_slot_t *s)
{
   D3D12_VERTEX_BUFFER_VIEW vbv;
   vbv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(s->vb.res);
   vbv.SizeInBytes    = s->cap * 4 * (UINT)sizeof(vhw_vertex_t);
   vbv.StrideInBytes  = sizeof(vhw_vertex_t);
   ID3D12GraphicsCommandList_IASetVertexBuffers(s->list, 0, 1, &vbv);
}

static void dx12_quads(ID3D12GraphicsCommandList *list, const vhw_pass_t *p, unsigned count)
{
   unsigned at;
   ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(list, 0, sizeof(*p) / 4, p, 0);
   for (at = 0; at < count; at += VHW_QUADS_PER_DRAW)
   {
      unsigned n = count - at;
      if (n > VHW_QUADS_PER_DRAW)
         n = VHW_QUADS_PER_DRAW;
      ID3D12GraphicsCommandList_DrawIndexedInstanced(list, n * 6, 1, 0, (INT)(at * 4), 0);
   }
}

/* the lines again, as depth and as how far each has moved */
static void dx12_draw_motion(dx12_slot_t *s, const vhw_frame_t *f)
{
   static const float still[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
   ID3D12GraphicsCommandList *list = s->list;
   D3D12_CPU_DESCRIPTOR_HANDLE rtv = dx12_cpu(dx.rtv_heap, dx.rtv_size, DX12_RTV(dx.cur, 2));
   D3D12_CPU_DESCRIPTOR_HANDLE dsv = dx12_cpu(dx.dsv_heap, dx.dsv_size, dx.cur);
   int i;

   if (!s->motion)
   {
      D3D12_CLEAR_VALUE cv;
      D3D12_DEPTH_STENCIL_VIEW_DESC dv;
      int ok;
      memset(&cv, 0, sizeof(cv));
      cv.Format = DXGI_FORMAT_R16G16_FLOAT;
      ok = dx12_tex_make(&s->motion, f->width, f->height, DXGI_FORMAT_R16G16_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, DX12_READ, &cv);
      memset(&cv, 0, sizeof(cv));
      cv.Format             = DXGI_FORMAT_D32_FLOAT;
      cv.DepthStencil.Depth = 1.0f;
      ok = ok && dx12_tex_make(&s->depth, f->width, f->height, DXGI_FORMAT_R32_TYPELESS,
            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, DX12_READ, &cv);
      if (!ok)
      {
         DX12_FREE(s->motion);
         DX12_FREE(s->depth);
         return;
      }
      ID3D12Device_CreateRenderTargetView(dx.dev, s->motion, NULL, rtv);
      memset(&dv, 0, sizeof(dv));
      dv.Format        = DXGI_FORMAT_D32_FLOAT;
      dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
      ID3D12Device_CreateDepthStencilView(dx.dev, s->depth, &dv, dsv);
   }
   dx12_transition(list, s->motion, DX12_READ, D3D12_RESOURCE_STATE_RENDER_TARGET);
   dx12_transition(list, s->depth, DX12_READ, D3D12_RESOURCE_STATE_DEPTH_WRITE);
   ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, FALSE, &dsv);
   ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, still, 0, NULL);
   ID3D12GraphicsCommandList_ClearDepthStencilView(list, dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, NULL);
   ID3D12GraphicsCommandList_SetPipelineState(list, dx.pso[DX12_PSO_MOTION]);
   /* once more, for the attribute the other states have not: Mesa's
    * software Vulkan under vkd3d-proton has no stride for it otherwise */
   dx12_vertices(s);
   for (i = f->glow ? VHW_GLOW : VHW_LINE; i < VHW_PASSES; i++)
      dx12_quads(list, &f->pass[i], f->num_quads);
   dx12_transition(list, s->motion, D3D12_RESOURCE_STATE_RENDER_TARGET, DX12_READ);
   dx12_transition(list, s->depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, DX12_READ);

   memset(&dx.inputs, 0, sizeof(dx.inputs));
   dx.inputs.flags                 = f->upscale_reset ? RETRO_HW_UPSCALER_RESET : 0;
   dx.inputs.motion_vectors.image  = (uint64_t)(uintptr_t)s->motion;
   dx.inputs.motion_vectors.format = DXGI_FORMAT_R16G16_FLOAT;
   dx.inputs.motion_vectors.state  = DX12_READ;
   dx.inputs.motion_vectors.width  = f->width;
   dx.inputs.motion_vectors.height = f->height;
   dx.inputs.depth                 = dx.inputs.motion_vectors;
   dx.inputs.depth.image           = (uint64_t)(uintptr_t)s->depth;
   dx.inputs.depth.format          = DXGI_FORMAT_R32_FLOAT;
   dx.inputs.jitter_x              = f->jitter_x;
   dx.inputs.jitter_y              = f->jitter_y;
   dx.inputs.mv_scale_x            = 1.0f;
   dx.inputs.mv_scale_y            = 1.0f;
   vhw_upscaler->set_inputs(vhw_upscaler->handle, &dx.inputs);
}

static void dx12_frame_end(const vhw_frame_t *f)
{
   dx12_slot_t *s = &dx.slot[dx.cur];
   ID3D12GraphicsCommandList *list = s->list;
   D3D12_CPU_DESCRIPTOR_HANDLE rtv = dx12_cpu(dx.rtv_heap, dx.rtv_size, DX12_RTV(dx.cur, 0));
   D3D12_RESOURCE_STATES at_rest   = vhw_hdr ? DX12_READ : dx.iface->required_state;
   D3D12_INDEX_BUFFER_VIEW ibv;
   D3D12_VIEWPORT vp;
   D3D12_RECT sc;
   ID3D12CommandList *lists[1];
   float clear[4];
   int i;

   ID3D12CommandAllocator_Reset(s->alloc);
   ID3D12GraphicsCommandList_Reset(list, s->alloc, NULL);
   if (!dx.dots_sent)
      dx12_send_dots(list);

   vp.TopLeftX        = 0.0f;
   vp.TopLeftY        = 0.0f;
   vp.Width           = (float)f->width;
   vp.Height          = (float)f->height;
   vp.MinDepth        = 0.0f;
   vp.MaxDepth        = 1.0f;
   sc.left            = 0;
   sc.top             = 0;
   sc.right           = (LONG)f->width;
   sc.bottom          = (LONG)f->height;
   ibv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(dx.ib.res);
   ibv.SizeInBytes    = VHW_QUADS_PER_DRAW * 6 * sizeof(unsigned short);
   ibv.Format         = DXGI_FORMAT_R16_UINT;
   ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, dx.root);
   ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 1, &dx.srv_heap);
   ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   dx12_vertices(s);
   ID3D12GraphicsCommandList_IASetIndexBuffer(list, &ibv);
   ID3D12GraphicsCommandList_RSSetViewports(list, 1, &vp);
   ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &sc);

   dx12_transition(list, s->color, at_rest, D3D12_RESOURCE_STATE_RENDER_TARGET);
   ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, FALSE, NULL);
   clear[0] = clear[1] = clear[2] = 0.0f;
   clear[3] = f->clear_alpha;
   ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, clear, 0, NULL);
   for (i = f->glow ? VHW_GLOW : VHW_LINE; i < VHW_PASSES; i++)
   {
      ID3D12GraphicsCommandList_SetPipelineState(list, dx.pso[i]);
      ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(list, 1, dx12_srv((unsigned)i));
      dx12_quads(list, &f->pass[i], f->num_quads);
   }
   dx12_transition(list, s->color, D3D12_RESOURCE_STATE_RENDER_TARGET, at_rest);

   if (f->upscale && vhw_upscaler)
      dx12_draw_motion(s, f);
   if (vhw_hdr)
   {
      /* the frame as HDR10, from what was drawn */
      rtv = dx12_cpu(dx.rtv_heap, dx.rtv_size, DX12_RTV(dx.cur, 1));
      dx12_transition(list, s->out, dx.iface->required_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
      ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, FALSE, NULL);
      ID3D12GraphicsCommandList_SetPipelineState(list, dx.pso[DX12_PSO_ENCODE]);
      ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(list, 1, dx12_srv(DX12_SRV_SCENE(dx.cur)));
      ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(list, 0, 16, f->grade, 0);
      ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
      dx12_transition(list, s->out, D3D12_RESOURCE_STATE_RENDER_TARGET, dx.iface->required_state);
   }

   ID3D12GraphicsCommandList_Close(list);
   lists[0] = (ID3D12CommandList *)list;
   ID3D12CommandQueue_ExecuteCommandLists(dx.queue, 1, lists);
   s->fence_value = ++dx.fence_next;
   ID3D12CommandQueue_Signal(dx.queue, dx.fence, s->fence_value);
   if (dx.v2)
      dx.iface->set_texture_fenced(dx.iface->handle, vhw_hdr ? s->out : s->color,
            DX12_SHOWN_FORMAT, dx.fence, s->fence_value);
   else
      dx.iface->set_texture(dx.iface->handle, vhw_hdr ? s->out : s->color, DX12_SHOWN_FORMAT);
}

const vhw_backend_t vhw_backend_d3d12 =
{
   "Direct3D 12", 1, 1, dx12_init, dx12_deinit, dx12_frame_begin, dx12_frame_end
};

#endif /* HAVE_HW_D3D12 && _WIN32 */
