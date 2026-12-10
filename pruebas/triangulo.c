/* Fase 4: gráficos. Pruebas de menos a más, sobre una imagen de 64×64 en mosaico que luego se copia a
 * un buffer para comprobar los píxeles:
 *   borrado      loadOp CLEAR (rojo) + vkCmdClearAttachments (un cuadro verde)
 *   triangulo    buffer de vértices, color interpolado, media pantalla
 *   profundidad  D16: el triángulo cercano tapa al lejano en los dos órdenes
 *   indices      un cuadrado con índices de 16 bits
 *   textura      como vkcube: UBO + gl_VertexIndex y textura 4×4 con sampler
 * Uso: VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json ./triangulo [prueba]
 * Con TRI_PPM=fichero.ppm guarda la imagen de la última prueba. */
#define _GNU_SOURCE
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <ucontext.h>
#include <signal.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "tri_vert.spv.h"
#include "tri_frag.spv.h"
#include "tex_vert.spv.h"
#include "tex_frag.spv.h"
#include "texsep_frag.spv.h"
#include "texbuf_frag.spv.h"
#include "inst_vert.spv.h"
#include "cubo_frag.spv.h"
#include "cubo_borde_frag.spv.h"
#include "tex3d_frag.spv.h"
#include "arr_frag.spv.h"
#include "tex1d_frag.spv.h"
#include "cuboarr_frag.spv.h"
#include "gather_frag.spv.h"

#define MIRA(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "FALLO %s = %d (línea %d)\n", #x, r_, __LINE__); exit(1); } } while (0)

#define W 64
#define H 64
#define FMT VK_FORMAT_B8G8R8A8_UNORM

static VkDevice dev;
static PFN_vkCmdDrawIndirectCountKHR draw_indirect_count;
static PFN_vkCmdDrawIndexedIndirectCountKHR draw_indexed_indirect_count;
static VkQueue q;
static VkPhysicalDeviceMemoryProperties mp;
static VkCommandPool pool;

static uint32_t
tipo_memoria(uint32_t bits, VkMemoryPropertyFlags quiero)
{
   for (uint32_t t = 0; t < mp.memoryTypeCount; t++)
      if ((bits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & quiero) == quiero)
         return t;
   fprintf(stderr, "sin tipo de memoria (bits 0x%x, quiero 0x%x)\n", bits, quiero);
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
imagen(VkFormat f, VkImageUsageFlags uso, uint32_t w, uint32_t h, VkImageAspectFlags aspecto)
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
        .subresourceRange = { aspecto, 0, 1, 0, 1 } }, NULL, &r.v));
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

/* Render pass de un color (+ profundidad opcional), con borrado */
static VkRenderPass
render_pass(int z)   /* 0 solo color; 1 + D16; 2 + D24S8 (con plantilla) */
{
   VkAttachmentDescription at[2] = {
      { 0, FMT, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
        VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL },
      { 0, z == 2 ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D16_UNORM, VK_SAMPLE_COUNT_1_BIT,
        VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE,
        z == 2 ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL },
   };
   VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
   VkAttachmentReference zref = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
   VkRenderPass rp;
   MIRA(vkCreateRenderPass(dev, &(VkRenderPassCreateInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = z ? 2 : 1, .pAttachments = at, .subpassCount = 1,
        .pSubpasses = &(VkSubpassDescription){ .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
           .colorAttachmentCount = 1, .pColorAttachments = &cref,
           .pDepthStencilAttachment = z ? &zref : NULL } }, NULL, &rp));
   return rp;
}

struct pipe_cfg {
   const uint32_t *vs, *fs;
   size_t vs_tam, fs_tam;
   bool vertices;   /* pos vec2 + color vec3 en un buffer */
   bool inst;       /* solo color vec3 por instancia (inst.vert) */
   bool z;
   int cara;        /* 0 sin eliminar caras; 1 elimina traseras con frontal horaria; 2 antihoraria */
   VkPipelineLayout pl;
   VkRenderPass rp;
   bool mezcla;     /* color = 0.5·nuevo + 0.5·anterior (constantes de mezcla) */
   int plantilla;   /* 1: escribe 1 en la plantilla; 2: dibuja solo donde vale 1 */
};

static VkPipeline
tuberia(const struct pipe_cfg *c)
{
   VkShaderModule vs = modulo(c->vs, c->vs_tam), fs = modulo(c->fs, c->fs_tam);
   VkVertexInputBindingDescription vb = { 0, 5 * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX };
   VkVertexInputAttributeDescription va[2] = {
      { 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 },
      { 1, 0, VK_FORMAT_R32G32B32_SFLOAT, 2 * sizeof(float) },
   };
   if (c->inst) {
      vb = (VkVertexInputBindingDescription){ 0, 3 * sizeof(float), VK_VERTEX_INPUT_RATE_INSTANCE };
      va[0] = (VkVertexInputAttributeDescription){ 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 };
   }
   VkPipelineColorBlendAttachmentState blend = { .colorWriteMask = 0xf };
   if (c->mezcla)
      blend = (VkPipelineColorBlendAttachmentState){ .blendEnable = true,
         .srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR,
         .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR, .colorBlendOp = VK_BLEND_OP_ADD,
         .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
         .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xf };
   VkStencilOpState so = { VK_STENCIL_OP_KEEP, c->plantilla == 1 ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_KEEP,
                           VK_STENCIL_OP_KEEP,
                           c->plantilla == 1 ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_EQUAL, 0xff, 0xff, 1 };
   VkPipeline p;
   MIRA(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &(VkGraphicsPipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2,
        .pStages = (VkPipelineShaderStageCreateInfo[]){
           { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
           { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } },
        .pVertexInputState = &(VkPipelineVertexInputStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
           .vertexBindingDescriptionCount = c->vertices || c->inst ? 1 : 0, .pVertexBindingDescriptions = &vb,
           .vertexAttributeDescriptionCount = c->inst ? 1 : c->vertices ? 2 : 0,
           .pVertexAttributeDescriptions = va },
        .pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
           .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST },
        .pViewportState = &(VkPipelineViewportStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
           .pViewports = &(VkViewport){ 0, 0, W, H, 0, 1 }, .scissorCount = 1,
           .pScissors = &(VkRect2D){ { 0, 0 }, { W, H } } },
        .pRasterizationState = &(VkPipelineRasterizationStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
           .polygonMode = VK_POLYGON_MODE_FILL,
           .cullMode = c->cara ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE,
           .frontFace = c->cara == 1 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE,
           .lineWidth = 1 },
        .pMultisampleState = &(VkPipelineMultisampleStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
           .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT },
        .pDepthStencilState = &(VkPipelineDepthStencilStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
           .depthTestEnable = c->z, .depthWriteEnable = c->z, .depthCompareOp = VK_COMPARE_OP_LESS,
           .stencilTestEnable = c->plantilla != 0, .front = so, .back = so },
        .pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
           .attachmentCount = 1, .pAttachments = &blend, .blendConstants = { 0.5f, 0.5f, 0.5f, 0.5f } },
        .layout = c->pl, .renderPass = c->rp }, NULL, &p));
   vkDestroyShaderModule(dev, vs, NULL);
   vkDestroyShaderModule(dev, fs, NULL);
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

/* Copia la imagen de color a un buffer (lineal, 64×64×4) */
static void
leer(VkCommandBuffer cb, VkImage i, struct buf *dst)
{
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        0, 0, NULL, 0, NULL, 0, NULL);
   vkCmdCopyImageToBuffer(cb, i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->b, 1,
                          &(VkBufferImageCopy){ .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                                .imageExtent = { W, H, 1 } });
}

static void
guardar_ppm(const uint32_t *px)
{
   const char *f = getenv("TRI_PPM");
   if (!f)
      return;
   FILE *o = fopen(f, "wb");
   if (!o)
      return;
   fprintf(o, "P6\n%d %d\n255\n", W, H);
   for (int i = 0; i < W * H; i++) {
      unsigned char rgb[3] = { (px[i] >> 16) & 0xff, (px[i] >> 8) & 0xff, px[i] & 0xff };
      fwrite(rgb, 1, 3, o);
   }
   fclose(o);
}

/* Comprueba píxeles: lista de {x, y, color 0xAARRGGBB, tolerancia} */
struct pixel { int x, y; uint32_t c; int tol; };

static int
comprobar(const char *nombre, const uint32_t *px, const struct pixel *ps, int n)
{
   int mal = 0;
   guardar_ppm(px);
   for (int i = 0; i < n; i++) {
      uint32_t v = px[ps[i].y * W + ps[i].x];
      int ok = 1;
      for (int s = 0; s < 32; s += 8) {
         int a = (v >> s) & 0xff, b = (ps[i].c >> s) & 0xff;
         if (abs(a - b) > ps[i].tol)
            ok = 0;
      }
      if (!ok) {
         if (!mal)
            printf("%-12s MAL:", nombre);
         printf(" (%d,%d)=%08x quería %08x;", ps[i].x, ps[i].y, v, ps[i].c);
         mal++;
      }
   }
   if (mal) {
      printf("\n   fila 0: %08x %08x %08x … fila 32: %08x %08x … fila 63: %08x %08x\n",
             px[0], px[1], px[2], px[32 * W], px[32 * W + 32], px[63 * W], px[63 * W + 63]);
   } else {
      printf("%-12s bien\n", nombre);
   }
   return mal != 0;
}

static VkFramebuffer
framebuffer(VkRenderPass rp, VkImageView c, VkImageView z)
{
   VkImageView vs[2] = { c, z };
   VkFramebuffer fb;
   MIRA(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = z ? 2 : 1, .pAttachments = vs, .width = W, .height = H,
        .layers = 1 }, NULL, &fb));
   return fb;
}

static void
empezar_pase_c(VkCommandBuffer cb, VkRenderPass rp, VkFramebuffer fb, uint32_t color, VkSubpassContents cont);

static void
empezar_pase(VkCommandBuffer cb, VkRenderPass rp, VkFramebuffer fb, uint32_t color)
{
   empezar_pase_c(cb, rp, fb, color, VK_SUBPASS_CONTENTS_INLINE);
}

static void
empezar_pase_c(VkCommandBuffer cb, VkRenderPass rp, VkFramebuffer fb, uint32_t color, VkSubpassContents cont)
{
   VkClearValue cv[2];
   cv[0].color = (VkClearColorValue){ { ((color >> 16) & 0xff) / 255.0f, ((color >> 8) & 0xff) / 255.0f,
                                        (color & 0xff) / 255.0f, ((color >> 24) & 0xff) / 255.0f } };
   cv[1].depthStencil = (VkClearDepthStencilValue){ 1.0f, 0 };
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { W, H } }, .clearValueCount = 2,
        .pClearValues = cv }, cont);
}

/* ---- Pruebas ---- */

static int
p_borrado(void)
{
   struct img c = imagen(FMT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, W, H,
                         VK_IMAGE_ASPECT_COLOR_BIT);
   struct buf out = buffer(W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(out.p, 0x55, W * H * 4);
   VkRenderPass rp = render_pass(false);
   VkFramebuffer fb = framebuffer(rp, c.v, VK_NULL_HANDLE);

   VkCommandBuffer cb = empezar();
   empezar_pase(cb, rp, fb, 0xffff0000);
   vkCmdClearAttachments(cb, 1, &(VkClearAttachment){ VK_IMAGE_ASPECT_COLOR_BIT, 0,
                         { .color = { { 0, 1, 0, 1 } } } }, 1,
                         &(VkClearRect){ { { 16, 8 }, { 16, 32 } }, 0, 1 });
   vkCmdEndRenderPass(cb);
   leer(cb, c.i, &out);
   terminar(cb);

   const struct pixel ps[] = {
      { 0, 0, 0xffff0000, 0 }, { 63, 63, 0xffff0000, 0 }, { 15, 20, 0xffff0000, 0 },
      { 16, 8, 0xff00ff00, 0 }, { 31, 39, 0xff00ff00, 0 }, { 32, 20, 0xffff0000, 0 },
      { 20, 40, 0xffff0000, 0 },
   };
   int r = comprobar("borrado", out.p, ps, sizeof(ps) / sizeof(ps[0]));
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   buffer_fin(&out);
   imagen_fin(&c);
   return r;
}

static int
p_geometria(const char *nombre)
{
   const bool z = !strcmp(nombre, "profundidad");
   bool idx = !strcmp(nombre, "indices");
   /* El triángulo 0 va (0,0) → (64,0) → (0,64) en la ventana (Y abajo): en Vulkan es horario */
   const int cara = !strcmp(nombre, "cara_cw") ? 1 : !strcmp(nombre, "cara_ccw") ? 2 : 0;
   /* consulta_sec: la consulta de oclusión empieza en el primario y el draw va en un secundario
    * (inheritedQueries) */
   const bool occ_sec = !strcmp(nombre, "consulta_sec");
   const bool sec = !strcmp(nombre, "secundario") || occ_sec;   /* el dibujo va en un command buffer secundario */
   const bool mez = !strcmp(nombre, "mezcla"), pla = !strcmp(nombre, "plantilla");
   const bool occ = !strcmp(nombre, "consultas") || occ_sec;   /* oclusión del cuadrado (índices) y tiempos */
   if (occ)
      idx = true;
   const int zfmt = pla ? 2 : z ? 1 : 0;
   struct img c = imagen(FMT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, W, H,
                         VK_IMAGE_ASPECT_COLOR_BIT);
   struct img d = { 0 };
   if (z)
      d = imagen(VK_FORMAT_D16_UNORM, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, W, H,
                 VK_IMAGE_ASPECT_DEPTH_BIT);
   if (pla)
      d = imagen(VK_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, W, H,
                 VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
   VkQueryPool qo = VK_NULL_HANDLE, qt = VK_NULL_HANDLE;
   if (occ) {
      MIRA(vkCreateQueryPool(dev, &(VkQueryPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
           .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 1 }, NULL, &qo));
      MIRA(vkCreateQueryPool(dev, &(VkQueryPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
           .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 }, NULL, &qt));
   }
   struct buf out = buffer(W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   struct buf vb = buffer(4096, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   struct buf ib = buffer(256, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
   float *v = vb.p;
   /* 0: triángulo arriba a la izquierda, colores R G B en los vértices
    * 3: triángulo grande rojo; 6: triángulo grande verde (los dos tapan el centro)
    * 9: cuadrado azul en el centro (índices) */
   const float tri[] = {
      -1, -1, 1, 0, 0,   1, -1, 0, 1, 0,   -1, 1, 0, 0, 1,
      -1, -1, 1, 0, 0,   3, -1, 1, 0, 0,   -1, 3, 1, 0, 0,
      -1, -1, 0, 1, 0,   3, -1, 0, 1, 0,   -1, 3, 0, 1, 0,
      -0.5f, -0.5f, 0, 0, 1,   0.5f, -0.5f, 0, 0, 1,   0.5f, 0.5f, 0, 0, 1,   -0.5f, 0.5f, 0, 0, 1,
   };
   memcpy(v, tri, sizeof(tri));
   const uint16_t ind[] = { 9, 10, 11, 9, 11, 12 };
   memcpy(ib.p, ind, sizeof(ind));

   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
        .pPushConstantRanges = &(VkPushConstantRange){ VK_SHADER_STAGE_VERTEX_BIT, 0, 4 } }, NULL, &pl));
   VkRenderPass rp = render_pass(zfmt);
   struct pipe_cfg cfg = { tri_vert, tri_frag, sizeof(tri_vert), sizeof(tri_frag), true, false, z, cara, pl, rp,
                           mez, pla ? 1 : 0 };
   VkPipeline p = tuberia(&cfg), p2 = VK_NULL_HANDLE;
   if (pla) {
      cfg.plantilla = 2;
      p2 = tuberia(&cfg);
   }
   VkFramebuffer fb = framebuffer(rp, c.v, zfmt ? d.v : VK_NULL_HANDLE);

   VkCommandBuffer cb = empezar();
   if (occ) {
      vkCmdResetQueryPool(cb, qo, 0, 1);
      vkCmdResetQueryPool(cb, qt, 0, 2);
      vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qt, 0);
   }
   VkCommandBuffer prim = cb, cb2 = VK_NULL_HANDLE;
   empezar_pase_c(cb, rp, fb, 0xff000000,
                  sec ? VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS : VK_SUBPASS_CONTENTS_INLINE);
   if (sec) {
      MIRA(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
           .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
           .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY, .commandBufferCount = 1 }, &cb2));
      MIRA(vkBeginCommandBuffer(cb2, &(VkCommandBufferBeginInfo){
           .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
           .flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT,
           .pInheritanceInfo = &(VkCommandBufferInheritanceInfo){
              .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .renderPass = rp, .subpass = 0,
              .framebuffer = fb, .occlusionQueryEnable = occ_sec } }));
      cb = cb2;
   }
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   float zv = 0.5f;
   if (mez) {
      /* rojo y luego verde, mezclados al 50 % sobre negro */
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, &zv);
      vkCmdDraw(cb, 3, 1, 3, 0);
      vkCmdDraw(cb, 3, 1, 6, 0);
   } else if (pla) {
      /* el cuadrado escribe 1 en la plantilla; el triángulo rojo grande solo pinta ahí */
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, &zv);
      vkCmdBindIndexBuffer(cb, ib.b, 0, VK_INDEX_TYPE_UINT16);
      vkCmdDrawIndexed(cb, 6, 1, 0, 0, 0);
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p2);
      vkCmdDraw(cb, 3, 1, 3, 0);
   } else if (z) {
      /* lejano (rojo, z 0.7) y cercano (verde, z 0.3) en un orden; luego cercano antes que lejano
       * en la otra mitad no hace falta: con LESS el verde gana siempre */
      zv = 0.3f;
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, &zv);
      vkCmdDraw(cb, 3, 1, 6, 0);
      zv = 0.7f;
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, &zv);
      vkCmdDraw(cb, 3, 1, 3, 0);
   } else if (idx) {
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, &zv);
      vkCmdBindIndexBuffer(cb, ib.b, 0, VK_INDEX_TYPE_UINT16);
      if (occ && !occ_sec)
         vkCmdBeginQuery(cb, qo, 0, 0);
      vkCmdDrawIndexed(cb, 6, 1, 0, 0, 0);
      if (occ && !occ_sec)
         vkCmdEndQuery(cb, qo, 0);
   } else {
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, &zv);
      vkCmdDraw(cb, 3, 1, 0, 0);
   }
   if (sec) {
      MIRA(vkEndCommandBuffer(cb2));
      cb = prim;
      if (occ_sec)
         vkCmdBeginQuery(cb, qo, 0, 0);
      vkCmdExecuteCommands(cb, 1, &cb2);
      if (occ_sec)
         vkCmdEndQuery(cb, qo, 0);
   }
   vkCmdEndRenderPass(cb);
   if (occ)
      vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qt, 1);
   leer(cb, c.i, &out);
   terminar(cb);
   int mal_q = 0;
   if (occ) {
      uint64_t o = 0, t[2] = { 0, 0 };
      MIRA(vkGetQueryPoolResults(dev, qo, 0, 1, 8, &o, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
      MIRA(vkGetQueryPoolResults(dev, qt, 0, 2, 16, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
      if (o != 32 * 32 || !t[0] || t[1] <= t[0]) {
         printf("%-12s MAL: oclusión %llu (quería 1024), tiempos %llu → %llu\n", nombre, (unsigned long long)o,
                (unsigned long long)t[0], (unsigned long long)t[1]);
         mal_q = 1;
      }
      vkDestroyQueryPool(dev, qo, NULL);
      vkDestroyQueryPool(dev, qt, NULL);
   }
   if (cb2)
      vkFreeCommandBuffers(dev, pool, 1, &cb2);

   int r;
   if (mez) {
      const struct pixel ps[] = { { 32, 32, 0xff408000, 2 }, { 2, 2, 0xff408000, 2 } };
      r = comprobar(nombre, out.p, ps, 2);
   } else if (pla) {
      const struct pixel ps[] = { { 32, 32, 0xffff0000, 0 }, { 20, 20, 0xffff0000, 0 }, { 43, 43, 0xffff0000, 0 },
                                  { 4, 4, 0xff000000, 0 }, { 60, 32, 0xff000000, 0 } };
      r = comprobar(nombre, out.p, ps, 5);
   } else if (z) {
      const struct pixel ps[] = { { 32, 32, 0xff00ff00, 0 }, { 2, 2, 0xff00ff00, 0 }, { 60, 60, 0xff00ff00, 0 } };
      r = comprobar(nombre, out.p, ps, 3);
   } else if (idx) {
      const struct pixel ps[] = { { 32, 32, 0xff0000ff, 0 }, { 20, 20, 0xff0000ff, 0 }, { 43, 43, 0xff0000ff, 0 },
                                  { 4, 4, 0xff000000, 0 }, { 60, 32, 0xff000000, 0 } };
      r = comprobar(nombre, out.p, ps, 5) + mal_q;
   } else if (cara == 2) {
      /* horario con frontal antihoraria = trasera: no se dibuja */
      const struct pixel ps[] = { { 2, 2, 0xff000000, 0 }, { 20, 20, 0xff000000, 0 } };
      r = comprobar(nombre, out.p, ps, 2);
   } else {
      /* (0,0) casi rojo; (62,1) casi verde; (1,62) casi azul; (60,60) fondo negro */
      const struct pixel ps[] = { { 0, 0, 0xffff0000, 12 }, { 62, 0, 0xff00ff00, 12 },
                                  { 0, 62, 0xff0000ff, 12 }, { 60, 60, 0xff000000, 0 },
                                  { 40, 40, 0xff000000, 0 } };
      r = comprobar(nombre, out.p, ps, 5);
   }

   vkDestroyPipeline(dev, p, NULL);
   if (p2)
      vkDestroyPipeline(dev, p2, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   buffer_fin(&out);
   buffer_fin(&vb);
   buffer_fin(&ib);
   imagen_fin(&c);
   if (zfmt)
      imagen_fin(&d);
   return r;
}

/* modo 0: imagen con sampler; 1: sampler inmutable; 2: imagen y sampler por separado; 3: texel buffer */
static int
p_textura(const char *nombre, int modo)
{
   struct img c = imagen(FMT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, W, H,
                         VK_IMAGE_ASPECT_COLOR_BIT);
   struct img t = imagen(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         4, 4, VK_IMAGE_ASPECT_COLOR_BIT);
   struct buf out = buffer(W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   struct buf up = buffer(4 * 4 * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                     VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT);
   struct buf ub = buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);

   /* textura 4×4 (RGBA en memoria): cuadrantes rojo, verde / azul, blanco */
   uint32_t *tp = up.p;
   for (int y = 0; y < 4; y++)
      for (int x = 0; x < 4; x++)
         tp[y * 4 + x] = y < 2 ? (x < 2 ? 0xff0000ff : 0xff00ff00) : (x < 2 ? 0xffff0000 : 0xffffffff);
   /* dos triángulos que cubren todo, uv 0..1 */
   float *u = ub.p;
   const float pos[6][4] = { { -1, -1, 0.5, 1 }, { 1, -1, 0.5, 1 }, { -1, 1, 0.5, 1 },
                             { 1, -1, 0.5, 1 }, { 1, 1, 0.5, 1 }, { -1, 1, 0.5, 1 } };
   const float uv[6][4] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
   memcpy(u, pos, sizeof(pos));
   memcpy(u + 24, uv, sizeof(uv));

   VkSampler smp;
   MIRA(vkCreateSampler(dev, &(VkSamplerCreateInfo){ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.25f }, NULL, &smp));
   VkDescriptorSetLayoutBinding binds[3] = {
      { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL },
      { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
        modo == 1 ? &smp : NULL },
      { 2, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
   };
   if (modo == 2)
      binds[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
   if (modo == 3)
      binds[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
   VkBufferView bv = VK_NULL_HANDLE;
   if (modo == 3)
      MIRA(vkCreateBufferView(dev, &(VkBufferViewCreateInfo){ .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
           .buffer = up.b, .format = VK_FORMAT_R8G8B8A8_UNORM, .offset = 0, .range = VK_WHOLE_SIZE }, NULL, &bv));
   VkDescriptorSetLayout dsl;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = modo == 2 ? 3 : 2,
        .pBindings = binds }, NULL, &dsl));
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl },
        NULL, &pl));
   VkDescriptorPool dp;
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 5,
        .pPoolSizes = (VkDescriptorPoolSize[]){ { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1 },
                                                { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 },
                                                { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1 },
                                                { VK_DESCRIPTOR_TYPE_SAMPLER, 1 },
                                                { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1 } } },
        NULL, &dp));
   VkDescriptorSet ds;
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &dsl }, &ds));
   /* con sampler inmutable el que se escribe (ninguno) no cuenta */
   vkUpdateDescriptorSets(dev, modo == 2 ? 3 : 2, (VkWriteDescriptorSet[]){
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        .pBufferInfo = &(VkDescriptorBufferInfo){ ub.b, 0, 256 } },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 1, .descriptorCount = 1,
        .descriptorType = binds[1].descriptorType,
        .pImageInfo = &(VkDescriptorImageInfo){ modo == 0 ? smp : VK_NULL_HANDLE, t.v,
                                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
        .pTexelBufferView = &bv },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 2, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
        .pImageInfo = &(VkDescriptorImageInfo){ smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED } },
   }, 0, NULL);

   VkRenderPass rp = render_pass(false);
   struct pipe_cfg cfg = { tex_vert, modo == 2 ? texsep_frag : modo == 3 ? texbuf_frag : tex_frag,
                           sizeof(tex_vert),
                           modo == 2 ? sizeof(texsep_frag) : modo == 3 ? sizeof(texbuf_frag) : sizeof(tex_frag),
                           false, false, false, 0, pl, rp };
   VkPipeline p = tuberia(&cfg);
   VkFramebuffer fb = framebuffer(rp, c.v, VK_NULL_HANDLE);

   VkCommandBuffer cb = empezar();
   vkCmdCopyBufferToImage(cb, up.b, t.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                          &(VkBufferImageCopy){ .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                                .imageExtent = { 4, 4, 1 } });
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                        0, 0, NULL, 0, NULL, 0, NULL);
   empezar_pase(cb, rp, fb, 0xff808080);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &ds, 0, NULL);
   vkCmdDraw(cb, 6, 1, 0, 0);
   vkCmdEndRenderPass(cb);
   leer(cb, c.i, &out);
   terminar(cb);

   const struct pixel ps[] = { { 8, 8, 0xffff0000, 0 }, { 56, 8, 0xff00ff00, 0 },
                               { 8, 56, 0xff0000ff, 0 }, { 56, 56, 0xffffffff, 0 } };
   int r = comprobar(nombre, out.p, ps, 4);

   vkDestroyPipeline(dev, p, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorPool(dev, dp, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   vkDestroySampler(dev, smp, NULL);
   if (bv)
      vkDestroyBufferView(dev, bv, NULL);
   buffer_fin(&out);
   buffer_fin(&up);
   buffer_fin(&ub);
   imagen_fin(&c);
   imagen_fin(&t);
   return r;
}

/* Patrón 4×4 (RGBA en memoria): cuadrantes rojo, verde / azul, blanco, subido a una imagen en mosaico */
static struct img
textura_4x4(VkCommandBuffer cb, struct buf *up)
{
   struct img t = imagen(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 4, 4, VK_IMAGE_ASPECT_COLOR_BIT);
   uint32_t *tp = up->p;
   for (int y = 0; y < 4; y++)
      for (int x = 0; x < 4; x++)
         tp[y * 4 + x] = y < 2 ? (x < 2 ? 0xff0000ff : 0xff00ff00) : (x < 2 ? 0xffff0000 : 0xffffffff);
   vkCmdCopyBufferToImage(cb, up->b, t.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                          &(VkBufferImageCopy){ .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                                .imageExtent = { 4, 4, 1 } });
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        0, 0, NULL, 0, NULL, 0, NULL);
   return t;
}

/* BlitImage 4×4 RGBA8 → 64×64 BGRA8 (escala ×16, convierte el formato); espejo: destino al revés en X */
static int
p_blit(const char *nombre, bool espejo)
{
   struct img c = imagen(FMT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                         VK_IMAGE_USAGE_TRANSFER_DST_BIT, W, H, VK_IMAGE_ASPECT_COLOR_BIT);
   struct buf out = buffer(W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   struct buf up = buffer(64, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);

   VkCommandBuffer cb = empezar();
   struct img t = textura_4x4(cb, &up);
   VkImageBlit b = {
      .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
      .srcOffsets = { { 0, 0, 0 }, { 4, 4, 1 } },
      .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
      .dstOffsets = { { espejo ? W : 0, 0, 0 }, { espejo ? 0 : W, H, 1 } },
   };
   vkCmdBlitImage(cb, t.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  1, &b, VK_FILTER_NEAREST);
   leer(cb, c.i, &out);
   terminar(cb);

   uint32_t R = 0xffff0000, G = 0xff00ff00, B = 0xff0000ff, Wh = 0xffffffff;
   const struct pixel ps[] = { { 8, 8, espejo ? G : R, 0 }, { 56, 8, espejo ? R : G, 0 },
                               { 8, 56, espejo ? Wh : B, 0 }, { 56, 56, espejo ? B : Wh, 0 },
                               { 0, 0, espejo ? G : R, 0 }, { 63, 63, espejo ? B : Wh, 0 } };
   int r = comprobar(nombre, out.p, ps, 6);
   buffer_fin(&out);
   buffer_fin(&up);
   imagen_fin(&c);
   imagen_fin(&t);
   return r;
}

/* ClearColorImage fuera de un render pass */
static int
p_limpiar(void)
{
   struct img c = imagen(FMT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                         VK_IMAGE_USAGE_TRANSFER_DST_BIT, W, H, VK_IMAGE_ASPECT_COLOR_BIT);
   struct buf out = buffer(W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   VkCommandBuffer cb = empezar();
   vkCmdClearColorImage(cb, c.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        &(VkClearColorValue){ { 0, 0, 1, 1 } }, 1,
                        &(VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 });
   leer(cb, c.i, &out);
   terminar(cb);
   const struct pixel ps[] = { { 0, 0, 0xff0000ff, 0 }, { 63, 63, 0xff0000ff, 0 }, { 30, 40, 0xff0000ff, 0 } };
   int r = comprobar("limpiar", out.p, ps, 3);
   buffer_fin(&out);
   imagen_fin(&c);
   return r;
}

/* Eventos: los pone un command buffer y los ve la CPU */
static int
p_evento(void)
{
   VkEvent ev;
   MIRA(vkCreateEvent(dev, &(VkEventCreateInfo){ .sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO }, NULL, &ev));
   int mal = vkGetEventStatus(dev, ev) != VK_EVENT_RESET;
   VkCommandBuffer cb = empezar();
   vkCmdSetEvent(cb, ev, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
   terminar(cb);
   mal += vkGetEventStatus(dev, ev) != VK_EVENT_SET;
   cb = empezar();
   vkCmdResetEvent(cb, ev, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
   terminar(cb);
   mal += vkGetEventStatus(dev, ev) != VK_EVENT_RESET;
   vkSetEvent(dev, ev);
   mal += vkGetEventStatus(dev, ev) != VK_EVENT_SET;
   vkDestroyEvent(dev, ev, NULL);
   printf("%-12s %s\n", "evento", mal ? "MAL" : "bien");
   return mal != 0;
}

/* Instancias: firstInstance, atributo por instancia, gl_InstanceIndex y gl_VertexIndex con firstVertex.
 * modo 0: vkCmdDraw; 1: vkCmdDrawIndexed (vertexOffset); 2: vkCmdDrawIndirect; 3: vkCmdDrawIndexedIndirect */
static int
p_instancias(const char *nombre, int modo)
{
   struct img c = imagen(FMT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, W, H,
                         VK_IMAGE_ASPECT_COLOR_BIT);
   struct buf out = buffer(W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   struct buf vb = buffer(256, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   struct buf ib = buffer(256, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
   struct buf ind = buffer(256, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
   const float colores[4][3] = { { 1, 1, 1 }, { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
   memcpy(vb.p, colores, sizeof(colores));
   const uint16_t ind16[6] = { 0, 1, 2, 3, 4, 5 };
   memcpy(ib.p, ind16, sizeof(ind16));
   /* VkDrawIndirectCommand {6, 2, 6, 1} y VkDrawIndexedIndirectCommand {6, 2, 0, 6, 1}; detrás de cada uno
    * otro que pinta la columna 3 (instancia 3), solo para DrawIndirectCount; las cuentas en 128 (1) y 132 (2) */
   const uint32_t args[] = { 6, 2, 6, 1, 6, 1, 6, 3, 6, 2, 0, 6, 1, 6, 1, 0, 6, 3 };
   memcpy(ind.p, args, sizeof(args));
   ((uint32_t *)ind.p)[32] = 1;
   ((uint32_t *)ind.p)[33] = 2;

   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }, NULL, &pl));
   VkRenderPass rp = render_pass(false);
   struct pipe_cfg cfg = { inst_vert, tri_frag, sizeof(inst_vert), sizeof(tri_frag), false, true, false, 0, pl, rp };
   VkPipeline p = tuberia(&cfg);
   VkFramebuffer fb = framebuffer(rp, c.v, VK_NULL_HANDLE);

   VkCommandBuffer cb = empezar();
   empezar_pase(cb, rp, fb, 0xff000000);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   vkCmdBindIndexBuffer(cb, ib.b, 0, VK_INDEX_TYPE_UINT16);
   switch (modo) {
   case 0: vkCmdDraw(cb, 6, 2, 6, 1); break;
   case 1: vkCmdDrawIndexed(cb, 6, 2, 0, 6, 1); break;
   case 2: vkCmdDrawIndirect(cb, ind.b, 0, 1, 16); break;
   case 3: vkCmdDrawIndexedIndirect(cb, ind.b, 32, 1, 20); break;
   case 4: draw_indirect_count(cb, ind.b, 0, ind.b, 128, 2, 16); break;          /* cuenta 1: solo el primero */
   case 5: draw_indexed_indirect_count(cb, ind.b, 32, ind.b, 132, 3, 20); break;  /* cuenta 2 */
   }
   vkCmdEndRenderPass(cb);
   leer(cb, c.i, &out);
   terminar(cb);

   /* columnas de 16 px: 0 negra, 1 roja (instancia 1), 2 verde (instancia 2), 3 negra */
   const struct pixel ps[] = { { 8, 32, 0xff000000, 0 }, { 24, 32, 0xffff0000, 0 },
                               { 40, 32, 0xff00ff00, 0 }, { 56, 32, modo == 5 ? 0xff0000ff : 0xff000000, 0 } };
   int r = comprobar(nombre, out.p, ps, 4);
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   buffer_fin(&out);
   buffer_fin(&vb);
   buffer_fin(&ib);
   buffer_fin(&ind);
   imagen_fin(&c);
   return r;
}

/* Tipos de textura: 0 cubo, 1 3D, 2 array 2D, 3 1D, 4 BC1 8×8 (2×2 bloques lisos), 7 cubo sin costuras (lineal
 * junto a la arista +X/+Z: mitad rojo, mitad amarillo).
 * Cada cuadrante (32×32) lee una cara/rebanada/capa/texel/bloque */
static int
p_tipos(const char *nombre, int modo)
{
   /* ARGB (como se lee el destino BGRA) */
   const uint32_t pal[6] = { 0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff, 0xffffff00, 0xffff00ff };
   /* modos: 0 cubo, 1 3D, 2 array, 3 1D, 4 BC1, 5 array de cubos, 6 textureGather, 7 costuras */
   static const VkImageType tipos[8] = { VK_IMAGE_TYPE_2D, VK_IMAGE_TYPE_3D, VK_IMAGE_TYPE_2D, VK_IMAGE_TYPE_1D,
                                         VK_IMAGE_TYPE_2D, VK_IMAGE_TYPE_2D, VK_IMAGE_TYPE_2D, VK_IMAGE_TYPE_2D };
   static const VkImageViewType vistas[8] = { VK_IMAGE_VIEW_TYPE_CUBE, VK_IMAGE_VIEW_TYPE_3D,
                                              VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_1D,
                                              VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY,
                                              VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE };
   const VkFormat tf = modo == 4 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK : VK_FORMAT_R8G8B8A8_UNORM;
   const uint32_t capas = modo == 0 || modo == 7 ? 6 : modo == 5 ? 12 : modo == 2 ? 4 : 1;
   const VkExtent3D ext = modo == 3 ? (VkExtent3D){ 4, 1, 1 } : modo == 4 ? (VkExtent3D){ 8, 8, 1 } :
                          (VkExtent3D){ 4, 4, modo == 1 ? 4 : 1 };

   struct img c = imagen(FMT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, W, H,
                         VK_IMAGE_ASPECT_COLOR_BIT);
   struct buf out = buffer(W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   struct buf ub = buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   struct buf up = buffer(12 * 64, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);

   /* RGBA en memoria: R y B cambiados respecto a ARGB */
   uint32_t *tp = up.p;
   for (uint32_t k = 0; k < 12 * 16; k++) {
      /* en el array de cubos el segundo cubo va con la paleta desplazada una cara */
      uint32_t l = k / 16, v = pal[modo == 3 ? k % 6 : modo == 5 ? (l + l / 6) % 6 : l % 6];
      tp[k] = (v & 0xff00ff00) | ((v >> 16) & 0xff) | ((v & 0xff) << 16);
      if (modo == 6)   /* rojo = 16 × índice del texel, verde = rojo + 1 */
         tp[k] = 0xff000000 | ((16 * (k % 16) + 1) << 8) | (16 * (k % 16));
   }
   if (modo == 4) {
      /* bloques BC1: color0 (565), color1 = 0, índices 0 → todo color0. Rojo, verde / azul, blanco */
      const uint16_t c565[4] = { 0xf800, 0x07e0, 0x001f, 0xffff };
      for (int k = 0; k < 4; k++) {
         tp[2 * k] = c565[k];
         tp[2 * k + 1] = 0;
      }
   }
   float *u = ub.p;
   const float pos[6][4] = { { -1, -1, 0.5, 1 }, { 1, -1, 0.5, 1 }, { -1, 1, 0.5, 1 },
                             { 1, -1, 0.5, 1 }, { 1, 1, 0.5, 1 }, { -1, 1, 0.5, 1 } };
   memcpy(u, pos, sizeof(pos));
   const float uv[6][4] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
   memcpy(u + 24, uv, sizeof(uv));

   struct img t;
   MIRA(vkCreateImage(dev, &(VkImageCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = modo == 0 || modo == 5 || modo == 7 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
        .imageType = tipos[modo], .format = tf, .extent = ext, .mipLevels = 1,
        .arrayLayers = capas, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT }, NULL, &t.i));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, t.i, &req);
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) },
        NULL, &t.m));
   MIRA(vkBindImageMemory(dev, t.i, t.m, 0));
   MIRA(vkCreateImageView(dev, &(VkImageViewCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = t.i, .viewType = vistas[modo], .format = tf,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, capas } }, NULL, &t.v));

   VkSampler smp;
   MIRA(vkCreateSampler(dev, &(VkSamplerCreateInfo){ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = modo == 7 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = modo == 7 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.25f }, NULL, &smp));
   VkDescriptorSetLayoutBinding binds[2] = {
      { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL },
      { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
   };
   VkDescriptorSetLayout dsl;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = binds },
        NULL, &dsl));
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl },
        NULL, &pl));
   VkDescriptorPool dp;
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2,
        .pPoolSizes = (VkDescriptorPoolSize[]){ { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1 },
                                                { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 } } },
        NULL, &dp));
   VkDescriptorSet ds;
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &dsl }, &ds));
   vkUpdateDescriptorSets(dev, 2, (VkWriteDescriptorSet[]){
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        .pBufferInfo = &(VkDescriptorBufferInfo){ ub.b, 0, 256 } },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 1, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &(VkDescriptorImageInfo){ smp, t.v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } },
   }, 0, NULL);

   static const uint32_t *fs[8] = { cubo_frag, tex3d_frag, arr_frag, tex1d_frag, tex_frag, cuboarr_frag,
                                    gather_frag, cubo_borde_frag };
   static const size_t fs_tam[8] = { sizeof(cubo_frag), sizeof(tex3d_frag), sizeof(arr_frag), sizeof(tex1d_frag),
                                     sizeof(tex_frag), sizeof(cuboarr_frag), sizeof(gather_frag),
                                     sizeof(cubo_borde_frag) };
   VkRenderPass rp = render_pass(false);
   struct pipe_cfg cfg = { tex_vert, fs[modo], sizeof(tex_vert), fs_tam[modo], false, false, false, 0, pl, rp };
   VkPipeline p = tuberia(&cfg);
   VkFramebuffer fb = framebuffer(rp, c.v, VK_NULL_HANDLE);

   VkCommandBuffer cb = empezar();
   vkCmdCopyBufferToImage(cb, up.b, t.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                          &(VkBufferImageCopy){ .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, capas },
                                                .imageExtent = ext });
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                        0, 0, NULL, 0, NULL, 0, NULL);
   empezar_pase(cb, rp, fb, 0xff808080);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &ds, 0, NULL);
   vkCmdDraw(cb, 6, 1, 0, 0);
   vkCmdEndRenderPass(cb);
   leer(cb, c.i, &out);
   terminar(cb);

   /* cubo: +X cara 0, -Y cara 3, +Z cara 4, -Z cara 5; el resto: 0, 1, 2, 3 */
   uint32_t e[4] = { pal[0], modo == 0 ? pal[3] : pal[1], modo == 0 ? pal[4] : pal[2],
                     modo == 0 ? pal[5] : pal[3] };
   if (modo == 5) {   /* (cubo 0, +X), (cubo 1, +X) / (cubo 0, -Y), (cubo 1, -Z) */
      e[0] = pal[0];
      e[1] = pal[1];
      e[2] = pal[3];
      e[3] = pal[0];
   } else if (modo == 6) {   /* (i0,j1), (i1,j1), (i1,j0), (i0,j0) → R, G, B, A, leído como ARGB */
      e[0] = 0x5090a060;
      e[1] = 0x00405010;
      e[2] = 0x61a1b171;   /* verde = rojo + 1 */
      e[3] = 0x40809050;
   }
   int tol = 0;
   if (modo == 7) {
      e[0] = e[1] = e[2] = e[3] = 0xffff7f00;
      tol = 8;
   }
   const struct pixel ps[] = { { 16, 16, e[0], tol }, { 48, 16, e[1], tol }, { 16, 48, e[2], tol },
                               { 48, 48, e[3], tol } };
   int r = comprobar(nombre, out.p, ps, 4);

   vkDestroyPipeline(dev, p, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorPool(dev, dp, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   vkDestroySampler(dev, smp, NULL);
   buffer_fin(&out);
   buffer_fin(&up);
   buffer_fin(&ub);
   imagen_fin(&c);
   imagen_fin(&t);
   return r;
}

/* Sin gdb en el Mac: la pila al caerse, para traducirla con addr2line en el PC de desarrollo */
static void
al_caer_ctx(int sig, siginfo_t *si, void *ctx)
{
   ucontext_t *uc = ctx;
   void **sp = (void **)uc->uc_mcontext.gregs[REG_RSP];
   void *rip = (void *)uc->uc_mcontext.gregs[REG_RIP];
   Dl_info di;
   if (dladdr(rip, &di) && di.dli_fname)
      fprintf(stderr, "señal %d en %s +0x%lx\n", sig, di.dli_fname,
              (unsigned long)((char *)rip - (char *)di.dli_fbase));
   for (int i = 0; i < 8; i++) {
      if (dladdr(sp[i], &di) && di.dli_fname)
         fprintf(stderr, "  pila[%d] %s +0x%lx\n", i, di.dli_fname,
                 (unsigned long)((char *)sp[i] - (char *)di.dli_fbase));
   }
   void *pila[32];
   int n = backtrace(pila, 32);
   backtrace_symbols_fd(pila, n, 2);
   _exit(128 + sig);
}

int
main(int argc, char **argv)
{
   struct sigaction sa = { .sa_flags = SA_SIGINFO | SA_RESETHAND };
   sa.sa_sigaction = al_caer_ctx;
   sigaction(SIGSEGV, &sa, NULL);
   sigaction(SIGABRT, &sa, NULL);

   VkInstance inst;
   MIRA(vkCreateInstance(&(VkInstanceCreateInfo){ .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &(VkApplicationInfo){ .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                                  .apiVersion = VK_API_VERSION_1_0 } }, NULL, &inst));
   uint32_t n = 1;
   VkPhysicalDevice pd;
   vkEnumeratePhysicalDevices(inst, &n, &pd);
   if (!n) {
      fprintf(stderr, "sin dispositivos\n");
      return 1;
   }
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);
   float prio = 1;
   MIRA(vkCreateDevice(pd, &(VkDeviceCreateInfo){ .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
           .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio },
        .pEnabledFeatures = &(VkPhysicalDeviceFeatures){ .imageCubeArray = true, .inheritedQueries = true,
                                                         .shaderImageGatherExtended = true },
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = (const char *[]){ VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME } },
        NULL, &dev));
   draw_indirect_count = (PFN_vkCmdDrawIndirectCountKHR)vkGetDeviceProcAddr(dev, "vkCmdDrawIndirectCountKHR");
   draw_indexed_indirect_count =
      (PFN_vkCmdDrawIndexedIndirectCountKHR)vkGetDeviceProcAddr(dev, "vkCmdDrawIndexedIndirectCountKHR");
   vkGetDeviceQueue(dev, 0, 0, &q);
   MIRA(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO },
        NULL, &pool));

   int fallos = 0;
   const char *solo = argc > 1 ? argv[1] : NULL;
#define SI(n) (!solo || !strcmp(solo, n))
   if (SI("borrado")) fallos += p_borrado();
   if (SI("triangulo")) fallos += p_geometria("triangulo");
   if (SI("profundidad")) fallos += p_geometria("profundidad");
   if (SI("indices")) fallos += p_geometria("indices");
   if (SI("textura")) fallos += p_textura("textura", 0);
   if (SI("inmutable")) fallos += p_textura("inmutable", 1);
   if (SI("separados")) fallos += p_textura("separados", 2);
   if (SI("texel")) fallos += p_textura("texel", 3);
   if (SI("blit")) fallos += p_blit("blit", false);
   if (SI("blit_espejo")) fallos += p_blit("blit_espejo", true);
   if (SI("limpiar")) fallos += p_limpiar();
   if (SI("evento")) fallos += p_evento();
   if (SI("secundario")) fallos += p_geometria("secundario");
   if (SI("instancias")) fallos += p_instancias("instancias", 0);
   if (SI("inst_indices")) fallos += p_instancias("inst_indices", 1);
   if (SI("indirecto")) fallos += p_instancias("indirecto", 2);
   if (SI("indirecto_idx")) fallos += p_instancias("indirecto_idx", 3);
   if (SI("ind_cuenta")) fallos += p_instancias("ind_cuenta", 4);
   if (SI("ind_cuenta_idx")) fallos += p_instancias("ind_cuenta_idx", 5);
   if (SI("mezcla")) fallos += p_geometria("mezcla");
   if (SI("plantilla")) fallos += p_geometria("plantilla");
   if (SI("consultas")) fallos += p_geometria("consultas");
   if (SI("consulta_sec")) fallos += p_geometria("consulta_sec");
   if (SI("cubo")) fallos += p_tipos("cubo", 0);
   if (SI("costuras")) fallos += p_tipos("costuras", 7);
   if (SI("tex3d")) fallos += p_tipos("tex3d", 1);
   if (SI("array")) fallos += p_tipos("array", 2);
   if (SI("tex1d")) fallos += p_tipos("tex1d", 3);
   if (SI("bc1")) fallos += p_tipos("bc1", 4);
   if (SI("cubo_array")) fallos += p_tipos("cubo_array", 5);
   if (SI("gather")) fallos += p_tipos("gather", 6);
   if (SI("cara_cw")) fallos += p_geometria("cara_cw");
   if (SI("cara_ccw")) fallos += p_geometria("cara_ccw");

   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   printf("RESULTADO: %s\n", fallos ? "hay fallos" : "todo bien");
   return fallos != 0;
}
