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
};

int tvk_drm_getparam(int fd, uint64_t param, uint64_t *value);

int tvk_bo_new(int fd, uint64_t size, uint32_t align, uint32_t domain,
               uint32_t tile_mode, uint32_t tile_flags, struct tvk_bo *bo);
int tvk_bo_map(int fd, struct tvk_bo *bo);
void tvk_bo_unmap(struct tvk_bo *bo);
void tvk_bo_free(int fd, struct tvk_bo *bo);
/* Espera a que la GPU termine con el BO (para leer o escribir desde la CPU) */
int tvk_bo_wait(int fd, struct tvk_bo *bo, bool write, bool no_block);

#endif
