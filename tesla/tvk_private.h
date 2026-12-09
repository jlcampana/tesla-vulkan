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
#include "vk_descriptor_set_layout.h"
#include "vk_pipeline_layout.h"
#include "vk_shader.h"
#include "util/list.h"
#include "util/simple_mtx.h"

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
#define TVK_HANDLE_3D   0xbeef5097
#define TVK_HANDLE_CP   0xbeef50c0
#define TVK_CLASS_CP    0x50c0       /* el driver OpenGL usa NV50_COMPUTE en MCP89; NVA3_COMPUTE solo en a3/a5/a8 */

/* Segmentos de código (como nv50): VP, FP y GP de 512 KiB cada uno; el cálculo usa el de FP */
#define TVK_CODE_SEG_LOG2 19
#define TVK_CODE_SEG_FP   1

/* Buffers de constantes del hardware (127 como máximo) y ranuras cX[] de los programas */
#define TVK_CB_PCP   126   /* constantes de empuje del cálculo → c0 */
#define TVK_CB_AUX   127   /* auxiliar del compilador → c15 */
#define TVK_CB_UBO0  96    /* UBO i del cálculo → buffer 96+i → c(1+i) */
#define TVK_CB_AUX_MEMBAR_OFFSET 0x6c4
#define TVK_CB_AUX_BUF_INFO(i) (0x3c4 + (i) * 12 * 4)
#define TVK_MAX_SSBOS 15   /* g[0..14]; g[15] es toda la memoria (lo usa el compilador para las barreras) */
#define TVK_MAX_UBOS  14   /* c1..c14 */
#define TVK_MAX_SETS  4
#define TVK_MAX_PUSH  128
#define TVK_MAX_DYNAMIC 16
/* La gráfica guarda en s[0x00..0x14] los tamaños e índices del grid: las variables compartidas van después */
#define TVK_SHARED_BASE 0x20
#define TVK_SHARED_SIZE (16 << 10)
#define TVK_TLS_TEMPS   16          /* registros temporales vec4 por hilo en memoria local (scratch) */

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

   uint32_t class_3d;
   uint32_t tp_count, mp_per_tp;

   /* Memoria propia del dispositivo; va en todos los envíos */
   struct tvk_bo code;       /* segmentos de código, mapeado por la BAR */
   struct tvk_bo stack;
   struct tvk_bo tls;
   struct tvk_bo uniforms;   /* 64 KiB para PCP (constantes de empuje) y 64 KiB para AUX; los UBO van directos */
   struct tvk_bo txc;        /* tablas TIC/TSC */
   uint32_t tls_bytes;       /* por hilo */

   /* Anillo de órdenes: los command buffers se copian aquí al enviarlos. Nunca se libera mientras vive
    * el dispositivo: si se libera un buffer de órdenes y otro reutiliza su dirección virtual, el DMA
    * pusher de MCP89 lee a veces lo antiguo (TLB del FIFO sin vaciar). El driver OpenGL hace igual. */
   struct tvk_bo ring;
   uint32_t ring_used;
   struct util_dynarray old_rings;   /* struct tvk_bo: anillos que se quedaron pequeños */

   simple_mtx_t code_lock;
   uint32_t code_fp_used;    /* reparto simple del segmento FP (sin liberar todavía) */
};

VK_DEFINE_HANDLE_CASTS(tvk_device, vk.base, VkDevice, VK_OBJECT_TYPE_DEVICE)

/* BOs del dispositivo que tienen que ir en cada envío */
#define TVK_DEVICE_BO_COUNT 5
static inline void
tvk_device_bos(struct tvk_device *dev, struct tvk_submit_bo *out)
{
   out[0] = (struct tvk_submit_bo) { &dev->code, false };
   out[1] = (struct tvk_submit_bo) { &dev->stack, true };
   out[2] = (struct tvk_submit_bo) { &dev->tls, true };
   out[3] = (struct tvk_submit_bo) { &dev->uniforms, true };
   out[4] = (struct tvk_submit_bo) { &dev->txc, false };
}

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

/* ---- Descriptores ---- */

/* Por ahora solo buffers: lo que hace falta para programarlos en ranuras g[] (SSBO) y c[] (UBO) */
struct tvk_descriptor {
   uint64_t addr;
   uint32_t range;
   struct tvk_bo *bo;
};

struct tvk_descriptor_set_binding {
   VkDescriptorType type;
   uint32_t count;
   uint32_t desc_index;    /* primer descriptor del conjunto */
   uint32_t dynamic_index; /* primer desplazamiento dinámico (si es _DYNAMIC) */
};

struct tvk_descriptor_set_layout {
   struct vk_descriptor_set_layout vk;
   uint32_t desc_count;
   uint32_t binding_count;
   struct tvk_descriptor_set_binding binding[];
};

VK_DEFINE_NONDISP_HANDLE_CASTS(tvk_descriptor_set_layout, vk.base, VkDescriptorSetLayout,
                               VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT)

static inline struct tvk_descriptor_set_layout *
tvk_set_layout(struct vk_descriptor_set_layout *l)
{
   return container_of(l, struct tvk_descriptor_set_layout, vk);
}

struct tvk_descriptor_pool {
   struct vk_object_base base;
   struct list_head sets;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(tvk_descriptor_pool, base, VkDescriptorPool,
                               VK_OBJECT_TYPE_DESCRIPTOR_POOL)

struct tvk_descriptor_set {
   struct vk_object_base base;
   struct list_head link;
   struct tvk_descriptor_set_layout *layout;
   struct tvk_descriptor desc[];
};

VK_DEFINE_NONDISP_HANDLE_CASTS(tvk_descriptor_set, base, VkDescriptorSet,
                               VK_OBJECT_TYPE_DESCRIPTOR_SET)

/* ---- Shaders ---- */

/* Qué descriptor va en cada ranura de buffer del programa */
struct tvk_slot {
   uint8_t set;
   uint8_t dynamic;        /* 1 si lleva desplazamiento dinámico */
   uint16_t dynamic_index; /* dentro del conjunto */
   uint32_t desc_index;
};

struct tvk_shader {
   struct vk_shader vk;
   uint32_t *code;
   uint32_t code_size;
   uint32_t code_base;     /* dentro del segmento FP */
   uint32_t max_gpr;
   uint32_t smem_size;
   uint32_t tls_space;
   uint16_t block[3];
   uint8_t num_barriers;
   uint8_t ssbo_count, ubo_count;
   struct tvk_slot ssbo[TVK_MAX_SSBOS];
   struct tvk_slot ubo[TVK_MAX_UBOS];
};

extern const struct vk_device_shader_ops tvk_device_shader_ops;

/* ---- Command buffers ---- */

struct tvk_cmd_buffer {
   struct vk_command_buffer vk;
   struct util_dynarray cmds;    /* uint32_t: órdenes grabadas */
   struct util_dynarray refs;    /* struct tvk_submit_bo: BOs que usan las órdenes */
   struct util_dynarray owned;   /* struct tvk_bo *: BOs propios (temporales y el de órdenes) */
   struct tvk_bo *upload;
   uint32_t upload_used;

   struct {
      struct tvk_shader *shader;
      struct tvk_descriptor_set *sets[TVK_MAX_SETS];
      uint32_t dynamic[TVK_MAX_SETS][TVK_MAX_DYNAMIC];
      uint8_t push[TVK_MAX_PUSH];
   } cs;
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

int tvk_device_run(struct tvk_device *dev, const uint32_t *words, uint32_t bytes,
                   const struct tvk_submit_bo *bos, uint32_t bo_count);
int tvk_device_wait_idle(struct tvk_device *dev);

VkResult tvk_queue_init(struct tvk_device *dev, struct tvk_queue *queue,
                        const VkDeviceQueueCreateInfo *info);
void tvk_queue_finish(struct tvk_device *dev, struct tvk_queue *queue);

#endif
