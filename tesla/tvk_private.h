/*
 * Driver Vulkan «tesla» (prefijo tvk_) para GeForce Tesla (nv50) con la clase 3D NVA3: GT215/216/218 y
 * MCP89 (GeForce 320M del Mac mini 2010). Hecho sobre el runtime Vulkan común de Mesa; NVK (Kepler+) y
 * el driver OpenGL nv50 de Mesa sirven de referencia.
 * SPDX-License-Identifier: MIT
 */
#ifndef TVK_PRIVATE_H
#define TVK_PRIVATE_H

#include <sys/types.h>

#include "tvk_drm.h"
#include "tvk_entrypoints.h"

#include "vk_buffer.h"
#include "vk_device.h"
#include "vk_device_memory.h"
#include "vk_instance.h"
#include "vk_log.h"
#include "vk_physical_device.h"
#include "vk_queue.h"
#include "vk_sync.h"

#define TVK_VENDOR_ID 0x10de
#define TVK_MAX_MEMORY_HEAPS 2
#define TVK_MAX_MEMORY_TYPES 3

/* Cómo se reserva cada tipo de memoria que se ofrece */
enum tvk_mem_kind {
   TVK_MEM_VRAM,        /* los 256 MB que el firmware reserva para la gráfica; sin mapear en la CPU */
   TVK_MEM_VRAM_MAP,    /* VRAM mapeable en la CPU (por la BAR, sin caché) */
   TVK_MEM_GART,        /* RAM del sistema vista por la gráfica */
};

struct tvk_instance {
   struct vk_instance vk;
   uint8_t driver_build_sha[20];
   uint32_t debug_flags;
};

VK_DEFINE_HANDLE_CASTS(tvk_instance, vk.base, VkInstance, VK_OBJECT_TYPE_INSTANCE)

struct tvk_physical_device {
   struct vk_physical_device vk;

   char render_path[64];
   dev_t render_dev;
   uint32_t chipset;      /* 0xaf = MCP89 */
   uint32_t pci_device;
   uint64_t vram_size;
   uint64_t gart_size;
   uint64_t bar_size;

   uint32_t heap_count;
   VkMemoryHeap heaps[TVK_MAX_MEMORY_HEAPS];
   uint32_t type_count;
   VkMemoryType types[TVK_MAX_MEMORY_TYPES];
   enum tvk_mem_kind type_kind[TVK_MAX_MEMORY_TYPES];

   struct vk_sync_type syncobj_type;
   const struct vk_sync_type *sync_types[2];
};

VK_DEFINE_HANDLE_CASTS(tvk_physical_device, vk.base, VkPhysicalDevice,
                       VK_OBJECT_TYPE_PHYSICAL_DEVICE)

struct tvk_queue {
   struct vk_queue vk;
};

struct tvk_device {
   struct vk_device vk;
   int fd;
   struct tvk_queue queue;
};

VK_DEFINE_HANDLE_CASTS(tvk_device, vk.base, VkDevice, VK_OBJECT_TYPE_DEVICE)

static inline struct tvk_physical_device *
tvk_device_physical(struct tvk_device *dev)
{
   return (struct tvk_physical_device *)dev->vk.physical;
}

struct tvk_device_memory {
   struct vk_device_memory vk;
   struct tvk_bo bo;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(tvk_device_memory, vk.base, VkDeviceMemory,
                               VK_OBJECT_TYPE_DEVICE_MEMORY)

struct tvk_buffer {
   struct vk_buffer vk;
   struct tvk_device_memory *mem;
   uint64_t offset;   /* dentro de mem */
   uint64_t addr;     /* dirección en la GPU (mem->bo.offset + offset) */
};

VK_DEFINE_NONDISP_HANDLE_CASTS(tvk_buffer, vk.base, VkBuffer, VK_OBJECT_TYPE_BUFFER)

VkResult tvk_create_drm_physical_device(struct vk_instance *vk_instance,
                                        struct _drmDevice *drm_device,
                                        struct vk_physical_device **out);
void tvk_physical_device_destroy(struct vk_physical_device *vk_pdev);

VkResult tvk_queue_init(struct tvk_device *dev, struct tvk_queue *queue,
                        const VkDeviceQueueCreateInfo *info);
void tvk_queue_finish(struct tvk_device *dev, struct tvk_queue *queue);

#endif
