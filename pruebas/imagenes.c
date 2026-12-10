/*
 * Imágenes de almacenamiento (imageLoad/imageStore/atómicos/imageSize) y texel buffers de almacenamiento.
 * En cálculo van por las ranuras de memoria global g[] con el mosaico de la imagen; en los shaders gráficos
 * imageLoad se lee como texelFetch. Lo escrito se comprueba copiando la imagen a un buffer (M2MF), así que
 * también se mira que el mosaico de g[] y el de las copias coinciden.
 *
 *   ./imagenes [prueba...]   sin argumentos, todas:
 *   escribe     imageStore en 2D rgba8 (64x48)
 *   mip         imageStore en el nivel 1 de una imagen con 3 niveles
 *   lee         imageLoad de 2D r32ui (70x33) rellenada con una copia
 *   atomico     imageAtomicAdd/Max/Or en r32ui
 *   array       imageStore en un array 2D rgba32f de 3 capas
 *   tex3d       imageStore en una imagen 3D r32ui (16x20x5)
 *   tamano      imageSize de 2D, array, 3D y texel buffer
 *   texel_buf   texel buffer de almacenamiento r32ui con desplazamiento
 *   formatos    rgba16f, r8, rg32i, r11f_g11f_b10f y rgba8_snorm: escritura y lectura
 *   fragmento   imageLoad e imageSize en un fragment shader
 *   sin_formato formatos sin formato en el shader (shaderStorageImage{Read,Write}WithoutFormat)
 *   texel_sin_fmt  texel_buf sin formato en el shader
 *   indices     índices calculados en arrays de UBO, SSBO, texturas e imágenes (y length() de un SSBO del array)
 *   ssbo_graficos  SSBO en los shaders gráficos (texelFetch de la memoria): posiciones en el VS; en el FS un array
 *               con índice calculado, un buffer dinámico con desplazamiento y length()
 * SPDX-License-Identifier: MIT
 */
#define L 64
#include "comun.h"

#include "img_esc.spv.h"
#include "img_lee.spv.h"
#include "img_atom.spv.h"
#include "img_arr.spv.h"
#include "img_3d.spv.h"
#include "img_tam.spv.h"
#include "img_buf.spv.h"
#include "img_fmt.spv.h"
#include "img_sinfmt.spv.h"
#include "img_bufsf.spv.h"
#include "img_idx.spv.h"
#include "ssbo_graf_vert.spv.h"
#include "ssbo_graf_frag.spv.h"
#include "img_frag_frag.spv.h"
#include "fmt_vert.spv.h"

/* ---- Imágenes de cualquier tipo, con la vista de un nivel ---- */

struct imgv { VkImage i; VkDeviceMemory m; VkImageView v; };

static struct imgv
imagen_g(VkImageType tipo, VkFormat f, VkExtent3D e, uint32_t niveles, uint32_t capas, VkImageViewType vt,
         uint32_t nivel_vista)
{
   struct imgv r;
   MIRA(vkCreateImage(dev, &(VkImageCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = tipo, .format = f, .extent = e, .mipLevels = niveles, .arrayLayers = capas,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT }, NULL, &r.i));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, r.i, &req);
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) },
        NULL, &r.m));
   MIRA(vkBindImageMemory(dev, r.i, r.m, 0));
   MIRA(vkCreateImageView(dev, &(VkImageViewCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = r.i, .viewType = vt, .format = f,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, nivel_vista, 1, 0, capas } }, NULL, &r.v));
   return r;
}

static void
imagen_g_fin(struct imgv *i)
{
   vkDestroyImageView(dev, i->v, NULL);
   vkDestroyImage(dev, i->i, NULL);
   vkFreeMemory(dev, i->m, NULL);
}

/* Copia imagen ↔ buffer (todo un nivel, todas las capas pedidas) */
static void
copiar(VkCommandBuffer cb, VkImage i, VkBuffer b, bool a_buffer, uint32_t nivel, uint32_t capas, VkExtent3D e)
{
   const VkBufferImageCopy c = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, nivel, 0, capas },
                                 .imageExtent = e };
   if (a_buffer)
      vkCmdCopyImageToBuffer(cb, i, VK_IMAGE_LAYOUT_GENERAL, b, 1, &c);
   else
      vkCmdCopyBufferToImage(cb, b, i, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

static void
barrera_global(VkCommandBuffer cb)
{
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                        &(VkMemoryBarrier){ .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT },
                        0, NULL, 0, NULL);
}

/* ---- Descriptores: un conjunto con n ligaduras, cada una de un tipo ---- */

struct lig {
   VkDescriptorType t;
   VkImageView v;
   VkBufferView bv;
   VkBuffer b;
};

struct conj {
   VkDescriptorSetLayout dsl;
   VkPipelineLayout pl;
   VkDescriptorPool dp;
   VkDescriptorSet ds;
};

static struct conj
conjunto(unsigned n, const struct lig *l, VkShaderStageFlags etapas)
{
   struct conj c;
   VkDescriptorSetLayoutBinding b[8];
   VkDescriptorPoolSize ps[8];
   for (unsigned i = 0; i < n; i++) {
      b[i] = (VkDescriptorSetLayoutBinding){ i, l[i].t, 1, etapas, NULL };
      ps[i] = (VkDescriptorPoolSize){ l[i].t, 1 };
   }
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = n, .pBindings = b },
        NULL, &c.dsl));
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &c.dsl },
        NULL, &c.pl));
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = n,
        .pPoolSizes = ps }, NULL, &c.dp));
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = c.dp,
        .descriptorSetCount = 1, .pSetLayouts = &c.dsl }, &c.ds));
   for (unsigned i = 0; i < n; i++) {
      VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = c.ds,
                                 .dstBinding = i, .descriptorCount = 1, .descriptorType = l[i].t };
      VkDescriptorImageInfo ii = { .imageView = l[i].v, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
      VkDescriptorBufferInfo bi = { l[i].b, 0, VK_WHOLE_SIZE };
      if (l[i].t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
         w.pImageInfo = &ii;
      else if (l[i].t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)
         w.pTexelBufferView = &l[i].bv;
      else
         w.pBufferInfo = &bi;
      vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
   }
   return c;
}

static void
conjunto_fin(struct conj *c)
{
   vkDestroyDescriptorPool(dev, c->dp, NULL);
   vkDestroyPipelineLayout(dev, c->pl, NULL);
   vkDestroyDescriptorSetLayout(dev, c->dsl, NULL);
}

/* Tuberías de cálculo grabadas: se destruyen con limpiar() cuando el command buffer ha terminado */
static VkPipeline pendientes[64];
static unsigned n_pendientes;

static void
limpiar(void)
{
   for (unsigned i = 0; i < n_pendientes; i++)
      vkDestroyPipeline(dev, pendientes[i], NULL);
   n_pendientes = 0;
}

/* Lanza un shader de cálculo con el conjunto c */
static void
despachar(VkCommandBuffer cb, const uint32_t *spv, size_t tam, const struct conj *c,
          uint32_t x, uint32_t y, uint32_t z)
{
   VkShaderModule m = modulo(spv, tam);
   VkPipeline p;
   MIRA(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main" },
        .layout = c->pl }, NULL, &p));
   vkDestroyShaderModule(dev, m, NULL);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pl, 0, 1, &c->ds, 0, NULL);
   vkCmdDispatch(cb, x, y, z);
   barrera_global(cb);
   if (n_pendientes < 64)
      pendientes[n_pendientes++] = p;
}

static bool
pedida(int argc, char **argv, const char *n)
{
   for (int i = 1; i < argc; i++)
      if (!strcmp(argv[i], n))
         return true;
   return false;
}

static int
resultado(const char *nombre, int malos, const char *primero)
{
   if (malos)
      printf("%-12s MAL: %d fallos; el primero %s\n", nombre, malos, primero);
   else
      printf("%-12s bien\n", nombre);
   return malos ? 1 : 0;
}

#define FALLO(...) do { if (!malos++) snprintf(primero, sizeof(primero), __VA_ARGS__); } while (0)

/* ---- Pruebas ---- */

static uint32_t
rgba8_esperado(uint32_t x, uint32_t y)
{
   return x | (y << 8) | (((x ^ y) & 255) << 16) | 0xffu << 24;
}

static int
p_escribe(bool mip)
{
   const uint32_t W = mip ? 32 : 64, H = mip ? 24 : 48;
   struct imgv im = imagen_g(VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, (VkExtent3D){ 64, 48, 1 },
                             mip ? 3 : 1, 1, VK_IMAGE_VIEW_TYPE_2D, mip ? 1 : 0);
   struct buf b = buffer(W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(b.p, 0xcd, W * H * 4);
   struct conj c = conjunto(1, &(struct lig){ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, im.v },
                            VK_SHADER_STAGE_COMPUTE_BIT);
   VkCommandBuffer cb = empezar();
   despachar(cb, img_esc, sizeof(img_esc), &c, (W + 7) / 8, (H + 7) / 8, 1);
   copiar(cb, im.i, b.b, true, mip ? 1 : 0, 1, (VkExtent3D){ W, H, 1 });
   terminar(cb);
   limpiar();

   int malos = 0;
   char primero[128] = "";
   const uint32_t *px = b.p;
   for (uint32_t y = 0; y < H; y++)
      for (uint32_t x = 0; x < W; x++)
         if (px[y * W + x] != rgba8_esperado(x, y))
            FALLO("(%u,%u)=%08x quería %08x", x, y, px[y * W + x], rgba8_esperado(x, y));
   conjunto_fin(&c);
   buffer_fin(&b);
   imagen_g_fin(&im);
   return resultado(mip ? "mip" : "escribe", malos, primero);
}

static int
p_lee(void)
{
   const uint32_t W = 70, H = 33;
   struct imgv im = imagen_g(VK_IMAGE_TYPE_2D, VK_FORMAT_R32_UINT, (VkExtent3D){ W, H, 1 }, 1, 1,
                             VK_IMAGE_VIEW_TYPE_2D, 0);
   struct buf ent = buffer(W * H * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   struct buf sal = buffer(W * H * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   uint32_t *e = ent.p, *s = sal.p;
   for (uint32_t i = 0; i < W * H; i++) {
      e[i] = (i % W) * 7 + (i / W) * 1000 + 5;
      s[i] = 0xdeadbeef;
   }
   struct conj c = conjunto(2, (struct lig[]){ { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, im.v },
                                               { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .b = sal.b } },
                            VK_SHADER_STAGE_COMPUTE_BIT);
   VkCommandBuffer cb = empezar();
   copiar(cb, im.i, ent.b, false, 0, 1, (VkExtent3D){ W, H, 1 });
   barrera_global(cb);
   despachar(cb, img_lee, sizeof(img_lee), &c, (W + 7) / 8, (H + 7) / 8, 1);
   terminar(cb);
   limpiar();

   int malos = 0;
   char primero[128] = "";
   for (uint32_t i = 0; i < W * H; i++)
      if (s[i] != e[i])
         FALLO("(%u,%u)=%u quería %u", i % W, i / W, s[i], e[i]);
   conjunto_fin(&c);
   buffer_fin(&ent);
   buffer_fin(&sal);
   imagen_g_fin(&im);
   return resultado("lee", malos, primero);
}

static int
p_atomico(void)
{
   struct imgv im = imagen_g(VK_IMAGE_TYPE_2D, VK_FORMAT_R32_UINT, (VkExtent3D){ 4, 2, 1 }, 1, 1,
                             VK_IMAGE_VIEW_TYPE_2D, 0);
   struct buf cero = buffer(32, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   struct buf sal = buffer(256 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   memset(cero.p, 0, 32);
   struct conj c = conjunto(2, (struct lig[]){ { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, im.v },
                                               { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .b = sal.b } },
                            VK_SHADER_STAGE_COMPUTE_BIT);
   VkCommandBuffer cb = empezar();
   copiar(cb, im.i, cero.b, false, 0, 1, (VkExtent3D){ 4, 2, 1 });
   barrera_global(cb);
   despachar(cb, img_atom, sizeof(img_atom), &c, 4, 1, 1);
   copiar(cb, im.i, cero.b, true, 0, 1, (VkExtent3D){ 4, 2, 1 });
   terminar(cb);
   limpiar();

   int malos = 0;
   char primero[128] = "";
   const uint32_t *v = cero.p, *o = sal.p;
   for (unsigned x = 0; x < 4; x++)
      if (v[x] != 64)
         FALLO("suma (%u,0)=%u quería 64", x, v[x]);
   if (v[4] != 255)
      FALLO("máximo %u quería 255", v[4]);
   if (v[5] != 0xffffffffu)
      FALLO("or %08x quería ffffffff", v[5]);
   /* lo que devuelve imageAtomicAdd: en cada columna, 0..63 una vez cada uno */
   uint64_t vistos[4] = { 0 };
   for (unsigned i = 0; i < 256; i++)
      if (o[i] < 64)
         vistos[i % 4] |= 1ull << o[i];
   for (unsigned x = 0; x < 4; x++)
      if (vistos[x] != ~0ull)
         FALLO("valores devueltos en la columna %u: %016llx", x, (unsigned long long)vistos[x]);
   conjunto_fin(&c);
   buffer_fin(&cero);
   buffer_fin(&sal);
   imagen_g_fin(&im);
   return resultado("atomico", malos, primero);
}

static int
p_array(void)
{
   const uint32_t W = 40, H = 40, C = 3;
   struct imgv im = imagen_g(VK_IMAGE_TYPE_2D, VK_FORMAT_R32G32B32A32_SFLOAT, (VkExtent3D){ W, H, 1 }, 1, C,
                             VK_IMAGE_VIEW_TYPE_2D_ARRAY, 0);
   struct buf b = buffer(W * H * C * 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(b.p, 0xcd, W * H * C * 16);
   struct conj c = conjunto(1, &(struct lig){ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, im.v },
                            VK_SHADER_STAGE_COMPUTE_BIT);
   VkCommandBuffer cb = empezar();
   despachar(cb, img_arr, sizeof(img_arr), &c, (W + 7) / 8, (H + 7) / 8, C);
   copiar(cb, im.i, b.b, true, 0, C, (VkExtent3D){ W, H, 1 });
   terminar(cb);
   limpiar();

   int malos = 0;
   char primero[160] = "";
   const float *f = b.p;
   for (uint32_t z = 0; z < C; z++)
      for (uint32_t y = 0; y < H; y++)
         for (uint32_t x = 0; x < W; x++) {
            const float *t = &f[((z * H + y) * W + x) * 4];
            if (t[0] != x || t[1] != y || t[2] != z || t[3] != 7)
               FALLO("(%u,%u,capa %u)=(%g,%g,%g,%g)", x, y, z, t[0], t[1], t[2], t[3]);
         }
   conjunto_fin(&c);
   buffer_fin(&b);
   imagen_g_fin(&im);
   return resultado("array", malos, primero);
}

static int
p_tex3d(void)
{
   const uint32_t W = 16, H = 20, D = 5;
   struct imgv im = imagen_g(VK_IMAGE_TYPE_3D, VK_FORMAT_R32_UINT, (VkExtent3D){ W, H, D }, 1, 1,
                             VK_IMAGE_VIEW_TYPE_3D, 0);
   struct buf b = buffer(W * H * D * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   memset(b.p, 0xcd, W * H * D * 4);
   struct conj c = conjunto(1, &(struct lig){ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, im.v },
                            VK_SHADER_STAGE_COMPUTE_BIT);
   VkCommandBuffer cb = empezar();
   despachar(cb, img_3d, sizeof(img_3d), &c, (W + 7) / 8, (H + 7) / 8, D);
   copiar(cb, im.i, b.b, true, 0, 1, (VkExtent3D){ W, H, D });
   terminar(cb);
   limpiar();

   int malos = 0;
   char primero[128] = "";
   const uint32_t *v = b.p;
   for (uint32_t z = 0; z < D; z++)
      for (uint32_t y = 0; y < H; y++)
         for (uint32_t x = 0; x < W; x++) {
            uint32_t e = x + 100 * y + 10000 * z, g = v[(z * H + y) * W + x];
            if (g != e)
               FALLO("(%u,%u,%u)=%u quería %u", x, y, z, g, e);
         }
   conjunto_fin(&c);
   buffer_fin(&b);
   imagen_g_fin(&im);
   return resultado("tex3d", malos, primero);
}

static VkBufferView
vista_buffer(VkBuffer b, VkFormat f, VkDeviceSize desde, VkDeviceSize tam)
{
   VkBufferView v;
   MIRA(vkCreateBufferView(dev, &(VkBufferViewCreateInfo){ .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
        .buffer = b, .format = f, .offset = desde, .range = tam }, NULL, &v));
   return v;
}

static int
p_tamano(void)
{
   struct imgv a = imagen_g(VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, (VkExtent3D){ 64, 48, 1 }, 1, 1,
                            VK_IMAGE_VIEW_TYPE_2D, 0);
   struct imgv b = imagen_g(VK_IMAGE_TYPE_2D, VK_FORMAT_R32G32B32A32_SFLOAT, (VkExtent3D){ 40, 40, 1 }, 1, 3,
                            VK_IMAGE_VIEW_TYPE_2D_ARRAY, 0);
   struct imgv c3 = imagen_g(VK_IMAGE_TYPE_3D, VK_FORMAT_R32_UINT, (VkExtent3D){ 16, 20, 5 }, 1, 1,
                             VK_IMAGE_VIEW_TYPE_3D, 0);
   struct buf tb = buffer(512, VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT);
   VkBufferView bv = vista_buffer(tb.b, VK_FORMAT_R32_UINT, 0, 400);
   struct buf sal = buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   memset(sal.p, 0xff, 64);
   struct conj c = conjunto(5, (struct lig[]){ { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, a.v },
                                               { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, b.v },
                                               { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, c3.v },
                                               { VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, .bv = bv },
                                               { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .b = sal.b } },
                            VK_SHADER_STAGE_COMPUTE_BIT);
   VkCommandBuffer cb = empezar();
   despachar(cb, img_tam, sizeof(img_tam), &c, 1, 1, 1);
   terminar(cb);
   limpiar();

   const int quiero[9] = { 64, 48, 40, 40, 3, 16, 20, 5, 100 };
   const int *o = sal.p;
   int malos = 0;
   char primero[128] = "";
   for (unsigned i = 0; i < 9; i++)
      if (o[i] != quiero[i])
         FALLO("o[%u]=%d quería %d", i, o[i], quiero[i]);
   conjunto_fin(&c);
   vkDestroyBufferView(dev, bv, NULL);
   buffer_fin(&tb);
   buffer_fin(&sal);
   imagen_g_fin(&a);
   imagen_g_fin(&b);
   imagen_g_fin(&c3);
   return resultado("tamano", malos, primero);
}

static int
p_texel_buf(const char *nombre, const uint32_t *spv, size_t tam)
{
   const uint32_t N = 1000, DESDE = 256;
   struct buf tb = buffer(DESDE + N * 4 + 256, VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT);
   uint32_t *v = tb.p;
   for (uint32_t i = 0; i < (DESDE + N * 4 + 256) / 4; i++)
      v[i] = i;
   VkBufferView bv = vista_buffer(tb.b, VK_FORMAT_R32_UINT, DESDE, N * 4);
   struct conj c = conjunto(1, &(struct lig){ VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, .bv = bv },
                            VK_SHADER_STAGE_COMPUTE_BIT);
   VkCommandBuffer cb = empezar();
   despachar(cb, spv, tam, &c, (N + 63) / 64, 1, 1);
   terminar(cb);
   limpiar();

   int malos = 0;
   char primero[128] = "";
   for (uint32_t i = 0; i < (DESDE + N * 4 + 256) / 4; i++) {
      bool dentro = i >= DESDE / 4 && i < DESDE / 4 + N;
      uint32_t e = dentro ? 2 * i + 1 : i;
      if (v[i] != e)
         FALLO("[%u]=%u quería %u", i, v[i], e);
   }
   conjunto_fin(&c);
   vkDestroyBufferView(dev, bv, NULL);
   buffer_fin(&tb);
   return resultado(nombre, malos, primero);
}

static bool
cerca4(const float *a, float x, float y, float z, float w, float tol)
{
   return fabsf(a[0] - x) <= tol && fabsf(a[1] - y) <= tol && fabsf(a[2] - z) <= tol && fabsf(a[3] - w) <= tol;
}

static int
p_formatos(const char *nombre, const uint32_t *spv, size_t tam)
{
   static const VkFormat f[5] = { VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8_UNORM, VK_FORMAT_R32G32_SINT,
                                  VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R8G8B8A8_SNORM };
   static const unsigned bpp[5] = { 8, 1, 8, 4, 4 };
   struct imgv im[5];
   struct lig l[6];
   for (unsigned i = 0; i < 5; i++) {
      im[i] = imagen_g(VK_IMAGE_TYPE_2D, f[i], (VkExtent3D){ 8, 8, 1 }, 1, 1, VK_IMAGE_VIEW_TYPE_2D, 0);
      l[i] = (struct lig){ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, im[i].v };
   }
   struct buf sal = buffer(64 * 5 * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   struct buf crudo[5];
   l[5] = (struct lig){ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .b = sal.b };
   struct conj c = conjunto(6, l, VK_SHADER_STAGE_COMPUTE_BIT);
   VkCommandBuffer cb = empezar();
   despachar(cb, spv, tam, &c, 1, 1, 1);
   for (unsigned i = 0; i < 5; i++) {
      crudo[i] = buffer(64 * bpp[i], VK_BUFFER_USAGE_TRANSFER_DST_BIT);
      copiar(cb, im[i].i, crudo[i].b, true, 0, 1, (VkExtent3D){ 8, 8, 1 });
   }
   terminar(cb);
   limpiar();

   int malos = 0;
   char primero[200] = "";
   const float *o = sal.p;
   for (int i = 0; i < 64; i++) {
      const int x = i % 8, y = i / 8;
      const float *t = &o[i * 5 * 4];
      if (!cerca4(t, x, -y, 0.5f, 1024, 0))
         FALLO("rgba16f (%d,%d)=(%g,%g,%g,%g)", x, y, t[0], t[1], t[2], t[3]);
      if (!cerca4(t + 4, i / 64.0f, 0, 0, 1, 0.6f / 255))
         FALLO("r8 (%d,%d)=(%g,%g,%g,%g)", x, y, t[4], t[5], t[6], t[7]);
      if (!cerca4(t + 8, -i, i * 1000, 0, 1, 0))
         FALLO("rg32i (%d,%d)=(%g,%g,%g,%g)", x, y, t[8], t[9], t[10], t[11]);
      if (!cerca4(t + 12, x * 0.5f, y * 2.0f, 0.25f, 1, 0))
         FALLO("r11g11b10f (%d,%d)=(%g,%g,%g,%g)", x, y, t[12], t[13], t[14], t[15]);
      if (!cerca4(t + 16, -1, 0.5f, x / 8.0f, -y / 8.0f, 0.6f / 127))
         FALLO("rgba8_snorm (%d,%d)=(%g,%g,%g,%g)", x, y, t[16], t[17], t[18], t[19]);
      /* en memoria (lo que ven las copias y las texturas) */
      const uint8_t r8 = ((uint8_t *)crudo[1].p)[i];
      if (r8 != (uint8_t)lrintf(i / 64.0f * 255))
         FALLO("r8 en memoria (%d,%d)=%u", x, y, r8);
      const int32_t *rg = &((int32_t *)crudo[2].p)[i * 2];
      if (rg[0] != -i || rg[1] != i * 1000)
         FALLO("rg32i en memoria (%d,%d)=(%d,%d)", x, y, rg[0], rg[1]);
      const uint16_t *h = &((uint16_t *)crudo[0].p)[i * 4];
      if (h[2] != 0x3800 || h[3] != 0x6400)
         FALLO("rgba16f en memoria (%d,%d)=%04x %04x %04x %04x", x, y, h[0], h[1], h[2], h[3]);
      const int8_t *sn = &((int8_t *)crudo[4].p)[i * 4];
      if (sn[0] != -127 || sn[1] != 64)
         FALLO("rgba8_snorm en memoria (%d,%d)=%d %d %d %d", x, y, sn[0], sn[1], sn[2], sn[3]);
   }
   conjunto_fin(&c);
   buffer_fin(&sal);
   for (unsigned i = 0; i < 5; i++) {
      buffer_fin(&crudo[i]);
      imagen_g_fin(&im[i]);
   }
   return resultado(nombre, malos, primero);
}

static int
p_fragmento(void)
{
   struct imgv im = imagen_g(VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, (VkExtent3D){ 64, 48, 1 }, 1, 1,
                             VK_IMAGE_VIEW_TYPE_2D, 0);
   struct conj cc = conjunto(1, &(struct lig){ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, im.v },
                             VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT);
   struct img rt = imagen(VK_FORMAT_R8G8B8A8_UNORM,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkRenderPass rp = render_pass(VK_FORMAT_R8G8B8A8_UNORM, true);
   VkFramebuffer fb;
   MIRA(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1, .pAttachments = &rt.v, .width = L, .height = L, .layers = 1 },
        NULL, &fb));
   VkPipeline gp = tuberia_v(fmt_vert, sizeof(fmt_vert), 0, img_frag_frag, sizeof(img_frag_frag), cc.pl, rp);
   struct buf b = buffer(L * L * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);

   VkCommandBuffer cb = empezar();
   despachar(cb, img_esc, sizeof(img_esc), &cc, 8, 6, 1);
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { L, L } }, .clearValueCount = 1,
        .pClearValues = &(VkClearValue){ .color = { { 0, 0, 0, 0 } } } }, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gp);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, cc.pl, 0, 1, &cc.ds, 0, NULL);
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndRenderPass(cb);
   copiar_a_buffer(cb, rt.i, b.b);
   terminar(cb);
   limpiar();

   int malos = 0;
   char primero[128] = "";
   const uint32_t *px = b.p;
   for (uint32_t y = 0; y < 48; y++)
      for (uint32_t x = 0; x < 64; x++)
         if (px[y * L + x] != rgba8_esperado(x, y))
            FALLO("(%u,%u)=%08x quería %08x", x, y, px[y * L + x], rgba8_esperado(x, y));
   vkDestroyPipeline(dev, gp, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   buffer_fin(&b);
   imagen_fin(&rt);
   conjunto_fin(&cc);
   imagen_g_fin(&im);
   return resultado("fragmento", malos, primero);
}

static int
p_indices(void)
{
   struct buf ubo[3], ssbo[2];
   struct imgv tex[3], im[2];
   struct buf sal = buffer(16 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   struct buf ent = buffer(4 * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   struct buf baja = buffer(2 * 2 * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   uint32_t *e = ent.p;
   for (int k = 0; k < 3; k++) {
      ubo[k] = buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
      ((uint32_t *)ubo[k].p)[0] = 100 * (k + 1);
      tex[k] = imagen_g(VK_IMAGE_TYPE_2D, VK_FORMAT_R32_UINT, (VkExtent3D){ 1, 1, 1 }, 1, 1,
                        VK_IMAGE_VIEW_TYPE_2D, 0);
      e[k] = 10 * (k + 1);
   }
   for (int k = 0; k < 2; k++) {
      ssbo[k] = buffer(16 * 4 * (k + 1), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
      memset(ssbo[k].p, 0xee, 16 * 4 * (k + 1));
      im[k] = imagen_g(VK_IMAGE_TYPE_2D, VK_FORMAT_R32_UINT, (VkExtent3D){ 2, 1, 1 }, 1, 1,
                       VK_IMAGE_VIEW_TYPE_2D, 0);
   }
   e[3] = 0;
   memset(sal.p, 0xee, 16 * 4);

   VkSampler smp;
   MIRA(vkCreateSampler(dev, &(VkSamplerCreateInfo){ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST }, NULL, &smp));
   const VkDescriptorSetLayoutBinding lb[] = {
      { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 3, VK_SHADER_STAGE_COMPUTE_BIT },
      { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2, VK_SHADER_STAGE_COMPUTE_BIT },
      { 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3, VK_SHADER_STAGE_COMPUTE_BIT },
      { 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2, VK_SHADER_STAGE_COMPUTE_BIT },
      { 4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT },
   };
   const VkDescriptorPoolSize ps[] = {
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 3 }, { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 },
      { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 }, { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 },
   };
   struct conj c;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 5, .pBindings = lb },
        NULL, &c.dsl));
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &c.dsl },
        NULL, &c.pl));
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 4,
        .pPoolSizes = ps }, NULL, &c.dp));
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = c.dp,
        .descriptorSetCount = 1, .pSetLayouts = &c.dsl }, &c.ds));
   VkDescriptorBufferInfo bu[3], bs[2], bo = { sal.b, 0, VK_WHOLE_SIZE };
   VkDescriptorImageInfo it[3], ii[2];
   for (int k = 0; k < 3; k++) {
      bu[k] = (VkDescriptorBufferInfo){ ubo[k].b, 0, VK_WHOLE_SIZE };
      it[k] = (VkDescriptorImageInfo){ smp, tex[k].v, VK_IMAGE_LAYOUT_GENERAL };
   }
   for (int k = 0; k < 2; k++) {
      bs[k] = (VkDescriptorBufferInfo){ ssbo[k].b, 0, VK_WHOLE_SIZE };
      ii[k] = (VkDescriptorImageInfo){ .imageView = im[k].v, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
   }
#define W(bnd, n, tipo, campo, info) { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = c.ds, \
      .dstBinding = bnd, .descriptorCount = n, .descriptorType = VK_DESCRIPTOR_TYPE_##tipo, .campo = info }
   const VkWriteDescriptorSet w[] = {
      W(0, 3, UNIFORM_BUFFER, pBufferInfo, bu), W(1, 2, STORAGE_BUFFER, pBufferInfo, bs),
      W(2, 3, COMBINED_IMAGE_SAMPLER, pImageInfo, it), W(3, 2, STORAGE_IMAGE, pImageInfo, ii),
      W(4, 1, STORAGE_BUFFER, pBufferInfo, &bo),
   };
#undef W
   vkUpdateDescriptorSets(dev, 5, w, 0, NULL);

   VkCommandBuffer cb = empezar();
   for (int k = 0; k < 3; k++)
      vkCmdCopyBufferToImage(cb, ent.b, tex[k].i, VK_IMAGE_LAYOUT_GENERAL, 1, &(VkBufferImageCopy){
                             .bufferOffset = 4 * k, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                             .imageExtent = { 1, 1, 1 } });
   /* im[k] = { k + 1, 0 } (el texel 1 cuenta los atómicos) */
   for (int k = 0; k < 2; k++)
      vkCmdUpdateBuffer(cb, baja.b, 8 * k, 8, (uint32_t[]){ k + 1, 0 });
   barrera_global(cb);
   for (int k = 0; k < 2; k++)
      vkCmdCopyBufferToImage(cb, baja.b, im[k].i, VK_IMAGE_LAYOUT_GENERAL, 1, &(VkBufferImageCopy){
                             .bufferOffset = 8 * k, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                             .imageExtent = { 2, 1, 1 } });
   barrera_global(cb);
   despachar(cb, img_idx, sizeof(img_idx), &c, 1, 1, 1);
   for (int k = 0; k < 2; k++)
      vkCmdCopyImageToBuffer(cb, im[k].i, VK_IMAGE_LAYOUT_GENERAL, baja.b, 1, &(VkBufferImageCopy){
                             .bufferOffset = 8 * k, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                             .imageExtent = { 2, 1, 1 } });
   terminar(cb);
   limpiar();

   int malos = 0;
   char primero[128] = "";
   for (uint32_t i = 0; i < 16; i++) {
      const uint32_t esp = 100 * (i % 3 + 1) + 10 * ((i + 1) % 3 + 1) + (i % 2 + 1);
      if (((uint32_t *)ssbo[i % 2].p)[i] != esp)
         FALLO("s[%u].v[%u]=%u quería %u", i % 2, i, ((uint32_t *)ssbo[i % 2].p)[i], esp);
      if (((uint32_t *)ssbo[(i + 1) % 2].p)[i] != 0xeeeeeeee)
         FALLO("s[%u].v[%u] escrito (%08x)", (i + 1) % 2, i, ((uint32_t *)ssbo[(i + 1) % 2].p)[i]);
      if (((uint32_t *)sal.p)[i] != 16 * ((i + 1) % 2 + 1))
         FALLO("length() de s[%u] = %u", (i + 1) % 2, ((uint32_t *)sal.p)[i]);
   }
   for (int k = 0; k < 2; k++)
      if (((uint32_t *)baja.p)[2 * k] != (uint32_t)k + 1 || ((uint32_t *)baja.p)[2 * k + 1] != 8)
         FALLO("im[%d] = {%u, %u} quería {%d, 8}", k, ((uint32_t *)baja.p)[2 * k], ((uint32_t *)baja.p)[2 * k + 1], k + 1);

   vkDestroySampler(dev, smp, NULL);
   conjunto_fin(&c);
   for (int k = 0; k < 3; k++) {
      buffer_fin(&ubo[k]);
      imagen_g_fin(&tex[k]);
   }
   for (int k = 0; k < 2; k++) {
      buffer_fin(&ssbo[k]);
      imagen_g_fin(&im[k]);
   }
   buffer_fin(&sal);
   buffer_fin(&ent);
   buffer_fin(&baja);
   return resultado("indices", malos, primero);
}

static int
p_ssbo_graficos(void)
{
   struct buf pos = buffer(3 * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   struct buf cs[2] = { buffer(4 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT),
                        buffer(5 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) };
   struct buf dyn = buffer(512, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   const float v[3][4] = { { -1, -1, 0, 1 }, { 3, -1, 0, 1 }, { -1, 3, 0, 1 } };
   memcpy(pos.p, v, sizeof(v));
   for (int i = 0; i < 4; i++)
      ((uint32_t *)cs[0].p)[i] = i + 1;
   for (int i = 0; i < 5; i++)
      ((uint32_t *)cs[1].p)[i] = 10 * (i + 1);
   memset(dyn.p, 0x55, 512);
   uint32_t *d = (uint32_t *)((char *)dyn.p + 256);
   d[0] = 1000;
   d[1] = 7;
   d[2] = 8;
   d[3] = 9;

   const VkShaderStageFlags et = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
   const VkDescriptorSetLayoutBinding lb[] = {
      { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, et },
      { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2, et },
      { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, et },
   };
   const VkDescriptorPoolSize ps[] = {
      { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 }, { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1 },
   };
   struct conj c;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = lb },
        NULL, &c.dsl));
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &c.dsl },
        NULL, &c.pl));
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2,
        .pPoolSizes = ps }, NULL, &c.dp));
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = c.dp,
        .descriptorSetCount = 1, .pSetLayouts = &c.dsl }, &c.ds));
   const VkDescriptorBufferInfo bp = { pos.b, 0, VK_WHOLE_SIZE }, bd = { dyn.b, 0, 64 };
   const VkDescriptorBufferInfo bc[2] = { { cs[0].b, 0, VK_WHOLE_SIZE }, { cs[1].b, 0, VK_WHOLE_SIZE } };
   const VkWriteDescriptorSet w[] = {
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = c.ds, .dstBinding = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bp },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = c.ds, .dstBinding = 1, .descriptorCount = 2,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = bc },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = c.ds, .dstBinding = 2, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .pBufferInfo = &bd },
   };
   vkUpdateDescriptorSets(dev, 3, w, 0, NULL);

   const VkFormat f = VK_FORMAT_R32G32B32A32_UINT;
   struct img rt = imagen(f, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkRenderPass rp = render_pass(f, true);
   VkFramebuffer fb;
   MIRA(vkCreateFramebuffer(dev, &(VkFramebufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1, .pAttachments = &rt.v, .width = L, .height = L, .layers = 1 },
        NULL, &fb));
   VkPipeline gp = tuberia_v(ssbo_graf_vert, sizeof(ssbo_graf_vert), 0, ssbo_graf_frag, sizeof(ssbo_graf_frag),
                             c.pl, rp);
   struct buf b = buffer(L * L * 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT);

   VkCommandBuffer cb = empezar();
   vkCmdBeginRenderPass(cb, &(VkRenderPassBeginInfo){ .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { L, L } }, .clearValueCount = 1,
        .pClearValues = &(VkClearValue){ .color = { .uint32 = { 0xdead, 0xdead, 0xdead, 0xdead } } } },
        VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gp);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c.pl, 0, 1, &c.ds, 1, (uint32_t[]){ 256 });
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndRenderPass(cb);
   copiar_a_buffer(cb, rt.i, b.b);
   terminar(cb);

   int malos = 0;
   char primero[128] = "";
   const uint32_t *px = b.p;
   for (uint32_t y = 0; y < L; y++)
      for (uint32_t x = 0; x < L; x++) {
         const uint32_t *p = px + (y * L + x) * 4;
         const uint32_t e[4] = { (x & 1) ? 10 * (y % 4 + 1) : y % 4 + 1, 1007 + x % 3, 3,
                                 ((x >> 1) & 1) ? 5 : 4 };
         if (memcmp(p, e, sizeof(e)))
            FALLO("(%u,%u)={%u,%u,%u,%u} quería {%u,%u,%u,%u}", x, y, p[0], p[1], p[2], p[3],
                  e[0], e[1], e[2], e[3]);
      }
   vkDestroyPipeline(dev, gp, NULL);
   vkDestroyFramebuffer(dev, fb, NULL);
   vkDestroyRenderPass(dev, rp, NULL);
   buffer_fin(&b);
   imagen_fin(&rt);
   conjunto_fin(&c);
   buffer_fin(&pos);
   buffer_fin(&cs[0]);
   buffer_fin(&cs[1]);
   buffer_fin(&dyn);
   return resultado("ssbo_graficos", malos, primero);
}

int
main(int argc, char **argv)
{
   iniciar(&(VkPhysicalDeviceFeatures){ .shaderStorageImageExtendedFormats = VK_TRUE,
                                        .shaderStorageImageReadWithoutFormat = VK_TRUE,
                                        .shaderStorageImageWriteWithoutFormat = VK_TRUE,
                                        .shaderUniformBufferArrayDynamicIndexing = VK_TRUE,
                                        .shaderSampledImageArrayDynamicIndexing = VK_TRUE,
                                        .shaderStorageBufferArrayDynamicIndexing = VK_TRUE,
                                        .shaderStorageImageArrayDynamicIndexing = VK_TRUE });
   if (!soporta(VK_FORMAT_R32_UINT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
      printf("sin imágenes de almacenamiento\n");
      return 1;
   }
#define SI(n) (argc < 2 || pedida(argc, argv, n))
   int fallos = 0;
   if (SI("escribe")) fallos += p_escribe(false);
   if (SI("mip")) fallos += p_escribe(true);
   if (SI("lee")) fallos += p_lee();
   if (SI("atomico")) fallos += p_atomico();
   if (SI("array")) fallos += p_array();
   if (SI("tex3d")) fallos += p_tex3d();
   if (SI("tamano")) fallos += p_tamano();
   if (SI("texel_buf")) fallos += p_texel_buf("texel_buf", img_buf, sizeof(img_buf));
   if (SI("texel_sin_fmt")) fallos += p_texel_buf("texel_sin_fmt", img_bufsf, sizeof(img_bufsf));
   if (SI("formatos")) fallos += p_formatos("formatos", img_fmt, sizeof(img_fmt));
   if (SI("sin_formato")) fallos += p_formatos("sin_formato", img_sinfmt, sizeof(img_sinfmt));
   if (SI("fragmento")) fallos += p_fragmento();
   if (SI("indices")) fallos += p_indices();
   if (SI("ssbo_graficos")) fallos += p_ssbo_graficos();
   printf(fallos ? "RESULTADO: %d fallos\n" : "RESULTADO: todo bien\n", fallos);
   acabar();
   return fallos ? 1 : 0;
}
