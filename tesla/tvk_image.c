/*
 * Imágenes y vistas. Disposición en memoria igual que el driver OpenGL nv50 (nv50_miptree.c):
 * - en mosaico: cada nivel con su tile_mode (alto del bloque según la altura), pitch alineado a 64 bytes;
 *   las capas de un array separadas por layer_stride (alineado a un bloque del nivel 0);
 * - lineal: un solo nivel y una capa, pitch alineado a 256 (sirve de render target y para la pantalla).
 * El tipo de memoria del hardware (kind) va en el BO: cada imagen solo admite los tipos Vulkan del suyo.
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

#include "util/u_atomic.h"

#include "util/format_srgb.h"
#include "util/u_math.h"
#include "vk_format.h"

#include "nv50/g80_defs.xml.h"
#include "nv50/g80_texture.xml.h"
#include "nv50/nv50_compute.xml.h"
#include "util/log.h"

static uint32_t
tvk_choose_tile_mode(uint32_t height)
{
   /* nv50_tex_choose_tile_dims: se compara con el doble de la altura */
   uint32_t ny = height * 2;
   if (ny > 64)
      return 0x40;
   if (ny > 32)
      return 0x30;
   if (ny > 16)
      return 0x20;
   if (ny > 8)
      return 0x10;
   return 0x00;
}

static void
tvk_image_layout(struct tvk_image *img)
{
   const uint32_t bpp = img->fmt->bpp;
   /* en bloques (comprimidos): la gráfica cuenta las filas de bloques al elegir el mosaico */
   uint32_t w = tvk_fmt_blocks(img->fmt, img->vk.extent.width) << img->ms_x;
   uint32_t h = tvk_fmt_blocks(img->fmt, img->vk.extent.height) << img->ms_y;

   if (img->linear) {
      img->level[0].offset = 0;
      img->level[0].pitch = align(w * bpp, 256);
      img->level[0].tile_mode = 0;
      /* la lectura anticipada de la gráfica puede pasarse del final: margen como en nv50 */
      img->size = (uint64_t)img->level[0].pitch * align(MAX2(h, 8), 8);
      img->layer_stride = img->size;
      return;
   }

   /* 3D: mosaico sin profundidad (cada rebanada es un 2D) y bloques de 32 filas como mucho, como
    * nv50_tex_choose_tile_dims para 3D; los niveles llevan todas sus rebanadas */
   const bool is_3d = img->vk.image_type == VK_IMAGE_TYPE_3D;
   uint32_t d = is_3d ? img->vk.extent.depth : 1;
   uint64_t total = 0;
   for (uint32_t l = 0; l < img->vk.mip_levels; l++) {
      struct tvk_image_level *lvl = &img->level[l];
      lvl->offset = total;
      lvl->tile_mode = tvk_choose_tile_mode(h);
      if (is_3d && lvl->tile_mode > 0x20)
         lvl->tile_mode = 0x20;
      lvl->pitch = align(w * bpp, TVK_TILE_W(lvl->tile_mode));
      total += (uint64_t)lvl->pitch * align(h, TVK_TILE_H(lvl->tile_mode)) * d;
      w = tvk_fmt_blocks(img->fmt, u_minify(img->vk.extent.width, l + 1));
      h = tvk_fmt_blocks(img->fmt, u_minify(img->vk.extent.height, l + 1));
      d = u_minify(d, 1);
   }
   if (img->vk.array_layers > 1) {
      uint32_t tm = img->level[0].tile_mode;
      img->layer_stride = align64(total, TVK_TILE_W(tm) * TVK_TILE_H(tm) * TVK_TILE_D(tm));
      /* La TIC calcula el paso entre capas 2D a partir de los mipmaps.
       * Redondearlo al ancho de fila rompe el muestreo de STORAGE|SAMPLED
       * (p.ej. RGBA8 64x64 con 7 niveles: 24576 bytes, no 32768).
       * Para 2D, tvk_storage_info y tvk_array_coords corrigen el resto. */
      if (img->vk.image_type == VK_IMAGE_TYPE_1D && (img->vk.usage & VK_IMAGE_USAGE_STORAGE_BIT)) {
         uint64_t fila = (uint64_t)img->level[0].pitch * TVK_TILE_H(tm);
         img->layer_stride = DIV_ROUND_UP(img->layer_stride, fila) * fila;
      }
      img->size = img->layer_stride * img->vk.array_layers;
   } else {
      img->layer_stride = total;
      img->size = total;
   }
}

/* BC6H/BC7 emulados: la sombra con los bloques originales, después de todo lo demás */
static void
tvk_sombra_layout(struct tvk_image *img)
{
   if (!(img->fmt->flags & TVK_FMT_EMUL))
      return;
   const bool is_3d = img->vk.image_type == VK_IMAGE_TYPE_3D;
   uint64_t t = 0;
   for (uint32_t l = 0; l < img->vk.mip_levels; l++) {
      img->sombra_nivel[l] = t;
      t += (uint64_t)DIV_ROUND_UP(u_minify(img->vk.extent.width, l), 4) *
           DIV_ROUND_UP(u_minify(img->vk.extent.height, l), 4) * 16 *
           (is_3d ? u_minify(img->vk.extent.depth, l) : 1);
   }
   img->sombra = align64(img->size, 256);
   img->sombra_capa = align64(t, 256);
   img->size = img->sombra + img->sombra_capa * (is_3d ? 1 : img->vk.array_layers);
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_CreateImage(VkDevice device, const VkImageCreateInfo *pCreateInfo,
                const VkAllocationCallbacks *pAllocator, VkImage *pImage)
{
   VK_FROM_HANDLE(tvk_device, dev, device);

   const struct tvk_format *fmt = tvk_format(pCreateInfo->format);
   if (!fmt || pCreateInfo->mipLevels > TVK_MAX_MIP ||
       (pCreateInfo->samples != VK_SAMPLE_COUNT_1_BIT &&
        (pCreateInfo->samples != VK_SAMPLE_COUNT_4_BIT || pCreateInfo->mipLevels > 1 ||
         pCreateInfo->imageType != VK_IMAGE_TYPE_2D || pCreateInfo->tiling != VK_IMAGE_TILING_OPTIMAL)))
      return vk_error(dev, VK_ERROR_FORMAT_NOT_SUPPORTED);

   struct tvk_image *img = vk_image_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*img));
   if (!img)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   img->fmt = fmt;
   img->linear = pCreateInfo->tiling == VK_IMAGE_TILING_LINEAR || !fmt->kind;
   if (img->linear && (img->vk.mip_levels > 1 || img->vk.array_layers > 1 ||
                       img->vk.image_type != VK_IMAGE_TYPE_2D)) {
      vk_image_destroy(&dev->vk, pAllocator, &img->vk);
      return vk_error(dev, VK_ERROR_FORMAT_NOT_SUPPORTED);
   }
   img->kind = img->linear ? 0 : fmt->kind;
   if (pCreateInfo->samples == VK_SAMPLE_COUNT_4_BIT) {
      /* cada píxel son 2x2 muestras en la superficie (nv50_miptree_init_ms_mode) */
      img->ms_x = img->ms_y = 1;
      img->ms_mode = 2;   /* NV50_3D_MULTISAMPLE_MODE_MS4 */
      img->kind = tvk_ms_kind(fmt);
   }
   tvk_image_layout(img);
   tvk_sombra_layout(img);

   *pImage = tvk_image_to_handle(img);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
tvk_DestroyImage(VkDevice device, VkImage _image, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_image, img, _image);
   if (img)
      vk_image_destroy(&dev->vk, pAllocator, &img->vk);
}

static void
tvk_image_memory_requirements(struct tvk_device *dev, const struct tvk_image *img,
                              VkMemoryRequirements2 *reqs)
{
   struct tvk_physical_device *pdev = tvk_device_physical(dev);

   /* 64 KiB: las páginas grandes de la VM de Tesla; en mosaico el kind va por página */
   reqs->memoryRequirements = (VkMemoryRequirements) {
      .size = align64(img->size, 0x10000),
      .alignment = 0x10000,
      .memoryTypeBits = tvk_memory_type_bits(pdev, img->kind),
   };
   vk_foreach_struct(stype, ext, reqs->pNext) {
      switch (stype) {
      case VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS: {
         VkMemoryDedicatedRequirements *d = (void *)ext;
         d->prefersDedicatedAllocation = false;
         d->requiresDedicatedAllocation = false;
         break;
      }
      default:
         vk_debug_ignored_stype(stype);
         break;
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetImageMemoryRequirements2(VkDevice device, const VkImageMemoryRequirementsInfo2 *pInfo,
                                VkMemoryRequirements2 *pMemoryRequirements)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_image, img, pInfo->image);
   tvk_image_memory_requirements(dev, img, pMemoryRequirements);
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetDeviceImageMemoryRequirements(VkDevice device, const VkDeviceImageMemoryRequirements *pInfo,
                                     VkMemoryRequirements2 *pMemoryRequirements)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VkImage handle;
   if (tvk_CreateImage(device, pInfo->pCreateInfo, NULL, &handle) != VK_SUCCESS) {
      pMemoryRequirements->memoryRequirements = (VkMemoryRequirements) { 0 };
      return;
   }
   VK_FROM_HANDLE(tvk_image, img, handle);
   tvk_image_memory_requirements(dev, img, pMemoryRequirements);
   tvk_DestroyImage(device, handle, NULL);
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetImageSparseMemoryRequirements2(VkDevice device, const VkImageSparseMemoryRequirementsInfo2 *pInfo,
                                      uint32_t *pCount, VkSparseImageMemoryRequirements2 *pReqs)
{
   *pCount = 0;
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetDeviceImageSparseMemoryRequirements(VkDevice device, const VkDeviceImageMemoryRequirements *pInfo,
                                           uint32_t *pCount, VkSparseImageMemoryRequirements2 *pReqs)
{
   *pCount = 0;
}

static void
tvk_image_subresource_layout(const struct tvk_image *img, const VkImageSubresource2KHR *sub,
                             VkSubresourceLayout2KHR *layout)
{
   const VkImageSubresource *s = &sub->imageSubresource;
   const struct tvk_image_level *lvl = &img->level[s->mipLevel];
   uint32_t h = tvk_fmt_blocks(img->fmt, u_minify(img->vk.extent.height, s->mipLevel));

   layout->subresourceLayout = (VkSubresourceLayout) {
      .offset = img->layer_stride * s->arrayLayer + lvl->offset,   /* 3D: arrayLayer es 0 */
      .size = (uint64_t)lvl->pitch * (img->linear ? h : align(h, TVK_TILE_H(lvl->tile_mode))),
      .rowPitch = lvl->pitch,
      .arrayPitch = img->layer_stride,
      .depthPitch = tvk_image_layer_size(img, s->mipLevel),
   };
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetImageSubresourceLayout2KHR(VkDevice device, VkImage image,
                                  const VkImageSubresource2KHR *pSubresource,
                                  VkSubresourceLayout2KHR *pLayout)
{
   VK_FROM_HANDLE(tvk_image, img, image);
   tvk_image_subresource_layout(img, pSubresource, pLayout);
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetDeviceImageSubresourceLayoutKHR(VkDevice device, const VkDeviceImageSubresourceInfoKHR *pInfo,
                                       VkSubresourceLayout2KHR *pLayout)
{
   VkImage handle;
   if (tvk_CreateImage(device, pInfo->pCreateInfo, NULL, &handle) != VK_SUCCESS) {
      pLayout->subresourceLayout = (VkSubresourceLayout) { 0 };
      return;
   }
   VK_FROM_HANDLE(tvk_image, img, handle);
   tvk_image_subresource_layout(img, pInfo->pSubresource, pLayout);
   tvk_DestroyImage(device, handle, NULL);
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_BindImageMemory2(VkDevice device, uint32_t bindInfoCount, const VkBindImageMemoryInfo *pBindInfos)
{
   for (uint32_t i = 0; i < bindInfoCount; i++) {
      VK_FROM_HANDLE(tvk_device_memory, mem, pBindInfos[i].memory);
      VK_FROM_HANDLE(tvk_image, img, pBindInfos[i].image);

      img->mem = mem;
      img->addr = mem->bo.offset + pBindInfos[i].memoryOffset;

      const VkBindMemoryStatusKHR *status =
         vk_find_struct_const(pBindInfos[i].pNext, BIND_MEMORY_STATUS_KHR);
      if (status && status->pResult)
         *status->pResult = VK_SUCCESS;
   }
   return VK_SUCCESS;
}

/* ---- Tablas de texturas y samplers ---- */

/* Reserva una entrada (la 0 no se usa: es «ninguna») y escribe sus 8 palabras por la BAR */
uint16_t
tvk_txc_alloc(struct tvk_device *dev, bool tsc, const uint32_t words[8])
{
   BITSET_WORD *used = tsc ? dev->tsc_used : dev->tic_used;
   uint16_t id = 0;
   simple_mtx_lock(&dev->txc_lock);
   for (uint32_t i = 1; i < TVK_TIC_COUNT; i++) {
      if (!BITSET_TEST(used, i)) {
         BITSET_SET(used, i);
         id = i;
         break;
      }
   }
   simple_mtx_unlock(&dev->txc_lock);
   if (id) {
      uint32_t *dst = (uint32_t *)((char *)dev->txc.map + (tsc ? TVK_TSC_OFFSET : 0) + id * 32);
      memcpy(dst, words, 32);
      __sync_synchronize();
   }
   return id;
}

void
tvk_txc_free(struct tvk_device *dev, bool tsc, uint16_t id)
{
   if (!id)
      return;
   simple_mtx_lock(&dev->txc_lock);
   BITSET_CLEAR(tsc ? dev->tsc_used : dev->tic_used, id);
   simple_mtx_unlock(&dev->txc_lock);
}

/* Fuente de un componente según el swizzle de la vista (sobre las fuentes del formato) */
static uint32_t
tvk_tic_source(uint32_t fmt_tic, VkComponentSwizzle sw, unsigned identity)
{
   static const unsigned shift[4] = {
      G80_TIC_0_X_SOURCE__SHIFT, G80_TIC_0_Y_SOURCE__SHIFT,
      G80_TIC_0_Z_SOURCE__SHIFT, G80_TIC_0_W_SOURCE__SHIFT,
   };
   switch (sw) {
   case VK_COMPONENT_SWIZZLE_ZERO: return G80_TIC_SOURCE_ZERO;
   case VK_COMPONENT_SWIZZLE_ONE: {
      /* los enteros quieren el 1 entero (en los de profundidad el tipo de R puede ser UINT, el de G no) */
      const uint32_t r = (fmt_tic & G80_TIC_0_R_DATA_TYPE__MASK) >> G80_TIC_0_R_DATA_TYPE__SHIFT;
      const uint32_t g = (fmt_tic & G80_TIC_0_G_DATA_TYPE__MASK) >> G80_TIC_0_G_DATA_TYPE__SHIFT;
      const bool entero = (r == G80_TIC_TYPE_UINT || r == G80_TIC_TYPE_SINT) && g == r;
      return entero ? G80_TIC_SOURCE_ONE_INT : G80_TIC_SOURCE_ONE_FLOAT;
   }
   case VK_COMPONENT_SWIZZLE_R: return (fmt_tic >> shift[0]) & 7;
   case VK_COMPONENT_SWIZZLE_G: return (fmt_tic >> shift[1]) & 7;
   case VK_COMPONENT_SWIZZLE_B: return (fmt_tic >> shift[2]) & 7;
   case VK_COMPONENT_SWIZZLE_A: return (fmt_tic >> shift[3]) & 7;
   default: return (fmt_tic >> shift[identity]) & 7;
   }
}

/* Entrada TIC de una vista (nv50_create_texture_view) */
static void
tvk_view_tic(const struct tvk_image_view *view, uint32_t tic[8])
{
   const struct tvk_image *img = tvk_view_image(view);
   const struct tvk_format *fmt = tvk_format(view->vk.format);
   const uint32_t src_mask = 0x7ffc0000;   /* fuentes X/Y/Z/W */
   const uint32_t ftic = (fmt->flags & TVK_FMT_STENCIL) && view->vk.aspects == VK_IMAGE_ASPECT_STENCIL_BIT
                            ? tvk_tic_estarcido : fmt->tic;

   tic[0] = (ftic & ~src_mask) |
            (tvk_tic_source(ftic, view->vk.swizzle.r, 0) << G80_TIC_0_X_SOURCE__SHIFT) |
            (tvk_tic_source(ftic, view->vk.swizzle.g, 1) << G80_TIC_0_Y_SOURCE__SHIFT) |
            (tvk_tic_source(ftic, view->vk.swizzle.b, 2) << G80_TIC_0_Z_SOURCE__SHIFT) |
            (tvk_tic_source(ftic, view->vk.swizzle.a, 3) << G80_TIC_0_W_SOURCE__SHIFT);

   uint64_t addr = img->addr + img->layer_stride * view->vk.base_array_layer;
   tic[2] = 0x00001000 | G80_TIC_2_BORDER_SOURCE_COLOR | G80_TIC_2_NORMALIZED_COORDS;
   if (fmt->flags & TVK_FMT_SRGB)
      tic[2] |= G80_TIC_2_SRGB_CONVERSION;

   if (img->linear) {
      tic[1] = addr;
      tic[2] |= G80_TIC_2_LAYOUT_PITCH | G80_TIC_2_TEXTURE_TYPE_TWO_D_NO_MIPMAP | (addr >> 32);
      tic[3] = img->level[0].pitch;
      tic[4] = img->vk.extent.width;
      tic[5] = (1 << 16) | img->vk.extent.height;
      tic[6] = tic[7] = 0;
      return;
   }

   const uint32_t tm = img->level[0].tile_mode;
   uint32_t depth = view->vk.layer_count, type;
   switch (view->vk.view_type) {
   case VK_IMAGE_VIEW_TYPE_1D:         type = G80_TIC_2_TEXTURE_TYPE_ONE_D; depth = 1; break;
   case VK_IMAGE_VIEW_TYPE_1D_ARRAY:   type = G80_TIC_2_TEXTURE_TYPE_ONE_D_ARRAY; break;
   case VK_IMAGE_VIEW_TYPE_2D:
      type = img->ms_x ? G80_TIC_2_TEXTURE_TYPE_TWO_D_NO_MIPMAP : G80_TIC_2_TEXTURE_TYPE_TWO_D;
      depth = 1;
      break;
   case VK_IMAGE_VIEW_TYPE_2D_ARRAY:   type = G80_TIC_2_TEXTURE_TYPE_TWO_D_ARRAY; break;
   case VK_IMAGE_VIEW_TYPE_CUBE:       type = G80_TIC_2_TEXTURE_TYPE_CUBEMAP; depth = 1; break;
   case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY: type = G80_TIC_2_TEXTURE_TYPE_CUBE_ARRAY; depth /= 6; break;
   case VK_IMAGE_VIEW_TYPE_3D:
      type = G80_TIC_2_TEXTURE_TYPE_THREE_D;
      depth = img->vk.extent.depth;
      addr = img->addr;
      break;
   default:                            type = G80_TIC_2_TEXTURE_TYPE_TWO_D; depth = 1; break;
   }
   tic[1] = addr;
   tic[2] |= ((addr >> 32) & 0xff) | ((tm & 0x0f0) << (22 - 4)) | ((tm & 0xf00) << (25 - 8));
   tic[2] |= type;
   tic[3] = 0x00300000;
   /* con muestras, la textura es la superficie entera (texelFetch suma la posición de la muestra) */
   tic[4] = (1u << 31) | (img->vk.extent.width << img->ms_x);
   tic[5] = ((img->vk.extent.height << img->ms_y) & 0xffff) | (depth << 16) |
            ((img->vk.mip_levels - 1) << G80_TIC_5_MAP_MIP_LEVEL__SHIFT);
   tic[6] = 0x03000000;
   uint32_t first = view->vk.base_mip_level, last = first + view->vk.level_count - 1;
   tic[7] = (last << 4) | first;
}

/* Color de borde de una vista: para cada salida RGBA, de dónde sale (0 cero, 1 uno, 2..5 el componente R..A del
 * borde) tras el swizzle de la vista, con 0/1 en los componentes que el formato no tiene (como st_translate_color +
 * util_format_apply_color_swizzle del GL de nv50, PIPE_QUIRK_TEXTURE_BORDER_COLOR_SWIZZLE_NV50). 0 si queda como el
 * borde tal cual. Visto en el hardware: sin gather da el borde XYZW sin reordenar (solo aplica las fuentes ZERO/ONE
 * de la TIC); el gather da siempre borde.x; en texturas enteras el componente del borde sale 0 (ni en crudo ni como
 * float: sin arreglo). */
static uint16_t
tvk_borde_clave(const struct tvk_image_view *view)
{
   const bool estarcido = view->vk.aspects == VK_IMAGE_ASPECT_STENCIL_BIT;
   const enum pipe_format pf = vk_format_to_pipe_format(view->vk.format);
   const struct util_format_description *desc = util_format_description(pf);
   bool tiene[4];
   for (unsigned c = 0; c < 4; c++)
      tiene[c] = estarcido ? c == 0 : desc && desc->swizzle[c] <= PIPE_SWIZZLE_W;
   const VkComponentSwizzle sw[4] = { view->vk.swizzle.r, view->vk.swizzle.g, view->vk.swizzle.b,
                                      view->vk.swizzle.a };
   uint16_t clave = 0;
   bool tal_cual = true;
   for (unsigned i = 0; i < 4; i++) {
      unsigned sel;
      switch (sw[i]) {
      case VK_COMPONENT_SWIZZLE_ZERO: sel = 0; break;
      case VK_COMPONENT_SWIZZLE_ONE: sel = 1; break;
      case VK_COMPONENT_SWIZZLE_R: case VK_COMPONENT_SWIZZLE_G:
      case VK_COMPONENT_SWIZZLE_B: case VK_COMPONENT_SWIZZLE_A: {
         const unsigned c = sw[i] - VK_COMPONENT_SWIZZLE_R;
         sel = tiene[c] ? 2 + c : c == 3 ? 1 : 0;
         break;
      }
      default:
         sel = tiene[i] ? 2 + i : i == 3 ? 1 : 0;
         break;
      }
      tal_cual &= sel == 2 + i;
      clave |= sel << (3 * i);
   }
   return tal_cual ? 0 : clave;
}

/* textureGather de un componente: la TIC lleva su fuente en X, así que el borde también */
uint16_t
tvk_borde_gather(uint16_t clave, unsigned comp)
{
   if (!comp)
      return clave;
   if (!clave)
      clave = (2 << 0) | (3 << 3) | (4 << 6) | (5 << 9);   /* tal cual */
   const unsigned sel = (clave >> (3 * comp)) & 7;
   return (clave & ~7u) | sel;
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_CreateImageView(VkDevice device, const VkImageViewCreateInfo *pCreateInfo,
                    const VkAllocationCallbacks *pAllocator, VkImageView *pView)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   struct tvk_image_view *view =
      vk_image_view_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*view));
   if (!view)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   const struct tvk_format *fmt = tvk_format(view->vk.format);
   /* almacenamiento también: en los shaders gráficos imageLoad se lee como texelFetch */
   if ((view->vk.usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                          VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)) && fmt &&
       (fmt->flags & TVK_FMT_TEX)) {
      uint32_t tic[8];
      tvk_view_tic(view, tic);
      view->tic = tvk_txc_alloc(dev, false, tic);
      view->borde_clave = tvk_borde_clave(view);
      if (!view->tic) {
         vk_image_view_destroy(&dev->vk, pAllocator, &view->vk);
         return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY, "tabla de texturas llena");
      }
   }
   *pView = tvk_image_view_to_handle(view);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
tvk_DestroyImageView(VkDevice device, VkImageView _view, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_image_view, view, _view);
   if (!view)
      return;
   tvk_txc_free(dev, false, view->tic);
   for (unsigned c = 0; c < 3; c++)
      tvk_txc_free(dev, false, view->tic_comp[c]);
   tvk_txc_free(dev, false, view->tic_unnorm);
   vk_image_view_destroy(&dev->vk, pAllocator, &view->vk);
}

/* textureGather devuelve la fuente X de la TIC (el emisor nv50 no codifica el componente): para el verde,
 * azul o alfa se usa otra TIC de la vista con esa fuente en X. Se crea la primera vez que hace falta. */
uint16_t
tvk_view_gather_tic(struct tvk_device *dev, struct tvk_image_view *view, unsigned comp)
{
   if (comp == 0 || comp > 3)
      return view->tic;
   uint16_t id = p_atomic_read(&view->tic_comp[comp - 1]);
   if (id)
      return id;
   static const unsigned shift[4] = {
      G80_TIC_0_X_SOURCE__SHIFT, G80_TIC_0_Y_SOURCE__SHIFT,
      G80_TIC_0_Z_SOURCE__SHIFT, G80_TIC_0_W_SOURCE__SHIFT,
   };
   uint32_t tic[8];
   tvk_view_tic(view, tic);
   const uint32_t src = (tic[0] >> shift[comp]) & 7;
   tic[0] = (tic[0] & ~(7u << shift[0])) | (src << shift[0]);
   id = tvk_txc_alloc(dev, false, tic);
   if (!id)
      return view->tic;
   uint16_t prev = p_atomic_cmpxchg(&view->tic_comp[comp - 1], 0, id);
   if (prev) {   /* otro hilo llegó antes */
      tvk_txc_free(dev, false, id);
      return prev;
   }
   return id;
}

/* Coordenadas no normalizadas: en Tesla van en la TIC (G80_TIC_2_NORMALIZED_COORDS), no en el sampler (el bit de
 * la TSC es de Kepler), así que con un sampler unnormalizedCoordinates se usa otra TIC de la vista sin él */
uint16_t
tvk_view_unnorm_tic(struct tvk_device *dev, struct tvk_image_view *view)
{
   uint16_t id = p_atomic_read(&view->tic_unnorm);
   if (id)
      return id;
   uint32_t tic[8];
   tvk_view_tic(view, tic);
   tic[2] &= ~G80_TIC_2_NORMALIZED_COORDS;
   /* como las RECT de GL: 2D sin mipmaps, con la dirección, el tamaño y el mosaico del nivel de la vista (Vulkan
    * solo permite vistas 1D/2D de un nivel y una capa con estos samplers) */
   const struct tvk_image *img = tvk_view_image(view);
   if (!img->linear && (view->vk.view_type == VK_IMAGE_VIEW_TYPE_1D || view->vk.view_type == VK_IMAGE_VIEW_TYPE_2D)) {
      const uint32_t lv = view->vk.base_mip_level;
      const uint32_t tm0 = img->level[0].tile_mode, tm = img->level[lv].tile_mode;
      const uint64_t addr = tvk_image_addr(img, lv, view->vk.base_array_layer);
      tic[1] = addr;
      tic[2] &= ~(G80_TIC_2_TEXTURE_TYPE__MASK | 0xff | ((tm0 & 0x0f0) << (22 - 4)) | ((tm0 & 0xf00) << (25 - 8)));
      tic[2] |= G80_TIC_2_TEXTURE_TYPE_TWO_D_NO_MIPMAP | ((addr >> 32) & 0xff) | ((tm & 0x0f0) << (22 - 4)) |
                ((tm & 0xf00) << (25 - 8));
      tic[4] = (1u << 31) | u_minify(img->vk.extent.width, lv);
      tic[5] = (u_minify(img->vk.extent.height, lv) & 0xffff) | (1 << 16);
      tic[7] = 0;
   }
   id = tvk_txc_alloc(dev, false, tic);
   if (!id)
      return view->tic;
   uint16_t prev = p_atomic_cmpxchg(&view->tic_unnorm, 0, id);
   if (prev) {
      tvk_txc_free(dev, false, id);
      return prev;
   }
   return id;
}

/* ---- Samplers (nv50_sampler_state_create) ---- */

static uint32_t
tvk_wrap(VkSamplerAddressMode m)
{
   switch (m) {
   case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT: return G80_TSC_WRAP_MIRROR;
   case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE: return G80_TSC_WRAP_CLAMP_TO_EDGE;
   case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER: return G80_TSC_WRAP_BORDER;
   case VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE: return G80_TSC_WRAP_MIRROR_ONCE_CLAMP_TO_EDGE;
   default: return G80_TSC_WRAP_WRAP;
   }
}

/* Para las unidades de textura sin sampler (texel buffers, texelFetch): el hardware quiere uno válido */
uint16_t
tvk_default_tsc(struct tvk_device *dev)
{
   const uint32_t w = tvk_wrap(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
   uint32_t tsc[8] = {
      0x00026000 | (w << 0) | (w << 3) | (w << 6),
      G80_TSC_1_MAG_FILTER_NEAREST | G80_TSC_1_MIN_FILTER_NEAREST | G80_TSC_1_MIP_FILTER_NEAREST,
      0, 0, 0, 0, 0, 0,
   };
   return tvk_txc_alloc(dev, true, tsc);
}

/* Color de borde en la TSC: bytes sRGB (palabras 2 y 3) y los 4 valores crudos (float o entero) */
static void
tvk_tsc_borde(uint32_t tsc[8], const uint32_t bc[4])
{
   float f[4];
   memcpy(f, bc, sizeof(f));
   tsc[2] = (tsc[2] & 0x00ffffff) | (uint32_t)util_format_linear_float_to_srgb_8unorm(f[0]) << 24;
   tsc[3] = ((uint32_t)util_format_linear_float_to_srgb_8unorm(f[1]) << 12) |
            ((uint32_t)util_format_linear_float_to_srgb_8unorm(f[2]) << 20);
   for (unsigned i = 0; i < 4; i++)
      tsc[4 + i] = bc[i];
}

/* TSC del sampler de la entrada tsc con el borde recolocado según la clave de la vista (tvk_borde_clave) */
uint16_t
tvk_sampler_tsc_borde(struct tvk_device *dev, uint16_t tsc, uint16_t clave)
{
   if (!clave || !tsc)
      return tsc;
   uint16_t id = tsc;
   simple_mtx_lock(&dev->txc_lock);
   struct tvk_sampler *smp = dev->tsc_smp[tsc];
   if (smp && smp->borde) {
      unsigned i;
      for (i = 0; i < smp->nvar && smp->var[i].clave != clave; i++)
         ;
      if (i < smp->nvar) {
         id = smp->var[i].tsc;
      } else if (smp->nvar < ARRAY_SIZE(smp->var)) {
         const uint32_t *bc = smp->vk.border_color_value.uint32;
         uint32_t b[4], w[8];
         for (unsigned c = 0; c < 4; c++) {
            const unsigned sel = (clave >> (3 * c)) & 7;
            /* los unos y ceros los pone la TIC (ONE_INT/ONE_FLOAT): aquí da igual el valor */
            b[c] = sel == 0 ? 0 : sel == 1 ? 0x3f800000 : bc[sel - 2];
         }

         memcpy(w, smp->words, sizeof(w));
         tvk_tsc_borde(w, b);
         simple_mtx_unlock(&dev->txc_lock);
         uint16_t n = tvk_txc_alloc(dev, true, w);
         simple_mtx_lock(&dev->txc_lock);
         if (n && dev->tsc_smp[tsc] == smp && smp->nvar < ARRAY_SIZE(smp->var)) {
            smp->var[smp->nvar].clave = clave;
            smp->var[smp->nvar++].tsc = n;
            id = n;
         } else if (n) {
            simple_mtx_unlock(&dev->txc_lock);
            tvk_txc_free(dev, true, n);
            return tsc;
         }
      }
   }
   simple_mtx_unlock(&dev->txc_lock);
   return id;
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_CreateSampler(VkDevice device, const VkSamplerCreateInfo *pCreateInfo,
                  const VkAllocationCallbacks *pAllocator, VkSampler *pSampler)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   struct tvk_sampler *smp = vk_sampler_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*smp));
   if (!smp)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   const VkSamplerCreateInfo *ci = pCreateInfo;
   uint32_t tsc[8] = { 0 };
   tsc[0] = 0x00026000 | (tvk_wrap(ci->addressModeU) << 0) | (tvk_wrap(ci->addressModeV) << 3) |
            (tvk_wrap(ci->addressModeW) << 6);
   tsc[1] = (ci->magFilter == VK_FILTER_LINEAR ? G80_TSC_1_MAG_FILTER_LINEAR
                                               : G80_TSC_1_MAG_FILTER_NEAREST) |
            (ci->minFilter == VK_FILTER_LINEAR ? G80_TSC_1_MIN_FILTER_LINEAR
                                               : G80_TSC_1_MIN_FILTER_NEAREST) |
            (ci->mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR ? G80_TSC_1_MIP_FILTER_LINEAR
                                                             : G80_TSC_1_MIP_FILTER_NEAREST);
   if (ci->anisotropyEnable) {
      float a = ci->maxAnisotropy;
      if (a >= 16)
         tsc[0] |= 7 << 20;
      else if (a >= 12)
         tsc[0] |= 6 << 20;
      else
         tsc[0] |= ((uint32_t)a >> 1) << 20;
   }
   if (ci->compareEnable)
      tsc[0] |= (1 << 9) | ((ci->compareOp & 7) << 10);

   float bias = CLAMP(ci->mipLodBias, -16.0f, 15.0f);
   tsc[1] |= ((int)(bias * 256.0f) & 0x1fff) << 12;
   float minl = CLAMP(ci->minLod, 0.0f, 15.0f), maxl = CLAMP(ci->maxLod, 0.0f, 15.0f);
   tsc[2] = (((int)(maxl * 256.0f) & 0xfff) << 12) | ((int)(minl * 256.0f) & 0xfff);

   tvk_tsc_borde(tsc, smp->vk.border_color_value.uint32);
   memcpy(smp->words, tsc, sizeof(tsc));
   smp->cmp = ci->compareEnable ? ci->compareOp : VK_COMPARE_OP_ALWAYS;
   smp->borde = ci->addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                ci->addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                ci->addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;

   smp->tsc = tvk_txc_alloc(dev, true, tsc);
   if (!smp->tsc) {
      vk_sampler_destroy(&dev->vk, pAllocator, &smp->vk);
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY, "tabla de samplers llena");
   }
   simple_mtx_lock(&dev->txc_lock);
   dev->tsc_smp[smp->tsc] = smp;
   if (ci->unnormalizedCoordinates)
      BITSET_SET(dev->tsc_unnorm, smp->tsc);
   else
      BITSET_CLEAR(dev->tsc_unnorm, smp->tsc);
   simple_mtx_unlock(&dev->txc_lock);
   *pSampler = tvk_sampler_to_handle(smp);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
tvk_DestroySampler(VkDevice device, VkSampler sampler, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_sampler, smp, sampler);
   if (!smp)
      return;
   simple_mtx_lock(&dev->txc_lock);
   dev->tsc_smp[smp->tsc] = NULL;
   simple_mtx_unlock(&dev->txc_lock);
   tvk_txc_free(dev, true, smp->tsc);
   for (unsigned i = 0; i < smp->nvar; i++)
      tvk_txc_free(dev, true, smp->var[i].tsc);
   vk_sampler_destroy(&dev->vk, pAllocator, &smp->vk);
}

/* Imagen o texel buffer de almacenamiento en una ranura g[] del cálculo (como nv50_compute_validate_surfaces):
 * GLOBAL(i) = dirección, paso de una fila de bloques, límite (filas, bytes por fila) y modo de mosaico;
 * info = lo que lee el codegen de AUX (tamaño, bytes por texel, filas entre capas, desplazamientos del mosaico) */
void
tvk_storage_info(const struct tvk_descriptor *d, uint32_t g[5], uint32_t info[12])
{
   memset(info, 0, 12 * sizeof(uint32_t));
   if (!d->view) {
      /* texel buffer: memoria lineal, coordenada = desplazamiento en bytes */
      g[0] = d->addr >> 32;
      g[1] = d->addr;
      g[2] = 0;
      g[3] = align(MAX2(d->range, 1), 256) - 1;
      g[4] = NV50_COMPUTE_GLOBAL_MODE_LINEAR;
      info[0] = d->bpp ? d->range / d->bpp : 0;
      info[3] = d->bpp;
      info[TVK_SU_INFO_FORMAT / 4] = d->pformat;
      return;
   }

   const struct tvk_image_view *view = d->view;
   const struct tvk_image *img = tvk_view_image(view);
   const uint32_t level = view->vk.base_mip_level;
   const struct tvk_image_level *lvl = &img->level[level];
   const bool is_3d = img->vk.image_type == VK_IMAGE_TYPE_3D;
   const uint32_t w = u_minify(img->vk.extent.width, level);
   const uint32_t h = u_minify(img->vk.extent.height, level);
   const uint32_t th = img->linear ? 1 : TVK_TILE_H(lvl->tile_mode);
   uint32_t pitch = lvl->pitch;
   uint32_t depth, rows_layer, extra_rows = 0;

   if (is_3d) {
      /* rebanadas seguidas (mosaico sin profundidad): como un array de rebanadas de un bloque de alto */
      depth = u_minify(img->vk.extent.depth, level);
      rows_layer = align(h, th);
   } else {
      depth = view->vk.layer_count;
      /* NV50 suma z * STRIDE_Y con aritmética de 16 bits. En los mipmaps
       * pequeños de un array profundo, conservar el pitch de la TIC puede
       * desbordar Y (64x64 RGBA8, mip 2: 171 * 384 = 65664).
       * Si cada capa sólo ocupa una fila de mosaicos, se puede ensanchar
       * esa fila hasta el paso EXACTO de la capa sin cambiar ni un texel.
       * Sólo cambia la vista GLOBAL de cálculo, no el layout ni la TIC.
       * La coordenada X es en bytes y también tiene 16 bits. */
      if (depth > 1 && !img->linear && img->vk.image_type == VK_IMAGE_TYPE_2D &&
          !img->ms_x && !img->ms_y && h <= th &&
          img->layer_stride % (64u * th) == 0 &&
          img->layer_stride / th >= pitch && img->layer_stride / th <= 0x10000 &&
          (uint64_t)depth * th <= 0x10000)
         pitch = img->layer_stride / th;
      rows_layer = img->layer_stride / pitch;
      const uint64_t row = (uint64_t)pitch * th;
      const uint64_t rem = img->layer_stride % row;
      if (depth > 1 && rem && img->vk.image_type == VK_IMAGE_TYPE_2D) {
         /* En imágenes 2D en array (también cubos) se pueden usar las
          * palabras de mosaico Z del codegen 3D para el paso horizontal.
          * Un resto es un número entero de bloques de 64 x th bytes. */
         const uint32_t bpp = vk_format_get_blocksize(view->vk.view_format);
         assert(rem % (64u * th) == 0);
         info[10] = pitch / bpp;
         info[11] = rem / (th * bpp);
         rows_layer = (img->layer_stride / row) * th;
         extra_rows = DIV_ROUND_UP(rem * (depth - 1), row) * th;
      }
   }
   const uint64_t addr = tvk_image_addr(img, level, is_3d ? 0 : view->vk.base_array_layer);
   const uint32_t rows = MIN2((uint64_t)rows_layer * (depth - 1) + extra_rows + align(h, th), 0x10000);

   g[0] = addr >> 32;
   g[1] = addr;
   if (img->linear) {
      g[2] = lvl->pitch;
      g[3] = align(lvl->pitch * h, 0x100) - 1;
      g[4] = NV50_COMPUTE_GLOBAL_MODE_LINEAR;
   } else {
      g[2] = pitch * th;
      g[3] = ((rows - 1) << 16) | (pitch - 1);
      g[4] = (lvl->tile_mode & 0xff) << 4;
   }

   info[0] = w;
   info[1] = view->vk.view_type == VK_IMAGE_VIEW_TYPE_1D ||
             view->vk.view_type == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? 1 : h;
   info[2] = depth;
   info[3] = vk_format_get_blocksize(view->vk.view_format);
   info[4] = rows_layer;
   info[TVK_SU_INFO_FORMAT / 4] = vk_format_to_pipe_format(view->vk.view_format);
   info[8] = 6;
   info[9] = img->linear ? 0 : ((lvl->tile_mode >> 4) & 0xf) + 2;
}
