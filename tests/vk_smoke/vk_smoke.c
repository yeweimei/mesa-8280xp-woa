#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "shaders_spv.h"

#define W 64
#define H 64

#define VK_FUNCS(X) \
   X(vkCreateInstance) X(vkDestroyInstance) \
   X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
   X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceQueueFamilyProperties) \
   X(vkEnumerateDeviceExtensionProperties) X(vkGetPhysicalDeviceMemoryProperties) \
   X(vkCreateDevice) X(vkDestroyDevice) X(vkGetDeviceQueue) \
   X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) \
   X(vkCreateImageView) X(vkDestroyImageView) \
   X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) \
   X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) X(vkBindImageMemory) \
   X(vkMapMemory) X(vkUnmapMemory) \
   X(vkCreateShaderModule) X(vkDestroyShaderModule) \
   X(vkCreateRenderPass) X(vkDestroyRenderPass) \
   X(vkCreateFramebuffer) X(vkDestroyFramebuffer) \
   X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
   X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkDestroyPipeline) \
   X(vkCreateCommandPool) X(vkDestroyCommandPool) \
   X(vkAllocateCommandBuffers) X(vkFreeCommandBuffers) \
   X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
   X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindPipeline) \
   X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdDraw) X(vkCmdDispatch) \
   X(vkCmdCopyImageToBuffer) X(vkCmdBindDescriptorSets) \
   X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkQueueSubmit) \
   X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
   X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
   X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkDeviceWaitIdle)

static PFN_vkGetInstanceProcAddr p_vkGetInstanceProcAddr;
#define DECL(name) static PFN_##name p_##name;
VK_FUNCS(DECL)
static VkInstance g_inst;
static VkPhysicalDevice g_phys;
static VkDevice g_dev;
static VkQueue g_queue;
static uint32_t g_qf;

#define CHECK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) { \
   printf("[FAIL] %s -> VkResult %d\n", #x, (int)_r); return 1; } } while (0)

static int load_funcs(VkInstance inst)
{
#define LOAD(name) p_##name = (PFN_##name)p_vkGetInstanceProcAddr(inst, #name); \
   if (!p_##name) { printf("[FAIL] missing entrypoint %s\n", #name); return 0; }
   VK_FUNCS(LOAD)
#undef LOAD
   return 1;
}

static uint32_t find_mem_type(uint32_t type_bits, VkMemoryPropertyFlags props)
{
   VkPhysicalDeviceMemoryProperties mp;
   p_vkGetPhysicalDeviceMemoryProperties(g_phys, &mp);
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
      if ((type_bits & (1u << i)) &&
          (mp.memoryTypes[i].propertyFlags & props) == props)
         return i;
   }
   return UINT32_MAX;
}

static int has_ext(const VkExtensionProperties *exts, uint32_t n, const char *name)
{
   for (uint32_t i = 0; i < n; i++)
      if (!strcmp(exts[i].extensionName, name)) return 1;
   return 0;
}

static VkShaderModule make_shader(const uint32_t *code, uint32_t len)
{
   VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
   ci.codeSize = (size_t)len * 4;
   ci.pCode = code;
   VkShaderModule m = VK_NULL_HANDLE;
   VkResult r = p_vkCreateShaderModule(g_dev, &ci, NULL, &m);
   if (r != VK_SUCCESS) { printf("[FAIL] vkCreateShaderModule -> %d\n", (int)r); return VK_NULL_HANDLE; }
   return m;
}

static VkResult submit_cmd(VkCommandBuffer cmd)
{
   VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence;
   VkResult r = p_vkCreateFence(g_dev, &fci, NULL, &fence);
   if (r != VK_SUCCESS) return r;
   VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
   si.commandBufferCount = 1;
   si.pCommandBuffers = &cmd;
   r = p_vkQueueSubmit(g_queue, 1, &si, fence);
   if (r == VK_SUCCESS)
      r = p_vkWaitForFences(g_dev, 1, &fence, VK_TRUE, 5000000000ull);
   p_vkDestroyFence(g_dev, fence, NULL);
   return r;
}

static int test_render(void)
{
   const VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
   VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
   ici.imageType = VK_IMAGE_TYPE_2D;
   ici.format = fmt;
   ici.extent = (VkExtent3D){W, H, 1};
   ici.mipLevels = 1; ici.arrayLayers = 1;
   ici.samples = VK_SAMPLE_COUNT_1_BIT;
   ici.tiling = VK_IMAGE_TILING_OPTIMAL;
   ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
   ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   VkImage img; CHECK(p_vkCreateImage(g_dev, &ici, NULL, &img));
   VkMemoryRequirements mr; p_vkGetImageMemoryRequirements(g_dev, img, &mr);
   VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
   mai.allocationSize = mr.size;
   mai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   if (mai.memoryTypeIndex == UINT32_MAX) { printf("[FAIL] no device-local mem type for image\n"); return 1; }
   VkDeviceMemory imem; CHECK(p_vkAllocateMemory(g_dev, &mai, NULL, &imem));
   CHECK(p_vkBindImageMemory(g_dev, img, imem, 0));

   VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
   ivci.image = img; ivci.viewType = VK_IMAGE_VIEW_TYPE_2D; ivci.format = fmt;
   ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
   ivci.subresourceRange.levelCount = 1; ivci.subresourceRange.layerCount = 1;
   VkImageView view; CHECK(p_vkCreateImageView(g_dev, &ivci, NULL, &view));

   VkAttachmentDescription att = {0};
   att.format = fmt; att.samples = VK_SAMPLE_COUNT_1_BIT;
   att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
   att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
   att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   VkSubpassDescription sub = {0};
   sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
   sub.colorAttachmentCount = 1; sub.pColorAttachments = &ref;
   VkSubpassDependency deps[2] = {
      {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0},
      {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
       VK_ACCESS_TRANSFER_READ_BIT, 0},
   };
   VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
   rpci.attachmentCount = 1; rpci.pAttachments = &att;
   rpci.subpassCount = 1; rpci.pSubpasses = &sub;
   rpci.dependencyCount = 2; rpci.pDependencies = deps;
   VkRenderPass rp; CHECK(p_vkCreateRenderPass(g_dev, &rpci, NULL, &rp));

   VkFramebufferCreateInfo fbci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
   fbci.renderPass = rp; fbci.attachmentCount = 1; fbci.pAttachments = &view;
   fbci.width = W; fbci.height = H; fbci.layers = 1;
   VkFramebuffer fb; CHECK(p_vkCreateFramebuffer(g_dev, &fbci, NULL, &fb));

   VkShaderModule vs = make_shader(tri_vert_spv, tri_vert_spv_len);
   VkShaderModule fs = make_shader(tri_frag_spv, tri_frag_spv_len);
   if (!vs || !fs) return 1;
   VkPipelineShaderStageCreateInfo st[2] = {
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL},
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL},
   };
   VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
   ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
   VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
   vps.viewportCount = 1; vps.scissorCount = 1;
   VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
   rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE;
   rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rs.lineWidth = 1.0f;
   VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
   ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
   VkPipelineColorBlendAttachmentState cba = {0};
   cba.colorWriteMask = 0xf;
   VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
   cb.attachmentCount = 1; cb.pAttachments = &cba;
   VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
   VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
   ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
   VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
   VkPipelineLayout pl; CHECK(p_vkCreatePipelineLayout(g_dev, &plci, NULL, &pl));
   VkGraphicsPipelineCreateInfo gpci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
   gpci.stageCount = 2; gpci.pStages = st;
   gpci.pVertexInputState = &vi; gpci.pInputAssemblyState = &ia;
   gpci.pViewportState = &vps; gpci.pRasterizationState = &rs;
   gpci.pMultisampleState = &ms; gpci.pColorBlendState = &cb;
   gpci.pDynamicState = &ds; gpci.layout = pl; gpci.renderPass = rp;
   VkPipeline pipe; CHECK(p_vkCreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));

   const uint32_t buf_size = W * H * 4;
   VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
   bci.size = buf_size; bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   VkBuffer staging; CHECK(p_vkCreateBuffer(g_dev, &bci, NULL, &staging));
   VkMemoryRequirements smr; p_vkGetBufferMemoryRequirements(g_dev, staging, &smr);
   VkMemoryAllocateInfo smai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
   smai.allocationSize = smr.size;
   smai.memoryTypeIndex = find_mem_type(smr.memoryTypeBits,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   if (smai.memoryTypeIndex == UINT32_MAX) { printf("[FAIL] no host coherent mem\n"); return 1; }
   VkDeviceMemory smem; CHECK(p_vkAllocateMemory(g_dev, &smai, NULL, &smem));
   CHECK(p_vkBindBufferMemory(g_dev, staging, smem, 0));

   VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
   cpci.queueFamilyIndex = g_qf; cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
   VkCommandPool pool; CHECK(p_vkCreateCommandPool(g_dev, &cpci, NULL, &pool));
   VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
   cbai.commandPool = pool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
   cbai.commandBufferCount = 1;
   VkCommandBuffer cmd; CHECK(p_vkAllocateCommandBuffers(g_dev, &cbai, &cmd));

   VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
   CHECK(p_vkBeginCommandBuffer(cmd, &bi));
   VkClearValue clear; clear.color.float32[0] = 0.0f; clear.color.float32[1] = 0.0f;
   clear.color.float32[2] = 1.0f; clear.color.float32[3] = 1.0f;
   VkRenderPassBeginInfo rpbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
   rpbi.renderPass = rp; rpbi.framebuffer = fb;
   rpbi.renderArea.extent = (VkExtent2D){W, H};
   rpbi.clearValueCount = 1; rpbi.pClearValues = &clear;
   p_vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
   p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
   VkViewport vp = {0, 0, (float)W, (float)H, 0.0f, 1.0f};
   VkRect2D sc = {{0, 0}, {W, H}};
   p_vkCmdSetViewport(cmd, 0, 1, &vp);
   p_vkCmdSetScissor(cmd, 0, 1, &sc);
   p_vkCmdDraw(cmd, 3, 1, 0, 0);
   p_vkCmdEndRenderPass(cmd);
   VkBufferImageCopy region = {0};
   region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
   region.imageSubresource.layerCount = 1;
   region.imageExtent = (VkExtent3D){W, H, 1};
   p_vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            staging, 1, &region);
   CHECK(p_vkEndCommandBuffer(cmd));
   CHECK(submit_cmd(cmd));

   unsigned char *px = NULL;
   CHECK(p_vkMapMemory(g_dev, smem, 0, buf_size, 0, (void **)&px));
   unsigned char *c = px + ((H/2) * W + W/2) * 4;
   unsigned char *k = px + (2 * W + 2) * 4;
   printf("render center pixel = (%u,%u,%u,%u)\n", c[0], c[1], c[2], c[3]);
   printf("render corner pixel = (%u,%u,%u,%u)\n", k[0], k[1], k[2], k[3]);
   int ok = (c[0] > 200 && c[1] < 50 && c[2] < 50 &&
             k[0] < 50 && k[1] < 50 && k[2] > 200);
   p_vkUnmapMemory(g_dev, smem);
   printf("%s: offscreen triangle render\n", ok ? "[PASS]" : "[FAIL]");

   p_vkDestroyCommandPool(g_dev, pool, NULL);
   p_vkDestroyBuffer(g_dev, staging, NULL);
   p_vkFreeMemory(g_dev, smem, NULL);
   p_vkDestroyPipeline(g_dev, pipe, NULL);
   p_vkDestroyPipelineLayout(g_dev, pl, NULL);
   p_vkDestroyShaderModule(g_dev, vs, NULL);
   p_vkDestroyShaderModule(g_dev, fs, NULL);
   p_vkDestroyFramebuffer(g_dev, fb, NULL);
   p_vkDestroyRenderPass(g_dev, rp, NULL);
   p_vkDestroyImageView(g_dev, view, NULL);
   p_vkDestroyImage(g_dev, img, NULL);
   p_vkFreeMemory(g_dev, imem, NULL);
   return ok ? 0 : 1;
}

static int test_compute(void)
{
   VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
   bci.size = 4;
   bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
   VkBuffer buf; CHECK(p_vkCreateBuffer(g_dev, &bci, NULL, &buf));
   VkMemoryRequirements mr; p_vkGetBufferMemoryRequirements(g_dev, buf, &mr);
   VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
   mai.allocationSize = mr.size;
   mai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   if (mai.memoryTypeIndex == UINT32_MAX) { printf("[FAIL] no host coherent mem for compute\n"); return 1; }
   VkDeviceMemory mem; CHECK(p_vkAllocateMemory(g_dev, &mai, NULL, &mem));
   CHECK(p_vkBindBufferMemory(g_dev, buf, mem, 0));
   uint32_t *ptr = NULL;
   CHECK(p_vkMapMemory(g_dev, mem, 0, 4, 0, (void **)&ptr));
   *ptr = 0;

   VkDescriptorSetLayoutBinding b = {0};
   b.binding = 0; b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
   b.descriptorCount = 1; b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
   VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
   dslci.bindingCount = 1; dslci.pBindings = &b;
   VkDescriptorSetLayout dsl; CHECK(p_vkCreateDescriptorSetLayout(g_dev, &dslci, NULL, &dsl));
   VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
   plci.setLayoutCount = 1; plci.pSetLayouts = &dsl;
   VkPipelineLayout pl; CHECK(p_vkCreatePipelineLayout(g_dev, &plci, NULL, &pl));
   VkDescriptorPoolSize psz = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
   VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
   dpci.maxSets = 1; dpci.poolSizeCount = 1; dpci.pPoolSizes = &psz;
   VkDescriptorPool dp; CHECK(p_vkCreateDescriptorPool(g_dev, &dpci, NULL, &dp));
   VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
   dsai.descriptorPool = dp; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &dsl;
   VkDescriptorSet ds; CHECK(p_vkAllocateDescriptorSets(g_dev, &dsai, &ds));
   VkDescriptorBufferInfo dbi = {buf, 0, 4};
   VkWriteDescriptorSet wds = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
   wds.dstSet = ds; wds.dstBinding = 0; wds.descriptorCount = 1;
   wds.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
   wds.pBufferInfo = &dbi;
   p_vkUpdateDescriptorSets(g_dev, 1, &wds, 0, NULL);

   VkShaderModule cs = make_shader(comp_spv, comp_spv_len);
   if (!cs) return 1;
   VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
   cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
   cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
   cpci.stage.module = cs; cpci.stage.pName = "main";
   cpci.layout = pl;
   VkPipeline pipe; CHECK(p_vkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe));

   VkCommandPoolCreateInfo cpci2 = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
   cpci2.queueFamilyIndex = g_qf;
   VkCommandPool pool; CHECK(p_vkCreateCommandPool(g_dev, &cpci2, NULL, &pool));
   VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
   cbai.commandPool = pool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
   cbai.commandBufferCount = 1;
   VkCommandBuffer cmd; CHECK(p_vkAllocateCommandBuffers(g_dev, &cbai, &cmd));
   VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
   CHECK(p_vkBeginCommandBuffer(cmd, &bi));
   p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
   p_vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
   p_vkCmdDispatch(cmd, 1, 1, 1);
   CHECK(p_vkEndCommandBuffer(cmd));
   CHECK(submit_cmd(cmd));
   uint32_t out = *ptr;
   printf("compute out = 0x%08x (expect 0xdeadbeef)\n", out);
   int ok = (out == 0xdeadbeefu);
   printf("%s: compute shader dispatch\n", ok ? "[PASS]" : "[FAIL]");
   p_vkUnmapMemory(g_dev, mem);
   p_vkDestroyCommandPool(g_dev, pool, NULL);
   p_vkDestroyPipeline(g_dev, pipe, NULL);
   p_vkDestroyShaderModule(g_dev, cs, NULL);
   p_vkDestroyDescriptorPool(g_dev, dp, NULL);
   p_vkDestroyPipelineLayout(g_dev, pl, NULL);
   p_vkDestroyDescriptorSetLayout(g_dev, dsl, NULL);
   p_vkDestroyBuffer(g_dev, buf, NULL);
   p_vkFreeMemory(g_dev, mem, NULL);
   return ok ? 0 : 1;
}

int main(void)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   HMODULE mod = LoadLibraryW(L"vulkan-1.dll");
   if (!mod) { printf("[FAIL] LoadLibrary(vulkan-1.dll) err=%lu\n", (unsigned long)GetLastError()); return 1; }
   p_vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)GetProcAddress(mod, "vkGetInstanceProcAddr");
   if (!p_vkGetInstanceProcAddr) { printf("[FAIL] no vkGetInstanceProcAddr\n"); return 1; }

   typedef PFN_vkCreateInstance PFN_CreateInstance_t;
   PFN_CreateInstance_t createInstance =
      (PFN_CreateInstance_t)p_vkGetInstanceProcAddr(NULL, "vkCreateInstance");
   if (!createInstance) { printf("[FAIL] no vkCreateInstance\n"); return 1; }

   VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
   app.pApplicationName = "vk_smoke";
   app.applicationVersion = 1;
   app.pEngineName = "none";
   app.apiVersion = VK_API_VERSION_1_3;
   VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
   ici.pApplicationInfo = &app;
   if (createInstance(&ici, NULL, &g_inst) != VK_SUCCESS) {
      printf("[FAIL] vkCreateInstance\n"); return 1;
   }
   if (!load_funcs(g_inst)) return 1;

   uint32_t ndev = 0;
   CHECK(p_vkEnumeratePhysicalDevices(g_inst, &ndev, NULL));
   if (ndev == 0) { printf("[FAIL] no physical devices\n"); return 1; }
   VkPhysicalDevice devs[8];
   if (ndev > 8) ndev = 8;
   CHECK(p_vkEnumeratePhysicalDevices(g_inst, &ndev, devs));
   g_phys = VK_NULL_HANDLE;
   printf("physical devices:\n");
   for (uint32_t i = 0; i < ndev; i++) {
      VkPhysicalDeviceProperties pr;
      p_vkGetPhysicalDeviceProperties(devs[i], &pr);
      printf("  [%u] %s (api=%u.%u.%u driver=%u.%u.%u)\n", i, pr.deviceName,
             VK_API_VERSION_MAJOR(pr.apiVersion), VK_API_VERSION_MINOR(pr.apiVersion),
             VK_API_VERSION_PATCH(pr.apiVersion),
             VK_API_VERSION_MAJOR(pr.driverVersion), VK_API_VERSION_MINOR(pr.driverVersion),
             VK_API_VERSION_PATCH(pr.driverVersion));
      if (!g_phys && strstr(pr.deviceName, "Turnip")) g_phys = devs[i];
   }
   if (!g_phys) { printf("[FAIL] Turnip physical device not found\n"); return 1; }

   VkPhysicalDeviceProperties props;
   p_vkGetPhysicalDeviceProperties(g_phys, &props);
   printf("using: %s | api %u.%u.%u | driver 0x%x\n", props.deviceName,
          VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
          VK_API_VERSION_PATCH(props.apiVersion), props.driverVersion);

   uint32_t ext_count = 0;
   CHECK(p_vkEnumerateDeviceExtensionProperties(g_phys, NULL, &ext_count, NULL));
   VkExtensionProperties *exts = (VkExtensionProperties *)calloc(ext_count, sizeof(*exts));
   CHECK(p_vkEnumerateDeviceExtensionProperties(g_phys, NULL, &ext_count, exts));
   printf("device extensions: %u total\n", ext_count);
   const char *want[] = {
      "VK_KHR_swapchain", "VK_KHR_dynamic_rendering", "VK_KHR_synchronization2",
      "VK_KHR_timeline_semaphore", "VK_EXT_descriptor_indexing",
      "VK_KHR_buffer_device_address", "VK_KHR_maintenance5", "VK_KHR_maintenance6",
      "VK_EXT_mutable_descriptor_type", "VK_EXT_extended_dynamic_state",
      "VK_EXT_extended_dynamic_state2", "VK_EXT_extended_dynamic_state3",
      "VK_KHR_push_descriptor", "VK_KHR_imageless_framebuffer",
      "VK_KHR_separate_depth_stencil_layouts", "VK_EXT_host_query_reset",
      "VK_KHR_present_id", "VK_KHR_present_wait", "VK_EXT_full_screen_exclusive",
      "VK_EXT_calibrated_timestamps", "VK_KHR_external_memory_win32",
      "VK_EXT_external_memory_host", "VK_KHR_depth_stencil_resolve",
      "VK_KHR_multiview", "VK_KHR_shader_draw_parameters",
      "VK_KHR_8bit_storage", "VK_KHR_16bit_storage", "VK_KHR_storage_buffer_storage_class",
      "VK_KHR_variable_pointers", "VK_EXT_sampler_filter_minmax",
   };
   for (size_t i = 0; i < sizeof(want)/sizeof(want[0]); i++)
      printf("  %-42s : %s\n", want[i], has_ext(exts, ext_count, want[i]) ? "yes" : "no");
   free(exts);

   VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
   VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
   VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
   f2.pNext = &f12; f12.pNext = &f13;
   p_vkGetPhysicalDeviceFeatures2(g_phys, &f2);
   printf("features: samplerAnisotropy=%d depthClamp=%d fillModeNonSolid=%d wideLines=%d "
          "fragmentStoresAndAtomics=%d shaderStorageImageWriteWithoutFormat=%d\n",
          f2.features.samplerAnisotropy, f2.features.depthClamp,
          f2.features.fillModeNonSolid, f2.features.wideLines,
          f2.features.fragmentStoresAndAtomics,
          f2.features.shaderStorageImageWriteWithoutFormat);
   printf("vulkan12: timelineSemaphore=%d bufferDeviceAddress=%d descriptorIndexing=%d "
          "shaderSampledImageArrayNonUniformIndexing=%d\n",
          f12.timelineSemaphore, f12.bufferDeviceAddress, f12.descriptorIndexing,
          f12.shaderSampledImageArrayNonUniformIndexing);
   printf("vulkan13: dynamicRendering=%d synchronization2=%d maintenance4=%d\n",
          f13.dynamicRendering, f13.synchronization2, f13.maintenance4);

   uint32_t qf_count = 0;
   p_vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &qf_count, NULL);
   VkQueueFamilyProperties qfs[8];
   if (qf_count > 8) qf_count = 8;
   p_vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &qf_count, qfs);
   uint32_t qf = UINT32_MAX;
   for (uint32_t i = 0; i < qf_count; i++) {
      if ((qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
          (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) { qf = i; break; }
   }
   if (qf == UINT32_MAX) { printf("[FAIL] no graphics+compute queue\n"); return 1; }
   g_qf = qf;
   printf("queue families: %u, using family %u\n", qf_count, qf);

   float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
   qci.queueFamilyIndex = qf; qci.queueCount = 1; qci.pQueuePriorities = &prio;
   VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
   dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
   CHECK(p_vkCreateDevice(g_phys, &dci, NULL, &g_dev));
   p_vkGetDeviceQueue(g_dev, qf, 0, &g_queue);

   int rc = 0;
   rc |= test_render();
   rc |= test_compute();
   p_vkDeviceWaitIdle(g_dev);
   p_vkDestroyDevice(g_dev, NULL);
   p_vkDestroyInstance(g_inst, NULL);
   printf("RESULT: %s\n", rc == 0 ? "ALL PASS" : "FAILURES");
   return rc ? 1 : 0;
}
