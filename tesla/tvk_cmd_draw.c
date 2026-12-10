/*
 * Gráficos: renderizado dinámico (framebuffer y borrados), estado 3D y dibujado. Es una traducción del
 * driver OpenGL nv50 (nv50_state_validate.c, nv50_shader_state.c, nv50_vbo.c, nv50_surface.c) al
 * estado de Vulkan. De momento se vuelve a mandar todo el estado en cada draw: sencillo y correcto.
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

#include <stdio.h>
#include <string.h>

#include "util/bitscan.h"
#include <math.h>

#include "util/u_math.h"
#include "vk_format.h"
#include "vk_graphics_state.h"

#include "nv50/nv50_3d.xml.h"
#include "nv50/nv50_compute.xml.h"
#include "pipe/p_shader_tokens.h"
#include "nv50/nv50_3ddefs.xml.h"
#include "nv_object.xml.h"

#define S3D TVK_SUBC_3D

/* El motor 3D acaba lo que tiene entre manos antes de seguir */
void
tvk_cmd_serialize(struct tvk_cmd_buffer *cmd)
{
   tvk_cmd_1(cmd, S3D, NV50_GRAPH_SERIALIZE, 0);
}

/* ---- Renderizado dinámico ---- */

/* Tamaño del destino en muestras */
static void
tvk_view_size(const struct tvk_image_view *view, uint32_t *w, uint32_t *h)
{
   const struct tvk_image *img = tvk_view_image(view);
   *w = view->vk.extent.width << img->ms_x;
   *h = view->vk.extent.height << img->ms_y;
}

static void
tvk_emit_framebuffer(struct tvk_cmd_buffer *cmd)
{
   uint32_t *p;
   const uint32_t n = cmd->gfx.rp.color_count;
   const uint32_t layers = MAX2(cmd->gfx.rp.layers, 1);

   tvk_cmd_1(cmd, S3D, NV50_3D_RT_CONTROL, (076543210 << 4) | n);
   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_SCREEN_SCISSOR_HORIZ, 2);
   p[0] = cmd->gfx.rp.width << 16;
   p[1] = cmd->gfx.rp.height << 16;

   for (uint32_t i = 0; i < n; i++) {
      struct tvk_image_view *view = cmd->gfx.rp.color[i];
      if (!view) {
         p = tvk_cmd_mthd(cmd, S3D, NV50_3D_RT_ADDRESS_HIGH(i), 4);
         p[0] = p[1] = p[2] = p[3] = 0;
         p = tvk_cmd_mthd(cmd, S3D, NV50_3D_RT_HORIZ(i), 2);
         p[0] = 64;
         p[1] = 0;
         continue;
      }
      struct tvk_image *img = tvk_view_image(view);
      uint32_t lvl = view->vk.base_mip_level, w, h;
      uint64_t addr = tvk_image_addr(img, lvl, view->vk.base_array_layer);
      tvk_view_size(view, &w, &h);
      tvk_cmd_ref_bo(cmd, &img->mem->bo, true);

      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_RT_ADDRESS_HIGH(i), 5);
      p[0] = addr >> 32;
      p[1] = addr;
      p[2] = tvk_format(view->vk.format)->rt;
      if (!img->linear) {
         p[3] = img->level[lvl].tile_mode;
         p[4] = tvk_image_layer_size(img, lvl) >> 2;
         p = tvk_cmd_mthd(cmd, S3D, NV50_3D_RT_HORIZ(i), 2);
         p[0] = w;
         p[1] = h;
         tvk_cmd_1(cmd, S3D, NV50_3D_RT_ARRAY_MODE, layers);
      } else {
         p[3] = 0;
         p[4] = 0;
         p = tvk_cmd_mthd(cmd, S3D, NV50_3D_RT_HORIZ(i), 2);
         p[0] = NV50_3D_RT_HORIZ_LINEAR | img->level[0].pitch;
         p[1] = h;
         tvk_cmd_1(cmd, S3D, NV50_3D_RT_ARRAY_MODE, 0);
      }
   }

   struct tvk_image_view *zs = cmd->gfx.rp.zs;
   if (zs) {
      struct tvk_image *img = tvk_view_image(zs);
      uint32_t lvl = zs->vk.base_mip_level, w, h;
      uint64_t addr = tvk_image_addr(img, lvl, zs->vk.base_array_layer);
      tvk_view_size(zs, &w, &h);
      tvk_cmd_ref_bo(cmd, &img->mem->bo, true);

      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_ZETA_ADDRESS_HIGH, 5);
      p[0] = addr >> 32;
      p[1] = addr;
      p[2] = img->fmt->rt;
      p[3] = img->level[lvl].tile_mode;
      p[4] = tvk_image_layer_size(img, lvl) >> 2;
      tvk_cmd_1(cmd, S3D, NV50_3D_ZETA_ENABLE, 1);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_ZETA_HORIZ, 3);
      p[0] = w;
      p[1] = h;
      p[2] = ((layers == 1) << 16) | layers;
   } else {
      tvk_cmd_1(cmd, S3D, NV50_3D_ZETA_ENABLE, 0);
   }

   tvk_cmd_1(cmd, S3D, NV50_3D_MULTISAMPLE_MODE, cmd->gfx.rp.ms_mode);
   /* el viewport 0 delimita los borrados (CLEAR_RECT_VIEWPORT) */
   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_VIEWPORT_HORIZ(0), 2);
   p[0] = cmd->gfx.rp.width << 16;
   p[1] = cmd->gfx.rp.height << 16;
   /* posiciones de las muestras (las lee el compilador para gl_SamplePosition; nv50_context_get_sample_position) */
   tvk_cmd_1(cmd, S3D, NV50_3D_CB_ADDR, (TVK_CB_AUX_SAMPLE_OFFSET << (8 - 2)) | TVK_CB_AUX);
   if (cmd->gfx.rp.ms_mode) {
      static const uint8_t ms4[4][2] = { { 0x6, 0x2 }, { 0xe, 0x6 }, { 0x2, 0xa }, { 0xa, 0xe } };
      p = tvk_cmd_mthd_ni(cmd, S3D, NV50_3D_CB_DATA(0), 8);
      for (unsigned i = 0; i < 4; i++) {
         p[2 * i] = fui(ms4[i][0] * 0.0625f);
         p[2 * i + 1] = fui(ms4[i][1] * 0.0625f);
      }
   } else {
      p = tvk_cmd_mthd_ni(cmd, S3D, NV50_3D_CB_DATA(0), 2);
      p[0] = fui(0.5f);
      p[1] = fui(0.5f);
   }
}

/* Borra dentro de un rectángulo: «mode» son los bits de CLEAR_BUFFERS (sin la capa) */
static void
tvk_clear_rect(struct tvk_cmd_buffer *cmd, const VkRect2D *r, uint32_t base_layer,
               uint32_t layer_count, uint32_t mode)
{
   uint32_t *p = tvk_cmd_mthd(cmd, S3D, NV50_3D_SCREEN_SCISSOR_HORIZ, 2);
   p[0] = r->offset.x | (r->extent.width << 16);
   p[1] = r->offset.y | (r->extent.height << 16);
   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_SCISSOR_HORIZ(0), 2);
   p[0] = (8192 << 16);
   p[1] = (8192 << 16);
   for (uint32_t l = 0; l < layer_count; l++)
      tvk_cmd_1(cmd, S3D, NV50_3D_CLEAR_BUFFERS,
                mode | ((base_layer + l) << NV50_3D_CLEAR_BUFFERS_LAYER__SHIFT));
   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_SCREEN_SCISSOR_HORIZ, 2);
   p[0] = cmd->gfx.rp.width << 16;
   p[1] = cmd->gfx.rp.height << 16;
}

static void
tvk_clear_color(struct tvk_cmd_buffer *cmd, uint32_t rt, const VkClearColorValue *c,
                const VkRect2D *r, uint32_t base_layer, uint32_t layer_count)
{
   uint32_t *p = tvk_cmd_mthd(cmd, S3D, NV50_3D_CLEAR_COLOR(0), 4);
   memcpy(p, c->float32, 16);
   tvk_clear_rect(cmd, r, base_layer, layer_count, (rt << 6) | 0x3c);
}

static void
tvk_clear_zs(struct tvk_cmd_buffer *cmd, VkImageAspectFlags aspects,
             const VkClearDepthStencilValue *v, const VkRect2D *r,
             uint32_t base_layer, uint32_t layer_count)
{
   uint32_t mode = 0;
   if (aspects & VK_IMAGE_ASPECT_DEPTH_BIT) {
      tvk_cmd_1(cmd, S3D, NV50_3D_CLEAR_DEPTH, fui(v->depth));
      mode |= NV50_3D_CLEAR_BUFFERS_Z;
   }
   if (aspects & VK_IMAGE_ASPECT_STENCIL_BIT) {
      tvk_cmd_1(cmd, S3D, NV50_3D_CLEAR_STENCIL, v->stencil & 0xff);
      mode |= NV50_3D_CLEAR_BUFFERS_S;
   }
   if (mode)
      tvk_clear_rect(cmd, r, base_layer, layer_count, mode);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdBeginRendering(VkCommandBuffer commandBuffer, const VkRenderingInfo *pInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);

   memset(&cmd->gfx.rp, 0, sizeof(cmd->gfx.rp));
   cmd->gfx.rp.active = true;
   cmd->gfx.rp.area = pInfo->renderArea;
   cmd->gfx.rp.layers = pInfo->layerCount;
   /* multiview: cada vista es la capa de su índice (layerCount no cuenta) */
   cmd->gfx.rp.view_mask = pInfo->viewMask;
   if (pInfo->viewMask)
      cmd->gfx.rp.layers = util_last_bit(pInfo->viewMask);
   cmd->gfx.rp.color_count = MIN2(pInfo->colorAttachmentCount, TVK_MAX_RTS);

   uint32_t w = UINT32_MAX, h = UINT32_MAX;
   for (uint32_t i = 0; i < cmd->gfx.rp.color_count; i++) {
      const VkRenderingAttachmentInfo *a = &pInfo->pColorAttachments[i];
      VK_FROM_HANDLE(tvk_image_view, view, a->imageView);
      cmd->gfx.rp.color[i] = view;
      if (view) {
         w = MIN2(w, view->vk.extent.width);
         h = MIN2(h, view->vk.extent.height);
         cmd->gfx.rp.ms_mode = tvk_view_image(view)->ms_mode;
         if (a->resolveMode != VK_RESOLVE_MODE_NONE && a->resolveImageView)
            cmd->gfx.rp.resolve[i] = tvk_image_view_from_handle(a->resolveImageView);
      }
   }
   const VkRenderingAttachmentInfo *zs_att = NULL;
   if (pInfo->pDepthAttachment && pInfo->pDepthAttachment->imageView)
      zs_att = pInfo->pDepthAttachment;
   else if (pInfo->pStencilAttachment && pInfo->pStencilAttachment->imageView)
      zs_att = pInfo->pStencilAttachment;
   if (zs_att) {
      VK_FROM_HANDLE(tvk_image_view, view, zs_att->imageView);
      cmd->gfx.rp.zs = view;
      /* SAMPLE_ZERO o NONE en cada aspecto (independentResolveNone): se resuelve la palabra entera y, si un aspecto
       * con los dos en el formato lleva NONE, se conserva lo que tenía el destino */
      const VkRenderingAttachmentInfo *za = pInfo->pDepthAttachment, *sa = pInfo->pStencilAttachment;
      const bool rz = za && za->imageView && za->resolveMode != VK_RESOLVE_MODE_NONE && za->resolveImageView;
      const bool rs = sa && sa->imageView && sa->resolveMode != VK_RESOLVE_MODE_NONE && sa->resolveImageView;
      if (rz || rs) {
         cmd->gfx.rp.zs_resolve = tvk_image_view_from_handle(rz ? za->resolveImageView : sa->resolveImageView);
         const VkImageAspectFlags asp = tvk_view_image(cmd->gfx.rp.zs_resolve)->vk.aspects;
         if ((asp & VK_IMAGE_ASPECT_DEPTH_BIT) && (asp & VK_IMAGE_ASPECT_STENCIL_BIT) && rz != rs)
            cmd->gfx.rp.zs_resolve_keep = rz ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
      }
      cmd->gfx.rp.ms_mode = tvk_view_image(view)->ms_mode;
      w = MIN2(w, view->vk.extent.width);
      h = MIN2(h, view->vk.extent.height);
   }
   if (w == UINT32_MAX) {
      w = pInfo->renderArea.offset.x + pInfo->renderArea.extent.width;
      h = pInfo->renderArea.offset.y + pInfo->renderArea.extent.height;
   }
   cmd->gfx.rp.width = MIN2(w, 8192);
   cmd->gfx.rp.height = MIN2(h, 8192);

   tvk_emit_framebuffer(cmd);

   /* al reanudar un render pass suspendido no se aplican los loadOp (ni al suspender los resolve) */
   cmd->gfx.rp.suspende = pInfo->flags & VK_RENDERING_SUSPENDING_BIT;
   if (pInfo->flags & VK_RENDERING_RESUMING_BIT)
      return;

   /* borrados de loadOp = CLEAR (en multiview, las capas de las vistas); el renderizado condicional no les
    * afecta */
   tvk_cond_pausa(cmd, true);
   const uint32_t layers = MAX2(pInfo->layerCount, 1);
   for (uint32_t i = 0; i < cmd->gfx.rp.color_count; i++) {
      const VkRenderingAttachmentInfo *a = &pInfo->pColorAttachments[i];
      if (!a->imageView || a->loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR)
         continue;
      if (pInfo->viewMask) {
         u_foreach_bit(v, pInfo->viewMask)
            tvk_clear_color(cmd, i, &a->clearValue.color, &pInfo->renderArea, v, 1);
      } else {
         tvk_clear_color(cmd, i, &a->clearValue.color, &pInfo->renderArea, 0, layers);
      }
   }
   VkImageAspectFlags zs_clear = 0;
   VkClearDepthStencilValue zs_value = { 0 };
   if (pInfo->pDepthAttachment && pInfo->pDepthAttachment->imageView &&
       pInfo->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) {
      zs_clear |= VK_IMAGE_ASPECT_DEPTH_BIT;
      zs_value.depth = pInfo->pDepthAttachment->clearValue.depthStencil.depth;
   }
   if (pInfo->pStencilAttachment && pInfo->pStencilAttachment->imageView &&
       pInfo->pStencilAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) {
      zs_clear |= VK_IMAGE_ASPECT_STENCIL_BIT;
      zs_value.stencil = pInfo->pStencilAttachment->clearValue.depthStencil.stencil;
   }
   if (zs_clear && pInfo->viewMask) {
      u_foreach_bit(v, pInfo->viewMask)
         tvk_clear_zs(cmd, zs_clear, &zs_value, &pInfo->renderArea, v, 1);
   } else if (zs_clear) {
      tvk_clear_zs(cmd, zs_clear, &zs_value, &pInfo->renderArea, 0, layers);
   }
   tvk_cond_pausa(cmd, false);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdEndRendering(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   cmd->gfx.rp.active = false;
   tvk_cmd_serialize(cmd);
   if (cmd->gfx.rp.suspende)
      return;

   /* resolución de los adjuntos con muestras (área de render, todas las capas) */
   bool hubo = false;
   for (uint32_t i = 0; i < cmd->gfx.rp.color_count; i++) {
      struct tvk_image_view *s = cmd->gfx.rp.color[i], *d = cmd->gfx.rp.resolve[i];
      if (!s || !d)
         continue;
      const VkRect2D *a = &cmd->gfx.rp.area;
      for (uint32_t l = 0; l < MAX2(cmd->gfx.rp.layers, 1); l++)
         if (!cmd->gfx.rp.view_mask || (cmd->gfx.rp.view_mask & (1u << l)))
            tvk_resolve(cmd, tvk_view_image(s), s->vk.base_mip_level, s->vk.base_array_layer + l, a->offset,
                     tvk_view_image(d), d->vk.base_mip_level, d->vk.base_array_layer + l, a->offset, a->extent);
      hubo = true;
   }
   if (cmd->gfx.rp.zs && cmd->gfx.rp.zs_resolve) {
      struct tvk_image_view *s = cmd->gfx.rp.zs, *d = cmd->gfx.rp.zs_resolve;
      const VkRect2D *a = &cmd->gfx.rp.area;
      const VkImageAspectFlags keep = cmd->gfx.rp.zs_resolve_keep;
      for (uint32_t l = 0; l < MAX2(cmd->gfx.rp.layers, 1); l++)
         if (!cmd->gfx.rp.view_mask || (cmd->gfx.rp.view_mask & (1u << l))) {
            struct tvk_image *di = tvk_view_image(d);
            const uint32_t dl = d->vk.base_mip_level, dc = d->vk.base_array_layer + l;
            uint64_t tmp = 0;
            if (keep) {
               tvk_cmd_serialize(cmd);
               tmp = tvk_zs_guardar(cmd, di, dl, dc, a->offset, a->extent);
            }
            tvk_resolve(cmd, tvk_view_image(s), s->vk.base_mip_level, s->vk.base_array_layer + l, a->offset,
                        di, dl, dc, a->offset, a->extent);
            if (keep) {
               tvk_cmd_serialize(cmd);
               tvk_zs_restaurar(cmd, di, dl, dc, a->offset, a->extent, keep, tmp);
            }
         }
      hubo = true;
   }
   if (hubo)
      tvk_cmd_serialize(cmd);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdClearAttachments(VkCommandBuffer commandBuffer, uint32_t attachmentCount,
                        const VkClearAttachment *pAttachments, uint32_t rectCount,
                        const VkClearRect *pRects)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   for (uint32_t a = 0; a < attachmentCount; a++) {
      const VkClearAttachment *att = &pAttachments[a];
      for (uint32_t r = 0; r < rectCount; r++) {
         /* multiview: las capas del rectángulo no cuentan, se borran las de las vistas */
         const uint32_t vm = cmd->gfx.rp.view_mask ? cmd->gfx.rp.view_mask : 1;
         u_foreach_bit(v, vm) {
            const uint32_t base = cmd->gfx.rp.view_mask ? v : pRects[r].baseArrayLayer;
            const uint32_t count = cmd->gfx.rp.view_mask ? 1 : pRects[r].layerCount;
            if (att->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
               if (att->colorAttachment < cmd->gfx.rp.color_count &&
                   cmd->gfx.rp.color[att->colorAttachment])
                  tvk_clear_color(cmd, att->colorAttachment, &att->clearValue.color, &pRects[r].rect, base, count);
            } else if (cmd->gfx.rp.zs) {
               tvk_clear_zs(cmd, att->aspectMask, &att->clearValue.depthStencil, &pRects[r].rect, base, count);
            }
         }
      }
   }
}

/* ---- Buffers de vértices e índices ---- */

VKAPI_ATTR void VKAPI_CALL
tvk_CmdBindVertexBuffers2(VkCommandBuffer commandBuffer, uint32_t firstBinding,
                          uint32_t bindingCount, const VkBuffer *pBuffers,
                          const VkDeviceSize *pOffsets, const VkDeviceSize *pSizes,
                          const VkDeviceSize *pStrides)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);

   if (pStrides)
      vk_cmd_set_vertex_binding_strides(&cmd->vk, firstBinding, bindingCount, pStrides);

   for (uint32_t i = 0; i < bindingCount; i++) {
      uint32_t b = firstBinding + i;
      if (b >= TVK_MAX_VBS)
         break;
      VK_FROM_HANDLE(tvk_buffer, buf, pBuffers[i]);
      if (!buf) {
         cmd->gfx.vb[b].addr = 0;
         cmd->gfx.vb[b].size = 0;
         cmd->gfx.vb[b].bo = NULL;
         continue;
      }
      uint64_t size = vk_buffer_range(&buf->vk, pOffsets[i],
                                      pSizes ? pSizes[i] : VK_WHOLE_SIZE);
      cmd->gfx.vb[b].addr = buf->addr + pOffsets[i];
      cmd->gfx.vb[b].size = size;
      cmd->gfx.vb[b].bo = &buf->mem->bo;
   }
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdBindIndexBuffer2KHR(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
                           VkDeviceSize size, VkIndexType indexType)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_buffer, buf, buffer);
   if (!buf) {
      cmd->gfx.ib.bo = NULL;
      return;
   }
   cmd->gfx.ib.bo = &buf->mem->bo;
   cmd->gfx.ib.offset = buf->offset + offset;
   cmd->gfx.ib.addr = buf->addr + offset;
   cmd->gfx.ib.size = indexType == VK_INDEX_TYPE_UINT8_KHR ? 1 :
                      indexType == VK_INDEX_TYPE_UINT16 ? 2 : 4;
}

/* ---- Estado ---- */

static uint32_t
tvk_blend_factor(uint8_t f)
{
   switch ((VkBlendFactor)f) {
   case VK_BLEND_FACTOR_ZERO: return NV50_BLEND_FACTOR_ZERO;
   case VK_BLEND_FACTOR_ONE: return NV50_BLEND_FACTOR_ONE;
   case VK_BLEND_FACTOR_SRC_COLOR: return NV50_BLEND_FACTOR_SRC_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return NV50_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
   case VK_BLEND_FACTOR_DST_COLOR: return NV50_BLEND_FACTOR_DST_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return NV50_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
   case VK_BLEND_FACTOR_SRC_ALPHA: return NV50_BLEND_FACTOR_SRC_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA: return NV50_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
   case VK_BLEND_FACTOR_DST_ALPHA: return NV50_BLEND_FACTOR_DST_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return NV50_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
   case VK_BLEND_FACTOR_CONSTANT_COLOR: return NV50_BLEND_FACTOR_CONSTANT_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR: return NV50_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
   case VK_BLEND_FACTOR_CONSTANT_ALPHA: return NV50_BLEND_FACTOR_CONSTANT_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA: return NV50_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
   case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: return NV50_BLEND_FACTOR_SRC_ALPHA_SATURATE;
   case VK_BLEND_FACTOR_SRC1_COLOR: return NV50_BLEND_FACTOR_SRC1_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR: return NV50_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
   case VK_BLEND_FACTOR_SRC1_ALPHA: return NV50_BLEND_FACTOR_SRC1_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA: return NV50_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
   default: return NV50_BLEND_FACTOR_ZERO;
   }
}

static uint32_t
tvk_blend_op(VkBlendOp op)
{
   switch (op) {
   case VK_BLEND_OP_SUBTRACT: return 0x800a;
   case VK_BLEND_OP_REVERSE_SUBTRACT: return 0x800b;
   case VK_BLEND_OP_MIN: return 0x8007;
   case VK_BLEND_OP_MAX: return 0x8008;
   default: return 0x8006;
   }
}

static uint32_t
tvk_stencil_op(uint8_t op)
{
   static const uint32_t ops[] = {
      0x1e00, 0x0000, 0x1e01, 0x1e02, 0x1e03, 0x150a, 0x8507, 0x8508,
   };
   return ops[op & 7];
}

/* VkCompareOp tiene el mismo orden que las funciones de OpenGL (0x200 = NEVER) */
static uint32_t
tvk_compare_op(uint32_t op)
{
   return 0x200 + (op & 7);
}

static void
tvk_emit_raster(struct tvk_cmd_buffer *cmd, const struct vk_dynamic_graphics_state *dyn)
{
   const struct vk_rasterization_state *rs = &dyn->rs;
   uint32_t *p;

   tvk_cmd_1(cmd, S3D, NV50_3D_RASTERIZE_ENABLE, !rs->rasterizer_discard_enable);

   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_CULL_FACE_ENABLE, 3);
   p[0] = (rs->cull_mode & VK_CULL_MODE_FRONT_AND_BACK) != 0;
   /* El hardware mide el giro en coordenadas de ventana tal como salen de nuestro viewport (Y hacia
    * abajo, como Vulkan): el sentido es el mismo (comprobado con vkcube y pruebas/triangulo cara_*) */
   p[1] = rs->front_face == VK_FRONT_FACE_COUNTER_CLOCKWISE ? NV50_3D_FRONT_FACE_CCW
                                                           : NV50_3D_FRONT_FACE_CW;
   switch (rs->cull_mode & VK_CULL_MODE_FRONT_AND_BACK) {
   case VK_CULL_MODE_FRONT_BIT: p[2] = NV50_3D_CULL_FACE_FRONT; break;
   case VK_CULL_MODE_FRONT_AND_BACK: p[2] = NV50_3D_CULL_FACE_FRONT_AND_BACK; break;
   default: p[2] = NV50_3D_CULL_FACE_BACK; break;
   }

   uint32_t mode = rs->polygon_mode == VK_POLYGON_MODE_POINT ? 0x1b00 :
                   rs->polygon_mode == VK_POLYGON_MODE_LINE ? 0x1b01 : 0x1b02;
   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_POLYGON_MODE_FRONT, 3);
   p[0] = mode;
   p[1] = mode;
   p[2] = 0;
   tvk_cmd_1(cmd, S3D, NV50_3D_SHADE_MODEL, NV50_3D_SHADE_MODEL_SMOOTH);
   tvk_cmd_1(cmd, S3D, NV50_3D_PROVOKING_VERTEX_LAST,
             rs->provoking_vertex == VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT);
   tvk_cmd_1(cmd, S3D, NV50_3D_LINE_WIDTH, fui(rs->line.width));
   /* line_rasterization: Bresenham es lo normal de nv50 (sin suavizado); suave con LINE_SMOOTH; punteado como GL
    * (el registro lleva el factor menos uno) */
   tvk_cmd_1(cmd, S3D, NV50_3D_LINE_SMOOTH_ENABLE,
             rs->line.mode == VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_KHR);
   tvk_cmd_1(cmd, S3D, NV50_3D_LINE_STIPPLE_ENABLE, rs->line.stipple.enable);
   if (rs->line.stipple.enable)
      tvk_cmd_1(cmd, S3D, NV50_3D_LINE_STIPPLE,
                ((uint32_t)rs->line.stipple.pattern << 8) | (CLAMP(rs->line.stipple.factor, 1, 256) - 1));

   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_POLYGON_OFFSET_POINT_ENABLE, 3);
   p[0] = p[1] = p[2] = rs->depth_bias.enable;
   if (rs->depth_bias.enable) {
      tvk_cmd_1(cmd, S3D, NV50_3D_POLYGON_OFFSET_FACTOR, fui(rs->depth_bias.slope_factor));
      tvk_cmd_1(cmd, S3D, NV50_3D_POLYGON_OFFSET_UNITS, fui(rs->depth_bias.constant_factor * 2.0f));
      tvk_cmd_1(cmd, S3D, NV50_3D_POLYGON_OFFSET_CLAMP, fui(rs->depth_bias.clamp));
   }

   uint32_t clip = NV50_3D_VIEW_VOLUME_CLIP_CTRL_UNK7 | NV50_3D_VIEW_VOLUME_CLIP_CTRL_UNK12_UNK1;
   /* sin recorte de profundidad = fijarla (como nv50 en GL: el hardware no separa las dos cosas); con recorte, el
    * clamp no cambia nada salvo con el depth bias */
   if (!vk_rasterization_state_depth_clip_enable(rs))
      clip |= NV50_3D_VIEW_VOLUME_CLIP_CTRL_DEPTH_CLAMP_NEAR |
              NV50_3D_VIEW_VOLUME_CLIP_CTRL_DEPTH_CLAMP_FAR;
   tvk_cmd_1(cmd, S3D, NV50_3D_VIEW_VOLUME_CLIP_CTRL, clip);
   tvk_cmd_1(cmd, S3D, NV50_3D_DEPTH_CLIP_NEGATIVE_Z, 1);   /* z de 0 a 1, como Vulkan */
   tvk_cmd_1(cmd, S3D, NV50_3D_PIXEL_CENTER_INTEGER, 0);
}

static void
tvk_emit_viewport(struct tvk_cmd_buffer *cmd, const struct vk_dynamic_graphics_state *dyn)
{
   uint32_t *p;

   /* varios viewports: el GS elige uno con gl_ViewportIndex (enlace: GP_VIEWPORT_ID_ENABLE) */
   for (uint32_t i = 0; i < MAX2(dyn->vp.viewport_count, 1); i++) {
      const VkViewport *vp = &dyn->vp.viewports[i];
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_VIEWPORT_TRANSLATE_X(i), 3);
      p[0] = fui(vp->x + vp->width * 0.5f);
      p[1] = fui(vp->y + vp->height * 0.5f);
      p[2] = fui(vp->minDepth);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_VIEWPORT_SCALE_X(i), 3);
      p[0] = fui(vp->width * 0.5f);
      p[1] = fui(vp->height * 0.5f);
      p[2] = fui(vp->maxDepth - vp->minDepth);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_DEPTH_RANGE_NEAR(i), 2);
      p[0] = fui(MIN2(vp->minDepth, vp->maxDepth));
      p[1] = fui(MAX2(vp->minDepth, vp->maxDepth));
   }

   for (uint32_t i = 0; i < MAX2(dyn->vp.scissor_count, 1); i++) {
      const VkRect2D *s = &dyn->vp.scissors[i];
      uint32_t minx = MIN2(MAX2(s->offset.x, 0), 8192);
      uint32_t miny = MIN2(MAX2(s->offset.y, 0), 8192);
      uint32_t maxx = MIN2((uint64_t)minx + s->extent.width, 8192);
      uint32_t maxy = MIN2((uint64_t)miny + s->extent.height, 8192);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_SCISSOR_HORIZ(i), 2);
      p[0] = (maxx << 16) | minx;
      p[1] = (maxy << 16) | miny;
   }
}

static void
tvk_emit_zsa(struct tvk_cmd_buffer *cmd, const struct vk_dynamic_graphics_state *dyn)
{
   const struct vk_depth_stencil_state *ds = &dyn->ds;
   const bool has_z = cmd->gfx.rp.zs != NULL;
   const bool has_s = has_z && (tvk_view_image(cmd->gfx.rp.zs)->fmt->flags & TVK_FMT_STENCIL);
   uint32_t *p;

   tvk_cmd_1(cmd, S3D, NV50_3D_DEPTH_WRITE_ENABLE, has_z && ds->depth.test_enable &&
                                                   ds->depth.write_enable);
   tvk_cmd_1(cmd, S3D, NV50_3D_DEPTH_TEST_ENABLE, has_z && ds->depth.test_enable);
   if (has_z && ds->depth.test_enable)
      tvk_cmd_1(cmd, S3D, NV50_3D_DEPTH_TEST_FUNC, tvk_compare_op(ds->depth.compare_op));
   if (has_z && ds->depth.bounds_test.enable) {
      tvk_cmd_1(cmd, S3D, NV50_3D_DEPTH_BOUNDS_EN, 1);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_DEPTH_BOUNDS(0), 2);
      p[0] = fui(ds->depth.bounds_test.min);
      p[1] = fui(ds->depth.bounds_test.max);
   } else {
      tvk_cmd_1(cmd, S3D, NV50_3D_DEPTH_BOUNDS_EN, 0);
   }

   if (has_s && ds->stencil.test_enable) {
      const struct vk_stencil_test_face_state *f = &ds->stencil.front, *b = &ds->stencil.back;
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_STENCIL_ENABLE, 5);
      p[0] = 1;
      p[1] = tvk_stencil_op(f->op.fail);
      p[2] = tvk_stencil_op(f->op.depth_fail);
      p[3] = tvk_stencil_op(f->op.pass);
      p[4] = tvk_compare_op(f->op.compare);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_STENCIL_FRONT_FUNC_REF, 3);
      p[0] = f->reference;
      p[1] = f->write_mask;
      p[2] = f->compare_mask;
      tvk_cmd_1(cmd, S3D, NV50_3D_STENCIL_TWO_SIDE_ENABLE, 1);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_STENCIL_BACK_OP_FAIL, 4);
      p[0] = tvk_stencil_op(b->op.fail);
      p[1] = tvk_stencil_op(b->op.depth_fail);
      p[2] = tvk_stencil_op(b->op.pass);
      p[3] = tvk_compare_op(b->op.compare);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_STENCIL_BACK_FUNC_REF, 3);
      p[0] = b->reference;
      p[1] = b->write_mask;
      p[2] = b->compare_mask;
   } else {
      tvk_cmd_1(cmd, S3D, NV50_3D_STENCIL_ENABLE, 0);
      tvk_cmd_1(cmd, S3D, NV50_3D_STENCIL_TWO_SIDE_ENABLE, 0);
   }
}

static void
tvk_emit_blend(struct tvk_cmd_buffer *cmd, const struct vk_dynamic_graphics_state *dyn)
{
   const struct vk_color_blend_state *cb = &dyn->cb;
   uint32_t *p;

   tvk_cmd_1(cmd, S3D, NV50_3D_BLEND_INDEPENDENT, 1);
   tvk_cmd_1(cmd, S3D, NV50_3D_COLOR_MASK_COMMON, 0);
   tvk_cmd_1(cmd, S3D, NV50_3D_BLEND_ENABLE_COMMON, 0);

   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_BLEND_ENABLE(0), 8);
   for (uint32_t i = 0; i < 8; i++)
      p[i] = i < cb->attachment_count && cb->attachments[i].blend_enable;
   for (uint32_t i = 0; i < MIN2(cb->attachment_count, 8); i++) {
      const struct vk_color_blend_attachment_state *a = &cb->attachments[i];
      if (!a->blend_enable)
         continue;
      p = tvk_cmd_mthd(cmd, S3D, NVA3_3D_IBLEND_EQUATION_RGB(i), 6);
      p[0] = tvk_blend_op(a->color_blend_op);
      p[1] = tvk_blend_factor(a->src_color_blend_factor);
      p[2] = tvk_blend_factor(a->dst_color_blend_factor);
      p[3] = tvk_blend_op(a->alpha_blend_op);
      p[4] = tvk_blend_factor(a->src_alpha_blend_factor);
      p[5] = tvk_blend_factor(a->dst_alpha_blend_factor);
   }

   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_COLOR_MASK(0), 8);
   for (uint32_t i = 0; i < 8; i++) {
      uint32_t m = 0;
      if (i < cb->attachment_count && (cb->color_write_enables & (1u << i))) {
         uint8_t w = cb->attachments[i].write_mask;
         m = ((w & 1) ? 0x0001 : 0) | ((w & 2) ? 0x0010 : 0) |
             ((w & 4) ? 0x0100 : 0) | ((w & 8) ? 0x1000 : 0);
      }
      p[i] = m;
   }
   if (cb->logic_op_enable) {
      /* el orden de VkLogicOp es el de GL (0x1500 + n) */
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_LOGIC_OP_ENABLE, 2);
      p[0] = 1;
      p[1] = NV50_3D_LOGIC_OP_CLEAR + cb->logic_op;
   } else {
      tvk_cmd_1(cmd, S3D, NV50_3D_LOGIC_OP_ENABLE, 0);
   }
   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_BLEND_COLOR(0), 4);
   for (uint32_t i = 0; i < 4; i++)
      p[i] = fui(cb->blend_constants[i]);
   /* muestras: máscara (repetida en los 4 cuadrantes, como nv50), alfa a cobertura / a uno */
   const bool ms = dyn->ms.rasterization_samples > 1;
   /* sin MULTISAMPLE_ENABLE el hardware no hace caso de ALPHA_TO_ONE (prueba muestras alfa_uno_1) */
   tvk_cmd_1(cmd, S3D, NV50_3D_MULTISAMPLE_ENABLE, ms || dyn->ms.alpha_to_one_enable);
   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_MSAA_MASK(0), 4);
   for (uint32_t i = 0; i < 4; i++)
      p[i] = dyn->ms.sample_mask & 0xffff;
   tvk_cmd_1(cmd, S3D, NV50_3D_MULTISAMPLE_CTRL,
             (ms && dyn->ms.alpha_to_coverage_enable ? NV50_3D_MULTISAMPLE_CTRL_ALPHA_TO_COVERAGE : 0) |
             (dyn->ms.alpha_to_one_enable ? NV50_3D_MULTISAMPLE_CTRL_ALPHA_TO_ONE : 0));
}

/* Atributos: cada uno con su propio flujo de lectura (como nv50), dirección = buffer + offset */
static void
tvk_emit_vertex_input(struct tvk_cmd_buffer *cmd, const struct vk_dynamic_graphics_state *dyn)
{
   const struct vk_vertex_input_state *vi = dyn->vi;
   uint32_t *p;

   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_VERTEX_ARRAY_ATTRIB(0), 16);
   for (uint32_t i = 0; i < 16; i++) {
      const struct tvk_format *f = NULL;
      if (vi->attributes_valid & (1u << i))
         f = tvk_format(vi->attributes[i].format);
      if (f && f->vtx)
         p[i] = f->vtx | i;
      else
         p[i] = NV50_3D_VERTEX_ARRAY_ATTRIB_TYPE_FLOAT |
                NV50_3D_VERTEX_ARRAY_ATTRIB_FORMAT_32_32_32_32 |
                NV50_3D_VERTEX_ARRAY_ATTRIB_CONST;
   }

   for (uint32_t i = 0; i < 16; i++) {
      if (!(vi->attributes_valid & (1u << i))) {
         tvk_cmd_1(cmd, S3D, NV50_3D_VERTEX_ARRAY_FETCH(i), 0);
         continue;
      }
      const struct vk_vertex_attribute_state *a = &vi->attributes[i];
      uint32_t b = a->binding;
      if (b >= TVK_MAX_VBS || !cmd->gfx.vb[b].bo) {
         tvk_cmd_1(cmd, S3D, NV50_3D_VERTEX_ARRAY_FETCH(i), 0);
         continue;
      }
      tvk_cmd_ref_bo(cmd, cmd->gfx.vb[b].bo, false);
      uint64_t addr = cmd->gfx.vb[b].addr + a->offset;
      uint64_t limit = cmd->gfx.vb[b].addr + MAX2(cmd->gfx.vb[b].size, 1) - 1;
      uint32_t stride = dyn->vi_binding_strides[b];
      bool inst = vi->bindings[b].input_rate == VK_VERTEX_INPUT_RATE_INSTANCE;

      tvk_cmd_1(cmd, S3D, NV50_3D_VERTEX_ARRAY_PER_INSTANCE(i), inst);
      /* el divisor se queda en el registro: hay que escribirlo siempre (como nv50 gallium) */
      if (inst) {
         p = tvk_cmd_mthd(cmd, S3D, NV50_3D_VERTEX_ARRAY_FETCH(i), 4);
         /* divisor 0 (todas las instancias leen la de firstInstance): uno que no se alcanza */
         p[3] = vi->bindings[b].divisor ? vi->bindings[b].divisor : UINT32_MAX;
      } else {
         p = tvk_cmd_mthd(cmd, S3D, NV50_3D_VERTEX_ARRAY_FETCH(i), 3);
      }
      p[0] = NV50_3D_VERTEX_ARRAY_FETCH_ENABLE | stride;
      p[1] = addr >> 32;
      p[2] = addr;
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_VERTEX_ARRAY_LIMIT_HIGH(i), 2);
      p[0] = limit >> 32;
      p[1] = limit;
   }
}

/* ---- Programas y enlace VP → FP (nv50_shader_state.c) ---- */

static int
tvk_vec4_map(uint8_t *map, int mid, uint32_t lin[4],
             const struct tvk_varying *in, const struct tvk_varying *out)
{
   uint8_t mv = out->mask, mf = in->mask, oid = out->hw;
   for (int c = 0; c < 4; ++c) {
      if (mf & 1) {
         if (in->linear)
            lin[mid / 32] |= 1u << (mid % 32);
         if (mv & 1)
            map[mid] = oid;
         else if (c == 3)
            map[mid] |= 1;
         ++mid;
      }
      oid += mv & 1;
      mf >>= 1;
      mv >>= 1;
   }
   return mid;
}

/* Entradas del GP desde las salidas del VP (nv50_vp_gp_mapping) */
static void
tvk_emit_vp_gp_map(struct tvk_cmd_buffer *cmd, const struct tvk_gfx_prog *vp, const struct tvk_gfx_prog *gp)
{
   uint8_t map[64] = { 0 };
   int m = 0;
   for (int i = 0; i < gp->in_nr; ++i) {
      uint8_t oid = 0, mv = 0, mg = gp->in[i].mask;
      for (int j = 0; j < vp->out_nr; ++j)
         if (vp->out[j].sn == gp->in[i].sn && vp->out[j].si == gp->in[i].si) {
            mv = vp->out[j].mask;
            oid = vp->out[j].hw;
            break;
         }
      for (int c = 0; c < 4; ++c, mv >>= 1, mg >>= 1) {
         if (mg & mv & 1)
            map[m++] = oid;
         else if (mg & 1)
            map[m++] = c == 3 ? 0x41 : 0x40;
         oid += mv & 1;
      }
   }
   if (!m)
      map[m++] = 0;
   const int n = (m + 3) / 4;
   tvk_cmd_1(cmd, S3D, NV50_3D_VP_RESULT_MAP_SIZE, m);
   uint32_t *p = tvk_cmd_mthd(cmd, S3D, NV50_3D_VP_RESULT_MAP(0), n);
   memcpy(p, map, n * 4);
}

/* Salidas de la última etapa antes del rasterizado (VP o GP) → entradas del FP (nv50_fp_linkage_validate) */
static void
tvk_emit_linkage(struct tvk_cmd_buffer *cmd, const struct tvk_gfx_prog *vp,
                 const struct tvk_gfx_prog *fp, bool gp, bool points, bool xfb)
{
   struct tvk_varying dummy = { 0 };
   uint32_t interp = fp->interp, colors = fp->colors, psiz = 0, primid = 0, layerid = 0, viewportid = 0;
   uint32_t lin[4] = { 0 }, pntc[8] = { 0 };
   uint8_t map[64];
   int m, n, i;

   memset(map, gp ? 0x80 : 0x40, sizeof(map));
   dummy.mask = 0xf;   /* todas las componentes de la posición */
   m = tvk_vec4_map(map, 0, lin, &dummy, &vp->out[0]);
   /* distancias de recorte y eliminación, detrás de la posición (nv50_fp_linkage_validate) */
   const uint32_t clpd_nr = util_last_bit(vp->clip_enable | vp->cull_enable);
   for (uint32_t c = 0; c < clpd_nr; ++c)
      map[m++] = vp->clpd[c / 4] + (c % 4);
   colors |= m << 8;   /* BFC0 */
   dummy.mask = 0;
   colors += m - 4;    /* FFC0 */
   interp |= m << 8;   /* donde empiezan las entradas normales del FP */

   for (i = 0; i < fp->in_nr; ++i) {
      for (n = 0; n < vp->out_nr; ++n)
         if (vp->out[n].sn == fp->in[i].sn && vp->out[n].si == fp->in[i].si)
            break;
      if (fp->in[i].sn == TGSI_SEMANTIC_PRIMID)
         primid = m;
      else if (fp->in[i].sn == TGSI_SEMANTIC_LAYER)
         layerid = m;
      else if (fp->in[i].sn == TGSI_SEMANTIC_VIEWPORT_INDEX)
         viewportid = m;
      if (fp->in[i].sn == 20 /* TGSI_SEMANTIC_PCOORD */ && points) {
         /* gl_PointCoord: el hardware sustituye esas componentes por la coordenada del sprite */
         int mm = m;
         for (int c = 0; c < 4; ++c)
            if (fp->in[i].mask & (1 << c)) {
               pntc[mm / 8] |= (c + 1) << ((mm % 8) * 4);
               ++mm;
            }
      }
      m = tvk_vec4_map(map, m, lin, &fp->in[i], n < vp->out_nr ? &vp->out[n] : &dummy);
   }
   /* gl_Layer / gl_ViewportIndex: el hardware los busca en el mapa aunque el FP no los lea */
   if (vp->has_layer && !layerid) {
      layerid = m;
      map[m++] = vp->layerid;
   }
   if (vp->has_viewport && !viewportid) {
      viewportid = m;
      map[m++] = vp->viewportid;
   }
   if (points && vp->psiz < 0x40) {
      psiz = (m << 4) | 1;
      map[m++] = vp->psiz;
   }
   /* transform feedback: cada atributo i se saca de la posición c del mapa que lleva su registro
    * (si el FP no lo usa, se añade) */
   uint8_t so_map[128] = { 0 };
   if (xfb && vp->so_ctrl) {
      for (i = 0; i < vp->so_map_size; ++i) {
         if (vp->so_map[i] == 0xff)
            continue;
         int c;
         for (c = 0; c < m; ++c)
            if (map[c] == vp->so_map[i] && !so_map[c])
               break;
         if (c == m) {
            if (m == 64)
               break;
            map[m++] = vp->so_map[i];
         }
         so_map[c] = 0x80 | i;
      }
   }
   n = (m + 3) / 4;

   uint32_t *p;
   if (gp) {
      tvk_cmd_1(cmd, S3D, NV50_3D_GP_RESULT_MAP_SIZE, m);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_GP_RESULT_MAP(0), n);
   } else {
      tvk_cmd_1(cmd, S3D, NV50_3D_VP_GP_BUILTIN_ATTR_EN, vp->attrs[2] | fp->attrs[2]);
      tvk_cmd_1(cmd, S3D, NV50_3D_SEMANTIC_PRIM_ID, primid);
      tvk_cmd_1(cmd, S3D, NV50_3D_VP_RESULT_MAP_SIZE, m);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_VP_RESULT_MAP(0), n);
   }
   memcpy(p, map, n * 4);
   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_GP_VIEWPORT_ID_ENABLE, 5);
   p[0] = vp->has_viewport;
   p[1] = colors;
   p[2] = (clpd_nr << 8) | 4;
   p[3] = layerid;
   p[4] = psiz;
   tvk_cmd_1(cmd, S3D, NV50_3D_SEMANTIC_VIEWPORT, viewportid);
   tvk_cmd_1(cmd, S3D, NV50_3D_LAYER, vp->has_layer << 16);
   tvk_cmd_1(cmd, S3D, NV50_3D_FP_INTERPOLANT_CTRL, interp);
   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_NOPERSPECTIVE_BITMAP(0), 4);
   memcpy(p, lin, 16);
   tvk_cmd_1(cmd, S3D, NV50_3D_GP_ENABLE, gp);
   if (xfb && vp->so_ctrl) {
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_STRMOUT_MAP(0), n);
      memcpy(p, so_map, n * 4);
   }
   tvk_cmd_1(cmd, S3D, NV50_3D_CLIP_DISTANCE_ENABLE, vp->clip_enable | vp->cull_enable);
   tvk_cmd_1(cmd, S3D, NV50_3D_CLIP_DISTANCE_MODE, vp->clip_mode);
   tvk_cmd_1(cmd, S3D, NV50_3D_POINT_SPRITE_ENABLE, points);
   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_POINT_COORD_REPLACE_MAP(0), 8);
   memcpy(p, pntc, 32);
}

static void
tvk_emit_programs(struct tvk_cmd_buffer *cmd, bool points)
{
   const struct tvk_shader *vs = cmd->gfx.vs, *gs = cmd->gfx.gs, *fs = cmd->gfx.fs;
   uint32_t *p;

   tvk_cmd_1(cmd, S3D, NV50_3D_CODE_CB_FLUSH, 0);

   p = tvk_cmd_mthd(cmd, S3D, NV50_3D_VP_ATTR_EN(0), 2);
   p[0] = vs->gfx.attrs[0];
   p[1] = vs->gfx.attrs[1];
   tvk_cmd_1(cmd, S3D, NV50_3D_VP_REG_ALLOC_RESULT, vs->gfx.max_out);
   tvk_cmd_1(cmd, S3D, NV50_3D_VP_REG_ALLOC_TEMP, vs->max_gpr);
   tvk_cmd_1(cmd, S3D, NV50_3D_VP_START_ID, vs->code_base);

   if (gs) {
      tvk_cmd_1(cmd, S3D, NV50_3D_GP_REG_ALLOC_TEMP, gs->max_gpr);
      tvk_cmd_1(cmd, S3D, NV50_3D_GP_REG_ALLOC_RESULT, gs->gfx.max_out);
      tvk_cmd_1(cmd, S3D, NV50_3D_GP_OUTPUT_PRIMITIVE_TYPE, gs->gfx.gp_prim);
      tvk_cmd_1(cmd, S3D, NV50_3D_GP_VERTEX_OUTPUT_COUNT, gs->gfx.gp_vert_count);
      tvk_cmd_1(cmd, S3D, NV50_3D_GP_START_ID, gs->code_base);
      tvk_cmd_1(cmd, S3D, NV50_3D_VP_GP_BUILTIN_ATTR_EN, vs->gfx.attrs[2] | gs->gfx.attrs[2]);
      tvk_emit_vp_gp_map(cmd, &vs->gfx, &gs->gfx);
   }

   tvk_cmd_1(cmd, S3D, NV50_3D_FP_REG_ALLOC_TEMP, fs->max_gpr);
   tvk_cmd_1(cmd, S3D, NV50_3D_FP_RESULT_COUNT, fs->gfx.max_out);
   tvk_cmd_1(cmd, S3D, NV50_3D_FP_CONTROL, fs->gfx.fp_flags[0]);
   tvk_cmd_1(cmd, S3D, NV50_3D_FP_CTRL_UNK196C, fs->gfx.fp_flags[1]);
   tvk_cmd_1(cmd, S3D, NV50_3D_FP_START_ID, fs->code_base);
   /* sombreado por muestra (nv50_validate_min_samples y nv50_fragprog_validate) */
   const uint32_t raster = MAX2(cmd->vk.dynamic_graphics_state.ms.rasterization_samples, 1);
   uint32_t samples = 0;
   if (raster > 1) {
      if (fs->gfx.fp_ms & TVK_FP_PER_SAMPLE)
         samples = raster;
      else if (fs->gfx.min_sample_shading > 0.0f)
         samples = util_next_power_of_two(MIN2((uint32_t)ceilf(fs->gfx.min_sample_shading * raster), raster));
   }
   tvk_cmd_1(cmd, S3D, NVA3_3D_SAMPLE_SHADING, samples > 1 ? samples | NVA3_3D_SAMPLE_SHADING_ENABLE : 1);
   tvk_cmd_1(cmd, S3D, NVA3_3D_FP_MULTISAMPLE,
             (samples > 1 || (fs->gfx.fp_ms & TVK_FP_SAMPLE_MASK)) ?
             NVA3_3D_FP_MULTISAMPLE_FORCE_PER_SAMPLE |
             ((fs->gfx.fp_ms & TVK_FP_SAMPLE_MASK) ? NVA3_3D_FP_MULTISAMPLE_EXPORT_SAMPLE_MASK : 0) : 0);

   tvk_emit_linkage(cmd, gs ? &gs->gfx : &vs->gfx, &fs->gfx, gs != NULL, points, cmd->gfx.xfb.active);
}

/* UBO (buffers 64+j para vértices, 80+j para fragmentos), constantes de empuje y texturas */
/* Descriptor de imagen o sampler (un sampler suelto no tiene BO: tvk_cmd_slot_desc no sirve) */
static const struct tvk_descriptor *
tvk_slot_image_desc(const struct tvk_desc_state *ds, const struct tvk_slot *slot)
{
   const struct tvk_descriptor_set *set = ds->sets[slot->set];
   if (!set || slot->desc_index >= set->layout->desc_count)
      return NULL;
   return &set->desc[slot->desc_index];
}

/* Texturas y samplers de un shader. stage: etapa del hardware (0 VP, 1 GP, 2 FP; 3 cálculo, en el objeto de
 * cálculo, que tiene sus propios métodos y una sola etapa) */
void
tvk_emit_textures(struct tvk_cmd_buffer *cmd, const struct tvk_shader *sh, const struct tvk_desc_state *ds,
                  unsigned stage)
{
   struct tvk_device *dev = container_of(cmd->vk.base.device, struct tvk_device, vk);
   const bool cp = stage == 3;
   const unsigned subc = cp ? TVK_SUBC_CP : S3D;
   const uint32_t cb_addr = cp ? NV50_COMPUTE_CB_ADDR : NV50_3D_CB_ADDR;
   const uint32_t cb_data = cp ? NV50_COMPUTE_CB_DATA(0) : NV50_3D_CB_DATA(0);
   const uint32_t bind_tic = cp ? NV50_COMPUTE_BIND_TIC : NV50_3D_BIND_TIC(stage);
   const uint32_t bind_tsc = cp ? NV50_COMPUTE_BIND_TSC : NV50_3D_BIND_TSC(stage);
   uint32_t *p;

   /* imágenes con muestras: (ms_x, ms_y) de cada unidad en AUX para texelFetch (el compilador las busca
    * en suInfoBase + 2·16·8 por etapa anterior: el FP va tras el VP y el GP) */
   bool hay_ms = false;
   uint32_t ms_info[2 * TVK_MAX_TEXTURES] = { 0 };
   for (uint32_t u = 0; u < sh->tex_count; u++) {
      const struct tvk_descriptor *d = sh->tex[u].ssbo || sh->tex[u].global ? NULL :
                                       tvk_slot_image_desc(ds, &sh->tex[u]);
      if (d && d->tic && d->view && tvk_view_image(d->view)->ms_x) {
         ms_info[2 * u] = tvk_view_image(d->view)->ms_x;
         ms_info[2 * u + 1] = tvk_view_image(d->view)->ms_y;
         hay_ms = true;
      }
   }
   if (hay_ms) {
      tvk_cmd_1(cmd, subc, cb_addr,
                ((TVK_CB_AUX_TEX_MS_OFFSET + stage * 16 * 2 * 4) << (8 - 2)) | TVK_CB_AUX);
      p = tvk_cmd_mthd_ni(cmd, subc, cb_data, 2 * sh->tex_count);
      memcpy(p, ms_info, 2 * sh->tex_count * sizeof(uint32_t));
   }

   /* texturas y samplers: la unidad u usa la entrada TIC o TSC del descriptor */
   uint16_t borde[TVK_MAX_TEXTURES] = { 0 };   /* clave del color de borde de la vista de cada unidad */
   for (uint32_t u = 0; u < sh->tex_count; u++) {
      if (sh->tex[u].ssbo)
         continue;
      if (sh->tex[u].global) {
         const uint16_t tic = tvk_global_tic(dev);
         cmd->usa_global = true;
         tvk_cmd_1(cmd, subc, bind_tic, tic ? (tic << 9) | (u << 1) | 1 : u << 1);
         continue;
      }
      const struct tvk_descriptor *d = tvk_slot_image_desc(ds, &sh->tex[u]);
      if (!d || !d->tic) {
         tvk_cmd_1(cmd, subc, bind_tic, u << 1);
         continue;
      }
      if (d->bo)
         tvk_cmd_ref_bo(cmd, d->bo, false);
      uint32_t tic = d->tic;
      if (d->view)
         borde[u] = tvk_borde_gather(d->view->borde_clave, sh->tex[u].comp);
      if (sh->tex[u].comp && d->view)
         tic = tvk_view_gather_tic(dev, d->view, sh->tex[u].comp);
      else if (sh->tex[u].smp_par && sh->tex[u].smp_par != 0xff && d->view &&
               sh->tex[u].smp_par - 1 < sh->smp_count) {
         const struct tvk_descriptor *sd = tvk_slot_image_desc(ds, &sh->smp[sh->tex[u].smp_par - 1]);
         if (sd && sd->tsc && BITSET_TEST(dev->tsc_unnorm, sd->tsc))
            tic = tvk_view_unnorm_tic(dev, d->view);
      }
      tvk_cmd_1(cmd, subc, bind_tic, (tic << 9) | (u << 1) | 1);
   }
   /* SSBO de los gráficos: la TIC de su memoria y {desplazamiento en palabras, tamaño} en AUX */
   if (!cp && sh->ssbo_count) {
      uint32_t info[2 * TVK_MAX_SSBOS] = { 0 };
      for (uint32_t i = 0; i < sh->ssbo_count; i++) {
         const unsigned u = sh->ssbo_unit[i];
         if (u >= sh->tex_count)
            continue;
         uint64_t addr = 0;
         const struct tvk_descriptor *d = tvk_cmd_slot_desc(ds, &sh->ssbo[i], &addr);
         const uint16_t tic = d ? tvk_memory_ssbo_tic(dev, container_of(d->bo, struct tvk_device_memory, bo)) : 0;
         if (!tic) {
            tvk_cmd_1(cmd, subc, bind_tic, u << 1);
            continue;
         }
         tvk_cmd_ref_bo(cmd, d->bo, false);
         tvk_cmd_1(cmd, subc, bind_tic, (tic << 9) | (u << 1) | 1);
         info[2 * i] = (addr - d->bo->offset) / 4;
         info[2 * i + 1] = d->range;
      }
      tvk_cmd_1(cmd, subc, cb_addr, (TVK_CB_AUX_SSBO(stage, 0) << (8 - 2)) | TVK_CB_AUX);
      p = tvk_cmd_mthd_ni(cmd, subc, cb_data, 2 * sh->ssbo_count);
      memcpy(p, info, 2 * sh->ssbo_count * sizeof(uint32_t));
   }
   /* textureGather con comparación: la operación de cada sampler (tvk_lower_gather_cmp_instr) */
   if (sh->gather_cmp) {
      uint32_t ops[TVK_MAX_TEXTURES];
      for (uint32_t u = 0; u < TVK_MAX_TEXTURES; u++) {
         const struct tvk_descriptor *d = u < sh->smp_count ? tvk_slot_image_desc(ds, &sh->smp[u]) : NULL;
         const struct tvk_sampler *smp = d && d->tsc ? dev->tsc_smp[d->tsc] : NULL;
         ops[u] = smp ? smp->cmp : VK_COMPARE_OP_ALWAYS;
      }
      tvk_cmd_1(cmd, subc, cb_addr, (TVK_CB_AUX_CMP(stage, 0) << (8 - 2)) | TVK_CB_AUX);
      p = tvk_cmd_mthd_ni(cmd, subc, cb_data, TVK_MAX_TEXTURES);
      memcpy(p, ops, sizeof(ops));
   }
   /* las unidades sin sampler (texel buffers) llevan el de por defecto: sin TSC válido no leen nada */
   for (uint32_t u = 0; u < MAX2(sh->smp_count, sh->tex_count); u++) {
      const struct tvk_descriptor *d = u < sh->smp_count ? tvk_slot_image_desc(ds, &sh->smp[u]) : NULL;
      uint32_t tsc = d && d->tsc ? d->tsc : dev->null_tsc;
      /* el borde según la vista de la textura con la que se usa este sampler */
      if (d && d->tsc) {
         for (uint32_t t = 0; t < sh->tex_count; t++) {
            if (sh->tex[t].smp_par == u + 1) {
               tsc = tvk_sampler_tsc_borde(dev, d->tsc, borde[t]);
               break;
            }
         }
      }
      tvk_cmd_1(cmd, subc, bind_tsc, (tsc << 12) | (u << 4) | 1);
   }
}

static void
tvk_emit_resources(struct tvk_cmd_buffer *cmd, const struct tvk_shader *sh, unsigned stage)
{
   struct tvk_device *dev = container_of(cmd->vk.base.device, struct tvk_device, vk);
   const struct tvk_desc_state *ds = &cmd->gfx.d;
   /* stage: etapa del hardware (0 VP, 1 GP, 2 FP) */
   static const uint32_t progs[3] = { NV50_3D_SET_PROGRAM_CB_PROGRAM_VERTEX,
                                      NV50_3D_SET_PROGRAM_CB_PROGRAM_GEOMETRY,
                                      NV50_3D_SET_PROGRAM_CB_PROGRAM_FRAGMENT };
   static const uint8_t ubo0s[3] = { TVK_CB_VS_UBO0, TVK_CB_GS_UBO0, TVK_CB_FS_UBO0 };
   static const uint8_t pcbs[3] = { TVK_CB_PVP, TVK_CB_PGP, TVK_CB_PFP };
   const uint32_t prog = progs[stage], ubo0 = ubo0s[stage], pcb = pcbs[stage];
   uint32_t *p;

   for (uint32_t j = 0; j < sh->ubo_count; j++) {
      uint64_t addr;
      struct tvk_descriptor nulo;
      const struct tvk_descriptor *d = tvk_cmd_slot_desc(ds, &sh->ubo[j], &addr);
      if (!d || !d->range) {   /* nulo: 256 bytes a cero (un c[] sin buffer leería la dirección 0, con trampa) */
         nulo = (struct tvk_descriptor) { .addr = dev->ceros.offset, .range = 256, .bo = &dev->ceros };
         d = &nulo;
         addr = d->addr;
      }
      if (!d) {
         tvk_cmd_1(cmd, S3D, NV50_3D_SET_PROGRAM_CB, ((1 + j) << 8) | prog);
         continue;
      }
      tvk_cmd_ref_bo(cmd, d->bo, false);
      uint32_t size = MIN2(align(d->range, 256), 65536);
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_CB_DEF_ADDRESS_HIGH, 3);
      p[0] = addr >> 32;
      p[1] = addr;
      p[2] = ((ubo0 + j) << 16) | (size & 0xffff);
      tvk_cmd_1(cmd, S3D, NV50_3D_SET_PROGRAM_CB,
                ((ubo0 + j) << 12) | ((1 + j) << 8) | prog | NV50_3D_SET_PROGRAM_CB_VALID);
   }

   /* constantes de empuje → c0 */
   tvk_cmd_1(cmd, S3D, NV50_3D_CB_ADDR, (0 << (8 - 2)) | pcb);
   p = tvk_cmd_mthd_ni(cmd, S3D, NV50_3D_CB_DATA(0), TVK_MAX_PUSH / 4);
   memcpy(p, ds->push, TVK_MAX_PUSH);
   tvk_cmd_1(cmd, S3D, NV50_3D_SET_PROGRAM_CB,
             (pcb << 12) | (0 << 8) | prog | NV50_3D_SET_PROGRAM_CB_VALID);

   tvk_emit_textures(cmd, sh, ds, stage);
   (void)dev;
}

static bool
tvk_flush_gfx(struct tvk_cmd_buffer *cmd)
{
   struct vk_dynamic_graphics_state *dyn = &cmd->vk.dynamic_graphics_state;
   if (!cmd->gfx.fs)
      cmd->gfx.fs = tvk_fs_vacio(container_of(cmd->vk.base.device, struct tvk_device, vk));
   if (!cmd->gfx.vs || !cmd->gfx.fs) {
      fprintf(stderr, "tesla: draw sin shader de vértices\n");
      return false;
   }
   const struct tvk_shader *gs = cmd->gfx.gs;
   /* con geometría, lo que se rasteriza es lo que sale de ella */
   const bool points = gs ? gs->gfx.gp_prim == NV50_3D_GP_OUTPUT_PRIMITIVE_TYPE_POINTS ||
                            (gs->gfx.gp_prim == NV50_3D_GP_OUTPUT_PRIMITIVE_TYPE_TRIANGLE_STRIP &&
                             dyn->rs.polygon_mode == VK_POLYGON_MODE_POINT)
                          : dyn->ia.primitive_topology == VK_PRIMITIVE_TOPOLOGY_POINT_LIST ||
                            dyn->rs.polygon_mode == VK_POLYGON_MODE_POINT;

   tvk_emit_programs(cmd, points);
   tvk_emit_resources(cmd, cmd->gfx.vs, 0);
   if (gs)
      tvk_emit_resources(cmd, gs, 1);
   tvk_emit_resources(cmd, cmd->gfx.fs, 2);
   if (cmd->gfx.vs->tex_count || cmd->gfx.fs->tex_count || (gs && (gs->tex_count || gs->smp_count)) ||
       cmd->gfx.vs->smp_count || cmd->gfx.fs->smp_count) {
      tvk_cmd_1(cmd, S3D, NV50_3D_TIC_FLUSH, 0);
      tvk_cmd_1(cmd, S3D, NV50_3D_TSC_FLUSH, 0);
   }
   tvk_emit_vertex_input(cmd, dyn);
   tvk_emit_viewport(cmd, dyn);
   tvk_emit_raster(cmd, dyn);
   tvk_emit_zsa(cmd, dyn);
   tvk_emit_blend(cmd, dyn);

   tvk_cmd_1(cmd, S3D, NV50_3D_PRIM_RESTART_ENABLE, dyn->ia.primitive_restart_enable);
   if (dyn->ia.primitive_restart_enable)
      tvk_cmd_1(cmd, S3D, NV50_3D_PRIM_RESTART_INDEX,
                cmd->gfx.ib.size == 1 ? 0xff : cmd->gfx.ib.size == 2 ? 0xffff : 0xffffffff);

   vk_dynamic_graphics_state_clear_dirty(dyn);
   cmd->gfx.dirty = 0;
   return true;
}

static uint32_t
tvk_prim(uint8_t topology)
{
   static const uint32_t prims[] = {
      [VK_PRIMITIVE_TOPOLOGY_POINT_LIST] = NV50_3D_VERTEX_BEGIN_GL_PRIMITIVE_POINTS,
      [VK_PRIMITIVE_TOPOLOGY_LINE_LIST] = NV50_3D_VERTEX_BEGIN_GL_PRIMITIVE_LINES,
      [VK_PRIMITIVE_TOPOLOGY_LINE_STRIP] = NV50_3D_VERTEX_BEGIN_GL_PRIMITIVE_LINE_STRIP,
      [VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST] = NV50_3D_VERTEX_BEGIN_GL_PRIMITIVE_TRIANGLES,
      [VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP] = NV50_3D_VERTEX_BEGIN_GL_PRIMITIVE_TRIANGLE_STRIP,
      [VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN] = NV50_3D_VERTEX_BEGIN_GL_PRIMITIVE_TRIANGLE_FAN,
      [VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY] = NV50_3D_VERTEX_BEGIN_GL_PRIMITIVE_LINES_ADJACENCY,
      [VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY] = NV50_3D_VERTEX_BEGIN_GL_PRIMITIVE_LINE_STRIP_ADJACENCY,
      [VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY] = NV50_3D_VERTEX_BEGIN_GL_PRIMITIVE_TRIANGLES_ADJACENCY,
      [VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY] = NV50_3D_VERTEX_BEGIN_GL_PRIMITIVE_TRIANGLE_STRIP_ADJACENCY,
   };
   return topology < ARRAY_SIZE(prims) ? prims[topology] : NV50_3D_VERTEX_BEGIN_GL_PRIMITIVE_TRIANGLES;
}

static void
tvk_set_base(struct tvk_cmd_buffer *cmd, int32_t base)
{
   tvk_cmd_1(cmd, S3D, NV50_3D_VB_ELEMENT_BASE, base);
   tvk_cmd_1(cmd, S3D, NV84_3D_VERTEX_ID_BASE, base);
}

/* Índices que el FIFO lee directamente del BO (cabecera larga sin incremento + entrada IB) */
static void
tvk_cmd_index_data(struct tvk_cmd_buffer *cmd, struct tvk_bo *bo, uint32_t mthd, uint64_t offset,
                   uint32_t bytes)
{
   uint32_t *p = tvk_cmd_space(cmd, 2);
   p[0] = 0x00030000 | (S3D << 13) | mthd;   /* cabecera larga sin incremento (solo nv50) */
   p[1] = bytes / 4;
   util_dynarray_append(&cmd->ibs, ((struct tvk_cmd_ib) {
      .at = util_dynarray_num_elements(&cmd->cmds, uint32_t),
      .bo = bo,
      .offset = offset,
      .bytes = bytes,
   }));
}

/* Emite un draw con el estado ya puesto: base de instancia, parámetros para el shader y una
 * VERTEX_BEGIN/END por instancia (nv50 no dibuja varias instancias de una vez) */
static void
tvk_emit_draw_view(struct tvk_cmd_buffer *cmd, const struct tvk_draw *d, uint32_t view)
{
   tvk_cmd_1(cmd, S3D, NV50_3D_VB_INSTANCE_BASE, d->first_instance);
   tvk_cmd_1(cmd, S3D, NV50_3D_CB_ADDR, (TVK_CB_AUX_DRAW_OFFSET << (8 - 2)) | TVK_CB_AUX);
   uint32_t *p = tvk_cmd_mthd_ni(cmd, S3D, NV50_3D_CB_DATA(0), 4);
   p[0] = d->indexed ? (uint32_t)d->vertex_offset : d->first;
   p[1] = d->first_instance;
   p[2] = d->draw_id;
   p[3] = view;
   tvk_set_base(cmd, d->indexed ? d->vertex_offset : 0);

   uint32_t prim = d->prim;
   const uint32_t isz = d->isz;
   const uint64_t base = d->ib_offset & ~3ull;
   const uint32_t start = d->first + ((d->ib_offset & 3) >> (isz >> 1));
   for (uint32_t i = 0; i < d->instances; i++) {
      tvk_cmd_1(cmd, S3D, NV50_3D_VERTEX_BEGIN_GL, prim);
      if (!d->indexed) {
         p = tvk_cmd_mthd(cmd, S3D, NV50_3D_VERTEX_BUFFER_FIRST, 2);
         p[0] = d->first;
         p[1] = d->count;
      } else if (isz == 4) {
         tvk_cmd_index_data(cmd, d->ib_bo, NV50_3D_VB_ELEMENT_U32, base + start * 4, d->count * 4);
      } else if (isz == 2) {
         uint32_t pb_start = (start & ~1) * 2;
         uint32_t pb_bytes = ((start + d->count + 1) & ~1) * 2 - pb_start;
         tvk_cmd_1(cmd, S3D, NV50_3D_VB_ELEMENT_U16_SETUP, ((start & 1) << 31) | d->count);
         tvk_cmd_index_data(cmd, d->ib_bo, NV50_3D_VB_ELEMENT_U16, base + pb_start, pb_bytes);
         tvk_cmd_1(cmd, S3D, NV50_3D_VB_ELEMENT_U16_SETUP, 0);
      } else {
         uint32_t pb_start = start & ~3;
         uint32_t pb_bytes = ((start + d->count + 3) & ~3) - pb_start;
         tvk_cmd_1(cmd, S3D, NV50_3D_VB_ELEMENT_U8_SETUP, ((start & 3) << 30) | d->count);
         tvk_cmd_index_data(cmd, d->ib_bo, NV50_3D_VB_ELEMENT_U8, base + pb_start, pb_bytes);
         tvk_cmd_1(cmd, S3D, NV50_3D_VB_ELEMENT_U8_SETUP, 0);
      }
      tvk_cmd_1(cmd, S3D, NV50_3D_VERTEX_END_GL, 0);
      prim |= NV50_3D_VERTEX_BEGIN_GL_INSTANCE_NEXT;
   }
}

/* Multiview: el draw se repite en cada vista con la capa fija (LAYER) y gl_ViewIndex en el AUX */
void
tvk_emit_draw(struct tvk_cmd_buffer *cmd, const struct tvk_draw *d)
{
   if (!d->count || !d->instances)
      return;
   if (!d->view_mask) {
      tvk_emit_draw_view(cmd, d, 0);
      return;
   }
   u_foreach_bit(v, d->view_mask) {
      tvk_cmd_1(cmd, S3D, NV50_3D_LAYER, v);
      tvk_emit_draw_view(cmd, d, v);
   }
   /* el siguiente draw reemite el enlace (y con él LAYER) */
   tvk_cmd_1(cmd, S3D, NV50_3D_LAYER, 0);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount, uint32_t instanceCount,
            uint32_t firstVertex, uint32_t firstInstance)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   if (!vertexCount || !instanceCount || !tvk_flush_gfx(cmd))
      return;
   tvk_emit_draw(cmd, &(struct tvk_draw) {
      .prim = tvk_prim(cmd->vk.dynamic_graphics_state.ia.primitive_topology),
      .view_mask = cmd->gfx.rp.view_mask,
      .count = vertexCount, .instances = instanceCount,
      .first = firstVertex, .first_instance = firstInstance,
   });
}

static void
tvk_index_draw(struct tvk_cmd_buffer *cmd, struct tvk_draw *d)
{
   d->indexed = true;
   d->ib_bo = cmd->gfx.ib.bo;
   d->ib_offset = cmd->gfx.ib.offset;
   d->isz = cmd->gfx.ib.size;
   tvk_cmd_ref_bo(cmd, cmd->gfx.ib.bo, false);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount, uint32_t instanceCount,
                   uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   if (!indexCount || !instanceCount || !cmd->gfx.ib.bo || !tvk_flush_gfx(cmd))
      return;
   struct tvk_draw d = {
      .prim = tvk_prim(cmd->vk.dynamic_graphics_state.ia.primitive_topology),
      .view_mask = cmd->gfx.rp.view_mask,
      .count = indexCount, .instances = instanceCount, .first = firstIndex,
      .vertex_offset = vertexOffset, .first_instance = firstInstance,
   };
   tvk_index_draw(cmd, &d);
   tvk_emit_draw(cmd, &d);
}

static void
tvk_draw_indirect(struct tvk_cmd_buffer *cmd, VkBuffer _buffer, VkDeviceSize offset,
                  uint32_t drawCount, uint32_t stride, bool indexed, VkBuffer _count, VkDeviceSize count_offset)
{
   VK_FROM_HANDLE(tvk_buffer, buf, _buffer);
   VK_FROM_HANDLE(tvk_buffer, cbuf, _count);
   if (!drawCount || !buf->mem || (cbuf && !cbuf->mem) || (indexed && !cmd->gfx.ib.bo) ||
       !tvk_flush_gfx(cmd))
      return;
   struct tvk_cmd_indirect ind = {
      .at = util_dynarray_num_elements(&cmd->cmds, uint32_t),
      .ib_at = util_dynarray_num_elements(&cmd->ibs, struct tvk_cmd_ib),
      .draw = { .prim = tvk_prim(cmd->vk.dynamic_graphics_state.ia.primitive_topology),
                .view_mask = cmd->gfx.rp.view_mask },
      .bo = &buf->mem->bo,
      .offset = buf->offset + offset,
      .count = drawCount,
      .stride = stride,
   };
   if (cbuf) {
      ind.count_bo = &cbuf->mem->bo;
      ind.count_offset = cbuf->offset + count_offset;
      tvk_cmd_ref_bo(cmd, ind.count_bo, false);
   }
   if (indexed)
      tvk_index_draw(cmd, &ind.draw);
   tvk_cmd_ref_bo(cmd, ind.bo, false);
   util_dynarray_append(&cmd->indirect, ind);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdDrawIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
                    uint32_t drawCount, uint32_t stride)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   tvk_draw_indirect(cmd, buffer, offset, drawCount, stride, false, VK_NULL_HANDLE, 0);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdDrawIndexedIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
                           uint32_t drawCount, uint32_t stride)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   tvk_draw_indirect(cmd, buffer, offset, drawCount, stride, true, VK_NULL_HANDLE, 0);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdDrawIndirectCount(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
                         VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount,
                         uint32_t stride)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   tvk_draw_indirect(cmd, buffer, offset, maxDrawCount, stride, false, countBuffer, countBufferOffset);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdDrawIndexedIndirectCount(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
                                VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount,
                                uint32_t stride)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   tvk_draw_indirect(cmd, buffer, offset, maxDrawCount, stride, true, countBuffer, countBufferOffset);
}

/* ---- Transform feedback ----
 * El estado de los buffers se pone al empezar (con el pipeline ya enlazado: Vulkan no deja cambiarlo con el
 * XFB activo) y cada draw solo pone el STRMOUT_MAP. Los contadores se leen con la CPU al enviar (como los
 * indirectos: el FIFO no ve bien los BOs nuevos) y se escriben con la consulta STRMOUT_OFFSET. */

VKAPI_ATTR void VKAPI_CALL
tvk_CmdBindTransformFeedbackBuffersEXT(VkCommandBuffer commandBuffer, uint32_t firstBinding,
                                       uint32_t bindingCount, const VkBuffer *pBuffers,
                                       const VkDeviceSize *pOffsets, const VkDeviceSize *pSizes)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   for (uint32_t i = 0; i < bindingCount; i++) {
      VK_FROM_HANDLE(tvk_buffer, buf, pBuffers[i]);
      const uint32_t b = firstBinding + i;
      if (b >= 4)
         break;
      if (!buf || !buf->mem) {
         cmd->gfx.xfb.bo[b] = NULL;
         continue;
      }
      cmd->gfx.xfb.bo[b] = &buf->mem->bo;
      cmd->gfx.xfb.addr[b] = buf->addr + pOffsets[i];
      cmd->gfx.xfb.size[b] = (!pSizes || pSizes[i] == VK_WHOLE_SIZE) ? buf->vk.size - pOffsets[i] : pSizes[i];
   }
}

void
tvk_emit_xfb_offset(struct tvk_cmd_buffer *cmd, unsigned b, uint32_t offset)
{
   tvk_cmd_1(cmd, S3D, NVA0_3D_STRMOUT_OFFSET(b), offset);
}

/* VK_EXT_primitives_generated_query: el contador GENERATED_PRIMITIVES solo cuenta con STRMOUT_ENABLE, así que
 * sin XFB activo se enciende con los 4 buffers de tamaño 0 (no se escribe nada) */
void
tvk_xfb_contar(struct tvk_cmd_buffer *cmd, bool on)
{
   cmd->gfx.xfb.contar = on;
   if (cmd->gfx.xfb.active)
      return;
   tvk_cmd_1(cmd, S3D, NV50_3D_STRMOUT_ENABLE, 0);
   if (!on)
      return;
   tvk_cmd_1(cmd, S3D, NV50_3D_STRMOUT_BUFFERS_CTRL,
             NV50_3D_STRMOUT_BUFFERS_CTRL_INTERLEAVED | NVA0_3D_STRMOUT_BUFFERS_CTRL_LIMIT_MODE_OFFSET);
   for (unsigned b = 0; b < 4; b++) {
      uint32_t *p = tvk_cmd_mthd(cmd, S3D, NV50_3D_STRMOUT_ADDRESS_HIGH(b), 4);
      p[0] = p[1] = p[2] = p[3] = 0;
   }
   tvk_cmd_1(cmd, S3D, NV50_3D_STRMOUT_PARAMS_LATCH, 1);
   tvk_cmd_1(cmd, S3D, NV50_3D_STRMOUT_ENABLE, 1);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdBeginTransformFeedbackEXT(VkCommandBuffer commandBuffer, uint32_t firstCounterBuffer,
                                 uint32_t counterBufferCount, const VkBuffer *pCounterBuffers,
                                 const VkDeviceSize *pCounterBufferOffsets)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   const struct tvk_shader *last = cmd->gfx.gs ? cmd->gfx.gs : cmd->gfx.vs;
   const struct tvk_gfx_prog *so = last ? &last->gfx : NULL;
   uint32_t *p;

   cmd->gfx.xfb.active = true;
   tvk_cmd_1(cmd, S3D, NV50_3D_STRMOUT_ENABLE, 0);
   tvk_cmd_1(cmd, S3D, NV50_3D_STRMOUT_BUFFERS_CTRL,
             (so && so->so_ctrl ? so->so_ctrl : NV50_3D_STRMOUT_BUFFERS_CTRL_INTERLEAVED) |
             NVA0_3D_STRMOUT_BUFFERS_CTRL_LIMIT_MODE_OFFSET);

   struct tvk_cmd_indirect ind = { .kind = TVK_IND_XFB };
   bool counters = false;
   cmd->gfx.xfb.unico = so && so->so_unico;
   cmd->gfx.xfb.hw0 = so ? so->so_hw0 : 0;
   for (unsigned b = 0; b < 4; b++) {
      /* vb: el buffer de Vulkan de la ranura b del hardware (con uno solo, el suyo en la 0 y nada más) */
      const unsigned vb = cmd->gfx.xfb.unico ? (b == 0 ? cmd->gfx.xfb.hw0 : 4) : b;
      p = tvk_cmd_mthd(cmd, S3D, NV50_3D_STRMOUT_ADDRESS_HIGH(b), 4);
      if (vb >= 4 || !cmd->gfx.xfb.bo[vb] || !so) {
         p[0] = p[1] = p[2] = p[3] = 0;
         continue;
      }
      tvk_cmd_ref_bo(cmd, cmd->gfx.xfb.bo[vb], true);
      p[0] = cmd->gfx.xfb.addr[vb] >> 32;
      p[1] = cmd->gfx.xfb.addr[vb];
      p[2] = so->so_num_attribs[b];
      p[3] = cmd->gfx.xfb.size[vb];
      const uint32_t k = vb - firstCounterBuffer;
      VkBuffer cb = pCounterBuffers && vb >= firstCounterBuffer && k < counterBufferCount ? pCounterBuffers[k]
                                                                                       : VK_NULL_HANDLE;
      VK_FROM_HANDLE(tvk_buffer, cbuf, cb);
      if (cbuf && cbuf->mem) {
         ind.xfb_bo[b] = &cbuf->mem->bo;
         ind.xfb_offset[b] = cbuf->offset + (pCounterBufferOffsets ? pCounterBufferOffsets[k] : 0);
         tvk_cmd_ref_bo(cmd, ind.xfb_bo[b], false);
         counters = true;
      } else {
         tvk_emit_xfb_offset(cmd, b, 0);
      }
   }
   if (counters) {
      ind.at = util_dynarray_num_elements(&cmd->cmds, uint32_t);
      ind.ib_at = util_dynarray_num_elements(&cmd->ibs, struct tvk_cmd_ib);
      util_dynarray_append(&cmd->indirect, ind);
   }
   tvk_cmd_1(cmd, S3D, NV50_3D_STRMOUT_PARAMS_LATCH, 1);
   tvk_cmd_1(cmd, S3D, NV50_3D_STRMOUT_ENABLE, 1);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdEndTransformFeedbackEXT(VkCommandBuffer commandBuffer, uint32_t firstCounterBuffer,
                               uint32_t counterBufferCount, const VkBuffer *pCounterBuffers,
                               const VkDeviceSize *pCounterBufferOffsets)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   struct { uint64_t src, dst; } copias[4];
   unsigned n = 0;

   tvk_cmd_serialize(cmd);
   for (uint32_t k = 0; pCounterBuffers && k < counterBufferCount; k++) {
      VK_FROM_HANDLE(tvk_buffer, cbuf, pCounterBuffers[k]);
      const unsigned vb = firstCounterBuffer + k;
      /* la ranura del hardware de ese buffer de Vulkan (con uno solo, la 0) */
      const unsigned b = !cmd->gfx.xfb.unico ? vb : vb == cmd->gfx.xfb.hw0 ? 0 : 4;
      struct tvk_bo *bo;
      uint32_t off;
      void *map;
      if (!cbuf || !cbuf->mem || b >= 4 || tvk_cmd_upload(cmd, 16, 16, &bo, &off, &map) != VK_SUCCESS)
         continue;
      /* { secuencia, desplazamiento, marca de tiempo } */
      const uint64_t q = bo->offset + off;
      uint32_t *p = tvk_cmd_mthd(cmd, S3D, NV50_3D_QUERY_ADDRESS_HIGH, 4);
      p[0] = q >> 32;
      p[1] = q;
      p[2] = 1;
      p[3] = 0x0d005002 | (b << 5);
      tvk_cmd_ref_bo(cmd, &cbuf->mem->bo, true);
      copias[n].src = q + 4;
      copias[n++].dst = cbuf->addr + (pCounterBufferOffsets ? pCounterBufferOffsets[k] : 0);
   }
   tvk_cmd_1(cmd, S3D, NV50_3D_STRMOUT_ENABLE, 0);
   cmd->gfx.xfb.active = false;
   if (cmd->gfx.xfb.contar)
      tvk_xfb_contar(cmd, true);
   if (n) {
      tvk_cmd_serialize(cmd);
      for (unsigned i = 0; i < n; i++)
         tvk_cmd_m2mf_copy(cmd, copias[i].dst, copias[i].src, 4);
      tvk_cmd_serialize(cmd);
   }
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdDrawIndirectByteCountEXT(VkCommandBuffer commandBuffer, uint32_t instanceCount, uint32_t firstInstance,
                                VkBuffer counterBuffer, VkDeviceSize counterBufferOffset,
                                uint32_t counterOffset, uint32_t vertexStride)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_buffer, cbuf, counterBuffer);
   if (!instanceCount || !vertexStride || !cbuf->mem || !tvk_flush_gfx(cmd))
      return;
   struct tvk_cmd_indirect ind = {
      .at = util_dynarray_num_elements(&cmd->cmds, uint32_t),
      .ib_at = util_dynarray_num_elements(&cmd->ibs, struct tvk_cmd_ib),
      .kind = TVK_IND_BYTE_COUNT,
      .draw = { .prim = tvk_prim(cmd->vk.dynamic_graphics_state.ia.primitive_topology),
                .view_mask = cmd->gfx.rp.view_mask,
                .instances = instanceCount, .first_instance = firstInstance },
      .bo = &cbuf->mem->bo,
      .offset = cbuf->offset + counterBufferOffset,
      .count = counterOffset,
      .stride = vertexStride,
   };
   tvk_cmd_ref_bo(cmd, ind.bo, false);
   util_dynarray_append(&cmd->indirect, ind);
}
