/*
 * Copias con imágenes por M2MF, que sabe leer y escribir memoria en mosaico (como nv50_m2mf_transfer_rect).
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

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
         /* la extensión va en píxeles del origen (un bloque comprimido = un píxel del otro formato) */
         tvk_m2mf_rect(cmd, &d, &s, src->fmt->bpp,
                       tvk_fmt_blocks(src->fmt, region->extent.width) << src->ms_x,
                       tvk_fmt_blocks(src->fmt, region->extent.height) << src->ms_y);
      }
   }
}
