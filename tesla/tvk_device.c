/*
 * Dispositivo lógico, cola, memoria y buffers.
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "drm-uapi/nouveau_drm.h"
#include "util/u_math.h"
#include "vk_sync.h"
#include "vk_util.h"
#include "vulkan/wsi/wsi_common.h"

/* ---- Cola ---- */

static VkResult
tvk_queue_submit(struct vk_queue *vk_queue, struct vk_queue_submit *submit)
{
   struct tvk_device *dev = container_of(vk_queue->base.device, struct tvk_device, vk);

   VkResult result = vk_sync_wait_many(&dev->vk, submit->wait_count, submit->waits,
                                       VK_SYNC_WAIT_COMPLETE, UINT64_MAX);
   if (result != VK_SUCCESS)
      return result;

   /* De momento síncrono: se manda todo y se espera a que la gráfica acabe; luego se señala.
    * El canal ejecuta en orden, así que basta con esperar al último buffer de órdenes. */
   struct tvk_bo *last = NULL;
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      struct tvk_cmd_buffer *cmd =
         container_of(submit->command_buffers[i], struct tvk_cmd_buffer, vk);
      if (!cmd->push_bytes)
         continue;
      int ret = tvk_channel_submit(&dev->chan, cmd->push, 0, cmd->push_bytes,
                                   util_dynarray_begin(&cmd->refs),
                                   util_dynarray_num_elements(&cmd->refs, struct tvk_submit_bo));
      if (ret)
         return vk_queue_set_lost(vk_queue, "GEM_PUSHBUF: %s", strerror(-ret));
      last = cmd->push;
   }
   if (last) {
      int ret = tvk_bo_wait(dev->fd, last, true, false);
      if (ret)
         return vk_queue_set_lost(vk_queue, "esperando a la gráfica: %s", strerror(-ret));
   }

   for (uint32_t i = 0; i < submit->signal_count; i++) {
      result = vk_sync_signal(&dev->vk, submit->signals[i].sync,
                              submit->signals[i].signal_value);
      if (result != VK_SUCCESS)
         return result;
   }
   return VK_SUCCESS;
}

/* Estado inicial del canal: objetos en sus subcanales y modo lineal de M2MF */
static VkResult
tvk_channel_init_state(struct tvk_device *dev)
{
   int ret = tvk_channel_object_new(&dev->chan, TVK_HANDLE_M2MF, TVK_CLASS_M2MF);
   if (ret)
      return vk_errorf(dev, VK_ERROR_INITIALIZATION_FAILED, "objeto M2MF: %s", strerror(-ret));

   struct tvk_bo bo;
   if (tvk_bo_new(dev->fd, 4096, 0x1000, NOUVEAU_GEM_DOMAIN_GART, 0, 0, &bo))
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   if (tvk_bo_map(dev->fd, &bo)) {
      tvk_bo_free(dev->fd, &bo);
      return vk_error(dev, VK_ERROR_MEMORY_MAP_FAILED);
   }

   uint32_t *p = bo.map, n = 0;
   p[n++] = tvk_pkhdr(TVK_SUBC_M2MF, 0x0000, 1);
   p[n++] = TVK_HANDLE_M2MF;
   p[n++] = tvk_pkhdr(TVK_SUBC_M2MF, 0x0180, 3);   /* DMA_NOTIFY, DMA_BUFFER_IN, DMA_BUFFER_OUT */
   p[n++] = TVK_NOTIFIER;
   p[n++] = TVK_CTXDMA_VRAM;
   p[n++] = TVK_CTXDMA_VRAM;
   p[n++] = tvk_pkhdr(TVK_SUBC_M2MF, 0x0200, 1);   /* LINEAR_IN */
   p[n++] = 1;
   p[n++] = tvk_pkhdr(TVK_SUBC_M2MF, 0x021c, 1);   /* LINEAR_OUT */
   p[n++] = 1;

   ret = tvk_channel_submit(&dev->chan, &bo, 0, n * 4, NULL, 0);
   if (!ret)
      ret = tvk_bo_wait(dev->fd, &bo, true, false);
   tvk_bo_free(dev->fd, &bo);
   if (ret)
      return vk_errorf(dev, VK_ERROR_INITIALIZATION_FAILED, "estado inicial: %s", strerror(-ret));
   return VK_SUCCESS;
}

VkResult
tvk_queue_init(struct tvk_device *dev, struct tvk_queue *queue,
               const VkDeviceQueueCreateInfo *info)
{
   VkResult result = vk_queue_init(&queue->vk, &dev->vk, info, 0);
   if (result != VK_SUCCESS)
      return result;

   queue->vk.driver_submit = tvk_queue_submit;
   return VK_SUCCESS;
}

void
tvk_queue_finish(struct tvk_device *dev, struct tvk_queue *queue)
{
   vk_queue_finish(&queue->vk);
}

/* ---- Dispositivo ---- */

VKAPI_ATTR VkResult VKAPI_CALL
tvk_CreateDevice(VkPhysicalDevice physicalDevice,
                 const VkDeviceCreateInfo *pCreateInfo,
                 const VkAllocationCallbacks *pAllocator,
                 VkDevice *pDevice)
{
   VK_FROM_HANDLE(tvk_physical_device, pdev, physicalDevice);
   VkResult result;

   struct tvk_device *dev = vk_zalloc2(&pdev->vk.instance->alloc, pAllocator, sizeof(*dev), 8,
                                       VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!dev)
      return vk_error(pdev, VK_ERROR_OUT_OF_HOST_MEMORY);

   struct vk_device_dispatch_table dispatch_table;
   vk_device_dispatch_table_from_entrypoints(&dispatch_table, &tvk_device_entrypoints, true);
   vk_device_dispatch_table_from_entrypoints(&dispatch_table, &wsi_device_entrypoints, false);

   result = vk_device_init(&dev->vk, &pdev->vk, &dispatch_table, pCreateInfo, pAllocator);
   if (result != VK_SUCCESS)
      goto fail_alloc;

   dev->fd = open(pdev->render_path, O_RDWR | O_CLOEXEC);
   if (dev->fd < 0) {
      result = vk_errorf(pdev, VK_ERROR_INITIALIZATION_FAILED, "no se puede abrir %s",
                         pdev->render_path);
      goto fail_init;
   }
   vk_device_set_drm_fd(&dev->vk, dev->fd);
   dev->vk.submit_mode = VK_QUEUE_SUBMIT_MODE_IMMEDIATE;
   dev->vk.command_buffer_ops = &tvk_cmd_buffer_ops;

   int ret = tvk_channel_new(dev->fd, &dev->chan);
   if (ret) {
      result = vk_errorf(pdev, VK_ERROR_INITIALIZATION_FAILED, "CHANNEL_ALLOC: %s",
                         strerror(-ret));
      goto fail_fd;
   }
   result = tvk_channel_init_state(dev);
   if (result != VK_SUCCESS)
      goto fail_chan;

   if (pCreateInfo->queueCreateInfoCount > 0) {
      result = tvk_queue_init(dev, &dev->queue, &pCreateInfo->pQueueCreateInfos[0]);
      if (result != VK_SUCCESS)
         goto fail_chan;
   }

   *pDevice = tvk_device_to_handle(dev);
   return VK_SUCCESS;

fail_chan:
   tvk_channel_free(&dev->chan);
fail_fd:
   close(dev->fd);
fail_init:
   vk_device_finish(&dev->vk);
fail_alloc:
   vk_free(&dev->vk.alloc, dev);
   return result;
}

VKAPI_ATTR void VKAPI_CALL
tvk_DestroyDevice(VkDevice _device, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(tvk_device, dev, _device);
   if (!dev)
      return;

   if (dev->queue.vk.base.device)
      tvk_queue_finish(dev, &dev->queue);
   tvk_channel_free(&dev->chan);
   close(dev->fd);
   vk_device_finish(&dev->vk);
   vk_free(&dev->vk.alloc, dev);
}

/* ---- Memoria ---- */

VKAPI_ATTR VkResult VKAPI_CALL
tvk_AllocateMemory(VkDevice device,
                   const VkMemoryAllocateInfo *pAllocateInfo,
                   const VkAllocationCallbacks *pAllocator,
                   VkDeviceMemory *pMem)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   struct tvk_physical_device *pdev = tvk_device_physical(dev);

   if (pAllocateInfo->memoryTypeIndex >= pdev->type_count)
      return vk_error(dev, VK_ERROR_UNKNOWN);

   struct tvk_device_memory *mem =
      vk_device_memory_create(&dev->vk, pAllocateInfo, pAllocator, sizeof(*mem));
   if (!mem)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   uint32_t domain;
   switch (pdev->type_kind[pAllocateInfo->memoryTypeIndex]) {
   case TVK_MEM_VRAM:
   case TVK_MEM_VRAM_MAP:
      domain = NOUVEAU_GEM_DOMAIN_VRAM;
      break;
   default:
      domain = NOUVEAU_GEM_DOMAIN_GART;
      break;
   }

   /* Páginas grandes de 64 KiB en la VM de Tesla: alinear así evita mezclar tamaños de página */
   uint64_t size = align64(pAllocateInfo->allocationSize, 4096);
   int ret = tvk_bo_new(dev->fd, size, 0x10000, domain, 0, 0, &mem->bo);
   if (ret) {
      vk_device_memory_destroy(&dev->vk, pAllocator, &mem->vk);
      return vk_errorf(dev, domain == NOUVEAU_GEM_DOMAIN_VRAM ?
                            VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_ERROR_OUT_OF_HOST_MEMORY,
                       "GEM_NEW de %" PRIu64 " bytes: %s", size, strerror(-ret));
   }

   *pMem = tvk_device_memory_to_handle(mem);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
tvk_FreeMemory(VkDevice device, VkDeviceMemory _mem, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_device_memory, mem, _mem);
   if (!mem)
      return;

   tvk_bo_free(dev->fd, &mem->bo);
   vk_device_memory_destroy(&dev->vk, pAllocator, &mem->vk);
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_MapMemory2KHR(VkDevice device, const VkMemoryMapInfoKHR *pMemoryMapInfo, void **ppData)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_device_memory, mem, pMemoryMapInfo->memory);

   if (!mem) {
      *ppData = NULL;
      return VK_SUCCESS;
   }
   if (mem->bo.map)
      return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED, "la memoria ya está mapeada");

   int ret = tvk_bo_map(dev->fd, &mem->bo);
   if (ret)
      return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED, "mmap: %s", strerror(-ret));

   *ppData = (char *)mem->bo.map + pMemoryMapInfo->offset;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_UnmapMemory2KHR(VkDevice device, const VkMemoryUnmapInfoKHR *pMemoryUnmapInfo)
{
   VK_FROM_HANDLE(tvk_device_memory, mem, pMemoryUnmapInfo->memory);
   if (mem)
      tvk_bo_unmap(&mem->bo);
   return VK_SUCCESS;
}

/* Todos los tipos que se pueden mapear son coherentes */
VKAPI_ATTR VkResult VKAPI_CALL
tvk_FlushMappedMemoryRanges(VkDevice device, uint32_t count, const VkMappedMemoryRange *ranges)
{
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_InvalidateMappedMemoryRanges(VkDevice device, uint32_t count,
                                 const VkMappedMemoryRange *ranges)
{
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetDeviceMemoryCommitment(VkDevice device, VkDeviceMemory _mem, VkDeviceSize *pCommitted)
{
   VK_FROM_HANDLE(tvk_device_memory, mem, _mem);
   *pCommitted = mem->bo.size;
}

/* ---- Buffers ---- */

VKAPI_ATTR VkResult VKAPI_CALL
tvk_CreateBuffer(VkDevice device, const VkBufferCreateInfo *pCreateInfo,
                 const VkAllocationCallbacks *pAllocator, VkBuffer *pBuffer)
{
   VK_FROM_HANDLE(tvk_device, dev, device);

   if (pCreateInfo->flags & VK_BUFFER_CREATE_SPARSE_BINDING_BIT)
      return vk_error(dev, VK_ERROR_FEATURE_NOT_PRESENT);

   struct tvk_buffer *buffer =
      vk_buffer_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*buffer));
   if (!buffer)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   *pBuffer = tvk_buffer_to_handle(buffer);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
tvk_DestroyBuffer(VkDevice device, VkBuffer _buffer, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_buffer, buffer, _buffer);
   if (buffer)
      vk_buffer_destroy(&dev->vk, pAllocator, &buffer->vk);
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetDeviceBufferMemoryRequirements(VkDevice device,
                                      const VkDeviceBufferMemoryRequirements *pInfo,
                                      VkMemoryRequirements2 *pMemoryRequirements)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   struct tvk_physical_device *pdev = tvk_device_physical(dev);

   /* 256: lo que pide un buffer de constantes (minUniformBufferOffsetAlignment) */
   const uint32_t align = 256;
   pMemoryRequirements->memoryRequirements = (VkMemoryRequirements) {
      .size = align64(pInfo->pCreateInfo->size, align),
      .alignment = align,
      .memoryTypeBits = BITFIELD_MASK(pdev->type_count),
   };

   vk_foreach_struct(stype, ext, pMemoryRequirements->pNext) {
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

VKAPI_ATTR VkResult VKAPI_CALL
tvk_BindBufferMemory2(VkDevice device, uint32_t bindInfoCount,
                      const VkBindBufferMemoryInfo *pBindInfos)
{
   for (uint32_t i = 0; i < bindInfoCount; i++) {
      VK_FROM_HANDLE(tvk_device_memory, mem, pBindInfos[i].memory);
      VK_FROM_HANDLE(tvk_buffer, buffer, pBindInfos[i].buffer);

      buffer->mem = mem;
      buffer->offset = pBindInfos[i].memoryOffset;
      buffer->addr = mem->bo.offset + pBindInfos[i].memoryOffset;

      const VkBindMemoryStatusKHR *status =
         vk_find_struct_const(pBindInfos[i].pNext, BIND_MEMORY_STATUS_KHR);
      if (status && status->pResult)
         *status->pResult = VK_SUCCESS;
   }
   return VK_SUCCESS;
}
