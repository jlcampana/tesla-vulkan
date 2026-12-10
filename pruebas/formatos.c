/* Formatos de imagen, uno por uno, sobre imágenes de 4×4 en mosaico:
 *   lee     sube un texel conocido, lo lee con texelFetch y lo escribe en una imagen RGBA32F
 *   escribe el fragment shader escribe un valor (float, uint o int) en una imagen del formato
 *   borra   lo mismo con loadOp CLEAR
 *   vertices un atributo de vértice de cada formato, pasado al fragment shader y escrito en RGBA32F
 * Uso: VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json ./formatos [lee|escribe|borra|vertices [FORMATO]] */
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "fmt_vert.spv.h"
#include "fmt_lee_f_frag.spv.h"
#include "fmt_lee_u_frag.spv.h"
#include "fmt_lee_i_frag.spv.h"
#include "fmt_esc_f_frag.spv.h"
#include "fmt_esc_u_frag.spv.h"
#include "fmt_esc_i_frag.spv.h"
#include "fmt_vtx_f_vert.spv.h"
#include "fmt_vtx_u_vert.spv.h"
#include "fmt_vtx_i_vert.spv.h"
#include "fmt_vtx_frag.spv.h"

#define MIRA(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "FALLO %s = %d (línea %d)\n", #x, r_, __LINE__); exit(1); } } while (0)

#define L 4   /* lado de las imágenes */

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
imagen(VkFormat f, VkImageUsageFlags uso)
{
   struct img r;
   MIRA(vkCreateImage(dev, &(VkImageCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = f, .extent = { L, L, 1 }, .mipLevels = 1,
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

static VkPipeline
tuberia(const uint32_t *fs, size_t fs_tam, VkPipelineLayout pl, VkRenderPass rp)
{
   return tuberia_v(fmt_vert, sizeof(fmt_vert), 0, fs, fs_tam, pl, rp);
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

/* ---- Datos ---- */

enum clase { F, U, I };   /* cómo lo lee o escribe el shader: float, uint o int */

#define V(f) #f, VK_FORMAT_##f
#define FL(x) ((union { float f; uint32_t u; }){ .f = (x) }).u

/* Lectura: bpp bytes del texel (palabras en orden de memoria) y lo que debe dar texelFetch */
struct lee { const char *n; VkFormat f; int bpp; enum clase c; uint32_t texel[4]; float esp[4]; float tol; };

static const struct lee lee[] = {
   { V(R8G8B8A8_UNORM), 4, F, { 0xff00ff33 }, { 0.2, 1, 0, 1 }, 0.003 },
   { V(B8G8R8A8_UNORM), 4, F, { 0xff33ff00 }, { 0.2, 1, 0, 1 }, 0.003 },
   { V(R8G8B8A8_SRGB), 4, F, { 0x800080ff }, { 1, 0.21586, 0, 0.50196 }, 0.01 },
   { V(R8G8B8A8_SNORM), 4, F, { 0x7f00817f }, { 1, -1, 0, 1 }, 0.003 },
   { V(R8G8B8A8_UINT), 4, U, { 0xff03c801 }, { 1, 200, 3, 255 }, 0 },
   { V(R8G8B8A8_SINT), 4, I, { 0x7f8064ff }, { -1, 100, -128, 127 }, 0 },
   { V(A8B8G8R8_UNORM_PACK32), 4, F, { 0xff00ff33 }, { 0.2, 1, 0, 1 }, 0.003 },
   { V(R8G8_UNORM), 2, F, { 0xff33 }, { 0.2, 1, 0, 1 }, 0.003 },
   { V(R8G8_SNORM), 2, F, { 0x7f81 }, { -1, 1, 0, 1 }, 0.003 },
   { V(R8G8_UINT), 2, U, { 0xfa07 }, { 7, 250, 0, 1 }, 0 },
   { V(R8G8_SINT), 2, I, { 0x05fe }, { -2, 5, 0, 1 }, 0 },
   { V(R8_UNORM), 1, F, { 0x33 }, { 0.2, 0, 0, 1 }, 0.003 },
   { V(R8_SNORM), 1, F, { 0x81 }, { -1, 0, 0, 1 }, 0.003 },
   { V(R8_UINT), 1, U, { 0x09 }, { 9, 0, 0, 1 }, 0 },
   { V(R8_SINT), 1, I, { 0xfd }, { -3, 0, 0, 1 }, 0 },
   { V(R8_SRGB), 1, F, { 0x80 }, { 0.21586, 0, 0, 1 }, 0.01 },
   { V(R16_UNORM), 2, F, { 0x3333 }, { 0.2, 0, 0, 1 }, 0.001 },
   { V(R16_SNORM), 2, F, { 0x8001 }, { -1, 0, 0, 1 }, 0.001 },
   { V(R16_UINT), 2, U, { 40000 }, { 40000, 0, 0, 1 }, 0 },
   { V(R16_SINT), 2, I, { 0xfffe }, { -2, 0, 0, 1 }, 0 },
   { V(R16_SFLOAT), 2, F, { 0x3800 }, { 0.5, 0, 0, 1 }, 0 },
   { V(R16G16_UNORM), 4, F, { 0x3333ffff }, { 1, 0.2, 0, 1 }, 0.001 },
   { V(R16G16_SNORM), 4, F, { 0x80017fff }, { 1, -1, 0, 1 }, 0.001 },
   { V(R16G16_UINT), 4, U, { 0x00020001 }, { 1, 2, 0, 1 }, 0 },
   { V(R16G16_SINT), 4, I, { 0x0003ffff }, { -1, 3, 0, 1 }, 0 },
   { V(R16G16_SFLOAT), 4, F, { 0xc0003c00 }, { 1, -2, 0, 1 }, 0 },
   { V(R16G16B16A16_UNORM), 8, F, { 0x0000ffff, 0xffff3333 }, { 1, 0, 0.2, 1 }, 0.001 },
   { V(R16G16B16A16_SNORM), 8, F, { 0x7fff8001, 0 }, { -1, 1, 0, 0 }, 0.001 },
   { V(R16G16B16A16_UINT), 8, U, { 0xffff0001, 0x00040003 }, { 1, 65535, 3, 4 }, 0 },
   { V(R16G16B16A16_SINT), 8, I, { 0x8000ffff, 0x00000002 }, { -1, -32768, 2, 0 }, 0 },
   { V(R16G16B16A16_SFLOAT), 8, F, { 0x38003c00, 0x0000c000 }, { 1, 0.5, -2, 0 }, 0 },
   { V(R32_UINT), 4, U, { 3000000 }, { 3000000, 0, 0, 1 }, 0 },
   { V(R32_SINT), 4, I, { 0xfffffffb }, { -5, 0, 0, 1 }, 0 },
   { V(R32_SFLOAT), 4, F, { 0x40200000 }, { 2.5, 0, 0, 1 }, 0 },
   { V(R32G32_UINT), 8, U, { 7, 123456 }, { 7, 123456, 0, 1 }, 0 },
   { V(R32G32_SINT), 8, I, { 0xfffffff9, 8 }, { -7, 8, 0, 1 }, 0 },
   { V(R32G32_SFLOAT), 8, F, { 0x3f800000, 0xbf800000 }, { 1, -1, 0, 1 }, 0 },
   { V(R32G32B32A32_UINT), 16, U, { 1, 2, 3, 4 }, { 1, 2, 3, 4 }, 0 },
   { V(R32G32B32A32_SINT), 16, I, { -1u, -2u, 3, 4 }, { -1, -2, 3, 4 }, 0 },
   { V(R32G32B32A32_SFLOAT), 16, F, { 0x3f800000, 0x40000000, 0x40400000, 0x40800000 }, { 1, 2, 3, 4 }, 0 },
   { V(A2B10G10R10_UNORM_PACK32), 4, F, { 0xfff003ff }, { 1, 0, 1, 1 }, 0.002 },
   { V(A2R10G10B10_UNORM_PACK32), 4, F, { 0x3ff00000 }, { 1, 0, 0, 0 }, 0.002 },
   { V(A2B10G10R10_UINT_PACK32), 4, U, { 0x800fa005 }, { 5, 1000, 0, 2 }, 0 },
   { V(A2R10G10B10_UINT_PACK32), 4, U, { 0x800fa005 }, { 0, 1000, 5, 2 }, 0 },
   { V(B10G11R11_UFLOAT_PACK32), 4, F, { 0x780003c0 }, { 1, 0, 1, 1 }, 0 },
   { V(E5B9G9R9_UFLOAT_PACK32), 4, F, { 0x82000100 }, { 1, 0, 0.5, 1 }, 0 },
   { V(R5G6B5_UNORM_PACK16), 2, F, { 0xffe0 }, { 1, 1, 0, 1 }, 0.002 },
   { V(B5G6R5_UNORM_PACK16), 2, F, { 0xffe0 }, { 0, 1, 1, 1 }, 0.002 },
   { V(A1R5G5B5_UNORM_PACK16), 2, F, { 0xfc00 }, { 1, 0, 0, 1 }, 0.002 },
   { V(A4R4G4B4_UNORM_PACK16), 2, F, { 0x8f03 }, { 1, 0, 0.2, 0.53333 }, 0.002 },
   { V(B4G4R4A4_UNORM_PACK16), 2, F, { 0x8f03 }, { 0, 1, 0.53333, 0.2 }, 0.002 },
   { V(R4G4B4A4_UNORM_PACK16), 2, F, { 0x8f03 }, { 0.53333, 1, 0, 0.2 }, 0.002 },
};

/* Escritura y borrado: el valor (bits de float, uint o int) y los bpp bytes que deben quedar */
struct esc { const char *n; VkFormat f; int bpp; enum clase c; uint32_t v[4]; uint32_t esp[4]; };


/* ---- Pruebas ---- */

static int
p_lee(const struct lee *e)
{
   if (!soporta(e->f, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
      printf("lee %-26s MAL: no se puede muestrear\n", e->n);
      return 1;
   }
   struct img t = imagen(e->f, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   struct img c = imagen(VK_FORMAT_R32G32B32A32_SFLOAT,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   struct buf sube = buffer(L * L * 16, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   struct buf baja = buffer(L * L * 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   /* el texel (1,1) con el valor; los demás con basura, para ver si se lee otro */
   for (int i = 0; i < L * L; i++)
      memset((char *)sube.p + i * e->bpp, i == L + 1 ? 0 : 0xa5, e->bpp);
   memcpy((char *)sube.p + (L + 1) * e->bpp, e->texel, e->bpp);
   memset(baja.p, 0x55, L * L * 16);

   VkSampler smp;
   MIRA(vkCreateSampler(dev, &(VkSamplerCreateInfo){ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST }, NULL, &smp));
   VkDescriptorSetLayout dsl;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1,
        .pBindings = &(VkDescriptorSetLayoutBinding){ 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                                      VK_SHADER_STAGE_FRAGMENT_BIT } }, NULL, &dsl));
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl },
        NULL, &pl));
   VkDescriptorPool dp;
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1,
        .pPoolSizes = &(VkDescriptorPoolSize){ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 } }, NULL, &dp));
   VkDescriptorSet ds;
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &dsl }, &ds));
   vkUpdateDescriptorSets(dev, 1, &(VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                          .dstSet = ds, .descriptorCount = 1,
                          .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                          .pImageInfo = &(VkDescriptorImageInfo){ smp, t.v,
                                                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } },
                          0, NULL);
   VkRenderPass rp = render_pass(VK_FORMAT_R32G32B32A32_SFLOAT, true);
   VkPipeline p = e->c == F ? tuberia(fmt_lee_f_frag, sizeof(fmt_lee_f_frag), pl, rp) :
                  e->c == U ? tuberia(fmt_lee_u_frag, sizeof(fmt_lee_u_frag), pl, rp) :
                              tuberia(fmt_lee_i_frag, sizeof(fmt_lee_i_frag), pl, rp);
   VkFramebuffer fb;
   MIRA(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1, .pAttachments = &c.v, .width = L, .height = L, .layers = 1 },
        NULL, &fb));

   VkCommandBuffer cb = empezar();
   barrera(cb, t.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   vkCmdCopyBufferToImage(cb, sube.b, t.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { L, L, 1 } });
   barrera(cb, t.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { L, L } }, .clearValueCount = 1,
        .pClearValues = &(VkClearValue){ .color = { { 9, 9, 9, 9 } } } }, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &ds, 0, NULL);
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndRenderPass(cb);
   barrera(cb, c.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   copiar_a_buffer(cb, c.i, baja.b);
   terminar(cb);

   const float *v = (const float *)baja.p + (L * 2 + 2) * 4;   /* cualquier píxel: todos leen el (1,1) */
   int mal = 0;
   for (int k = 0; k < 4; k++)
      if (!(fabsf(v[k] - e->esp[k]) <= e->tol))
         mal = 1;
   if (mal)
      printf("lee %-26s MAL: (%g, %g, %g, %g), quería (%g, %g, %g, %g)\n", e->n, v[0], v[1], v[2], v[3],
             e->esp[0], e->esp[1], e->esp[2], e->esp[3]);
   else
      printf("lee %-26s bien\n", e->n);

   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   vkDestroyDescriptorPool(dev, dp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   vkDestroySampler(dev, smp, NULL);
   buffer_fin(&sube);
   buffer_fin(&baja);
   imagen_fin(&t);
   imagen_fin(&c);
   return mal;
}

static int
p_escribe(const struct esc *e, bool borra)
{
   const char *que = borra ? "borra" : "escribe";
   if (!soporta(e->f, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
      printf("%-7s %-26s MAL: no es render target\n", que, e->n);
      return 1;
   }
   struct img c = imagen(e->f, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   struct buf baja = buffer(L * L * 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(baja.p, 0x55, L * L * 16);
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
        .pPushConstantRanges = &(VkPushConstantRange){ VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 } }, NULL, &pl));
   VkRenderPass rp = render_pass(e->f, true);
   VkPipeline p = e->c == F ? tuberia(fmt_esc_f_frag, sizeof(fmt_esc_f_frag), pl, rp) :
                  e->c == U ? tuberia(fmt_esc_u_frag, sizeof(fmt_esc_u_frag), pl, rp) :
                              tuberia(fmt_esc_i_frag, sizeof(fmt_esc_i_frag), pl, rp);
   VkFramebuffer fb;
   MIRA(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1, .pAttachments = &c.v, .width = L, .height = L, .layers = 1 },
        NULL, &fb));

   VkClearValue cv = { 0 };
   if (borra)
      memcpy(cv.color.uint32, e->v, 16);
   VkCommandBuffer cb = empezar();
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { L, L } }, .clearValueCount = 1,
        .pClearValues = &cv }, VK_SUBPASS_CONTENTS_INLINE);
   if (!borra) {
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, e->v);
      vkCmdDraw(cb, 3, 1, 0, 0);
   }
   vkCmdEndRenderPass(cb);
   barrera(cb, c.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   copiar_a_buffer(cb, c.i, baja.b);
   terminar(cb);

   int mal = 0;
   for (int px = 0; px < L * L; px++)
      if (memcmp((const char *)baja.p + px * e->bpp, e->esp, e->bpp))
         mal++;
   if (mal) {
      uint32_t v[4] = { 0 };
      memcpy(v, (const char *)baja.p + 5 * e->bpp, e->bpp);
      printf("%-7s %-26s MAL (%d píxeles): %08x %08x %08x %08x, quería %08x %08x %08x %08x\n", que, e->n, mal,
             v[0], v[1], v[2], v[3], e->esp[0], e->esp[1], e->esp[2], e->esp[3]);
   } else {
      printf("%-7s %-26s bien\n", que, e->n);
   }

   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   buffer_fin(&baja);
   imagen_fin(&c);
   return mal != 0;
}

/* Vértices: bpp bytes del atributo y lo que debe ver el shader (lo que falta es 0, 0, 0, 1) */
static const struct lee vtx[] = {
   { V(R8G8B8A8_UNORM), 4, F, { 0xff00ff33 }, { 0.2, 1, 0, 1 }, 0.003 },
   { V(B8G8R8A8_UNORM), 4, F, { 0xff33ff00 }, { 0.2, 1, 0, 1 }, 0.003 },
   { V(R8G8B8A8_SNORM), 4, F, { 0x7f00817f }, { 1, -1, 0, 1 }, 0.003 },
   { V(R8G8B8A8_UINT), 4, U, { 0xff03c801 }, { 1, 200, 3, 255 }, 0 },
   { V(R8G8B8A8_SINT), 4, I, { 0x7f8064ff }, { -1, 100, -128, 127 }, 0 },
   { V(R8G8B8A8_USCALED), 4, F, { 0xff03c801 }, { 1, 200, 3, 255 }, 0 },
   { V(R8G8B8A8_SSCALED), 4, F, { 0x7f8064ff }, { -1, 100, -128, 127 }, 0 },
   { V(R8G8B8_UNORM), 3, F, { 0x00ff33 }, { 0.2, 1, 0, 1 }, 0.003 },
   { V(R8G8_UNORM), 2, F, { 0xff33 }, { 0.2, 1, 0, 1 }, 0.003 },
   { V(R8G8_SINT), 2, I, { 0x05fe }, { -2, 5, 0, 1 }, 0 },
   { V(R8_UNORM), 1, F, { 0x33 }, { 0.2, 0, 0, 1 }, 0.003 },
   { V(R8_UINT), 1, U, { 0x09 }, { 9, 0, 0, 1 }, 0 },
   { V(R16_SFLOAT), 2, F, { 0x3800 }, { 0.5, 0, 0, 1 }, 0 },
   { V(R16_UINT), 2, U, { 40000 }, { 40000, 0, 0, 1 }, 0 },
   { V(R16G16_UNORM), 4, F, { 0x3333ffff }, { 1, 0.2, 0, 1 }, 0.001 },
   { V(R16G16_SNORM), 4, F, { 0x80017fff }, { 1, -1, 0, 1 }, 0.001 },
   { V(R16G16_SFLOAT), 4, F, { 0xc0003c00 }, { 1, -2, 0, 1 }, 0 },
   { V(R16G16B16_SFLOAT), 6, F, { 0x38003c00, 0xc000 }, { 1, 0.5, -2, 1 }, 0 },
   { V(R16G16B16A16_SFLOAT), 8, F, { 0x38003c00, 0x0000c000 }, { 1, 0.5, -2, 0 }, 0 },
   { V(R16G16B16A16_SINT), 8, I, { 0x8000ffff, 0x00000002 }, { -1, -32768, 2, 0 }, 0 },
   { V(R16G16B16A16_USCALED), 8, F, { 0xffff0001, 0x00040003 }, { 1, 65535, 3, 4 }, 0 },
   { V(R32_SFLOAT), 4, F, { 0x40200000 }, { 2.5, 0, 0, 1 }, 0 },
   { V(R32_SINT), 4, I, { 0xfffffffb }, { -5, 0, 0, 1 }, 0 },
   { V(R32G32_SFLOAT), 8, F, { 0x3f800000, 0xbf800000 }, { 1, -1, 0, 1 }, 0 },
   { V(R32G32B32_UINT), 12, U, { 1, 2, 3 }, { 1, 2, 3, 1 }, 0 },
   { V(R32G32B32_SFLOAT), 12, F, { 0x3f800000, 0x40000000, 0x40400000 }, { 1, 2, 3, 1 }, 0 },
   { V(R32G32B32A32_SINT), 16, I, { -1u, -2u, 3, 4 }, { -1, -2, 3, 4 }, 0 },
   { V(A2B10G10R10_UNORM_PACK32), 4, F, { 0xfff003ff }, { 1, 0, 1, 1 }, 0.002 },
   { V(A2R10G10B10_UNORM_PACK32), 4, F, { 0x3ff00000 }, { 1, 0, 0, 0 }, 0.002 },
   { V(A2B10G10R10_SNORM_PACK32), 4, F, { 0x400805ff }, { 1, -1, 0, 1 }, 0.003 },
   { V(A2B10G10R10_UINT_PACK32), 4, U, { 0x800fa005 }, { 5, 1000, 0, 2 }, 0 },
   { V(B10G11R11_UFLOAT_PACK32), 4, F, { 0x780003c0 }, { 1, 0, 1, 1 }, 0 },
};

static int
p_vertices(const struct lee *e)
{
   VkFormatProperties fp;
   vkGetPhysicalDeviceFormatProperties(pd, e->f, &fp);
   if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) {
      printf("vertices %-23s MAL: no es formato de vértice\n", e->n);
      return 1;
   }
   struct img c = imagen(VK_FORMAT_R32G32B32A32_SFLOAT,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   struct buf vb = buffer(3 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   struct buf baja = buffer(L * L * 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(vb.p, 0xa5, 3 * 16);
   for (int i = 0; i < 3; i++)
      memcpy((char *)vb.p + i * 16, e->texel, e->bpp);
   memset(baja.p, 0x55, L * L * 16);
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }, NULL, &pl));
   VkRenderPass rp = render_pass(VK_FORMAT_R32G32B32A32_SFLOAT, true);
   VkPipeline p = e->c == F ? tuberia_v(fmt_vtx_f_vert, sizeof(fmt_vtx_f_vert), e->f, fmt_vtx_frag,
                                        sizeof(fmt_vtx_frag), pl, rp) :
                  e->c == U ? tuberia_v(fmt_vtx_u_vert, sizeof(fmt_vtx_u_vert), e->f, fmt_vtx_frag,
                                        sizeof(fmt_vtx_frag), pl, rp) :
                              tuberia_v(fmt_vtx_i_vert, sizeof(fmt_vtx_i_vert), e->f, fmt_vtx_frag,
                                        sizeof(fmt_vtx_frag), pl, rp);
   VkFramebuffer fb;
   MIRA(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1, .pAttachments = &c.v, .width = L, .height = L, .layers = 1 },
        NULL, &fb));

   VkCommandBuffer cb = empezar();
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { L, L } }, .clearValueCount = 1,
        .pClearValues = &(VkClearValue){ .color = { { 9, 9, 9, 9 } } } }, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, &(VkDeviceSize){ 0 });
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndRenderPass(cb);
   barrera(cb, c.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   copiar_a_buffer(cb, c.i, baja.b);
   terminar(cb);

   const float *v = (const float *)baja.p + (L * 2 + 2) * 4;
   int mal = 0;
   for (int k = 0; k < 4; k++)
      if (!(fabsf(v[k] - e->esp[k]) <= e->tol))
         mal = 1;
   if (mal)
      printf("vertices %-23s MAL: (%g, %g, %g, %g), quería (%g, %g, %g, %g)\n", e->n, v[0], v[1], v[2], v[3],
             e->esp[0], e->esp[1], e->esp[2], e->esp[3]);
   else
      printf("vertices %-23s bien\n", e->n);

   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   buffer_fin(&vb);
   buffer_fin(&baja);
   imagen_fin(&c);
   return mal;
}

int
main(int argc, char **argv)
{
   VkInstance inst;
   MIRA(vkCreateInstance(&(VkInstanceCreateInfo){ .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &(VkApplicationInfo){ .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                                  .apiVersion = VK_API_VERSION_1_0 } }, NULL, &inst));
   uint32_t n = 1;
   vkEnumeratePhysicalDevices(inst, &n, &pd);
   if (!n) {
      fprintf(stderr, "sin dispositivos\n");
      return 1;
   }
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);
   float prio = 1;
   MIRA(vkCreateDevice(pd, &(VkDeviceCreateInfo){ .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
           .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio } },
        NULL, &dev));
   vkGetDeviceQueue(dev, 0, 0, &q);
   MIRA(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO },
        NULL, &pool));

   /* (aquí y no global: FL no es una constante) */
   const struct esc esc[] = {
      { V(R8G8B8A8_UNORM), 4, F, { FL(0.2), FL(1), 0, FL(1) }, { 0xff00ff33 } },
      { V(B8G8R8A8_UNORM), 4, F, { FL(0.2), FL(1), 0, FL(1) }, { 0xff33ff00 } },
      { V(R8G8B8A8_SNORM), 4, F, { FL(1), FL(-1), 0, FL(1) }, { 0x7f00817f } },
      { V(R8G8B8A8_UINT), 4, U, { 1, 200, 3, 255 }, { 0xff03c801 } },
      { V(R8G8B8A8_SINT), 4, I, { -1u, 100, -128u, 127 }, { 0x7f8064ff } },
      { V(R8G8_UNORM), 2, F, { FL(0.2), FL(1) }, { 0xff33 } },
      { V(R8G8_SNORM), 2, F, { FL(-1), FL(1) }, { 0x7f81 } },
      { V(R8G8_UINT), 2, U, { 7, 250 }, { 0xfa07 } },
      { V(R8G8_SINT), 2, I, { -2u, 5 }, { 0x05fe } },
      { V(R8_UNORM), 1, F, { FL(0.2) }, { 0x33 } },
      { V(R8_SNORM), 1, F, { FL(-1) }, { 0x81 } },
      { V(R8_UINT), 1, U, { 9 }, { 0x09 } },
      { V(R8_SINT), 1, I, { -3u }, { 0xfd } },
      { V(R16_UNORM), 2, F, { FL(0.2) }, { 0x3333 } },
      { V(R16_SNORM), 2, F, { FL(-1) }, { 0x8001 } },
      { V(R16_UINT), 2, U, { 40000 }, { 40000 } },
      { V(R16_SINT), 2, I, { -2u }, { 0xfffe } },
      { V(R16_SFLOAT), 2, F, { FL(0.5) }, { 0x3800 } },
      { V(R16G16_UNORM), 4, F, { FL(1), FL(0.2) }, { 0x3333ffff } },
      { V(R16G16_SNORM), 4, F, { FL(1), FL(-1) }, { 0x80017fff } },
      { V(R16G16_UINT), 4, U, { 1, 2 }, { 0x00020001 } },
      { V(R16G16_SINT), 4, I, { -1u, 3 }, { 0x0003ffff } },
      { V(R16G16_SFLOAT), 4, F, { FL(1), FL(-2) }, { 0xc0003c00 } },
      { V(R16G16B16A16_UNORM), 8, F, { FL(1), 0, FL(0.2), FL(1) }, { 0x0000ffff, 0xffff3333 } },
      { V(R16G16B16A16_SNORM), 8, F, { FL(-1), FL(1), 0, 0 }, { 0x7fff8001, 0 } },
      { V(R16G16B16A16_UINT), 8, U, { 1, 65535, 3, 4 }, { 0xffff0001, 0x00040003 } },
      { V(R16G16B16A16_SINT), 8, I, { -1u, -32768u, 2, 0 }, { 0x8000ffff, 0x00000002 } },
      { V(R16G16B16A16_SFLOAT), 8, F, { FL(1), FL(0.5), FL(-2), 0 }, { 0x38003c00, 0x0000c000 } },
      { V(R32_UINT), 4, U, { 0xdeadbeef }, { 0xdeadbeef } },
      { V(R32_SINT), 4, I, { -5u }, { 0xfffffffb } },
      { V(R32_SFLOAT), 4, F, { FL(2.5) }, { 0x40200000 } },
      { V(R32G32_UINT), 8, U, { 7, 0x12345678 }, { 7, 0x12345678 } },
      { V(R32G32_SINT), 8, I, { -7u, 8 }, { 0xfffffff9, 8 } },
      { V(R32G32_SFLOAT), 8, F, { FL(1), FL(-1) }, { 0x3f800000, 0xbf800000 } },
      { V(R32G32B32A32_UINT), 16, U, { 1, 2, 3, 4 }, { 1, 2, 3, 4 } },
      { V(R32G32B32A32_SINT), 16, I, { -1u, -2u, 3, 4 }, { -1u, -2u, 3, 4 } },
      { V(R32G32B32A32_SFLOAT), 16, F, { FL(1), FL(2), FL(3), FL(4) },
        { 0x3f800000, 0x40000000, 0x40400000, 0x40800000 } },
      { V(A2B10G10R10_UNORM_PACK32), 4, F, { FL(1), 0, FL(1), FL(1) }, { 0xfff003ff } },
      { V(A2R10G10B10_UNORM_PACK32), 4, F, { FL(1), 0, 0, 0 }, { 0x3ff00000 } },
      { V(A2B10G10R10_UINT_PACK32), 4, U, { 5, 1000, 0, 2 }, { 0x800fa005 } },
      { V(B10G11R11_UFLOAT_PACK32), 4, F, { FL(1), 0, FL(1), FL(1) }, { 0x780003c0 } },
      { V(R5G6B5_UNORM_PACK16), 2, F, { FL(1), FL(1), 0, FL(1) }, { 0xffe0 } },
      { V(A1R5G5B5_UNORM_PACK16), 2, F, { FL(1), 0, 0, FL(1) }, { 0xfc00 } },
   };

   const char *solo = argc > 1 ? argv[1] : NULL;
   const char *fmt = argc > 2 ? argv[2] : NULL;   /* un formato concreto, sin VK_FORMAT_ */
   int fallos = 0;
   for (unsigned i = 0; i < sizeof(lee) / sizeof(lee[0]); i++)
      if ((!solo || !strcmp(solo, "lee")) && (!fmt || !strcmp(fmt, lee[i].n)))
         fallos += p_lee(&lee[i]);
   for (unsigned i = 0; i < sizeof(esc) / sizeof(esc[0]); i++)
      if ((!solo || !strcmp(solo, "escribe")) && (!fmt || !strcmp(fmt, esc[i].n)))
         fallos += p_escribe(&esc[i], false);
   for (unsigned i = 0; i < sizeof(esc) / sizeof(esc[0]); i++)
      if ((!solo || !strcmp(solo, "borra")) && (!fmt || !strcmp(fmt, esc[i].n)))
         fallos += p_escribe(&esc[i], true);

   for (unsigned i = 0; i < sizeof(vtx) / sizeof(vtx[0]); i++)
      if ((!solo || !strcmp(solo, "vertices")) && (!fmt || !strcmp(fmt, vtx[i].n)))
         fallos += p_vertices(&vtx[i]);

   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   printf("RESULTADO: %s (%d fallos)\n", fallos ? "hay fallos" : "todo bien", fallos);
   return fallos != 0;
}
