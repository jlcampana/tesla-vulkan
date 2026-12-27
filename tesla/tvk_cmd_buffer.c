/*
 * Command buffers: las órdenes se graban en memoria normal y, al terminar (vkEndCommandBuffer), se
 * copian a un BO en GART, que es lo que se manda al canal con GEM_PUSHBUF.
 * Copias con el motor M2MF (subcanal 5, igual que el driver OpenGL nv50).
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"
#include "vk_descriptor_update_template.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "drm-uapi/nouveau_drm.h"
#include "util/u_math.h"
#include "vk_alloc.h"
#include "vk_command_pool.h"

#include "nv50/nv50_3d.xml.h"
#include "nv50/nv50_compute.xml.h"
#include "nv_object.xml.h"

#define TVK_UPLOAD_CHUNK (64 * 1024)

static struct tvk_device *
tvk_cmd_device(struct tvk_cmd_buffer *cmd)
{
   return container_of(cmd->vk.base.device, struct tvk_device, vk);
}

uint32_t *
tvk_cmd_space(struct tvk_cmd_buffer *cmd, uint32_t words)
{
   return util_dynarray_grow(&cmd->cmds, uint32_t, words);
}

void
tvk_cmd_ref_bo(struct tvk_cmd_buffer *cmd, struct tvk_bo *bo, bool write)
{
   util_dynarray_foreach(&cmd->refs, struct tvk_submit_bo, r) {
      if (r->bo == bo) {
         r->write |= write;
         return;
      }
   }
   util_dynarray_append(&cmd->refs, ((struct tvk_submit_bo) { bo, write }));
}

static struct tvk_bo *
tvk_cmd_new_bo(struct tvk_cmd_buffer *cmd, uint64_t size, uint32_t domain, bool map)
{
   struct tvk_device *dev = tvk_cmd_device(cmd);
   struct tvk_bo *bo = calloc(1, sizeof(*bo));
   if (!bo)
      return NULL;
   if (tvk_bo_new(dev->fd, size, 0x1000, domain, 0, 0, bo) ||
       (map && tvk_bo_map(dev->fd, bo))) {
      tvk_bo_free(dev->fd, bo);
      free(bo);
      return NULL;
   }
   util_dynarray_append(&cmd->owned, bo);
   return bo;
}

/* Memoria temporal del command buffer (datos de vkCmdUpdateBuffer, patrones de relleno…) */
VkResult
tvk_cmd_upload(struct tvk_cmd_buffer *cmd, uint32_t size, uint32_t alignment,
               struct tvk_bo **bo_out, uint32_t *offset_out, void **map_out)
{
   uint32_t off = align(cmd->upload_used, alignment);
   if (!cmd->upload || off + size > cmd->upload->size) {
      cmd->upload = tvk_cmd_new_bo(cmd, MAX2(TVK_UPLOAD_CHUNK, align(size, 4096)),
                                   NOUVEAU_GEM_DOMAIN_GART, true);
      if (!cmd->upload)
         return vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      off = 0;
   }
   cmd->upload_used = off + size;
   tvk_cmd_ref_bo(cmd, cmd->upload, false);
   *bo_out = cmd->upload;
   *offset_out = off;
   *map_out = (char *)cmd->upload->map + off;
   return VK_SUCCESS;
}

static void
tvk_cmd_free_owned(struct tvk_cmd_buffer *cmd)
{
   struct tvk_device *dev = tvk_cmd_device(cmd);
   util_dynarray_foreach(&cmd->owned, struct tvk_bo *, bo) {
      tvk_bo_free(dev->fd, *bo);
      free(*bo);
   }
   util_dynarray_clear(&cmd->owned);
   tvk_meta_free_cmd(cmd);
   for (unsigned i = 0; i < 2; i++) {
      if (cmd->push_set[i])
         tvk_push_set_free(dev, cmd->push_set[i]);
      cmd->push_set[i] = NULL;
   }
   util_dynarray_clear(&cmd->cmds);
   util_dynarray_clear(&cmd->refs);
   util_dynarray_clear(&cmd->ibs);
   util_dynarray_clear(&cmd->indirect);
   util_dynarray_clear(&cmd->stat_cells);
   memset(&cmd->stat, 0, sizeof(cmd->stat));
   memset(&cmd->cond, 0, sizeof(cmd->cond));
   memset(&cmd->gen, 0, sizeof(cmd->gen));
   cmd->usa_global = false;
   cmd->upload = NULL;
   cmd->upload_used = 0;
   memset(&cmd->cs, 0, sizeof(cmd->cs));
   memset(&cmd->gfx, 0, sizeof(cmd->gfx));
}

static void
tvk_cmd_reset(struct vk_command_buffer *vk_cmd, VkCommandBufferResetFlags flags)
{
   struct tvk_cmd_buffer *cmd = container_of(vk_cmd, struct tvk_cmd_buffer, vk);
   vk_command_buffer_reset(&cmd->vk);
   tvk_cmd_free_owned(cmd);
}

static void
tvk_cmd_destroy(struct vk_command_buffer *vk_cmd)
{
   struct tvk_cmd_buffer *cmd = container_of(vk_cmd, struct tvk_cmd_buffer, vk);
   tvk_cmd_free_owned(cmd);
   util_dynarray_fini(&cmd->owned);
   util_dynarray_fini(&cmd->meta_mems);
   util_dynarray_fini(&cmd->cmds);
   util_dynarray_fini(&cmd->refs);
   util_dynarray_fini(&cmd->ibs);
   util_dynarray_fini(&cmd->indirect);
   util_dynarray_fini(&cmd->stat_cells);
   vk_command_buffer_finish(&cmd->vk);
   vk_free(&cmd->vk.pool->alloc, cmd);
}

static VkResult
tvk_cmd_create(struct vk_command_pool *pool, VkCommandBufferLevel level,
               struct vk_command_buffer **out)
{
   struct tvk_cmd_buffer *cmd =
      vk_zalloc(&pool->alloc, sizeof(*cmd), 8, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!cmd)
      return vk_error(pool->base.device, VK_ERROR_OUT_OF_HOST_MEMORY);

   /* los secundarios graban en la cola genérica del runtime (ver tvk_CreateDevice) */
   VkResult result = vk_command_buffer_init_with_params(&cmd->vk,
      &(struct vk_command_buffer_init_params) {
         .pool = pool,
         .ops = &tvk_cmd_buffer_ops,
         .level = level,
         .needs_cmd_queue = level == VK_COMMAND_BUFFER_LEVEL_SECONDARY,
      });
   if (result != VK_SUCCESS) {
      vk_free(&pool->alloc, cmd);
      return result;
   }
   util_dynarray_init(&cmd->cmds, NULL);
   util_dynarray_init(&cmd->refs, NULL);
   util_dynarray_init(&cmd->owned, NULL);
   util_dynarray_init(&cmd->meta_mems, NULL);
   util_dynarray_init(&cmd->ibs, NULL);
   util_dynarray_init(&cmd->indirect, NULL);
   util_dynarray_init(&cmd->stat_cells, NULL);
   cmd->vk.dynamic_graphics_state.vi = &cmd->dyn_vi;
   cmd->vk.dynamic_graphics_state.ms.sample_locations = &cmd->dyn_sl;

   *out = &cmd->vk;
   return VK_SUCCESS;
}

const struct vk_command_buffer_ops tvk_cmd_buffer_ops = {
   .create = tvk_cmd_create,
   .reset = tvk_cmd_reset,
   .destroy = tvk_cmd_destroy,
};

VKAPI_ATTR VkResult VKAPI_CALL
tvk_BeginCommandBuffer(VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo *pBeginInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   tvk_cmd_reset(&cmd->vk, 0);
   vk_command_buffer_begin(&cmd->vk, pBeginInfo);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_EndCommandBuffer(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);

   if (getenv("TVK_DEBUG_PUSH")) {
      const uint32_t *w = cmd->cmds.data;
      uint32_t n = util_dynarray_num_elements(&cmd->cmds, uint32_t);
      fprintf(stderr, "tesla: command buffer de %u palabras\n", n);
      for (uint32_t i = 0; i < n; i++)
         fprintf(stderr, "%s%08x", (i % 8) ? " " : (i ? "\n  " : "  "), w[i]);
      fprintf(stderr, "\n");
   }
   return vk_command_buffer_end(&cmd->vk);
}

/* Todas las órdenes van por un único canal y en orden; lo que hace falta es que el motor 3D termine
 * de escribir (y vacíe sus cachés) antes de que otro motor o las texturas lean */
VKAPI_ATTR void VKAPI_CALL
tvk_CmdPipelineBarrier2(VkCommandBuffer commandBuffer, const VkDependencyInfo *pDependencyInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   tvk_cmd_serialize(cmd);
   /* TIC/TSC invalidan descriptores, no el contenido de las texturas.
    * Como nv50_memory_barrier, invalidar los datos después de SERIALIZE. */
   VkAccessFlags2 dst = 0;
   for (uint32_t i = 0; i < pDependencyInfo->memoryBarrierCount; i++)
      dst |= pDependencyInfo->pMemoryBarriers[i].dstAccessMask;
   for (uint32_t i = 0; i < pDependencyInfo->bufferMemoryBarrierCount; i++)
      dst |= pDependencyInfo->pBufferMemoryBarriers[i].dstAccessMask;
   for (uint32_t i = 0; i < pDependencyInfo->imageMemoryBarrierCount; i++)
      dst |= pDependencyInfo->pImageMemoryBarriers[i].dstAccessMask;
   if (dst & (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT |
              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
              VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT)) {
      tvk_cmd_1(cmd, TVK_SUBC_3D, NV50_3D_TEX_CACHE_CTL, 0x20);
      tvk_cmd_1(cmd, TVK_SUBC_CP, NV50_COMPUTE_TEX_CACHE_CTL, 0x20);
   }
}

/* ---- Copias con M2MF ---- */

void
tvk_cmd_m2mf_copy(struct tvk_cmd_buffer *cmd, uint64_t dst, uint64_t src, uint64_t size)
{
   while (size) {
      uint32_t bytes = MIN2(size, 1u << 17);
      uint32_t *p = tvk_cmd_space(cmd, 11);
      p[0] = tvk_pkhdr(TVK_SUBC_M2MF, 0x0238, 2);   /* OFFSET_IN_HIGH, OFFSET_OUT_HIGH */
      p[1] = src >> 32;
      p[2] = dst >> 32;
      p[3] = tvk_pkhdr(TVK_SUBC_M2MF, 0x030c, 2);   /* OFFSET_IN, OFFSET_OUT */
      p[4] = (uint32_t)src;
      p[5] = (uint32_t)dst;
      p[6] = tvk_pkhdr(TVK_SUBC_M2MF, 0x031c, 4);   /* LINE_LENGTH_IN, LINE_COUNT, FORMAT, NOTIFY */
      p[7] = bytes;
      p[8] = 1;
      p[9] = 0x101;
      p[10] = 0;
      src += bytes;
      dst += bytes;
      size -= bytes;
   }
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdCopyBuffer2(VkCommandBuffer commandBuffer, const VkCopyBufferInfo2 *pCopyBufferInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_buffer, src, pCopyBufferInfo->srcBuffer);
   VK_FROM_HANDLE(tvk_buffer, dst, pCopyBufferInfo->dstBuffer);

   tvk_cmd_ref_bo(cmd, &src->mem->bo, false);
   tvk_cmd_ref_bo(cmd, &dst->mem->bo, true);
   for (uint32_t r = 0; r < pCopyBufferInfo->regionCount; r++) {
      const VkBufferCopy2 *region = &pCopyBufferInfo->pRegions[r];
      tvk_cmd_m2mf_copy(cmd, dst->addr + region->dstOffset, src->addr + region->srcOffset,
                        region->size);
   }
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdUpdateBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset,
                    VkDeviceSize dataSize, const void *pData)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_buffer, dst, dstBuffer);

   struct tvk_bo *bo;
   uint32_t off;
   void *map;
   if (tvk_cmd_upload(cmd, dataSize, 16, &bo, &off, &map) != VK_SUCCESS)
      return;
   memcpy(map, pData, dataSize);

   tvk_cmd_ref_bo(cmd, &dst->mem->bo, true);
   tvk_cmd_m2mf_copy(cmd, dst->addr + dstOffset, bo->offset + off, dataSize);
}

/* Relleno: un trozo con el patrón en la memoria temporal y M2MF lo copia las veces que haga falta
 * (el motor 2D lo haría sin copia; queda para cuando se use para las imágenes) */
VKAPI_ATTR void VKAPI_CALL
tvk_CmdFillBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset,
                  VkDeviceSize fillSize, uint32_t data)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_buffer, dst, dstBuffer);

   uint64_t size = vk_buffer_range(&dst->vk, dstOffset, fillSize) & ~3ull;
   uint32_t chunk = MIN2(size, 16384);
   if (chunk == 0)
      return;

   struct tvk_bo *bo;
   uint32_t off;
   void *map;
   if (tvk_cmd_upload(cmd, chunk, 16, &bo, &off, &map) != VK_SUCCESS)
      return;
   for (uint32_t i = 0; i < chunk / 4; i++)
      ((uint32_t *)map)[i] = data;

   tvk_cmd_ref_bo(cmd, &dst->mem->bo, true);
   for (uint64_t done = 0; done < size; done += chunk)
      tvk_cmd_m2mf_copy(cmd, dst->addr + dstOffset + done, bo->offset + off,
                        MIN2(chunk, size - done));
}

/* ---- Cálculo ---- */

VKAPI_ATTR void VKAPI_CALL
tvk_CmdBindDescriptorSets2(VkCommandBuffer commandBuffer,
                           const VkBindDescriptorSetsInfo *pInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   struct tvk_desc_state *states[2];
   uint32_t ns = 0;
   if (pInfo->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT)
      states[ns++] = &cmd->cs.d;
   if (pInfo->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS)
      states[ns++] = &cmd->gfx.d;

   for (uint32_t s = 0; s < ns; s++) {
      struct tvk_desc_state *d = states[s];
      uint32_t dyn = 0;
      for (uint32_t i = 0; i < pInfo->descriptorSetCount; i++) {
         uint32_t idx = pInfo->firstSet + i;
         VK_FROM_HANDLE(tvk_descriptor_set, set, pInfo->pDescriptorSets[i]);
         if (idx >= TVK_MAX_SETS)
            break;
         d->sets[idx] = set;
         if (!set)
            continue;
         uint32_t n = set->layout->vk.dynamic_descriptor_count;
         for (uint32_t k = 0; k < n && dyn + k < pInfo->dynamicOffsetCount; k++) {
            if (k < TVK_MAX_DYNAMIC)
               d->dynamic[idx][k] = pInfo->pDynamicOffsets[dyn + k];
         }
         dyn += n;
      }
   }
}

/* el juego de push de un punto de enlace, con la disposición dada (si cambia, uno nuevo: lo anterior ya se leyó) */
static struct tvk_descriptor_set *
tvk_cmd_push_set(struct tvk_cmd_buffer *cmd, unsigned bp, VkPipelineLayout layout, uint32_t set)
{
   VK_FROM_HANDLE(vk_pipeline_layout, pl, layout);
   struct tvk_device *dev = tvk_cmd_device(cmd);
   if (!pl || set >= pl->set_count || !pl->set_layouts[set] || set >= TVK_MAX_SETS)
      return NULL;
   struct tvk_descriptor_set_layout *sl =
      container_of(pl->set_layouts[set], struct tvk_descriptor_set_layout, vk);
   struct tvk_descriptor_set *s = cmd->push_set[bp];
   if (!s || s->layout != sl) {
      struct tvk_descriptor_set *n = tvk_push_set_alloc(dev, sl);
      if (!n) {
         vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         return NULL;
      }
      if (s)
         tvk_push_set_free(dev, s);
      cmd->push_set[bp] = s = n;
   }
   (bp ? &cmd->cs.d : &cmd->gfx.d)->sets[set] = s;
   return s;
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdPushDescriptorSet2(VkCommandBuffer commandBuffer, const VkPushDescriptorSetInfo *pInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   for (unsigned bp = 0; bp < 2; bp++) {
      if (!(pInfo->stageFlags & (bp ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_ALL_GRAPHICS)))
         continue;
      struct tvk_descriptor_set *s = tvk_cmd_push_set(cmd, bp, pInfo->layout, pInfo->set);
      if (!s)
         continue;
      for (uint32_t w = 0; w < pInfo->descriptorWriteCount; w++) {
         VkWriteDescriptorSet wr = pInfo->pDescriptorWrites[w];
         wr.dstSet = tvk_descriptor_set_to_handle(s);
         tvk_UpdateDescriptorSets(tvk_device_to_handle(tvk_cmd_device(cmd)), 1, &wr, 0, NULL);
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdPushDescriptorSetWithTemplate2(VkCommandBuffer commandBuffer,
                                      const VkPushDescriptorSetWithTemplateInfo *pInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(vk_descriptor_update_template, tmpl, pInfo->descriptorUpdateTemplate);
   const unsigned bp = tmpl->bind_point == VK_PIPELINE_BIND_POINT_COMPUTE ? 1 : 0;
   struct tvk_descriptor_set *s = tvk_cmd_push_set(cmd, bp, pInfo->layout, pInfo->set);
   if (s)
      tvk_UpdateDescriptorSetWithTemplate(tvk_device_to_handle(tvk_cmd_device(cmd)),
                                          tvk_descriptor_set_to_handle(s), pInfo->descriptorUpdateTemplate,
                                          pInfo->pData);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdPushConstants2(VkCommandBuffer commandBuffer, const VkPushConstantsInfo *pInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   if (pInfo->offset + pInfo->size <= TVK_MAX_PUSH) {
      memcpy(cmd->cs.d.push + pInfo->offset, pInfo->pValues, pInfo->size);
      memcpy(cmd->gfx.d.push + pInfo->offset, pInfo->pValues, pInfo->size);
   }
}

const struct tvk_descriptor *
tvk_cmd_slot_desc(const struct tvk_desc_state *ds, const struct tvk_slot *slot, uint64_t *addr)
{
   const struct tvk_descriptor_set *set = ds->sets[slot->set];
   if (!set || slot->desc_index >= set->layout->desc_count)
      return NULL;
   const struct tvk_descriptor *d = &set->desc[slot->desc_index];
   if (!d->bo)
      return NULL;
   *addr = d->addr;
   if (slot->dynamic && slot->dynamic_index < TVK_MAX_DYNAMIC)
      *addr += ds->dynamic[slot->set][slot->dynamic_index];
   return d;
}

/* Lanza el grid con el estado ya emitido (también desde el envío, para los indirectos) */
void
tvk_emit_dispatch(struct tvk_cmd_buffer *cmd, uint32_t gx, uint32_t gy, uint32_t gz)
{
   tvk_emit_dispatch_base(cmd, 0, 0, 0, gx, gy, gz);
}

void
tvk_emit_dispatch_base(struct tvk_cmd_buffer *cmd, uint32_t bx, uint32_t by, uint32_t bz,
                       uint32_t gx, uint32_t gy, uint32_t gz)
{
   uint32_t *p;
   if (!gx || !gy || !gz)
      return;
   /* base del grid para gl_WorkGroupID (tvk_lower_base_wg_instr) */
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_CB_ADDR, 1);
   p[0] = (TVK_CB_AUX_BASE_WG_OFFSET << (8 - 2)) | TVK_CB_AUX;
   p = tvk_cmd_mthd_ni(cmd, TVK_SUBC_CP, NV50_COMPUTE_CB_DATA(0), 3);
   p[0] = bx;
   p[1] = by;
   p[2] = bz;
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_GRIDDIM, 1);
   p[0] = (gy << 16) | gx;
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_GRIDID, 1);
   p[0] = 1;
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_USER_PARAM_COUNT, 1);
   p[0] = 1 << 8;

   /* el hardware solo tiene grid de 2 dimensiones: una tanda por cada z */
   for (uint32_t z = 0; z < gz; z++) {
      p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_USER_PARAM(0), 1);
      p[0] = gz | (z << 16);
      p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_LAUNCH, 1);
      p[0] = 0;
   }
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_GRAPH_SERIALIZE, 1);
   p[0] = 0;
}

/* Estado del cálculo: buffers, constantes, programa y bloque */
static bool
tvk_flush_compute(struct tvk_cmd_buffer *cmd)
{
   struct tvk_device *dev = tvk_cmd_device(cmd);
   struct tvk_shader *sh = cmd->cs.shader;
   uint32_t *p;

   if (!sh)
      return false;

   /* SSBO → g[i] (+ tamaño en AUX para el compilador) */
   for (uint32_t i = 0; i < sh->ssbo_count; i++) {
      if (sh->ssbo[i].global) {
         /* memoria global: los 4 GiB bajos del espacio virtual (las direcciones de buffer quedan por debajo) */
         cmd->usa_global = true;
         p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_GLOBAL(i), 5);
         p[0] = 0;
         p[1] = 0;
         p[2] = 0;
         p[3] = 0xffffffff;
         p[4] = NV50_COMPUTE_GLOBAL_MODE_LINEAR;
         /* tamaño para las comprobaciones de límites del compilador: todo (si no, queda el de otra ranura) */
         p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_CB_ADDR, 1);
         p[0] = (TVK_CB_AUX_BUF_INFO(i) << (8 - 2)) | TVK_CB_AUX;
         p = tvk_cmd_mthd_ni(cmd, TVK_SUBC_CP, NV50_COMPUTE_CB_DATA(0), 1);
         p[0] = 0xffffffff;
         continue;
      }
      uint64_t addr = 0;
      const struct tvk_descriptor *d = tvk_cmd_slot_desc(&cmd->cs.d, &sh->ssbo[i], &addr);
      uint32_t range = d ? d->range : 0;
      if (d)
         tvk_cmd_ref_bo(cmd, d->bo, true);
      p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_GLOBAL(i), 5);
      p[0] = addr >> 32;
      p[1] = addr;
      p[2] = 0;
      p[3] = range ? align(range, 256) - 1 : 0;
      p[4] = NV50_COMPUTE_GLOBAL_MODE_LINEAR;
      p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_CB_ADDR, 1);
      p[0] = (TVK_CB_AUX_BUF_INFO(i) << (8 - 2)) | TVK_CB_AUX;
      p = tvk_cmd_mthd_ni(cmd, TVK_SUBC_CP, NV50_COMPUTE_CB_DATA(0), 1);
      p[0] = range;
   }

   /* imágenes y texel buffers de almacenamiento → g[ssbo_count + i] (+ su información en AUX) */
   for (uint32_t i = 0; i < sh->img_count; i++) {
      const unsigned g = sh->ssbo_count + i;
      uint64_t addr;
      uint32_t global[5] = { 0 }, info[12] = { 0 };
      const struct tvk_descriptor *d = tvk_cmd_slot_desc(&cmd->cs.d, &sh->img[i], &addr);
      if (d) {
         tvk_cmd_ref_bo(cmd, d->bo, true);
         tvk_storage_info(d, global, info);
      }
      p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_GLOBAL(g), 5);
      memcpy(p, global, sizeof(global));
      p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_CB_ADDR, 1);
      p[0] = (TVK_CB_AUX_BUF_INFO(g) << (8 - 2)) | TVK_CB_AUX;
      p = tvk_cmd_mthd_ni(cmd, TVK_SUBC_CP, NV50_COMPUTE_CB_DATA(0), 12);
      memcpy(p, info, sizeof(info));
   }

   /* texturas y samplers (en cálculo, la etapa 3 del hardware) */
   if (sh->tex_count || sh->smp_count) {
      tvk_emit_textures(cmd, sh, &cmd->cs.d, 3);
      p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_TIC_FLUSH, 1);
      p[0] = 0;
      p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_TSC_FLUSH, 1);
      p[0] = 0;
   }

   /* UBO → buffer de constantes 96+j → c(1+j) */
   for (uint32_t j = 0; j < sh->ubo_count; j++) {
      uint64_t addr = 0;
      struct tvk_descriptor nulo;
      const struct tvk_descriptor *d = tvk_cmd_slot_desc(&cmd->cs.d, &sh->ubo[j], &addr);
      if (!d || !d->range) {   /* nulo: 256 bytes a cero (un c[] sin buffer leería la dirección 0, con trampa) */
         nulo = (struct tvk_descriptor) { .addr = dev->ceros.offset, .range = 256, .bo = &dev->ceros };
         d = &nulo;
         addr = d->addr;
      }
      if (!d) {
         p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_SET_PROGRAM_CB, 1);
         p[0] = (1 + j) << 8;
         continue;
      }
      tvk_cmd_ref_bo(cmd, d->bo, false);
      uint32_t size = MIN2(align(d->range, 0x100), 0x10000);
      p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_CB_DEF_ADDRESS_HIGH, 3);
      p[0] = addr >> 32;
      p[1] = addr;
      p[2] = ((TVK_CB_UBO0 + j) << 16) | (size & 0xffff);
      p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_SET_PROGRAM_CB, 1);
      p[0] = ((TVK_CB_UBO0 + j) << 12) | ((1 + j) << 8) | 1;
   }

   /* constantes de empuje → c0; AUX → c15 */
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_CB_ADDR, 1);
   p[0] = (0 << 8) | TVK_CB_PCP;
   p = tvk_cmd_mthd_ni(cmd, TVK_SUBC_CP, NV50_COMPUTE_CB_DATA(0), TVK_MAX_PUSH / 4);
   memcpy(p, cmd->cs.d.push, TVK_MAX_PUSH);
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_SET_PROGRAM_CB, 1);
   p[0] = (TVK_CB_PCP << 12) | (0 << 8) | 1;
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_SET_PROGRAM_CB, 1);
   p[0] = (TVK_CB_AUX << 12) | (15 << 8) | 1;

   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_CODE_CB_FLUSH, 1);
   p[0] = 0;
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_CP_START_ID, 1);
   p[0] = sh->code_base;
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_SHARED_SIZE, 1);
   p[0] = align(MAX2(sh->smem_size, TVK_SHARED_BASE), 0x40);
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_CP_REG_ALLOC_TEMP, 1);
   p[0] = sh->max_gpr;

   uint32_t threads = sh->block[0] * sh->block[1] * sh->block[2];
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_BLOCKDIM_XY, 2);
   p[0] = (sh->block[1] << 16) | sh->block[0];
   p[1] = sh->block[2];
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_BLOCK_ALLOC, 1);
   p[0] = (1 << 16) | threads;
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_BLOCKDIM_LATCH, 1);
   p[0] = 1;
   return true;
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdDispatchBase(VkCommandBuffer commandBuffer, uint32_t baseX, uint32_t baseY, uint32_t baseZ,
                    uint32_t gx, uint32_t gy, uint32_t gz)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   if (!gx || !gy || !gz)
      return;
   if (!tvk_flush_compute(cmd))
      return;
   tvk_emit_dispatch_base(cmd, baseX, baseY, baseZ, gx, gy, gz);
   if (cmd->stat.cell) {
      const struct tvk_shader *sh = cmd->cs.shader;
      const uint64_t n = (uint64_t)gx * gy * gz * sh->block[0] * sh->block[1] * sh->block[2];
      if (!cmd->cond.active) {
         cmd->stat.sum += n;
      } else {
         /* la condición solo se sabe en la gráfica: al enviar, parada y se suma si pasa */
         struct tvk_cmd_indirect ind = {
            .at = util_dynarray_num_elements(&cmd->cmds, uint32_t),
            .ib_at = util_dynarray_num_elements(&cmd->ibs, struct tvk_cmd_ib),
            .kind = TVK_IND_COND_STAT,
            .stat_cell = cmd->stat.cell,
            .invocations = n,
            .cond_bo = cmd->cond.bo,
            .cond_off = cmd->cond.off,
            .cond_mode = cmd->cond.mode,
         };
         util_dynarray_append(&cmd->indirect, ind);
      }
   }
}

/* Tesla no lee el tamaño del grid de memoria: se resuelve al enviar, como los draws indirectos */
VKAPI_ATTR void VKAPI_CALL
tvk_CmdDispatchIndirect(VkCommandBuffer commandBuffer, VkBuffer _buffer, VkDeviceSize offset)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_buffer, buf, _buffer);
   if (!buf->mem || !tvk_flush_compute(cmd))
      return;
   struct tvk_cmd_indirect ind = {
      .at = util_dynarray_num_elements(&cmd->cmds, uint32_t),
      .ib_at = util_dynarray_num_elements(&cmd->ibs, struct tvk_cmd_ib),
      .dispatch = true,
      .stat_cell = cmd->stat.cell,
      .threads = cmd->cs.shader->block[0] * cmd->cs.shader->block[1] * cmd->cs.shader->block[2],
      .cond_bo = cmd->cond.active ? cmd->cond.bo : NULL,
      .cond_off = cmd->cond.off,
      .cond_mode = cmd->cond.mode,
      .bo = &buf->mem->bo,
      .offset = buf->offset + offset,
      .count = 1,
   };
   tvk_cmd_ref_bo(cmd, ind.bo, false);
   util_dynarray_append(&cmd->indirect, ind);
}

/* ---- Renderizado condicional ---- */

static void
tvk_cond_mode(struct tvk_cmd_buffer *cmd, uint32_t mode)
{
   tvk_cmd_1(cmd, TVK_SUBC_3D, NV50_3D_COND_MODE, mode);
   tvk_cmd_1(cmd, TVK_SUBC_CP, NV50_COMPUTE_COND_MODE, mode);
}

/* Lo que no es un draw, un dispatch ni ClearAttachments (borrados de imagen y de loadOp) no se condiciona */
void
tvk_cond_pausa(struct tvk_cmd_buffer *cmd, bool pausa)
{
   if (cmd->cond.active)
      tvk_cond_mode(cmd, pausa ? NV50_3D_COND_MODE_ALWAYS : cmd->cond.mode);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdBeginConditionalRenderingEXT(VkCommandBuffer commandBuffer,
                                    const VkConditionalRenderingBeginInfoEXT *pInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_buffer, buf, pInfo->buffer);
   struct tvk_bo *bo;
   uint32_t off;
   void *map;
   if (!buf->mem || tvk_cmd_upload(cmd, 32, 32, &bo, &off, &map) != VK_SUCCESS)
      return;
   /* el valor (32 bits) se copia en la palabra 1 de un bloque a cero; el hardware compara las dos mitades */
   memset(map, 0, 32);
   const uint64_t addr = bo->offset + off;
   tvk_cmd_ref_bo(cmd, &buf->mem->bo, false);
   tvk_cmd_serialize(cmd);
   tvk_cmd_m2mf_copy(cmd, addr + 4, buf->addr + pInfo->offset, 4);
   tvk_cmd_serialize(cmd);

   cmd->cond.active = true;
   cmd->cond.bo = bo;
   cmd->cond.off = off;
   cmd->cond.mode = (pInfo->flags & VK_CONDITIONAL_RENDERING_INVERTED_BIT_EXT) ? NV50_3D_COND_MODE_EQUAL
                                                                                 : NV50_3D_COND_MODE_NOT_EQUAL;
   uint32_t *p = tvk_cmd_mthd(cmd, TVK_SUBC_3D, NV50_3D_COND_ADDRESS_HIGH, 3);
   p[0] = addr >> 32;
   p[1] = addr;
   p[2] = cmd->cond.mode;
   p = tvk_cmd_mthd(cmd, TVK_SUBC_CP, NV50_COMPUTE_COND_ADDRESS_HIGH, 3);
   p[0] = addr >> 32;
   p[1] = addr;
   p[2] = cmd->cond.mode;
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdEndConditionalRenderingEXT(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   if (!cmd->cond.active)
      return;
   cmd->cond.active = false;
   tvk_cond_mode(cmd, NV50_3D_COND_MODE_ALWAYS);
}
