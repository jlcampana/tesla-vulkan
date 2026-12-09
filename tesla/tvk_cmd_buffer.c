/*
 * Command buffers: las órdenes se graban en memoria normal y, al terminar (vkEndCommandBuffer), se
 * copian a un BO en GART, que es lo que se manda al canal con GEM_PUSHBUF.
 * Copias con el motor M2MF (subcanal 5, igual que el driver OpenGL nv50).
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

#include <stdlib.h>
#include <string.h>

#include "drm-uapi/nouveau_drm.h"
#include "util/u_math.h"
#include "vk_alloc.h"
#include "vk_command_pool.h"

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
   util_dynarray_clear(&cmd->cmds);
   util_dynarray_clear(&cmd->refs);
   cmd->upload = NULL;
   cmd->upload_used = 0;
   cmd->push = NULL;
   cmd->push_bytes = 0;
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
   util_dynarray_fini(&cmd->cmds);
   util_dynarray_fini(&cmd->refs);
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

   VkResult result = vk_command_buffer_init(pool, &cmd->vk, &tvk_cmd_buffer_ops, level);
   if (result != VK_SUCCESS) {
      vk_free(&pool->alloc, cmd);
      return result;
   }
   util_dynarray_init(&cmd->cmds, NULL);
   util_dynarray_init(&cmd->refs, NULL);
   util_dynarray_init(&cmd->owned, NULL);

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

   uint32_t bytes = util_dynarray_num_elements(&cmd->cmds, uint32_t) * 4;
   if (bytes > 0 && cmd->vk.record_result == VK_SUCCESS) {
      struct tvk_device *dev = tvk_cmd_device(cmd);
      uint32_t domain = (dev->chan.pushbuf_domains & NOUVEAU_GEM_DOMAIN_GART) ?
                        NOUVEAU_GEM_DOMAIN_GART : NOUVEAU_GEM_DOMAIN_VRAM;
      cmd->push = tvk_cmd_new_bo(cmd, align(bytes, 4096), domain, true);
      if (!cmd->push) {
         vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      } else {
         memcpy(cmd->push->map, cmd->cmds.data, bytes);
         cmd->push_bytes = bytes;
      }
   }
   return vk_command_buffer_end(&cmd->vk);
}

/* Todas las órdenes van por un único canal y en orden: las barreras no tienen que hacer nada (aún) */
VKAPI_ATTR void VKAPI_CALL
tvk_CmdPipelineBarrier2(VkCommandBuffer commandBuffer, const VkDependencyInfo *pDependencyInfo)
{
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
