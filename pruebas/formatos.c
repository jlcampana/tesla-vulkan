/* Formatos de imagen, uno por uno, sobre imágenes de 4×4 en mosaico:
 *   lee     sube un texel conocido, lo lee con texelFetch y lo escribe en una imagen RGBA32F
 *   escribe el fragment shader escribe un valor (float, uint o int) en una imagen del formato
 *   borra   lo mismo con loadOp CLEAR
 *   vertices un atributo de vértice de cada formato, pasado al fragment shader y escrito en RGBA32F
 *   bloques  BC7 (emulado) de 12×8 con 3×2 bloques de colores distintos, en un buffer con filas de 4 bloques y
 *            desde la fila 1 de bloques, pasado a RGBA8 con BlitImage
 *   bloques_copia  BC7 (emulado, con los bloques guardados aparte): CopyImageToBuffer devuelve los bloques;
 *            CopyImage BC7 → BC7 (una parte), BC7 → RGBA32UI (bloques en bruto) y RGBA32UI → BC7 (se descomprime)
 * Uso: VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json ./formatos [lee|escribe|borra|vertices [FORMATO]] */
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

#define L 4   /* lado de las imágenes */

#include "comun.h"

static VkPipeline
tuberia(const uint32_t *fs, size_t fs_tam, VkPipelineLayout pl, VkRenderPass rp)
{
   return tuberia_v(fmt_vert, sizeof(fmt_vert), 0, fs, fs_tam, pl, rp);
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
   { V(A4B4G4R4_UNORM_PACK16), 2, F, { 0x8f03 }, { 0.2, 0, 1, 0.53333 }, 0.002 },
   { V(B4G4R4A4_UNORM_PACK16), 2, F, { 0x8f03 }, { 0, 1, 0.53333, 0.2 }, 0.002 },
   { V(R4G4B4A4_UNORM_PACK16), 2, F, { 0x8f03 }, { 0.53333, 1, 0, 0.2 }, 0.002 },
   /* comprimidos (un bloque de 4×4 de un color): BC7 modo 6 y BC6H modo 11 hechos a mano; BC6H/BC7 van
    * emulados (descomprimidos con la CPU al subir) */
   { V(BC7_UNORM_BLOCK), 16, F, { 0x04102040, 0x7ffe4082 }, { 0.50196, 0.25098, 0.12549, 0.99608 }, 0.003 },
   { V(BC7_SRGB_BLOCK), 16, F, { 0x04102040, 0x7ffe4082 }, { 0.21586, 0.05127, 0.01444, 0.99608 }, 0.01 },
   { V(BC6H_UFLOAT_BLOCK), 16, F, { 0x00e73de3, 0x0039cf78 }, { 1, 0.5, 0, 1 }, 0.01 },
   { V(BC6H_SFLOAT_BLOCK), 16, F, { 0x00739ee3, 0x001ce7b8 }, { 0.99, 0.508, 0, 1 }, 0.01 },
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
   const bool bc = !strncmp(e->n, "BC", 2);   /* comprimido: la imagen de 4×4 es un solo bloque */
   memcpy((char *)sube.p + (bc ? 0 : L + 1) * e->bpp, e->texel, e->bpp);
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

/* bloque BC7 de modo 6 de un solo color (7 bits por canal + bit p = 0) */
static void
bc7_color(uint32_t b[4], uint32_t r, uint32_t g, uint32_t bl, uint32_t a)
{
   uint64_t lo = 1u << 6;
   const uint32_t c[8] = { r, r, g, g, bl, bl, a, a };
   for (int i = 0; i < 8; i++)
      lo |= (uint64_t)(c[i] & 0x7f) << (7 + 7 * i);
   b[0] = (uint32_t)lo;
   b[1] = (uint32_t)(lo >> 32);
   b[2] = b[3] = 0;
}

static int
p_bloques(void)
{
   const VkFormat bc = VK_FORMAT_BC7_UNORM_BLOCK;
   if (!soporta(bc, VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
      printf("bloques MAL: BC7 sin BLIT_SRC\n");
      return 1;
   }
   struct img t = imagen_wh(bc, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 12, 8);
   struct img d = imagen_wh(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 12, 8);
   /* buffer: filas de 4 bloques (16 texels), la imagen empieza en la fila de bloques 1; basura en lo demás */
   struct buf sube = buffer(4 * 3 * 16, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   struct buf baja = buffer(12 * 8 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(sube.p, 0xa5, 4 * 3 * 16);
   uint32_t col[2][3];
   for (int by = 0; by < 2; by++)
      for (int bx = 0; bx < 3; bx++) {
         const uint32_t r = 0x10 * (bx + 1), g = 0x20 * (by + 1), b = 0x7f - 0x10 * bx, a = 0x7f;
         col[by][bx] = (r << 1) | (g << 1) << 8 | (b << 1) << 16 | (a << 1) << 24;
         bc7_color((uint32_t *)sube.p + ((by + 1) * 4 + bx) * 4, r, g, b, a);
      }
   VkCommandBuffer cb = empezar();
   barrera(cb, t.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   vkCmdCopyBufferToImage(cb, sube.b, t.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &(VkBufferImageCopy){
                          .bufferOffset = 4 * 16, .bufferRowLength = 16,
                          .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { 12, 8, 1 } });
   barrera(cb, t.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   barrera(cb, d.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   vkCmdBlitImage(cb, t.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                  &(VkImageBlit){ .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                  .srcOffsets = { { 0, 0, 0 }, { 12, 8, 1 } },
                                  .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                  .dstOffsets = { { 0, 0, 0 }, { 12, 8, 1 } } }, VK_FILTER_NEAREST);
   barrera(cb, d.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   vkCmdCopyImageToBuffer(cb, d.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, baja.b, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { 12, 8, 1 } });
   terminar(cb);
   int mal = 0;
   const uint32_t *px = baja.p;
   for (int y = 0; y < 8 && !mal; y++)
      for (int x = 0; x < 12; x++)
         if (px[y * 12 + x] != col[y / 4][x / 4]) {
            printf("bloques MAL: (%d,%d) = %08x, quería %08x\n", x, y, px[y * 12 + x], col[y / 4][x / 4]);
            mal = 1;
            break;
         }
   if (!mal)
      printf("bloques bien\n");
   buffer_fin(&sube);
   buffer_fin(&baja);
   imagen_fin(&t);
   imagen_fin(&d);
   return mal;
}

/* BlitImage (NEAREST) de src (en TRANSFER_SRC) a d (12x8 RGBA8) y lectura a baja */
static void
blit_y_baja(struct img *src, struct img *d, struct buf *baja)
{
   VkCommandBuffer cb = empezar();
   barrera(cb, d->i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   vkCmdBlitImage(cb, src->i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                  &(VkImageBlit){ .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                  .srcOffsets = { { 0, 0, 0 }, { 12, 8, 1 } },
                                  .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                  .dstOffsets = { { 0, 0, 0 }, { 12, 8, 1 } } }, VK_FILTER_NEAREST);
   barrera(cb, d->i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   vkCmdCopyImageToBuffer(cb, d->i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, baja->b, 1, &(VkBufferImageCopy){
                          .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { 12, 8, 1 } });
   terminar(cb);
}

static int
p_bloques_copia(void)
{
   const VkFormat bc = VK_FORMAT_BC7_UNORM_BLOCK;
   const VkImageUsageFlags uso = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
   struct img t = imagen_wh(bc, uso, 12, 8), t2 = imagen_wh(bc, uso, 12, 8), t3 = imagen_wh(bc, uso, 12, 8);
   struct img u = imagen_wh(VK_FORMAT_R32G32B32A32_UINT, VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 3, 2);
   struct img d = imagen_wh(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 12, 8);
   struct buf sube = buffer(6 * 16, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   struct buf bb = buffer(4 * 6 * 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT);   /* 4 lecturas de 3x2 bloques */
   struct buf baja = buffer(12 * 8 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   uint32_t col[2][3], blq[6][4];
   for (int by = 0; by < 2; by++)
      for (int bx = 0; bx < 3; bx++) {
         const uint32_t r = 0x08 * (bx + 1), g = 0x30 * (by + 1), b = 0x70 - 0x18 * bx, a = 0x7f;
         col[by][bx] = (r << 1) | (g << 1) << 8 | (b << 1) << 16 | (a << 1) << 24;
         bc7_color(blq[by * 3 + bx], r, g, b, a);
      }
   memcpy(sube.p, blq, sizeof(blq));
   memset(bb.p, 0xa5, 4 * 6 * 16);
   const VkImageSubresourceLayers c0 = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
   VkCommandBuffer cb = empezar();
   barrera(cb, t.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   barrera(cb, t2.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   barrera(cb, t3.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   barrera(cb, u.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   vkCmdCopyBufferToImage(cb, sube.b, t.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &(VkBufferImageCopy){
                          .imageSubresource = c0, .imageExtent = { 12, 8, 1 } });
   /* t2 entera con los bloques de t (para saber qué hay fuera de la copia parcial), luego (4,0) 8x8 → (0,0) */
   vkCmdCopyBufferToImage(cb, sube.b, t2.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &(VkBufferImageCopy){
                          .imageSubresource = c0, .imageExtent = { 12, 8, 1 } });
   barrera(cb, t.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   vkCmdCopyImage(cb, t.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t2.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                  &(VkImageCopy){ c0, { 4, 0, 0 }, c0, { 0, 0, 0 }, { 8, 8, 1 } });
   vkCmdCopyImage(cb, t.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, u.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                  &(VkImageCopy){ c0, { 0, 0, 0 }, c0, { 0, 0, 0 }, { 12, 8, 1 } });
   barrera(cb, u.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   vkCmdCopyImage(cb, u.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t3.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                  &(VkImageCopy){ c0, { 0, 0, 0 }, c0, { 0, 0, 0 }, { 3, 2, 1 } });
   barrera(cb, t2.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   barrera(cb, t3.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   struct img *de[3] = { &t, &t2, &t3 };
   for (int k = 0; k < 3; k++)
      vkCmdCopyImageToBuffer(cb, de[k]->i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bb.b, 1, &(VkBufferImageCopy){
                             .bufferOffset = k * 6 * 16, .imageSubresource = c0, .imageExtent = { 12, 8, 1 } });
   vkCmdCopyImageToBuffer(cb, u.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bb.b, 1, &(VkBufferImageCopy){
                          .bufferOffset = 3 * 6 * 16, .imageSubresource = c0, .imageExtent = { 3, 2, 1 } });
   terminar(cb);
   int mal = 0;
   const uint32_t(*leido)[6][4] = bb.p;
   /* t2: bloque (bx, by) = el de t en (bx + 1, by) para bx < 2; la columna 2 sigue como estaba */
   for (int k = 0; k < 4; k++)
      for (int i = 0; i < 6; i++) {
         const int bx = i % 3, by = i / 3;
         const uint32_t *q = k == 1 && bx < 2 ? blq[by * 3 + bx + 1] : blq[i];
         if (memcmp(leido[k][i], q, 16)) {
            static const char *const n[4] = { "t", "t2", "t3", "RGBA32UI" };
            printf("bloques_copia MAL: %s bloque %d = %08x %08x, quería %08x %08x\n", n[k], i, leido[k][i][0],
                   leido[k][i][1], q[0], q[1]);
            mal = 1;
         }
      }
   /* lo descomprimido de t2 (copia BC7 → BC7) y de t3 (de RGBA32UI, descomprimido al enviar) */
   for (int k = 0; k < 2 && !mal; k++) {
      memset(baja.p, 0, 12 * 8 * 4);
      blit_y_baja(k ? &t3 : &t2, &d, &baja);
      const uint32_t *px = baja.p;
      for (int y = 0; y < 8 && !mal; y++)
         for (int x = 0; x < 12; x++) {
            const int bx = x / 4, by = y / 4;
            const uint32_t q = !k && bx < 2 ? col[by][bx + 1] : col[by][bx];
            if (px[y * 12 + x] != q) {
               printf("bloques_copia MAL: %s (%d,%d) = %08x, quería %08x\n", k ? "t3" : "t2", x, y,
                      px[y * 12 + x], q);
               mal = 1;
               break;
            }
         }
   }
   if (!mal)
      printf("bloques_copia bien\n");
   buffer_fin(&sube);
   buffer_fin(&bb);
   buffer_fin(&baja);
   imagen_fin(&t);
   imagen_fin(&t2);
   imagen_fin(&t3);
   imagen_fin(&u);
   imagen_fin(&d);
   return mal;
}

int
main(int argc, char **argv)
{
   static const char *const ext[] = { "VK_EXT_4444_formats" };
   ext_dispositivo = ext;
   n_ext_dispositivo = 1;
   pnext_dispositivo = &(VkPhysicalDevice4444FormatsFeaturesEXT){
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT, .formatA4R4G4B4 = VK_TRUE,
      .formatA4B4G4R4 = VK_TRUE };
   iniciar(&(VkPhysicalDeviceFeatures){ .textureCompressionBC = VK_TRUE });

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

   if (!solo || !strcmp(solo, "bloques"))
      fallos += p_bloques();
   if (!solo || !strcmp(solo, "bloques_copia"))
      fallos += p_bloques_copia();

   acabar();
   printf("RESULTADO: %s (%d fallos)\n", fallos ? "hay fallos" : "todo bien", fallos);
   return fallos != 0;
}
