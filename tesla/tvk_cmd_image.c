/*
 * Copias con imágenes por M2MF, que sabe leer y escribir memoria en mosaico (como nv50_m2mf_transfer_rect).
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"
#include "util/log.h"

#include "util/u_math.h"
#include "vk_format.h"

/* Un lado de la copia: lineal (pitch) o en mosaico (tile_mode + tamaño del nivel) */
struct tvk_rect {
   uint64_t base;       /* dirección: en mosaico, el nivel/capa; en lineal, la del píxel (x, y) */
   uint32_t pitch;      /* solo lineal */
   bool tiled;
   uint32_t tile_mode;
   uint32_t width;      /* en píxeles, solo en mosaico */
   uint32_t height;
   uint32_t x, y;       /* solo en mosaico */
};

/* M2MF queda en lineal al terminar: es lo que espera tvk_cmd_m2mf_copy */
static void
tvk_m2mf_rect(struct tvk_cmd_buffer *cmd, const struct tvk_rect *dst, const struct tvk_rect *src,
              uint32_t cpp, uint32_t w, uint32_t h)
{
   uint64_t src_off = src->base, dst_off = dst->base;
   uint32_t sy = src->y, dy = dst->y;
   uint32_t *p;

   if (src->tiled) {
      p = tvk_cmd_space(cmd, 7);
      p[0] = tvk_pkhdr(TVK_SUBC_M2MF, 0x0200, 6);   /* LINEAR_IN, TILING_MODE/PITCH/HEIGHT/DEPTH/Z */
      p[1] = 0;
      p[2] = src->tile_mode;
      p[3] = src->width * cpp;
      p[4] = src->height;
      p[5] = 1;
      p[6] = 0;
   } else {
      p = tvk_cmd_space(cmd, 2);
      p[0] = tvk_pkhdr(TVK_SUBC_M2MF, 0x0314, 1);   /* PITCH_IN */
      p[1] = src->pitch;
   }
   if (dst->tiled) {
      p = tvk_cmd_space(cmd, 7);
      p[0] = tvk_pkhdr(TVK_SUBC_M2MF, 0x021c, 6);   /* LINEAR_OUT, TILING_MODE/PITCH/HEIGHT/DEPTH/Z */
      p[1] = 0;
      p[2] = dst->tile_mode;
      p[3] = dst->width * cpp;
      p[4] = dst->height;
      p[5] = 1;
      p[6] = 0;
   } else {
      p = tvk_cmd_space(cmd, 2);
      p[0] = tvk_pkhdr(TVK_SUBC_M2MF, 0x0318, 1);   /* PITCH_OUT */
      p[1] = dst->pitch;
   }

   while (h) {
      uint32_t lines = MIN2(h, 2047);
      p = tvk_cmd_space(cmd, 6);
      p[0] = tvk_pkhdr(TVK_SUBC_M2MF, 0x0238, 2);   /* OFFSET_IN_HIGH, OFFSET_OUT_HIGH */
      p[1] = src_off >> 32;
      p[2] = dst_off >> 32;
      p[3] = tvk_pkhdr(TVK_SUBC_M2MF, 0x030c, 2);   /* OFFSET_IN, OFFSET_OUT */
      p[4] = (uint32_t)src_off;
      p[5] = (uint32_t)dst_off;
      if (src->tiled) {
         p = tvk_cmd_space(cmd, 2);
         p[0] = tvk_pkhdr(TVK_SUBC_M2MF, 0x0218, 1);   /* TILING_POSITION_IN */
         p[1] = (sy << 16) | (src->x * cpp);
      } else {
         src_off += (uint64_t)lines * src->pitch;
      }
      if (dst->tiled) {
         p = tvk_cmd_space(cmd, 2);
         p[0] = tvk_pkhdr(TVK_SUBC_M2MF, 0x0234, 1);   /* TILING_POSITION_OUT */
         p[1] = (dy << 16) | (dst->x * cpp);
      } else {
         dst_off += (uint64_t)lines * dst->pitch;
      }
      p = tvk_cmd_space(cmd, 5);
      p[0] = tvk_pkhdr(TVK_SUBC_M2MF, 0x031c, 4);   /* LINE_LENGTH_IN, LINE_COUNT, FORMAT, NOTIFY */
      p[1] = w * cpp;
      p[2] = lines;
      p[3] = 0x101;
      p[4] = 0;
      h -= lines;
      sy += lines;
      dy += lines;
   }

   if (src->tiled || dst->tiled) {
      p = tvk_cmd_space(cmd, 4);
      p[0] = tvk_pkhdr(TVK_SUBC_M2MF, 0x0200, 1);   /* LINEAR_IN */
      p[1] = 1;
      p[2] = tvk_pkhdr(TVK_SUBC_M2MF, 0x021c, 1);   /* LINEAR_OUT */
      p[3] = 1;
   }
}

static void
tvk_image_rect(const struct tvk_image *img, uint32_t level, uint32_t layer,
               uint32_t x, uint32_t y, struct tvk_rect *r)
{
   const struct tvk_image_level *lvl = &img->level[level];
   uint64_t base = tvk_image_addr(img, level, layer);
   /* comprimidos: todo en bloques; con muestras, en muestras */
   x = tvk_fmt_blocks(img->fmt, x) << img->ms_x;
   y = tvk_fmt_blocks(img->fmt, y) << img->ms_y;

   *r = (struct tvk_rect) { .pitch = lvl->pitch };
   if (img->linear) {
      r->base = base + (uint64_t)y * lvl->pitch + (uint64_t)x * img->fmt->bpp;
   } else {
      r->base = base;
      r->tiled = true;
      r->tile_mode = lvl->tile_mode;
      r->width = tvk_fmt_blocks(img->fmt, u_minify(img->vk.extent.width, level)) << img->ms_x;
      r->height = tvk_fmt_blocks(img->fmt, u_minify(img->vk.extent.height, level)) << img->ms_y;
      r->x = x;
      r->y = y;
   }
}

static void
tvk_buffer_rect(const struct tvk_buffer *buf, const VkBufferImageCopy2 *region,
                const struct tvk_image *img, uint32_t layer, struct tvk_rect *r)
{
   uint32_t row = region->bufferRowLength ? region->bufferRowLength : region->imageExtent.width;
   uint32_t rows = region->bufferImageHeight ? region->bufferImageHeight : region->imageExtent.height;
   row = tvk_fmt_blocks(img->fmt, row);
   rows = tvk_fmt_blocks(img->fmt, rows);
   uint32_t pitch = row * img->fmt->bpp;
   *r = (struct tvk_rect) {
      .base = buf->addr + region->bufferOffset + (uint64_t)pitch * rows * layer,
      .pitch = pitch,
   };
}

/* Capas de una copia, o rebanadas si la imagen es 3D: cuántas y la primera */
static uint32_t
tvk_copy_layers(const struct tvk_image *img, const VkImageSubresourceLayers *sub, int32_t z, uint32_t depth,
                uint32_t *first)
{
   if (img->vk.image_type == VK_IMAGE_TYPE_3D) {
      *first = z;
      return depth;
   }
   *first = sub->baseArrayLayer;
   return vk_image_subresource_layer_count(&img->vk, sub);
}

/* D24S8 y X8_D24: la palabra del hardware es Z24 << 8 | S8, pero en el buffer la profundidad va como X8_D24 (24 bits
 * abajo) y el estarcido como S8 suelto. M2MF no desplaza bits, pero copia «líneas» de pocos bytes con pasos de entrada
 * y salida distintos: una línea por texel (3 bytes de profundidad o 1 de estarcido), pasando por un temporal lineal. */
static bool
tvk_zs_partido(const struct tvk_image *img, VkImageAspectFlags aspect)
{
   return (img->vk.format == VK_FORMAT_D24_UNORM_S8_UINT || img->vk.format == VK_FORMAT_X8_D24_UNORM_PACK32) &&
          aspect != (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
}

/* n trozos de len bytes, de src (paso spitch) a dst (paso dpitch) */
static void
tvk_m2mf_trozos(struct tvk_cmd_buffer *cmd, uint64_t dst, uint32_t dpitch, uint64_t src, uint32_t spitch,
                uint32_t len, uint32_t n)
{
   struct tvk_rect d = { .base = dst, .pitch = dpitch }, s = { .base = src, .pitch = spitch };
   tvk_m2mf_rect(cmd, &d, &s, 1, len, n);
}

/* una capa: imagen ↔ buffer de un aspecto de D24S8 (a_buffer: de la imagen al buffer) */
static void
tvk_copia_zs_partido(struct tvk_cmd_buffer *cmd, struct tvk_image *img, const struct tvk_buffer *buf,
                     const VkBufferImageCopy2 *region, uint32_t layer, uint32_t l, bool a_buffer)
{
   const VkImageSubresourceLayers *sub = &region->imageSubresource;
   const bool z = sub->aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT;
   const uint32_t abpp = z ? 4 : 1, len = z ? 3 : 1, desp = z ? 1 : 0;
   const uint32_t w = region->imageExtent.width, h = region->imageExtent.height;
   const uint32_t row = region->bufferRowLength ? region->bufferRowLength : w;
   const uint32_t rows = region->bufferImageHeight ? region->bufferImageHeight : h;
   const uint64_t bbase = buf->addr + region->bufferOffset + (uint64_t)row * rows * abpp * l;
   const uint32_t bpitch = row * abpp;

   struct tvk_bo *bo;
   uint32_t off;
   void *map;
   if (!w || !h || tvk_cmd_upload(cmd, w * h * 4, 256, &bo, &off, &map) != VK_SUCCESS)
      return;
   tvk_cmd_ref_bo(cmd, bo, true);
   const uint64_t tmp = bo->offset + off;

   struct tvk_rect ir, tr = { .base = tmp, .pitch = w * 4 };
   tvk_image_rect(img, sub->mipLevel, layer, region->imageOffset.x, region->imageOffset.y, &ir);
   /* la imagen al temporal (también al escribir: el otro aspecto se conserva) */
   tvk_m2mf_rect(cmd, &tr, &ir, 4, w, h);
   const bool seguido = bpitch == w * abpp;
   for (uint32_t y = 0; y < (seguido ? 1 : h); y++) {
      const uint64_t t = tmp + (uint64_t)y * w * 4 + desp, b = bbase + (uint64_t)y * bpitch;
      const uint32_t n = seguido ? w * h : w;
      if (a_buffer)
         tvk_m2mf_trozos(cmd, b, abpp, t, 4, len, n);
      else
         tvk_m2mf_trozos(cmd, t, 4, b, abpp, len, n);
   }
   if (!a_buffer)
      tvk_m2mf_rect(cmd, &ir, &tr, 4, w, h);
}

/* una capa: imagen → imagen de un solo aspecto entre D24S8 (o X8_D24): las dos a temporales, los bytes del aspecto
 * de uno a otro y el segundo a la imagen de destino (el otro aspecto del destino se conserva). w y h en muestras. */
static void
tvk_copia_imagen_zs_partido(struct tvk_cmd_buffer *cmd, const struct tvk_rect *sr, const struct tvk_rect *dr,
                            VkImageAspectFlags aspect, uint32_t w, uint32_t h)
{
   const bool z = aspect & VK_IMAGE_ASPECT_DEPTH_BIT;
   struct tvk_bo *bo;
   uint32_t off;
   void *map;
   if (!w || !h || tvk_cmd_upload(cmd, 2 * w * h * 4, 256, &bo, &off, &map) != VK_SUCCESS)
      return;
   tvk_cmd_ref_bo(cmd, bo, true);
   struct tvk_rect a = { .base = bo->offset + off, .pitch = w * 4 };
   struct tvk_rect b = { .base = a.base + (uint64_t)w * h * 4, .pitch = w * 4 };
   tvk_m2mf_rect(cmd, &a, sr, 4, w, h);
   tvk_m2mf_rect(cmd, &b, dr, 4, w, h);
   tvk_m2mf_trozos(cmd, b.base + (z ? 1 : 0), 4, a.base + (z ? 1 : 0), 4, z ? 3 : 1, w * h);
   tvk_m2mf_rect(cmd, dr, &b, 4, w, h);
}

/* Resolución de un solo aspecto en D24S8 (el otro con modo NONE): antes, la región del destino a un temporal lineal
 * (devuelve su dirección, 0 si no hay); después de escribir la palabra entera, el aspecto conservar vuelve de él */
uint64_t
tvk_zs_guardar(struct tvk_cmd_buffer *cmd, struct tvk_image *img, uint32_t level, uint32_t layer,
               VkOffset2D o, VkExtent2D e)
{
   struct tvk_bo *bo;
   uint32_t off;
   void *map;
   if (!e.width || !e.height || tvk_cmd_upload(cmd, e.width * e.height * 4, 256, &bo, &off, &map) != VK_SUCCESS)
      return 0;
   tvk_cmd_ref_bo(cmd, bo, true);
   struct tvk_rect t = { .base = bo->offset + off, .pitch = e.width * 4 }, ir;
   tvk_image_rect(img, level, layer, o.x, o.y, &ir);
   tvk_m2mf_rect(cmd, &t, &ir, 4, e.width, e.height);
   return t.base;
}

void
tvk_zs_restaurar(struct tvk_cmd_buffer *cmd, struct tvk_image *img, uint32_t level, uint32_t layer,
                 VkOffset2D o, VkExtent2D e, VkImageAspectFlags conservar, uint64_t tmp)
{
   if (!tmp)
      return;
   struct tvk_rect t = { .base = tmp, .pitch = e.width * 4 }, ir;
   tvk_image_rect(img, level, layer, o.x, o.y, &ir);
   tvk_copia_imagen_zs_partido(cmd, &t, &ir, conservar, e.width, e.height);
}

/* BC6H/BC7 emulados: la sombra (bloques de 16 bytes en lineal) desde el texel (x, y) */
static void
tvk_sombra_rect(const struct tvk_image *img, uint32_t level, uint32_t layer, uint32_t x, uint32_t y,
                struct tvk_rect *r)
{
   const uint32_t bw = DIV_ROUND_UP(u_minify(img->vk.extent.width, level), 4);
   const uint32_t bh = DIV_ROUND_UP(u_minify(img->vk.extent.height, level), 4);
   const uint64_t capa = img->vk.image_type == VK_IMAGE_TYPE_3D ? (uint64_t)bw * bh * 16 : img->sombra_capa;
   *r = (struct tvk_rect) {
      .base = img->addr + img->sombra + img->sombra_nivel[level] + capa * layer +
              (uint64_t)(y / 4) * bw * 16 + (x / 4) * 16,
      .pitch = bw * 16,
   };
}

/* Los bloques de 16 bytes de un buffer para una copia de BC6H/BC7 (capa l de la región) */
static void
tvk_buffer_bloques(const struct tvk_buffer *buf, const VkBufferImageCopy2 *region, uint32_t l, struct tvk_rect *r)
{
   const uint32_t w = region->imageExtent.width, h = region->imageExtent.height;
   const uint32_t row = DIV_ROUND_UP(region->bufferRowLength ? region->bufferRowLength : w, 4);
   const uint32_t rows = DIV_ROUND_UP(region->bufferImageHeight ? region->bufferImageHeight : h, 4);
   *r = (struct tvk_rect) {
      .base = buf->addr + region->bufferOffset + (uint64_t)row * rows * 16 * l,
      .pitch = row * 16,
   };
}

/* Descomprime con la CPU al enviar n bloques (bw x bh, paso bw·16) que la gráfica ha dejado en la memoria de subida
 * (bo + off) y los escribe en la imagen emulada desde el texel (x, y), w x h texels */
static void
tvk_descomprimir_a_imagen(struct tvk_cmd_buffer *cmd, struct tvk_bo *bo, uint32_t off, struct tvk_image *img,
                          uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
   const uint32_t bw = DIV_ROUND_UP(w, 4), bh = DIV_ROUND_UP(h, 4);
   const uint32_t cpp = img->fmt->bpp, dpitch = bw * 4 * cpp;
   struct tvk_bo *dbo;
   uint32_t doff;
   void *map;
   if (tvk_cmd_upload(cmd, dpitch * bh * 4, 256, &dbo, &doff, &map) != VK_SUCCESS)
      return;
   struct tvk_cmd_indirect ind = {
      .at = util_dynarray_num_elements(&cmd->cmds, uint32_t),
      .ib_at = util_dynarray_num_elements(&cmd->ibs, struct tvk_cmd_ib),
      .kind = TVK_IND_DECODE,
      .bo = bo,
      .offset = off,
      .stride = bw * 16,
      .dec = { img->vk.format, bw, bh, map, dpitch },
   };
   util_dynarray_append(&cmd->indirect, ind);
   struct tvk_rect src = { .base = dbo->offset + doff, .pitch = dpitch }, dst;
   tvk_image_rect(img, level, layer, x, y, &dst);
   tvk_m2mf_rect(cmd, &dst, &src, cpp, w, h);
}

/* BC6H/BC7 emulados: los bloques del buffer se descomprimen con la CPU al enviar (TVK_IND_DECODE, cuando la
 * gráfica ya acabó lo anterior) en la memoria de subida, y de ahí van a la imagen como un formato sin comprimir */
static void
tvk_subir_emulado(struct tvk_cmd_buffer *cmd, struct tvk_image *img, const struct tvk_buffer *buf,
                  const VkBufferImageCopy2 *region, uint32_t layer, uint32_t l)
{
   const uint32_t w = region->imageExtent.width, h = region->imageExtent.height;
   const uint32_t bw = DIV_ROUND_UP(w, 4), bh = DIV_ROUND_UP(h, 4);
   const uint32_t row = DIV_ROUND_UP(region->bufferRowLength ? region->bufferRowLength : w, 4);
   const uint32_t rows = DIV_ROUND_UP(region->bufferImageHeight ? region->bufferImageHeight : h, 4);
   const uint32_t cpp = img->fmt->bpp, dpitch = bw * 4 * cpp;
   struct tvk_bo *bo;
   uint32_t off;
   void *map;
   if (tvk_cmd_upload(cmd, dpitch * bh * 4, 256, &bo, &off, &map) != VK_SUCCESS)
      return;
   struct tvk_cmd_indirect ind = {
      .at = util_dynarray_num_elements(&cmd->cmds, uint32_t),
      .ib_at = util_dynarray_num_elements(&cmd->ibs, struct tvk_cmd_ib),
      .kind = TVK_IND_DECODE,
      .bo = &buf->mem->bo,
      .offset = buf->offset + region->bufferOffset + (uint64_t)row * rows * 16 * l,
      .stride = row * 16,
      .dec = { img->vk.format, bw, bh, map, dpitch },
   };
   util_dynarray_append(&cmd->indirect, ind);
   struct tvk_rect src = { .base = bo->offset + off, .pitch = dpitch }, dst;
   tvk_image_rect(img, region->imageSubresource.mipLevel, layer, region->imageOffset.x, region->imageOffset.y,
                  &dst);
   tvk_m2mf_rect(cmd, &dst, &src, cpp, w, h);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdCopyBufferToImage2(VkCommandBuffer commandBuffer, const VkCopyBufferToImageInfo2 *pInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_buffer, buf, pInfo->srcBuffer);
   VK_FROM_HANDLE(tvk_image, img, pInfo->dstImage);

   tvk_cmd_ref_bo(cmd, &buf->mem->bo, false);
   tvk_cmd_ref_bo(cmd, &img->mem->bo, true);
   for (uint32_t r = 0; r < pInfo->regionCount; r++) {
      const VkBufferImageCopy2 *region = &pInfo->pRegions[r];
      const VkImageSubresourceLayers *sub = &region->imageSubresource;
      uint32_t first, layers = tvk_copy_layers(img, sub, region->imageOffset.z, region->imageExtent.depth, &first);
      for (uint32_t l = 0; l < layers; l++) {
         if (tvk_zs_partido(img, sub->aspectMask)) {
            tvk_copia_zs_partido(cmd, img, buf, region, first + l, l, false);
            continue;
         }
         if (img->fmt->flags & TVK_FMT_EMUL) {
            tvk_subir_emulado(cmd, img, buf, region, first + l, l);
            struct tvk_rect b, sh;
            tvk_buffer_bloques(buf, region, l, &b);
            tvk_sombra_rect(img, sub->mipLevel, first + l, region->imageOffset.x, region->imageOffset.y, &sh);
            tvk_m2mf_rect(cmd, &sh, &b, 16, DIV_ROUND_UP(region->imageExtent.width, 4),
                          DIV_ROUND_UP(region->imageExtent.height, 4));
            continue;
         }
         struct tvk_rect src, dst;
         tvk_buffer_rect(buf, region, img, l, &src);
         tvk_image_rect(img, sub->mipLevel, first + l,
                        region->imageOffset.x, region->imageOffset.y, &dst);
         tvk_m2mf_rect(cmd, &dst, &src, img->fmt->bpp,
                       tvk_fmt_blocks(img->fmt, region->imageExtent.width),
                       tvk_fmt_blocks(img->fmt, region->imageExtent.height));
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdCopyImageToBuffer2(VkCommandBuffer commandBuffer, const VkCopyImageToBufferInfo2 *pInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_image, img, pInfo->srcImage);
   VK_FROM_HANDLE(tvk_buffer, buf, pInfo->dstBuffer);

   tvk_cmd_ref_bo(cmd, &img->mem->bo, false);
   tvk_cmd_ref_bo(cmd, &buf->mem->bo, true);
   for (uint32_t r = 0; r < pInfo->regionCount; r++) {
      const VkBufferImageCopy2 *region = &pInfo->pRegions[r];
      const VkImageSubresourceLayers *sub = &region->imageSubresource;
      uint32_t first, layers = tvk_copy_layers(img, sub, region->imageOffset.z, region->imageExtent.depth, &first);
      for (uint32_t l = 0; l < layers; l++) {
         if (tvk_zs_partido(img, sub->aspectMask)) {
            tvk_copia_zs_partido(cmd, img, buf, region, first + l, l, true);
            continue;
         }
         if (img->fmt->flags & TVK_FMT_EMUL) {
            /* los bloques originales, de la sombra */
            struct tvk_rect b, sh;
            tvk_buffer_bloques(buf, region, l, &b);
            tvk_sombra_rect(img, sub->mipLevel, first + l, region->imageOffset.x, region->imageOffset.y, &sh);
            tvk_m2mf_rect(cmd, &b, &sh, 16, DIV_ROUND_UP(region->imageExtent.width, 4),
                          DIV_ROUND_UP(region->imageExtent.height, 4));
            continue;
         }
         struct tvk_rect src, dst;
         tvk_image_rect(img, sub->mipLevel, first + l,
                        region->imageOffset.x, region->imageOffset.y, &src);
         tvk_buffer_rect(buf, region, img, l, &dst);
         tvk_m2mf_rect(cmd, &dst, &src, img->fmt->bpp,
                       tvk_fmt_blocks(img->fmt, region->imageExtent.width),
                       tvk_fmt_blocks(img->fmt, region->imageExtent.height));
      }
      if (buf->mem->exported && img->fmt->bpp == 4) {
         uint32_t row = region->bufferRowLength ? region->bufferRowLength : region->imageExtent.width;
         cmd->volcar.mem = buf->mem;
         cmd->volcar.offset = buf->addr - buf->mem->bo.offset + region->bufferOffset;
         cmd->volcar.w = region->imageExtent.width;
         cmd->volcar.h = region->imageExtent.height;
         cmd->volcar.pitch = row * 4;
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdCopyImage2(VkCommandBuffer commandBuffer, const VkCopyImageInfo2 *pInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_image, src, pInfo->srcImage);
   VK_FROM_HANDLE(tvk_image, dst, pInfo->dstImage);

   tvk_cmd_ref_bo(cmd, &src->mem->bo, false);
   tvk_cmd_ref_bo(cmd, &dst->mem->bo, true);
   for (uint32_t r = 0; r < pInfo->regionCount; r++) {
      const VkImageCopy2 *region = &pInfo->pRegions[r];
      /* 3D ↔ 2D array: las rebanadas se corresponden con las capas */
      uint32_t sfirst, dfirst;
      uint32_t layers = tvk_copy_layers(src, &region->srcSubresource, region->srcOffset.z,
                                        region->extent.depth, &sfirst);
      uint32_t dlayers = tvk_copy_layers(dst, &region->dstSubresource, region->dstOffset.z,
                                         region->extent.depth, &dfirst);
      if (src->vk.image_type != VK_IMAGE_TYPE_3D)
         layers = MAX2(layers, dlayers);
      for (uint32_t l = 0; l < layers; l++) {
         struct tvk_rect s, d;
         tvk_image_rect(src, region->srcSubresource.mipLevel, sfirst + l,
                        region->srcOffset.x, region->srcOffset.y, &s);
         tvk_image_rect(dst, region->dstSubresource.mipLevel, dfirst + l,
                        region->dstOffset.x, region->dstOffset.y, &d);
         const bool es = src->fmt->flags & TVK_FMT_EMUL, ed = dst->fmt->flags & TVK_FMT_EMUL;
         if (es || ed) {
            /* bloques de 16 bytes: de la sombra del origen (o del origen, si no es emulado) a la del destino (o al
             * destino); si el destino es emulado y el origen no, además se descomprimen para la imagen */
            const uint32_t bw = es ? DIV_ROUND_UP(region->extent.width, 4)
                                   : tvk_fmt_blocks(src->fmt, region->extent.width);
            const uint32_t bh = es ? DIV_ROUND_UP(region->extent.height, 4)
                                   : tvk_fmt_blocks(src->fmt, region->extent.height);
            struct tvk_rect so = s, de = d;
            if (es)
               tvk_sombra_rect(src, region->srcSubresource.mipLevel, sfirst + l, region->srcOffset.x,
                               region->srcOffset.y, &so);
            if (ed)
               tvk_sombra_rect(dst, region->dstSubresource.mipLevel, dfirst + l, region->dstOffset.x,
                               region->dstOffset.y, &de);
            if (es && ed) {
               /* lo descomprimido, tal cual (texels) */
               tvk_m2mf_rect(cmd, &d, &s, src->fmt->bpp, region->extent.width, region->extent.height);
            } else if (ed) {
               struct tvk_bo *bo;
               uint32_t off;
               void *map;
               if (tvk_cmd_upload(cmd, bw * bh * 16, 256, &bo, &off, &map) != VK_SUCCESS)
                  continue;
               struct tvk_rect u = { .base = bo->offset + off, .pitch = bw * 16 };
               tvk_m2mf_rect(cmd, &u, &so, 16, bw, bh);
               const uint32_t lw = u_minify(dst->vk.extent.width, region->dstSubresource.mipLevel);
               const uint32_t lh = u_minify(dst->vk.extent.height, region->dstSubresource.mipLevel);
               tvk_descomprimir_a_imagen(cmd, bo, off, dst, region->dstSubresource.mipLevel, dfirst + l,
                                         region->dstOffset.x, region->dstOffset.y,
                                         MIN2(bw * 4, lw - region->dstOffset.x),
                                         MIN2(bh * 4, lh - region->dstOffset.y));
            }
            tvk_m2mf_rect(cmd, &de, &so, 16, bw, bh);
            continue;
         }
         if (tvk_zs_partido(src, region->srcSubresource.aspectMask) &&
             tvk_zs_partido(dst, region->dstSubresource.aspectMask)) {
            tvk_copia_imagen_zs_partido(cmd, &s, &d, region->srcSubresource.aspectMask,
                                        region->extent.width << src->ms_x, region->extent.height << src->ms_y);
            continue;
         }
         /* la extensión va en píxeles del origen (un bloque comprimido = un píxel del otro formato) */
         tvk_m2mf_rect(cmd, &d, &s, src->fmt->bpp,
                       tvk_fmt_blocks(src->fmt, region->extent.width) << src->ms_x,
                       tvk_fmt_blocks(src->fmt, region->extent.height) << src->ms_y);
      }
   }
}
