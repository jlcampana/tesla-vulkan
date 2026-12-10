/*
 * Shaders de geometría.
 *
 *   ./geometria [prueba...]   sin argumentos, todas:
 *   pasar         triángulo que pasa por el GS (color girado en el GS)
 *   cuadros       puntos → cuadrados (triangle_strip de 4 vértices)
 *   lineas        puntos → líneas horizontales (line_strip)
 *   primid        gl_PrimitiveIDIn → gl_PrimitiveID → FS
 *   primid_sin_gs gl_PrimitiveID en el FS sin GS
 *   tam_punto     gl_PointSize escrito en el GS (shaderTessellationAndGeometryPointSize)
 *   capas         gl_Layer: el triángulo en las dos capas de un array, con color distinto
 *   adyacencia    triangles_adjacency: vértices 0, 2, 4 y color del 1
 *   empuje        constantes de empuje y UBO en el GS
 *   invocaciones  invocations = 4 (gl_InvocationID)
 *   sin_gs        el mismo command buffer dibuja con GS y luego sin él
 *   viewports     gl_ViewportIndex con 4 viewports (uno por cuadrante) y scissor propio en el último
 *   multiview     render pass con viewMask 0b101 (sin GS): gl_ViewIndex en el VS, borrado y ClearAttachments
 *   estadisticas  consulta de estadísticas del pipeline (las 11) alrededor de cuadros
 * SPDX-License-Identifier: MIT
 */
#define L 64
#include "comun.h"

#include "geo_vert.spv.h"
#include "geo_frag.spv.h"
#include "geo_prim_frag.spv.h"
#include "geo_pasar_geom.spv.h"
#include "geo_cuadro_geom.spv.h"
#include "geo_linea_geom.spv.h"
#include "geo_prim_geom.spv.h"
#include "geo_capas_geom.spv.h"
#include "geo_ady_geom.spv.h"
#include "geo_empuje_geom.spv.h"
#include "geo_invoc_geom.spv.h"
#include "geo_tampunto_geom.spv.h"
#include "geo_vp_geom.spv.h"
#include "geo_mv_vert.spv.h"

#define RGBA8 VK_FORMAT_R8G8B8A8_UNORM
#define SPV(n) n, sizeof(n)

static bool
pedida(int argc, char **argv, const char *n)
{
   for (int i = 1; i < argc; i++)
      if (!strcmp(argv[i], n))
         return true;
   return false;
}

static VkDescriptorSetLayout dsl;
static VkPipelineLayout pl;
/* viewports y scissors de las tuberías (uno que cubre todo, salvo en «viewports») */
static uint32_t n_vp = 1;
static VkViewport vps[4] = { { 0, 0, L, L, 0, 1 } };
static VkRect2D scs[4] = { { { 0, 0 }, { L, L } } };
/* multiview: máscara de vistas del render pass (0 = sin multiview) y VS de las tuberías */
static uint32_t mv_mask;
static const uint32_t *vs_spv = geo_vert;
static size_t vs_tam = sizeof(geo_vert);

static VkPipeline
tuberia_g(const uint32_t *gs, size_t gs_tam, const uint32_t *fs, size_t fs_tam, VkPrimitiveTopology top,
          VkRenderPass rp)
{
   VkShaderModule v = modulo(vs_spv, vs_tam), f = modulo(fs, fs_tam);
   VkShaderModule g = gs ? modulo(gs, gs_tam) : VK_NULL_HANDLE;
   VkPipelineShaderStageCreateInfo st[3] = {
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = v, .pName = "main" },
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = f, .pName = "main" },
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_GEOMETRY_BIT, .module = g, .pName = "main" },
   };
   VkPipeline p;
   MIRA(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &(VkGraphicsPipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = gs ? 3 : 2, .pStages = st,
        .pVertexInputState = &(VkPipelineVertexInputStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
           .vertexBindingDescriptionCount = 1,
           .pVertexBindingDescriptions = &(VkVertexInputBindingDescription){ 0, 16, VK_VERTEX_INPUT_RATE_VERTEX },
           .vertexAttributeDescriptionCount = 1,
           .pVertexAttributeDescriptions = &(VkVertexInputAttributeDescription){
              0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 } },
        .pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = top },
        .pViewportState = &(VkPipelineViewportStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = n_vp,
           .pViewports = vps, .scissorCount = n_vp, .pScissors = scs },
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
   if (g)
      vkDestroyShaderModule(dev, g, NULL);
   return p;
}

/* buffer de vértices: n vértices (x, y, z, w) */
static struct buf
vertices(unsigned n, const float (*v)[4])
{
   struct buf b = buffer(n * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   memcpy(b.p, v, n * 16);
   return b;
}

/* Un destino de L x L (con «capas» capas), un render pass que lo borra a negro y un framebuffer */
struct destino {
   VkImage i;
   VkDeviceMemory m;
   VkImageView v;
   VkRenderPass rp;
   VkFramebuffer fb;
   uint32_t capas;
};

static struct destino
destino(uint32_t capas)
{
   struct destino d = { .capas = capas };
   MIRA(vkCreateImage(dev, &(VkImageCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = RGBA8, .extent = { L, L, 1 }, .mipLevels = 1,
        .arrayLayers = capas, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT }, NULL, &d.i));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, d.i, &req);
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) },
        NULL, &d.m));
   MIRA(vkBindImageMemory(dev, d.i, d.m, 0));
   MIRA(vkCreateImageView(dev, &(VkImageViewCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = d.i, .viewType = capas > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
        .format = RGBA8, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, capas } }, NULL, &d.v));
   if (mv_mask) {
      MIRA(vkCreateRenderPass(dev, &(VkRenderPassCreateInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
           .pNext = &(VkRenderPassMultiviewCreateInfo){
              .sType = VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO, .subpassCount = 1,
              .pViewMasks = &mv_mask },
           .attachmentCount = 1, .pAttachments = &(VkAttachmentDescription){ 0, RGBA8, VK_SAMPLE_COUNT_1_BIT,
              VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
              VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
              VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL },
           .subpassCount = 1, .pSubpasses = &(VkSubpassDescription){
              .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
              .pColorAttachments = &(VkAttachmentReference){ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL } } },
           NULL, &d.rp));
   } else {
      d.rp = render_pass(RGBA8, true);
   }
   MIRA(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = d.rp, .attachmentCount = 1, .pAttachments = &d.v, .width = L, .height = L,
        .layers = mv_mask ? 1 : capas }, NULL, &d.fb));
   return d;
}

static void
destino_fin(struct destino *d)
{
   vkDestroyFramebuffer(dev, d->fb, NULL);
   vkDestroyRenderPass(dev, d->rp, NULL);
   vkDestroyImageView(dev, d->v, NULL);
   vkDestroyImage(dev, d->i, NULL);
   vkFreeMemory(dev, d->m, NULL);
}

static void
empezar_rp(VkCommandBuffer cb, const struct destino *d)
{
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = d->rp, .framebuffer = d->fb, .renderArea = { { 0, 0 }, { L, L } }, .clearValueCount = 1,
        .pClearValues = &(VkClearValue){ .color = { { 0, 0, 0, 0 } } } }, VK_SUBPASS_CONTENTS_INLINE);
}

/* acaba el render pass y copia todas las capas a un buffer (capa tras capa) */
static struct buf
leer(VkCommandBuffer cb, const struct destino *d)
{
   vkCmdEndRenderPass(cb);
   struct buf b = buffer(L * L * 4 * d->capas, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(b.p, 0xcd, L * L * 4 * d->capas);
   vkCmdCopyImageToBuffer(cb, d->i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.b, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, d->capas },
                          .imageExtent = { L, L, 1 } });
   return b;
}

static int malos;
static char primero[160];

#define FALLO(...) do { if (!malos++) snprintf(primero, sizeof(primero), __VA_ARGS__); } while (0)

static uint32_t
rgba(float r, float g, float b, float a)
{
   return (uint32_t)lrintf(r * 255) | (uint32_t)lrintf(g * 255) << 8 | (uint32_t)lrintf(b * 255) << 16 |
          (uint32_t)lrintf(a * 255) << 24;
}

static bool
parecido(uint32_t a, uint32_t b)
{
   for (int c = 0; c < 4; c++)
      if (abs((int)((a >> (8 * c)) & 0xff) - (int)((b >> (8 * c)) & 0xff)) > 1)
         return false;
   return true;
}

/* mira el píxel (x, y) de la capa */
static void
mirar(const struct buf *b, int capa, int x, int y, uint32_t quiero)
{
   uint32_t v = ((const uint32_t *)b->p)[capa * L * L + y * L + x];
   if (!parecido(v, quiero))
      FALLO("capa %d (%d,%d) = %08x, quería %08x", capa, x, y, v, quiero);
}

static int
resultado(const char *nombre)
{
   if (malos)
      printf("%-13s MAL: %d fallos; el primero %s\n", nombre, malos, primero);
   else
      printf("%-13s bien\n", nombre);
   int r = malos ? 1 : 0;
   malos = 0;
   return r;
}

/* estadisticas: si hay pool, dibujar() pone el draw dentro de la consulta 0 y copia el resultado a est_copia */
static VkQueryPool est_pool;
static struct buf est_copia;

/* Dibuja n vértices con el GS dado en un destino de «capas» capas y devuelve lo leído */
static struct buf
dibujar(const uint32_t *gs, size_t gs_tam, const uint32_t *fs, size_t fs_tam, VkPrimitiveTopology top,
        unsigned n, const float (*v)[4], uint32_t capas, VkDescriptorSet ds, const float *empuje)
{
   struct destino d = destino(capas);
   VkPipeline p = tuberia_g(gs, gs_tam, fs, fs_tam, top, d.rp);
   struct buf vb = vertices(n, v);
   VkCommandBuffer cb = empezar();
   if (est_pool)
      vkCmdResetQueryPool(cb, est_pool, 0, 1);
   empezar_rp(cb, &d);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   if (ds)
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &ds, 0, NULL);
   if (empuje)
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_GEOMETRY_BIT, 0, 16, empuje);
   if (est_pool)
      vkCmdBeginQuery(cb, est_pool, 0, 0);
   vkCmdDraw(cb, n, 1, 0, 0);
   if (est_pool)
      vkCmdEndQuery(cb, est_pool, 0);
   struct buf b = leer(cb, &d);
   if (est_pool)
      vkCmdCopyQueryPoolResults(cb, est_pool, 0, 1, est_copia.b, 0, 48, VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
   terminar(cb);
   vkDestroyPipeline(dev, p, NULL);
   buffer_fin(&vb);
   destino_fin(&d);
   return b;
}

/* triángulo que cubre todo */
static const float todo[3][4] = { { -1, -1, 0, 0.2f }, { 3, -1, 0, 0.2f }, { -1, 3, 0, 0.2f } };

static int
p_pasar(void)
{
   struct buf b = dibujar(SPV(geo_pasar_geom), SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 3, todo, 1,
                          VK_NULL_HANDLE, NULL);
   for (int y = 0; y < L; y += 7)
      for (int x = 0; x < L; x += 7)
         mirar(&b, 0, x, y, rgba(0.6f, 0.4f, 0.2f, 1));
   buffer_fin(&b);
   return resultado("pasar");
}

/* (x, y) en NDC del centro del cuadrante q → píxel */
static int
px(float ndc)
{
   return (int)((ndc + 1) * L / 2);
}

static int
p_cuadros(void)
{
   const float pts[4][4] = { { -0.5f, -0.5f, 0, 0.2f }, { 0.5f, -0.5f, 0, 0.4f },
                             { -0.5f, 0.5f, 0, 0.6f }, { 0.5f, 0.5f, 0, 0.8f } };
   struct buf b = dibujar(SPV(geo_cuadro_geom), SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_POINT_LIST, 4, pts, 1,
                          VK_NULL_HANDLE, NULL);
   for (int i = 0; i < 4; i++) {
      int cx = px(pts[i][0]), cy = px(pts[i][1]);
      const uint32_t c = rgba(pts[i][3], 0.4f, 0.6f, 1);
      /* dentro: el cuadrado mide L/4 de lado */
      for (int d = -6; d <= 6; d += 3) {
         mirar(&b, 0, cx + d, cy + d, c);
         mirar(&b, 0, cx - d, cy + d, c);
      }
      /* fuera */
      mirar(&b, 0, cx + 10, cy, 0);
      mirar(&b, 0, cx, cy - 10, 0);
   }
   buffer_fin(&b);
   return resultado("cuadros");
}

static int
p_lineas(void)
{
   /* alturas en el centro de una fila de píxeles */
   const float pts[2][4] = { { 0, (10.5f / L) * 2 - 1, 0, 1.0f }, { 0, (40.5f / L) * 2 - 1, 0, 0.6f } };
   struct buf b = dibujar(SPV(geo_linea_geom), SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_POINT_LIST, 2, pts, 1,
                          VK_NULL_HANDLE, NULL);
   for (int x = 1; x < L - 1; x++) {
      mirar(&b, 0, x, 10, rgba(1.0f, 0.4f, 0.6f, 1));
      mirar(&b, 0, x, 40, rgba(0.6f, 0.4f, 0.6f, 1));
      mirar(&b, 0, x, 25, 0);
   }
   buffer_fin(&b);
   return resultado("lineas");
}

static int
p_primid(void)
{
   /* dos triángulos: el 0 abajo a la izquierda de la diagonal, el 1 arriba a la derecha */
   const float v[6][4] = { { -1, -1, 0, 0 }, { 1, -1, 0, 0 }, { -1, 1, 0, 0 },
                           { 1, -1, 0, 0 }, { 1, 1, 0, 0 }, { -1, 1, 0, 0 } };
   struct buf b = dibujar(SPV(geo_prim_geom), SPV(geo_prim_frag), VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 6, v, 1,
                          VK_NULL_HANDLE, NULL);
   for (int i = 4; i < L - 4; i += 5) {
      mirar(&b, 0, 2, i, rgba(0.25f, 0, 0, 1));
      mirar(&b, 0, L - 3, i, rgba(0.5f, 0, 0, 1));
   }
   buffer_fin(&b);
   return resultado("primid");
}

static int
p_primid_sin_gs(void)
{
   const float v[6][4] = { { -1, -1, 0, 0 }, { 1, -1, 0, 0 }, { -1, 1, 0, 0 },
                           { 1, -1, 0, 0 }, { 1, 1, 0, 0 }, { -1, 1, 0, 0 } };
   struct buf b = dibujar(NULL, 0, SPV(geo_prim_frag), VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 6, v, 1,
                          VK_NULL_HANDLE, NULL);
   for (int i = 4; i < L - 4; i += 5) {
      mirar(&b, 0, 2, i, rgba(0.25f, 0, 0, 1));
      mirar(&b, 0, L - 3, i, rgba(0.5f, 0, 0, 1));
   }
   buffer_fin(&b);
   return resultado("primid_sin_gs");
}

static int
p_tam_punto(void)
{
   const float pts[2][4] = { { -0.5f, -0.5f, 0, 0.2f }, { 0.5f, 0.5f, 0, 0.8f } };
   struct buf b = dibujar(SPV(geo_tampunto_geom), SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_POINT_LIST, 2, pts, 1,
                          VK_NULL_HANDLE, NULL);
   for (int i = 0; i < 2; i++) {
      const int cx = px(pts[i][0]), cy = px(pts[i][1]);
      const uint32_t c = rgba(pts[i][3], 0.4f, 0.6f, 1);
      /* 8 x 8 píxeles centrados en (cx, cy): de cx - 4 a cx + 3 */
      mirar(&b, 0, cx - 4, cy - 4, c);
      mirar(&b, 0, cx + 3, cy + 3, c);
      mirar(&b, 0, cx - 5, cy, 0);
      mirar(&b, 0, cx + 4, cy, 0);
   }
   buffer_fin(&b);
   return resultado("tam_punto");
}

static int
p_capas(void)
{
   struct buf b = dibujar(SPV(geo_capas_geom), SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 3, todo, 2,
                          VK_NULL_HANDLE, NULL);
   for (int y = 0; y < L; y += 9)
      for (int x = 0; x < L; x += 9) {
         mirar(&b, 0, x, y, rgba(1, 0, 0, 1));
         mirar(&b, 1, x, y, rgba(0, 1, 0, 1));
      }
   buffer_fin(&b);
   return resultado("capas");
}

static int
p_adyacencia(void)
{
   /* 0, 2, 4 = triángulo que cubre todo; 1, 3, 5 adyacentes (el 1 lleva el color) */
   const float v[6][4] = { { -1, -1, 0, 0.1f }, { 0, -2, 0, 0.8f }, { 3, -1, 0, 0.3f },
                           { 2, 2, 0, 0.5f }, { -1, 3, 0, 0.7f }, { -2, 0, 0, 0.9f } };
   struct buf b = dibujar(SPV(geo_ady_geom), SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY, 6,
                          v, 1, VK_NULL_HANDLE, NULL);
   for (int y = 0; y < L; y += 7)
      for (int x = 0; x < L; x += 7)
         mirar(&b, 0, x, y, rgba(0.8f, 0.4f, 0.6f, 1));
   buffer_fin(&b);
   return resultado("adyacencia");
}

static int
p_empuje(void)
{
   /* UBO: desplaza medio lado a la derecha; un triángulo que cubre la mitad izquierda acaba en la derecha */
   struct buf ubo = buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   const float desp[4] = { 1, 0, 0, 0 };
   memcpy(ubo.p, desp, 16);
   VkDescriptorPool dp;
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1,
        .pPoolSizes = &(VkDescriptorPoolSize){ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1 } }, NULL, &dp));
   VkDescriptorSet ds;
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &dsl }, &ds));
   vkUpdateDescriptorSets(dev, 1, &(VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = ds, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        .pBufferInfo = &(VkDescriptorBufferInfo){ ubo.b, 0, 16 } }, 0, NULL);
   const float v[6][4] = { { -1, -1, 0, 0 }, { 0, -1, 0, 0 }, { -1, 1, 0, 0 },
                           { 0, -1, 0, 0 }, { 0, 1, 0, 0 }, { -1, 1, 0, 0 } };
   const float color[4] = { 0.1f, 0.9f, 0.5f, 1 };
   struct buf b = dibujar(SPV(geo_empuje_geom), SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 6, v, 1, ds,
                          color);
   for (int y = 1; y < L; y += 6) {
      mirar(&b, 0, 5, y, 0);
      mirar(&b, 0, L / 2 - 3, y, 0);
      mirar(&b, 0, L / 2 + 2, y, rgba(0.1f, 0.9f, 0.5f, 1));
      mirar(&b, 0, L - 2, y, rgba(0.1f, 0.9f, 0.5f, 1));
   }
   buffer_fin(&b);
   vkDestroyDescriptorPool(dev, dp, NULL);
   buffer_fin(&ubo);
   return resultado("empuje");
}

static int
p_invocaciones(void)
{
   const float pt[1][4] = { { 0, 0, 0, 0 } };
   struct buf b = dibujar(SPV(geo_invoc_geom), SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_POINT_LIST, 1, pt, 1,
                          VK_NULL_HANDLE, NULL);
   for (int i = 0; i < 4; i++) {
      int cx = px((i & 1) - 0.5f), cy = px((i >> 1) - 0.5f);
      mirar(&b, 0, cx, cy, rgba((i + 1) * 0.2f, 0, 0, 1));
      mirar(&b, 0, cx + 5, cy - 5, rgba((i + 1) * 0.2f, 0, 0, 1));
      mirar(&b, 0, cx + 11, cy, 0);
   }
   buffer_fin(&b);
   return resultado("invocaciones");
}

static int
p_viewports(void)
{
   const int h = L / 2;
   for (int i = 0; i < 4; i++) {
      vps[i] = (VkViewport){ (i & 1) * h, (i >> 1) * h, h, h, 0, 1 };
      scs[i] = (VkRect2D){ { (i & 1) * h, (i >> 1) * h }, { h, h } };
   }
   scs[3].extent = (VkExtent2D){ h / 2, h / 2 };   /* el último solo pinta su cuarto de arriba a la izquierda */
   n_vp = 4;
   struct buf b = dibujar(SPV(geo_vp_geom), SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 3, todo, 1,
                          VK_NULL_HANDLE, NULL);
   n_vp = 1;
   vps[0] = (VkViewport){ 0, 0, L, L, 0, 1 };
   scs[0] = (VkRect2D){ { 0, 0 }, { L, L } };
   for (int i = 0; i < 4; i++) {
      const int x0 = (i & 1) * h, y0 = (i >> 1) * h;
      const uint32_t c = rgba((i + 1) * 0.2f, 0, 0, 1);
      mirar(&b, 0, x0 + 2, y0 + 2, c);
      mirar(&b, 0, x0 + 10, y0 + 12, c);
      mirar(&b, 0, x0 + h - 3, y0 + h - 3, i == 3 ? 0 : c);
   }
   buffer_fin(&b);
   return resultado("viewports");
}

static int
p_multiview(void)
{
   mv_mask = 0x5;
   vs_spv = geo_mv_vert;
   vs_tam = sizeof(geo_mv_vert);
   struct destino d = destino(3);
   VkPipeline p = tuberia_g(NULL, 0, SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, d.rp);
   struct buf vb = vertices(3, todo);
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, &d);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   vkCmdDraw(cb, 3, 1, 0, 0);
   /* en multiview ClearAttachments borra en todas las vistas (las capas del rectángulo no cuentan) */
   vkCmdClearAttachments(cb, 1, &(VkClearAttachment){ VK_IMAGE_ASPECT_COLOR_BIT, 0,
                         { .color = { { 0, 0, 1, 1 } } } }, 1,
                         &(VkClearRect){ { { 0, 0 }, { 8, 8 } }, 0, 1 });
   struct buf b = leer(cb, &d);
   terminar(cb);
   for (int y = 0; y < L; y += 9)
      for (int x = 0; x < L; x += 9) {
         const bool az = x < 8 && y < 8;
         mirar(&b, 0, x, y, az ? rgba(0, 0, 1, 1) : rgba(0.2f, 0.4f, 0, 1));
         mirar(&b, 2, x, y, az ? rgba(0, 0, 1, 1) : rgba(0.2f, 0.4f, 0.5f, 1));
      }
   buffer_fin(&b);
   vkDestroyPipeline(dev, p, NULL);
   buffer_fin(&vb);
   destino_fin(&d);
   mv_mask = 0;
   vs_spv = geo_vert;
   vs_tam = sizeof(geo_vert);
   return resultado("multiview");
}

/* el mismo command buffer: con GS (color girado) en la mitad izquierda y sin GS en la derecha */
/* 4 puntos → 4 cuadrados (2 triángulos cada uno) de 16×16 píxeles */
static int
p_estadisticas(void)
{
   MIRA(vkCreateQueryPool(dev, &(VkQueryPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS, .queryCount = 1, .pipelineStatistics = 0x7ff },
        NULL, &est_pool));
   est_copia = buffer(48, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(est_copia.p, 0xcd, 48);
   const float pts[4][4] = { { -0.5f, -0.5f, 0, 0.2f }, { 0.5f, -0.5f, 0, 0.4f },
                             { -0.5f, 0.5f, 0, 0.6f }, { 0.5f, 0.5f, 0, 0.8f } };
   struct buf b = dibujar(SPV(geo_cuadro_geom), SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_POINT_LIST, 4, pts, 1,
                          VK_NULL_HANDLE, NULL);
   buffer_fin(&b);
   static const char *const nombre[11] = { "vértices", "primitivas", "VS", "GS", "prim. GS", "recorte",
                                           "prim. recorte", "FS", "TCS", "TES", "CS" };
   /* exactas salvo el FS, que puede contar de más (invocaciones auxiliares de los cuadros de 2×2) */
   static const uint64_t quiero[11] = { 4, 4, 4, 4, 8, 8, 8, 4 * 16 * 16, 0, 0, 0 };
   uint64_t r[12];
   memset(r, 0xcd, sizeof(r));
   VkResult res = vkGetQueryPoolResults(dev, est_pool, 0, 1, sizeof(r), r, sizeof(r),
                                        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
   if (res != VK_SUCCESS || r[11] != 1)
      FALLO("vkGetQueryPoolResults = %d, lista %llu", res, (unsigned long long)r[11]);
   const uint32_t *c = est_copia.p;
   char todo_[200] = "";
   for (int i = 0; i < 11; i++) {
      char t[32];
      snprintf(t, sizeof(t), " %s=%llu", nombre[i], (unsigned long long)r[i]);
      strncat(todo_, t, sizeof(todo_) - strlen(todo_) - 1);
      const bool ok = i == 7 ? r[i] >= quiero[i] && r[i] <= quiero[i] + 4 * 64 : r[i] == quiero[i];
      if (!ok)
         FALLO("%s = %llu, quería %llu", nombre[i], (unsigned long long)r[i], (unsigned long long)quiero[i]);
      if (c[i] != (uint32_t)r[i])
         FALLO("copia %s = %u, GetQueryPoolResults %llu", nombre[i], c[i], (unsigned long long)r[i]);
   }
   if (c[11] != 1)
      FALLO("copia: disponibilidad %u", c[11]);
   printf("  %s\n", todo_);
   vkDestroyQueryPool(dev, est_pool, NULL);
   est_pool = VK_NULL_HANDLE;
   buffer_fin(&est_copia);
   return resultado("estadisticas");
}

static int
p_sin_gs(void)
{
   struct destino d = destino(1);
   VkPipeline con = tuberia_g(SPV(geo_pasar_geom), SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, d.rp);
   VkPipeline sin = tuberia_g(NULL, 0, SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, d.rp);
   const float v[12][4] = { { -1, -1, 0, 0.2f }, { 0, -1, 0, 0.2f }, { -1, 1, 0, 0.2f },
                            { 0, -1, 0, 0.2f }, { 0, 1, 0, 0.2f }, { -1, 1, 0, 0.2f },
                            { 0, -1, 0, 0.2f }, { 1, -1, 0, 0.2f }, { 0, 1, 0, 0.2f },
                            { 1, -1, 0, 0.2f }, { 1, 1, 0, 0.2f }, { 0, 1, 0, 0.2f } };
   struct buf vb = vertices(12, v);
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, &d);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, con);
   vkCmdDraw(cb, 6, 1, 0, 0);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, sin);
   vkCmdDraw(cb, 6, 1, 6, 0);
   struct buf b = leer(cb, &d);
   terminar(cb);
   for (int y = 1; y < L; y += 6) {
      mirar(&b, 0, 3, y, rgba(0.6f, 0.4f, 0.2f, 1));
      mirar(&b, 0, L - 3, y, rgba(0.2f, 0.4f, 0.6f, 1));
   }
   vkDestroyPipeline(dev, con, NULL);
   vkDestroyPipeline(dev, sin, NULL);
   buffer_fin(&vb);
   buffer_fin(&b);
   destino_fin(&d);
   return resultado("sin_gs");
}

int
main(int argc, char **argv)
{
   static const char *const ext[] = { "VK_KHR_multiview" };
   ext_dispositivo = ext;
   n_ext_dispositivo = 1;
   pnext_dispositivo = &(VkPhysicalDeviceMultiviewFeatures){
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES, .multiview = VK_TRUE };
   iniciar(&(VkPhysicalDeviceFeatures){ .geometryShader = VK_TRUE, .shaderTessellationAndGeometryPointSize = VK_TRUE,
                                        .multiViewport = VK_TRUE, .pipelineStatisticsQuery = VK_TRUE });
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1,
        .pBindings = &(VkDescriptorSetLayoutBinding){ 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
                                                      VK_SHADER_STAGE_GEOMETRY_BIT, NULL } }, NULL, &dsl));
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &(VkPushConstantRange){ VK_SHADER_STAGE_GEOMETRY_BIT, 0, 16 } }, NULL, &pl));
#define SI(n) (argc < 2 || pedida(argc, argv, n))
   int fallos = 0;
   if (SI("pasar")) fallos += p_pasar();
   if (SI("estadisticas")) fallos += p_estadisticas();
   if (SI("cuadros")) fallos += p_cuadros();
   if (SI("lineas")) fallos += p_lineas();
   if (SI("primid")) fallos += p_primid();
   if (SI("primid_sin_gs")) fallos += p_primid_sin_gs();
   if (SI("tam_punto")) fallos += p_tam_punto();
   if (SI("capas")) fallos += p_capas();
   if (SI("adyacencia")) fallos += p_adyacencia();
   if (SI("empuje")) fallos += p_empuje();
   if (SI("invocaciones")) fallos += p_invocaciones();
   if (SI("sin_gs")) fallos += p_sin_gs();
   if (SI("viewports")) fallos += p_viewports();
   if (SI("multiview")) fallos += p_multiview();
   printf(fallos ? "RESULTADO: %d fallos\n" : "RESULTADO: todo bien\n", fallos);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   acabar();
   return fallos ? 1 : 0;
}
