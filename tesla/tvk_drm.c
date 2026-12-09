/*
 * Llamadas al kernel de nouveau (interfaz clásica). Ver tvk_drm.h.
 * SPDX-License-Identifier: MIT
 */
#include "tvk_drm.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <xf86drm.h>

#include "util/macros.h"

#include "drm-uapi/nouveau_drm.h"
#include "nvif/ioctl.h"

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
   bo->tile_flags = req.info.tile_flags;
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

/* dma-buf: para la presentación (el compositor importa el BO) y la memoria importada */
int
tvk_bo_export(int fd, struct tvk_bo *bo, int *dmabuf)
{
   if (drmPrimeHandleToFD(fd, bo->handle, DRM_CLOEXEC | DRM_RDWR, dmabuf))
      return -errno;
   return 0;
}

int
tvk_bo_import(int fd, int dmabuf, struct tvk_bo *bo)
{
   uint32_t handle;
   memset(bo, 0, sizeof(*bo));
   if (drmPrimeFDToHandle(fd, dmabuf, &handle))
      return -errno;

   struct drm_nouveau_gem_info info = { .handle = handle };
   if (drmCommandWriteRead(fd, DRM_NOUVEAU_GEM_INFO, &info, sizeof(info))) {
      int ret = -errno;
      struct drm_gem_close c = { .handle = handle };
      drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
      return ret;
   }
   bo_from_info(bo, &info);
   bo->tile_flags = info.tile_flags;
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

int
tvk_channel_new(int fd, struct tvk_channel *chan)
{
   memset(chan, 0, sizeof(*chan));
   chan->fd = fd;

   struct drm_nouveau_channel_alloc req = {
      .fb_ctxdma_handle = TVK_CTXDMA_VRAM,
      .tt_ctxdma_handle = TVK_CTXDMA_GART,
   };
   if (drmCommandWriteRead(fd, DRM_NOUVEAU_CHANNEL_ALLOC, &req, sizeof(req)))
      return -errno;
   chan->id = req.channel;
   chan->pushbuf_domains = req.pushbuf_domains;

   struct drm_nouveau_notifierobj_alloc ntfy = {
      .channel = chan->id,
      .handle = TVK_NOTIFIER,
      .size = 32,
   };
   if (drmCommandWriteRead(fd, DRM_NOUVEAU_NOTIFIEROBJ_ALLOC, &ntfy, sizeof(ntfy))) {
      int ret = -errno;
      tvk_channel_free(chan);
      return ret;
   }
   chan->notifier_offset = ntfy.offset;
   return 0;
}

int
tvk_channel_object_new(struct tvk_channel *chan, uint32_t handle, uint32_t oclass)
{
   if (chan->object_count >= ARRAY_SIZE(chan->objects))
      return -ENOSPC;

   /* El kernel identifica cada objeto con un número nuestro: basta con que sea único */
   uint64_t token = ((uint64_t)chan->id << 32) | handle;
   struct {
      struct nvif_ioctl_v0 ioctl;
      struct nvif_ioctl_new_v0 new;
   } args = {
      .ioctl = {
         .version = 0,
         .type = NVIF_IOCTL_V0_NEW,
         .route = 0xff,
         .token = chan->id,
      },
      .new = {
         .version = 0,
         .route = NVIF_IOCTL_V0_ROUTE_NVIF,
         .token = token,
         .object = token,
         .handle = handle,
         .oclass = oclass,
      },
   };
   if (drmCommandWrite(chan->fd, DRM_NOUVEAU_NVIF, &args, sizeof(args)))
      return -errno;

   chan->objects[chan->object_count++] = token;
   return 0;
}

void
tvk_channel_free(struct tvk_channel *chan)
{
   for (uint32_t i = 0; i < chan->object_count; i++) {
      struct {
         struct nvif_ioctl_v0 ioctl;
         struct nvif_ioctl_del del;
      } args = {
         .ioctl = {
            .version = 0,
            .type = NVIF_IOCTL_V0_DEL,
            .owner = NVIF_IOCTL_V0_OWNER_ANY,
            .route = 0x00,
            .object = chan->objects[i],
         },
      };
      drmCommandWrite(chan->fd, DRM_NOUVEAU_NVIF, &args, sizeof(args));
   }
   chan->object_count = 0;

   if (chan->id || chan->pushbuf_domains) {
      struct drm_nouveau_channel_free req = { .channel = chan->id };
      drmCommandWrite(chan->fd, DRM_NOUVEAU_CHANNEL_FREE, &req, sizeof(req));
      chan->pushbuf_domains = 0;
   }
}

int
tvk_channel_submit(struct tvk_channel *chan, const struct tvk_push_entry *push, uint32_t push_count,
                   const struct tvk_submit_bo *bos, uint32_t bo_count)
{
   struct drm_nouveau_gem_pushbuf_bo *kbo = calloc(bo_count + push_count, sizeof(*kbo));
   struct drm_nouveau_gem_pushbuf_push *kpush = calloc(push_count, sizeof(*kpush));
   if (!kbo || !kpush) {
      free(kbo);
      free(kpush);
      return -ENOMEM;
   }

   /* El mismo BO dos veces no se puede: se juntan lectura y escritura */
   const uint32_t all = NOUVEAU_GEM_DOMAIN_VRAM | NOUVEAU_GEM_DOMAIN_GART;
   uint32_t n = 0;
#define TVK_ADD_BO(b, w, out_idx) do {                                              \
      uint32_t j;                                                                   \
      for (j = 0; j < n; j++)                                                       \
         if (kbo[j].handle == (b)->handle)                                          \
            break;                                                                  \
      if (j == n) {                                                                 \
         kbo[n++] = (struct drm_nouveau_gem_pushbuf_bo) {                           \
            .handle = (b)->handle,                                                  \
            .valid_domains = all,                                                   \
            .presumed = { .valid = 1, .domain = (b)->domain, .offset = (b)->offset }, \
         };                                                                         \
      }                                                                             \
      if (w)                                                                        \
         kbo[j].write_domains |= (b)->domain;                                       \
      else                                                                          \
         kbo[j].read_domains |= (b)->domain;                                        \
      out_idx = j;                                                                  \
   } while (0)

   for (uint32_t i = 0; i < push_count; i++) {
      uint32_t idx;
      TVK_ADD_BO(push[i].bo, false, idx);
      kpush[i] = (struct drm_nouveau_gem_pushbuf_push) {
         .bo_index = idx,
         .offset = push[i].offset,
         .length = push[i].bytes,
      };
   }
   for (uint32_t i = 0; i < bo_count; i++) {
      uint32_t idx;
      TVK_ADD_BO(bos[i].bo, bos[i].write, idx);
      (void)idx;
   }
#undef TVK_ADD_BO

   struct drm_nouveau_gem_pushbuf req = {
      .channel = chan->id,
      .nr_buffers = n,
      .buffers = (uintptr_t)kbo,
      .nr_push = push_count,
      .push = (uintptr_t)kpush,
   };
   int ret = 0;
   if (drmCommandWriteRead(chan->fd, DRM_NOUVEAU_GEM_PUSHBUF, &req, sizeof(req)))
      ret = -errno;
   free(kbo);
   free(kpush);
   return ret;
}
