/*
 * Multimuestreo (4 muestras). Lo esperado se calcula en la CPU con las posiciones estándar de Vulkan, así que
 * se comprueban a la vez las posiciones, la resolución y la lectura de cada muestra.
 *
 *   ./muestras [prueba...]   sin argumentos, todas:
 *   resolucion     triángulo con bordes inclinados, resuelto al final del render pass
 *   muestras       las 4 muestras de cada píxel leídas con texelFetch (sampler2DMS)
 *   por_muestra    gl_SampleID y gl_SamplePosition (sampleRateShading), leídos muestra a muestra
 *   mascara        pSampleMask = 1: solo la muestra 0
 *   alfa_cobertura alpha to coverage con alfa 0.5
 *   alfa_uno       alphaToOne con alfa 0.25, con 4 muestras y con 1
 *   profundidad    profundidad D24S8 con 4 muestras
 *   borrar         ClearColorImage + ResolveImage
 *   copia          CopyImage entre imágenes con muestras + ResolveImage
 * SPDX-License-Identifier: MIT
 */
#define L 64
#include "comun.h"

#include "fmt_vert.spv.h"
#include "ms_vert.spv.h"
#include "ms_frag.spv.h"
#include "ms_id_frag.spv.h"
#include "ms_lee_frag.spv.h"

#define MS VK_SAMPLE_COUNT_4_BIT
#define RGBA8 VK_FORMAT_R8G8B8A8_UNORM

/* las 4 posiciones estándar y, como «muestra» 4, el centro del píxel (1 muestra) */
static const float pos4[5][2] = { { 0.375f, 0.125f }, { 0.875f, 0.375f }, { 0.125f, 0.625f }, { 0.625f, 0.875f },
                                  { 0.5f, 0.5f } };
/* triángulo con bordes inclinados (NDC) */
static const float tri[3][2] = { { -0.9f, -0.95f }, { 0.95f, -0.4f }, { -0.3f, 0.9f } };

static float
arista(const float a[2], const float b[2], float x, float y)
{
   return (b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0]);
}

/* ¿la muestra s del píxel (x, y) cae dentro del triángulo? -1 si está tan cerca de un borde que da igual */
static int
dentro(int x, int y, int s)
{
   float v[3][2];
   for (int i = 0; i < 3; i++) {
      v[i][0] = (tri[i][0] + 1) * L / 2;
      v[i][1] = (tri[i][1] + 1) * L / 2;
   }
   const float px = x + pos4[s][0], py = y + pos4[s][1];
   float e[3] = { arista(v[0], v[1], px, py), arista(v[1], v[2], px, py), arista(v[2], v[0], px, py) };
   for (int i = 0; i < 3; i++)
      if (fabsf(e[i]) < 0.05f)
         return -1;
   return (e[0] > 0 && e[1] > 0 && e[2] > 0) || (e[0] < 0 && e[1] < 0 && e[2] < 0);
}

/* cuántas muestras del píxel caen dentro (-1 si alguna es dudosa) */
static int
cobertura(int x, int y)
{
   int n = 0;
   for (int s = 0; s < 4; s++) {
      int d = dentro(x, y, s);
      if (d < 0)
         return -1;
      n += d;
   }
   return n;
}

static bool
pedida(int argc, char **argv, const char *n)
{
   for (int i = 1; i < argc; i++)
      if (!strcmp(argv[i], n))
         return true;
   return false;
}

#define FALLO(...) do { if (!malos++) snprintf(primero, sizeof(primero), __VA_ARGS__); } while (0)

static int
resultado(const char *nombre, int malos, const char *primero)
{
   if (malos)
      printf("%-15s MAL: %d fallos; el primero %s\n", nombre, malos, primero);
   else
      printf("%-15s bien\n", nombre);
   return malos ? 1 : 0;
}

/* ---- Imágenes, render passes y tuberías ---- */

static struct img
imagen_ms(VkFormat f, VkSampleCountFlagBits m, VkImageUsageFlags uso)
{
   struct img r;
   MIRA(vkCreateImage(dev, &(VkImageCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = f, .extent = { L, L, 1 }, .mipLevels = 1,
        .arrayLayers = 1, .samples = m, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = uso }, NULL, &r.i));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, r.i, &req);
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) },
        NULL, &r.m));
   MIRA(vkBindImageMemory(dev, r.i, r.m, 0));
   const bool zs = f == VK_FORMAT_D24_UNORM_S8_UINT;
   MIRA(vkCreateImageView(dev, &(VkImageViewCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = r.i, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = f,
        .subresourceRange = { zs ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
                                 : VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } }, NULL, &r.v));
   return r;
}

/* adjunto 0: color con muestras; 1: resolución (si hay); 2 (o 1): profundidad con muestras (si hay) */
/* muestras de los adjuntos y las tuberías (MS salvo en alfa_uno_1) */
static VkSampleCountFlagBits ms_n = MS;

static VkRenderPass
rp_ms(bool resolver, bool prof)
{
   VkAttachmentDescription a[3];
   unsigned n = 0;
   a[n++] = (VkAttachmentDescription){ 0, RGBA8, ms_n, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                                       VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                       VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL };
   if (resolver)
      a[n++] = (VkAttachmentDescription){ 0, RGBA8, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                          VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                          VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                          VK_IMAGE_LAYOUT_GENERAL };
   const uint32_t zi = n;
   if (prof)
      a[n++] = (VkAttachmentDescription){ 0, VK_FORMAT_D24_UNORM_S8_UINT, ms_n, VK_ATTACHMENT_LOAD_OP_CLEAR,
                                          VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                          VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
                                          VK_IMAGE_LAYOUT_GENERAL };
   VkRenderPass rp;
   MIRA(vkCreateRenderPass(dev, &(VkRenderPassCreateInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = n, .pAttachments = a, .subpassCount = 1, .pSubpasses = &(VkSubpassDescription){
           .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
           .pColorAttachments = &(VkAttachmentReference){ 0, VK_IMAGE_LAYOUT_GENERAL },
           .pResolveAttachments = resolver ? &(VkAttachmentReference){ 1, VK_IMAGE_LAYOUT_GENERAL } : NULL,
           .pDepthStencilAttachment = prof ? &(VkAttachmentReference){ zi, VK_IMAGE_LAYOUT_GENERAL } : NULL } },
        NULL, &rp));
   return rp;
}

static VkFramebuffer
fb_de(VkRenderPass rp, unsigned n, const VkImageView *v)
{
   VkFramebuffer fb;
   MIRA(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = n, .pAttachments = v, .width = L, .height = L, .layers = 1 },
        NULL, &fb));
   return fb;
}

struct opc {
   const uint32_t *vs, *fs;
   size_t vs_tam, fs_tam;
   bool vbuf;              /* posición del buffer de vértices */
   float min_muestras;     /* > 0: sampleShadingEnable */
   uint32_t mascara;       /* 0 = todas */
   bool alfa;
   bool uno;               /* alphaToOneEnable */
   bool prof;
};

static VkPipelineLayout pl_ms;

static VkPipeline
tuberia_ms(VkRenderPass rp, const struct opc *o)
{
   VkShaderModule v = modulo(o->vs, o->vs_tam), f = modulo(o->fs, o->fs_tam);
   const VkSampleMask mask = o->mascara;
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
           .vertexBindingDescriptionCount = o->vbuf ? 1 : 0,
           .pVertexBindingDescriptions = &(VkVertexInputBindingDescription){ 0, 16, VK_VERTEX_INPUT_RATE_VERTEX },
           .vertexAttributeDescriptionCount = o->vbuf ? 1 : 0,
           .pVertexAttributeDescriptions = &(VkVertexInputAttributeDescription){
              0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 } },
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
           .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = ms_n,
           .sampleShadingEnable = o->min_muestras > 0, .minSampleShading = o->min_muestras,
           .pSampleMask = o->mascara ? &mask : NULL, .alphaToCoverageEnable = o->alfa,
           .alphaToOneEnable = o->uno },
        .pDepthStencilState = &(VkPipelineDepthStencilStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
           .depthTestEnable = o->prof, .depthWriteEnable = o->prof,
           .depthCompareOp = VK_COMPARE_OP_LESS },
        .pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
           .pAttachments = &(VkPipelineColorBlendAttachmentState){ .colorWriteMask = 0xf } },
        .layout = pl_ms, .renderPass = rp }, NULL, &p));
   vkDestroyShaderModule(dev, v, NULL);
   vkDestroyShaderModule(dev, f, NULL);
   return p;
}

/* buffer con un triángulo: el inclinado o uno que cubre todo, a profundidad z */
static struct buf
vertices(bool todo, float z)
{
   struct buf b = buffer(3 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   float *v = b.p;
   const float grande[3][2] = { { -1, -1 }, { 3, -1 }, { -1, 3 } };
   for (int i = 0; i < 3; i++) {
      v[4 * i] = todo ? grande[i][0] : tri[i][0];
      v[4 * i + 1] = todo ? grande[i][1] : tri[i][1];
      v[4 * i + 2] = z;
      v[4 * i + 3] = 1;
   }
   return b;
}

static void
dibujar_con(VkCommandBuffer cb, VkPipeline p, const struct buf *vb, float r, float g, float bl, float a)
{
   const float color[4] = { r, g, bl, a };
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   if (vb)
      vkCmdBindVertexBuffers(cb, 0, 1, &vb->b, (VkDeviceSize[]){ 0 });
   vkCmdPushConstants(cb, pl_ms, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, color);
   vkCmdDraw(cb, 3, 1, 0, 0);
}

static void
empezar_rp(VkCommandBuffer cb, VkRenderPass rp, VkFramebuffer fb, unsigned nclear)
{
   VkClearValue cv[3] = { { .color = { { 0, 0, 0, 1 } } }, { .color = { { 0, 0, 0, 1 } } },
                          { .depthStencil = { 1, 0 } } };
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { L, L } }, .clearValueCount = nclear,
        .pClearValues = cv }, VK_SUBPASS_CONTENTS_INLINE);
}

/* copia una imagen de 1 muestra (L x L, RGBA8) a un buffer y lo devuelve */
static struct buf
leer(VkCommandBuffer cb, VkImage i)
{
   struct buf b = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(b.p, 0xcd, L * L * 4);
   vkCmdCopyImageToBuffer(cb, i, VK_IMAGE_LAYOUT_GENERAL, b.b, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { L, L, 1 } });
   return b;
}

static int
cerca8(uint32_t v, int c, int quiero, int tol)
{
   int x = (v >> (8 * c)) & 0xff;
   return abs(x - quiero) <= tol;
}

/* comprueba el rojo resuelto contra la cobertura del triángulo (y el resto de canales) */
static void
mirar_resuelto(const uint32_t *px, bool azul_fuera, int *malos_, char *primero, size_t tam)
{
   int malos = *malos_;
   for (int y = 0; y < L; y++)
      for (int x = 0; x < L; x++) {
         int n = cobertura(x, y);
         if (n < 0)
            continue;
         uint32_t v = px[y * L + x];
         int r = (255 * n + 2) / 4;
         if (!cerca8(v, 0, r, 2) || !cerca8(v, 1, 0, 0) || !cerca8(v, 2, azul_fuera ? 255 - r : 0, 2) ||
             !cerca8(v, 3, 255, 0))
            if (!malos++)
               snprintf(primero, tam, "(%d,%d)=%08x con %d muestras dentro", x, y, v, n);
      }
   *malos_ = malos;
}

static int
p_resolucion(void)
{
   struct img ms = imagen_ms(RGBA8, MS, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
   struct img res = imagen_ms(RGBA8, VK_SAMPLE_COUNT_1_BIT,
                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkRenderPass rp = rp_ms(true, false);
   VkFramebuffer fb = fb_de(rp, 2, (VkImageView[]){ ms.v, res.v });
   VkPipeline p = tuberia_ms(rp, &(struct opc){ ms_vert, ms_frag, sizeof(ms_vert), sizeof(ms_frag), .vbuf = true });
   struct buf vb = vertices(false, 0.5f);
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, rp, fb, 2);
   dibujar_con(cb, p, &vb, 1, 0, 0, 1);
   vkCmdEndRenderPass(cb);
   struct buf b = leer(cb, res.i);
   terminar(cb);
   int malos = 0, parciales = 0;
   char primero[128] = "";
   mirar_resuelto(b.p, false, &malos, primero, sizeof(primero));
   for (int i = 0; i < L * L; i++) {
      int r = ((uint32_t *)b.p)[i] & 0xff;
      parciales += r > 10 && r < 245;
   }
   if (parciales < 20)
      FALLO("solo %d píxeles a medias en el borde", parciales);
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   buffer_fin(&b);
   buffer_fin(&vb);
   imagen_fin(&res);
   imagen_fin(&ms);
   return resultado("resolucion", malos, primero);
}

/* Lee las muestras de «ms» con texelFetch: devuelve el componente c de las 4 en un buffer L x L RGBA8 */
static struct buf
leer_muestras(struct img *ms, int c)
{
   VkDescriptorSetLayout dsl;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1,
        .pBindings = &(VkDescriptorSetLayoutBinding){ 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                                      VK_SHADER_STAGE_FRAGMENT_BIT, NULL } }, NULL, &dsl));
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &(VkPushConstantRange){ VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 } }, NULL, &pl));
   VkDescriptorPool dp;
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1,
        .pPoolSizes = &(VkDescriptorPoolSize){ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 } }, NULL, &dp));
   VkDescriptorSet ds;
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &dsl }, &ds));
   VkSampler smp;
   MIRA(vkCreateSampler(dev, &(VkSamplerCreateInfo){ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST }, NULL, &smp));
   vkUpdateDescriptorSets(dev, 1, &(VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &(VkDescriptorImageInfo){ smp, ms->v, VK_IMAGE_LAYOUT_GENERAL } }, 0, NULL);
   struct img rt = imagen(RGBA8, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkRenderPass rp = render_pass(RGBA8, true);
   VkFramebuffer fb = fb_de(rp, 1, &rt.v);
   VkPipeline p = tuberia_v(fmt_vert, sizeof(fmt_vert), 0, ms_lee_frag, sizeof(ms_lee_frag), pl, rp);
   struct buf b = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   VkCommandBuffer cb = empezar();
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { L, L } }, .clearValueCount = 1,
        .pClearValues = &(VkClearValue){ .color = { { 0, 0, 0, 0 } } } }, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &ds, 0, NULL);
   vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &c);
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndRenderPass(cb);
   copiar_a_buffer(cb, rt.i, b.b);
   terminar(cb);
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   imagen_fin(&rt);
   vkDestroySampler(dev, smp, NULL);
   vkDestroyDescriptorPool(dev, dp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   return b;
}

static int
p_muestras(void)
{
   struct img ms = imagen_ms(RGBA8, MS, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
   VkRenderPass rp = rp_ms(false, false);
   VkFramebuffer fb = fb_de(rp, 1, &ms.v);
   VkPipeline p = tuberia_ms(rp, &(struct opc){ ms_vert, ms_frag, sizeof(ms_vert), sizeof(ms_frag), .vbuf = true });
   struct buf vb = vertices(false, 0.5f);
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, rp, fb, 1);
   dibujar_con(cb, p, &vb, 1, 0, 0, 1);
   vkCmdEndRenderPass(cb);
   terminar(cb);
   struct buf b = leer_muestras(&ms, 0);
   int malos = 0;
   char primero[128] = "";
   const uint32_t *px = b.p;
   for (int y = 0; y < L; y++)
      for (int x = 0; x < L; x++)
         for (int s = 0; s < 4; s++) {
            int d = dentro(x, y, s);
            if (d >= 0 && !cerca8(px[y * L + x], s, d ? 255 : 0, 0))
               FALLO("(%d,%d) muestra %d = %02x, quería %s", x, y, s, (px[y * L + x] >> (8 * s)) & 0xff,
                     d ? "dentro" : "fuera");
         }
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   buffer_fin(&b);
   buffer_fin(&vb);
   imagen_fin(&ms);
   return resultado("muestras", malos, primero);
}

static int
p_por_muestra(void)
{
   struct img ms = imagen_ms(RGBA8, MS, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
   VkRenderPass rp = rp_ms(false, false);
   VkFramebuffer fb = fb_de(rp, 1, &ms.v);
   VkPipeline p = tuberia_ms(rp, &(struct opc){ fmt_vert, ms_id_frag, sizeof(fmt_vert), sizeof(ms_id_frag) });
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, rp, fb, 1);
   dibujar_con(cb, p, NULL, 0, 0, 0, 0);
   vkCmdEndRenderPass(cb);
   terminar(cb);
   int malos = 0;
   char primero[160] = "";
   for (int c = 0; c < 3; c++) {
      struct buf b = leer_muestras(&ms, c);
      const uint32_t *px = b.p;
      for (int i = 0; i < L * L; i++)
         for (int s = 0; s < 4; s++) {
            float q = c == 0 ? (s + 0.5f) / 4 : pos4[s][c - 1];
            if (!cerca8(px[i], s, (int)lrintf(q * 255), 1))
               FALLO("(%d,%d) muestra %d componente %d = %u, quería %d", i % L, i / L, s, c,
                     (px[i] >> (8 * s)) & 0xff, (int)lrintf(q * 255));
         }
      buffer_fin(&b);
   }
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   imagen_fin(&ms);
   return resultado("por_muestra", malos, primero);
}

/* Todo el destino con un color, con máscara o alfa a cobertura; resuelve y mira el rango del rojo */
static int
p_todo(const char *nombre, uint32_t mascara, bool alfa, int rmin, int rmax)
{
   struct img ms = imagen_ms(RGBA8, MS, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
   struct img res = imagen_ms(RGBA8, VK_SAMPLE_COUNT_1_BIT,
                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkRenderPass rp = rp_ms(true, false);
   VkFramebuffer fb = fb_de(rp, 2, (VkImageView[]){ ms.v, res.v });
   VkPipeline p = tuberia_ms(rp, &(struct opc){ ms_vert, ms_frag, sizeof(ms_vert), sizeof(ms_frag), .vbuf = true,
                                               .mascara = mascara, .alfa = alfa });
   struct buf vb = vertices(true, 0.5f);
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, rp, fb, 2);
   dibujar_con(cb, p, &vb, 1, 0, 0, alfa ? 0.5f : 1);
   vkCmdEndRenderPass(cb);
   struct buf b = leer(cb, res.i);
   terminar(cb);
   int malos = 0;
   char primero[128] = "";
   const uint32_t *px = b.p;
   for (int i = 0; i < L * L; i++) {
      int r = px[i] & 0xff;
      if (r < rmin || r > rmax)
         FALLO("(%d,%d)=%08x, rojo entre %d y %d", i % L, i / L, px[i], rmin, rmax);
   }
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   buffer_fin(&b);
   buffer_fin(&vb);
   imagen_fin(&res);
   imagen_fin(&ms);
   return resultado(nombre, malos, primero);
}

/* alphaToOne: rojo con alfa 0.25; tiene que quedar alfa 1. Con 4 muestras sobre todo el destino; con 1, el
 * triángulo inclinado, porque el driver enciende MULTISAMPLE_ENABLE y los bordes tienen que seguir igual */
static int
p_alfa_uno(const char *nombre, VkSampleCountFlagBits n)
{
   ms_n = n;
   const bool res_ = n != VK_SAMPLE_COUNT_1_BIT;
   struct img c = imagen_ms(RGBA8, n, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   struct img res = res_ ? imagen_ms(RGBA8, VK_SAMPLE_COUNT_1_BIT,
                                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) : c;
   VkRenderPass rp = rp_ms(res_, false);
   VkFramebuffer fb = fb_de(rp, res_ ? 2 : 1, (VkImageView[]){ c.v, res.v });
   VkPipeline p = tuberia_ms(rp, &(struct opc){ ms_vert, ms_frag, sizeof(ms_vert), sizeof(ms_frag), .vbuf = true,
                                               .uno = true });
   struct buf vb = vertices(res_, 0.5f);
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, rp, fb, res_ ? 2 : 1);
   dibujar_con(cb, p, &vb, 1, 0, 0, 0.25f);
   vkCmdEndRenderPass(cb);
   struct buf b = leer(cb, res.i);
   terminar(cb);
   int malos = 0;
   char primero[128] = "";
   const uint32_t *px = b.p;
   for (int i = 0; i < L * L; i++) {
      const int d = res_ ? 1 : dentro(i % L, i / L, 4);
      const uint32_t esp = d ? 0xff0000ff : 0xff000000;
      if (d >= 0 && px[i] != esp)
         FALLO("(%d,%d)=%08x en vez de %08x", i % L, i / L, px[i], esp);
   }
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   buffer_fin(&b);
   buffer_fin(&vb);
   if (res_)
      imagen_fin(&res);
   imagen_fin(&c);
   ms_n = MS;
   return resultado(nombre, malos, primero);
}

static int
p_profundidad(void)
{
   struct img ms = imagen_ms(RGBA8, MS, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
   struct img z = imagen_ms(VK_FORMAT_D24_UNORM_S8_UINT, MS, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
   struct img res = imagen_ms(RGBA8, VK_SAMPLE_COUNT_1_BIT,
                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkRenderPass rp = rp_ms(true, true);
   VkFramebuffer fb = fb_de(rp, 3, (VkImageView[]){ ms.v, res.v, z.v });
   VkPipeline p = tuberia_ms(rp, &(struct opc){ ms_vert, ms_frag, sizeof(ms_vert), sizeof(ms_frag), .vbuf = true,
                                               .prof = true });
   struct buf lejos = vertices(true, 0.8f), cerca = vertices(false, 0.3f), medio = vertices(true, 0.5f);
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, rp, fb, 3);
   dibujar_con(cb, p, &lejos, 0, 1, 0, 1);    /* verde al fondo */
   dibujar_con(cb, p, &cerca, 1, 0, 0, 1);    /* triángulo rojo delante */
   dibujar_con(cb, p, &medio, 0, 0, 1, 1);    /* azul en medio: tapa el verde, no el rojo */
   vkCmdEndRenderPass(cb);
   struct buf b = leer(cb, res.i);
   terminar(cb);
   int malos = 0;
   char primero[128] = "";
   mirar_resuelto(b.p, true, &malos, primero, sizeof(primero));
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   buffer_fin(&b);
   buffer_fin(&lejos);
   buffer_fin(&cerca);
   buffer_fin(&medio);
   imagen_fin(&res);
   imagen_fin(&z);
   imagen_fin(&ms);
   return resultado("profundidad", malos, primero);
}

static void
resolver_a(VkCommandBuffer cb, VkImage ms, VkImage dst)
{
   vkCmdResolveImage(cb, ms, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_GENERAL, 1, &(VkImageResolve){
                     .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                     .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .extent = { L, L, 1 } });
}

static int
p_borrar(void)
{
   struct img ms = imagen_ms(RGBA8, MS, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   struct img res = imagen_ms(RGBA8, VK_SAMPLE_COUNT_1_BIT,
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   VkCommandBuffer cb = empezar();
   vkCmdClearColorImage(cb, ms.i, VK_IMAGE_LAYOUT_GENERAL, &(VkClearColorValue){ { 0.2f, 0.4f, 0.6f, 1 } }, 1,
                        &(VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 });
   resolver_a(cb, ms.i, res.i);
   struct buf b = leer(cb, res.i);
   terminar(cb);
   int malos = 0;
   char primero[128] = "";
   const uint32_t *px = b.p;
   for (int i = 0; i < L * L; i++)
      if (!cerca8(px[i], 0, 51, 1) || !cerca8(px[i], 1, 102, 1) || !cerca8(px[i], 2, 153, 1) ||
          !cerca8(px[i], 3, 255, 0))
         FALLO("(%d,%d)=%08x quería ff996633", i % L, i / L, px[i]);
   buffer_fin(&b);
   imagen_fin(&res);
   imagen_fin(&ms);
   return resultado("borrar", malos, primero);
}

static int
p_copia(void)
{
   const VkImageUsageFlags uso = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   struct img a = imagen_ms(RGBA8, MS, uso), c = imagen_ms(RGBA8, MS, uso);
   struct img res = imagen_ms(RGBA8, VK_SAMPLE_COUNT_1_BIT,
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   VkRenderPass rp = rp_ms(false, false);
   VkFramebuffer fb = fb_de(rp, 1, &a.v);
   VkPipeline p = tuberia_ms(rp, &(struct opc){ ms_vert, ms_frag, sizeof(ms_vert), sizeof(ms_frag), .vbuf = true });
   struct buf vb = vertices(false, 0.5f);
   VkCommandBuffer cb = empezar();
   empezar_rp(cb, rp, fb, 1);
   dibujar_con(cb, p, &vb, 1, 0, 0, 1);
   vkCmdEndRenderPass(cb);
   vkCmdCopyImage(cb, a.i, VK_IMAGE_LAYOUT_GENERAL, c.i, VK_IMAGE_LAYOUT_GENERAL, 1, &(VkImageCopy){
                  .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                  .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .extent = { L, L, 1 } });
   resolver_a(cb, c.i, res.i);
   struct buf b = leer(cb, res.i);
   terminar(cb);
   int malos = 0;
   char primero[128] = "";
   mirar_resuelto(b.p, false, &malos, primero, sizeof(primero));
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   buffer_fin(&b);
   buffer_fin(&vb);
   imagen_fin(&res);
   imagen_fin(&a);
   imagen_fin(&c);
   return resultado("copia", malos, primero);
}

int
main(int argc, char **argv)
{
   iniciar(&(VkPhysicalDeviceFeatures){ .sampleRateShading = VK_TRUE, .alphaToOne = VK_TRUE });
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
        .pPushConstantRanges = &(VkPushConstantRange){ VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 } }, NULL, &pl_ms));
#define SI(n) (argc < 2 || pedida(argc, argv, n))
   int fallos = 0;
   if (SI("resolucion")) fallos += p_resolucion();
   if (SI("muestras")) fallos += p_muestras();
   if (SI("por_muestra")) fallos += p_por_muestra();
   if (SI("mascara")) fallos += p_todo("mascara", 0x1, false, 62, 65);
   if (SI("alfa_cobertura")) fallos += p_todo("alfa_cobertura", 0, true, 60, 195);
   if (SI("alfa_uno")) fallos += p_alfa_uno("alfa_uno", MS) + p_alfa_uno("alfa_uno_1", VK_SAMPLE_COUNT_1_BIT);
   if (SI("profundidad")) fallos += p_profundidad();
   if (SI("borrar")) fallos += p_borrar();
   if (SI("copia")) fallos += p_copia();
   printf(fallos ? "RESULTADO: %d fallos\n" : "RESULTADO: todo bien\n", fallos);
   vkDestroyPipelineLayout(dev, pl_ms, NULL);
   acabar();
   return fallos ? 1 : 0;
}
