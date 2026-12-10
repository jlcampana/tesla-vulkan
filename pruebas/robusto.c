/*
 * robustBufferAccess: accesos fuera del rango de los descriptores y de los buffers de vértices.
 * Lo leído fuera tiene que ser 0 o algo del propio buffer; lo escrito fuera no puede tocar otra memoria
 * (aquí, un buffer vecino en la misma VkDeviceMemory). Mirar también el dmesg (sin fallos de la GPU).
 * robustImageAccess (VK_EXT_image_robustness): imageLoad, texelFetch e imageStore fuera de una imagen 8×8 con
 * otra (B) justo detrás en la misma memoria: B no cambia, cada texel de A acaba con lo que escribió su invocación
 * y lo leído fuera es 0 o algo de A.
 * robustness2: límites exactos de los SSBO (lo leído fuera es 0, lo escrito fuera se pierde) y de los UBO (a 256
 * bytes), y descriptores nulos (SSBO, UBO, imagen, textura, texel buffer y buffer de vértices).
 *   ./robusto [ssbo|vertices|imagenes|nulos]
 * SPDX-License-Identifier: MIT
 */
#define L 64
#include "comun.h"

#include "rob.spv.h"
#include "rob_vert.spv.h"
#include "rob_frag.spv.h"
#include "rob_img.spv.h"
#include "rob2.spv.h"
#include "rob2_vert.spv.h"

static bool
pedida(int argc, char **argv, const char *n)
{
   for (int i = 1; i < argc; i++)
      if (!strcmp(argv[i], n))
         return true;
   return false;
}

#define FALLO(...) do { if (getenv("ROB_TODO")) { fprintf(stderr, __VA_ARGS__); fputc(10, stderr); } if (!(*malos_p)++) snprintf(primero, 160, __VA_ARGS__); } while (0)

static int
resultado(const char *nombre, int malos, const char *primero)
{
   if (malos)
      printf("%-10s MAL: %d fallos; el primero %s\n", nombre, malos, primero);
   else
      printf("%-10s bien\n", nombre);
   return malos ? 1 : 0;
}

/* A (1024 B, el descriptor solo ve 64 B desde el byte 256) y C (su vecino) en la misma memoria */
static int
p_ssbo(void)
{
   VkBuffer a, c, ub;
   const VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 1024,
                                   .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT };
   MIRA(vkCreateBuffer(dev, &bi, NULL, &a));
   MIRA(vkCreateBuffer(dev, &bi, NULL, &c));
   MIRA(vkCreateBuffer(dev, &bi, NULL, &ub));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(dev, a, &req);
   VkDeviceMemory m;
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = 3 * req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) }, NULL, &m));
   MIRA(vkBindBufferMemory(dev, a, m, 0));
   MIRA(vkBindBufferMemory(dev, c, m, req.size));
   MIRA(vkBindBufferMemory(dev, ub, m, 2 * req.size));
   uint32_t *p;
   MIRA(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&p));
   uint32_t *pa = p, *pc = p + req.size / 4, *pu = p + 2 * req.size / 4;
   for (unsigned i = 0; i < 256; i++) {
      pa[i] = 0x5000 + i;
      pc[i] = 0x7777;
      pu[i] = 0x6000 + i;
   }
   struct buf o = buffer(1536 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   memset(o.p, 0xee, 1536 * 4);

   VkDescriptorSetLayout dsl;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3,
        .pBindings = (VkDescriptorSetLayoutBinding[]){
           { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
           { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
           { 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL } } }, NULL, &dsl));
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &(VkPushConstantRange){
           VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 } }, NULL, &pl));
   VkDescriptorPool dp;
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2,
        .pPoolSizes = (VkDescriptorPoolSize[]){ { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 },
                                                { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1 } } }, NULL, &dp));
   VkDescriptorSet ds;
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &dsl }, &ds));
   vkUpdateDescriptorSets(dev, 3, (VkWriteDescriptorSet[]){
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &(VkDescriptorBufferInfo){ a, 256, 64 } },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 1, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &(VkDescriptorBufferInfo){ o.b, 0, VK_WHOLE_SIZE } },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 2, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        .pBufferInfo = &(VkDescriptorBufferInfo){ ub, 0, 64 } } }, 0, NULL);
   VkShaderModule sm = modulo(rob, sizeof(rob));
   VkPipeline pipe;
   MIRA(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" },
        .layout = pl }, NULL, &pipe));

   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
   const uint32_t lejos = 100000;
   vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &lejos);
   vkCmdDispatch(cb, 8, 1, 1);
   terminar(cb);

   int malos = 0, *malos_p = &malos;
   char primero[160] = "";
   const uint32_t *r = o.p;
   /* un valor leído fuera vale si es 0 o algo que haya estado en el buffer */
#define DEL_BUFFER(v, base) ((v) == 0 || ((v) >= (base) && (v) < (base) + 256) || \
                             ((v) >> 16) == 0xaaaa || ((v) >> 16) == 0xbbbb)
   for (unsigned i = 0; i < 512; i++) {
      if (i < 16 ? r[i] != 0x5040 + i : !DEL_BUFFER(r[i], 0x5000))
         FALLO("ssbo leído [%u]=%08x", i, r[i]);
      if (i < 4 ? r[512 + i] != 0x6000 + 4 * i : !DEL_BUFFER(r[512 + i], 0x6000))
         FALLO("ubo leído [%u]=%08x", i, r[512 + i]);
      if (!DEL_BUFFER(r[1024 + i], 0x5000))
         FALLO("ssbo leído lejos [%u]=%08x", i, r[1024 + i]);
   }
   for (unsigned i = 0; i < 256; i++) {
      if (pc[i] != 0x7777)
         FALLO("el buffer vecino cambió: [%u]=%08x", i, pc[i]);
      if (pu[i] != 0x6000 + i)
         FALLO("el UBO cambió: [%u]=%08x", i, pu[i]);
   }
   /* las escrituras fuera del rango pueden quedarse en el propio buffer o descartarse */
   for (unsigned i = 0; i < 256; i++)
      if (pa[i] != 0x5000 + i && pa[i] >> 16 != 0xaaaa && pa[i] >> 16 != 0xbbbb)
         FALLO("ssbo [%u]=%08x", i, pa[i]);

   vkDestroyPipeline(dev, pipe, NULL);
   vkDestroyShaderModule(dev, sm, NULL);
   vkDestroyDescriptorPool(dev, dp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   vkDestroyBuffer(dev, a, NULL);
   vkDestroyBuffer(dev, c, NULL);
   vkDestroyBuffer(dev, ub, NULL);
   vkFreeMemory(dev, m, NULL);
   buffer_fin(&o);
   return resultado("ssbo", malos, primero);
}

/* 3 vértices en el buffer y un draw de 6: el segundo triángulo lee fuera (atributo 0 → punto (0,0)
 * degenerado, no pinta) */
static int
p_vertices(void)
{
   struct buf vb = buffer(3 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   const float v[12] = { -1, -1, 1, 0, 3, -1, 1, 0, -1, 3, 1, 0 };
   memcpy(vb.p, v, sizeof(v));
   struct img rt = imagen(VK_FORMAT_R8G8B8A8_UNORM,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkRenderPass rp = render_pass(VK_FORMAT_R8G8B8A8_UNORM, true);
   VkFramebuffer fb;
   MIRA(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1, .pAttachments = &rt.v, .width = L, .height = L, .layers = 1 },
        NULL, &fb));
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }, NULL, &pl));
   VkPipeline gp = tuberia_v(rob_vert, sizeof(rob_vert), VK_FORMAT_R32G32B32A32_SFLOAT, rob_frag,
                             sizeof(rob_frag), pl, rp);
   struct buf b = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   VkCommandBuffer cb = empezar();
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { L, L } }, .clearValueCount = 1,
        .pClearValues = &(VkClearValue){ .color = { { 0, 0, 0, 0 } } } }, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gp);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, (VkDeviceSize[]){ 0 });
   vkCmdDraw(cb, 6, 1, 0, 0);
   vkCmdDraw(cb, 3, 1, 1000000, 0);
   vkCmdEndRenderPass(cb);
   copiar_a_buffer(cb, rt.i, b.b);
   terminar(cb);

   int malos = 0, *malos_p = &malos;
   char primero[160] = "";
   const uint32_t *px = b.p;
   for (unsigned i = 0; i < L * L; i++)
      if (px[i] != 0xff0000ff)
         FALLO("(%u,%u)=%08x quería ff0000ff", i % L, i / L, px[i]);
   vkDestroyPipeline(dev, gp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   buffer_fin(&b);
   buffer_fin(&vb);
   imagen_fin(&rt);
   return resultado("vertices", malos, primero);
}

static int
p_imagenes(void)
{
   const VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                   .format = VK_FORMAT_R32_UINT, .extent = { 8, 8, 1 }, .mipLevels = 1,
                                   .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                   .tiling = VK_IMAGE_TILING_OPTIMAL,
                                   .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT };
   VkImage ia, ib;
   MIRA(vkCreateImage(dev, &ici, NULL, &ia));
   MIRA(vkCreateImage(dev, &ici, NULL, &ib));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, ia, &req);
   const VkDeviceSize off_b = (req.size + req.alignment - 1) / req.alignment * req.alignment;
   VkDeviceMemory m;
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = off_b + req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) }, NULL, &m));
   MIRA(vkBindImageMemory(dev, ia, m, 0));
   MIRA(vkBindImageMemory(dev, ib, m, off_b));
   VkImageView va;
   MIRA(vkCreateImageView(dev, &(VkImageViewCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = ia, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R32_UINT,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } }, NULL, &va));
   VkSampler smp;
   MIRA(vkCreateSampler(dev, &(VkSamplerCreateInfo){ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST }, NULL, &smp));
   struct buf o = buffer(512 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT),
              ra = buffer(64 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT), rb = buffer(64 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(o.p, 0xee, 512 * 4);

   VkDescriptorSetLayout dsl;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3,
        .pBindings = (VkDescriptorSetLayoutBinding[]){
           { 0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
           { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
           { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL } } }, NULL, &dsl));
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl },
        NULL, &pl));
   VkDescriptorPool dp;
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 3,
        .pPoolSizes = (VkDescriptorPoolSize[]){ { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 },
                                                { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 },
                                                { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 } } }, NULL, &dp));
   VkDescriptorSet ds;
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &dsl }, &ds));
   vkUpdateDescriptorSets(dev, 3, (VkWriteDescriptorSet[]){
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .pImageInfo = &(VkDescriptorImageInfo){ VK_NULL_HANDLE, va, VK_IMAGE_LAYOUT_GENERAL } },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 1, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &(VkDescriptorImageInfo){ smp, va, VK_IMAGE_LAYOUT_GENERAL } },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 2, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &(VkDescriptorBufferInfo){ o.b, 0, VK_WHOLE_SIZE } } }, 0, NULL);
   VkShaderModule sm = modulo(rob_img, sizeof(rob_img));
   VkPipeline pipe;
   MIRA(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" },
        .layout = pl }, NULL, &pipe));

   VkCommandBuffer cb = empezar();
   const VkImageSubresourceRange todo = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
   VkImageMemoryBarrier bar[2];
   for (int k = 0; k < 2; k++)
      bar[k] = (VkImageMemoryBarrier){ .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                       .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                       .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                       .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                       .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = k ? ib : ia,
                                       .subresourceRange = todo };
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
                        2, bar);
   vkCmdClearColorImage(cb, ia, VK_IMAGE_LAYOUT_GENERAL, &(VkClearColorValue){ .uint32 = { 0x1234 } }, 1, &todo);
   vkCmdClearColorImage(cb, ib, VK_IMAGE_LAYOUT_GENERAL, &(VkClearColorValue){ .uint32 = { 0x7777 } }, 1, &todo);
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL,
                        0, NULL);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
   vkCmdDispatch(cb, 1, 1, 1);
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
                        0, NULL);
   const VkBufferImageCopy reg = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                   .imageExtent = { 8, 8, 1 } };
   vkCmdCopyImageToBuffer(cb, ia, VK_IMAGE_LAYOUT_GENERAL, ra.b, 1, &reg);
   vkCmdCopyImageToBuffer(cb, ib, VK_IMAGE_LAYOUT_GENERAL, rb.b, 1, &reg);
   terminar(cb);

   int malos = 0, *malos_p = &malos;
   char primero[160] = "";
   const uint32_t *r = o.p, *pa = ra.p, *pb = rb.p;
#define DE_A(v) ((v) == 0 || (v) == 0x1234 || ((v) >> 16) == 0xaaaa)
   for (unsigned i = 0; i < 256; i++) {
      int x = (int)(i % 16) - 4, y = (int)(i / 16) - 4;
      bool dentro = x >= 0 && x < 8 && y >= 0 && y < 8;
      if (dentro ? r[i] != 0x1234 && (r[i] >> 16) != 0xaaaa : !DE_A(r[i]))
         FALLO("imageLoad (%d,%d) = %08x", x, y, r[i]);
      if (dentro ? r[256 + i] != 0x1234 && (r[256 + i] >> 16) != 0xaaaa : !DE_A(r[256 + i]))
         FALLO("texelFetch (%d,%d) = %08x", x, y, r[256 + i]);
   }
   for (unsigned t = 0; t < 64; t++) {
      unsigned x = t % 8, y = t / 8, i = (y + 4) * 16 + x + 4;
      if (pa[t] != 0xaaaa0000u + i)
         FALLO("A (%u,%u) = %08x (quería %08x)", x, y, pa[t], 0xaaaa0000u + i);
      if (pb[t] != 0x7777)
         FALLO("B (%u,%u) = %08x: la imagen vecina cambió", x, y, pb[t]);
   }

   vkDestroyPipeline(dev, pipe, NULL);
   vkDestroyShaderModule(dev, sm, NULL);
   vkDestroyDescriptorPool(dev, dp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   vkDestroySampler(dev, smp, NULL);
   vkDestroyImageView(dev, va, NULL);
   vkDestroyImage(dev, ia, NULL);
   vkDestroyImage(dev, ib, NULL);
   vkFreeMemory(dev, m, NULL);
   buffer_fin(&o);
   buffer_fin(&ra);
   buffer_fin(&rb);
   return resultado("imagenes", malos, primero);
}

/* robustness2 en cálculo: A con rango de 20 bytes desde el 256, U igual, y el resto de descriptores nulos */
static int
p_nulos_calculo(int *malos_p, char *primero)
{
   VkBuffer a, ub;
   const VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 1024,
                                   .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT };
   MIRA(vkCreateBuffer(dev, &bi, NULL, &a));
   MIRA(vkCreateBuffer(dev, &bi, NULL, &ub));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(dev, a, &req);
   VkDeviceMemory m;
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = 2 * req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) }, NULL, &m));
   MIRA(vkBindBufferMemory(dev, a, m, 0));
   MIRA(vkBindBufferMemory(dev, ub, m, req.size));
   uint32_t *p;
   MIRA(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&p));
   uint32_t *pa = p, *pu = p + req.size / 4;
   for (unsigned i = 0; i < 256; i++) {
      pa[i] = 0x5000 + i;
      pu[i] = 0x6000 + i;
   }
   struct buf o = buffer(64 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   memset(o.p, 0xee, 64 * 4);
   VkSampler smp;
   MIRA(vkCreateSampler(dev, &(VkSamplerCreateInfo){ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO }, NULL, &smp));

   const VkShaderStageFlags cs = VK_SHADER_STAGE_COMPUTE_BIT;
   VkDescriptorSetLayout dsl;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 8,
        .pBindings = (VkDescriptorSetLayoutBinding[]){
           { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, cs, NULL },
           { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, cs, NULL },
           { 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, cs, NULL },
           { 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, cs, NULL },
           { 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, cs, NULL },
           { 5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, cs, NULL },
           { 6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, cs, NULL },
           { 7, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1, cs, NULL } } }, NULL, &dsl));
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &(VkPushConstantRange){ cs, 0, 4 } }, NULL, &pl));
   VkDescriptorPool dp;
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 5,
        .pPoolSizes = (VkDescriptorPoolSize[]){ { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 },
                                                { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 },
                                                { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 },
                                                { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 },
                                                { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1 } } }, NULL, &dp));
   VkDescriptorSet ds;
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &dsl }, &ds));
#define W(b, t, ...) { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b, \
                       .descriptorCount = 1, .descriptorType = t, __VA_ARGS__ }
   const VkBufferView nula = VK_NULL_HANDLE;
   vkUpdateDescriptorSets(dev, 8, (VkWriteDescriptorSet[]){
      W(0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &(VkDescriptorBufferInfo){ a, 256, 20 }),
      W(1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &(VkDescriptorBufferInfo){ o.b, 0, VK_WHOLE_SIZE }),
      W(2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &(VkDescriptorBufferInfo){ ub, 0, 20 }),
      W(3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &(VkDescriptorBufferInfo){ VK_NULL_HANDLE, 0, VK_WHOLE_SIZE }),
      W(4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        .pBufferInfo = &(VkDescriptorBufferInfo){ VK_NULL_HANDLE, 0, VK_WHOLE_SIZE }),
      W(5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .pImageInfo = &(VkDescriptorImageInfo){ VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL }),
      W(6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &(VkDescriptorImageInfo){ smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL }),
      W(7, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, .pTexelBufferView = &nula) }, 0, NULL);
#undef W
   VkShaderModule sm = modulo(rob2, sizeof(rob2));
   VkPipeline pipe;
   MIRA(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = cs, .module = sm, .pName = "main" },
        .layout = pl }, NULL, &pipe));
   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
   const uint32_t cero = 0;
   vkCmdPushConstants(cb, pl, cs, 0, 4, &cero);
   vkCmdDispatch(cb, 1, 1, 1);
   terminar(cb);

   const uint32_t *r = o.p;
#define ES(i, v) do { if (r[i] != (uint32_t)(v)) FALLO("o[%u]=%08x quería %08x", i, r[i], (uint32_t)(v)); } while (0)
   for (unsigned i = 0; i < 8; i++)
      ES(i, i < 5 ? 0x5040 + i : 0);
   ES(8, 5);
   ES(9, 0x6000);
   ES(10, 0x6004);
   ES(11, 0);
   ES(12, 0);
   ES(13, 0);
   ES(14, 0);
   ES(15, 0);
   ES(16, 0);
   ES(17, 0);
   ES(18, 0);
   ES(19, 0);
   ES(20, 0);
   ES(21, 0);
   if (r[22] != 0 && r[22] != 0x3f800000)
      FALLO("textura nula: alfa %08x", r[22]);
   ES(23, 0);
   ES(24, 0);
   if (r[25] != 0 && r[25] != 1)
      FALLO("texel buffer nulo: alfa %08x", r[25]);
   ES(26, 0);
   ES(27, 0x600d);
#undef ES
   for (unsigned i = 0; i < 256; i++)
      if (pa[i] != 0x5000 + i)
         FALLO("escrito fuera del rango: a[%u]=%08x", i, pa[i]);

   vkDestroyPipeline(dev, pipe, NULL);
   vkDestroyShaderModule(dev, sm, NULL);
   vkDestroyDescriptorPool(dev, dp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   vkDestroySampler(dev, smp, NULL);
   vkDestroyBuffer(dev, a, NULL);
   vkDestroyBuffer(dev, ub, NULL);
   vkFreeMemory(dev, m, NULL);
   buffer_fin(&o);
   return 0;
}

/* Buffer de vértices nulo: el atributo 1 se lee como (0,0,0,0) o (0,0,0,1) */
static void
p_nulos_vertices(int *malos_p, char *primero)
{
   struct buf vb = buffer(3 * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   const float v[12] = { -1, -1, 0, 0, 3, -1, 0, 0, -1, 3, 0, 0 };
   memcpy(vb.p, v, sizeof(v));
   struct img rt = imagen(VK_FORMAT_R8G8B8A8_UNORM,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkRenderPass rp = render_pass(VK_FORMAT_R8G8B8A8_UNORM, true);
   VkFramebuffer fb;
   MIRA(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1, .pAttachments = &rt.v, .width = L, .height = L, .layers = 1 },
        NULL, &fb));
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }, NULL, &pl));
   VkShaderModule vs = modulo(rob2_vert, sizeof(rob2_vert)), fs = modulo(rob_frag, sizeof(rob_frag));
   VkPipeline gp;
   MIRA(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &(VkGraphicsPipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2,
        .pStages = (VkPipelineShaderStageCreateInfo[]){
           { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
             .module = vs, .pName = "main" },
           { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
             .module = fs, .pName = "main" } },
        .pVertexInputState = &(VkPipelineVertexInputStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .vertexBindingDescriptionCount = 2,
           .pVertexBindingDescriptions = (VkVertexInputBindingDescription[]){
              { 0, 16, VK_VERTEX_INPUT_RATE_VERTEX }, { 1, 16, VK_VERTEX_INPUT_RATE_VERTEX } },
           .vertexAttributeDescriptionCount = 2,
           .pVertexAttributeDescriptions = (VkVertexInputAttributeDescription[]){
              { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 }, { 1, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 0 } } },
        .pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
           .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST },
        .pViewportState = &(VkPipelineViewportStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
           .pViewports = &(VkViewport){ 0, 0, L, L, 0, 1 }, .scissorCount = 1,
           .pScissors = &(VkRect2D){ { 0, 0 }, { L, L } } },
        .pRasterizationState = &(VkPipelineRasterizationStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1 },
        .pMultisampleState = &(VkPipelineMultisampleStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
           .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT },
        .pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){
           .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
           .pAttachments = &(VkPipelineColorBlendAttachmentState){ .colorWriteMask = 0xf } },
        .layout = pl, .renderPass = rp }, NULL, &gp));
   vkDestroyShaderModule(dev, vs, NULL);
   vkDestroyShaderModule(dev, fs, NULL);
   struct buf b = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   VkCommandBuffer cb = empezar();
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { L, L } }, .clearValueCount = 1,
        .pClearValues = &(VkClearValue){ .color = { { 0, 0, 0, 0 } } } }, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gp);
   vkCmdBindVertexBuffers(cb, 0, 2, (VkBuffer[]){ vb.b, VK_NULL_HANDLE }, (VkDeviceSize[]){ 0, 0 });
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndRenderPass(cb);
   copiar_a_buffer(cb, rt.i, b.b);
   terminar(cb);
   const uint32_t *px = b.p;
   /* (0.25,0.5,0.75,1) + (0,0,0,0 o 1): alfa saturado en los dos casos */
   for (unsigned i = 0; i < L * L; i++) {
      const uint32_t q = px[i];
      if ((q & 0xffffff) != 0xbf8040 && abs((int)(q & 0xff) - 0x40) > 1)
         FALLO("vértices nulos: (%u,%u)=%08x quería ffbf8040", i % L, i / L, q);
      if (abs((int)((q >> 8) & 0xff) - 0x80) > 1 || abs((int)((q >> 16) & 0xff) - 0xbf) > 1 || q >> 24 != 0xff) {
         FALLO("vértices nulos: (%u,%u)=%08x quería ffbf8040", i % L, i / L, q);
         break;
      }
   }
   vkDestroyPipeline(dev, gp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   buffer_fin(&b);
   buffer_fin(&vb);
   imagen_fin(&rt);
}

static int
p_nulos(void)
{
   int malos = 0, *malos_p = &malos;
   char primero[160] = "";
   p_nulos_calculo(&malos, primero);
   p_nulos_vertices(&malos, primero);
   return resultado("nulos", malos, primero);
}

int
main(int argc, char **argv)
{
   static const char *const ext[] = { "VK_EXT_image_robustness", "VK_EXT_robustness2" };
   ext_dispositivo = ext;
   n_ext_dispositivo = 2;
   static VkPhysicalDeviceRobustness2FeaturesEXT f_r2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, .robustBufferAccess2 = VK_TRUE,
      .nullDescriptor = VK_TRUE };
   static VkPhysicalDeviceImageRobustnessFeaturesEXT f_ir = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES_EXT, .pNext = &f_r2,
      .robustImageAccess = VK_TRUE };
   pnext_dispositivo = &f_ir;
   iniciar(&(VkPhysicalDeviceFeatures){ .robustBufferAccess = VK_TRUE });
   int fallos = 0;
   if (argc < 2 || pedida(argc, argv, "ssbo")) fallos += p_ssbo();
   if (argc < 2 || pedida(argc, argv, "vertices")) fallos += p_vertices();
   if (argc < 2 || pedida(argc, argv, "imagenes")) fallos += p_imagenes();
   if (argc < 2 || pedida(argc, argv, "nulos")) fallos += p_nulos();
   printf(fallos ? "RESULTADO: %d fallos\n" : "RESULTADO: todo bien\n", fallos);
   acabar();
   return fallos ? 1 : 0;
}
