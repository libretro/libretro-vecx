/*
 * hw_vk.c: the Vulkan renderer, on the frontend's device.
 *
 * What a frame writes - its command buffer, its vertices, its images -
 * belongs to a slot.  A slot is written again only when the fence of a
 * later frame has signalled: a fence covers all that was submitted to the
 * queue before it, so the frontend's own reading of the slot's image,
 * which it submits after the slot's frame, is over by then too.  The
 * frontend's sync index is not asked, for it stands still while the
 * frontend skips frames.  Nothing waits for the GPU outside teardown;
 * with no slot free a frame is not drawn.
 *
 * The vertices are written straight into memory the GPU reads, its own
 * where the CPU can reach that.  A pass's parameters are push constants.
 * Every pipeline is made in init from SPIR-V the tree carries (hw/spirv).
 *
 * For the frontend's temporal upscaler the lines are drawn once more, as
 * depth and as how far each has moved.
 */
#ifdef HAVE_HW_VULKAN

#include <stdlib.h>
#include <string.h>
#include <stddef.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "libretro_vulkan.h"
#include "hw_rhi.h"

#include "spirv/line_vert.h"
#include "spirv/line_frag.h"
#include "spirv/motion_vert.h"
#include "spirv/motion_frag.h"
#include "spirv/screen_vert.h"
#include "spirv/encode_frag.h"

#define VKF_LIST \
   VKF(vkCreateBuffer) VKF(vkDestroyBuffer) VKF(vkGetBufferMemoryRequirements) \
   VKF(vkAllocateMemory) VKF(vkFreeMemory) VKF(vkBindBufferMemory) VKF(vkMapMemory) \
   VKF(vkCreateImage) VKF(vkDestroyImage) VKF(vkGetImageMemoryRequirements) \
   VKF(vkBindImageMemory) VKF(vkCreateImageView) VKF(vkDestroyImageView) \
   VKF(vkCreateSampler) VKF(vkDestroySampler) VKF(vkCreateShaderModule) \
   VKF(vkDestroyShaderModule) VKF(vkCreateRenderPass) VKF(vkDestroyRenderPass) \
   VKF(vkCreateFramebuffer) VKF(vkDestroyFramebuffer) \
   VKF(vkCreateDescriptorSetLayout) VKF(vkDestroyDescriptorSetLayout) \
   VKF(vkCreatePipelineLayout) VKF(vkDestroyPipelineLayout) \
   VKF(vkCreateGraphicsPipelines) VKF(vkDestroyPipeline) \
   VKF(vkCreateDescriptorPool) VKF(vkDestroyDescriptorPool) \
   VKF(vkAllocateDescriptorSets) VKF(vkUpdateDescriptorSets) \
   VKF(vkCreateCommandPool) VKF(vkDestroyCommandPool) VKF(vkResetCommandPool) \
   VKF(vkAllocateCommandBuffers) VKF(vkBeginCommandBuffer) VKF(vkEndCommandBuffer) \
   VKF(vkCmdPipelineBarrier) VKF(vkCmdCopyBufferToImage) VKF(vkCmdBeginRenderPass) \
   VKF(vkCmdEndRenderPass) VKF(vkCmdBindPipeline) VKF(vkCmdBindVertexBuffers) \
   VKF(vkCmdBindIndexBuffer) VKF(vkCmdBindDescriptorSets) VKF(vkCmdPushConstants) \
   VKF(vkCmdSetViewport) VKF(vkCmdSetScissor) VKF(vkCmdDrawIndexed) VKF(vkCmdDraw) \
   VKF(vkQueueSubmit) VKF(vkDeviceWaitIdle) VKF(vkCreateFence) VKF(vkDestroyFence) \
   VKF(vkGetFenceStatus) VKF(vkResetFences)

#define VKF(name) static PFN_##name q##name;
VKF_LIST
#undef VKF
static PFN_vkGetPhysicalDeviceMemoryProperties qvkGetPhysicalDeviceMemoryProperties;
static PFN_vkGetPhysicalDeviceFormatProperties qvkGetPhysicalDeviceFormatProperties;

#define VK_SLOTS 8
enum { VK_PIPE_GLOW = 0, VK_PIPE_LINE, VK_PIPE_MOTION, VK_PIPE_ENCODE, VK_PIPES };

/* what is drawn into, and with HDR what is handed over */
#define VK_SCENE_FORMAT (vhw_hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM)
#define VK_HDR_FORMAT   VK_FORMAT_A2B10G10R10_UNORM_PACK32
#define VK_PUSHED (VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT)

typedef struct vk_buf
{
   VkBuffer buf;
   VkDeviceMemory mem;
   void *map;
} vk_buf_t;

typedef struct vk_img
{
   VkImage image;
   VkDeviceMemory mem;
   VkImageView view;
} vk_img_t;

typedef struct vk_slot
{
   struct retro_vulkan_image shown;      /* the frontend keeps a pointer to it */
   VkFence fence;
   VkCommandPool pool;
   VkCommandBuffer cmd;
   vk_buf_t vb;
   vk_img_t color, out, motion, depth;   /* out: with HDR, color encoded */
   VkFramebuffer fb, out_fb, motion_fb;
   VkDescriptorSet scene_set;
   unsigned cap;                         /* quads vb holds */
   unsigned w, h;
   unsigned frame;                       /* the last it was drawn for, 0 none */
   int flying;                           /* submitted, not yet seen finished */
} vk_slot_t;

static struct
{
   const struct retro_hw_render_interface_vulkan *iface;
   VkDevice dev;
   VkPhysicalDeviceMemoryProperties mem_props;
   VkFormat depth_format;
   VkRenderPass scene_pass, motion_pass, encode_pass;
   VkDescriptorSetLayout set_none, set_tex;
   VkPipelineLayout layout;
   VkPipeline pipe[VK_PIPES];
   VkSampler sampler;
   VkDescriptorPool desc_pool;
   VkDescriptorSet dot_set[VHW_PASSES];
   vk_img_t dot[VHW_PASSES];
   vk_buf_t dot_pixels, ib;
   int dots_sent;
   vk_slot_t slot[VK_SLOTS];
   unsigned cur, nslots;
   unsigned frame, finished;             /* the last begun; the last whose fence was seen */
   struct retro_hw_upscaler_inputs inputs;
} vk;

/* --- memory ------------------------------------------------------------- */

static int vk_alloc(const VkMemoryRequirements *req, VkMemoryPropertyFlags want, VkDeviceMemory *mem)
{
   VkMemoryAllocateInfo ai;
   uint32_t i;
   memset(&ai, 0, sizeof(ai));
   ai.sType          = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
   ai.allocationSize = req->size;
   for (i = 0; i < vk.mem_props.memoryTypeCount; i++)
   {
      if (!(req->memoryTypeBits & (1u << i))
            || (vk.mem_props.memoryTypes[i].propertyFlags & want) != want)
         continue;
      ai.memoryTypeIndex = i;
      if (qvkAllocateMemory(vk.dev, &ai, NULL, mem) == VK_SUCCESS)
         return 1;
   }
   *mem = VK_NULL_HANDLE;
   return 0;
}

/* for the CPU to write and the GPU to read, mapped for its whole life */
static int vk_buf_make(vk_buf_t *b, VkDeviceSize size, VkBufferUsageFlags usage)
{
   const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
      | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   VkBufferCreateInfo bi;
   VkMemoryRequirements req;

   memset(&bi, 0, sizeof(bi));
   bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
   bi.size  = size;
   bi.usage = usage;
   if (qvkCreateBuffer(vk.dev, &bi, NULL, &b->buf) != VK_SUCCESS)
      return 0;
   qvkGetBufferMemoryRequirements(vk.dev, b->buf, &req);
   /* the GPU's own memory if the CPU can write it: nothing is then
    * fetched across the bus at the draw */
   if (!vk_alloc(&req, host | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &b->mem)
         && !vk_alloc(&req, host, &b->mem))
      return 0;
   qvkBindBufferMemory(vk.dev, b->buf, b->mem, 0);
   return qvkMapMemory(vk.dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map) == VK_SUCCESS;
}

static void vk_buf_free(vk_buf_t *b)
{
   if (b->buf) qvkDestroyBuffer(vk.dev, b->buf, NULL);
   if (b->mem) qvkFreeMemory(vk.dev, b->mem, NULL);
   memset(b, 0, sizeof(*b));
}

static int vk_img_make(vk_img_t *t, VkFormat format, unsigned w, unsigned h,
      VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
   VkImageCreateInfo ii;
   VkImageViewCreateInfo vi;
   VkMemoryRequirements req;

   memset(&ii, 0, sizeof(ii));
   ii.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
   ii.imageType     = VK_IMAGE_TYPE_2D;
   ii.format        = format;
   ii.extent.width  = w;
   ii.extent.height = h;
   ii.extent.depth  = 1;
   ii.mipLevels     = 1;
   ii.arrayLayers   = 1;
   ii.samples       = VK_SAMPLE_COUNT_1_BIT;
   ii.tiling        = VK_IMAGE_TILING_OPTIMAL;
   ii.usage         = usage;
   if (qvkCreateImage(vk.dev, &ii, NULL, &t->image) != VK_SUCCESS)
      return 0;
   qvkGetImageMemoryRequirements(vk.dev, t->image, &req);
   if (!vk_alloc(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &t->mem)
         && !vk_alloc(&req, 0, &t->mem))
      return 0;
   qvkBindImageMemory(vk.dev, t->image, t->mem, 0);
   memset(&vi, 0, sizeof(vi));
   vi.sType    = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
   vi.image    = t->image;
   vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
   vi.format   = format;
   vi.subresourceRange.aspectMask = aspect;
   vi.subresourceRange.levelCount = 1;
   vi.subresourceRange.layerCount = 1;
   return qvkCreateImageView(vk.dev, &vi, NULL, &t->view) == VK_SUCCESS;
}

static void vk_img_free(vk_img_t *t)
{
   if (t->view)  qvkDestroyImageView(vk.dev, t->view, NULL);
   if (t->image) qvkDestroyImage(vk.dev, t->image, NULL);
   if (t->mem)   qvkFreeMemory(vk.dev, t->mem, NULL);
   memset(t, 0, sizeof(*t));
}

/* --- what init makes ----------------------------------------------------- */

static VkShaderModule vk_module(const unsigned char *code, size_t size)
{
   VkShaderModuleCreateInfo mi;
   VkShaderModule m = VK_NULL_HANDLE;
   uint32_t *words  = (uint32_t *)malloc(size);
   if (!words)
      return VK_NULL_HANDLE;
   memcpy(words, code, size);
   memset(&mi, 0, sizeof(mi));
   mi.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
   mi.codeSize = size;
   mi.pCode    = words;
   if (qvkCreateShaderModule(vk.dev, &mi, NULL, &m) != VK_SUCCESS)
      m = VK_NULL_HANDLE;
   free(words);
   return m;
}

static int vk_pipeline(int which, const unsigned char *vcode, size_t vsize,
      const unsigned char *fcode, size_t fsize)
{
   static const VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
   VkPipelineShaderStageCreateInfo stages[2];
   VkVertexInputBindingDescription bind;
   VkVertexInputAttributeDescription attr[4];
   VkPipelineVertexInputStateCreateInfo vin;
   VkPipelineInputAssemblyStateCreateInfo ia;
   VkPipelineViewportStateCreateInfo vp;
   VkPipelineRasterizationStateCreateInfo rs;
   VkPipelineMultisampleStateCreateInfo ms;
   VkPipelineDepthStencilStateCreateInfo ds;
   VkPipelineColorBlendAttachmentState att;
   VkPipelineColorBlendStateCreateInfo cb;
   VkPipelineDynamicStateCreateInfo dyn;
   VkGraphicsPipelineCreateInfo pi;
   VkShaderModule vs = vk_module(vcode, vsize);
   VkShaderModule fs = vk_module(fcode, fsize);
   int ok = 0;

   memset(stages, 0, sizeof(stages));
   stages[0].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
   stages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;
   stages[0].module = vs;
   stages[0].pName  = "main";
   stages[1]        = stages[0];
   stages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
   stages[1].module = fs;

   bind.binding   = 0;
   bind.stride    = sizeof(vhw_vertex_t);
   bind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
   memset(attr, 0, sizeof(attr));
   attr[0].location = 0;
   attr[0].format   = VK_FORMAT_R16G16_SNORM;
   attr[0].offset   = offsetof(vhw_vertex_t, x);
   attr[1].location = 1;
   attr[1].format   = VK_FORMAT_R16G16_SNORM;
   attr[1].offset   = offsetof(vhw_vertex_t, ox);
   attr[2].location = 2;
   attr[2].format   = VK_FORMAT_R8G8B8A8_UNORM;
   attr[2].offset   = offsetof(vhw_vertex_t, intensity);
   attr[3].location = 3;
   attr[3].format   = VK_FORMAT_R16G16_SNORM;
   attr[3].offset   = offsetof(vhw_vertex_t, mx);
   memset(&vin, 0, sizeof(vin));
   vin.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
   if (which != VK_PIPE_ENCODE)
   {
      vin.vertexBindingDescriptionCount   = 1;
      vin.pVertexBindingDescriptions      = &bind;
      vin.vertexAttributeDescriptionCount = which == VK_PIPE_MOTION ? 4 : 3;
      vin.pVertexAttributeDescriptions    = attr;
   }
   memset(&ia, 0, sizeof(ia));
   ia.sType    = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
   ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
   memset(&vp, 0, sizeof(vp));
   vp.sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
   vp.viewportCount = 1;
   vp.scissorCount  = 1;
   memset(&rs, 0, sizeof(rs));
   rs.sType       = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
   rs.polygonMode = VK_POLYGON_MODE_FILL;
   rs.cullMode    = VK_CULL_MODE_NONE;
   rs.lineWidth   = 1.0f;
   memset(&ms, 0, sizeof(ms));
   ms.sType                = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
   ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
   memset(&ds, 0, sizeof(ds));
   ds.sType            = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
   ds.depthTestEnable  = which == VK_PIPE_MOTION ? VK_TRUE : VK_FALSE;
   ds.depthWriteEnable = ds.depthTestEnable;
   ds.depthCompareOp   = VK_COMPARE_OP_LESS_OR_EQUAL;
   memset(&att, 0, sizeof(att));
   att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
      | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
   if (which == VK_PIPE_GLOW || which == VK_PIPE_LINE)
   {
      att.blendEnable         = VK_TRUE;
      /* the glow fades out as it nears the most it may add, which the
       * alpha it is drawn over counts up to */
      att.srcColorBlendFactor = which == VK_PIPE_GLOW
         ? VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : VK_BLEND_FACTOR_ONE;
      att.srcAlphaBlendFactor = att.srcColorBlendFactor;
      att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
      att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
      att.colorBlendOp        = VK_BLEND_OP_ADD;
      att.alphaBlendOp        = VK_BLEND_OP_ADD;
   }
   memset(&cb, 0, sizeof(cb));
   cb.sType           = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
   cb.attachmentCount = 1;
   cb.pAttachments    = &att;
   memset(&dyn, 0, sizeof(dyn));
   dyn.sType             = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
   dyn.dynamicStateCount = 2;
   dyn.pDynamicStates    = dyn_states;
   memset(&pi, 0, sizeof(pi));
   pi.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
   pi.stageCount          = 2;
   pi.pStages             = stages;
   pi.pVertexInputState   = &vin;
   pi.pInputAssemblyState = &ia;
   pi.pViewportState      = &vp;
   pi.pRasterizationState = &rs;
   pi.pMultisampleState   = &ms;
   pi.pDepthStencilState  = &ds;
   pi.pColorBlendState    = &cb;
   pi.pDynamicState       = &dyn;
   pi.layout              = vk.layout;
   pi.renderPass          = which == VK_PIPE_MOTION ? vk.motion_pass
      : which == VK_PIPE_ENCODE ? vk.encode_pass : vk.scene_pass;
   if (vs && fs)
      ok = qvkCreateGraphicsPipelines(vk.dev, VK_NULL_HANDLE, 1, &pi, NULL, &vk.pipe[which]) == VK_SUCCESS;
   if (vs) qvkDestroyShaderModule(vk.dev, vs, NULL);
   if (fs) qvkDestroyShaderModule(vk.dev, fs, NULL);
   return ok;
}

/* one colour, and for motion a depth, both left for a shader to read */
static int vk_pass(VkRenderPass *pass, VkFormat color, VkFormat depth, int clear)
{
   VkAttachmentDescription att[2];
   VkAttachmentReference color_ref, depth_ref;
   VkSubpassDescription sub;
   VkSubpassDependency dep[2];
   VkRenderPassCreateInfo rp;
   const VkPipelineStageFlags drawn = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
      | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
   const VkPipelineStageFlags read = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
      | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
   const VkAccessFlags writes = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
      | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

   memset(att, 0, sizeof(att));
   att[0].format         = color;
   att[0].samples        = VK_SAMPLE_COUNT_1_BIT;
   att[0].loadOp         = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
   att[0].storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
   att[0].stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
   att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
   att[0].initialLayout  = VK_IMAGE_LAYOUT_UNDEFINED;
   att[0].finalLayout    = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   att[1]                = att[0];
   att[1].format         = depth;
   color_ref.attachment  = 0;
   color_ref.layout      = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
   depth_ref.attachment  = 1;
   depth_ref.layout      = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
   memset(&sub, 0, sizeof(sub));
   sub.pipelineBindPoint       = VK_PIPELINE_BIND_POINT_GRAPHICS;
   sub.colorAttachmentCount    = 1;
   sub.pColorAttachments       = &color_ref;
   sub.pDepthStencilAttachment = depth ? &depth_ref : NULL;
   memset(dep, 0, sizeof(dep));
   dep[0].srcSubpass    = VK_SUBPASS_EXTERNAL;
   dep[0].dstSubpass    = 0;
   dep[0].srcStageMask  = read | drawn;
   dep[0].dstStageMask  = drawn | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
   dep[0].srcAccessMask = writes;
   dep[0].dstAccessMask = writes | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
      | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
   dep[1].srcSubpass    = 0;
   dep[1].dstSubpass    = VK_SUBPASS_EXTERNAL;
   dep[1].srcStageMask  = drawn;
   dep[1].dstStageMask  = read;
   dep[1].srcAccessMask = writes;
   dep[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
   memset(&rp, 0, sizeof(rp));
   rp.sType           = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
   rp.attachmentCount = depth ? 2 : 1;
   rp.pAttachments    = att;
   rp.subpassCount    = 1;
   rp.pSubpasses      = &sub;
   rp.dependencyCount = 2;
   rp.pDependencies   = dep;
   return qvkCreateRenderPass(vk.dev, &rp, NULL, pass) == VK_SUCCESS;
}

static int vk_set_alloc(VkDescriptorSet *set)
{
   VkDescriptorSetAllocateInfo ai;
   memset(&ai, 0, sizeof(ai));
   ai.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
   ai.descriptorPool     = vk.desc_pool;
   ai.descriptorSetCount = 1;
   ai.pSetLayouts        = &vk.set_tex;
   return qvkAllocateDescriptorSets(vk.dev, &ai, set) == VK_SUCCESS;
}

static void vk_set_image(VkDescriptorSet set, VkImageView view)
{
   VkDescriptorImageInfo info;
   VkWriteDescriptorSet w;
   info.sampler     = vk.sampler;
   info.imageView   = view;
   info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   memset(&w, 0, sizeof(w));
   w.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
   w.dstSet          = set;
   w.descriptorCount = 1;
   w.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   w.pImageInfo      = &info;
   qvkUpdateDescriptorSets(vk.dev, 1, &w, 0, NULL);
}

static int vk_layouts(void)
{
   VkDescriptorSetLayoutBinding b;
   VkDescriptorSetLayoutCreateInfo li;
   VkPipelineLayoutCreateInfo pl;
   VkPushConstantRange push;
   VkDescriptorSetLayout sets[2];
   VkDescriptorPoolCreateInfo pi;
   VkDescriptorPoolSize size;
   VkSamplerCreateInfo si;

   memset(&b, 0, sizeof(b));
   b.descriptorCount = 1;
   b.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   b.stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;
   memset(&li, 0, sizeof(li));
   li.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
   /* the texture is in the shaders' set 1: set 0 is Direct3D's */
   if (qvkCreateDescriptorSetLayout(vk.dev, &li, NULL, &vk.set_none) != VK_SUCCESS)
      return 0;
   li.bindingCount = 1;
   li.pBindings    = &b;
   if (qvkCreateDescriptorSetLayout(vk.dev, &li, NULL, &vk.set_tex) != VK_SUCCESS)
      return 0;
   sets[0]         = vk.set_none;
   sets[1]         = vk.set_tex;
   push.stageFlags = VK_PUSHED;
   push.offset     = 0;
   push.size       = sizeof(vhw_pass_t);
   memset(&pl, 0, sizeof(pl));
   pl.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
   pl.setLayoutCount         = 2;
   pl.pSetLayouts            = sets;
   pl.pushConstantRangeCount = 1;
   pl.pPushConstantRanges    = &push;
   if (qvkCreatePipelineLayout(vk.dev, &pl, NULL, &vk.layout) != VK_SUCCESS)
      return 0;
   size.type            = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   size.descriptorCount = VHW_PASSES + VK_SLOTS;
   memset(&pi, 0, sizeof(pi));
   pi.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
   pi.maxSets       = VHW_PASSES + VK_SLOTS;
   pi.poolSizeCount = 1;
   pi.pPoolSizes    = &size;
   if (qvkCreateDescriptorPool(vk.dev, &pi, NULL, &vk.desc_pool) != VK_SUCCESS)
      return 0;
   memset(&si, 0, sizeof(si));
   si.sType        = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
   si.magFilter    = VK_FILTER_LINEAR;
   si.minFilter    = VK_FILTER_LINEAR;
   si.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_NEAREST;
   si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   return qvkCreateSampler(vk.dev, &si, NULL, &vk.sampler) == VK_SUCCESS;
}

static int vk_slot_make(vk_slot_t *s)
{
   VkFenceCreateInfo fi;
   VkCommandPoolCreateInfo pi;
   VkCommandBufferAllocateInfo ai;
   memset(&fi, 0, sizeof(fi));
   fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
   if (qvkCreateFence(vk.dev, &fi, NULL, &s->fence) != VK_SUCCESS)
      return 0;
   memset(&pi, 0, sizeof(pi));
   pi.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
   pi.flags            = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
   pi.queueFamilyIndex = vk.iface->queue_index;
   if (qvkCreateCommandPool(vk.dev, &pi, NULL, &s->pool) != VK_SUCCESS)
      return 0;
   memset(&ai, 0, sizeof(ai));
   ai.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
   ai.commandPool        = s->pool;
   ai.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
   ai.commandBufferCount = 1;
   if (qvkAllocateCommandBuffers(vk.dev, &ai, &s->cmd) != VK_SUCCESS)
      return 0;
   return !vhw_hdr || vk_set_alloc(&s->scene_set);
}

static int vk_init(void)
{
   static const VkFormat depth_formats[3] =
      { VK_FORMAT_D32_SFLOAT, VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D16_UNORM };
   const struct retro_hw_render_interface_vulkan *iface = NULL;
   VkFormatProperties fp;
   uint32_t mask;
   int i;

   memset(&vk, 0, sizeof(vk));
   if (!vhw_environ(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &iface) || !iface
         || iface->interface_type != RETRO_HW_RENDER_INTERFACE_VULKAN
         || iface->interface_version < 5)
      return 0;
#define VKF(name) \
   q##name = (PFN_##name)iface->get_device_proc_addr(iface->device, #name); \
   if (!q##name) \
      return 0;
   VKF_LIST
#undef VKF
   qvkGetPhysicalDeviceMemoryProperties = (PFN_vkGetPhysicalDeviceMemoryProperties)
      iface->get_instance_proc_addr(iface->instance, "vkGetPhysicalDeviceMemoryProperties");
   qvkGetPhysicalDeviceFormatProperties = (PFN_vkGetPhysicalDeviceFormatProperties)
      iface->get_instance_proc_addr(iface->instance, "vkGetPhysicalDeviceFormatProperties");
   if (!qvkGetPhysicalDeviceMemoryProperties || !qvkGetPhysicalDeviceFormatProperties)
      return 0;
   vk.iface = iface;
   vk.dev   = iface->device;
   qvkGetPhysicalDeviceMemoryProperties(iface->gpu, &vk.mem_props);
   for (i = 0; i < 3 && !vk.depth_format; i++)
   {
      qvkGetPhysicalDeviceFormatProperties(iface->gpu, depth_formats[i], &fp);
      if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
            && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
         vk.depth_format = depth_formats[i];
   }

   if (!vk_layouts()
         || !vk_pass(&vk.scene_pass, VK_SCENE_FORMAT, VK_FORMAT_UNDEFINED, 1)
         || !vk_pass(&vk.motion_pass, VK_FORMAT_R16G16_SFLOAT, vk.depth_format, 1)
         || !vk_pipeline(VK_PIPE_GLOW, spirv_line_vert, sizeof(spirv_line_vert),
            spirv_line_frag, sizeof(spirv_line_frag))
         || !vk_pipeline(VK_PIPE_LINE, spirv_line_vert, sizeof(spirv_line_vert),
            spirv_line_frag, sizeof(spirv_line_frag))
         || !vk_pipeline(VK_PIPE_MOTION, spirv_motion_vert, sizeof(spirv_motion_vert),
            spirv_motion_frag, sizeof(spirv_motion_frag)))
      return 0;
   if (vhw_hdr && (!vk_pass(&vk.encode_pass, VK_HDR_FORMAT, VK_FORMAT_UNDEFINED, 0)
            || !vk_pipeline(VK_PIPE_ENCODE, spirv_screen_vert, sizeof(spirv_screen_vert),
               spirv_encode_frag, sizeof(spirv_encode_frag))))
      return 0;

   if (!vk_buf_make(&vk.ib, VHW_QUADS_PER_DRAW * 6 * sizeof(unsigned short),
            VK_BUFFER_USAGE_INDEX_BUFFER_BIT)
         || !vk_buf_make(&vk.dot_pixels, VHW_PASSES * VHW_DOT_SIZE * VHW_DOT_SIZE,
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT))
      return 0;
   vhw_fill_indices((unsigned short *)vk.ib.map);
   for (i = 0; i < VHW_PASSES; i++)
   {
      memcpy((char *)vk.dot_pixels.map + i * VHW_DOT_SIZE * VHW_DOT_SIZE, vhw_dot[i],
            VHW_DOT_SIZE * VHW_DOT_SIZE);
      if (!vk_img_make(&vk.dot[i], VK_FORMAT_R8_UNORM, VHW_DOT_SIZE, VHW_DOT_SIZE,
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
            || !vk_set_alloc(&vk.dot_set[i]))
         return 0;
      vk_set_image(vk.dot_set[i], vk.dot[i].view);
   }

   /* one more than the frontend has sync indices: the one whose image it
    * holds is never the one drawn into */
   mask      = iface->get_sync_index_mask(iface->handle);
   vk.nslots = 1;
   for (i = 0; i < 32; i++)
      if (mask & (1u << i))
         vk.nslots++;
   if (vk.nslots < 3)
      vk.nslots = 3;
   if (vk.nslots > VK_SLOTS)
      vk.nslots = VK_SLOTS;
   for (i = 0; i < (int)vk.nslots; i++)
      if (!vk_slot_make(&vk.slot[i]))
         return 0;
   vhw_log("vecx: Vulkan renderer, %u frame slots\n", vk.nslots);
   return 1;
}

static void vk_target_free(vk_slot_t *s)
{
   if (s->fb)        qvkDestroyFramebuffer(vk.dev, s->fb, NULL);
   if (s->out_fb)    qvkDestroyFramebuffer(vk.dev, s->out_fb, NULL);
   if (s->motion_fb) qvkDestroyFramebuffer(vk.dev, s->motion_fb, NULL);
   s->fb = s->out_fb = s->motion_fb = VK_NULL_HANDLE;
   vk_img_free(&s->color);
   vk_img_free(&s->out);
   vk_img_free(&s->motion);
   vk_img_free(&s->depth);
   s->w = s->h = 0;
}

static void vk_deinit(void)
{
   int i;
   if (!vk.dev)
      return;
   /* teardown is the one place the GPU is waited for */
   vk.iface->lock_queue(vk.iface->handle);
   qvkDeviceWaitIdle(vk.dev);
   vk.iface->unlock_queue(vk.iface->handle);
   for (i = 0; i < VK_SLOTS; i++)
   {
      vk_slot_t *s = &vk.slot[i];
      vk_target_free(s);
      vk_buf_free(&s->vb);
      if (s->pool)  qvkDestroyCommandPool(vk.dev, s->pool, NULL);
      if (s->fence) qvkDestroyFence(vk.dev, s->fence, NULL);
   }
   for (i = 0; i < VHW_PASSES; i++)
      vk_img_free(&vk.dot[i]);
   vk_buf_free(&vk.dot_pixels);
   vk_buf_free(&vk.ib);
   for (i = 0; i < VK_PIPES; i++)
      if (vk.pipe[i]) qvkDestroyPipeline(vk.dev, vk.pipe[i], NULL);
   if (vk.sampler)     qvkDestroySampler(vk.dev, vk.sampler, NULL);
   if (vk.desc_pool)   qvkDestroyDescriptorPool(vk.dev, vk.desc_pool, NULL);
   if (vk.layout)      qvkDestroyPipelineLayout(vk.dev, vk.layout, NULL);
   if (vk.set_none)    qvkDestroyDescriptorSetLayout(vk.dev, vk.set_none, NULL);
   if (vk.set_tex)     qvkDestroyDescriptorSetLayout(vk.dev, vk.set_tex, NULL);
   if (vk.scene_pass)  qvkDestroyRenderPass(vk.dev, vk.scene_pass, NULL);
   if (vk.motion_pass) qvkDestroyRenderPass(vk.dev, vk.motion_pass, NULL);
   if (vk.encode_pass) qvkDestroyRenderPass(vk.dev, vk.encode_pass, NULL);
   memset(&vk, 0, sizeof(vk));
}

/* --- the frame ---------------------------------------------------------- */

static int vk_framebuffer(VkFramebuffer *fb, VkRenderPass pass, VkImageView color, VkImageView depth,
      unsigned w, unsigned h)
{
   VkFramebufferCreateInfo fi;
   VkImageView views[2];
   views[0] = color;
   views[1] = depth;
   memset(&fi, 0, sizeof(fi));
   fi.sType           = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
   fi.renderPass      = pass;
   fi.attachmentCount = depth ? 2 : 1;
   fi.pAttachments    = views;
   fi.width           = w;
   fi.height          = h;
   fi.layers          = 1;
   return qvkCreateFramebuffer(vk.dev, &fi, NULL, fb) == VK_SUCCESS;
}

/* the frame's size changed: an event */
static int vk_target_make(vk_slot_t *s, unsigned w, unsigned h)
{
   const VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
      | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
   const vk_img_t *shown = vhw_hdr ? &s->out : &s->color;

   vk_target_free(s);
   if (!vk_img_make(&s->color, VK_SCENE_FORMAT, w, h, usage, VK_IMAGE_ASPECT_COLOR_BIT)
         || !vk_framebuffer(&s->fb, vk.scene_pass, s->color.view, VK_NULL_HANDLE, w, h))
      return 0;
   if (vhw_hdr)
   {
      if (!vk_img_make(&s->out, VK_HDR_FORMAT, w, h, usage, VK_IMAGE_ASPECT_COLOR_BIT)
            || !vk_framebuffer(&s->out_fb, vk.encode_pass, s->out.view, VK_NULL_HANDLE, w, h))
         return 0;
      vk_set_image(s->scene_set, s->color.view);
   }
   memset(&s->shown, 0, sizeof(s->shown));
   s->shown.image_view                = shown->view;
   s->shown.image_layout              = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   s->shown.create_info.sType         = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
   s->shown.create_info.image         = shown->image;
   s->shown.create_info.viewType      = VK_IMAGE_VIEW_TYPE_2D;
   s->shown.create_info.format        = vhw_hdr ? VK_HDR_FORMAT : VK_FORMAT_R8G8B8A8_UNORM;
   s->shown.create_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
   s->shown.create_info.subresourceRange.levelCount = 1;
   s->shown.create_info.subresourceRange.layerCount = 1;
   s->shown.create_info.components.r  = VK_COMPONENT_SWIZZLE_R;
   s->shown.create_info.components.g  = VK_COMPONENT_SWIZZLE_G;
   s->shown.create_info.components.b  = VK_COMPONENT_SWIZZLE_B;
   s->shown.create_info.components.a  = VK_COMPONENT_SWIZZLE_A;
   s->w = w;
   s->h = h;
   return 1;
}

static vhw_vertex_t *vk_frame_begin(unsigned width, unsigned height, unsigned quads)
{
   unsigned next = (vk.cur + 1) % vk.nslots;
   vk_slot_t *s  = &vk.slot[next];
   unsigned i;

   for (i = 0; i < vk.nslots; i++)
   {
      vk_slot_t *t = &vk.slot[i];
      if (!t->flying || qvkGetFenceStatus(vk.dev, t->fence) != VK_SUCCESS)
         continue;
      t->flying = 0;
      if (t->frame > vk.finished)
         vk.finished = t->frame;
   }
   /* the slots go round in turn: this one's frame is the oldest */
   if (s->frame && (s->flying || s->frame >= vk.finished))
      return NULL;
   if (quads > s->cap)
   {
      vk_buf_free(&s->vb);
      s->cap = 0;
      quads += quads / 2 + 1024;
      if (!vk_buf_make(&s->vb, (VkDeviceSize)quads * 4 * sizeof(vhw_vertex_t),
               VK_BUFFER_USAGE_VERTEX_BUFFER_BIT))
      {
         vk_buf_free(&s->vb);
         return NULL;
      }
      s->cap = quads;
   }
   if ((s->w != width || s->h != height) && !vk_target_make(s, width, height))
   {
      vk_target_free(s);
      return NULL;
   }
   vk.cur = next;
   return (vhw_vertex_t *)s->vb.map;
}

static void vk_dot_barrier(VkCommandBuffer cmd, VkImageLayout from, VkImageLayout to,
      VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags sstage, VkPipelineStageFlags dstage)
{
   VkImageMemoryBarrier b[VHW_PASSES];
   int i;
   memset(b, 0, sizeof(b));
   for (i = 0; i < VHW_PASSES; i++)
   {
      b[i].sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      b[i].srcAccessMask       = src;
      b[i].dstAccessMask       = dst;
      b[i].oldLayout           = from;
      b[i].newLayout           = to;
      b[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b[i].image               = vk.dot[i].image;
      b[i].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      b[i].subresourceRange.levelCount = 1;
      b[i].subresourceRange.layerCount = 1;
   }
   qvkCmdPipelineBarrier(cmd, sstage, dstage, 0, 0, NULL, 0, NULL, VHW_PASSES, b);
}

/* the dots' pixels, with the first frame */
static void vk_send_dots(VkCommandBuffer cmd)
{
   int i;
   vk_dot_barrier(cmd, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
         0, VK_ACCESS_TRANSFER_WRITE_BIT,
         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
   for (i = 0; i < VHW_PASSES; i++)
   {
      VkBufferImageCopy r;
      memset(&r, 0, sizeof(r));
      r.bufferOffset                = (VkDeviceSize)(i * VHW_DOT_SIZE * VHW_DOT_SIZE);
      r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      r.imageSubresource.layerCount = 1;
      r.imageExtent.width           = VHW_DOT_SIZE;
      r.imageExtent.height          = VHW_DOT_SIZE;
      r.imageExtent.depth           = 1;
      qvkCmdCopyBufferToImage(cmd, vk.dot_pixels.buf, vk.dot[i].image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
   }
   vk_dot_barrier(cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
   vk.dots_sent = 1;
}

static void vk_quads(VkCommandBuffer cmd, unsigned count)
{
   unsigned at;
   for (at = 0; at < count; at += VHW_QUADS_PER_DRAW)
   {
      unsigned n = count - at;
      if (n > VHW_QUADS_PER_DRAW)
         n = VHW_QUADS_PER_DRAW;
      qvkCmdDrawIndexed(cmd, n * 6, 1, 0, (int32_t)(at * 4), 0);
   }
}

static void vk_push(VkCommandBuffer cmd, const vhw_pass_t *p)
{
   /* clip space +y goes down here */
   vhw_pass_t q  = *p;
   q.xform[1]    = -q.xform[1];
   q.xform[3]    = -q.xform[3];
   q.width[1]    = -q.width[1];
   qvkCmdPushConstants(cmd, vk.layout, VK_PUSHED, 0, sizeof(q), &q);
}

static void vk_begin_pass(VkCommandBuffer cmd, VkRenderPass pass, VkFramebuffer fb,
      const vhw_frame_t *f, const VkClearValue *clear, unsigned clears)
{
   VkRenderPassBeginInfo rp;
   memset(&rp, 0, sizeof(rp));
   rp.sType                    = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
   rp.renderPass               = pass;
   rp.framebuffer              = fb;
   rp.renderArea.extent.width  = f->width;
   rp.renderArea.extent.height = f->height;
   rp.clearValueCount          = clears;
   rp.pClearValues             = clear;
   qvkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
}

/* the lines again, as depth and as how far each has moved */
static void vk_draw_motion(vk_slot_t *s, const vhw_frame_t *f)
{
   VkClearValue clear[2];
   int i;
   if (!s->motion_fb)
   {
      const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
      if (!vk_img_make(&s->motion, VK_FORMAT_R16G16_SFLOAT, f->width, f->height,
               usage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT)
            || !vk_img_make(&s->depth, vk.depth_format, f->width, f->height,
               usage | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT)
            || !vk_framebuffer(&s->motion_fb, vk.motion_pass, s->motion.view, s->depth.view,
               f->width, f->height))
      {
         vk_img_free(&s->motion);
         vk_img_free(&s->depth);
         s->motion_fb = VK_NULL_HANDLE;
         return;
      }
   }
   memset(clear, 0, sizeof(clear));
   clear[1].depthStencil.depth = 1.0f;
   vk_begin_pass(s->cmd, vk.motion_pass, s->motion_fb, f, clear, 2);
   qvkCmdBindPipeline(s->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.pipe[VK_PIPE_MOTION]);
   for (i = f->glow ? VHW_GLOW : VHW_LINE; i < VHW_PASSES; i++)
   {
      vk_push(s->cmd, &f->pass[i]);
      vk_quads(s->cmd, f->num_quads);
   }
   qvkCmdEndRenderPass(s->cmd);

   memset(&vk.inputs, 0, sizeof(vk.inputs));
   vk.inputs.flags                 = f->upscale_reset ? RETRO_HW_UPSCALER_RESET : 0;
   vk.inputs.motion_vectors.image  = (uint64_t)s->motion.image;
   vk.inputs.motion_vectors.view   = (uint64_t)s->motion.view;
   vk.inputs.motion_vectors.format = VK_FORMAT_R16G16_SFLOAT;
   vk.inputs.motion_vectors.state  = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   vk.inputs.motion_vectors.width  = f->width;
   vk.inputs.motion_vectors.height = f->height;
   vk.inputs.depth                 = vk.inputs.motion_vectors;
   vk.inputs.depth.image           = (uint64_t)s->depth.image;
   vk.inputs.depth.view            = (uint64_t)s->depth.view;
   vk.inputs.depth.format          = vk.depth_format;
   vk.inputs.jitter_x              = f->jitter_x;
   vk.inputs.jitter_y              = f->jitter_y;
   vk.inputs.mv_scale_x            = 1.0f;
   vk.inputs.mv_scale_y            = 1.0f;
   vhw_upscaler->set_inputs(vhw_upscaler->handle, &vk.inputs);
}

static void vk_frame_end(const vhw_frame_t *f)
{
   vk_slot_t *s = &vk.slot[vk.cur];
   VkCommandBuffer cmd = s->cmd;
   VkCommandBufferBeginInfo bi;
   VkClearValue clear;
   VkViewport vp;
   VkRect2D sc;
   VkDeviceSize zero = 0;
   VkSubmitInfo si;
   int i;

   qvkResetCommandPool(vk.dev, s->pool, 0);
   memset(&bi, 0, sizeof(bi));
   bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
   bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
   qvkBeginCommandBuffer(cmd, &bi);
   if (!vk.dots_sent)
      vk_send_dots(cmd);

   vp.x             = 0.0f;
   vp.y             = 0.0f;
   vp.width         = (float)f->width;
   vp.height        = (float)f->height;
   vp.minDepth      = 0.0f;
   vp.maxDepth      = 1.0f;
   sc.offset.x      = 0;
   sc.offset.y      = 0;
   sc.extent.width  = f->width;
   sc.extent.height = f->height;
   qvkCmdSetViewport(cmd, 0, 1, &vp);
   qvkCmdSetScissor(cmd, 0, 1, &sc);
   qvkCmdBindVertexBuffers(cmd, 0, 1, &s->vb.buf, &zero);
   qvkCmdBindIndexBuffer(cmd, vk.ib.buf, 0, VK_INDEX_TYPE_UINT16);

   memset(&clear, 0, sizeof(clear));
   clear.color.float32[3] = f->clear_alpha;
   vk_begin_pass(cmd, vk.scene_pass, s->fb, f, &clear, 1);
   for (i = f->glow ? VHW_GLOW : VHW_LINE; i < VHW_PASSES; i++)
   {
      qvkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.pipe[i]);
      qvkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.layout, 1, 1,
            &vk.dot_set[i], 0, NULL);
      vk_push(cmd, &f->pass[i]);
      vk_quads(cmd, f->num_quads);
   }
   qvkCmdEndRenderPass(cmd);

   if (f->upscale && vhw_upscaler)
      vk_draw_motion(s, f);
   if (vhw_hdr)
   {
      /* the frame as HDR10, from what was drawn */
      vk_begin_pass(cmd, vk.encode_pass, s->out_fb, f, NULL, 0);
      qvkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.pipe[VK_PIPE_ENCODE]);
      qvkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.layout, 1, 1,
            &s->scene_set, 0, NULL);
      qvkCmdPushConstants(cmd, vk.layout, VK_PUSHED, 0, sizeof(f->grade), f->grade);
      qvkCmdDraw(cmd, 3, 1, 0, 0);
      qvkCmdEndRenderPass(cmd);
   }
   qvkEndCommandBuffer(cmd);

   memset(&si, 0, sizeof(si));
   si.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
   si.commandBufferCount = 1;
   si.pCommandBuffers    = &cmd;
   qvkResetFences(vk.dev, 1, &s->fence);
   vk.iface->set_image(vk.iface->handle, &s->shown, 0, NULL, VK_QUEUE_FAMILY_IGNORED);
   vk.iface->lock_queue(vk.iface->handle);
   if (qvkQueueSubmit(vk.iface->queue, 1, &si, s->fence) == VK_SUCCESS)
   {
      s->flying = 1;
      s->frame  = ++vk.frame;
   }
   vk.iface->unlock_queue(vk.iface->handle);
}

const vhw_backend_t vhw_backend_vk =
{
   "Vulkan", 1, 1, vk_init, vk_deinit, vk_frame_begin, vk_frame_end
};

#endif /* HAVE_HW_VULKAN */
