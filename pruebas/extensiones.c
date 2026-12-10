/*
 * Extensiones sueltas (de 1.2 y 1.3) sobre Vulkan 1.1.
 *
 *   ./extensiones [prueba...]   sin argumentos, todas:
 *   dinamico      VK_KHR_dynamic_rendering sin render pass + VK_EXT_extended_dynamic_state(2): un cuadrante por
 *                 caso con viewport/scissor «with count», cara frontal, cull, descarte y paso de vértices dinámicos
 *   u8            índices de 8 bits (VK_KHR_index_type_uint8) con reinicio de primitiva dinámico (0xff)
 *   sin_imagenes  VK_KHR_imageless_framebuffer (la vista va en vkCmdBeginRenderPass)
 *   timeline      VK_KHR_timeline_semaphore: señal desde la CPU y la cola, espera antes de la señal
 *   reset         VK_EXT_host_query_reset: oclusión, reset desde la CPU y VK_NOT_READY
 *   resolver_z    VK_KHR_depth_stencil_resolve: profundidad 4x (borrado + ClearAttachments) → 1x con SAMPLE_ZERO,
 *                 D32 y D24S8 (también el estarcido), y D24S8 con un aspecto en NONE (independentResolveNone)
 *   divisor       VK_EXT_vertex_attribute_divisor: color por instancia con divisor 2 y con divisor 0
 *   aspectos      D24S8: subir y leer la profundidad y el estarcido por separado (cada uno conserva el otro), y
 *                 CopyImage de un solo aspecto entre dos D24S8
 *   dmabuf        VK_EXT_external_memory_dma_buf: exportar, importar en el mismo dispositivo (el mismo BO de GEM),
 *                 liberar la importada y seguir usando la original; importar en otro dispositivo y leer
 *   vi            VK_EXT_vertex_input_dynamic_state: el mismo pipeline con dos vkCmdSetVertexInputEXT (RGB32F con paso
 *                 12, w por defecto 1; y RGBA32F con paso 20 desde el byte 4)
 *   sync2         VK_KHR_synchronization2 y copy_commands2: FillBuffer, PipelineBarrier2, CopyBuffer2 y QueueSubmit2
 *   nada          VK_KHR_load_store_op_none: un renderizado con LOAD/STORE_OP_NONE deja la imagen como estaba
 *   reinicio      VK_EXT_primitive_topology_list_restart: índices {3, reinicio, 0, 1, 2} en una lista de triángulos
 *                 dibujan solo el triángulo 0 1 2
 *   escritura     VK_EXT_color_write_enable: el mismo triángulo con la escritura activada y desactivada
 *   bda           bufferDeviceAddress en un fragment shader: el color se lee por un puntero (push constant)
 *   colocado      VK_EXT_map_memory_placed: mapeo en una dirección reservada, una copia de la GPU lo ve, y al
 *                 desmapear con RESERVE el hueco sigue reservado
 *   presupuesto   VK_EXT_memory_budget: el uso del montón sube 16 MiB al reservarlos y vuelve al liberarlos
 *   borra_zs      vkCmdClearDepthStencilImage: D24S8 solo la profundidad y solo el estarcido (el otro se conserva),
 *                 D32F y D16 enteras
 *   condicional   VK_EXT_conditional_rendering: draws y ClearAttachments con valores 7, 0, 0 invertido y
 *                 0x80000000; consulta de oclusión dentro de una condición falsa; el borrado del loadOp y
 *                 ClearColorImage no se condicionan
 *   logica        extendedDynamicState2LogicOp: COPY, XOR dos veces, INVERT y NO_OP, un cuadrante cada uno
 * SPDX-License-Identifier: MIT
 */
#define L 32
#include "comun.h"
#include <unistd.h>
#include <sys/mman.h>

#include "geo_vert.spv.h"
#include "geo_frag.spv.h"
#include "bda_frag.spv.h"
#include "div_vert.spv.h"

#define RGBA8 VK_FORMAT_R8G8B8A8_UNORM

static bool
pedida(int argc, char **argv, const char *n)
{
   for (int i = 1; i < argc; i++)
      if (!strcmp(argv[i], n))
         return true;
   return false;
}

static int malos;
static char primero[160];
#define FALLO(...) do { if (!malos++) snprintf(primero, sizeof(primero), __VA_ARGS__); } while (0)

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

static uint32_t
rgba(float r, float g, float b, float a)
{
   return (uint32_t)lrintf(r * 255) | (uint32_t)lrintf(g * 255) << 8 | (uint32_t)lrintf(b * 255) << 16 |
          (uint32_t)lrintf(a * 255) << 24;
}

static void
mirar(const struct buf *b, int x, int y, uint32_t quiero)
{
   uint32_t v = ((const uint32_t *)b->p)[y * L + x];
   for (int c = 0; c < 4; c++)
      if (abs((int)((v >> (8 * c)) & 0xff) - (int)((quiero >> (8 * c)) & 0xff)) > 1) {
         FALLO("(%d,%d) = %08x, quería %08x", x, y, v, quiero);
         return;
      }
}

static void
igual(const char *que, uint64_t v, uint64_t quiero)
{
   if (v != quiero)
      FALLO("%s = %llu, quería %llu", que, (unsigned long long)v, (unsigned long long)quiero);
}

static VkPipelineLayout pl;

/* geo.vert (posición xyz, color en w) + geo.frag; renderPass nulo = dynamic rendering */
static bool logica;   /* tuberia(): con logic op (de estado dinámico) */

static bool vi_dinamica;   /* VK_EXT_vertex_input_dynamic_state */
static VkPipelineLayout tub_pl;   /* si no es nulo, este layout y tub_fs en vez de pl y geo.frag */
static const uint32_t *tub_fs;
static size_t tub_fs_tam;
static bool cwe_dinamica;  /* VK_EXT_color_write_enable */

static VkPipeline
tuberia(VkRenderPass rp, bool dinamica)
{
   VkShaderModule v = modulo(geo_vert, sizeof(geo_vert)),
                  f = tub_fs ? modulo(tub_fs, tub_fs_tam) : modulo(geo_frag, sizeof(geo_frag));
   const VkDynamicState dyn[] = {
      VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, VK_DYNAMIC_STATE_CULL_MODE,
      VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE,
      VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE,
      VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_LOGIC_OP_EXT,
   };
   /* con vi_dinamica, la entrada de vértices entera en vez del paso */
   VkDynamicState dyn2[sizeof(dyn) / sizeof(dyn[0]) + 1];
   memcpy(dyn2, dyn, sizeof(dyn));
   uint32_t ndyn = sizeof(dyn) / sizeof(dyn[0]) - !logica;
   if (vi_dinamica)
      dyn2[7] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
   if (cwe_dinamica)
      dyn2[ndyn++] = VK_DYNAMIC_STATE_COLOR_WRITE_ENABLE_EXT;
   VkPipeline p;
   MIRA(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &(VkGraphicsPipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = rp ? NULL : &(VkPipelineRenderingCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
           .pColorAttachmentFormats = (VkFormat[]){ RGBA8 } },
        .stageCount = 2,
        .pStages = (VkPipelineShaderStageCreateInfo[]){
           { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = v, .pName = "main" },
           { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = f, .pName = "main" } },
        .pVertexInputState = vi_dinamica ? NULL : &(VkPipelineVertexInputStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
           .vertexBindingDescriptionCount = 1,
           .pVertexBindingDescriptions = &(VkVertexInputBindingDescription){ 0, 16, VK_VERTEX_INPUT_RATE_VERTEX },
           .vertexAttributeDescriptionCount = 1,
           .pVertexAttributeDescriptions = &(VkVertexInputAttributeDescription){
              0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 } },
        .pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
           .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST },
        .pViewportState = &(VkPipelineViewportStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
           .viewportCount = dinamica ? 0 : 1, .pViewports = &(VkViewport){ 0, 0, L, L, 0, 1 },
           .scissorCount = dinamica ? 0 : 1, .pScissors = &(VkRect2D){ { 0, 0 }, { L, L } } },
        .pRasterizationState = &(VkPipelineRasterizationStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
           .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1 },
        .pMultisampleState = &(VkPipelineMultisampleStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
           .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT },
        .pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
           .logicOpEnable = logica, .logicOp = VK_LOGIC_OP_CLEAR,
           .pAttachments = &(VkPipelineColorBlendAttachmentState){ .colorWriteMask = 0xf } },
        .pDynamicState = dinamica ? &(VkPipelineDynamicStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
           .dynamicStateCount = ndyn, .pDynamicStates = dyn2 } : NULL,
        .layout = tub_pl ? tub_pl : pl, .renderPass = rp }, NULL, &p));
   vkDestroyShaderModule(dev, v, NULL);
   vkDestroyShaderModule(dev, f, NULL);
   return p;
}

static PFN_vkCmdBeginRenderingKHR begin_rendering;
static PFN_vkCmdEndRenderingKHR end_rendering;
static PFN_vkCmdSetCullModeEXT set_cull;
static PFN_vkCmdSetFrontFaceEXT set_front;
static PFN_vkCmdSetPrimitiveTopologyEXT set_topology;
static PFN_vkCmdSetViewportWithCountEXT set_viewports;
static PFN_vkCmdSetScissorWithCountEXT set_scissors;
static PFN_vkCmdSetRasterizerDiscardEnableEXT set_discard;
static PFN_vkCmdSetPrimitiveRestartEnableEXT set_restart;
static PFN_vkCmdSetDepthTestEnableEXT set_depth_test;
static PFN_vkCmdBindVertexBuffers2EXT bind_vb2;
static PFN_vkResetQueryPoolEXT reset_query;
static PFN_vkCmdBeginConditionalRenderingEXT begin_cond;
static PFN_vkCmdEndConditionalRenderingEXT end_cond;
static PFN_vkCmdSetLogicOpEXT set_logic;
static PFN_vkCmdSetVertexInputEXT set_vi;
static PFN_vkCmdSetColorWriteEnableEXT set_cwe;
static PFN_vkQueueSubmit2KHR submit2;
static PFN_vkCmdPipelineBarrier2KHR barrier2;
static PFN_vkCmdCopyBuffer2KHR copy_buffer2;
static PFN_vkGetBufferDeviceAddressKHR get_bda;
static PFN_vkMapMemory2KHR map2;
static PFN_vkUnmapMemory2KHR unmap2;

/* empieza dynamic rendering sobre la imagen (borrada a negro) */
static void
empezar_dinamico(VkCommandBuffer cb, const struct img *im)
{
   barrera(cb, im->i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
   begin_rendering(cb, &(VkRenderingInfo){ .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { { 0, 0 }, { L, L } }, .layerCount = 1, .colorAttachmentCount = 1,
        .pColorAttachments = &(VkRenderingAttachmentInfo){ .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
           .imageView = im->v, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
           .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
           .clearValue = { .color = { { 0, 0, 0, 0 } } } } });
}

static struct buf
acabar_dinamico(VkCommandBuffer cb, const struct img *im)
{
   end_rendering(cb);
   barrera(cb, im->i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   struct buf b = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(b.p, 0xcd, L * L * 4);
   copiar_a_buffer(cb, im->i, b.b);
   return b;
}

/* el cuadrante q (0 arriba izquierda, 1 arriba derecha, 2 abajo izquierda, 3 abajo derecha) como viewport y
 * scissor */
static void
cuadrante(VkCommandBuffer cb, int q)
{
   const float h = L / 2;
   set_viewports(cb, 1, &(VkViewport){ (q & 1) * h, (q >> 1) * h, h, h, 0, 1 });
   set_scissors(cb, 1, &(VkRect2D){ { (q & 1) * L / 2, (q >> 1) * L / 2 }, { L / 2, L / 2 } });
}

static int
p_vi(void)
{
   struct img im = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   vi_dinamica = true;
   VkPipeline p = tuberia(VK_NULL_HANDLE, true);
   vi_dinamica = false;
   const float pos[3][2] = { { -1, -1 }, { 3, -1 }, { -1, 3 } };
   /* a: 3 floats por vértice; b: 5 floats, el primero basura y luego x, y, z, w = 0.2 */
   struct buf va = buffer(3 * 12, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT), vb = buffer(3 * 20, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   for (int i = 0; i < 3; i++) {
      float *a = (float *)va.p + 3 * i, *b = (float *)vb.p + 5 * i;
      a[0] = pos[i][0]; a[1] = pos[i][1]; a[2] = 0;
      b[0] = 9; b[1] = pos[i][0]; b[2] = pos[i][1]; b[3] = 0; b[4] = 0.2f;
   }
   VkCommandBuffer cb = empezar();
   empezar_dinamico(cb, &im);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   set_topology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   set_restart(cb, VK_FALSE);
   set_depth_test(cb, VK_FALSE);
   set_discard(cb, VK_FALSE);
   set_front(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
   set_cull(cb, VK_CULL_MODE_NONE);
   cuadrante(cb, 0);
   set_vi(cb, 1, &(VkVertexInputBindingDescription2EXT){
             .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, .binding = 0, .stride = 12,
             .inputRate = VK_VERTEX_INPUT_RATE_VERTEX, .divisor = 1 }, 1,
          &(VkVertexInputAttributeDescription2EXT){ .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
             .location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0 });
   vkCmdBindVertexBuffers(cb, 0, 1, &va.b, (VkDeviceSize[]){ 0 });
   vkCmdDraw(cb, 3, 1, 0, 0);
   cuadrante(cb, 3);
   set_vi(cb, 1, &(VkVertexInputBindingDescription2EXT){
             .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, .binding = 0, .stride = 20,
             .inputRate = VK_VERTEX_INPUT_RATE_VERTEX, .divisor = 1 }, 1,
          &(VkVertexInputAttributeDescription2EXT){ .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
             .location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 4 });
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   vkCmdDraw(cb, 3, 1, 0, 0);
   struct buf b = acabar_dinamico(cb, &im);
   terminar(cb);
   const uint32_t quiero[4] = { rgba(1, 0.4f, 0.6f, 1), 0, 0, rgba(0.2f, 0.4f, 0.6f, 1) };
   for (int q = 0; q < 4; q++)
      for (int y = 2; y < L / 2; y += 5)
         for (int x = 2; x < L / 2; x += 5)
            mirar(&b, (q & 1) * L / 2 + x, (q >> 1) * L / 2 + y, quiero[q]);
   buffer_fin(&b);
   buffer_fin(&va);
   buffer_fin(&vb);
   vkDestroyPipeline(dev, p, NULL);
   imagen_fin(&im);
   return resultado("vi");
}

static int
p_sync2(void)
{
   const uint32_t N = 4096;
   struct buf a = buffer(N, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT),
              b = buffer(N, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(b.p, 0xee, N);
   VkCommandBuffer cb = empezar();
   vkCmdFillBuffer(cb, a.b, 0, N, 0x12345678);
   barrier2(cb, &(VkDependencyInfo){ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
            .pMemoryBarriers = &(VkMemoryBarrier2){ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
               .srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
               .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT } });
   copy_buffer2(cb, &(VkCopyBufferInfo2){ .sType = VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2, .srcBuffer = a.b,
                .dstBuffer = b.b, .regionCount = 1, .pRegions = &(VkBufferCopy2){
                   .sType = VK_STRUCTURE_TYPE_BUFFER_COPY_2, .srcOffset = 256, .dstOffset = 512, .size = 1024 } });
   MIRA(vkEndCommandBuffer(cb));
   VkFence f;
   MIRA(vkCreateFence(dev, &(VkFenceCreateInfo){ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &f));
   MIRA(submit2(q, 1, &(VkSubmitInfo2){ .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1,
        .pCommandBufferInfos = &(VkCommandBufferSubmitInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
           .commandBuffer = cb } }, f));
   MIRA(vkWaitForFences(dev, 1, &f, VK_TRUE, 5000000000ull));
   vkDestroyFence(dev, f, NULL);
   vkFreeCommandBuffers(dev, pool, 1, &cb);
   const uint32_t *v = b.p;
   int malos = 0;
   for (uint32_t i = 0; i < N / 4; i++) {
      uint32_t quiero = i >= 128 && i < 384 ? 0x12345678 : 0xeeeeeeee;
      if (v[i] != quiero && !malos++)
         FALLO("b[%u] = %08x (quería %08x)", i, v[i], quiero);
   }
   buffer_fin(&a);
   buffer_fin(&b);
   return resultado("sync2");
}

static int
p_nada(void)
{
   struct img im = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   VkCommandBuffer cb = empezar();
   barrera(cb, im.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   vkCmdClearColorImage(cb, im.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        &(VkClearColorValue){ .float32 = { 0.2f, 0.4f, 0.6f, 1 } }, 1,
                        &(VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 });
   barrera(cb, im.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
   begin_rendering(cb, &(VkRenderingInfo){ .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { { 0, 0 }, { L, L } }, .layerCount = 1, .colorAttachmentCount = 1,
        .pColorAttachments = &(VkRenderingAttachmentInfo){ .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
           .imageView = im.v, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
           .loadOp = VK_ATTACHMENT_LOAD_OP_NONE_KHR, .storeOp = VK_ATTACHMENT_STORE_OP_NONE } });
   end_rendering(cb);
   barrera(cb, im.i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   struct buf b = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(b.p, 0xcd, L * L * 4);
   copiar_a_buffer(cb, im.i, b.b);
   terminar(cb);
   for (int y = 1; y < L; y += 7)
      for (int x = 1; x < L; x += 7)
         mirar(&b, x, y, rgba(0.2f, 0.4f, 0.6f, 1));
   buffer_fin(&b);
   imagen_fin(&im);
   return resultado("nada");
}

static int
p_reinicio(void)
{
   struct img im = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkPipeline p = tuberia(VK_NULL_HANDLE, true);
   struct buf vb = buffer(4 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT), ib = buffer(16, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
   const float v[4][4] = { { -1, -1, 0, 0.2f }, { 3, -1, 0, 0.2f }, { -1, 3, 0, 0.2f }, { 1, 1, 0, 0.2f } };
   memcpy(vb.p, v, sizeof(v));
   const uint16_t idx[] = { 3, 0xffff, 0, 1, 2 };
   memcpy(ib.p, idx, sizeof(idx));
   VkCommandBuffer cb = empezar();
   empezar_dinamico(cb, &im);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   bind_vb2(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 }, NULL, (VkDeviceSize[]){ 16 });
   vkCmdBindIndexBuffer(cb, ib.b, 0, VK_INDEX_TYPE_UINT16);
   set_topology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   set_depth_test(cb, VK_FALSE);
   set_discard(cb, VK_FALSE);
   set_front(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
   set_cull(cb, VK_CULL_MODE_NONE);
   set_restart(cb, VK_TRUE);
   cuadrante(cb, 0);
   vkCmdDrawIndexed(cb, 5, 1, 0, 0, 0);
   set_restart(cb, VK_FALSE);
   struct buf b = acabar_dinamico(cb, &im);
   terminar(cb);
   const uint32_t quiero[4] = { rgba(0.2f, 0.4f, 0.6f, 1), 0, 0, 0 };
   for (int q = 0; q < 4; q++)
      for (int y = 2; y < L / 2; y += 5)
         for (int x = 2; x < L / 2; x += 5)
            mirar(&b, (q & 1) * L / 2 + x, (q >> 1) * L / 2 + y, quiero[q]);
   buffer_fin(&b);
   buffer_fin(&vb);
   buffer_fin(&ib);
   vkDestroyPipeline(dev, p, NULL);
   imagen_fin(&im);
   return resultado("reinicio");
}

static int
p_escritura(void)
{
   struct img im = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   cwe_dinamica = true;
   VkPipeline p = tuberia(VK_NULL_HANDLE, true);
   cwe_dinamica = false;
   struct buf vb = buffer(3 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   const float v[3][4] = { { -1, -1, 0, 0.2f }, { 3, -1, 0, 0.2f }, { -1, 3, 0, 0.2f } };
   memcpy(vb.p, v, sizeof(v));
   VkCommandBuffer cb = empezar();
   empezar_dinamico(cb, &im);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   bind_vb2(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 }, NULL, (VkDeviceSize[]){ 16 });
   set_topology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   set_restart(cb, VK_FALSE);
   set_depth_test(cb, VK_FALSE);
   set_discard(cb, VK_FALSE);
   set_front(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
   set_cull(cb, VK_CULL_MODE_NONE);
   for (int q = 0; q < 4; q++) {
      set_cwe(cb, 1, (VkBool32[]){ q == 0 || q == 3 });
      cuadrante(cb, q);
      vkCmdDraw(cb, 3, 1, 0, 0);
   }
   struct buf b = acabar_dinamico(cb, &im);
   terminar(cb);
   const uint32_t c = rgba(0.2f, 0.4f, 0.6f, 1);
   const uint32_t quiero[4] = { c, 0, 0, c };
   for (int q = 0; q < 4; q++)
      for (int y = 2; y < L / 2; y += 5)
         for (int x = 2; x < L / 2; x += 5)
            mirar(&b, (q & 1) * L / 2 + x, (q >> 1) * L / 2 + y, quiero[q]);
   buffer_fin(&b);
   buffer_fin(&vb);
   vkDestroyPipeline(dev, p, NULL);
   imagen_fin(&im);
   return resultado("escritura");
}

static int
p_bda(void)
{
   VkPipelineLayout l;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
        .pPushConstantRanges = &(VkPushConstantRange){ VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8 } }, NULL, &l));
   tub_pl = l;
   tub_fs = bda_frag;
   tub_fs_tam = sizeof(bda_frag);
   VkPipeline p = tuberia(VK_NULL_HANDLE, true);
   tub_pl = VK_NULL_HANDLE;
   tub_fs = NULL;
   /* el color en un buffer con dirección (detrás de otro, para que no empiece en la memoria) */
   VkBuffer cb_buf;
   MIRA(vkCreateBuffer(dev, &(VkBufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 256,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT }, NULL, &cb_buf));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(dev, cb_buf, &req);
   VkDeviceMemory m;
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &(VkMemoryAllocateFlagsInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                               .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT },
        .allocationSize = req.size + 4096,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) }, NULL, &m));
   MIRA(vkBindBufferMemory(dev, cb_buf, m, 4096));
   float *c;
   MIRA(vkMapMemory(dev, m, 4096, 256, 0, (void **)&c));
   c[0] = 0.2f; c[1] = 0.4f; c[2] = 0.6f; c[3] = 0;
   ((uint32_t *)c)[4] = 0;
   ((uint32_t *)c)[5] = 255;
   const VkDeviceAddress dir = get_bda(dev, &(VkBufferDeviceAddressInfo){
      .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = cb_buf });

   struct img im = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   struct buf vb = buffer(3 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   const float v[3][4] = { { -1, -1, 0, 0 }, { 3, -1, 0, 0 }, { -1, 3, 0, 0 } };
   memcpy(vb.p, v, sizeof(v));
   VkCommandBuffer cb = empezar();
   empezar_dinamico(cb, &im);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdPushConstants(cb, l, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8, &dir);
   bind_vb2(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 }, NULL, (VkDeviceSize[]){ 16 });
   set_topology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   set_restart(cb, VK_FALSE);
   set_depth_test(cb, VK_FALSE);
   set_discard(cb, VK_FALSE);
   set_front(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
   set_cull(cb, VK_CULL_MODE_NONE);
   cuadrante(cb, 0);
   vkCmdDraw(cb, 3, 1, 0, 0);
   struct buf b = acabar_dinamico(cb, &im);
   terminar(cb);
   const uint32_t quiero[4] = { rgba(0.2f, 0.4f, 0.6f, 1), 0, 0, 0 };
   for (int q = 0; q < 4; q++)
      for (int y = 2; y < L / 2; y += 5)
         for (int x = 2; x < L / 2; x += 5)
            mirar(&b, (q & 1) * L / 2 + x, (q >> 1) * L / 2 + y, quiero[q]);
   buffer_fin(&b);
   buffer_fin(&vb);
   imagen_fin(&im);
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyPipelineLayout(dev, l, NULL);
   vkDestroyBuffer(dev, cb_buf, NULL);
   vkFreeMemory(dev, m, NULL);
   return resultado("bda");
}

static int
p_dinamico(void)
{
   struct img im = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkPipeline p = tuberia(VK_NULL_HANDLE, true);
   /* tres triángulos que cubren todo, con huecos entre vértices: el paso dinámico (32) se los salta */
   struct buf vb = buffer(3 * 6 * 32, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   float (*v)[4] = vb.p;
   const float pos[3][2] = { { -1, -1 }, { 3, -1 }, { -1, 3 } };
   const float color[3] = { 0.2f, 0.4f, 0.6f };
   for (int t = 0; t < 3; t++)
      for (int i = 0; i < 3; i++) {
         float *a = v[(t * 3 + i) * 2], *hueco = v[(t * 3 + i) * 2 + 1];
         a[0] = pos[i][0]; a[1] = pos[i][1]; a[2] = 0; a[3] = color[t];
         hueco[0] = 9; hueco[1] = 9; hueco[2] = 9; hueco[3] = 1;
      }
   VkCommandBuffer cb = empezar();
   empezar_dinamico(cb, &im);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   bind_vb2(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 }, NULL, (VkDeviceSize[]){ 32 });
   set_topology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   set_restart(cb, VK_FALSE);
   set_depth_test(cb, VK_FALSE);
   set_discard(cb, VK_FALSE);
   set_front(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
   /* 0: sin cull → color 0.2 */
   cuadrante(cb, 0);
   set_cull(cb, VK_CULL_MODE_NONE);
   vkCmdDraw(cb, 3, 1, 0, 0);
   /* 1: cull de las dos caras → nada */
   cuadrante(cb, 1);
   set_cull(cb, VK_CULL_MODE_FRONT_AND_BACK);
   vkCmdDraw(cb, 3, 1, 0, 0);
   /* 2: descarte del rasterizado → nada */
   cuadrante(cb, 2);
   set_cull(cb, VK_CULL_MODE_NONE);
   set_discard(cb, VK_TRUE);
   vkCmdDraw(cb, 3, 1, 0, 0);
   set_discard(cb, VK_FALSE);
   /* 3: el triángulo va en el sentido de las agujas (área negativa): con cull BACK solo sale con cara CW */
   cuadrante(cb, 3);
   set_cull(cb, VK_CULL_MODE_BACK_BIT);
   set_front(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
   vkCmdDraw(cb, 3, 1, 3, 0);        /* 0.4: trasera, fuera */
   set_front(cb, VK_FRONT_FACE_CLOCKWISE);
   vkCmdDraw(cb, 3, 1, 6, 0);        /* 0.6: delantera */
   struct buf b = acabar_dinamico(cb, &im);
   terminar(cb);
   const uint32_t negro = 0;
   const uint32_t quiero[4] = { rgba(0.2f, 0.4f, 0.6f, 1), negro, negro, rgba(0.6f, 0.4f, 0.6f, 1) };
   for (int q = 0; q < 4; q++)
      for (int y = 2; y < L / 2; y += 5)
         for (int x = 2; x < L / 2; x += 5)
            mirar(&b, (q & 1) * L / 2 + x, (q >> 1) * L / 2 + y, quiero[q]);
   buffer_fin(&b);
   buffer_fin(&vb);
   vkDestroyPipeline(dev, p, NULL);
   imagen_fin(&im);
   return resultado("dinamico");
}

static int
p_logica(void)
{
   struct img im = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   logica = true;
   VkPipeline p = tuberia(VK_NULL_HANDLE, true);
   logica = false;
   struct buf vb = buffer(3 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   const float v[3][4] = { { -1, -1, 0, 0.2f }, { 3, -1, 0, 0.2f }, { -1, 3, 0, 0.2f } };
   memcpy(vb.p, v, sizeof(v));
   VkCommandBuffer cb = empezar();
   empezar_dinamico(cb, &im);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   bind_vb2(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 }, NULL, (VkDeviceSize[]){ 16 });
   set_topology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   set_restart(cb, VK_FALSE);
   set_depth_test(cb, VK_FALSE);
   set_discard(cb, VK_FALSE);
   set_front(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
   set_cull(cb, VK_CULL_MODE_NONE);
   const VkLogicOp ops[4][2] = { { VK_LOGIC_OP_COPY, VK_LOGIC_OP_NO_OP }, { VK_LOGIC_OP_XOR, VK_LOGIC_OP_XOR },
                                 { VK_LOGIC_OP_INVERT, VK_LOGIC_OP_NO_OP }, { VK_LOGIC_OP_NO_OP, VK_LOGIC_OP_NO_OP } };
   for (int q = 0; q < 4; q++) {
      cuadrante(cb, q);
      for (int k = 0; k < 2; k++) {
         set_logic(cb, ops[q][k]);
         vkCmdDraw(cb, 3, 1, 0, 0);
      }
   }
   struct buf b = acabar_dinamico(cb, &im);
   terminar(cb);
   const uint32_t quiero[4] = { rgba(0.2f, 0.4f, 0.6f, 1), 0, 0xffffffff, 0 };
   for (int q = 0; q < 4; q++)
      for (int y = 2; y < L / 2; y += 5)
         for (int x = 2; x < L / 2; x += 5)
            mirar(&b, (q & 1) * L / 2 + x, (q >> 1) * L / 2 + y, quiero[q]);
   buffer_fin(&b);
   buffer_fin(&vb);
   vkDestroyPipeline(dev, p, NULL);
   imagen_fin(&im);
   return resultado("logica");
}

static int
p_u8(void)
{
   struct img im = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkPipeline p = tuberia(VK_NULL_HANDLE, true);
   /* dos triángulos en una tira, separados por 0xff: el de arriba a la izquierda y el de abajo a la derecha */
   struct buf vb = buffer(6 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   const float v[6][4] = { { -1, -1, 0, 0.2f }, { 0, -1, 0, 0.2f }, { -1, 0, 0, 0.2f },
                           { 1, 1, 0, 0.8f }, { 0, 1, 0, 0.8f }, { 1, 0, 0, 0.8f } };
   memcpy(vb.p, v, sizeof(v));
   struct buf ib = buffer(64, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
   const uint8_t idx[] = { 7, 0, 1, 2, 0xff, 3, 4, 5 };   /* el primero no cuenta (desplazamiento impar) */
   memcpy(ib.p, idx, sizeof(idx));
   VkCommandBuffer cb = empezar();
   empezar_dinamico(cb, &im);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   bind_vb2(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 }, NULL, (VkDeviceSize[]){ 16 });
   set_viewports(cb, 1, &(VkViewport){ 0, 0, L, L, 0, 1 });
   set_scissors(cb, 1, &(VkRect2D){ { 0, 0 }, { L, L } });
   set_cull(cb, VK_CULL_MODE_NONE);
   set_front(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
   set_discard(cb, VK_FALSE);
   set_depth_test(cb, VK_FALSE);
   set_topology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);
   set_restart(cb, VK_TRUE);
   vkCmdBindIndexBuffer(cb, ib.b, 1, VK_INDEX_TYPE_UINT8_KHR);
   vkCmdDrawIndexed(cb, 7, 1, 0, 0, 0);
   struct buf b = acabar_dinamico(cb, &im);
   terminar(cb);
   mirar(&b, 3, 3, rgba(0.2f, 0.4f, 0.6f, 1));
   mirar(&b, L - 4, L - 4, rgba(0.8f, 0.4f, 0.6f, 1));
   mirar(&b, L - 4, 3, 0);
   mirar(&b, 3, L - 4, 0);
   buffer_fin(&b);
   buffer_fin(&ib);
   buffer_fin(&vb);
   vkDestroyPipeline(dev, p, NULL);
   imagen_fin(&im);
   return resultado("u8");
}

static int
p_sin_imagenes(void)
{
   struct img im = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkRenderPass rp = render_pass(RGBA8, true);
   VkPipeline p = tuberia(rp, false);
   VkFramebuffer fb;
   MIRA(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .pNext = &(VkFramebufferAttachmentsCreateInfo){
           .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO, .attachmentImageInfoCount = 1,
           .pAttachmentImageInfos = &(VkFramebufferAttachmentImageInfo){
              .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENT_IMAGE_INFO,
              .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
              .width = L, .height = L, .layerCount = 1, .viewFormatCount = 1,
              .pViewFormats = (VkFormat[]){ RGBA8 } } },
        .flags = VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT, .renderPass = rp, .attachmentCount = 1,
        .width = L, .height = L, .layers = 1 }, NULL, &fb));
   struct buf vb = buffer(3 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   const float v[3][4] = { { -1, -1, 0, 0.8f }, { 3, -1, 0, 0.8f }, { -1, 3, 0, 0.8f } };
   memcpy(vb.p, v, sizeof(v));
   VkCommandBuffer cb = empezar();
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .pNext = &(VkRenderPassAttachmentBeginInfo){
           .sType = VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO, .attachmentCount = 1,
           .pAttachments = &im.v },
        .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { L, L } }, .clearValueCount = 1,
        .pClearValues = &(VkClearValue){ .color = { { 0, 0, 0, 0 } } } }, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndRenderPass(cb);
   struct buf b = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   copiar_a_buffer(cb, im.i, b.b);
   terminar(cb);
   for (int y = 1; y < L; y += 6)
      for (int x = 1; x < L; x += 6)
         mirar(&b, x, y, rgba(0.8f, 0.4f, 0.6f, 1));
   buffer_fin(&b);
   buffer_fin(&vb);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   imagen_fin(&im);
   return resultado("sin_imagenes");
}

static int
p_timeline(void)
{
   PFN_vkGetSemaphoreCounterValueKHR valor =
      (PFN_vkGetSemaphoreCounterValueKHR)vkGetDeviceProcAddr(dev, "vkGetSemaphoreCounterValueKHR");
   PFN_vkSignalSemaphoreKHR senal = (PFN_vkSignalSemaphoreKHR)vkGetDeviceProcAddr(dev, "vkSignalSemaphoreKHR");
   PFN_vkWaitSemaphoresKHR esperar = (PFN_vkWaitSemaphoresKHR)vkGetDeviceProcAddr(dev, "vkWaitSemaphoresKHR");
   VkSemaphore s;
   MIRA(vkCreateSemaphore(dev, &(VkSemaphoreCreateInfo){ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &(VkSemaphoreTypeCreateInfo){ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                               .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 1 } },
        NULL, &s));
   uint64_t x = 0;
   MIRA(valor(dev, s, &x));
   igual("inicial", x, 1);
   MIRA(senal(dev, &(VkSemaphoreSignalInfo){ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
        .semaphore = s, .value = 3 }));
   MIRA(valor(dev, s, &x));
   igual("CPU", x, 3);

   /* la cola señala 5 */
   const uint64_t cinco = 5;
   MIRA(vkQueueSubmit(q, 1, &(VkSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &(VkTimelineSemaphoreSubmitInfo){ .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
           .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &cinco },
        .signalSemaphoreCount = 1, .pSignalSemaphores = &s }, VK_NULL_HANDLE));
   VkResult r = esperar(dev, &(VkSemaphoreWaitInfo){ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1, .pSemaphores = &s, .pValues = &cinco }, 5000000000ull);
   igual("espera 5", r, VK_SUCCESS);
   MIRA(valor(dev, s, &x));
   igual("cola", x, 5);

   /* espera antes de la señal: el relleno espera a 7 (que pone la CPU después) y señala 8 */
   struct buf b = buffer(256, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   uint32_t *p = b.p;
   p[0] = 0;
   VkCommandBuffer cb = empezar();
   vkCmdFillBuffer(cb, b.b, 0, 4, 0x1234);
   MIRA(vkEndCommandBuffer(cb));
   VkFence f;
   MIRA(vkCreateFence(dev, &(VkFenceCreateInfo){ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &f));
   const uint64_t siete = 7, ocho = 8;
   MIRA(vkQueueSubmit(q, 1, &(VkSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &(VkTimelineSemaphoreSubmitInfo){ .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
           .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &siete,
           .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &ocho },
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s,
        .pWaitDstStageMask = (VkPipelineStageFlags[]){ VK_PIPELINE_STAGE_TRANSFER_BIT },
        .commandBufferCount = 1, .pCommandBuffers = &cb, .signalSemaphoreCount = 1, .pSignalSemaphores = &s }, f));
   igual("antes de 7", p[0], 0);
   MIRA(senal(dev, &(VkSemaphoreSignalInfo){ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
        .semaphore = s, .value = 7 }));
   r = vkWaitForFences(dev, 1, &f, VK_TRUE, 5000000000ull);
   igual("valla", r, VK_SUCCESS);
   igual("relleno", p[0], 0x1234);
   r = esperar(dev, &(VkSemaphoreWaitInfo){ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1, .pSemaphores = &s, .pValues = &ocho }, 5000000000ull);
   igual("espera 8", r, VK_SUCCESS);
   MIRA(valor(dev, s, &x));
   igual("final", x, 8);
   MIRA(vkQueueWaitIdle(q));
   vkDestroyFence(dev, f, NULL);
   vkFreeCommandBuffers(dev, pool, 1, &cb);
   buffer_fin(&b);
   vkDestroySemaphore(dev, s, NULL);
   return resultado("timeline");
}

static int
p_reset(void)
{
   struct img im = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkPipeline p = tuberia(VK_NULL_HANDLE, true);
   VkQueryPool qp;
   MIRA(vkCreateQueryPool(dev, &(VkQueryPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 2 }, NULL, &qp));
   reset_query(dev, qp, 0, 2);
   struct buf vb = buffer(3 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   const float v[3][4] = { { -1, -1, 0, 0.8f }, { 3, -1, 0, 0.8f }, { -1, 3, 0, 0.8f } };
   memcpy(vb.p, v, sizeof(v));
   VkCommandBuffer cb = empezar();
   empezar_dinamico(cb, &im);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   bind_vb2(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 }, NULL, (VkDeviceSize[]){ 16 });
   set_viewports(cb, 1, &(VkViewport){ 0, 0, L, L, 0, 1 });
   set_scissors(cb, 1, &(VkRect2D){ { 0, 0 }, { L, L } });
   set_cull(cb, VK_CULL_MODE_NONE);
   set_front(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
   set_discard(cb, VK_FALSE);
   set_depth_test(cb, VK_FALSE);
   set_topology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   set_restart(cb, VK_FALSE);
   vkCmdBeginQuery(cb, qp, 0, 0);
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndQuery(cb, qp, 0);
   struct buf b = acabar_dinamico(cb, &im);
   terminar(cb);
   uint64_t r[2] = { 0 };
   VkResult res = vkGetQueryPoolResults(dev, qp, 0, 1, sizeof(r), r, sizeof(r),
                                        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
   igual("oclusión", res, VK_SUCCESS);
   igual("muestras", r[0], L * L);
   reset_query(dev, qp, 0, 1);
   res = vkGetQueryPoolResults(dev, qp, 0, 1, sizeof(r), r, sizeof(r),
                               VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
   igual("tras reset", res, VK_NOT_READY);
   igual("disponible", r[1], 0);
   buffer_fin(&b);
   buffer_fin(&vb);
   vkDestroyQueryPool(dev, qp, NULL);
   vkDestroyPipeline(dev, p, NULL);
   imagen_fin(&im);
   return resultado("reset");
}

/* imagen de profundidad L x L con «m» muestras */
static struct img
imagen_z(VkFormat f, VkSampleCountFlagBits m, VkImageUsageFlags uso, VkImageAspectFlags asp)
{
   struct img r;
   MIRA(vkCreateImage(dev, &(VkImageCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = f, .extent = { L, L, 1 }, .mipLevels = 1,
        .arrayLayers = 1, .samples = m, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | uso }, NULL, &r.i));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, r.i, &req);
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) },
        NULL, &r.m));
   MIRA(vkBindImageMemory(dev, r.i, r.m, 0));
   MIRA(vkCreateImageView(dev, &(VkImageViewCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = r.i, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = f,
        .subresourceRange = { asp, 0, 1, 0, 1 } }, NULL, &r.v));
   return r;
}

static void
barrera_z(VkCommandBuffer cb, VkImage i, VkImageAspectFlags asp, VkImageLayout de, VkImageLayout a)
{
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                        0, NULL, 0, NULL, 1, &(VkImageMemoryBarrier){
                           .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT, .oldLayout = de, .newLayout = a,
                           .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                           .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = i,
                           .subresourceRange = { asp, 0, 1, 0, 1 } });
}

/* solo: 0 los dos aspectos, 1 solo la profundidad (estarcido NONE), 2 solo el estarcido; con uno solo, el otro aspecto
 * del destino conserva lo que tenía (0.5 y 0x33, de un borrado previo; independentResolveNone) */
static void
resolver_z(VkFormat f, bool estarcido, int solo)
{
   const VkImageAspectFlags asp = VK_IMAGE_ASPECT_DEPTH_BIT | (estarcido ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
   struct img ms = imagen_z(f, VK_SAMPLE_COUNT_4_BIT, 0, asp);
   struct img un = imagen_z(f, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT, asp);
   VkRenderingAttachmentInfo za = { .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = ms.v, .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
      .resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, .resolveImageView = un.v,
      .resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .clearValue = { .depthStencil = { 0.25f, 0x11 } } };
   VkRenderingAttachmentInfo sa = za;
   if (solo == 1)
      sa.resolveMode = VK_RESOLVE_MODE_NONE;
   if (solo == 2)
      za.resolveMode = VK_RESOLVE_MODE_NONE;
   const bool rz = solo != 2, rs = solo != 1;
   VkCommandBuffer cb = empezar();
   barrera_z(cb, ms.i, asp, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
   barrera_z(cb, un.i, asp, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   vkCmdClearDepthStencilImage(cb, un.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               &(VkClearDepthStencilValue){ 0.5f, 0x33 }, 1,
                               &(VkImageSubresourceRange){ asp, 0, 1, 0, 1 });
   barrera_z(cb, un.i, asp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
   begin_rendering(cb, &(VkRenderingInfo){ .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { { 0, 0 }, { L, L } }, .layerCount = 1,
        .pDepthAttachment = &za, .pStencilAttachment = estarcido ? &sa : NULL });
   /* la esquina de arriba a la izquierda con otro valor */
   vkCmdClearAttachments(cb, 1, &(VkClearAttachment){ asp, 0, { .depthStencil = { 0.75f, 0x22 } } }, 1,
                         &(VkClearRect){ { { 0, 0 }, { 8, 8 } }, 0, 1 });
   end_rendering(cb);
   barrera_z(cb, un.i, asp, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   struct buf bz = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   struct buf bs = buffer(L * L, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(bz.p, 0xcd, L * L * 4);
   memset(bs.p, 0xcd, L * L);
   vkCmdCopyImageToBuffer(cb, un.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bz.b, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }, .imageExtent = { L, L, 1 } });
   if (estarcido)
      vkCmdCopyImageToBuffer(cb, un.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bs.b, 1, &(VkBufferImageCopy){
                             .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 },
                             .imageExtent = { L, L, 1 } });
   terminar(cb);
   for (int y = 1; y < L; y += 3)
      for (int x = 1; x < L; x += 3) {
         const bool esq = x < 8 && y < 8;
         const uint32_t raw = ((uint32_t *)bz.p)[y * L + x];
         /* D32F: float; D24S8: 24 bits de profundidad (abajo) en la copia */
         const float z = f == VK_FORMAT_D32_SFLOAT ? *(const float *)&raw : (raw & 0xffffff) / 16777215.0f;
         const float qz = !rz ? 0.5f : esq ? 0.75f : 0.25f;
         const uint8_t qs = !rs ? 0x33 : esq ? 0x22 : 0x11;
         if (fabsf(z - qz) > 0.001f)
            FALLO("fmt %d solo %d z(%d,%d) = %f (%08x), quería %f", f, solo, x, y, z, raw, qz);
         if (estarcido && ((uint8_t *)bs.p)[y * L + x] != qs)
            FALLO("fmt %d solo %d s(%d,%d) = %02x, quería %02x", f, solo, x, y, ((uint8_t *)bs.p)[y * L + x], qs);
      }
   buffer_fin(&bs);
   buffer_fin(&bz);
   imagen_fin(&un);
   imagen_fin(&ms);
}

/* 4 instancias (una por cuadrante), color del binding 1 por instancia con el divisor dado */
static void
divisor(uint32_t div, const uint32_t quiero[4])
{
   struct img im = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkShaderModule v = modulo(div_vert, sizeof(div_vert)), f = modulo(geo_frag, sizeof(geo_frag));
   VkPipeline p;
   MIRA(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &(VkGraphicsPipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &(VkPipelineRenderingCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
           .pColorAttachmentFormats = (VkFormat[]){ RGBA8 } },
        .stageCount = 2,
        .pStages = (VkPipelineShaderStageCreateInfo[]){
           { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = v, .pName = "main" },
           { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
             .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = f, .pName = "main" } },
        .pVertexInputState = &(VkPipelineVertexInputStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
           .pNext = &(VkPipelineVertexInputDivisorStateCreateInfoEXT){
              .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
              .vertexBindingDivisorCount = 1,
              .pVertexBindingDivisors = &(VkVertexInputBindingDivisorDescriptionEXT){ 1, div } },
           .vertexBindingDescriptionCount = 2,
           .pVertexBindingDescriptions = (VkVertexInputBindingDescription[]){
              { 0, 16, VK_VERTEX_INPUT_RATE_VERTEX }, { 1, 16, VK_VERTEX_INPUT_RATE_INSTANCE } },
           .vertexAttributeDescriptionCount = 2,
           .pVertexAttributeDescriptions = (VkVertexInputAttributeDescription[]){
              { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 }, { 1, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 0 } } },
        .pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
           .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST },
        .pViewportState = &(VkPipelineViewportStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
           .viewportCount = 1, .pViewports = &(VkViewport){ 0, 0, L, L, 0, 1 },
           .scissorCount = 1, .pScissors = &(VkRect2D){ { 0, 0 }, { L, L } } },
        .pRasterizationState = &(VkPipelineRasterizationStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
           .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1 },
        .pMultisampleState = &(VkPipelineMultisampleStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
           .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT },
        .pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
           .logicOpEnable = logica, .logicOp = VK_LOGIC_OP_CLEAR,
           .pAttachments = &(VkPipelineColorBlendAttachmentState){ .colorWriteMask = 0xf } },
        .layout = pl }, NULL, &p));
   vkDestroyShaderModule(dev, v, NULL);
   vkDestroyShaderModule(dev, f, NULL);
   /* triángulo que cubre el cuadrante (en coordenadas de -1 a 1 antes de escalar) */
   struct buf vb = buffer(3 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   const float tri[3][4] = { { -1, -1, 0, 1 }, { 3, -1, 0, 1 }, { -1, 3, 0, 1 } };
   memcpy(vb.p, tri, sizeof(tri));
   struct buf cv = buffer(4 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   const float col[4][4] = { { 1, 0, 0, 1 }, { 0, 1, 0, 1 }, { 0, 0, 1, 1 }, { 1, 1, 1, 1 } };
   memcpy(cv.p, col, sizeof(col));
   VkCommandBuffer cb = empezar();
   empezar_dinamico(cb, &im);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindVertexBuffers(cb, 0, 2, (VkBuffer[]){ vb.b, cv.b }, (VkDeviceSize[]){ 0, 0 });
   vkCmdDraw(cb, 3, 4, 0, 0);
   struct buf b = acabar_dinamico(cb, &im);
   terminar(cb);
   for (int q = 0; q < 4; q++)
      for (int y = 2; y < L / 2; y += 6)
         for (int x = 2; x < L / 2; x += 6)
            mirar(&b, (q & 1) * L / 2 + x, (q >> 1) * L / 2 + y, quiero[q]);
   buffer_fin(&b);
   buffer_fin(&cv);
   buffer_fin(&vb);
   vkDestroyPipeline(dev, p, NULL);
   imagen_fin(&im);
}

static int
p_divisor(void)
{
   const uint32_t rojo = rgba(1, 0, 0, 1), verde = rgba(0, 1, 0, 1);
   divisor(2, (const uint32_t[4]){ rojo, rojo, verde, verde });
   divisor(0, (const uint32_t[4]){ rojo, rojo, rojo, rojo });
   return resultado("divisor");
}

static int
p_aspectos(void)
{
   const VkImageAspectFlags zs = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   struct img im = imagen_z(VK_FORMAT_D24_UNORM_S8_UINT, VK_SAMPLE_COUNT_1_BIT,
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, zs);
   struct buf z = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   struct buf st = buffer(L * L, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   struct buf z2 = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   struct buf st2 = buffer(L * L, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   uint32_t *zv = z.p, *zl = z2.p;
   uint8_t *sv = st.p, *sl = st2.p;
   for (int i = 0; i < L * L; i++) {
      zv[i] = 0xab000000u | (i * 4099u & 0xffffff);   /* el byte alto no cuenta */
      sv[i] = (uint8_t)(i * 7 + 1);
   }
   memset(zl, 0xcd, L * L * 4);
   memset(sl, 0xcd, L * L);
   VkCommandBuffer cb = empezar();
   barrera_z(cb, im.i, zs, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   /* el estarcido primero: la profundidad no debe pisarlo, ni al revés */
   vkCmdCopyBufferToImage(cb, st.b, im.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 }, .imageExtent = { L, L, 1 } });
   vkCmdCopyBufferToImage(cb, z.b, im.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }, .imageExtent = { L, L, 1 } });
   barrera_z(cb, im.i, zs, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   vkCmdCopyImageToBuffer(cb, im.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, z2.b, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }, .imageExtent = { L, L, 1 } });
   /* el estarcido de una parte (desde (4,2), 8x3, filas de 16 en el buffer) */
   vkCmdCopyImageToBuffer(cb, im.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, st2.b, 1, &(VkBufferImageCopy){
                          .bufferRowLength = 16, .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 },
                          .imageOffset = { 4, 2, 0 }, .imageExtent = { 8, 3, 1 } });
   terminar(cb);
   for (int i = 0; i < L * L; i += 5)
      if ((zl[i] & 0xffffff) != (zv[i] & 0xffffff))
         FALLO("z[%d] = %06x, quería %06x", i, zl[i] & 0xffffff, zv[i] & 0xffffff);
   for (int y = 0; y < 3; y++)
      for (int x = 0; x < 8; x++)
         if (sl[y * 16 + x] != sv[(y + 2) * L + x + 4])
            FALLO("s(%d,%d) = %02x, quería %02x", x, y, sl[y * 16 + x], sv[(y + 2) * L + x + 4]);
   if (sl[8] != 0xcd)
      FALLO("s fuera de la fila = %02x", sl[8]);

   /* CopyImage de un solo aspecto a otra D24S8 con otros valores: la profundidad de (2,1) 10x6 a (5,3) y el
    * estarcido de (0,0) 8x4 a (20,20); el otro aspecto del destino se conserva */
   struct img im2 = imagen_z(VK_FORMAT_D24_UNORM_S8_UINT, VK_SAMPLE_COUNT_1_BIT,
                             VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, zs);
   uint32_t zv2[L * L];
   uint8_t sv2[L * L];
   for (int i = 0; i < L * L; i++) {
      zv2[i] = (i * 13u + 5) & 0xffffff;
      sv2[i] = (uint8_t)(i * 3 + 2);
   }
   uint32_t zv0[L * L];   /* lo subido a la primera, antes de reutilizar los buffers */
   uint8_t sv0[L * L];
   memcpy(zv0, zv, sizeof(zv0));
   memcpy(sv0, sv, sizeof(sv0));
   memcpy(z.p, zv2, sizeof(zv2));
   memcpy(st.p, sv2, sizeof(sv2));
   cb = empezar();
   barrera_z(cb, im2.i, zs, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   vkCmdCopyBufferToImage(cb, st.b, im2.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 }, .imageExtent = { L, L, 1 } });
   vkCmdCopyBufferToImage(cb, z.b, im2.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }, .imageExtent = { L, L, 1 } });
   vkCmdCopyImage(cb, im.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, im2.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2,
                  (VkImageCopy[]){
                     { .srcSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }, .srcOffset = { 2, 1, 0 },
                       .dstSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }, .dstOffset = { 5, 3, 0 },
                       .extent = { 10, 6, 1 } },
                     { .srcSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 }, .srcOffset = { 0, 0, 0 },
                       .dstSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 }, .dstOffset = { 20, 20, 0 },
                       .extent = { 8, 4, 1 } } });
   barrera_z(cb, im2.i, zs, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   memset(zl, 0xcd, L * L * 4);
   memset(sl, 0xcd, L * L);
   vkCmdCopyImageToBuffer(cb, im2.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, z2.b, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }, .imageExtent = { L, L, 1 } });
   vkCmdCopyImageToBuffer(cb, im2.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, st2.b, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 }, .imageExtent = { L, L, 1 } });
   terminar(cb);
   for (int y = 0; y < L; y++)
      for (int x = 0; x < L; x++) {
         const int i = y * L + x;
         const bool en_z = x >= 5 && x < 15 && y >= 3 && y < 9, en_s = x >= 20 && x < 28 && y >= 20 && y < 24;
         const uint32_t qz = en_z ? zv0[(y - 2) * L + x - 3] & 0xffffff : zv2[i];
         const uint8_t qs = en_s ? sv0[(y - 20) * L + x - 20] : sv2[i];
         if ((zl[i] & 0xffffff) != qz)
            FALLO("copia z(%d,%d) = %06x, quería %06x", x, y, zl[i] & 0xffffff, qz);
         if (sl[i] != qs)
            FALLO("copia s(%d,%d) = %02x, quería %02x", x, y, sl[i], qs);
      }
   imagen_fin(&im2);
   buffer_fin(&st2);
   buffer_fin(&z2);
   buffer_fin(&st);
   buffer_fin(&z);
   imagen_fin(&im);
   return resultado("aspectos");
}

/* sube profundidad (como X8_D24, D32F o D16 según bpp) y estarcido a una imagen de profundidad */
static void
subir_zs(VkCommandBuffer cb, VkImage i, const struct buf *z, const struct buf *st)
{
   vkCmdCopyBufferToImage(cb, z->b, i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }, .imageExtent = { L, L, 1 } });
   if (st)
      vkCmdCopyBufferToImage(cb, st->b, i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &(VkBufferImageCopy){
                             .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 },
                             .imageExtent = { L, L, 1 } });
}

static void
bajar_zs(VkCommandBuffer cb, VkImage i, const struct buf *z, const struct buf *st)
{
   vkCmdCopyImageToBuffer(cb, i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, z->b, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }, .imageExtent = { L, L, 1 } });
   if (st)
      vkCmdCopyImageToBuffer(cb, i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, st->b, 1, &(VkBufferImageCopy){
                             .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 },
                             .imageExtent = { L, L, 1 } });
}

static int
p_borra_zs(void)
{
   const VkImageAspectFlags zs = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   const VkImageUsageFlags uso = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   struct buf z = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   struct buf st = buffer(L * L, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   uint32_t *zv = z.p;
   uint8_t *sv = st.p;

   /* D24S8: tres copias de la imagen; a la 1 se le borra la profundidad, a la 2 el estarcido, a la 3 todo */
   for (int caso = 0; caso < 3; caso++) {
      struct img im = imagen_z(VK_FORMAT_D24_UNORM_S8_UINT, VK_SAMPLE_COUNT_1_BIT, uso, zs);
      for (int i = 0; i < L * L; i++) {
         zv[i] = (i * 4099u) & 0xffffff;
         sv[i] = (uint8_t)(i * 7 + 1);
      }
      const VkImageAspectFlags a = caso == 0 ? VK_IMAGE_ASPECT_DEPTH_BIT :
                                   caso == 1 ? VK_IMAGE_ASPECT_STENCIL_BIT : zs;
      VkCommandBuffer cb = empezar();
      barrera_z(cb, im.i, zs, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      subir_zs(cb, im.i, &z, &st);
      vkCmdClearDepthStencilImage(cb, im.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  &(VkClearDepthStencilValue){ 0.25f, 0x5a }, 1,
                                  &(VkImageSubresourceRange){ a, 0, 1, 0, 1 });
      barrera_z(cb, im.i, zs, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      terminar(cb);
      uint32_t z0[L * L];
      uint8_t s0[L * L];
      memcpy(z0, zv, sizeof(z0));
      memcpy(s0, sv, sizeof(s0));
      memset(zv, 0xcd, L * L * 4);
      memset(sv, 0xcd, L * L);
      cb = empezar();
      bajar_zs(cb, im.i, &z, &st);
      terminar(cb);
      const uint32_t qz = (uint32_t)(0.25 * 0xffffff + 0.5);
      for (int i = 0; i < L * L; i += 3) {
         const uint32_t ez = (a & VK_IMAGE_ASPECT_DEPTH_BIT) ? qz : z0[i];
         const uint8_t es = (a & VK_IMAGE_ASPECT_STENCIL_BIT) ? 0x5a : s0[i];
         if ((zv[i] & 0xffffff) != ez && !((a & VK_IMAGE_ASPECT_DEPTH_BIT) && abs((int)(zv[i] & 0xffffff) - (int)ez) <= 1))
            FALLO("D24S8 caso %d z[%d] = %06x, quería %06x", caso, i, zv[i] & 0xffffff, ez);
         if (sv[i] != es)
            FALLO("D24S8 caso %d s[%d] = %02x, quería %02x", caso, i, sv[i], es);
      }
      imagen_fin(&im);
   }

   /* D32F y D16, enteras */
   const VkFormat fz[2] = { VK_FORMAT_D32_SFLOAT, VK_FORMAT_D16_UNORM };
   for (int k = 0; k < 2; k++) {
      struct img im = imagen_z(fz[k], VK_SAMPLE_COUNT_1_BIT, uso, VK_IMAGE_ASPECT_DEPTH_BIT);
      memset(zv, 0x33, L * L * 4);
      VkCommandBuffer cb = empezar();
      barrera_z(cb, im.i, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      subir_zs(cb, im.i, &z, NULL);
      vkCmdClearDepthStencilImage(cb, im.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  &(VkClearDepthStencilValue){ 0.75f, 0 }, 1,
                                  &(VkImageSubresourceRange){ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 });
      barrera_z(cb, im.i, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      bajar_zs(cb, im.i, &z, NULL);
      terminar(cb);
      for (int i = 0; i < L * L; i += 3) {
         if (k == 0 && ((float *)zv)[i] != 0.75f)
            FALLO("D32F z[%d] = %g", i, ((float *)zv)[i]);
         if (k == 1 && abs((int)((uint16_t *)zv)[i] - 49151) > 1)
            FALLO("D16 z[%d] = %u", i, ((uint16_t *)zv)[i]);
      }
      imagen_fin(&im);
   }
   buffer_fin(&st);
   buffer_fin(&z);
   return resultado("borra_zs");
}

/* memoria visible desde la CPU para un buffer de tam bytes, exportable como dma-buf; el buffer queda ligado */
static VkDeviceMemory
memoria_dmabuf(VkDevice d, VkBuffer b, int importar)
{
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(d, b, &req);
   VkDeviceMemory m;
   const VkExportMemoryAllocateInfo exp = { .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
   const VkImportMemoryFdInfoKHR imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
                                         .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                                         .fd = importar };
   MIRA(vkAllocateMemory(d, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = importar >= 0 ? (const void *)&imp : (const void *)&exp, .allocationSize = req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) }, NULL, &m));
   MIRA(vkBindBufferMemory(d, b, m, 0));
   return m;
}

static VkBuffer
buffer_externo(VkDevice d, VkDeviceSize tam)
{
   VkBuffer b;
   MIRA(vkCreateBuffer(d, &(VkBufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &(VkExternalMemoryBufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                                      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT },
        .size = tam, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT },
        NULL, &b));
   return b;
}

static int
p_dmabuf(void)
{
   const VkDeviceSize T = 4096;
   PFN_vkGetMemoryFdKHR get_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdKHR");
   PFN_vkGetMemoryFdPropertiesKHR fd_props =
      (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdPropertiesKHR");
   VkBuffer ba = buffer_externo(dev, T), bb = buffer_externo(dev, T);
   VkDeviceMemory ma = memoria_dmabuf(dev, ba, -1);
   uint32_t *pa;
   MIRA(vkMapMemory(dev, ma, 0, VK_WHOLE_SIZE, 0, (void **)&pa));
   for (uint32_t i = 0; i < T / 4; i++)
      pa[i] = i * 2654435761u;
   int fd = -1;
   MIRA(get_fd(dev, &(VkMemoryGetFdInfoKHR){ .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = ma,
                                             .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT }, &fd));
   VkMemoryFdPropertiesKHR fp = { .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
   MIRA(fd_props(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fp));
   if (!fp.memoryTypeBits)
      FALLO("GetMemoryFdProperties sin tipos");
   /* otro dispositivo (otro fd de DRM): la importación es un handle distinto */
   int fd2 = dup(fd);
   float prio = 1;
   VkDevice dev2;
   static const char *const ext2[] = { "VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf" };
   MIRA(vkCreateDevice(pd, &(VkDeviceCreateInfo){ .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
           .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio },
        .enabledExtensionCount = 2, .ppEnabledExtensionNames = ext2 }, NULL, &dev2));
   VkBuffer b2 = buffer_externo(dev2, T);
   VkDeviceMemory m2 = memoria_dmabuf(dev2, b2, fd2);
   uint32_t *p2;
   MIRA(vkMapMemory(dev2, m2, 0, VK_WHOLE_SIZE, 0, (void **)&p2));
   for (uint32_t i = 0; i < T / 4; i += 7)
      if (p2[i] != i * 2654435761u)
         FALLO("otro dispositivo [%u] = %08x", i, p2[i]);
   vkUnmapMemory(dev2, m2);
   vkDestroyBuffer(dev2, b2, NULL);
   vkFreeMemory(dev2, m2, NULL);
   vkDestroyDevice(dev2, NULL);

   /* el mismo dispositivo: GEM da el mismo handle; se copia de la importada a un buffer y se libera */
   VkDeviceMemory mb = memoria_dmabuf(dev, bb, fd);
   struct buf sal = buffer(T, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   VkCommandBuffer cb = empezar();
   vkCmdCopyBuffer(cb, bb, sal.b, 1, &(VkBufferCopy){ 0, 0, T });
   terminar(cb);
   for (uint32_t i = 0; i < T / 4; i += 7)
      if (((uint32_t *)sal.p)[i] != i * 2654435761u)
         FALLO("importada [%u] = %08x", i, ((uint32_t *)sal.p)[i]);
   vkDestroyBuffer(dev, bb, NULL);
   vkFreeMemory(dev, mb, NULL);
   /* la original sigue viva: la CPU escribe y la gráfica copia */
   for (uint32_t i = 0; i < T / 4; i++)
      pa[i] = ~i;
   memset(sal.p, 0, T);
   cb = empezar();
   vkCmdCopyBuffer(cb, ba, sal.b, 1, &(VkBufferCopy){ 0, 0, T });
   terminar(cb);
   for (uint32_t i = 0; i < T / 4; i += 7)
      if (((uint32_t *)sal.p)[i] != ~i)
         FALLO("original tras liberar la importada [%u] = %08x", i, ((uint32_t *)sal.p)[i]);
   buffer_fin(&sal);
   vkUnmapMemory(dev, ma);
   vkDestroyBuffer(dev, ba, NULL);
   vkFreeMemory(dev, ma, NULL);
   return resultado("dmabuf");
}

static void
presupuesto(VkPhysicalDeviceMemoryBudgetPropertiesEXT *b)
{
   *b = (VkPhysicalDeviceMemoryBudgetPropertiesEXT){
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
   vkGetPhysicalDeviceMemoryProperties2(pd, &(VkPhysicalDeviceMemoryProperties2){
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = b });
}

static int
p_colocado(void)
{
   const size_t tam = 64 * 1024;
   VkBuffer b;
   MIRA(vkCreateBuffer(dev, &(VkBufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = tam,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT }, NULL, &b));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(dev, b, &req);
   VkDeviceMemory m;
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) }, NULL, &m));
   MIRA(vkBindBufferMemory(dev, b, m, 0));
   /* un hueco reservado, como hace Wine por debajo de 4 GiB */
   const size_t hueco = (req.size + 0xffff) & ~(size_t)0xffff;
   char *r = mmap(NULL, hueco, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
   void *p = NULL;
   MIRA(map2(dev, &(VkMemoryMapInfoKHR){ .sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR,
        .pNext = &(VkMemoryMapPlacedInfoEXT){ .sType = VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT,
                                              .pPlacedAddress = r },
        .flags = VK_MEMORY_MAP_PLACED_BIT_EXT, .memory = m, .offset = 0, .size = VK_WHOLE_SIZE }, &p));
   igual("dirección colocada", p == r, 1);
   uint32_t *w = p;
   for (unsigned i = 0; i < tam / 4; i++)
      w[i] = 0x1000 + i;
   /* la GPU copia la primera mitad sobre la segunda */
   VkCommandBuffer cb = empezar();
   vkCmdCopyBuffer(cb, b, b, 1, &(VkBufferCopy){ 0, tam / 2, tam / 2 });
   terminar(cb);
   igual("copiado por la GPU", w[tam / 8 + 5], 0x1005);
   MIRA(unmap2(dev, &(VkMemoryUnmapInfoKHR){ .sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR,
        .flags = VK_MEMORY_UNMAP_RESERVE_BIT_EXT, .memory = m }));
   /* el hueco sigue ocupado: MAP_FIXED_NOREPLACE no puede ponerse encima */
   void *otra = mmap(r, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
   igual("hueco reservado", otra == MAP_FAILED, 1);
   if (otra != MAP_FAILED)
      munmap(otra, 4096);
   /* se puede volver a mapear colocado en el mismo sitio */
   MIRA(map2(dev, &(VkMemoryMapInfoKHR){ .sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR,
        .pNext = &(VkMemoryMapPlacedInfoEXT){ .sType = VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT,
                                              .pPlacedAddress = r },
        .flags = VK_MEMORY_MAP_PLACED_BIT_EXT, .memory = m, .offset = 0, .size = VK_WHOLE_SIZE }, &p));
   igual("otra vez colocado", ((uint32_t *)p)[7], 0x1007);
   MIRA(unmap2(dev, &(VkMemoryUnmapInfoKHR){ .sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR,
        .flags = VK_MEMORY_UNMAP_RESERVE_BIT_EXT, .memory = m }));
   vkDestroyBuffer(dev, b, NULL);
   vkFreeMemory(dev, m, NULL);
   munmap(r, hueco);
   return resultado("colocado");
}

static int
p_presupuesto(void)
{
   const uint64_t T = 16u << 20;
   const uint32_t t = tipo_memoria(~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   const uint32_t h = mp.memoryTypes[t].heapIndex;
   VkPhysicalDeviceMemoryBudgetPropertiesEXT b0, b1, b2;
   presupuesto(&b0);
   VkDeviceMemory m;
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = T, .memoryTypeIndex = t }, NULL, &m));
   presupuesto(&b1);
   vkFreeMemory(dev, m, NULL);
   presupuesto(&b2);
   for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
      if (!b0.heapBudget[i] || b0.heapBudget[i] > mp.memoryHeaps[i].size)
         FALLO("montón %u: presupuesto %llu (tamaño %llu)", i, (unsigned long long)b0.heapBudget[i],
               (unsigned long long)mp.memoryHeaps[i].size);
   if (b1.heapUsage[h] < b0.heapUsage[h] + T)
      FALLO("uso tras reservar: %llu, antes %llu", (unsigned long long)b1.heapUsage[h],
            (unsigned long long)b0.heapUsage[h]);
   if (b2.heapUsage[h] != b0.heapUsage[h])
      FALLO("uso tras liberar: %llu, antes %llu", (unsigned long long)b2.heapUsage[h],
            (unsigned long long)b0.heapUsage[h]);
   return resultado("presupuesto");
}

static int
p_resolver_z(void)
{
   resolver_z(VK_FORMAT_D32_SFLOAT, false, 0);
   resolver_z(VK_FORMAT_D24_UNORM_S8_UINT, true, 0);
   resolver_z(VK_FORMAT_D24_UNORM_S8_UINT, true, 1);
   resolver_z(VK_FORMAT_D24_UNORM_S8_UINT, true, 2);
   return resultado("resolver_z");
}

static void
condicion(VkCommandBuffer cb, const struct buf *c, int i, bool invertida)
{
   begin_cond(cb, &(VkConditionalRenderingBeginInfoEXT){
      .sType = VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT, .buffer = c->b, .offset = 4 * i,
      .flags = invertida ? VK_CONDITIONAL_RENDERING_INVERTED_BIT_EXT : 0 });
}

static int
p_condicional(void)
{
   struct img im = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   struct img im2 = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   VkPipeline p = tuberia(VK_NULL_HANDLE, true);
   struct buf vb = buffer(3 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   const float tri[3][4] = { { -1, -1, 0, 0.2f }, { 3, -1, 0, 0.2f }, { -1, 3, 0, 0.2f } };
   memcpy(vb.p, tri, sizeof(tri));
   struct buf c = buffer(16, VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT);
   ((uint32_t *)c.p)[0] = 7, ((uint32_t *)c.p)[1] = 0, ((uint32_t *)c.p)[2] = 0;
   ((uint32_t *)c.p)[3] = 0x80000000u;
   VkQueryPool qp;
   MIRA(vkCreateQueryPool(dev, &(VkQueryPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 1 }, NULL, &qp));
   const VkClearAttachment blanco = { VK_IMAGE_ASPECT_COLOR_BIT, 0, { .color = { { 1, 1, 1, 1 } } } };

   VkCommandBuffer cb = empezar();
   vkCmdResetQueryPool(cb, qp, 0, 1);
   empezar_dinamico(cb, &im);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   bind_vb2(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 }, NULL, (VkDeviceSize[]){ 16 });
   set_topology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   set_restart(cb, VK_FALSE);
   set_depth_test(cb, VK_FALSE);
   set_discard(cb, VK_FALSE);
   set_cull(cb, VK_CULL_MODE_NONE);
   set_front(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
   /* cuadrante q con la condición del valor v: draw y, en 1 y 3, ClearAttachments de la mitad izquierda */
   const int valor[4] = { 0, 1, 2, 3 };
   const bool inv[4] = { false, false, true, false };
   for (int q = 0; q < 4; q++) {
      cuadrante(cb, q);
      condicion(cb, &c, valor[q], inv[q]);
      if (q == 1)
         vkCmdBeginQuery(cb, qp, 0, 0);
      vkCmdDraw(cb, 3, 1, 0, 0);
      if (q == 1)
         vkCmdEndQuery(cb, qp, 0);
      if (q & 1)
         vkCmdClearAttachments(cb, 1, &blanco, 1, &(VkClearRect){
            { { (q & 1) * L / 2, (q >> 1) * L / 2 }, { L / 4, L / 2 } }, 0, 1 });
      end_cond(cb);
   }
   struct buf b = acabar_dinamico(cb, &im);
   /* condición falsa alrededor de todo: el loadOp (rojo) se borra, el draw no */
   condicion(cb, &c, 1, false);
   barrera(cb, im2.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
   begin_rendering(cb, &(VkRenderingInfo){ .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { { 0, 0 }, { L, L } }, .layerCount = 1, .colorAttachmentCount = 1,
        .pColorAttachments = &(VkRenderingAttachmentInfo){ .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
           .imageView = im2.v, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
           .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
           .clearValue = { .color = { { 1, 0, 0, 1 } } } } });
   cuadrante(cb, 0);
   vkCmdDraw(cb, 3, 1, 0, 0);
   end_rendering(cb);
   /* … y ClearColorImage (verde) en el cuadrante de abajo a la derecha tampoco */
   barrera(cb, im2.i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   vkCmdClearColorImage(cb, im2.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        &(VkClearColorValue){ { 0, 1, 0, 1 } }, 1,
                        &(VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 });
   end_cond(cb);
   barrera(cb, im2.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   struct buf b2 = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(b2.p, 0xcd, L * L * 4);
   copiar_a_buffer(cb, im2.i, b2.b);
   terminar(cb);

   const uint32_t gris = rgba(0.2f, 0.4f, 0.6f, 1), bl = 0xffffffffu;
   /* q0: 7 → dibuja; q1: 0 → nada (ni el borrado); q2: 0 invertido → dibuja; q3: 0x80000000 → dibuja y borra */
   for (int q = 0; q < 4; q++)
      for (int y = 2; y < L / 2; y += 5)
         for (int x = 2; x < L / 2; x += 5) {
            uint32_t quiero = q == 1 ? 0 : gris;
            if (q == 3 && x < L / 4)
               quiero = bl;
            mirar(&b, (q & 1) * L / 2 + x, (q >> 1) * L / 2 + y, quiero);
         }
   uint64_t o = 99;
   VkResult r = vkGetQueryPoolResults(dev, qp, 0, 1, 8, &o, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
   if (r != VK_SUCCESS || o != 0)
      FALLO("oclusión con la condición falsa: %d, %llu (quería 0)", r, (unsigned long long)o);
   for (int y = 1; y < L; y += 3)
      for (int x = 1; x < L; x += 3)
         mirar(&b2, x, y, 0xff00ff00);
   buffer_fin(&b);
   buffer_fin(&b2);
   buffer_fin(&c);
   buffer_fin(&vb);
   vkDestroyQueryPool(dev, qp, NULL);
   vkDestroyPipeline(dev, p, NULL);
   imagen_fin(&im);
   imagen_fin(&im2);
   return resultado("condicional");
}

int
main(int argc, char **argv)
{
   api_version = VK_API_VERSION_1_1;
   static const char *const ext[] = {
      "VK_KHR_create_renderpass2", "VK_KHR_depth_stencil_resolve", "VK_KHR_dynamic_rendering",
      "VK_KHR_imageless_framebuffer", "VK_KHR_image_format_list", "VK_KHR_index_type_uint8",
      "VK_KHR_timeline_semaphore", "VK_EXT_extended_dynamic_state", "VK_EXT_extended_dynamic_state2",
      "VK_EXT_host_query_reset", "VK_EXT_vertex_attribute_divisor", "VK_EXT_conditional_rendering",
      "VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_memory_budget",
      "VK_EXT_vertex_input_dynamic_state", "VK_KHR_synchronization2", "VK_KHR_copy_commands2",
      "VK_KHR_load_store_op_none", "VK_EXT_primitive_topology_list_restart", "VK_EXT_color_write_enable",
      "VK_KHR_buffer_device_address", "VK_KHR_map_memory2", "VK_EXT_map_memory_placed",
   };
   ext_dispositivo = ext;
   n_ext_dispositivo = sizeof(ext) / sizeof(ext[0]);
   VkPhysicalDeviceDynamicRenderingFeatures f_dr = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES, .dynamicRendering = VK_TRUE };
   VkPhysicalDeviceImagelessFramebufferFeatures f_if = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES, .pNext = &f_dr,
      .imagelessFramebuffer = VK_TRUE };
   VkPhysicalDeviceIndexTypeUint8FeaturesKHR f_u8 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_KHR, .pNext = &f_if,
      .indexTypeUint8 = VK_TRUE };
   VkPhysicalDeviceTimelineSemaphoreFeatures f_tl = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, .pNext = &f_u8,
      .timelineSemaphore = VK_TRUE };
   VkPhysicalDeviceExtendedDynamicStateFeaturesEXT f_eds = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT, .pNext = &f_tl,
      .extendedDynamicState = VK_TRUE };
   VkPhysicalDeviceExtendedDynamicState2FeaturesEXT f_eds2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT, .pNext = &f_eds,
      .extendedDynamicState2 = VK_TRUE, .extendedDynamicState2LogicOp = VK_TRUE };
   VkPhysicalDeviceHostQueryResetFeatures f_hqr = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES, .pNext = &f_eds2,
      .hostQueryReset = VK_TRUE };
   VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT f_div = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT, .pNext = &f_hqr,
      .vertexAttributeInstanceRateDivisor = VK_TRUE, .vertexAttributeInstanceRateZeroDivisor = VK_TRUE };
   VkPhysicalDeviceMapMemoryPlacedFeaturesEXT f_mmp = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT, .pNext = &f_div,
      .memoryMapPlaced = VK_TRUE, .memoryUnmapReserve = VK_TRUE };
   VkPhysicalDeviceBufferDeviceAddressFeaturesKHR f_bda = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_KHR, .pNext = &f_mmp,
      .bufferDeviceAddress = VK_TRUE };
   VkPhysicalDeviceColorWriteEnableFeaturesEXT f_cwe = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COLOR_WRITE_ENABLE_FEATURES_EXT, .pNext = &f_bda,
      .colorWriteEnable = VK_TRUE };
   VkPhysicalDeviceSynchronization2FeaturesKHR f_s2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR, .pNext = &f_cwe,
      .synchronization2 = VK_TRUE };
   VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT f_lr = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT, .pNext = &f_s2,
      .primitiveTopologyListRestart = VK_TRUE };
   VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT f_vi = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT, .pNext = &f_lr,
      .vertexInputDynamicState = VK_TRUE };
   VkPhysicalDeviceConditionalRenderingFeaturesEXT f_cr = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT, .pNext = &f_vi,
      .conditionalRendering = VK_TRUE };
   pnext_dispositivo = &f_cr;
   iniciar(&(VkPhysicalDeviceFeatures){ .logicOp = VK_TRUE });
#define CARGA(v, n) v = (__typeof__(v))vkGetDeviceProcAddr(dev, n); if (!v) { fprintf(stderr, "sin %s\n", n); return 1; }
   CARGA(begin_rendering, "vkCmdBeginRenderingKHR");
   CARGA(end_rendering, "vkCmdEndRenderingKHR");
   CARGA(set_cull, "vkCmdSetCullModeEXT");
   CARGA(set_front, "vkCmdSetFrontFaceEXT");
   CARGA(set_topology, "vkCmdSetPrimitiveTopologyEXT");
   CARGA(set_viewports, "vkCmdSetViewportWithCountEXT");
   CARGA(set_scissors, "vkCmdSetScissorWithCountEXT");
   CARGA(set_discard, "vkCmdSetRasterizerDiscardEnableEXT");
   CARGA(set_restart, "vkCmdSetPrimitiveRestartEnableEXT");
   CARGA(set_depth_test, "vkCmdSetDepthTestEnableEXT");
   CARGA(bind_vb2, "vkCmdBindVertexBuffers2EXT");
   CARGA(reset_query, "vkResetQueryPoolEXT");
   CARGA(begin_cond, "vkCmdBeginConditionalRenderingEXT");
   CARGA(end_cond, "vkCmdEndConditionalRenderingEXT");
   CARGA(set_logic, "vkCmdSetLogicOpEXT");
   CARGA(set_vi, "vkCmdSetVertexInputEXT");
   CARGA(set_cwe, "vkCmdSetColorWriteEnableEXT");
   CARGA(submit2, "vkQueueSubmit2KHR");
   CARGA(barrier2, "vkCmdPipelineBarrier2KHR");
   CARGA(copy_buffer2, "vkCmdCopyBuffer2KHR");
   CARGA(get_bda, "vkGetBufferDeviceAddressKHR");
   CARGA(map2, "vkMapMemory2KHR");
   CARGA(unmap2, "vkUnmapMemory2KHR");
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }, NULL, &pl));
#define SI(n) (argc < 2 || pedida(argc, argv, n))
   int fallos = 0;
   if (SI("dinamico")) fallos += p_dinamico();
   if (SI("logica")) fallos += p_logica();
   if (SI("u8")) fallos += p_u8();
   if (SI("sin_imagenes")) fallos += p_sin_imagenes();
   if (SI("timeline")) fallos += p_timeline();
   if (SI("reset")) fallos += p_reset();
   if (SI("resolver_z")) fallos += p_resolver_z();
   if (SI("aspectos")) fallos += p_aspectos();
   if (SI("borra_zs")) fallos += p_borra_zs();
   if (SI("dmabuf")) fallos += p_dmabuf();
   if (SI("presupuesto")) fallos += p_presupuesto();
   if (SI("vi")) fallos += p_vi();
   if (SI("sync2")) fallos += p_sync2();
   if (SI("nada")) fallos += p_nada();
   if (SI("reinicio")) fallos += p_reinicio();
   if (SI("escritura")) fallos += p_escritura();
   if (SI("bda")) fallos += p_bda();
   if (SI("colocado")) fallos += p_colocado();
   if (SI("divisor")) fallos += p_divisor();
   if (SI("condicional")) fallos += p_condicional();
   printf(fallos ? "RESULTADO: %d fallos\n" : "RESULTADO: todo bien\n", fallos);
   vkDestroyPipelineLayout(dev, pl, NULL);
   acabar();
   return fallos ? 1 : 0;
}
