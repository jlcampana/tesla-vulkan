/*
 * Llamadas al kernel de nouveau (interfaz clásica). Ver tvk_drm.h.
 * SPDX-License-Identifier: MIT
 */
#include "tvk_drm.h"

#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <xf86drm.h>

#include "drm-uapi/nouveau_drm.h"

int
tvk_drm_getparam(int fd, uint64_t param, uint64_t *value)
{
   struct drm_nouveau_getparam p = { .param = param };
   if (drmCommandWriteRead(fd, DRM_NOUVEAU_GETPARAM, &p, sizeof(p)))
      return -errno;
   *value = p.value;
   return 0;
}

static void
bo_from_info(struct tvk_bo *bo, const struct drm_nouveau_gem_info *info)
{
   bo->handle = info->handle;
   bo->domain = info->domain;
   bo->size = info->size;
   bo->offset = info->offset;
   bo->map_handle = info->map_handle;
}

int
tvk_bo_new(int fd, uint64_t size, uint32_t align, uint32_t domain,
           uint32_t tile_mode, uint32_t tile_flags, struct tvk_bo *bo)
{
   struct drm_nouveau_gem_new req = {
      .info = {
         .size = size,
         .domain = domain,
         .tile_mode = tile_mode,
         .tile_flags = tile_flags,
      },
      .align = align,
   };

   memset(bo, 0, sizeof(*bo));
   if (drmCommandWriteRead(fd, DRM_NOUVEAU_GEM_NEW, &req, sizeof(req)))
      return -errno;

   bo_from_info(bo, &req.info);
   return 0;
}

int
tvk_bo_map(int fd, struct tvk_bo *bo)
{
   if (bo->map)
      return 0;

   void *map = mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                    bo->map_handle);
   if (map == MAP_FAILED)
      return -errno;

   bo->map = map;
   return 0;
}

void
tvk_bo_unmap(struct tvk_bo *bo)
{
   if (bo->map) {
      munmap(bo->map, bo->size);
      bo->map = NULL;
   }
}

void
tvk_bo_free(int fd, struct tvk_bo *bo)
{
   tvk_bo_unmap(bo);
   if (bo->handle) {
      struct drm_gem_close c = { .handle = bo->handle };
      drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
      bo->handle = 0;
   }
}

int
tvk_bo_wait(int fd, struct tvk_bo *bo, bool write, bool no_block)
{
   struct drm_nouveau_gem_cpu_prep req = {
      .handle = bo->handle,
      .flags = (write ? NOUVEAU_GEM_CPU_PREP_WRITE : 0) |
               (no_block ? NOUVEAU_GEM_CPU_PREP_NOWAIT : 0),
   };
   if (drmCommandWrite(fd, DRM_NOUVEAU_GEM_CPU_PREP, &req, sizeof(req)))
      return -errno;
   return 0;
}
