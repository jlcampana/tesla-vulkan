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
#include "vk_image.h"
#include "vk_graphics_state.h"
#include "vk_command_buffer.h"
#include "vk_meta.h"
#include "util/u_dynarray.h"
#include "util/format/u_formats.h"
#include "util/hash_table.h"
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
#include "util/bitset.h"
#include "util/u_math.h"
#include "util/log.h"
#include "vk_sampler.h"
#include "vk_buffer_view.h"
#include "vulkan/wsi/wsi_common.h"

#define TVK_VENDOR_ID 0x10de
#define TVK_MAX_MEMORY_HEAPS 2
#define TVK_MAX_MEMORY_TYPES 16   /* lineal, 10 en mosaico (5 con muestras), BAR y GART */

/* Subcanales y objetos de motor (los mismos números que el driver OpenGL nv50) */
#define TVK_SUBC_3D   3
#define TVK_SUBC_2D   4
#define TVK_SUBC_M2MF 5
#define TVK_SUBC_CP   6
#define TVK_HANDLE_M2MF 0xbeef5039
#define TVK_CLASS_M2MF  0x5039
#define TVK_HANDLE_3D   0xbeef5097
#define TVK_HANDLE_CP   0xbeef50c0
#define TVK_HANDLE_2D   0xbeef502d
#define TVK_CLASS_2D    0x502d
#define TVK_CLASS_CP    0x50c0       /* el driver OpenGL usa NV50_COMPUTE en MCP89; NVA3_COMPUTE solo en a3/a5/a8 */

/* Segmentos de código (como nv50): VP, FP y GP de 512 KiB cada uno; el cálculo usa el de FP */
#define TVK_CODE_SEG_LOG2 19
#define TVK_CODE_SEG_VP   0
#define TVK_CODE_SEG_FP   1
#define TVK_CODE_SEG_GP   2

/* Buffers de constantes del hardware (127 como máximo) y ranuras cX[] de los programas */
#define TVK_CB_PCP   126   /* constantes de empuje del cálculo → c0 */
#define TVK_CB_AUX   127   /* auxiliar del compilador → c15 */
#define TVK_CB_UBO0  96    /* UBO i del cálculo → buffer 96+i → c(1+i) */
#define TVK_CB_PVP   123   /* constantes de empuje de los vértices → c0 */
#define TVK_CB_PFP   125   /* constantes de empuje de los fragmentos → c0 */
#define TVK_CB_PGP   124   /* constantes de empuje de la geometría → c0 */
#define TVK_CB_GS_UBO0 48  /* UBO j de la geometría → buffer 48+j → c(1+j) */
#define TVK_CB_VS_UBO0 64  /* UBO j de los vértices → buffer 64+j → c(1+j) */
#define TVK_CB_FS_UBO0 80  /* UBO j de los fragmentos → buffer 80+j → c(1+j) */
#define TVK_CB_AUX_TEX_MS_OFFSET 0x080
#define TVK_CB_AUX_MS_OFFSET     0x280
#define TVK_CB_AUX_SAMPLE_OFFSET 0x380
#define TVK_CB_AUX_MEMBAR_OFFSET 0x6c4
#define TVK_CB_AUX_RUNOUT_OFFSET (0x10000 - 0x10)
#define TVK_CB_AUX_DRAW_OFFSET   0x700   /* first_vertex, base_instance, draw_id, view_index del draw en curso */
#define TVK_CB_AUX_BASE_WG_OFFSET 0x710  /* base del grid (DispatchBase) del dispatch en curso */
#define TVK_CB_AUX_UNOS_OFFSET   0x71c  /* 0xffffffff (opaco para el codegen; ver tvk_lower_final_instr) */
/* SSBO de los shaders gráficos: {desplazamiento en palabras dentro de la memoria, tamaño en bytes} por etapa */
#define TVK_CB_AUX_SSBO(stage, i) (0x800 + (stage) * 0x80 + (i) * 8)
/* textureGather con comparación: operación (VkCompareOp) del sampler de cada unidad, por etapa (3 = cálculo) */
#define TVK_CB_AUX_CMP(stage, s) (0xa00 + (stage) * 0x40 + (s) * 4)

/* Tabla de texturas (TIC) y de samplers (TSC) en dev->txc: 2048 entradas de 32 bytes cada una */
#define TVK_TIC_COUNT 2048
#define TVK_TSC_OFFSET 0x10000
#define TVK_CB_AUX_BUF_INFO(i) (0x3c4 + (i) * 12 * 4)
#define TVK_SU_INFO_FORMAT 0x14   /* palabra libre del bloque de la superficie: enum pipe_format de la vista */
#define TVK_MAX_SSBOS 15   /* g[0..14]; g[15] es toda la memoria (lo usa el compilador para las barreras) */
#define TVK_MAX_UBOS  14   /* c1..c14 */
#define TVK_MAX_IMAGES 8   /* de almacenamiento: en cálculo, ranuras g[] tras los SSBO */
#define TVK_MAX_TEXTURES 16  /* unidades de textura por etapa (TEX_LIMITS 0x54: 16 TIC, 16 TSC) */
#define TVK_MAX_SETS  4
#define TVK_MAX_PUSH  128
#define TVK_MAX_DYNAMIC 16
/* La gráfica guarda en s[0x00..0x14] los tamaños e índices del grid: las variables compartidas van después */
#define TVK_SHARED_BASE 0x20
#define TVK_SHARED_SIZE (16 << 10)
#define TVK_TLS_TEMPS   16          /* registros temporales vec4 por hilo en memoria local al empezar (scratch) */
#define TVK_TLS_MAX     4096        /* lo más por hilo (crece al crear shaders que piden más; 24 MiB en la 320M) */

/* Cómo se reserva cada tipo de memoria que se ofrece */
struct tvk_mem_type {
   uint32_t domain;   /* NOUVEAU_GEM_DOMAIN_VRAM o _GART */
   uint8_t kind;      /* tipo de almacenamiento del hardware: 0 = lineal */
};

/* ---- Formatos ---- */
#define TVK_FMT_RT      (1 << 0)   /* render target de color */
#define TVK_FMT_BLEND   (1 << 1)
#define TVK_FMT_TEX     (1 << 2)
#define TVK_FMT_VTX     (1 << 3)
#define TVK_FMT_ZS      (1 << 4)
#define TVK_FMT_STENCIL (1 << 5)
#define TVK_FMT_SRGB    (1 << 6)
#define TVK_FMT_INT     (1 << 7)   /* UINT/SINT: sin filtro lineal ni mezcla */
#define TVK_FMT_EMUL    (1 << 8)   /* BC6H/BC7: en memoria descomprimido; se descomprime al subir con la CPU */

struct tvk_format {
   VkFormat vk;
   uint8_t bpp;       /* bytes por píxel (por bloque si es comprimido) */
   uint8_t kind;      /* tipo de memoria en mosaico */
   uint32_t rt;       /* formato de superficie (color) o de zeta */
   uint32_t tic;      /* palabra 0 de la TIC (tamaños, tipos y fuentes) */
   uint32_t vtx;      /* formato de atributo de vértice */
   uint16_t flags;
   uint8_t blk;       /* comprimidos: lado del bloque (4); 0 = sin comprimir */
};

const struct tvk_format *tvk_format(VkFormat format);

/* Ancho o alto en bloques (en píxeles si el formato no está comprimido) */
static inline uint32_t
tvk_fmt_blocks(const struct tvk_format *f, uint32_t px)
{
   return f->blk ? (px + f->blk - 1) / f->blk : px;
}

#define TVK_TILED_KIND_COUNT 10
extern const uint8_t tvk_tiled_kinds[TVK_TILED_KIND_COUNT];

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
   uint16_t pci_domain;   /* VK_EXT_pci_bus_info y deviceUUID */
   uint8_t pci_bus, pci_dev, pci_func;
   uint64_t vram_size;
   uint64_t gart_size;
   uint64_t bar_size;

   uint32_t heap_count;
   VkMemoryHeap heaps[TVK_MAX_MEMORY_HEAPS];
   uint64_t heap_used[TVK_MAX_MEMORY_HEAPS];   /* memory_budget: lo asignado por este proceso (p_atomic) */
   uint32_t type_count;
   VkMemoryType types[TVK_MAX_MEMORY_TYPES];
   struct tvk_mem_type mem[TVK_MAX_MEMORY_TYPES];

   struct vk_sync_type syncobj_type;
   const struct vk_sync_type *sync_types[2];

   struct wsi_device wsi_device;
};

#if defined(VK_USE_PLATFORM_WAYLAND_KHR) || defined(VK_USE_PLATFORM_XCB_KHR) || \
    defined(VK_USE_PLATFORM_XLIB_KHR)
#define TVK_USE_WSI_PLATFORM
#endif

VK_DEFINE_HANDLE_CASTS(tvk_physical_device, vk.base, VkPhysicalDevice,
                       VK_OBJECT_TYPE_PHYSICAL_DEVICE)

struct tvk_queue {
   struct vk_queue vk;
};

struct tvk_device {
   struct vk_device vk;
   struct vk_device_dispatch_table cmd_dispatch;   /* para reproducir los secundarios */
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
   struct tvk_bo ceros;      /* 256 bytes a cero: los UBO nulos (nullDescriptor) */
   struct vk_meta_device meta;   /* blits que el motor 2D no hace (tvk_meta.c) */
   uint32_t tls_bytes;       /* por hilo */
   /* Memoria local mayor para un shader que la pide (tvk_tls_crecer): el BO nuevo espera en tls_nuevo hasta el
    * siguiente envío, que lo pone en LOCAL_ADDRESS (en el hilo de la cola, con la gráfica parada) */
   simple_mtx_t tls_lock;
   uint32_t tls_pedido;      /* lo más que se ha pedido (por hilo) */
   struct tvk_bo tls_nuevo;
   uint32_t tls_nuevo_bytes;

   /* Anillo de órdenes: los command buffers se copian aquí al enviarlos. Nunca se libera mientras vive
    * el dispositivo: si se libera un buffer de órdenes y otro reutiliza su dirección virtual, el DMA
    * pusher de MCP89 lee a veces lo antiguo (TLB del FIFO sin vaciar). El driver OpenGL hace igual. */
   struct tvk_bo ring;
   uint32_t ring_used;
   struct util_dynarray old_rings;   /* struct tvk_bo: anillos que se quedaron pequeños */

   simple_mtx_t code_lock;
   uint32_t code_used[3];    /* reparto simple de cada segmento VP/FP/GP (sin liberar todavía) */
   simple_mtx_t txc_lock;
   /* BOs compartidos (exportados o importados): GEM da el mismo handle a cada importación en este fd, así que se
    * cuentan y solo se cierra con la última memoria (handle → número de memorias) */
   simple_mtx_t bo_refs_lock;
   /* bufferDeviceAddress: las memorias con dirección (van en los envíos que usan la memoria global, porque el shader
    * puede llegar a cualquiera) y la TIC RGBA32UI de [0, 2 GiB) para leerla en los shaders gráficos */
   simple_mtx_t bda_lock;
   struct list_head bda;
   uint32_t bda_count;
   bool run_global;
   uint16_t global_tic;
   struct hash_table_u64 *bo_refs;
   BITSET_DECLARE(tic_used, TVK_TIC_COUNT);
   struct tvk_shader *fs_vacio;   /* para pipelines sin fragment shader (se compila la primera vez) */
   uint16_t null_tsc;   /* sampler por defecto (más cercano, recortar al borde) para unidades sin sampler */
   BITSET_DECLARE(tsc_used, TVK_TIC_COUNT);
   BITSET_DECLARE(tsc_unnorm, TVK_TIC_COUNT);   /* samplers con unnormalizedCoordinates (bajo txc_lock) */
   struct tvk_sampler *tsc_smp[TVK_TIC_COUNT];  /* entrada TSC → sampler (bajo txc_lock) */
};

VK_DEFINE_HANDLE_CASTS(tvk_device, vk.base, VkDevice, VK_OBJECT_TYPE_DEVICE)

/* BOs del dispositivo que tienen que ir en cada envío */
#define TVK_DEVICE_BO_COUNT 6
static inline void
tvk_device_bos(struct tvk_device *dev, struct tvk_submit_bo *out)
{
   out[0] = (struct tvk_submit_bo) { &dev->code, false };
   out[1] = (struct tvk_submit_bo) { &dev->stack, true };
   out[2] = (struct tvk_submit_bo) { &dev->tls, true };
   out[3] = (struct tvk_submit_bo) { &dev->uniforms, true };
   out[4] = (struct tvk_submit_bo) { &dev->txc, false };
   out[5] = (struct tvk_submit_bo) { &dev->ceros, false };
}

static inline struct tvk_physical_device *
tvk_device_physical(struct tvk_device *dev)
{
   return (struct tvk_physical_device *)dev->vk.physical;
}

struct tvk_device_memory {
   struct vk_device_memory vk;
   struct tvk_bo bo;
   uint8_t kind;
   bool exported;   /* pasada como dma-buf (presentación) */
   uint16_t ssbo_tic;   /* TIC R32UI de toda la memoria, para los SSBO de los shaders gráficos (0 = sin crear) */
   uint8_t heap;
   uint64_t contada;    /* bytes sumados a heap_used (0 en las importadas) */
   struct list_head bda_link;   /* en dev->bda si se reservó con VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT */
   bool bda;
   uint64_t map_size;   /* mapeo colocado (VK_EXT_map_memory_placed): su tamaño, que puede ser menor que el BO */
};

uint16_t tvk_memory_ssbo_tic(struct tvk_device *dev, struct tvk_device_memory *mem);
uint16_t tvk_global_tic(struct tvk_device *dev);

/* Tipos de memoria lineales (buffers e imágenes lineales) o los de un tipo de mosaico */
uint32_t tvk_memory_type_bits(struct tvk_physical_device *pdev, uint8_t kind);
uint8_t tvk_ms_kind(const struct tvk_format *f);
struct tvk_cmd_buffer;
struct tvk_image;
void tvk_resolve(struct tvk_cmd_buffer *cmd, struct tvk_image *src, uint32_t slevel, uint32_t slayer,
                 VkOffset2D so, struct tvk_image *dst, uint32_t dlevel, uint32_t dlayer, VkOffset2D dof,
                 VkExtent2D ext);
uint64_t tvk_zs_guardar(struct tvk_cmd_buffer *cmd, struct tvk_image *img, uint32_t level, uint32_t layer,
                        VkOffset2D o, VkExtent2D e);
void tvk_zs_restaurar(struct tvk_cmd_buffer *cmd, struct tvk_image *img, uint32_t level, uint32_t layer,
                      VkOffset2D o, VkExtent2D e, VkImageAspectFlags conservar, uint64_t tmp);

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
   uint16_t tic, tsc;   /* imágenes con sampler: entradas de las tablas (0 = ninguna) */
   struct tvk_image_view *view;   /* imágenes: para las TIC de textureGather de otro componente */
   uint8_t bpp;                   /* texel buffers de almacenamiento: bytes por elemento */
   uint16_t pformat;              /* texel buffers de almacenamiento: enum pipe_format */
};

struct tvk_descriptor_set_binding {
   VkDescriptorType type;
   uint32_t count;
   uint32_t desc_index;    /* primer descriptor del conjunto */
   uint32_t dynamic_index; /* primer desplazamiento dinámico (si es _DYNAMIC) */
   int32_t imm_index;      /* primer sampler inmutable en layout->imm, o -1 */
   uint32_t inline_off;    /* bloques uniformes inline: desplazamiento en el BO del conjunto y tamaño en bytes */
   uint32_t inline_size;
};

struct tvk_descriptor_set_layout {
   struct vk_descriptor_set_layout vk;
   uint32_t desc_count;
   uint32_t binding_count;
   uint16_t *imm;          /* entradas TSC de los samplers inmutables (tras binding[]) */
   /* bloques inline: todos en un BO por conjunto, que se ve como un UBO (el descriptor inline_desc); cada
    * bloque va a su desplazamiento, alineado como los UBO */
   uint32_t inline_bytes;
   uint32_t inline_desc;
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
   struct tvk_bo inl;      /* bloques uniformes inline (si el layout tiene) */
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
   uint8_t comp;           /* texturas: textureGather de este componente (0 = rojo / uso normal) */
   uint8_t ssbo;           /* texturas: SSBO de un shader gráfico, leído como textura de buffer R32UI */
   uint8_t global;         /* memoria global (bufferDeviceAddress): ranura g[] o unidad de textura de [0, 2 GiB) */
   uint8_t smp_par;        /* texturas: unidad de sampler + 1 con la que se muestrea (0 ninguna, 0xff varias) */
};

/* Entrada o salida de un shader gráfico (como nv50_varying) */
struct tvk_varying {
   uint8_t id;      /* índice para el compilador */
   uint8_t hw;      /* posición en el hardware */
   uint8_t mask;
   uint8_t linear;
   uint8_t sn, si;  /* semántica TGSI */
};

/* Lo que necesitan el enlace VP→FP y el estado 3D (como nv50_program) */
struct tvk_gfx_prog {
   uint8_t max_out;          /* VP_REG_ALLOC_RESULT o FP_RESULT_COUNT */
   uint8_t in_nr, out_nr;
   struct tvk_varying in[16];
   struct tvk_varying out[16];
   uint32_t attrs[3];        /* VP_ATTR_EN_0/1 y VP_GP_BUILTIN_ATTR_EN */
   uint8_t psiz;
   uint8_t bfc[2];
   uint8_t clpd[2];
   uint8_t clip_enable;      /* gl_ClipDistance escritas */
   uint8_t cull_enable;      /* gl_CullDistance (van detrás de las de recorte) */
   uint32_t clip_mode;       /* CLIP_DISTANCE_MODE: 1 en cada una que solo elimina */
   uint32_t fp_flags[2];     /* FP_CONTROL, FP_CTRL_UNK196C */
   uint8_t fp_ms;            /* TVK_FP_PER_SAMPLE, TVK_FP_SAMPLE_MASK */
   float min_sample_shading; /* del pipeline (0 = sin sombreado por muestra) */
   uint32_t interp;          /* FP_INTERPOLANT_CTRL */
   uint32_t colors;          /* SEMANTIC_COLOR */
   /* geometría */
   uint8_t gp_prim;          /* GP_OUTPUT_PRIMITIVE_TYPE */
   uint16_t gp_vert_count;   /* GP_VERTEX_OUTPUT_COUNT */
   bool has_layer, has_viewport;
   uint8_t layerid, viewportid;  /* registro de salida de gl_Layer / gl_ViewportIndex */
   /* transform feedback (nv50_program_create_strmout_state): so_map[i] = registro de salida que va
    * al atributo i (0xff = ninguno); el buffer b empieza en el atributo so_base[b] */
   uint32_t so_ctrl;         /* STRMOUT_BUFFERS_CTRL; 0 = el shader no tiene salidas de XFB */
   uint8_t so_num_attribs[4];
   uint8_t so_map_size;
   uint8_t so_map[128];
   /* un solo buffer de Vulkan escrito: va intercalado en la ranura 0 del hardware; so_hw0 = su índice en Vulkan
    * (el modo separado con buffers vacíos delante escribía donde no era) */
   bool so_unico;
   uint8_t so_hw0;
};

#define TVK_FP_PER_SAMPLE 1    /* lee gl_SampleID / gl_SamplePosition o interpola por muestra */
#define TVK_FP_SAMPLE_MASK 2   /* escribe gl_SampleMask */

struct tvk_shader {
   struct vk_shader vk;
   uint32_t *code;
   uint32_t code_size;
   uint32_t code_base;     /* dentro de su segmento (VP, FP; el cálculo va en el FP) */
   void *reloc;            /* saltos absolutos del codegen (RelocInfo): para recolocar al cargar de la caché */
   uint32_t reloc_size;
   /* desde aquí, datos sin punteros: se guardan tal cual en la caché */
   uint32_t max_gpr;
   uint32_t smem_size;
   uint32_t tls_space;
   uint16_t block[3];
   uint8_t num_barriers;
   uint8_t ssbo_count, ubo_count;
   struct tvk_slot ssbo[TVK_MAX_SSBOS];
   struct tvk_slot ubo[TVK_MAX_UBOS];
   uint8_t tex_count;      /* unidades de textura (TIC) */
   struct tvk_slot tex[TVK_MAX_TEXTURES];
   uint8_t smp_count;      /* unidades de sampler (TSC) */
   struct tvk_slot smp[TVK_MAX_TEXTURES];
   uint16_t gather_cmp;    /* unidades de sampler con textureGather de comparación (su operación va en AUX) */
   uint8_t img_count;      /* imágenes de almacenamiento del cálculo: g[ssbo_count + i] */
   struct tvk_slot img[TVK_MAX_IMAGES];
   uint8_t ssbo_unit[TVK_MAX_SSBOS];   /* gráficos: unidad de textura de cada SSBO (0xff = ninguna) */
   struct tvk_gfx_prog gfx;
};

extern const struct vk_device_shader_ops tvk_device_shader_ops;
struct tvk_shader *tvk_fs_vacio(struct tvk_device *dev);

/* ---- Imágenes ---- */

#define TVK_MAX_MIP 14

/* Tamaño de un bloque de mosaico (tile_mode de nv50): 64 bytes de ancho, 4<<y filas, 1<<z capas */
#define TVK_TILE_W(m) 64u
#define TVK_TILE_H(m) (4u << (((m) >> 4) & 0xf))
#define TVK_TILE_D(m) (1u << (((m) >> 8) & 0xf))

struct tvk_image_level {
   uint64_t offset;      /* dentro de una capa */
   uint32_t pitch;       /* bytes por fila */
   uint32_t tile_mode;
};

struct tvk_image {
   struct vk_image vk;
   const struct tvk_format *fmt;
   bool linear;
   uint8_t kind;         /* tipo de memoria que necesita (0 = lineal) */
   uint8_t ms_x, ms_y;   /* multimuestreo: la superficie tiene (ancho << ms_x) x (alto << ms_y) muestras */
   uint8_t ms_mode;      /* MULTISAMPLE_MODE */
   struct tvk_image_level level[TVK_MAX_MIP];
   uint64_t layer_stride;
   uint64_t size;
   struct tvk_device_memory *mem;
   uint64_t addr;        /* dirección en la GPU de la capa 0, nivel 0 */
   /* BC6H/BC7 emulados: los bloques originales (lineales, 16 bytes) van detrás de la imagen, para las copias hacia
    * fuera (solo se escribe con copias: no es render target ni almacenamiento); offset de cada nivel en una capa */
   uint64_t sombra, sombra_capa;
   uint64_t sombra_nivel[TVK_MAX_MIP];
};

VK_DEFINE_NONDISP_HANDLE_CASTS(tvk_image, vk.base, VkImage, VK_OBJECT_TYPE_IMAGE)

struct tvk_image_view {
   struct vk_image_view vk;
   uint16_t tic;   /* entrada de la tabla de texturas (0 si no se muestrea) */
   uint16_t tic_comp[3];   /* textureGather de verde, azul, alfa: se crean al usarlas (0 = todavía no) */
   uint16_t tic_unnorm;    /* sin NORMALIZED_COORDS, para samplers no normalizados (se crea al usarla) */
   /* color de borde: el hardware lo da sin el swizzle de la TIC, así que la TSC lleva el borde ya colocado según la
    * vista (tvk_borde_clave); 0 = tal cual */
   uint16_t borde_clave;
};

struct tvk_sampler {
   struct vk_sampler vk;
   uint16_t tsc;
   bool borde;              /* algún modo CLAMP_TO_BORDER: el color de borde depende de la vista */
   uint8_t cmp;             /* VkCompareOp con compareEnable; ALWAYS si no */
   uint32_t words[8];       /* la TSC base */
   /* TSC con el borde recolocado para una vista (clave de tvk_borde_clave), creadas al usarlas (bajo txc_lock) */
   struct { uint16_t clave, tsc; } var[8];
   uint8_t nvar;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(tvk_sampler, vk.base, VkSampler, VK_OBJECT_TYPE_SAMPLER)

VK_DEFINE_NONDISP_HANDLE_CASTS(tvk_image_view, vk.base, VkImageView, VK_OBJECT_TYPE_IMAGE_VIEW)

static inline struct tvk_image *
tvk_view_image(const struct tvk_image_view *view)
{
   return container_of(view->vk.image, struct tvk_image, vk);
}

/* Entradas de las tablas de texturas (TIC) y samplers (TSC); 0 = ninguna */
uint16_t tvk_txc_alloc(struct tvk_device *dev, bool tsc, const uint32_t words[8]);
void tvk_txc_free(struct tvk_device *dev, bool tsc, uint16_t id);
extern const uint32_t tvk_tic_estarcido;
uint16_t tvk_default_tsc(struct tvk_device *dev);
uint16_t tvk_view_gather_tic(struct tvk_device *dev, struct tvk_image_view *view, unsigned comp);
uint16_t tvk_view_unnorm_tic(struct tvk_device *dev, struct tvk_image_view *view);
uint16_t tvk_borde_gather(uint16_t clave, unsigned comp);
uint16_t tvk_sampler_tsc_borde(struct tvk_device *dev, uint16_t tsc, uint16_t clave);
void tvk_storage_info(const struct tvk_descriptor *d, uint32_t global[5], uint32_t info[12]);
unsigned tvk_format_storage(VkFormat format);
unsigned tvk_storage_pipe_formats(enum pipe_format *out, unsigned max);

struct tvk_buffer_view {
   struct vk_buffer_view vk;
   uint16_t tic;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(tvk_buffer_view, vk.base, VkBufferView, VK_OBJECT_TYPE_BUFFER_VIEW)

static inline uint64_t
tvk_image_layer_size(const struct tvk_image *img, uint32_t level)
{
   /* 3D: las rebanadas de un nivel van seguidas (mosaico sin profundidad); arrays: cada capa con sus niveles */
   if (img->vk.image_type != VK_IMAGE_TYPE_3D)
      return img->layer_stride;
   const struct tvk_image_level *lvl = &img->level[level];
   uint32_t h = tvk_fmt_blocks(img->fmt, u_minify(img->vk.extent.height, level)) << img->ms_y;
   return (uint64_t)lvl->pitch * (img->linear ? h : align(h, TVK_TILE_H(lvl->tile_mode)));
}

/* Ancho y alto de un nivel en muestras (lo que ven el 3D y el 2D como superficie) */
static inline uint32_t
tvk_image_sw(const struct tvk_image *img, uint32_t level)
{
   return u_minify(img->vk.extent.width, level) << img->ms_x;
}

static inline uint32_t
tvk_image_sh(const struct tvk_image *img, uint32_t level)
{
   return u_minify(img->vk.extent.height, level) << img->ms_y;
}

/* «layer» es la capa de un array o la rebanada z de una imagen 3D */
static inline uint64_t
tvk_image_addr(const struct tvk_image *img, uint32_t level, uint32_t layer)
{
   return img->addr + tvk_image_layer_size(img, level) * layer + img->level[level].offset;
}

/* ---- Command buffers ---- */

/* Descriptores y constantes de empuje de un punto de enlace (cálculo o gráficos) */
struct tvk_desc_state {
   struct tvk_descriptor_set *sets[TVK_MAX_SETS];
   uint32_t dynamic[TVK_MAX_SETS][TVK_MAX_DYNAMIC];
   uint8_t push[TVK_MAX_PUSH];
};

#define TVK_DIRTY_SHADERS (1 << 0)

#define TVK_MAX_RTS 8
#define TVK_MAX_VBS 16

struct tvk_stat_cell {
   uint64_t *map;
   uint64_t base;
};

struct tvk_cmd_buffer {
   struct vk_command_buffer vk;
   /* push descriptors (0 gráficos, 1 cálculo): los juegos se leen al grabar, así que basta uno mutable */
   struct tvk_descriptor_set *push_set[2];
   struct util_dynarray cmds;    /* uint32_t: órdenes grabadas */
   struct util_dynarray refs;    /* struct tvk_submit_bo: BOs que usan las órdenes */
   struct util_dynarray owned;   /* struct tvk_bo *: BOs propios (temporales y el de órdenes) */
   struct util_dynarray meta_mems; /* struct tvk_device_memory *: las de mentira de los buffers de vk_meta */
   bool usa_global;              /* algún shader usa direcciones de buffer (todas las memorias con dirección) */
   struct util_dynarray ibs;     /* struct tvk_cmd_ib: trozos que el FIFO lee de otro BO */
   struct util_dynarray indirect; /* struct tvk_cmd_indirect: draws que se completan al enviar */
   struct tvk_bo *upload;
   uint32_t upload_used;
   /* estadísticas del pipeline: el hardware no cuenta las invocaciones de cálculo. Con una consulta activa,
    * los dispatch directos suman al grabar y los indirectos suman al enviar en un contador de la memoria de
    * subida que el final de la consulta copia; cada envío lo devuelve primero a lo de los directos */
   struct {
      uint64_t *cell;              /* contador de la consulta activa (NULL: ninguna) */
      uint64_t addr;               /* su dirección en la GPU */
      uint64_t sum;                /* lo de los dispatch directos */
   } stat;
   struct util_dynarray stat_cells; /* struct tvk_stat_cell */
   /* VK_EXT_conditional_rendering: COND_MODE del 3D y del cálculo sobre 32 bytes de la memoria de subida
    * { 0, valor, 0… } comparados con { 0, 0, 0… } (EQUAL / NOT_EQUAL) */
   /* consultas que leen GENERATED_PRIMITIVES (XFB y primitivas generadas): la primera lo pone a cero; si ya había
    * otra activa, la nueva no lo toca y resta una foto del principio (anidada[0] XFB, [1] generadas) */
   struct {
      uint8_t activas;
      bool anidada[2];
   } gen;
   struct {
      bool active;
      uint32_t mode;
      struct tvk_bo *bo;   /* el bloque (el valor en la palabra 1), para las estadísticas de cálculo */
      uint32_t off;
   } cond;
   struct vk_vertex_input_state dyn_vi;
   struct vk_sample_locations_state dyn_sl;

   /* TVK_DEBUG_VOLCAR: última copia a memoria exportada (la de la presentación) */
   struct {
      struct tvk_device_memory *mem;
      uint64_t offset;
      uint32_t w, h, pitch;
   } volcar;

   struct {
      struct tvk_shader *shader;
      struct tvk_desc_state d;
   } cs;

   struct {
      struct tvk_shader *vs, *gs, *fs;
      uint32_t dirty;
      struct tvk_desc_state d;
      struct {
         uint64_t addr, size;
         struct tvk_bo *bo;
      } vb[TVK_MAX_VBS];
      struct {
         uint64_t addr;    /* dirección en la GPU (para nada: se lee por el FIFO) */
         struct tvk_bo *bo;
         uint64_t offset;  /* dentro del BO */
         uint32_t size;    /* bytes por índice */
      } ib;
      struct {
         bool active;
         uint32_t color_count;
         struct tvk_image_view *color[TVK_MAX_RTS];
         struct tvk_image_view *zs;
         struct tvk_image_view *resolve[TVK_MAX_RTS];   /* destino de la resolución al terminar */
         struct tvk_image_view *zs_resolve;             /* profundidad/estarcido: muestra 0 */
         VkImageAspectFlags zs_resolve_keep;            /* aspecto del destino sin resolver (modo NONE) */
         uint8_t ms_mode;
         VkRect2D area;
         uint32_t layers;
         uint32_t view_mask;   /* multiview: capas = vistas */
         uint32_t width, height;
         bool suspende;        /* VK_RENDERING_SUSPENDING_BIT: sin resolve al acabar */
      } rp;
      struct {
         bool active;
         bool contar;   /* consulta de primitivas generadas activa (tvk_xfb_contar) */
         struct tvk_bo *bo[4];
         uint64_t addr[4];
         uint32_t size[4];
         bool unico;      /* el programa del Begin escribe un solo buffer (so_unico) */
         uint8_t hw0;     /* entonces, el buffer de Vulkan de la ranura 0 */
      } xfb;
   } gfx;
};

VK_DEFINE_HANDLE_CASTS(tvk_cmd_buffer, vk.base, VkCommandBuffer, VK_OBJECT_TYPE_COMMAND_BUFFER)

extern const struct vk_command_buffer_ops tvk_cmd_buffer_ops;

uint32_t *tvk_cmd_space(struct tvk_cmd_buffer *cmd, uint32_t words);

/* Cabecera de método + sitio para sus datos (válido hasta la siguiente llamada) */
static inline uint32_t *
tvk_cmd_mthd(struct tvk_cmd_buffer *cmd, uint32_t subc, uint32_t mthd, uint32_t count)
{
   uint32_t *p = tvk_cmd_space(cmd, count + 1);
   p[0] = tvk_pkhdr(subc, mthd, count);
   return p + 1;
}

static inline uint32_t *
tvk_cmd_mthd_ni(struct tvk_cmd_buffer *cmd, uint32_t subc, uint32_t mthd, uint32_t count)
{
   uint32_t *p = tvk_cmd_space(cmd, count + 1);
   p[0] = tvk_pkhdr_ni(subc, mthd, count);
   return p + 1;
}

static inline void
tvk_cmd_1(struct tvk_cmd_buffer *cmd, uint32_t subc, uint32_t mthd, uint32_t v)
{
   tvk_cmd_mthd(cmd, subc, mthd, 1)[0] = v;
}

void tvk_cmd_serialize(struct tvk_cmd_buffer *cmd);
const struct tvk_descriptor *tvk_cmd_slot_desc(const struct tvk_desc_state *ds,
                                               const struct tvk_slot *slot, uint64_t *addr);
void tvk_cmd_ref_bo(struct tvk_cmd_buffer *cmd, struct tvk_bo *bo, bool write);
struct tvk_descriptor_set *tvk_push_set_alloc(struct tvk_device *dev, struct tvk_descriptor_set_layout *layout);
void tvk_push_set_free(struct tvk_device *dev, struct tvk_descriptor_set *set);
VkResult tvk_meta_init(struct tvk_device *dev);
void tvk_meta_finish(struct tvk_device *dev);
void tvk_meta_free_cmd(struct tvk_cmd_buffer *cmd);
void tvk_meta_blit(struct tvk_cmd_buffer *cmd, const VkBlitImageInfo2 *info);
void tvk_meta_resolve(struct tvk_cmd_buffer *cmd, struct tvk_image *src, uint32_t slevel, uint32_t slayer,
                      VkOffset2D so, struct tvk_image *dst, uint32_t dlevel, uint32_t dlayer, VkOffset2D dof,
                      VkExtent2D ext);
VkResult tvk_cmd_upload(struct tvk_cmd_buffer *cmd, uint32_t size, uint32_t align,
                        struct tvk_bo **bo_out, uint32_t *offset_out, void **map_out);
void tvk_cmd_m2mf_copy(struct tvk_cmd_buffer *cmd, uint64_t dst, uint64_t src, uint64_t size);

VkResult tvk_create_drm_physical_device(struct vk_instance *vk_instance,
                                        struct _drmDevice *drm_device,
                                        struct vk_physical_device **out);
void tvk_physical_device_destroy(struct vk_physical_device *vk_pdev);

/* Órdenes que el FIFO lee directamente de un BO, insertadas antes de la palabra «at» */
struct tvk_cmd_ib {
   uint32_t at;
   struct tvk_bo *bo;
   uint32_t offset;
   uint32_t bytes;
};

/* Un draw ya resuelto (el estado 3D está emitido) */
struct tvk_draw {
   uint32_t prim;            /* VERTEX_BEGIN_GL sin INSTANCE_NEXT */
   bool indexed;
   uint32_t count, instances, first, first_instance, draw_id;
   int32_t vertex_offset;
   struct tvk_bo *ib_bo;     /* índices: BO, desplazamiento y bytes por índice */
   uint64_t ib_offset;
   uint32_t isz;
   uint32_t view_mask;       /* multiview: se repite en cada capa de la máscara */
};

/* Draw indirecto: el hardware no lee los argumentos de memoria, así que el envío se para en «at», espera a
 * la gráfica, lee los argumentos con la CPU y genera los draws (el envío ya es síncrono) */
enum tvk_indirect_kind {
   TVK_IND_DRAW,             /* draws o dispatch con argumentos en memoria */
   TVK_IND_XFB,              /* BeginTransformFeedback: desplazamientos de los contadores */
   TVK_IND_BYTE_COUNT,       /* DrawIndirectByteCount: vértices = (contador − count) / stride */
   TVK_IND_DECODE,           /* BC6H/BC7 emulados: descomprimir bloques del buffer en la memoria de subida */
   TVK_IND_COND_STAT,        /* dispatch con renderizado condicional y estadísticas: invocations si pasa */
   TVK_IND_QUERY_SUB,        /* consulta anidada: el valor de 64 bits en bo+offset menos el de bo+count_offset */
};

struct tvk_cmd_indirect {
   uint32_t at;              /* palabra de cmds donde va */
   uint32_t ib_at;           /* trozos IB grabados antes */
   uint8_t kind;             /* enum tvk_indirect_kind */
   bool dispatch;            /* DispatchIndirect: {x, y, z} */
   uint64_t *stat_cell;      /* DispatchIndirect con estadísticas: suma x·y·z·threads aquí */
   uint32_t threads;
   uint64_t invocations;     /* TVK_IND_COND_STAT */
   struct tvk_bo *cond_bo;   /* con estadísticas bajo renderizado condicional: solo suman si pasa */
   uint32_t cond_off;
   uint32_t cond_mode;
   struct tvk_bo *xfb_bo[4]; /* TVK_IND_XFB: contador de cada buffer (o NULL) */
   uint64_t xfb_offset[4];
   struct tvk_draw draw;     /* plantilla: primitiva e índices */
   struct tvk_bo *bo;        /* argumentos */
   uint64_t offset;
   uint32_t count, stride;   /* con count_bo, count es el máximo */
   struct tvk_bo *count_bo;  /* DrawIndirectCount: el número de draws está en memoria */
   uint64_t count_offset;
   struct {                  /* TVK_IND_DECODE: bloques en bo + offset (paso entre filas de bloques: stride) */
      VkFormat format;
      uint32_t bw, bh;       /* bloques */
      void *dst;             /* texels descomprimidos (paso dpitch) */
      uint32_t dpitch;
   } dec;
};

void tvk_emit_draw(struct tvk_cmd_buffer *cmd, const struct tvk_draw *d);
void tvk_emit_xfb_offset(struct tvk_cmd_buffer *cmd, unsigned b, uint32_t offset);
void tvk_emit_textures(struct tvk_cmd_buffer *cmd, const struct tvk_shader *sh, const struct tvk_desc_state *ds,
                       unsigned stage);
void tvk_xfb_contar(struct tvk_cmd_buffer *cmd, bool on);
void tvk_cond_pausa(struct tvk_cmd_buffer *cmd, bool pausa);
void tvk_emit_dispatch(struct tvk_cmd_buffer *cmd, uint32_t gx, uint32_t gy, uint32_t gz);
void tvk_emit_dispatch_base(struct tvk_cmd_buffer *cmd, uint32_t bx, uint32_t by, uint32_t bz,
                            uint32_t gx, uint32_t gy, uint32_t gz);

int tvk_device_run(struct tvk_device *dev, const uint32_t *words, uint32_t bytes,
                   const struct tvk_cmd_ib *ibs, uint32_t ib_count,
                   const struct tvk_submit_bo *bos, uint32_t bo_count);
int tvk_device_wait_idle(struct tvk_device *dev);

VkResult tvk_queue_init(struct tvk_device *dev, struct tvk_queue *queue,
                        const VkDeviceQueueCreateInfo *info);
void tvk_queue_finish(struct tvk_device *dev, struct tvk_queue *queue);
VkResult tvk_tls_crecer(struct tvk_device *dev, uint32_t bytes);

#endif
