/*
 * Transform feedback (VK_EXT_transform_feedback).
 *
 *   ./xfb [prueba...]   sin argumentos, todas:
 *   basico        dos salidas en un buffer (paso 24), rasterizer discard y sin fragment shader
 *   dos_buffers   una salida en cada buffer (pasos 16 y 8)
 *   reanudar      dos tramos con contador: el segundo sigue donde acabó el primero
 *   limite        buffer para 3,5 vértices: solo cabe el primer triángulo
 *   byte_count    DrawIndirectByteCount con las posiciones capturadas
 *   con_raster    captura dibujando a la vez
 *   geometria     captura desde un shader de geometría
 *   consulta      consultas de XFB (escritas, necesarias): sin límite y con el buffer de limite;
 *                 con GetQueryPoolResults y con CmdCopyQueryPoolResults
 *   generadas     VK_EXT_primitives_generated_query: con descarte, dibujando, con GS y con una captura dentro
 *   anidadas      consulta de XFB y de primitivas generadas activas a la vez (comparten contador), en los dos
 *                 órdenes
 * SPDX-License-Identifier: MIT
 */
#define L 64
#include "comun.h"

#include "xfb_vert.spv.h"
#include "xfb2_vert.spv.h"
#include "xfb_pos_vert.spv.h"
#include "xfb_geom.spv.h"
#include "geo_vert.spv.h"
#include "geo_frag.spv.h"
#include "ms_vert.spv.h"
#include "ms_frag.spv.h"

#define RGBA8 VK_FORMAT_R8G8B8A8_UNORM
#define SPV(n) n, sizeof(n)
#define SENTINELA 0xdeadbeefu

static PFN_vkCmdBindTransformFeedbackBuffersEXT bind_xfb;
static PFN_vkCmdBeginTransformFeedbackEXT begin_xfb;
static PFN_vkCmdEndTransformFeedbackEXT end_xfb;
static PFN_vkCmdDrawIndirectByteCountEXT draw_byte_count;

static VkPipelineLayout pl;

static bool
pedida(int argc, char **argv, const char *n)
{
   for (int i = 1; i < argc; i++)
      if (!strcmp(argv[i], n))
         return true;
   return false;
}

static int malos;
static char primero[200];

#define FALLO(...) do { if (!malos++) snprintf(primero, sizeof(primero), __VA_ARGS__); } while (0)

static int
resultado(const char *nombre)
{
   if (malos)
      printf("%-12s MAL: %d fallos; el primero %s\n", nombre, malos, primero);
   else
      printf("%-12s bien\n", nombre);
   int r = malos ? 1 : 0;
   malos = 0;
   return r;
}

static void
mirar_f(const char *que, float v, float quiero)
{
   if (fabsf(v - quiero) > 1e-5f)
      FALLO("%s = %g, quería %g", que, v, quiero);
}

/* gs y fs pueden ser NULL; sin fs (o con descarte) no se rasteriza */
static VkPipeline
tuberia_x(const uint32_t *vs, size_t vs_tam, const uint32_t *gs, size_t gs_tam, const uint32_t *fs, size_t fs_tam,
          VkPrimitiveTopology top, bool descartar, VkRenderPass rp)
{
   VkPipelineShaderStageCreateInfo st[3];
   unsigned n = 0;
   VkShaderModule m[3];
   st[n] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = m[n] = modulo(vs, vs_tam), .pName = "main" };
   n++;
   if (gs) {
      st[n] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_GEOMETRY_BIT, .module = m[n] = modulo(gs, gs_tam), .pName = "main" };
      n++;
   }
   if (fs) {
      st[n] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = m[n] = modulo(fs, fs_tam), .pName = "main" };
      n++;
   }
   VkPipeline p;
   MIRA(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &(VkGraphicsPipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = n, .pStages = st,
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
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
           .pViewports = &(VkViewport){ 0, 0, L, L, 0, 1 }, .scissorCount = 1,
           .pScissors = &(VkRect2D){ { 0, 0 }, { L, L } } },
        .pRasterizationState = &(VkPipelineRasterizationStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
           .rasterizerDiscardEnable = descartar, .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1 },
        .pMultisampleState = &(VkPipelineMultisampleStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
           .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT },
        .pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
           .pAttachments = &(VkPipelineColorBlendAttachmentState){ .colorWriteMask = 0xf } },
        .layout = pl, .renderPass = rp }, NULL, &p));
   for (unsigned i = 0; i < n; i++)
      vkDestroyShaderModule(dev, m[i], NULL);
   return p;
}

/* destino de L x L, render pass que lo borra a negro y framebuffer */
struct destino {
   struct img img;
   VkRenderPass rp;
   VkFramebuffer fb;
};

static struct destino
destino(void)
{
   struct destino d;
   d.img = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   d.rp = render_pass(RGBA8, true);
   MIRA(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = d.rp, .attachmentCount = 1, .pAttachments = &d.img.v, .width = L, .height = L,
        .layers = 1 }, NULL, &d.fb));
   return d;
}

static void
destino_fin(struct destino *d)
{
   vkDestroyFramebuffer(dev, d->fb, NULL);
   vkDestroyRenderPass(dev, d->rp, NULL);
   imagen_fin(&d->img);
}

static void
empezar_rp(VkCommandBuffer cb, const struct destino *d)
{
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = d->rp, .framebuffer = d->fb, .renderArea = { { 0, 0 }, { L, L } }, .clearValueCount = 1,
        .pClearValues = &(VkClearValue){ .color = { { 0, 0, 0, 0 } } } }, VK_SUBPASS_CONTENTS_INLINE);
}

static struct buf
xbuf(size_t tam)
{
   struct buf b = buffer(tam, VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT |
                              VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT |
                              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
   for (size_t i = 0; i < tam / 4; i++)
      ((uint32_t *)b.p)[i] = SENTINELA;
   return b;
}

/* 6 vértices: dos triángulos con pos.w = 10 + i */
static const float verts[6][4] = {
   { -1, -1, 0, 10 }, { 1, -1, 0, 11 }, { -1, 1, 0, 12 },
   { 1, -1, 0, 13 }, { 1, 1, 0, 14 }, { -1, 1, 0, 15 },
};

static struct buf
vertices(void)
{
   struct buf b = buffer(sizeof(verts), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   memcpy(b.p, verts, sizeof(verts));
   return b;
}

/* lo que captura xfb.vert del vértice i (24 bytes: a = pos·2, b = (i, 7)) */
static void
mirar_vertice(const float *f, int i, const char *donde)
{
   char q[64];
   for (int c = 0; c < 4; c++) {
      snprintf(q, sizeof(q), "%s v%d a.%c", donde, i, "xyzw"[c]);
      mirar_f(q, f[c], verts[i][c] * 2);
   }
   snprintf(q, sizeof(q), "%s v%d b.x", donde, i);
   mirar_f(q, f[4], (float)i);
   snprintf(q, sizeof(q), "%s v%d b.y", donde, i);
   mirar_f(q, f[5], 7);
}

static void
mirar_sentinela(const struct buf *b, size_t desde, size_t hasta)
{
   for (size_t i = desde / 4; i < hasta / 4; i++)
      if (((const uint32_t *)b->p)[i] != SENTINELA)
         FALLO("palabra %zu = %08x, debía quedar sin tocar", i, ((const uint32_t *)b->p)[i]);
}

/* Captura con xfb.vert: n tramos de 3 vértices (con contador entre tramos); buffer de «tam» bytes */
static void
capturar(VkPipeline p, const struct destino *d, struct buf *vb, struct buf *x, VkDeviceSize tam,
         struct buf *contador, unsigned tramos)
{
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, d);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb->b, (VkDeviceSize[]){ 0 });
   bind_xfb(cb, 0, 1, &x->b, (VkDeviceSize[]){ 0 }, &tam);
   for (unsigned t = 0; t < tramos; t++) {
      begin_xfb(cb, 0, contador && t ? 1 : 0, contador ? &contador->b : NULL, (VkDeviceSize[]){ 0 });
      vkCmdDraw(cb, tramos == 1 ? 6 : 3, 1, 3 * t, 0);
      end_xfb(cb, 0, contador ? 1 : 0, contador ? &contador->b : NULL, (VkDeviceSize[]){ 0 });
   }
   vkCmdEndRenderPass(cb);
   terminar(cb);
}

static int
p_basico(void)
{
   struct destino d = destino();
   VkPipeline p = tuberia_x(SPV(xfb_vert), NULL, 0, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, d.rp);
   struct buf vb = vertices(), x = xbuf(256);
   capturar(p, &d, &vb, &x, VK_WHOLE_SIZE, NULL, 1);
   for (int i = 0; i < 6; i++)
      mirar_vertice((const float *)x.p + 6 * i, i, "");
   mirar_sentinela(&x, 6 * 24, 256);
   vkDestroyPipeline(dev, p, NULL);
   buffer_fin(&x);
   buffer_fin(&vb);
   destino_fin(&d);
   return resultado("basico");
}

static int
p_dos_buffers(void)
{
   struct destino d = destino();
   VkPipeline p = tuberia_x(SPV(xfb2_vert), NULL, 0, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, d.rp);
   struct buf vb = vertices(), x0 = xbuf(256), x1 = xbuf(256);
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, &d);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   bind_xfb(cb, 0, 2, (VkBuffer[]){ x0.b, x1.b }, (VkDeviceSize[]){ 0, 0 }, NULL);
   begin_xfb(cb, 0, 0, NULL, NULL);
   vkCmdDraw(cb, 6, 1, 0, 0);
   end_xfb(cb, 0, 0, NULL, NULL);
   vkCmdEndRenderPass(cb);
   terminar(cb);
   char q[64];
   for (int i = 0; i < 6; i++) {
      for (int c = 0; c < 4; c++) {
         snprintf(q, sizeof(q), "buffer 0 v%d .%c", i, "xyzw"[c]);
         mirar_f(q, ((const float *)x0.p)[4 * i + c], verts[i][c] * 2);
      }
      snprintf(q, sizeof(q), "buffer 1 v%d .x", i);
      mirar_f(q, ((const float *)x1.p)[2 * i], (float)i);
      snprintf(q, sizeof(q), "buffer 1 v%d .y", i);
      mirar_f(q, ((const float *)x1.p)[2 * i + 1], 7);
   }
   mirar_sentinela(&x0, 6 * 16, 256);
   mirar_sentinela(&x1, 6 * 8, 256);
   vkDestroyPipeline(dev, p, NULL);
   buffer_fin(&x0);
   buffer_fin(&x1);
   buffer_fin(&vb);
   destino_fin(&d);
   return resultado("dos_buffers");
}

static int
p_reanudar(void)
{
   struct destino d = destino();
   VkPipeline p = tuberia_x(SPV(xfb_vert), NULL, 0, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, d.rp);
   struct buf vb = vertices(), x = xbuf(256), cont = xbuf(64);
   capturar(p, &d, &vb, &x, VK_WHOLE_SIZE, &cont, 2);
   for (int i = 0; i < 6; i++)
      mirar_vertice((const float *)x.p + 6 * i, i, "");
   mirar_sentinela(&x, 6 * 24, 256);
   if (*(uint32_t *)cont.p != 6 * 24)
      FALLO("contador = %u, quería %u", *(uint32_t *)cont.p, 6 * 24);
   vkDestroyPipeline(dev, p, NULL);
   buffer_fin(&x);
   buffer_fin(&cont);
   buffer_fin(&vb);
   destino_fin(&d);
   return resultado("reanudar");
}

static int
p_limite(void)
{
   struct destino d = destino();
   VkPipeline p = tuberia_x(SPV(xfb_vert), NULL, 0, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, d.rp);
   struct buf vb = vertices(), x = xbuf(256), cont = xbuf(64);
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, &d);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   bind_xfb(cb, 0, 1, &x.b, (VkDeviceSize[]){ 0 }, (VkDeviceSize[]){ 84 });
   begin_xfb(cb, 0, 0, NULL, NULL);
   vkCmdDraw(cb, 6, 1, 0, 0);
   end_xfb(cb, 0, 1, &cont.b, (VkDeviceSize[]){ 0 });
   vkCmdEndRenderPass(cb);
   terminar(cb);
   for (int i = 0; i < 3; i++)
      mirar_vertice((const float *)x.p + 6 * i, i, "");
   mirar_sentinela(&x, 3 * 24, 256);
   if (*(uint32_t *)cont.p != 3 * 24)
      FALLO("contador = %u, quería %u", *(uint32_t *)cont.p, 3 * 24);
   vkDestroyPipeline(dev, p, NULL);
   buffer_fin(&x);
   buffer_fin(&cont);
   buffer_fin(&vb);
   destino_fin(&d);
   return resultado("limite");
}

/* captura las posiciones de dos triángulos que cubren la mitad izquierda y los dibuja con
 * DrawIndirectByteCount en rojo */
static int
p_byte_count(void)
{
   struct destino d = destino();
   VkPipeline cap = tuberia_x(SPV(xfb_pos_vert), NULL, 0, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true,
                              d.rp);
   VkPipeline dib = tuberia_x(SPV(ms_vert), NULL, 0, SPV(ms_frag), VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false,
                              d.rp);
   const float mitad[6][4] = { { -1, -1, 0, 0 }, { 0, -1, 0, 0 }, { -1, 1, 0, 0 },
                               { 0, -1, 0, 0 }, { 0, 1, 0, 0 }, { -1, 1, 0, 0 } };
   struct buf vb = buffer(sizeof(mitad), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT), x = xbuf(256), cont = xbuf(64);
   memcpy(vb.p, mitad, sizeof(mitad));
   struct buf b = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, &d);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, cap);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   bind_xfb(cb, 0, 1, &x.b, (VkDeviceSize[]){ 0 }, NULL);
   begin_xfb(cb, 0, 0, NULL, NULL);
   vkCmdDraw(cb, 6, 1, 0, 0);
   end_xfb(cb, 0, 1, &cont.b, (VkDeviceSize[]){ 0 });
   vkCmdEndRenderPass(cb);
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                        &(VkMemoryBarrier){ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT }, 0, NULL, 0, NULL);
   empezar_rp(cb, &d);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dib);
   vkCmdBindVertexBuffers(cb, 0, 1, &x.b, (VkDeviceSize[]){ 0 });
   vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, (float[]){ 1, 0, 0, 1 });
   draw_byte_count(cb, 1, 0, cont.b, 0, 0, 16);
   vkCmdEndRenderPass(cb);
   copiar_a_buffer(cb, d.img.i, b.b);
   terminar(cb);
   const uint32_t *px = b.p;
   for (int y = 1; y < L; y += 6) {
      if (px[y * L + 3] != 0xff0000ff)
         FALLO("(3,%d) = %08x, quería rojo", y, px[y * L + 3]);
      if (px[y * L + L - 3] != 0)
         FALLO("(%d,%d) = %08x, quería negro", L - 3, y, px[y * L + L - 3]);
   }
   if (*(uint32_t *)cont.p != 6 * 16)
      FALLO("contador = %u, quería %u", *(uint32_t *)cont.p, 6 * 16);
   vkDestroyPipeline(dev, cap, NULL);
   vkDestroyPipeline(dev, dib, NULL);
   buffer_fin(&b);
   buffer_fin(&x);
   buffer_fin(&cont);
   buffer_fin(&vb);
   destino_fin(&d);
   return resultado("byte_count");
}

static int
p_con_raster(void)
{
   struct destino d = destino();
   /* geo.frag pinta la salida «a» (location 0) = pos·2: con pos.w ≥ 10 el alfa sale 1 */
   VkPipeline p = tuberia_x(SPV(xfb_vert), NULL, 0, SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false,
                            d.rp);
   struct buf vb = vertices(), x = xbuf(256);
   struct buf b = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, &d);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   bind_xfb(cb, 0, 1, &x.b, (VkDeviceSize[]){ 0 }, NULL);
   begin_xfb(cb, 0, 0, NULL, NULL);
   vkCmdDraw(cb, 6, 1, 0, 0);
   end_xfb(cb, 0, 0, NULL, NULL);
   vkCmdEndRenderPass(cb);
   copiar_a_buffer(cb, d.img.i, b.b);
   terminar(cb);
   for (int i = 0; i < 6; i++)
      mirar_vertice((const float *)x.p + 6 * i, i, "");
   const uint32_t *px = b.p;
   for (int i = 0; i < L * L; i += 37)
      if ((px[i] >> 24) != 0xff)
         FALLO("(%d,%d) = %08x: no se dibujó", i % L, i / L, px[i]);
   vkDestroyPipeline(dev, p, NULL);
   buffer_fin(&b);
   buffer_fin(&x);
   buffer_fin(&vb);
   destino_fin(&d);
   return resultado("con_raster");
}

static int
p_geometria(void)
{
   struct destino d = destino();
   VkPipeline p = tuberia_x(SPV(geo_vert), SPV(xfb_geom), NULL, 0, VK_PRIMITIVE_TOPOLOGY_POINT_LIST, true, d.rp);
   const float pts[2][4] = { { 0.25f, -0.5f, 0, 0.3f }, { -0.75f, 0.5f, 0, 0.6f } };
   struct buf vb = buffer(sizeof(pts), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT), x = xbuf(256);
   memcpy(vb.p, pts, sizeof(pts));
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, &d);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   bind_xfb(cb, 0, 1, &x.b, (VkDeviceSize[]){ 0 }, NULL);
   begin_xfb(cb, 0, 0, NULL, NULL);
   vkCmdDraw(cb, 2, 1, 0, 0);
   end_xfb(cb, 0, 0, NULL, NULL);
   vkCmdEndRenderPass(cb);
   terminar(cb);
   char q[64];
   for (int k = 0; k < 2; k++)
      for (int i = 0; i < 3; i++) {
         const float *g = (const float *)x.p + 4 * (3 * k + i);
         const float quiero[4] = { pts[k][0], pts[k][1], (float)i, pts[k][3] };
         for (int c = 0; c < 4; c++) {
            snprintf(q, sizeof(q), "punto %d vértice %d .%c", k, i, "xyzw"[c]);
            mirar_f(q, g[c], quiero[c]);
         }
      }
   mirar_sentinela(&x, 6 * 16, 256);
   vkDestroyPipeline(dev, p, NULL);
   buffer_fin(&x);
   buffer_fin(&vb);
   destino_fin(&d);
   return resultado("geometria");
}

static int
p_consulta(void)
{
   struct destino d = destino();
   VkPipeline p = tuberia_x(SPV(xfb_vert), NULL, 0, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, d.rp);
   struct buf vb = vertices(), x0 = xbuf(256), x1 = xbuf(256);
   struct buf cop = buffer(2 * 12, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(cop.p, 0xcd, 2 * 12);
   VkQueryPool qp;
   MIRA(vkCreateQueryPool(dev, &(VkQueryPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT, .queryCount = 2 }, NULL, &qp));
   VkCommandBuffer cb = empezar();
   vkCmdResetQueryPool(cb, qp, 0, 2);
   empezar_rp(cb, &d);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   /* 0: caben los dos triángulos; 1: solo uno (84 bytes = 3,5 vértices) y la consulta empieza de cero */
   for (int q = 0; q < 2; q++) {
      bind_xfb(cb, 0, 1, q ? &x1.b : &x0.b, (VkDeviceSize[]){ 0 }, (VkDeviceSize[]){ q ? 84 : VK_WHOLE_SIZE });
      vkCmdBeginQuery(cb, qp, q, 0);
      begin_xfb(cb, 0, 0, NULL, NULL);
      vkCmdDraw(cb, 6, 1, 0, 0);
      end_xfb(cb, 0, 0, NULL, NULL);
      vkCmdEndQuery(cb, qp, q);
   }
   vkCmdEndRenderPass(cb);
   vkCmdCopyQueryPoolResults(cb, qp, 0, 2, cop.b, 0, 12, VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
   terminar(cb);

   const uint64_t quiero[2][2] = { { 2, 2 }, { 1, 2 } };
   uint64_t r[2][3];
   memset(r, 0xcd, sizeof(r));
   VkResult res = vkGetQueryPoolResults(dev, qp, 0, 2, sizeof(r), r, sizeof(r[0]),
                                        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
   if (res != VK_SUCCESS)
      FALLO("vkGetQueryPoolResults = %d", res);
   const uint32_t *c = cop.p;
   for (int q = 0; q < 2; q++) {
      if (r[q][0] != quiero[q][0] || r[q][1] != quiero[q][1] || r[q][2] != 1)
         FALLO("consulta %d: escritas %llu, necesarias %llu, lista %llu; quería %llu, %llu, 1", q,
               (unsigned long long)r[q][0], (unsigned long long)r[q][1], (unsigned long long)r[q][2],
               (unsigned long long)quiero[q][0], (unsigned long long)quiero[q][1]);
      if (c[3 * q] != quiero[q][0] || c[3 * q + 1] != quiero[q][1] || c[3 * q + 2] != 1)
         FALLO("copia %d: %u, %u, %u; quería %llu, %llu, 1", q, c[3 * q], c[3 * q + 1], c[3 * q + 2],
               (unsigned long long)quiero[q][0], (unsigned long long)quiero[q][1]);
   }
   vkDestroyQueryPool(dev, qp, NULL);
   vkDestroyPipeline(dev, p, NULL);
   buffer_fin(&cop);
   buffer_fin(&x0);
   buffer_fin(&x1);
   buffer_fin(&vb);
   destino_fin(&d);
   return resultado("consulta");
}

static int
p_generadas(void)
{
   struct destino d = destino();
   VkPipeline pd = tuberia_x(SPV(xfb_vert), NULL, 0, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, d.rp);
   VkPipeline pr = tuberia_x(SPV(xfb_vert), NULL, 0, SPV(geo_frag), VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false,
                             d.rp);
   VkPipeline pg = tuberia_x(SPV(geo_vert), SPV(xfb_geom), NULL, 0, VK_PRIMITIVE_TOPOLOGY_POINT_LIST, true, d.rp);
   const float pts[2][4] = { { 0.25f, -0.5f, 0, 0.3f }, { -0.75f, 0.5f, 0, 0.6f } };
   struct buf vb = vertices(), vp = buffer(sizeof(pts), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT), x = xbuf(256);
   memcpy(vp.p, pts, sizeof(pts));
   struct buf cop = buffer(4 * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   struct buf img = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(cop.p, 0xcd, 4 * 8);
   VkQueryPool qp;
   MIRA(vkCreateQueryPool(dev, &(VkQueryPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT, .queryCount = 4 }, NULL, &qp));
   VkCommandBuffer cb = empezar();
   vkCmdResetQueryPool(cb, qp, 0, 4);
   empezar_rp(cb, &d);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   /* 0: descarte, 2 triángulos */
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pd);
   vkCmdBeginQuery(cb, qp, 0, 0);
   vkCmdDraw(cb, 6, 1, 0, 0);
   vkCmdEndQuery(cb, qp, 0);
   /* 1: dibujando el triángulo de abajo a la izquierda (y tiene que pintarse) */
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr);
   vkCmdBeginQuery(cb, qp, 1, 0);
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndQuery(cb, qp, 1);
   /* 2: GS que hace un triángulo de cada uno de 2 puntos */
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pg);
   vkCmdBindVertexBuffers(cb, 0, 1, &vp.b, (VkDeviceSize[]){ 0 });
   vkCmdBeginQuery(cb, qp, 2, 0);
   vkCmdDraw(cb, 2, 1, 0, 0);
   vkCmdEndQuery(cb, qp, 2);
   /* 3: captura de verdad dentro de la consulta (2 triángulos) y después otro draw sin captura (1) */
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pd);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   vkCmdBeginQuery(cb, qp, 3, 0);
   bind_xfb(cb, 0, 1, &x.b, (VkDeviceSize[]){ 0 }, NULL);
   begin_xfb(cb, 0, 0, NULL, NULL);
   vkCmdDraw(cb, 6, 1, 0, 0);
   end_xfb(cb, 0, 0, NULL, NULL);
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndQuery(cb, qp, 3);
   vkCmdEndRenderPass(cb);
   copiar_a_buffer(cb, d.img.i, img.b);
   vkCmdCopyQueryPoolResults(cb, qp, 0, 4, cop.b, 0, 8, VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
   terminar(cb);
   uint64_t r[4];
   MIRA(vkGetQueryPoolResults(dev, qp, 0, 4, sizeof(r), r, 8, VK_QUERY_RESULT_64_BIT));
   const uint32_t *c = cop.p;
   const uint64_t quiero[4] = { 2, 1, 2, 3 };
   for (int q = 0; q < 4; q++)
      if (r[q] != quiero[q] || c[2 * q] != quiero[q] || c[2 * q + 1] != 1)
         FALLO("consulta %d: %llu (copia %u, lista %u), quería %llu", q, (unsigned long long)r[q], c[2 * q],
               c[2 * q + 1], (unsigned long long)quiero[q]);
   for (int i = 0; i < 6; i++)
      mirar_vertice((const float *)x.p + 6 * i, i, "captura");
   mirar_sentinela(&x, 6 * 24, 256);
   const uint32_t *px = img.p;
   if ((px[(L / 4) * L + L / 4] >> 24) != 0xff || px[(3 * L / 4) * L + 3 * L / 4] != 0)
      FALLO("dibujo: dentro %08x, fuera %08x", px[(L / 4) * L + L / 4], px[(3 * L / 4) * L + 3 * L / 4]);
   vkDestroyQueryPool(dev, qp, NULL);
   vkDestroyPipeline(dev, pd, NULL);
   vkDestroyPipeline(dev, pr, NULL);
   vkDestroyPipeline(dev, pg, NULL);
   buffer_fin(&cop);
   buffer_fin(&img);
   buffer_fin(&x);
   buffer_fin(&vp);
   buffer_fin(&vb);
   destino_fin(&d);
   return resultado("generadas");
}

static int
p_anidadas(void)
{
   struct destino d = destino();
   VkPipeline p = tuberia_x(SPV(xfb_vert), NULL, 0, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, d.rp);
   struct buf vb = vertices(), x0 = xbuf(256), x1 = xbuf(512);
   struct buf cg = buffer(2 * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT), cx = buffer(2 * 12, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(cg.p, 0xcd, 2 * 8);
   memset(cx.p, 0xcd, 2 * 12);
   VkQueryPool qg, qx;
   MIRA(vkCreateQueryPool(dev, &(VkQueryPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT, .queryCount = 2 }, NULL, &qg));
   MIRA(vkCreateQueryPool(dev, &(VkQueryPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT, .queryCount = 2 }, NULL, &qx));
   VkCommandBuffer cb = empezar();
   vkCmdResetQueryPool(cb, qg, 0, 2);
   vkCmdResetQueryPool(cb, qx, 0, 2);
   empezar_rp(cb, &d);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   /* A: generadas por fuera (1 triángulo antes); XFB dentro (captura de 2 triángulos); después 1 sin captura */
   vkCmdBeginQuery(cb, qg, 0, 0);
   vkCmdDraw(cb, 3, 1, 0, 0);
   bind_xfb(cb, 0, 1, &x0.b, (VkDeviceSize[]){ 0 }, NULL);
   vkCmdBeginQuery(cb, qx, 0, 0);
   begin_xfb(cb, 0, 0, NULL, NULL);
   vkCmdDraw(cb, 6, 1, 0, 0);
   end_xfb(cb, 0, 0, NULL, NULL);
   vkCmdEndQuery(cb, qx, 0);
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndQuery(cb, qg, 0);
   /* B: XFB por fuera (1 + 2 + 1 triángulos capturados); generadas solo alrededor de los 2 del medio */
   bind_xfb(cb, 0, 1, &x1.b, (VkDeviceSize[]){ 0 }, NULL);
   vkCmdBeginQuery(cb, qx, 1, 0);
   begin_xfb(cb, 0, 0, NULL, NULL);
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdBeginQuery(cb, qg, 1, 0);
   vkCmdDraw(cb, 6, 1, 0, 0);
   vkCmdEndQuery(cb, qg, 1);
   vkCmdDraw(cb, 3, 1, 0, 0);
   end_xfb(cb, 0, 0, NULL, NULL);
   vkCmdEndQuery(cb, qx, 1);
   vkCmdEndRenderPass(cb);
   vkCmdCopyQueryPoolResults(cb, qg, 0, 2, cg.b, 0, 8, VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
   vkCmdCopyQueryPoolResults(cb, qx, 0, 2, cx.b, 0, 12, VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
   terminar(cb);
   uint64_t rg[2], rx[2][2];
   MIRA(vkGetQueryPoolResults(dev, qg, 0, 2, sizeof(rg), rg, 8, VK_QUERY_RESULT_64_BIT));
   MIRA(vkGetQueryPoolResults(dev, qx, 0, 2, sizeof(rx), rx, 16, VK_QUERY_RESULT_64_BIT));
   const uint64_t qgq[2] = { 4, 2 }, qxq[2][2] = { { 2, 2 }, { 4, 4 } };
   const uint32_t *g = cg.p, *xx = cx.p;
   for (int q = 0; q < 2; q++) {
      if (rg[q] != qgq[q] || g[2 * q] != qgq[q] || g[2 * q + 1] != 1)
         FALLO("%c: generadas %llu (copia %u, lista %u), quería %llu", 'A' + q, (unsigned long long)rg[q],
               g[2 * q], g[2 * q + 1], (unsigned long long)qgq[q]);
      if (rx[q][0] != qxq[q][0] || rx[q][1] != qxq[q][1] || xx[3 * q] != qxq[q][0] ||
          xx[3 * q + 1] != qxq[q][1] || xx[3 * q + 2] != 1)
         FALLO("%c: XFB %llu/%llu (copia %u/%u, lista %u), quería %llu/%llu", 'A' + q,
               (unsigned long long)rx[q][0], (unsigned long long)rx[q][1], xx[3 * q], xx[3 * q + 1], xx[3 * q + 2],
               (unsigned long long)qxq[q][0], (unsigned long long)qxq[q][1]);
   }
   vkDestroyQueryPool(dev, qg, NULL);
   vkDestroyQueryPool(dev, qx, NULL);
   vkDestroyPipeline(dev, p, NULL);
   buffer_fin(&cg);
   buffer_fin(&cx);
   buffer_fin(&x0);
   buffer_fin(&x1);
   buffer_fin(&vb);
   destino_fin(&d);
   return resultado("anidadas");
}

int
main(int argc, char **argv)
{
   static const char *const ext[] = { "VK_EXT_transform_feedback", "VK_EXT_primitives_generated_query" };
   VkPhysicalDevicePrimitivesGeneratedQueryFeaturesEXT pg = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVES_GENERATED_QUERY_FEATURES_EXT,
      .primitivesGeneratedQuery = VK_TRUE, .primitivesGeneratedQueryWithRasterizerDiscard = VK_TRUE };
   VkPhysicalDeviceTransformFeedbackFeaturesEXT xf = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT, .pNext = &pg,
      .transformFeedback = VK_TRUE };
   ext_dispositivo = ext;
   n_ext_dispositivo = 2;
   pnext_dispositivo = &xf;
   iniciar(&(VkPhysicalDeviceFeatures){ .geometryShader = VK_TRUE });
   bind_xfb = (PFN_vkCmdBindTransformFeedbackBuffersEXT)
      vkGetDeviceProcAddr(dev, "vkCmdBindTransformFeedbackBuffersEXT");
   begin_xfb = (PFN_vkCmdBeginTransformFeedbackEXT)vkGetDeviceProcAddr(dev, "vkCmdBeginTransformFeedbackEXT");
   end_xfb = (PFN_vkCmdEndTransformFeedbackEXT)vkGetDeviceProcAddr(dev, "vkCmdEndTransformFeedbackEXT");
   draw_byte_count = (PFN_vkCmdDrawIndirectByteCountEXT)
      vkGetDeviceProcAddr(dev, "vkCmdDrawIndirectByteCountEXT");
   if (!bind_xfb || !begin_xfb || !end_xfb || !draw_byte_count) {
      fprintf(stderr, "sin funciones de VK_EXT_transform_feedback\n");
      return 1;
   }
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
        .pPushConstantRanges = &(VkPushConstantRange){ VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 } }, NULL, &pl));
#define SI(n) (argc < 2 || pedida(argc, argv, n))
   int fallos = 0;
   if (SI("basico")) fallos += p_basico();
   if (SI("dos_buffers")) fallos += p_dos_buffers();
   if (SI("reanudar")) fallos += p_reanudar();
   if (SI("limite")) fallos += p_limite();
   if (SI("byte_count")) fallos += p_byte_count();
   if (SI("con_raster")) fallos += p_con_raster();
   if (SI("geometria")) fallos += p_geometria();
   if (SI("consulta")) fallos += p_consulta();
   if (SI("generadas")) fallos += p_generadas();
   if (SI("anidadas")) fallos += p_anidadas();
   printf(fallos ? "RESULTADO: %d fallos\n" : "RESULTADO: todo bien\n", fallos);
   vkDestroyPipelineLayout(dev, pl, NULL);
   acabar();
   return fallos ? 1 : 0;
}
