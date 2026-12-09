/*
 * Eventos y buffer views.
 * Un evento es una palabra en un BO de GART mapeado: la CPU la lee y escribe directamente y la gráfica la
 * escribe con M2MF. Como el envío es síncrono y la cola ejecuta en orden, esperar a un evento en un command
 * buffer se reduce a serializar.
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

#include <string.h>

#include "drm-uapi/nouveau_drm.h"
#include "nv50/g80_texture.xml.h"

struct tvk_event {
   struct vk_object_base base;
   struct tvk_bo bo;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(tvk_event, base, VkEvent, VK_OBJECT_TYPE_EVENT)

VKAPI_ATTR VkResult VKAPI_CALL
tvk_CreateEvent(VkDevice device, const VkEventCreateInfo *pCreateInfo,
                const VkAllocationCallbacks *pAllocator, VkEvent *pEvent)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   struct tvk_event *ev = vk_object_zalloc(&dev->vk, pAllocator, sizeof(*ev), VK_OBJECT_TYPE_EVENT);
   if (!ev)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   if (tvk_bo_new(dev->fd, 4096, 0x1000, NOUVEAU_GEM_DOMAIN_GART, 0, 0, &ev->bo) ||
       tvk_bo_map(dev->fd, &ev->bo)) {
      tvk_bo_free(dev->fd, &ev->bo);
      vk_object_free(&dev->vk, pAllocator, ev);
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
   *(volatile uint32_t *)ev->bo.map = 0;
   *pEvent = tvk_event_to_handle(ev);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
tvk_DestroyEvent(VkDevice device, VkEvent event, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_event, ev, event);
   if (!ev)
      return;
   tvk_bo_free(dev->fd, &ev->bo);
   vk_object_free(&dev->vk, pAllocator, ev);
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_GetEventStatus(VkDevice device, VkEvent event)
{
   VK_FROM_HANDLE(tvk_event, ev, event);
   return *(volatile uint32_t *)ev->bo.map ? VK_EVENT_SET : VK_EVENT_RESET;
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_SetEvent(VkDevice device, VkEvent event)
{
   VK_FROM_HANDLE(tvk_event, ev, event);
   *(volatile uint32_t *)ev->bo.map = 1;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_ResetEvent(VkDevice device, VkEvent event)
{
   VK_FROM_HANDLE(tvk_event, ev, event);
   *(volatile uint32_t *)ev->bo.map = 0;
   return VK_SUCCESS;
}

static void
cmd_write_event(struct tvk_cmd_buffer *cmd, struct tvk_event *ev, uint32_t value)
{
   struct tvk_bo *bo;
   uint32_t off;
   void *map;
   if (tvk_cmd_upload(cmd, 4, 16, &bo, &off, &map) != VK_SUCCESS)
      return;
   memcpy(map, &value, 4);
   /* el evento se pone cuando ha terminado lo anterior */
   tvk_cmd_serialize(cmd);
   tvk_cmd_ref_bo(cmd, &ev->bo, true);
   tvk_cmd_m2mf_copy(cmd, ev->bo.offset, bo->offset + off, 4);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdSetEvent2(VkCommandBuffer commandBuffer, VkEvent event, const VkDependencyInfo *pDependencyInfo)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_event, ev, event);
   cmd_write_event(cmd, ev, 1);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdResetEvent2(VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags2 stageMask)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_event, ev, event);
   cmd_write_event(cmd, ev, 0);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdWaitEvents2(VkCommandBuffer commandBuffer, uint32_t eventCount, const VkEvent *pEvents,
                   const VkDependencyInfo *pDependencyInfos)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   /* Un evento que pone la CPU después de enviar no puede llegar a tiempo con envíos síncronos: la
    * espera se queda en ordenar lo anterior con lo siguiente */
   tvk_cmd_serialize(cmd);
}

/* ---- Buffer views (texel buffers uniformes) ---- */

VKAPI_ATTR VkResult VKAPI_CALL
tvk_CreateBufferView(VkDevice device, const VkBufferViewCreateInfo *pCreateInfo,
                     const VkAllocationCallbacks *pAllocator, VkBufferView *pView)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_buffer, buf, pCreateInfo->buffer);
   struct tvk_buffer_view *view = vk_buffer_view_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*view));
   if (!view)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   const struct tvk_format *fmt = tvk_format(view->vk.format);
   if (fmt && (fmt->flags & TVK_FMT_TEX) && buf->mem) {
      /* como nv50_create_texture_view con PIPE_BUFFER: lineal, coordenadas sin normalizar */
      uint64_t addr = buf->addr + view->vk.offset;
      uint32_t tic[8] = {
         fmt->tic,
         (uint32_t)addr,
         0x00001000 | G80_TIC_2_BORDER_SOURCE_COLOR | G80_TIC_2_LAYOUT_PITCH |
            G80_TIC_2_TEXTURE_TYPE_ONE_D_BUFFER | ((addr >> 32) & 0xff),
         0,
         (uint32_t)view->vk.elements,
         0, 0, 0,
      };
      view->tic = tvk_txc_alloc(dev, false, tic);
   }
   *pView = tvk_buffer_view_to_handle(view);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
tvk_DestroyBufferView(VkDevice device, VkBufferView bufferView, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_buffer_view, view, bufferView);
   if (!view)
      return;
   tvk_txc_free(dev, false, view->tic);
   vk_buffer_view_destroy(&dev->vk, pAllocator, &view->vk);
}
