/*
 * Órdenes «de servicio» sobre imágenes: BlitImage con el motor 2D (como nv50_blit_eng2d),
 * ClearColorImage / ClearDepthStencilImage con el 3D y ResolveImage (sin multimuestreo no se usa).
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

#include <math.h>

#include <stdio.h>
#include <string.h>

#include "nv50/g80_defs.xml.h"
#include "nv50/nv50_2d.xml.h"
#include "nv50/nv50_3d.xml.h"

#define S2D TVK_SUBC_2D
#define S3D TVK_SUBC_3D

/* Formatos de color que entiende el motor 2D (nv50_surface.c) */
#define TVK_ENG2D_SUPPORTED_FORMATS 0xff0843e080608409ULL

static uint32_t
level_size(uint32_t size, uint32_t level)
{
   return MAX2(size >> level, 1);
}

/* Formato del motor 2D; si no lo entiende y los dos lados son iguales, uno del mismo tamaño (copia en bruto) */
static uint32_t
eng2d_format(const struct tvk_format *f, bool same)
{
   uint8_t id = f->rt;
   if (!(f->flags & TVK_FMT_ZS) && id >= 0xc0 &&
       (TVK_ENG2D_SUPPORTED_FORMATS & (1ull << (id - 0xc0))))
      return id;
   if (!same)
      return 0;
   switch (f->bpp) {
   case 1: return G80_SURFACE_FORMAT_R8_UNORM;
   case 2: return G80_SURFACE_FORMAT_R16_UNORM;
   case 4: return G80_SURFACE_FORMAT_BGRA8_UNORM;
   case 8: return G80_SURFACE_FORMAT_RGBA16_FLOAT;
   case 16: return G80_SURFACE_FORMAT_RGBA32_FLOAT;
   default: return 0;
   }
}

bool
tvk_format_eng2d(const struct tvk_format *f)
{
   return eng2d_format(f, false) != 0;
}

/* Superficie de origen (0) o destino (1) del motor 2D: un nivel y una capa */
static void
eng2d_surface(struct tvk_cmd_buffer *cmd, bool dst, struct tvk_image *img, uint32_t level,
              uint32_t layer, uint32_t format)
{
   const uint32_t mthd = dst ? NV50_2D_DST_FORMAT : NV50_2D_SRC_FORMAT;
   const uint64_t addr = tvk_image_addr(img, level, layer);
   const uint32_t w = tvk_image_sw(img, level);
   const uint32_t h = tvk_image_sh(img, level);
   uint32_t *p;

   tvk_cmd_ref_bo(cmd, &img->mem->bo, dst);
   if (img->linear) {
      p = tvk_cmd_mthd(cmd, S2D, mthd, 2);
      p[0] = format;
      p[1] = 1;
      p = tvk_cmd_mthd(cmd, S2D, mthd + 0x14, 5);
      p[0] = img->level[level].pitch;
      p[1] = w;
      p[2] = h;
      p[3] = addr >> 32;
      p[4] = addr;
   } else {
      p = tvk_cmd_mthd(cmd, S2D, mthd, 5);
      p[0] = format;
      p[1] = 0;
      p[2] = img->level[level].tile_mode;
      p[3] = 1;
      p[4] = 0;
      p = tvk_cmd_mthd(cmd, S2D, mthd + 0x18, 4);
      p[0] = w;
      p[1] = h;
      p[2] = addr >> 32;
      p[3] = addr;
   }
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdBlitImage2(VkCommandBuffer commandBuffer, const VkBlitImageInfo2 *pInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_image, src, pInfo->srcImage);
   VK_FROM_HANDLE(tvk_image, dst, pInfo->dstImage);

   const bool same = src->fmt == dst->fmt;
   const uint32_t sfmt = eng2d_format(src->fmt, same), dfmt = eng2d_format(dst->fmt, same);
   if (!sfmt || !dfmt) {
      fprintf(stderr, "tesla: BlitImage de %d a %d sin hacer (el motor 2D no convierte esos formatos)\n",
              src->vk.format, dst->vk.format);
      return;
   }

   /* lo anterior (dibujos, copias) tiene que haber terminado */
   tvk_cmd_serialize(cmd);

   uint32_t mode = pInfo->filter == VK_FILTER_LINEAR ? NV50_2D_BLIT_CONTROL_FILTER_BILINEAR
                                                     : NV50_2D_BLIT_CONTROL_FILTER_POINT_SAMPLE;
   mode |= NV50_2D_BLIT_CONTROL_ORIGIN_CENTER;
   tvk_cmd_1(cmd, S2D, NV50_2D_BLIT_CONTROL, mode);

   for (uint32_t r = 0; r < pInfo->regionCount; r++) {
      const VkImageBlit2 *b = &pInfo->pRegions[r];
      int32_t sx0 = b->srcOffsets[0].x, sx1 = b->srcOffsets[1].x;
      int32_t sy0 = b->srcOffsets[0].y, sy1 = b->srcOffsets[1].y;
      int32_t dx0 = b->dstOffsets[0].x, dx1 = b->dstOffsets[1].x;
      int32_t dy0 = b->dstOffsets[0].y, dy1 = b->dstOffsets[1].y;
      /* destino siempre creciente; si estaba al revés, se da la vuelta al origen */
      if (dx0 > dx1) {
         int32_t t = dx0; dx0 = dx1; dx1 = t;
         t = sx0; sx0 = sx1; sx1 = t;
      }
      if (dy0 > dy1) {
         int32_t t = dy0; dy0 = dy1; dy1 = t;
         t = sy0; sy0 = sy1; sy1 = t;
      }
      const int32_t dw = dx1 - dx0, dh = dy1 - dy0, sw = sx1 - sx0, sh = sy1 - sy0;
      if (dw == 0 || dh == 0 || sw == 0 || sh == 0)
         continue;

      const int64_t du_dx = ((int64_t)sw << 32) / dw;
      const int64_t dv_dy = ((int64_t)sh << 32) / dh;
      const int64_t srcx = (int64_t)(sx0 + (sw < 0 ? -1 : 0)) << 32;
      const int64_t srcy = (int64_t)(sy0 + (sh < 0 ? -1 : 0)) << 32;

      /* capas, o rebanadas z de una imagen 3D (sin escalar en z: la del origen que cae en el centro) */
      const bool d3 = dst->vk.image_type == VK_IMAGE_TYPE_3D, s3 = src->vk.image_type == VK_IMAGE_TYPE_3D;
      int32_t dz0 = b->dstOffsets[0].z, dz1 = b->dstOffsets[1].z;
      int32_t sz0 = b->srcOffsets[0].z, sz1 = b->srcOffsets[1].z;
      if (dz0 > dz1) {
         int32_t t = dz0; dz0 = dz1; dz1 = t;
         t = sz0; sz0 = sz1; sz1 = t;
      }
      const uint32_t layers = d3 ? (uint32_t)(dz1 - dz0)
                                 : vk_image_subresource_layer_count(&dst->vk, &b->dstSubresource);
      for (uint32_t l = 0; l < layers; l++) {
         uint32_t dl = d3 ? dz0 + l : b->dstSubresource.baseArrayLayer + l;
         uint32_t sl = s3 ? (uint32_t)floorf(sz0 + (l + 0.5f) * (sz1 - sz0) / layers)
                          : b->srcSubresource.baseArrayLayer + l;
         eng2d_surface(cmd, true, dst, b->dstSubresource.mipLevel, dl, dfmt);
         eng2d_surface(cmd, false, src, b->srcSubresource.mipLevel, sl, sfmt);
         uint32_t *p = tvk_cmd_mthd(cmd, S2D, NV50_2D_BLIT_DST_X, 4);
         p[0] = dx0;
         p[1] = dy0;
         p[2] = dw;
         p[3] = dh;
         p = tvk_cmd_mthd(cmd, S2D, NV50_2D_BLIT_DU_DX_FRACT, 4);
         p[0] = du_dx;
         p[1] = du_dx >> 32;
         p[2] = dv_dy;
         p[3] = dv_dy >> 32;
         p = tvk_cmd_mthd(cmd, S2D, NV50_2D_BLIT_SRC_X_FRACT, 4);   /* el último dispara */
         p[0] = srcx;
         p[1] = srcx >> 32;
         p[2] = srcy;
         p[3] = srcy >> 32;
      }
   }
   tvk_cmd_serialize(cmd);
}

/* Resolución con el motor 2D (como nv50_blit_eng2d): las 2x2 muestras de cada píxel son un bloque de la
 * superficie, así que basta reducirla a la mitad con filtro bilineal tomando el centro de cada bloque.
 * Enteros: la muestra 0 (esquina del bloque, sin filtro). */
void
tvk_resolve(struct tvk_cmd_buffer *cmd, struct tvk_image *src, uint32_t slevel, uint32_t slayer,
            VkOffset2D so, struct tvk_image *dst, uint32_t dlevel, uint32_t dlayer, VkOffset2D dof,
            VkExtent2D ext)
{
   const uint32_t sfmt = eng2d_format(src->fmt, src->fmt == dst->fmt);
   const uint32_t dfmt = eng2d_format(dst->fmt, src->fmt == dst->fmt);
   if (!sfmt || !dfmt || !ext.width || !ext.height) {
      if (ext.width && ext.height)
         fprintf(stderr, "tesla: resolución de %d a %d sin hacer (el motor 2D no tiene esos formatos)\n",
                 src->vk.format, dst->vk.format);
      return;
   }
   /* enteros y profundidad/estarcido (SAMPLE_ZERO): la muestra 0, sin filtrar */
   const bool entero = (src->fmt->flags & (TVK_FMT_INT | TVK_FMT_ZS)) != 0;
   tvk_cmd_1(cmd, S2D, NV50_2D_BLIT_CONTROL,
             (entero ? NV50_2D_BLIT_CONTROL_FILTER_POINT_SAMPLE : NV50_2D_BLIT_CONTROL_FILTER_BILINEAR) |
             NV50_2D_BLIT_CONTROL_ORIGIN_CORNER);
   eng2d_surface(cmd, true, dst, dlevel, dlayer, dfmt);
   eng2d_surface(cmd, false, src, slevel, slayer, sfmt);
   const int64_t du_dx = (int64_t)1 << (32 + src->ms_x - dst->ms_x);
   const int64_t dv_dy = (int64_t)1 << (32 + src->ms_y - dst->ms_y);
   int64_t srcx = (int64_t)so.x << (src->ms_x + 32);
   int64_t srcy = (int64_t)so.y << (src->ms_y + 32);
   if (!entero) {
      srcx += (int64_t)1 << (src->ms_x + 31);
      srcy += (int64_t)1 << (src->ms_y + 31);
   }
   uint32_t *p = tvk_cmd_mthd(cmd, S2D, NV50_2D_BLIT_DST_X, 4);
   p[0] = dof.x << dst->ms_x;
   p[1] = dof.y << dst->ms_y;
   p[2] = ext.width << dst->ms_x;
   p[3] = ext.height << dst->ms_y;
   p = tvk_cmd_mthd(cmd, S2D, NV50_2D_BLIT_DU_DX_FRACT, 4);
   p[0] = du_dx;
   p[1] = du_dx >> 32;
   p[2] = dv_dy;
   p[3] = dv_dy >> 32;
   p = tvk_cmd_mthd(cmd, S2D, NV50_2D_BLIT_SRC_X_FRACT, 4);   /* el último dispara */
   p[0] = srcx;
   p[1] = srcx >> 32;
   p[2] = srcy;
   p[3] = srcy >> 32;
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdResolveImage2(VkCommandBuffer commandBuffer, const VkResolveImageInfo2 *pInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_image, src, pInfo->srcImage);
   VK_FROM_HANDLE(tvk_image, dst, pInfo->dstImage);

   tvk_cmd_serialize(cmd);
   for (uint32_t r = 0; r < pInfo->regionCount; r++) {
      const VkImageResolve2 *rg = &pInfo->pRegions[r];
      const uint32_t layers = vk_image_subresource_layer_count(&src->vk, &rg->srcSubresource);
      for (uint32_t l = 0; l < layers; l++)
         tvk_resolve(cmd, src, rg->srcSubresource.mipLevel, rg->srcSubresource.baseArrayLayer + l,
                     (VkOffset2D){ rg->srcOffset.x, rg->srcOffset.y }, dst, rg->dstSubresource.mipLevel,
                     rg->dstSubresource.baseArrayLayer + l, (VkOffset2D){ rg->dstOffset.x, rg->dstOffset.y },
                     (VkExtent2D){ rg->extent.width, rg->extent.height });
   }
   tvk_cmd_serialize(cmd);
}

/* ---- Borrar imágenes fuera de un render pass ---- */

/* Deja el nivel y capa de la imagen como único destino (RT0 o zeta) y la borra entera */
static void
clear_level(struct tvk_cmd_buffer *cmd, struct tvk_image *img, uint32_t level, uint32_t layer,
            bool zs, uint32_t mode)
{
   const uint32_t w = level_size(img->vk.extent.width, level);
   const uint32_t h = level_size(img->vk.extent.height, level);
   const uint32_t sw = tvk_image_sw(img, level), sh = tvk_image_sh(img, level);
   const uint64_t addr = tvk_image_addr(img, level, layer);
   uint32_t *p;

   tvk_cmd_ref_bo(cmd, &img->mem->bo, true);
   tvk_cmd_1(cmd, S3D, NV50_3D_MULTISAMPLE_MODE, img->ms_mode);
   if (zs) {
      tvk_cmd_1(cmd, S3D, NV50_3D_RT_CONTROL, (076543210 << 4) | 0);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_ZETA_ADDRESS_HIGH, 5);
      p[0] = addr >> 32;
      p[1] = addr;
      p[2] = img->fmt->rt;
      p[3] = img->level[level].tile_mode;
      p[4] = tvk_image_layer_size(img, level) >> 2;
      tvk_cmd_1(cmd, S3D, NV50_3D_ZETA_ENABLE, 1);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_ZETA_HORIZ, 3);
      p[0] = sw;
      p[1] = sh;
      p[2] = (1 << 16) | 1;
   } else {
      tvk_cmd_1(cmd, S3D, NV50_3D_RT_CONTROL, (076543210 << 4) | 1);
      tvk_cmd_1(cmd, S3D, NV50_3D_ZETA_ENABLE, 0);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_RT_ADDRESS_HIGH(0), 5);
      p[0] = addr >> 32;
      p[1] = addr;
      p[2] = img->fmt->rt;
      if (img->linear) {
         p[3] = 0;
         p[4] = 0;
         p = tvk_cmd_mthd(cmd, S3D, NV50_3D_RT_HORIZ(0), 2);
         p[0] = NV50_3D_RT_HORIZ_LINEAR | img->level[level].pitch;
         p[1] = h;
         tvk_cmd_1(cmd, S3D, NV50_3D_RT_ARRAY_MODE, 0);
      } else {
         p[3] = img->level[level].tile_mode;
         p[4] = tvk_image_layer_size(img, level) >> 2;
         p = tvk_cmd_mthd(cmd, S3D, NV50_3D_RT_HORIZ(0), 2);
         p[0] = sw;
         p[1] = sh;
         tvk_cmd_1(cmd, S3D, NV50_3D_RT_ARRAY_MODE, 1);
      }
   }
   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_SCREEN_SCISSOR_HORIZ, 2);
   p[0] = w << 16;
   p[1] = h << 16;
   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_VIEWPORT_HORIZ(0), 2);
   p[0] = w << 16;
   p[1] = h << 16;
   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_SCISSOR_HORIZ(0), 2);
   p[0] = 8192 << 16;
   p[1] = 8192 << 16;
   tvk_cmd_1(cmd, S3D, NV50_3D_CLEAR_BUFFERS, mode);
}

static void
clear_image(struct tvk_cmd_buffer *cmd, struct tvk_image *img, const VkImageSubresourceRange *range,
            bool zs, uint32_t mode)
{
   const uint32_t levels = vk_image_subresource_level_count(&img->vk, range);
   const uint32_t layers = vk_image_subresource_layer_count(&img->vk, range);
   const bool is_3d = img->vk.image_type == VK_IMAGE_TYPE_3D;
   tvk_cond_pausa(cmd, true);   /* no les afecta el renderizado condicional */
   for (uint32_t lv = 0; lv < levels; lv++) {
      const uint32_t level = range->baseMipLevel + lv;
      /* 3D: todas las rebanadas del nivel */
      const uint32_t n = is_3d ? u_minify(img->vk.extent.depth, level) : layers;
      for (uint32_t ly = 0; ly < n; ly++)
         clear_level(cmd, img, level, (is_3d ? 0 : range->baseArrayLayer) + ly, zs, mode);
   }
   tvk_cond_pausa(cmd, false);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdClearColorImage(VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout,
                       const VkClearColorValue *pColor, uint32_t rangeCount,
                       const VkImageSubresourceRange *pRanges)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_image, img, image);

   if (!(img->fmt->flags & TVK_FMT_RT)) {
      fprintf(stderr, "tesla: ClearColorImage de un formato sin render target (%d)\n", img->vk.format);
      return;
   }
   tvk_cmd_serialize(cmd);
   uint32_t *p = tvk_cmd_mthd(cmd, S3D, NV50_3D_CLEAR_COLOR(0), 4);
   memcpy(p, pColor->float32, 16);
   for (uint32_t r = 0; r < rangeCount; r++)
      clear_image(cmd, img, &pRanges[r], false, 0x3c);
   tvk_cmd_serialize(cmd);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdClearDepthStencilImage(VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout,
                              const VkClearDepthStencilValue *pDepthStencil, uint32_t rangeCount,
                              const VkImageSubresourceRange *pRanges)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_image, img, image);

   tvk_cmd_serialize(cmd);
   tvk_cmd_1(cmd, S3D, NV50_3D_CLEAR_DEPTH, fui(pDepthStencil->depth));
   tvk_cmd_1(cmd, S3D, NV50_3D_CLEAR_STENCIL, pDepthStencil->stencil & 0xff);
   for (uint32_t r = 0; r < rangeCount; r++) {
      uint32_t mode = 0;
      if (pRanges[r].aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)
         mode |= NV50_3D_CLEAR_BUFFERS_Z;
      if ((pRanges[r].aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) && (img->fmt->flags & TVK_FMT_STENCIL))
         mode |= NV50_3D_CLEAR_BUFFERS_S;
      if (mode)
         clear_image(cmd, img, &pRanges[r], true, mode);
   }
   tvk_cmd_serialize(cmd);
}
