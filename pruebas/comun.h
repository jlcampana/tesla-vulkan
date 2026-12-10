/* Lo común a las pruebas: dispositivo, buffers, imágenes, command buffers. Quien lo incluye define L
 * (lado de las imágenes) antes. */
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#pragma GCC diagnostic ignored "-Wunused-function"

#define MIRA(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "FALLO %s = %d (línea %d)\n", #x, r_, __LINE__); exit(1); } } while (0)

static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue q;
static VkPhysicalDeviceMemoryProperties mp;
static VkCommandPool pool;

static uint32_t
tipo_memoria(uint32_t bits, VkMemoryPropertyFlags quiero)
{
   for (uint32_t t = 0; t < mp.memoryTypeCount; t++)
      if ((bits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & quiero) == quiero)
         return t;
   fprintf(stderr, "sin tipo de memoria\n");
   exit(1);
}

struct buf { VkBuffer b; VkDeviceMemory m; void *p; };

static struct buf
buffer(VkDeviceSize tam, VkBufferUsageFlags uso)
{
   struct buf r;
   MIRA(vkCreateBuffer(dev, &(VkBufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = tam, .usage = uso }, NULL, &r.b));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(dev, r.b, &req);
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) },
        NULL, &r.m));
   MIRA(vkBindBufferMemory(dev, r.b, r.m, 0));
   MIRA(vkMapMemory(dev, r.m, 0, VK_WHOLE_SIZE, 0, &r.p));
   return r;
}

static void
buffer_fin(struct buf *b)
{
   vkDestroyBuffer(dev, b->b, NULL);
   vkFreeMemory(dev, b->m, NULL);
}

struct img { VkImage i; VkDeviceMemory m; VkImageView v; };

static struct img
imagen_wh(VkFormat f, VkImageUsageFlags uso, uint32_t w, uint32_t h)
{
   struct img r;
   MIRA(vkCreateImage(dev, &(VkImageCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = f, .extent = { w, h, 1 }, .mipLevels = 1,
        .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = uso }, NULL, &r.i));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, r.i, &req);
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) },
        NULL, &r.m));
   MIRA(vkBindImageMemory(dev, r.i, r.m, 0));
   MIRA(vkCreateImageView(dev, &(VkImageViewCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = r.i, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = f,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } }, NULL, &r.v));
   return r;
}

static struct img
imagen(VkFormat f, VkImageUsageFlags uso)
{
   return imagen_wh(f, uso, L, L);
}

static void
imagen_fin(struct img *i)
{
   vkDestroyImageView(dev, i->v, NULL);
   vkDestroyImage(dev, i->i, NULL);
   vkFreeMemory(dev, i->m, NULL);
}

static VkShaderModule
modulo(const uint32_t *spv, size_t tam)
{
   VkShaderModule m;
   MIRA(vkCreateShaderModule(dev, &(VkShaderModuleCreateInfo){
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = tam, .pCode = spv }, NULL, &m));
   return m;
}

static VkRenderPass
render_pass(VkFormat f, bool borrar)
{
   VkRenderPass rp;
   MIRA(vkCreateRenderPass(dev, &(VkRenderPassCreateInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &(VkAttachmentDescription){ 0, f, VK_SAMPLE_COUNT_1_BIT,
           borrar ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE,
           VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL },
        .subpassCount = 1, .pSubpasses = &(VkSubpassDescription){
           .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
           .pColorAttachments = &(VkAttachmentReference){ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL } } },
        NULL, &rp));
   return rp;
}

/* Con vfmt, el vertex shader lee un atributo de ese formato (binding 0, paso 16) */
static VkPipeline
tuberia_v(const uint32_t *vs, size_t vs_tam, VkFormat vfmt, const uint32_t *fs, size_t fs_tam,
          VkPipelineLayout pl, VkRenderPass rp)
{
   VkShaderModule v = modulo(vs, vs_tam), f = modulo(fs, fs_tam);
   VkPipeline p;
   MIRA(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &(VkGraphicsPipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2,
        .pStages = (VkPipelineShaderStageCreateInfo[]){
           { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = v, .pName = "main" },
           { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = f, .pName = "main" } },
        .pVertexInputState = &(VkPipelineVertexInputStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
           .vertexBindingDescriptionCount = vfmt ? 1 : 0,
           .pVertexBindingDescriptions = &(VkVertexInputBindingDescription){ 0, 16, VK_VERTEX_INPUT_RATE_VERTEX },
           .vertexAttributeDescriptionCount = vfmt ? 1 : 0,
           .pVertexAttributeDescriptions = &(VkVertexInputAttributeDescription){ 0, 0, vfmt, 0 } },
        .pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
           .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST },
        .pViewportState = &(VkPipelineViewportStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
           .pViewports = &(VkViewport){ 0, 0, L, L, 0, 1 }, .scissorCount = 1,
           .pScissors = &(VkRect2D){ { 0, 0 }, { L, L } } },
        .pRasterizationState = &(VkPipelineRasterizationStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
           .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1 },
        .pMultisampleState = &(VkPipelineMultisampleStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
           .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT },
        .pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
           .pAttachments = &(VkPipelineColorBlendAttachmentState){ .colorWriteMask = 0xf } },
        .layout = pl, .renderPass = rp }, NULL, &p));
   vkDestroyShaderModule(dev, v, NULL);
   vkDestroyShaderModule(dev, f, NULL);
   return p;
}

static VkCommandBuffer
empezar(void)
{
   VkCommandBuffer cb;
   MIRA(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 }, &cb));
   MIRA(vkBeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }));
   return cb;
}

static void
terminar(VkCommandBuffer cb)
{
   MIRA(vkEndCommandBuffer(cb));
   VkFence f;
   MIRA(vkCreateFence(dev, &(VkFenceCreateInfo){ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &f));
   MIRA(vkQueueSubmit(q, 1, &(VkSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &cb }, f));
   MIRA(vkWaitForFences(dev, 1, &f, VK_TRUE, 5000000000ull));
   vkDestroyFence(dev, f, NULL);
   vkFreeCommandBuffers(dev, pool, 1, &cb);
}

static void
barrera(VkCommandBuffer cb, VkImage i, VkImageLayout de, VkImageLayout a)
{
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                        0, NULL, 0, NULL, 1, &(VkImageMemoryBarrier){
                           .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT, .oldLayout = de, .newLayout = a,
                           .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                           .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = i,
                           .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } });
}

static void
copiar_a_buffer(VkCommandBuffer cb, VkImage i, VkBuffer b)
{
   vkCmdCopyImageToBuffer(cb, i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { L, L, 1 } });
}

static bool
soporta(VkFormat f, VkFormatFeatureFlags quiero)
{
   VkFormatProperties p;
   vkGetPhysicalDeviceFormatProperties(pd, f, &p);
   return (p.optimalTilingFeatures & quiero) == quiero;
}

static VkInstance inst;
/* extensiones y pNext del dispositivo (las pruebas que los necesiten los ponen antes de iniciar) */
static const char *const *ext_dispositivo;
static uint32_t n_ext_dispositivo;
static const void *pnext_dispositivo;
static uint32_t api_version = VK_API_VERSION_1_0;

/* Crea instancia, dispositivo (con las features pedidas), cola y pool */
static void
iniciar(const VkPhysicalDeviceFeatures *feat)
{
   MIRA(vkCreateInstance(&(VkInstanceCreateInfo){ .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &(VkApplicationInfo){ .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                                  .apiVersion = api_version } }, NULL, &inst));
   uint32_t n = 1;
   vkEnumeratePhysicalDevices(inst, &n, &pd);
   if (!n) {
      fprintf(stderr, "sin dispositivos\n");
      exit(1);
   }
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);
   float prio = 1;
   MIRA(vkCreateDevice(pd, &(VkDeviceCreateInfo){ .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
           .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio },
        .pEnabledFeatures = feat, .enabledExtensionCount = n_ext_dispositivo,
        .ppEnabledExtensionNames = ext_dispositivo, .pNext = pnext_dispositivo }, NULL, &dev));
   vkGetDeviceQueue(dev, 0, 0, &q);
   MIRA(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO },
        NULL, &pool));
}

static void
acabar(void)
{
   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
}
