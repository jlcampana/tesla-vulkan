/* Estado fijo del pipeline que va con una feature de Vulkan, sobre imágenes RGBA8 de 64×64:
 *   blend_indep     dos render targets, mezcla y máscara distintas en cada uno
 *   lineas_poligono VK_POLYGON_MODE_LINE: solo el borde del triángulo
 *   puntos_poligono VK_POLYGON_MODE_POINT: solo los vértices
 *   depth_clamp     triángulo con z = 1.5: recortado sin clamp, dibujado con él
 *   depth_clip      VK_EXT_depth_clip_enable: el mismo triángulo sin recorte (con y sin clamp: dibujado) y con
 *                   clamp pero recorte encendido (recortado)
 *   demote          VK_EXT_shader_demote_to_helper_invocation: las x impares pasan a ayudantes; en las pares, dFdx de
 *                   helperInvocationEXT() y de gl_FragCoord.x dan 1
 *   terminar        VK_KHR_shader_terminate_invocation: las x impares acaban en un bucle que solo sale terminando
 *   provocador      VK_EXT_provoking_vertex: color plano del primer vértice y, con LAST_VERTEX, del último
 *   bias_clamp      depth bias que adelanta un cuadrado, anulado por depthBiasClamp
 *   lineas_anchas   línea horizontal de 5 píxeles de ancho
 *   punteado        VK_KHR_line_rasterization: línea Bresenham con patrón 0x00ff y factor 2 (tramos de 16 píxeles), y
 *                   una línea suave
 *   logic_op        XOR con lo que había
 *   depth_bounds    la profundidad guardada (0.5) dentro o fuera de los límites
 *   anisotropia     sampler con anisotropía 16 sobre una textura de un color
 *   espejo          VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE (VK_KHR_sampler_mirror_clamp_to_edge)
 *   borde           CLAMP_TO_BORDER con un color propio (VK_EXT_custom_border_color) en vistas RGBA8 y BGRA8, y
 *                   con FLOAT_OPAQUE_WHITE
 *   puntos          puntos de 8 píxeles (gl_PointSize) con gl_PointCoord
 *   recorte         gl_ClipDistance quita la mitad izquierda
 *   eliminacion     gl_CullDistance negativa en los tres vértices quita el triángulo
 *   doble_fuente    mezcla con SRC1_COLOR (segunda salida del fragment shader)
 *   cache           un shader con un bucle, guardado en una caché de pipelines y cargado en otra
 *                   (con TVK_DEBUG_CACHE=1 el driver dice cuándo lo carga de la caché)
 * Uso: VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json ./estado [prueba] */
#include <vulkan/vulkan.h>

#include "est_vert.spv.h"
#include "est_frag.spv.h"
#include "est_tex_frag.spv.h"
#include "est_pto_vert.spv.h"
#include "est_pto_frag.spv.h"
#include "est_clip_vert.spv.h"
#include "est_dual_frag.spv.h"
#include "est_bucle_frag.spv.h"
#include "est_plano_vert.spv.h"
#include "est_plano_frag.spv.h"
#include "est_demote_frag.spv.h"
#include "est_terminar_frag.spv.h"

#define L 64

#include "comun.h"

#define FMT VK_FORMAT_R8G8B8A8_UNORM   /* al leer: 0xAABBGGRR */

struct vtx { float x, y, z, r, g, b, a; };

/* Render pass de nrt colores (se borran a cc) y profundidad opcional (D16, se borra a cz) */
static VkRenderPass
pase(int nrt, bool z)
{
   VkAttachmentDescription at[3];
   VkAttachmentReference cref[2], zref = { nrt, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
   for (int i = 0; i < nrt; i++) {
      at[i] = (VkAttachmentDescription){ 0, FMT, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR,
                                         VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                         VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
      cref[i] = (VkAttachmentReference){ i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
   }
   at[nrt] = (VkAttachmentDescription){ 0, VK_FORMAT_D16_UNORM, VK_SAMPLE_COUNT_1_BIT,
                                        VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                        VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                        VK_IMAGE_LAYOUT_UNDEFINED,
                                        VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
   VkRenderPass rp;
   MIRA(vkCreateRenderPass(dev, &(VkRenderPassCreateInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = nrt + z, .pAttachments = at, .subpassCount = 1,
        .pSubpasses = &(VkSubpassDescription){ .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
           .colorAttachmentCount = nrt, .pColorAttachments = cref,
           .pDepthStencilAttachment = z ? &zref : NULL } }, NULL, &rp));
   return rp;
}

struct cfg {
   int nrt;
   bool z;
   VkPrimitiveTopology top;
   VkPolygonMode modo;
   float ancho;
   bool clamp;
   int clip;          /* VK_EXT_depth_clip_enable: 0 sin la estructura, 1 recorte encendido, 2 apagado */
   bool ultimo;       /* VK_EXT_provoking_vertex: LAST_VERTEX */
   VkLineRasterizationModeKHR linea;   /* VK_KHR_line_rasterization (0: sin la estructura) */
   uint16_t patron;   /* con factor: punteado */
   uint32_t factor;
   bool bias;
   float bias_c, bias_clamp;
   bool logic;
   VkLogicOp op;
   bool zt, zw;
   VkCompareOp zop;
   bool bounds;
   float bmin, bmax;
   VkPipelineColorBlendAttachmentState bl[2];
   const uint32_t *vs, *fs;
   size_t vs_tam, fs_tam;
   VkPipelineLayout pl;
   VkRenderPass rp;
};

static VkPipelineCache cache_actual;

static VkPipeline
tuberia_e(const struct cfg *c)
{
   VkShaderModule v = c->vs ? modulo(c->vs, c->vs_tam) : modulo(est_vert, sizeof(est_vert));
   VkShaderModule f = c->fs ? modulo(c->fs, c->fs_tam) : modulo(est_frag, sizeof(est_frag));
   VkPipelineColorBlendAttachmentState bl[2] = { c->bl[0], c->bl[1] };
   for (int i = 0; i < 2; i++)
      if (!bl[i].colorWriteMask && !bl[i].blendEnable)
         bl[i].colorWriteMask = 0xf;
   VkPipelineRasterizationDepthClipStateCreateInfoEXT clip = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT,
      .depthClipEnable = c->clip == 1 };
   VkPipelineRasterizationProvokingVertexStateCreateInfoEXT prov = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT,
      .provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT };
   const void *rs_pnext = NULL;
   if (c->clip) {
      clip.pNext = rs_pnext;
      rs_pnext = &clip;
   }
   if (c->ultimo) {
      prov.pNext = rs_pnext;
      rs_pnext = &prov;
   }
   VkPipelineRasterizationLineStateCreateInfoKHR lin = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_KHR, .pNext = rs_pnext,
      .lineRasterizationMode = c->linea, .stippledLineEnable = c->factor != 0, .lineStippleFactor = c->factor,
      .lineStipplePattern = c->patron };
   if (c->linea)
      rs_pnext = &lin;
   VkPipeline p;
   MIRA(vkCreateGraphicsPipelines(dev, cache_actual, 1, &(VkGraphicsPipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2,
        .pStages = (VkPipelineShaderStageCreateInfo[]){
           { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = v, .pName = "main" },
           { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = f, .pName = "main" } },
        .pVertexInputState = &(VkPipelineVertexInputStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
           .vertexBindingDescriptionCount = 1,
           .pVertexBindingDescriptions = &(VkVertexInputBindingDescription){ 0, sizeof(struct vtx),
                                                                             VK_VERTEX_INPUT_RATE_VERTEX },
           .vertexAttributeDescriptionCount = 2,
           .pVertexAttributeDescriptions = (VkVertexInputAttributeDescription[]){
              { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 }, { 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 12 } } },
        .pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = c->top },
        .pViewportState = &(VkPipelineViewportStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
           .pViewports = &(VkViewport){ 0, 0, L, L, 0, 1 }, .scissorCount = 1,
           .pScissors = &(VkRect2D){ { 0, 0 }, { L, L } } },
        .pRasterizationState = &(VkPipelineRasterizationStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .pNext = rs_pnext,
           .depthClampEnable = c->clamp, .polygonMode = c->modo, .cullMode = VK_CULL_MODE_NONE,
           .depthBiasEnable = c->bias, .depthBiasConstantFactor = c->bias_c, .depthBiasClamp = c->bias_clamp,
           .lineWidth = c->ancho ? c->ancho : 1 },
        .pMultisampleState = &(VkPipelineMultisampleStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
           .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT },
        .pDepthStencilState = &(VkPipelineDepthStencilStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
           .depthTestEnable = c->zt, .depthWriteEnable = c->zw, .depthCompareOp = c->zop,
           .depthBoundsTestEnable = c->bounds, .minDepthBounds = c->bmin, .maxDepthBounds = c->bmax },
        .pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
           .logicOpEnable = c->logic, .logicOp = c->op, .attachmentCount = c->nrt, .pAttachments = bl },
        .layout = c->pl, .renderPass = c->rp }, NULL, &p));
   vkDestroyShaderModule(dev, v, NULL);
   vkDestroyShaderModule(dev, f, NULL);
   return p;
}

/* Un dibujo: cada pasada es un pipeline con sus vértices; devuelve los píxeles de los RT en px[rt] */
struct pasada { struct cfg c; const struct vtx *v; int nv; };

static uint32_t px[2][L * L];

static void
dibujar(int nrt, bool z, float cz, const float cc[4], struct pasada *ps, int np, VkDescriptorSet ds)
{
   struct img rt[2], zi;
   struct buf baja[2];
   VkImageView vistas[3];
   for (int i = 0; i < nrt; i++) {
      rt[i] = imagen_wh(FMT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, L, L);
      baja[i] = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
      memset(baja[i].p, 0x55, L * L * 4);
      vistas[i] = rt[i].v;
   }
   if (z) {
      MIRA(vkCreateImage(dev, &(VkImageCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
           .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_D16_UNORM, .extent = { L, L, 1 },
           .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
           .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT },
           NULL, &zi.i));
      VkMemoryRequirements req;
      vkGetImageMemoryRequirements(dev, zi.i, &req);
      MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
           .allocationSize = req.size, .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, 0) }, NULL, &zi.m));
      MIRA(vkBindImageMemory(dev, zi.i, zi.m, 0));
      MIRA(vkCreateImageView(dev, &(VkImageViewCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
           .image = zi.i, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_D16_UNORM,
           .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 } }, NULL, &zi.v));
      vistas[nrt] = zi.v;
   }
   VkRenderPass rp = pase(nrt, z);
   VkFramebuffer fb;
   MIRA(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = nrt + z, .pAttachments = vistas, .width = L, .height = L,
        .layers = 1 }, NULL, &fb));
   VkPipeline pp[4];
   struct buf vb[4];
   for (int i = 0; i < np; i++) {
      ps[i].c.rp = rp;
      ps[i].c.nrt = nrt;
      pp[i] = tuberia_e(&ps[i].c);
      vb[i] = buffer(ps[i].nv * sizeof(struct vtx), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
      memcpy(vb[i].p, ps[i].v, ps[i].nv * sizeof(struct vtx));
   }

   VkClearValue cv[3];
   for (int i = 0; i < nrt; i++)
      memcpy(cv[i].color.float32, cc, 16);
   cv[nrt].depthStencil = (VkClearDepthStencilValue){ cz, 0 };
   VkCommandBuffer cb = empezar();
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { L, L } },
        .clearValueCount = nrt + z, .pClearValues = cv }, VK_SUBPASS_CONTENTS_INLINE);
   for (int i = 0; i < np; i++) {
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp[i]);
      if (ds)
         vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ps[i].c.pl, 0, 1, &ds, 0, NULL);
      vkCmdBindVertexBuffers(cb, 0, 1, &vb[i].b, &(VkDeviceSize){ 0 });
      vkCmdDraw(cb, ps[i].nv, 1, 0, 0);
   }
   vkCmdEndRenderPass(cb);
   for (int i = 0; i < nrt; i++) {
      barrera(cb, rt[i].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      copiar_a_buffer(cb, rt[i].i, baja[i].b);
   }
   terminar(cb);

   for (int i = 0; i < nrt; i++) {
      memcpy(px[i], baja[i].p, L * L * 4);
      buffer_fin(&baja[i]);
      imagen_fin(&rt[i]);
   }
   for (int i = 0; i < np; i++) {
      vkDestroyPipeline(dev, pp[i], NULL);
      buffer_fin(&vb[i]);
   }
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   if (z) {
      vkDestroyImageView(dev, zi.v, NULL);
      vkDestroyImage(dev, zi.i, NULL);
      vkFreeMemory(dev, zi.m, NULL);
   }
}

static VkPipelineLayout pl_vacio;

static bool
cerca(uint32_t a, uint32_t b, int tol)
{
   for (int s = 0; s < 32; s += 8)
      if (abs((int)((a >> s) & 0xff) - (int)((b >> s) & 0xff)) > tol)
         return false;
   return true;
}

static int
resultado(const char *n, bool ok, const char *detalle)
{
   if (ok)
      printf("%-16s bien\n", n);
   else
      printf("%-16s MAL: %s\n", n, detalle);
   return !ok;
}

static int
contar(int rt, uint32_t fondo)
{
   int n = 0;
   for (int i = 0; i < L * L; i++)
      n += px[rt][i] != fondo;
   return n;
}

/* Triángulo grande y cuadrado de pantalla completa */
#define TRI(z, r, g, b, a) { { -0.8, -0.8, z, r, g, b, a }, { 0.8, -0.8, z, r, g, b, a }, { 0, 0.8, z, r, g, b, a } }
#define CUAD(z, r, g, b, a) { { -1, -1, z, r, g, b, a }, { 3, -1, z, r, g, b, a }, { -1, 3, z, r, g, b, a } }
static const float negro[4] = { 0, 0, 0, 1 };

static int
p_blend_indep(void)
{
   const struct vtx v[] = CUAD(0.5, 0.4, 0.4, 0.4, 1);
   struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio,
      .bl = { { .blendEnable = true, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
                .dstColorBlendFactor = VK_BLEND_FACTOR_ONE, .colorBlendOp = VK_BLEND_OP_ADD,
                .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
                .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xf },
              { .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_A_BIT } } },
      .v = v, .nv = 3 };
   const float cc[4] = { 0.2, 0.2, 0.2, 0.2 };
   dibujar(2, false, 1, cc, &p, 1, VK_NULL_HANDLE);
   char d[128];
   /* RT0: 0.2 + 0.4 y alfa 0.2 (destino); RT1: rojo y alfa nuevos, verde y azul los de antes */
   snprintf(d, sizeof(d), "RT0 %08x quería 33999999, RT1 %08x quería ff333366", px[0][32 * L + 32],
            px[1][32 * L + 32]);
   return resultado("blend_indep", cerca(px[0][32 * L + 32], 0x33999999, 1) &&
                    cerca(px[1][32 * L + 32], 0xff333366, 1), d);
}

static int
p_poligono(bool puntos)
{
   const struct vtx v[] = TRI(0.5, 1, 1, 1, 1);
   struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio,
                              .modo = puntos ? VK_POLYGON_MODE_POINT : VK_POLYGON_MODE_LINE },
                       .v = v, .nv = 3 };
   dibujar(1, false, 1, negro, &p, 1, VK_NULL_HANDLE);
   int n = contar(0, 0xff000000);
   char d[96];
   snprintf(d, sizeof(d), "%d píxeles pintados, centro %08x", n, px[0][23 * L + 32]);
   if (puntos)
      return resultado("puntos_poligono", n >= 3 && n <= 12, d);
   /* el borde: unos 3 × 55 píxeles, y el interior sin pintar */
   return resultado("lineas_poligono", n > 100 && n < 300 && px[0][23 * L + 32] == 0xff000000, d);
}

static int
p_depth_clamp(void)
{
   int mal = 0;
   for (int c = 0; c < 2; c++) {
      const struct vtx v[] = CUAD(1.5, 0, 1, 0, 1);
      struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio, .clamp = c },
                          .v = v, .nv = 3 };
      dibujar(1, false, 1, negro, &p, 1, VK_NULL_HANDLE);
      int n = contar(0, 0xff000000);
      char d[96];
      snprintf(d, sizeof(d), "%s clamp: %d píxeles pintados", c ? "con" : "sin", n);
      mal += resultado(c ? "depth_clamp" : "depth_clamp_no", c ? n == L * L : n == 0, d);
   }
   return mal;
}

static int
p_bias_clamp(void)
{
   int mal = 0;
   for (int c = 0; c < 2; c++) {
      const struct vtx a[] = CUAD(0.25, 1, 0, 0, 1), b[] = CUAD(0.25, 0, 1, 0, 1);
      struct pasada p[2] = {
         { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio, .zt = true, .zw = true,
                  .zop = VK_COMPARE_OP_LESS }, .v = a, .nv = 3 },
         { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio, .zt = true, .zw = true,
                  .zop = VK_COMPARE_OP_LESS, .bias = true, .bias_c = -100, .bias_clamp = c ? -1e-7 : 0 },
           .v = b, .nv = 3 },
      };
      dibujar(1, true, 1, negro, p, 2, VK_NULL_HANDLE);
      /* sin límite el verde se adelanta; con él el bias se queda en nada y gana el rojo */
      uint32_t quiero = c ? 0xff0000ff : 0xff00ff00;
      char d[96];
      snprintf(d, sizeof(d), "%08x, quería %08x", px[0][32 * L + 32], quiero);
      mal += resultado(c ? "bias_clamp" : "bias", px[0][32 * L + 32] == quiero, d);
   }
   return mal;
}

static int
p_lineas_anchas(void)
{
   const struct vtx v[] = { { -0.8, 0.0625, 0.5, 1, 1, 1, 1 }, { 0.8, 0.0625, 0.5, 1, 1, 1, 1 } };
   struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_LINE_LIST, .pl = pl_vacio, .ancho = 5 },
                       .v = v, .nv = 2 };
   dibujar(1, false, 1, negro, &p, 1, VK_NULL_HANDLE);
   int filas = 0;
   for (int y = 0; y < L; y++)
      filas += px[0][y * L + 32] != 0xff000000;
   char d[64];
   snprintf(d, sizeof(d), "%d filas pintadas en la columna 32, quería 5", filas);
   return resultado("lineas_anchas", filas == 5, d);
}

static int
p_punteado(void)
{
   int mal = 0;
   const struct vtx v[] = { { -1, 0.0625, 0.5, 1, 1, 1, 1 }, { 1, 0.0625, 0.5, 1, 1, 1, 1 } };
   struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_LINE_LIST, .pl = pl_vacio,
                              .linea = VK_LINE_RASTERIZATION_MODE_BRESENHAM_KHR, .patron = 0x00ff, .factor = 2 },
                       .v = v, .nv = 2 };
   dibujar(1, false, 1, negro, &p, 1, VK_NULL_HANDLE);
   int n = contar(0, 0xff000000), malos = 0, fila = -1;
   for (int y = 0; y < L && fila < 0; y++)
      if (px[0][y * L + 4] != 0xff000000)
         fila = y;
   if (fila >= 0)
      for (int x = 0; x < L; x++) {
         if (x % 16 == 0 || x % 16 == 15)
            continue;   /* bordes de los tramos */
         malos += (px[0][fila * L + x] != 0xff000000) != ((x / 16) % 2 == 0);
      }
   char d[96];
   snprintf(d, sizeof(d), "%d píxeles pintados (quería ~32), fila %d, %d fuera del patrón", n, fila, malos);
   mal += resultado("punteado", fila >= 0 && n >= 30 && n <= 34 && malos == 0, d);
   p.c.linea = VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_KHR;
   p.c.factor = 0;
   dibujar(1, false, 1, negro, &p, 1, VK_NULL_HANDLE);
   n = contar(0, 0xff000000);
   snprintf(d, sizeof(d), "%d píxeles pintados (quería al menos 60)", n);
   mal += resultado("linea_suave", n >= 60, d);
   return mal;
}

static int
p_logic_op(void)
{
   const struct vtx v[] = CUAD(0.5, 1, 0, 0.2, 1);
   struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio, .logic = true,
                              .op = VK_LOGIC_OP_XOR }, .v = v, .nv = 3 };
   const float cc[4] = { 15 / 255.0, 15 / 255.0, 15 / 255.0, 15 / 255.0 };
   dibujar(1, false, 1, cc, &p, 1, VK_NULL_HANDLE);
   /* 0x0f ^ (ff, 00, 33, ff) */
   char d[64];
   snprintf(d, sizeof(d), "%08x, quería f03c0ff0", px[0][32 * L + 32]);
   return resultado("logic_op", px[0][32 * L + 32] == 0xf03c0ff0, d);
}

static int
p_depth_bounds(void)
{
   int mal = 0;
   for (int c = 0; c < 2; c++) {
      const struct vtx v[] = CUAD(0.2, 0, 1, 0, 1);
      struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio, .zt = true,
                                 .zop = VK_COMPARE_OP_ALWAYS, .bounds = true, .bmin = c ? 0.4 : 0.6,
                                 .bmax = c ? 0.6 : 1.0 }, .v = v, .nv = 3 };
      dibujar(1, true, 0.5, negro, &p, 1, VK_NULL_HANDLE);
      int n = contar(0, 0xff000000);
      char d[96];
      snprintf(d, sizeof(d), "límites [%s]: %d píxeles pintados", c ? "0.4, 0.6" : "0.6, 1", n);
      mal += resultado(c ? "depth_bounds" : "depth_bounds_no", c ? n == L * L : n == 0, d);
   }
   return mal;
}

/* Dibuja la pantalla con est_tex.frag: textura de 16×16 con datos[], sampler si, coordenadas en v[].r,g */
static void
muestrear_f(VkFormat fmt, const uint32_t *datos, const VkSamplerCreateInfo *si, const struct vtx v[3])
{
   struct img t = imagen_wh(fmt, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 16, 16);
   struct buf sube = buffer(16 * 16 * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   memcpy(sube.p, datos, 16 * 16 * 4);
   VkCommandBuffer cb = empezar();
   barrera(cb, t.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   vkCmdCopyBufferToImage(cb, sube.b, t.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { 16, 16, 1 } });
   barrera(cb, t.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   terminar(cb);

   VkSampler smp;
   MIRA(vkCreateSampler(dev, si, NULL, &smp));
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
   struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl, .fs = est_tex_frag,
                              .fs_tam = sizeof(est_tex_frag) }, .v = v, .nv = 3 };
   dibujar(1, false, 1, negro, &p, 1, ds);

   vkDestroyDescriptorPool(dev, dp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   vkDestroySampler(dev, smp, NULL);
   buffer_fin(&sube);
   imagen_fin(&t);
}

static void
muestrear(const uint32_t *datos, const VkSamplerCreateInfo *si, const struct vtx v[3])
{
   muestrear_f(FMT, datos, si, v);
}

static int
p_depth_clip(void)
{
   int mal = 0;
   /* {clamp, clip, ¿se dibuja?} */
   const struct { bool clamp; int clip; bool sale; const char *n; } k[3] = {
      { false, 2, true, "depth_clip_no" }, { true, 2, true, "depth_clip_no_clamp" },
      { true, 1, false, "depth_clip_clamp" } };
   for (int i = 0; i < 3; i++) {
      const struct vtx v[] = CUAD(1.5, 0, 1, 0, 1);
      struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio, .clamp = k[i].clamp,
                                 .clip = k[i].clip }, .v = v, .nv = 3 };
      dibujar(1, false, 1, negro, &p, 1, VK_NULL_HANDLE);
      int n = contar(0, 0xff000000);
      char d[96];
      snprintf(d, sizeof(d), "%d píxeles pintados (quería %d)", n, k[i].sale ? L * L : 0);
      mal += resultado(k[i].n, n == (k[i].sale ? L * L : 0), d);
   }
   return mal;
}

static int
p_demote(void)
{
   const struct vtx v[] = CUAD(0.5, 0, 0, 0, 1);
   struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio,
                              .fs = est_demote_frag, .fs_tam = sizeof(est_demote_frag) }, .v = v, .nv = 3 };
   dibujar(1, false, 1, negro, &p, 1, VK_NULL_HANDLE);
   int malos = 0;
   for (int y = 0; y < L; y++)
      for (int x = 0; x < L; x++)
         malos += px[0][y * L + x] != (x & 1 ? 0xff000000 : 0xff00ffff);
   char d[96];
   snprintf(d, sizeof(d), "%d píxeles mal; (0,0) = %08x (quería ff00ffff), (1,0) = %08x", malos, px[0][0], px[0][1]);
   return resultado("demote", malos == 0, d);
}

static int
p_terminar(void)
{
   const struct vtx v[] = CUAD(0.5, 0, 0, 0, 1);
   struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio,
                              .fs = est_terminar_frag, .fs_tam = sizeof(est_terminar_frag) }, .v = v, .nv = 3 };
   dibujar(1, false, 1, negro, &p, 1, VK_NULL_HANDLE);
   int malos = 0;
   for (int y = 0; y < L; y++)
      for (int x = 0; x < L; x++)
         malos += px[0][y * L + x] != (x & 1 ? 0xff000000 : 0xff00ffff);
   char d[96];
   snprintf(d, sizeof(d), "%d píxeles mal; (0,0) = %08x (quería ff00ffff), (1,0) = %08x", malos, px[0][0], px[0][1]);
   return resultado("terminar", malos == 0, d);
}

static int
p_provocador(void)
{
   int mal = 0;
   for (int u = 0; u < 2; u++) {
      /* rojo, verde, azul: plano → del primero (rojo) o del último (azul) */
      const struct vtx v[] = { { -1, -1, 0.5, 1, 0, 0, 1 }, { 3, -1, 0.5, 0, 1, 0, 1 }, { -1, 3, 0.5, 0, 0, 1, 1 } };
      struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio, .ultimo = u,
                                 .vs = est_plano_vert, .vs_tam = sizeof(est_plano_vert),
                                 .fs = est_plano_frag, .fs_tam = sizeof(est_plano_frag) }, .v = v, .nv = 3 };
      dibujar(1, false, 1, negro, &p, 1, VK_NULL_HANDLE);
      const uint32_t q = u ? 0xffff0000 : 0xff0000ff;
      int malos = 0;
      for (int i = 0; i < L * L; i++)
         malos += px[0][i] != q;
      char d[96];
      snprintf(d, sizeof(d), "%d píxeles distintos de %08x (p. ej. %08x)", malos, q, px[0][L * L / 2]);
      mal += resultado(u ? "provocador_ultimo" : "provocador_primero", malos == 0, d);
   }
   return mal;
}

static int
p_anisotropia(void)
{
   uint32_t datos[16 * 16];
   for (int i = 0; i < 16 * 16; i++)
      datos[i] = 0xff336699;
   /* un suelo muy inclinado: coordenadas que cambian mucho más en y que en x */
   const struct vtx v[] = { { -1, -1, 0.5, 0, 0, 0, 1 }, { 3, -1, 0.5, 8, 0, 0, 1 }, { -1, 3, 0.5, 0, 40, 0, 1 } };
   muestrear(datos, &(VkSamplerCreateInfo){ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
             .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
             .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR, .anisotropyEnable = true, .maxAnisotropy = 16,
             .maxLod = 1 }, v);
   int malos = 0;
   for (int i = 0; i < L * L; i++)
      malos += !cerca(px[0][i], 0xff336699, 1);
   char d[64];
   snprintf(d, sizeof(d), "%d píxeles distintos de ff336699 (p. ej. %08x)", malos, px[0][0]);
   return resultado("anisotropia", malos == 0, d);
}

/* VK_KHR_sampler_mirror_clamp_to_edge: textura mitad roja (u < 0.5) y mitad verde, u de -2 a 2 a lo
 * ancho de la pantalla. Espejo una vez y luego borde: |u| < 0.5 rojo, el resto verde (REPEAT o
 * CLAMP_TO_EDGE dan otro dibujo) */
static int
p_espejo(void)
{
   uint32_t datos[16 * 16];
   for (int i = 0; i < 16 * 16; i++)
      datos[i] = (i % 16) < 8 ? 0xff0000ff : 0xff00ff00;
   /* u = 2·x en espacio de recorte */
   const struct vtx v[] = { { -1, -1, 0.5, -2, 0.5, 0, 1 }, { 3, -1, 0.5, 6, 0.5, 0, 1 },
                            { -1, 3, 0.5, -2, 0.5, 0, 1 } };
   muestrear(datos, &(VkSamplerCreateInfo){ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
             .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
             .addressModeU = VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
             .addressModeV = VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
             .addressModeW = VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE }, v);
   int malos = 0;
   for (int y = 0; y < L; y++)
      for (int x = 0; x < L; x++) {
         float u = fabsf(2 * (-1 + (x + 0.5f) / (L / 2)));
         if (fabsf(u - 0.5f) < 0.1f)
            continue;   /* frontera entre texels */
         uint32_t esp = u < 0.5f ? 0xff0000ff : 0xff00ff00;
         malos += px[0][y * L + x] != esp;
      }
   char d[96];
   snprintf(d, sizeof(d), "%d píxeles mal (fila 0: %08x %08x %08x %08x)", malos, px[0][4], px[0][20],
            px[0][44], px[0][60]);
   return resultado("espejo", malos == 0, d);
}

/* CLAMP_TO_BORDER: textura verde, u de -1 a 5 a lo ancho (dentro de la textura en el tercio central de la
 * pantalla, más o menos), el resto el color del borde */
static int
p_borde(void)
{
   uint32_t datos[16 * 16];
   for (int i = 0; i < 16 * 16; i++)
      datos[i] = 0xff00ff00;
   const struct vtx v[] = { { -1, -1, 0.5, -1, 0.5, 0, 1 }, { 3, -1, 0.5, 5, 0.5, 0, 1 },
                            { -1, 3, 0.5, -1, 0.5, 0, 1 } };
   int mal = 0;
   for (int caso = 0; caso < 3; caso++) {
      const VkFormat f = caso == 1 ? VK_FORMAT_B8G8R8A8_UNORM : FMT;
      const VkSamplerCustomBorderColorCreateInfoEXT cb = {
         .sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT,
         .customBorderColor.float32 = { 0.2f, 0.4f, 0.6f, 0.8f }, .format = f };
      muestrear_f(f, datos, &(VkSamplerCreateInfo){ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                  .pNext = caso < 2 ? &cb : NULL, .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
                  .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
                  .borderColor = caso < 2 ? VK_BORDER_COLOR_FLOAT_CUSTOM_EXT : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE }, v);
      const uint32_t borde = caso < 2 ? 0xcc996633 : 0xffffffff;
      int malos = 0;
      for (int y = 0; y < L; y++)
         for (int x = 0; x < L; x++) {
            const float u = -1 + 1.5f * (1 + (-1 + (x + 0.5f) / (L / 2)));
            if (fabsf(u) < 0.1f || fabsf(u - 1) < 0.1f)
               continue;   /* frontera */
            malos += !cerca(px[0][y * L + x], u > 0 && u < 1 ? 0xff00ff00 : borde, 1);
         }
      char d[96];
      snprintf(d, sizeof(d), "%s: %d píxeles mal (fila 0: %08x %08x)",
               caso == 0 ? "RGBA8" : caso == 1 ? "BGRA8" : "blanco", malos, px[0][2], px[0][32]);
      mal += resultado(caso == 0 ? "borde_rgba" : caso == 1 ? "borde_bgra" : "borde_blanco", malos == 0, d);
   }
   return mal;
}

static int
p_puntos(void)
{
   const struct vtx v[] = { { 0, 0, 0.5, 0, 0, 1, 1 }, { -0.5, -0.5, 0.5, 0, 0, 1, 1 } };
   struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_POINT_LIST, .pl = pl_vacio,
                              .vs = est_pto_vert, .vs_tam = sizeof(est_pto_vert),
                              .fs = est_pto_frag, .fs_tam = sizeof(est_pto_frag) }, .v = v, .nv = 2 };
   dibujar(1, false, 1, negro, &p, 1, VK_NULL_HANDLE);
   /* el punto del centro cubre 28..35; gl_PointCoord va de 1/16 a 15/16 desde arriba a la izquierda */
   int n = contar(0, 0xff000000);
   uint32_t a = px[0][28 * L + 28], b = px[0][35 * L + 35], c = px[0][28 * L + 35];
   char d[160];
   snprintf(d, sizeof(d), "%d píxeles (quería 128); (28,28)=%08x quería ffff1010, (35,35)=%08x quería ffffefef, "
            "(35,28)=%08x quería ffff10ef", n, a, b, c);
   return resultado("puntos", n == 128 && cerca(a, 0xffff1010, 2) && cerca(b, 0xffffefef, 2) &&
                    cerca(c, 0xffff10ef, 2), d);
}

static int
p_recorte(bool elimina)
{
   const struct vtx v[] = CUAD(0.5, 1, 1, 0, elimina ? 0 : 1);
   struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio,
                              .vs = est_clip_vert, .vs_tam = sizeof(est_clip_vert) }, .v = v, .nv = 3 };
   dibujar(1, false, 1, negro, &p, 1, VK_NULL_HANDLE);
   int n = contar(0, 0xff000000);
   char d[128];
   snprintf(d, sizeof(d), "%d píxeles pintados (quería %d); (10,32)=%08x (50,32)=%08x", n, elimina ? 0 : L * L / 2,
            px[0][32 * L + 10], px[0][32 * L + 50]);
   if (elimina)
      return resultado("eliminacion", n == 0, d);
   return resultado("recorte", n == L * L / 2 && px[0][32 * L + 10] == 0xff000000 &&
                    px[0][32 * L + 50] == 0xff00ffff, d);
}

static int
p_doble_fuente(void)
{
   const struct vtx v[] = CUAD(0.5, 0.4, 0.4, 0.4, 1);
   struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio,
      .fs = est_dual_frag, .fs_tam = sizeof(est_dual_frag),
      .bl = { { .blendEnable = true, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
                .dstColorBlendFactor = VK_BLEND_FACTOR_SRC1_COLOR, .colorBlendOp = VK_BLEND_OP_ADD,
                .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
                .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xf } } },
      .v = v, .nv = 3 };
   const float cc[4] = { 0.2, 0.2, 0.2, 0.2 };
   dibujar(1, false, 1, cc, &p, 1, VK_NULL_HANDLE);
   /* 0.4 + 0.2 × (1, 0.5, 0) */
   char d[64];
   snprintf(d, sizeof(d), "%08x, quería ff668099", px[0][32 * L + 32]);
   return resultado("doble_fuente", cerca(px[0][32 * L + 32], 0xff668099, 1), d);
}

static int
p_cache(void)
{
   const struct vtx v[] = CUAD(0.5, 0, 1, 0, 1);
   struct pasada p = { .c = { .top = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .pl = pl_vacio,
                              .fs = est_bucle_frag, .fs_tam = sizeof(est_bucle_frag) }, .v = v, .nv = 3 };
   int mal = 0;
   size_t tam = 0;
   void *datos = NULL;
   for (int vez = 0; vez < 2; vez++) {
      /* 1.ª vez: caché vacía (se compila); 2.ª: otra caché creada con los datos de la primera */
      MIRA(vkCreatePipelineCache(dev, &(VkPipelineCacheCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = tam, .pInitialData = datos },
           NULL, &cache_actual));
      dibujar(1, false, 1, negro, &p, 1, VK_NULL_HANDLE);
      uint32_t a = px[0][32 * L + 32], b = px[0][10 * L + 63];
      char d[128];
      snprintf(d, sizeof(d), "%s: (32,32)=%08x quería ff00ff80, (63,10)=%08x quería ff00fffb",
               vez ? "desde la caché" : "compilado", a, b);
      mal += resultado(vez ? "cache" : "cache_compila", cerca(a, 0xff00ff80, 1) && cerca(b, 0xff00fffb, 1), d);
      if (!vez) {
         MIRA(vkGetPipelineCacheData(dev, cache_actual, &tam, NULL));
         datos = malloc(tam);
         MIRA(vkGetPipelineCacheData(dev, cache_actual, &tam, datos));
         if (tam < 256) {
            printf("cache            MAL: la caché solo tiene %zu bytes\n", tam);
            mal++;
         }
      }
      vkDestroyPipelineCache(dev, cache_actual, NULL);
      cache_actual = VK_NULL_HANDLE;
   }
   free(datos);
   return mal;
}

int
main(int argc, char **argv)
{
   VkPhysicalDeviceFeatures f = {
      .independentBlend = true, .fillModeNonSolid = true, .depthClamp = true, .depthBiasClamp = true,
      .wideLines = true, .logicOp = true, .depthBounds = true, .samplerAnisotropy = true, .largePoints = true,
      .shaderClipDistance = true, .shaderCullDistance = true, .dualSrcBlend = true,
   };
   static const char *const ext[] = { "VK_KHR_sampler_mirror_clamp_to_edge", "VK_EXT_custom_border_color",
                                      "VK_EXT_depth_clip_enable", "VK_EXT_provoking_vertex",
                                      "VK_KHR_line_rasterization", "VK_EXT_shader_demote_to_helper_invocation",
                                      "VK_KHR_shader_terminate_invocation" };
   ext_dispositivo = ext;
   n_ext_dispositivo = 7;
   static VkPhysicalDeviceShaderTerminateInvocationFeaturesKHR f_ti = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TERMINATE_INVOCATION_FEATURES_KHR,
      .shaderTerminateInvocation = VK_TRUE };
   static VkPhysicalDeviceShaderDemoteToHelperInvocationFeaturesEXT f_de = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES_EXT, .pNext = &f_ti,
      .shaderDemoteToHelperInvocation = VK_TRUE };
   static VkPhysicalDeviceLineRasterizationFeaturesKHR f_lr = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_KHR, .pNext = &f_de,
      .bresenhamLines = VK_TRUE,
      .smoothLines = VK_TRUE, .stippledBresenhamLines = VK_TRUE };
   static VkPhysicalDeviceProvokingVertexFeaturesEXT f_pv = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT, .pNext = &f_lr,
      .provokingVertexLast = VK_TRUE };
   static VkPhysicalDeviceDepthClipEnableFeaturesEXT f_dc = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT, .pNext = &f_pv,
      .depthClipEnable = VK_TRUE };
   pnext_dispositivo = &(VkPhysicalDeviceCustomBorderColorFeaturesEXT){
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, .pNext = &f_dc,
      .customBorderColors = VK_TRUE, .customBorderColorWithoutFormat = VK_TRUE };
   iniciar(&f);
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }, NULL, &pl_vacio));

   const char *solo = argc > 1 ? argv[1] : NULL;
   int fallos = 0;
#define SI(n) (!solo || !strcmp(solo, n))
   if (SI("blend_indep")) fallos += p_blend_indep();
   if (SI("lineas_poligono")) fallos += p_poligono(false);
   if (SI("puntos_poligono")) fallos += p_poligono(true);
   if (SI("depth_clamp")) fallos += p_depth_clamp();
   if (SI("depth_clip")) fallos += p_depth_clip();
   if (SI("provocador")) fallos += p_provocador();
   if (SI("demote")) fallos += p_demote();
   if (SI("terminar")) fallos += p_terminar();
   if (SI("bias_clamp")) fallos += p_bias_clamp();
   if (SI("lineas_anchas")) fallos += p_lineas_anchas();
   if (SI("punteado")) fallos += p_punteado();
   if (SI("logic_op")) fallos += p_logic_op();
   if (SI("depth_bounds")) fallos += p_depth_bounds();
   if (SI("anisotropia")) fallos += p_anisotropia();
   if (SI("espejo")) fallos += p_espejo();
   if (SI("borde")) fallos += p_borde();
   if (SI("puntos")) fallos += p_puntos();
   if (SI("recorte")) fallos += p_recorte(false);
   if (SI("eliminacion")) fallos += p_recorte(true);
   if (SI("doble_fuente")) fallos += p_doble_fuente();
   if (SI("cache")) fallos += p_cache();

   vkDestroyPipelineLayout(dev, pl_vacio, NULL);
   acabar();
   printf("RESULTADO: %s\n", fallos ? "hay fallos" : "todo bien");
   return fallos != 0;
}
