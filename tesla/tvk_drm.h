/*
 * Driver Vulkan «tesla» para GeForce de la familia Tesla (nv50), pensado para la GeForce 320M (MCP89).
 * Interfaz con el kernel: la clásica de nouveau (GEM_NEW / GEM_PUSHBUF), la misma que usa el driver
 * OpenGL nv50; la moderna (VM_BIND/EXEC) no admite Tesla.
 * SPDX-License-Identifier: MIT
 */
#ifndef TVK_DRM_H
#define TVK_DRM_H

#include <stdbool.h>
#include <stdint.h>

/* Memoria de la gráfica (un «buffer object» del kernel) */
struct tvk_bo {
   uint32_t handle;
   uint32_t domain;      /* NOUVEAU_GEM_DOMAIN_VRAM o _GART */
   uint64_t size;
   uint64_t offset;      /* dirección en el espacio virtual de la GPU (la pone el kernel) */
   uint64_t map_handle;  /* desplazamiento para mmap() sobre el fd */
   void *map;            /* NULL si no está mapeado */
   uint32_t tile_flags;  /* kind << 8 */
};

int tvk_drm_getparam(int fd, uint64_t param, uint64_t *value);

int tvk_bo_new(int fd, uint64_t size, uint32_t align, uint32_t domain,
               uint32_t tile_mode, uint32_t tile_flags, struct tvk_bo *bo);
int tvk_bo_map(int fd, struct tvk_bo *bo);
int tvk_bo_export(int fd, struct tvk_bo *bo, int *dmabuf);
int tvk_bo_import(int fd, int dmabuf, struct tvk_bo *bo);
void tvk_bo_unmap(struct tvk_bo *bo);
void tvk_bo_free(int fd, struct tvk_bo *bo);
/* Espera a que la GPU termine con el BO (para leer o escribir desde la CPU) */
int tvk_bo_wait(int fd, struct tvk_bo *bo, bool write, bool no_block);

/* Canal de la gráfica (cola de órdenes) con sus objetos de motor: M2MF (copias), 2D y 3D/cálculo */
#define TVK_CTXDMA_VRAM 0xbeef0201   /* ctxdma que crea el kernel con el canal: en nv50 cubre toda la VM */
#define TVK_CTXDMA_GART 0xbeef0202
#define TVK_NOTIFIER    0xbeef0301

struct tvk_channel {
   int fd;
   uint32_t id;               /* número de canal del kernel */
   uint32_t pushbuf_domains;  /* dónde puede estar el buffer de órdenes */
   uint32_t notifier_offset;
   uint64_t objects[8];       /* identificadores NVIF de los objetos creados (para borrarlos) */
   uint32_t object_count;
};

int tvk_channel_new(int fd, struct tvk_channel *chan);
void tvk_channel_free(struct tvk_channel *chan);
/* Crea un objeto de motor (clase oclass) con el «handle» que luego se pone en el subcanal */
int tvk_channel_object_new(struct tvk_channel *chan, uint32_t handle, uint32_t oclass);

/* Un envío: trozos de órdenes (cada uno de un BO: el anillo o, p. ej., un buffer de índices que se
 * lee tal cual) y todos los BO que usan las órdenes */
struct tvk_submit_bo {
   struct tvk_bo *bo;
   bool write;
};
struct tvk_push_entry {
   struct tvk_bo *bo;
   uint32_t offset;
   uint32_t bytes;
};
int tvk_channel_submit(struct tvk_channel *chan, const struct tvk_push_entry *push, uint32_t push_count,
                       const struct tvk_submit_bo *bos, uint32_t bo_count);

/* Cabeceras de paquete del FIFO (subcanal, método, número de palabras) */
static inline uint32_t
tvk_pkhdr(unsigned subc, unsigned mthd, unsigned size)
{
   return (size << 18) | (subc << 13) | mthd;
}

/* Igual, pero sin avanzar el método (todas las palabras al mismo) */
static inline uint32_t
tvk_pkhdr_ni(unsigned subc, unsigned mthd, unsigned size)
{
   return 0x40000000 | (size << 18) | (subc << 13) | mthd;
}

#endif
