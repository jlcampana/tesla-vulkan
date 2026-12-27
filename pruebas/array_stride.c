/* SPDX-License-Identifier: MIT
 * Una textura RGBA8 de 64x64 con siete niveles ocupa 24576 bytes por capa en NV50.
 * Redondear el paso a 32768 para imageStore rompe el muestreo desde la segunda capa.
 * Sin argumentos se comprueban todos los texeles por sampler2DArray y por copia.
 * --deep prueba sólo las capas críticas de un array de 512, sin cambiar la
 * base de las vistas: la coordenada Z de imageStore debe llegar hasta 511.
 */
#define L 64
#include "comun.h"
#include "stride_write.spv.h"
#include "stride_read.spv.h"

enum { LEVELS = 7 };
#define FORMAT VK_FORMAT_R8G8B8A8_UNORM
#define COMPUTE VK_SHADER_STAGE_COMPUTE_BIT
struct params { uint32_t w, h, level, base, first; };
struct span { uint32_t first, count; };
/* El Y de 16 bits se desborda al multiplicar 171 por 384 (mip 2 y
 * siguientes) o 342 por 192 (mip 1). Incluir capas bajas para detectar
 * escrituras que vuelven al principio, y 255/256 para probar el bit 8. */
static const struct span probes[] = { {0, 3}, {169, 4}, {255, 2}, {340, 4}, {510, 2} };
enum { NPROBES = sizeof(probes) / sizeof(probes[0]), MAX_REGIONS = NPROBES * LEVELS };

static VkPipeline
pipeline(VkPipelineLayout layout, const uint32_t *spv, size_t size)
{
   VkShaderModule m = modulo(spv, size);
   VkPipeline result;
   MIRA(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = layout,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = COMPUTE, .module = m, .pName = "main" } }, NULL, &result));
   vkDestroyShaderModule(dev, m, NULL);
   return result;
}

static VkImageView
view(VkImage image, uint32_t first, uint32_t levels, uint32_t layers)
{
   VkImageView result;
   MIRA(vkCreateImageView(dev, &(VkImageViewCreateInfo){
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY, .format = FORMAT,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, first, levels, 0, layers } }, NULL, &result));
   return result;
}

static int
check(const char *path, const uint32_t *pixels, const struct params *regions,
      const VkBufferImageCopy *copy, unsigned n, uint32_t layers)
{
   unsigned errors = 0;
   bool reported[LEVELS] = {0};
   for (unsigned i = 0; i < n; ++i) {
      const struct params p = regions[i];
      for (uint32_t j = 0; j < copy[i].imageSubresource.layerCount; ++j) {
         uint32_t z = p.first + j;
         for (uint32_t y = 0; y < p.h; ++y)
            for (uint32_t x = 0; x < p.w; ++x) {
               uint32_t want = (x + 1) | ((y + 1) << 8) |
                               (((z & 7) * 32 + p.level + 1) << 16) | ((255u - (z >> 3)) << 24);
               uint32_t got = pixels[p.base + (j * p.h + y) * p.w + x];
               if (got == want)
                  continue;
               ++errors;
               if (!reported[p.level]) {
                  reported[p.level] = true;
                  fprintf(stderr, "%s mip=%u capa=%u (%u,%u): %08x, esperado %08x\n",
                          path, p.level, z, x, y, got, want);
               }
            }
      }
   }
   printf("%ux%ux%u %s: %u errores\n", regions[0].w, regions[0].h, layers, path, errors);
   return errors != 0;
}

static int
run(uint32_t w, uint32_t h, uint32_t layers, bool deep)
{
   const struct span all = {0, layers};
   const struct span *spans = deep ? probes : &all;
   const unsigned num_spans = deep ? NPROBES : 1;
   const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   if (deep) {
      VkImageFormatProperties limits;
      VkResult result = vkGetPhysicalDeviceImageFormatProperties(pd, FORMAT, VK_IMAGE_TYPE_2D,
         VK_IMAGE_TILING_OPTIMAL, usage, 0, &limits);
      if (result != VK_SUCCESS || limits.maxArrayLayers < layers || limits.maxMipLevels < LEVELS) {
         fprintf(stderr, "--deep: el dispositivo no admite este array RGBA8 de %u capas\n", layers);
         return 77;
      }
   }
   struct img im;
   MIRA(vkCreateImage(dev, &(VkImageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = FORMAT, .extent = { w, h, 1 }, .mipLevels = LEVELS, .arrayLayers = layers,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage }, NULL, &im.i));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, im.i, &req);
   VkResult result = vkAllocateMemory(dev, &(VkMemoryAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) },
        NULL, &im.m);
   if (deep && result == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
      fprintf(stderr, "--deep: sin memoria para la imagen de %llu bytes\n", (unsigned long long)req.size);
      vkDestroyImage(dev, im.i, NULL);
      return 77;
   }
   MIRA(result);
   MIRA(vkBindImageMemory(dev, im.i, im.m, 0));
   im.v = view(im.i, 0, LEVELS, layers);
   VkSampler sampler;
   MIRA(vkCreateSampler(dev, &(VkSamplerCreateInfo){
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .maxLod = LEVELS - 1 }, NULL, &sampler));

   struct params params[MAX_REGIONS];
   VkBufferImageCopy copy[MAX_REGIONS];
   uint32_t count = 0, n = 0;
   for (uint32_t l = 0; l < LEVELS; ++l) {
      for (unsigned i = 0; i < num_spans; ++i) {
         struct span s = spans[i];
         params[n] = (struct params){ w, h, l, count, s.first };
         copy[n++] = (VkBufferImageCopy){ .bufferOffset = 4 * count,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, s.first, s.count }, .imageExtent = { w, h, 1 } };
         count += w * h * s.count;
      }
      w = w > 1 ? w / 2 : 1;
      h = h > 1 ? h / 2 : 1;
   }
   if (deep)
      fprintf(stderr, "--deep: imagen %llu bytes, 2 buffers de %u bytes, %u texeles por lectura\n",
              (unsigned long long)req.size, count * 4, count);
   struct buf sampled = buffer(count * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   struct buf copied = buffer(count * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   VkDescriptorSetLayout dsl;
   VkPipelineLayout pl;
   VkDescriptorPool dp;
   const VkDescriptorType types[] = { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER };
   VkDescriptorSetLayoutBinding bindings[3];
   VkDescriptorPoolSize sizes[3];
   for (unsigned i = 0; i < 3; ++i) {
      bindings[i] = (VkDescriptorSetLayoutBinding){ i, types[i], 1, COMPUTE, NULL };
      sizes[i] = (VkDescriptorPoolSize){ types[i], LEVELS };
   }
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 3, .pBindings = bindings }, NULL, &dsl));
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &(VkPushConstantRange){
            COMPUTE, 0, sizeof(struct params) } }, NULL, &pl));
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = LEVELS,
        .poolSizeCount = 3, .pPoolSizes = sizes }, NULL, &dp));
   VkDescriptorSet sets[LEVELS];
   VkImageView mip[LEVELS];
   for (unsigned l = 0; l < LEVELS; ++l) {
      mip[l] = view(im.i, l, 1, layers);
      MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
           .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
           .descriptorSetCount = 1, .pSetLayouts = &dsl }, &sets[l]));
      VkDescriptorImageInfo dst = { VK_NULL_HANDLE, mip[l], VK_IMAGE_LAYOUT_GENERAL };
      VkDescriptorImageInfo src = { sampler, im.v, VK_IMAGE_LAYOUT_GENERAL };
      VkDescriptorBufferInfo out = { sampled.b, 0, VK_WHOLE_SIZE };
      VkWriteDescriptorSet writes[3];
      for (unsigned i = 0; i < 3; ++i)
         writes[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = sets[l], .dstBinding = i, .descriptorType = types[i], .descriptorCount = 1 };
      writes[0].pImageInfo = &dst;
      writes[1].pImageInfo = &src;
      writes[2].pBufferInfo = &out;
      vkUpdateDescriptorSets(dev, 3, writes, 0, NULL);
   }

   VkPipeline pipes[] = { pipeline(pl, stride_write, sizeof(stride_write)),
                          pipeline(pl, stride_read, sizeof(stride_read)) };
   VkCommandBuffer cb = empezar();
   VkImageMemoryBarrier barrier = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .image = im.i,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
      .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, LEVELS, 0, layers } };
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        0, 0, NULL, 0, NULL, 1, &barrier);
   for (unsigned pass = 0; pass < 2; ++pass) {
      if (pass == 1) {
         barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
         barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
         barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
         vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 0, NULL, 1, &barrier);
      }
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[pass]);
      for (unsigned i = 0; i < n; ++i) {
         const unsigned l = params[i].level;
         vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &sets[l], 0, NULL);
         vkCmdPushConstants(cb, pl, COMPUTE, 0, sizeof(params[i]), &params[i]);
         vkCmdDispatch(cb, (params[i].w + 7) / 8, (params[i].h + 7) / 8, copy[i].imageSubresource.layerCount);
      }
   }
   vkCmdCopyImageToBuffer(cb, im.i, VK_IMAGE_LAYOUT_GENERAL, copied.b, n, copy);
   VkMemoryBarrier host = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
   terminar(cb);
   MIRA(vkInvalidateMappedMemoryRanges(dev, 2, (VkMappedMemoryRange[]){
      { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = sampled.m, .size = VK_WHOLE_SIZE },
      { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = copied.m, .size = VK_WHOLE_SIZE } }));
   int failed = check("sampler", sampled.p, params, copy, n, layers);
   failed |= check("copia", copied.p, params, copy, n, layers);
   for (unsigned i = 0; i < 2; ++i)
      vkDestroyPipeline(dev, pipes[i], NULL);
   vkDestroyDescriptorPool(dev, dp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   for (unsigned l = 0; l < LEVELS; ++l)
      vkDestroyImageView(dev, mip[l], NULL);
   vkDestroySampler(dev, sampler, NULL);
   imagen_fin(&im);
   buffer_fin(&copied);
   buffer_fin(&sampled);
   return failed;
}

int
main(int argc, char **argv)
{
   bool deep = argc == 2 && !strcmp(argv[1], "--deep");
   if (argc != 1 && !deep) {
      fprintf(stderr, "Uso: %s [--deep]\n", argv[0]);
      return 2;
   }
   iniciar(NULL);
   int failed;
   if (deep) {
      failed = run(64, 64, 512, true);
   } else {
      failed = run(64, 64, 5, false);
      failed |= run(70, 33, 3, false);
   }
   acabar();
   return failed;
}
