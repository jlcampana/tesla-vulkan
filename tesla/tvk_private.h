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
#include "vk_command_buffer.h"
#include "util/u_dynarray.h"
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

/* Subcanales y objetos de motor (los mismos números que el driver OpenGL nv50) */
#define TVK_SUBC_3D   3
#define TVK_SUBC_2D   4
#define TVK_SUBC_M2MF 5
#define TVK_SUBC_CP   6
#define TVK_HANDLE_M2MF 0xbeef5039
#define TVK_CLASS_M2MF  0x5039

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
   struct tvk_channel chan;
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

struct tvk_cmd_buffer {
   struct vk_command_buffer vk;
   struct util_dynarray cmds;    /* uint32_t: órdenes grabadas */
   struct util_dynarray refs;    /* struct tvk_submit_bo: BOs que usan las órdenes */
   struct util_dynarray owned;   /* struct tvk_bo *: BOs propios (temporales y el de órdenes) */
   struct tvk_bo *upload;
   uint32_t upload_used;
   struct tvk_bo *push;          /* las órdenes ya en un BO (tras vkEndCommandBuffer) */
   uint32_t push_bytes;
};

VK_DEFINE_HANDLE_CASTS(tvk_cmd_buffer, vk.base, VkCommandBuffer, VK_OBJECT_TYPE_COMMAND_BUFFER)

extern const struct vk_command_buffer_ops tvk_cmd_buffer_ops;

uint32_t *tvk_cmd_space(struct tvk_cmd_buffer *cmd, uint32_t words);
void tvk_cmd_ref_bo(struct tvk_cmd_buffer *cmd, struct tvk_bo *bo, bool write);
VkResult tvk_cmd_upload(struct tvk_cmd_buffer *cmd, uint32_t size, uint32_t align,
                        struct tvk_bo **bo_out, uint32_t *offset_out, void **map_out);
void tvk_cmd_m2mf_copy(struct tvk_cmd_buffer *cmd, uint64_t dst, uint64_t src, uint64_t size);

VkResult tvk_create_drm_physical_device(struct vk_instance *vk_instance,
                                        struct _drmDevice *drm_device,
                                        struct vk_physical_device **out);
void tvk_physical_device_destroy(struct vk_physical_device *vk_pdev);

VkResult tvk_queue_init(struct tvk_device *dev, struct tvk_queue *queue,
                        const VkDeviceQueueCreateInfo *info);
void tvk_queue_finish(struct tvk_device *dev, struct tvk_queue *queue);

#endif
