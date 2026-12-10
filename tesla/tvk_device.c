/*
 * Dispositivo lógico, cola, memoria y buffers.
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

#include <sys/mman.h>

#include "util/format/u_format_bptc.h"
#include "util/half_float.h"
#include "util/u_atomic.h"
#include "nv50/g80_texture.xml.h"
#include "vk_pipeline_cache.h"

#include <errno.h>
#include <xf86drm.h>
#include <stdio.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#include "util/bitscan.h"
#include "util/u_math.h"
#include "nv50/nv50_3d.xml.h"
#include "nv50/nv50_compute.xml.h"
#include "nv50/nv50_2d.xml.h"
#include "nv_object.xml.h"
#include <unistd.h>
#include <execinfo.h>
#include <signal.h>

/* TVK_BACKTRACE=1: traza al abortar (aserciones del codegen); resolver con addr2line -e libvulkan_tesla.so */
static void
tvk_traza(int sig)
{
   void *f[64];
   const int n = backtrace(f, 64);
   backtrace_symbols_fd(f, n, 2);
   signal(sig, SIG_DFL);
   raise(sig);
}

#include "drm-uapi/nouveau_drm.h"
#include "util/u_math.h"
#include "vk_sync.h"
#include "vk_util.h"
#include "vk_cmd_enqueue_entrypoints.h"
#include "vk_common_entrypoints.h"
#include "vulkan/wsi/wsi_common.h"

/* ---- Cola ---- */

/* ---- Anillo de órdenes ---- */

#define TVK_RING_SIZE (1u << 20)

static int
tvk_ring_new(struct tvk_device *dev, uint32_t size)
{
   uint32_t domain = (dev->chan.pushbuf_domains & NOUVEAU_GEM_DOMAIN_GART) ?
                     NOUVEAU_GEM_DOMAIN_GART : NOUVEAU_GEM_DOMAIN_VRAM;
   struct tvk_bo bo;
   int ret = tvk_bo_new(dev->fd, size, 0x1000, domain, 0, 0, &bo);
   if (!ret && (ret = tvk_bo_map(dev->fd, &bo)))
      tvk_bo_free(dev->fd, &bo);
   if (ret)
      return ret;
   if (dev->ring.handle)
      util_dynarray_append(&dev->old_rings, dev->ring);
   dev->ring = bo;
   dev->ring_used = 0;
   return 0;
}

int
tvk_device_wait_idle(struct tvk_device *dev)
{
   if (!dev->ring_used)
      return 0;
   int ret = tvk_bo_wait(dev->fd, &dev->ring, true, false);
   if (!ret)
      dev->ring_used = 0;
   return ret;
}

/* ¿Escribe la GPU en el BO en estas órdenes? (entonces sus datos no están listos al enviar) */
static bool
tvk_bo_written(const struct tvk_bo *bo, const struct tvk_submit_bo *bos, uint32_t bo_count)
{
   for (uint32_t i = 0; i < bo_count; i++)
      if (bos[i].bo == bo && bos[i].write)
         return true;
   return false;
}

/* Copia las órdenes al anillo y las manda (con los BOs del dispositivo); no espera.
 *
 * Los índices (trozos IB) se copian también al anillo con la CPU: el FIFO no ve bien los BOs nuevos
 * porque el kernel nunca descarga la TLB del PFIFO (nv50_vmm_flush no lo incluye) y lee ceros o lo que
 * hubo antes en esa dirección. El anillo se reserva al principio y no cambia. Si la GPU escribe los
 * índices en las mismas órdenes, se leen del BO como antes. */
int
tvk_device_run(struct tvk_device *dev, const uint32_t *words, uint32_t bytes,
               const struct tvk_cmd_ib *ibs, uint32_t ib_count,
               const struct tvk_submit_bo *bos, uint32_t bo_count)
{
   int ret;
   if (!bytes && !ib_count)
      return 0;
   uint64_t extra = 0;
   for (uint32_t i = 0; i < ib_count; i++)
      if (!tvk_bo_written(ibs[i].bo, bos, bo_count))
         extra += align(ibs[i].bytes, 64);
   /* que el anillo no crezca por los índices: sería otro BO nuevo para el FIFO */
   const bool copy = align(bytes, 64) + extra <= dev->ring.size;
   const uint64_t total = align(bytes, 64) + (copy ? extra : 0);
   if (dev->ring_used + total > dev->ring.size) {
      if ((ret = tvk_device_wait_idle(dev)))
         return ret;
      if (total > dev->ring.size &&
          (ret = tvk_ring_new(dev, util_next_power_of_two(total))))
         return ret;
   }

   uint32_t off = dev->ring_used;
   memcpy((char *)dev->ring.map + off, words, bytes);
   uint32_t data = off + align(bytes, 64);

   /* trozos: anillo, IB, anillo, IB… */
   struct tvk_push_entry *push = malloc((2 * ib_count + 1) * sizeof(*push));
   if (dev->run_global)
      simple_mtx_lock(&dev->bda_lock);
   const uint32_t nbda = dev->run_global ? dev->bda_count : 0;
   struct tvk_submit_bo *all = malloc((bo_count + TVK_DEVICE_BO_COUNT + nbda) * sizeof(*all));
   if (!push || !all) {
      if (dev->run_global)
         simple_mtx_unlock(&dev->bda_lock);
      free(push);
      free(all);
      return -ENOMEM;
   }
   uint32_t np = 0, at = 0;
   for (uint32_t i = 0; i < ib_count; i++) {
      if (ibs[i].at > at)
         push[np++] = (struct tvk_push_entry) { &dev->ring, off + at * 4, (ibs[i].at - at) * 4 };
      struct tvk_bo *bo = ibs[i].bo;
      bool copied = false;
      if (copy && !tvk_bo_written(bo, bos, bo_count)) {
         bool mapped = bo->map != NULL;
         if (mapped || !tvk_bo_map(dev->fd, bo)) {
            memcpy((char *)dev->ring.map + data, (const char *)bo->map + ibs[i].offset, ibs[i].bytes);
            if (!mapped)
               tvk_bo_unmap(bo);
            push[np++] = (struct tvk_push_entry) { &dev->ring, data, ibs[i].bytes };
            data += align(ibs[i].bytes, 64);
            copied = true;
         }
      }
      if (!copied)
         push[np++] = (struct tvk_push_entry) { bo, ibs[i].offset, ibs[i].bytes };
      at = ibs[i].at;
   }
   if (bytes > at * 4)
      push[np++] = (struct tvk_push_entry) { &dev->ring, off + at * 4, bytes - at * 4 };

   if (bo_count)
      memcpy(all, bos, bo_count * sizeof(*all));
   /* los del dispositivo que ya existan (durante la inicialización aún faltan) */
   struct tvk_submit_bo devbos[TVK_DEVICE_BO_COUNT];
   tvk_device_bos(dev, devbos);
   uint32_t n = bo_count;
   for (uint32_t i = 0; i < TVK_DEVICE_BO_COUNT; i++) {
      if (devbos[i].bo->handle)
         all[n++] = devbos[i];
   }
   if (dev->run_global) {
      /* (sin repetir handles: el kernel no los acepta dos veces) */
      list_for_each_entry(struct tvk_device_memory, m, &dev->bda, bda_link) {
         uint32_t j = 0;
         while (j < n && all[j].bo->handle != m->bo.handle)
            j++;
         if (j < n)
            all[j].write = true;
         else
            all[n++] = (struct tvk_submit_bo) { &m->bo, true };
      }
   }
   ret = tvk_channel_submit(&dev->chan, push, np, all, n);
   if (dev->run_global)
      simple_mtx_unlock(&dev->bda_lock);
   free(push);
   free(all);
   if (!ret)
      dev->ring_used = data;
   return ret;
}

/* TVK_DEBUG_VOLCAR=fichero.ppm: cada 30 fotogramas presentados guarda el último (BGRA → PPM).
 * Sirve para ver qué se presenta sin mirar la pantalla. */
static void
tvk_debug_volcar(struct tvk_device *dev, struct tvk_cmd_buffer *cmd)
{
   static const char *path;
   static bool init;
   static unsigned frame;
   if (!init) {
      path = getenv("TVK_DEBUG_VOLCAR");
      init = true;
   }
   if (!path || !cmd->volcar.mem || (++frame % 30) != 0)
      return;

   struct tvk_bo *bo = &cmd->volcar.mem->bo;
   bool mapped = bo->map != NULL;
   if (!mapped && tvk_bo_map(dev->fd, bo))
      return;
   FILE *f = fopen(path, "wb");
   if (f) {
      fprintf(f, "P6\n%u %u\n255\n", cmd->volcar.w, cmd->volcar.h);
      uint8_t *row = malloc(cmd->volcar.w * 3);
      for (uint32_t y = 0; row && y < cmd->volcar.h; y++) {
         const uint8_t *s = (const uint8_t *)bo->map + cmd->volcar.offset + (uint64_t)y * cmd->volcar.pitch;
         for (uint32_t x = 0; x < cmd->volcar.w; x++) {
            row[x * 3 + 0] = s[x * 4 + 2];
            row[x * 3 + 1] = s[x * 4 + 1];
            row[x * 3 + 2] = s[x * 4 + 0];
         }
         fwrite(row, 1, cmd->volcar.w * 3, f);
      }
      free(row);
      fclose(f);
      fprintf(stderr, "tesla: fotograma %u en %s\n", frame, path);
   }
   if (!mapped)
      tvk_bo_unmap(bo);
}

/* Manda las palabras [from, to) del command buffer con sus trozos IB desde *ib hasta ib_end */
static int
tvk_run_range(struct tvk_device *dev, struct tvk_cmd_buffer *cmd, const struct tvk_cmd_buffer *refs,
              uint32_t from, uint32_t to, uint32_t *ib, uint32_t ib_end)
{
   const struct tvk_cmd_ib *ibs = util_dynarray_begin(&cmd->ibs);
   uint32_t n = ib_end - *ib;
   struct tvk_cmd_ib *r = n ? malloc(n * sizeof(*r)) : NULL;
   if (n && !r)
      return -ENOMEM;
   for (uint32_t i = 0; i < n; i++) {
      r[i] = ibs[*ib + i];
      r[i].at -= from;
   }
   int ret = tvk_device_run(dev, (const uint32_t *)cmd->cmds.data + from, (to - from) * 4, r, n,
                            util_dynarray_begin(&refs->refs),
                            util_dynarray_num_elements(&refs->refs, struct tvk_submit_bo));
   free(r);
   *ib = ib_end;
   return ret;
}

/* BC6H/BC7 emulados: bloques → RGBA8 (BC7) o RGBA16F (BC6H, con alfa 1) */
static void
tvk_decodificar(const struct tvk_cmd_indirect *ind, const uint8_t *src)
{
   const uint32_t w = ind->dec.bw * 4, h = ind->dec.bh * 4;
   switch (ind->dec.format) {
   case VK_FORMAT_BC7_UNORM_BLOCK:
   case VK_FORMAT_BC7_SRGB_BLOCK:
      /* sRGB: los mismos bytes (la conversión la hace la textura) */
      util_format_bptc_rgba_unorm_unpack_rgba_8unorm(ind->dec.dst, ind->dec.dpitch, src, ind->stride, w, h);
      break;
   case VK_FORMAT_BC6H_UFLOAT_BLOCK:
   case VK_FORMAT_BC6H_SFLOAT_BLOCK: {
      float *f = malloc((size_t)w * 4 * sizeof(float) * 4);   /* 4 filas de texels */
      if (!f)
         return;
      for (uint32_t by = 0; by < ind->dec.bh; by++) {
         if (ind->dec.format == VK_FORMAT_BC6H_SFLOAT_BLOCK)
            util_format_bptc_rgb_float_unpack_rgba_float(f, w * 16, src + (size_t)by * ind->stride,
                                                         ind->stride, w, 4);
         else
            util_format_bptc_rgb_ufloat_unpack_rgba_float(f, w * 16, src + (size_t)by * ind->stride,
                                                          ind->stride, w, 4);
         for (uint32_t y = 0; y < 4; y++) {
            uint16_t *d = (uint16_t *)((uint8_t *)ind->dec.dst + (size_t)(by * 4 + y) * ind->dec.dpitch);
            for (uint32_t i = 0; i < w * 4; i++)
               d[i] = _mesa_float_to_half(f[y * w * 4 + i]);
         }
      }
      free(f);
      break;
   }
   default:
      break;
   }
}

/* ¿Pasa la condición del renderizado condicional? (la gráfica ya acabó: el valor está copiado en la palabra 1) */
static bool
tvk_cond_pasa(struct tvk_device *dev, const struct tvk_cmd_indirect *ind)
{
   struct tvk_bo *cbo = ind->cond_bo;
   if (!cbo)
      return true;
   const bool cmapped = cbo->map != NULL;
   if (!cmapped && tvk_bo_map(dev->fd, cbo))
      return true;
   const uint32_t v = ((const uint32_t *)((const char *)cbo->map + ind->cond_off))[1];
   if (!cmapped)
      tvk_bo_unmap(cbo);
   return ind->cond_mode == NV50_3D_COND_MODE_EQUAL ? v == 0 : v != 0;
}

/* Draw indirecto: la gráfica ya acabó lo anterior; se leen los argumentos y se mandan los draws */
static int
tvk_run_indirect(struct tvk_device *dev, struct tvk_cmd_buffer *cmd, const struct tvk_cmd_indirect *ind)
{
   int ret = tvk_device_wait_idle(dev);
   if (ret)
      return ret;

   if (ind->kind == TVK_IND_COND_STAT) {
      if (tvk_cond_pasa(dev, ind))
         *ind->stat_cell += ind->invocations;
      return 0;
   }

   /* BeginTransformFeedback con contadores: desde dónde sigue cada buffer */
   if (ind->kind == TVK_IND_XFB) {
      struct tvk_cmd_buffer *tmp = calloc(1, sizeof(*tmp));
      if (!tmp)
         return -ENOMEM;
      util_dynarray_init(&tmp->cmds, NULL);
      util_dynarray_init(&tmp->ibs, NULL);
      for (unsigned b = 0; b < 4; b++) {
         struct tvk_bo *cbo = ind->xfb_bo[b];
         if (!cbo)
            continue;
         bool cmapped = cbo->map != NULL;
         uint32_t v = 0;
         if (cmapped || !tvk_bo_map(dev->fd, cbo)) {
            v = *(const uint32_t *)((const char *)cbo->map + ind->xfb_offset[b]);
            if (!cmapped)
               tvk_bo_unmap(cbo);
         }
         tvk_emit_xfb_offset(tmp, b, v);
      }
      uint32_t ib = 0;
      ret = tvk_run_range(dev, tmp, cmd, 0, util_dynarray_num_elements(&tmp->cmds, uint32_t), &ib, 0);
      util_dynarray_fini(&tmp->cmds);
      util_dynarray_fini(&tmp->ibs);
      free(tmp);
      return ret;
   }

   struct tvk_bo *bo = ind->bo;
   bool mapped = bo->map != NULL;
   if (!mapped && (ret = tvk_bo_map(dev->fd, bo)))
      return ret;

   if (ind->kind == TVK_IND_DECODE) {
      tvk_decodificar(ind, (const uint8_t *)bo->map + ind->offset);
      goto out;
   }
   if (ind->kind == TVK_IND_QUERY_SUB) {
      uint64_t *fin = (uint64_t *)((char *)bo->map + ind->offset);
      *fin -= *(const uint64_t *)((const char *)bo->map + ind->count_offset);
      goto out;
   }

   struct tvk_cmd_buffer *tmp = calloc(1, sizeof(*tmp));
   if (!tmp) {
      ret = -ENOMEM;
      goto out;
   }
   util_dynarray_init(&tmp->cmds, NULL);
   util_dynarray_init(&tmp->ibs, NULL);
   if (ind->kind == TVK_IND_BYTE_COUNT) {
      /* DrawIndirectByteCount: los vértices que escribió el transform feedback */
      const uint32_t v = *(const uint32_t *)((const char *)bo->map + ind->offset);
      struct tvk_draw d = ind->draw;
      d.count = v > ind->count ? (v - ind->count) / ind->stride : 0;
      tvk_emit_draw(tmp, &d);
      uint32_t ib = 0;
      ret = tvk_run_range(dev, tmp, cmd, 0, util_dynarray_num_elements(&tmp->cmds, uint32_t), &ib, 0);
      util_dynarray_fini(&tmp->cmds);
      util_dynarray_fini(&tmp->ibs);
      free(tmp);
      goto out;
   }
   uint32_t count = ind->count;
   if (ind->count_bo) {
      struct tvk_bo *cbo = ind->count_bo;
      bool cmapped = cbo->map != NULL;
      if (!cmapped && (ret = tvk_bo_map(dev->fd, cbo))) {
         free(tmp);
         goto out;
      }
      count = MIN2(count, *(const uint32_t *)((const char *)cbo->map + ind->count_offset));
      if (!cmapped)
         tvk_bo_unmap(cbo);
   }
   for (uint32_t k = 0; k < count; k++) {
      const uint32_t *a = (const uint32_t *)((const char *)bo->map + ind->offset + (uint64_t)k * ind->stride);
      if (ind->dispatch) {
         tvk_emit_dispatch(tmp, a[0], a[1], a[2]);
         if (ind->stat_cell && tvk_cond_pasa(dev, ind))
            *ind->stat_cell += (uint64_t)a[0] * a[1] * a[2] * ind->threads;
         continue;
      }
      struct tvk_draw d = ind->draw;
      d.count = a[0];
      d.instances = a[1];
      d.first = a[2];
      if (d.indexed) {
         d.vertex_offset = (int32_t)a[3];
         d.first_instance = a[4];
      } else {
         d.first_instance = a[3];
      }
      d.draw_id = k;
      tvk_emit_draw(tmp, &d);
   }
   uint32_t ib = 0;
   ret = tvk_run_range(dev, tmp, cmd, 0, util_dynarray_num_elements(&tmp->cmds, uint32_t), &ib,
                       util_dynarray_num_elements(&tmp->ibs, struct tvk_cmd_ib));
   util_dynarray_fini(&tmp->cmds);
   util_dynarray_fini(&tmp->ibs);
   free(tmp);
out:
   if (!mapped)
      tvk_bo_unmap(bo);
   return ret;
}

/* Un command buffer entero, parado en cada draw indirecto */
static int
tvk_run_cmd(struct tvk_device *dev, struct tvk_cmd_buffer *cmd)
{
   uint32_t from = 0, ib = 0;
   int ret;
   dev->run_global = cmd->usa_global;
   /* invocaciones de cálculo de las estadísticas: lo de los directos; los indirectos suman al resolverse */
   util_dynarray_foreach(&cmd->stat_cells, struct tvk_stat_cell, c)
      *c->map = c->base;
   util_dynarray_foreach(&cmd->indirect, struct tvk_cmd_indirect, ind) {
      if ((ret = tvk_run_range(dev, cmd, cmd, from, ind->at, &ib, ind->ib_at)))
         return ret;
      if ((ret = tvk_run_indirect(dev, cmd, ind)))
         return ret;
      from = ind->at;
   }
   return tvk_run_range(dev, cmd, cmd, from, util_dynarray_num_elements(&cmd->cmds, uint32_t), &ib,
                        util_dynarray_num_elements(&cmd->ibs, struct tvk_cmd_ib));
}

#define TVK_LOCAL_WARPS_ALLOC 32
#define TVK_STACK_WARPS_ALLOC 32
#define TVK_THREADS_IN_WARP   32

/* Tamaño del BO de memoria local para bytes por hilo (todos los hilos que pueden estar vivos) */
static uint64_t
tvk_tls_size(struct tvk_device *dev, uint32_t bytes)
{
   return (uint64_t)bytes * util_next_power_of_two(dev->tp_count) * dev->mp_per_tp *
          TVK_LOCAL_WARPS_ALLOC * TVK_THREADS_IN_WARP;
}

/* Un shader necesita bytes de memoria local por hilo: si no caben, BO mayor para el siguiente envío */
VkResult
tvk_tls_crecer(struct tvk_device *dev, uint32_t bytes)
{
   if (bytes > TVK_TLS_MAX)
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "el shader necesita %u bytes de memoria local por hilo (máximo %u)", bytes, TVK_TLS_MAX);
   VkResult r = VK_SUCCESS;
   simple_mtx_lock(&dev->tls_lock);
   if (bytes > dev->tls_pedido) {
      const uint32_t b = util_next_power_of_two(bytes);
      struct tvk_bo bo;
      if (tvk_bo_new(dev->fd, tvk_tls_size(dev, b), 1 << 16, NOUVEAU_GEM_DOMAIN_VRAM, 0, 0, &bo)) {
         r = vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY, "memoria local de %u bytes por hilo", b);
      } else {
         if (dev->tls_nuevo.handle)
            tvk_bo_free(dev->fd, &dev->tls_nuevo);   /* aún no se usaba */
         dev->tls_nuevo = bo;
         dev->tls_nuevo_bytes = b;
         dev->tls_pedido = b;
      }
   }
   simple_mtx_unlock(&dev->tls_lock);
   return r;
}

/* Al principio de un envío (la gráfica está parada: cada envío espera al acabar): la memoria local nueva */
static int
tvk_tls_aplicar(struct tvk_device *dev)
{
   int ret = 0;
   simple_mtx_lock(&dev->tls_lock);
   if (dev->tls_nuevo.handle) {
      struct tvk_bo viejo = dev->tls;
      dev->tls = dev->tls_nuevo;
      dev->tls_bytes = dev->tls_nuevo_bytes;
      memset(&dev->tls_nuevo, 0, sizeof(dev->tls_nuevo));
      const uint64_t a = dev->tls.offset;
      const uint32_t lg = util_logbase2(dev->tls_bytes / 8);
      uint32_t p[9], n = 0;
      p[n++] = tvk_pkhdr(TVK_SUBC_3D, NV50_3D_LOCAL_ADDRESS_HIGH, 3);
      p[n++] = a >> 32;
      p[n++] = a;
      p[n++] = lg;
      p[n++] = tvk_pkhdr(TVK_SUBC_CP, NV50_COMPUTE_LOCAL_ADDRESS_HIGH, 2);
      p[n++] = a >> 32;
      p[n++] = a;
      p[n++] = tvk_pkhdr(TVK_SUBC_CP, NV50_COMPUTE_LOCAL_SIZE_LOG, 1);
      p[n++] = lg;
      ret = tvk_device_run(dev, p, n * 4, NULL, 0, NULL, 0);
      if (!ret)
         ret = tvk_device_wait_idle(dev);
      tvk_bo_free(dev->fd, &viejo);
   }
   simple_mtx_unlock(&dev->tls_lock);
   return ret;
}

static VkResult
tvk_queue_submit(struct vk_queue *vk_queue, struct vk_queue_submit *submit)
{
   struct tvk_device *dev = container_of(vk_queue->base.device, struct tvk_device, vk);

   VkResult result = vk_sync_wait_many(&dev->vk, submit->wait_count, submit->waits,
                                       VK_SYNC_WAIT_COMPLETE, UINT64_MAX);
   if (result != VK_SUCCESS)
      return result;
   int tret = tvk_tls_aplicar(dev);
   if (tret)
      return vk_queue_set_lost(vk_queue, "memoria local: %s", strerror(-tret));

   /* De momento síncrono: se manda todo y se espera a que la gráfica acabe; luego se señala.
    * El canal ejecuta en orden, así que basta con esperar al anillo. */
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      struct tvk_cmd_buffer *cmd =
         container_of(submit->command_buffers[i], struct tvk_cmd_buffer, vk);
      int ret = tvk_run_cmd(dev, cmd);
      if (ret)
         return vk_queue_set_lost(vk_queue, "GEM_PUSHBUF: %s", strerror(-ret));
   }
   int ret = tvk_device_wait_idle(dev);
   if (ret)
      return vk_queue_set_lost(vk_queue, "esperando a la gráfica: %s", strerror(-ret));

   for (uint32_t i = 0; i < submit->command_buffer_count; i++)
      tvk_debug_volcar(dev, container_of(submit->command_buffers[i], struct tvk_cmd_buffer, vk));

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

   uint32_t p[16], n = 0;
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

   ret = tvk_device_run(dev, p, n * 4, NULL, 0, NULL, 0);
   if (!ret)
      ret = tvk_device_wait_idle(dev);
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

/* ---- Motores 3D y de cálculo (como nv50_screen_init_hwctx / nv50_screen_compute_setup) ---- */


static int
tvk_dev_bo(struct tvk_device *dev, uint64_t size, bool map, struct tvk_bo *bo)
{
   int ret = tvk_bo_new(dev->fd, size, 1 << 16, NOUVEAU_GEM_DOMAIN_VRAM, 0, 0, bo);
   if (!ret && map)
      ret = tvk_bo_map(dev->fd, bo);
   return ret;
}

static void
tvk_device_free_bos(struct tvk_device *dev)
{
   struct tvk_bo *bos[] = { &dev->code, &dev->stack, &dev->tls, &dev->uniforms, &dev->txc, &dev->ceros };
   for (unsigned i = 0; i < ARRAY_SIZE(bos); i++) {
      if (bos[i]->handle)
         tvk_bo_free(dev->fd, bos[i]);
   }
}

static void
tvk_device_free_rings(struct tvk_device *dev)
{
   if (dev->ring.handle)
      tvk_bo_free(dev->fd, &dev->ring);
   util_dynarray_foreach(&dev->old_rings, struct tvk_bo, bo)
      tvk_bo_free(dev->fd, bo);
   util_dynarray_fini(&dev->old_rings);
}

#define OUT_MTHD(subc, mthd, n) (p[c++] = tvk_pkhdr((subc), (mthd), (n)))
#define OUT(v) (p[c++] = (uint32_t)(v))
#define OUT1(subc, mthd, v) do { OUT_MTHD(subc, mthd, 1); OUT(v); } while (0)

static VkResult
tvk_device_init_engines(struct tvk_device *dev)
{
   struct tvk_physical_device *pdev = tvk_device_physical(dev);
   int ret;

   uint64_t units = 0;
   tvk_drm_getparam(dev->fd, NOUVEAU_GETPARAM_GRAPH_UNITS, &units);
   dev->tp_count = MAX2(util_bitcount(units & 0xffff), 1);
   dev->mp_per_tp = MAX2(util_bitcount(units & 0x0f000000), 1);
   uint32_t tps = util_next_power_of_two(dev->tp_count);

   dev->class_3d = pdev->chipset == 0xaf ? NVAF_3D_CLASS : NVA3_3D_CLASS;
   ret = tvk_channel_object_new(&dev->chan, TVK_HANDLE_3D, dev->class_3d);
   if (!ret)
      ret = tvk_channel_object_new(&dev->chan, TVK_HANDLE_CP, TVK_CLASS_CP);
   if (!ret)
      ret = tvk_channel_object_new(&dev->chan, TVK_HANDLE_2D, TVK_CLASS_2D);
   if (ret)
      return vk_errorf(dev, VK_ERROR_INITIALIZATION_FAILED, "objetos 3D/cálculo: %s",
                       strerror(-ret));

   dev->tls_bytes = dev->tls_pedido = TVK_TLS_TEMPS * 16;
   uint64_t stack_size = tps * dev->mp_per_tp * TVK_STACK_WARPS_ALLOC * 64 * 8;
   uint64_t tls_size = tvk_tls_size(dev, dev->tls_bytes);
   if (tvk_dev_bo(dev, (3u << TVK_CODE_SEG_LOG2) + 0x1000, true, &dev->code) ||
       tvk_dev_bo(dev, stack_size, false, &dev->stack) ||
       tvk_dev_bo(dev, tls_size, false, &dev->tls) ||
       tvk_dev_bo(dev, 5 << 16, false, &dev->uniforms) ||
       tvk_dev_bo(dev, 3 << 16, true, &dev->txc) ||
       tvk_bo_new(dev->fd, 4096, 4096, NOUVEAU_GEM_DOMAIN_GART, 0, 0, &dev->ceros) ||
       tvk_bo_map(dev->fd, &dev->ceros)) {
      tvk_device_free_bos(dev);
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY, "memoria del dispositivo");
   }
   memset(dev->txc.map, 0, 3 << 16);
   memset(dev->ceros.map, 0, 4096);
   dev->null_tsc = tvk_default_tsc(dev);
   simple_mtx_init(&dev->code_lock, mtx_plain);
   simple_mtx_init(&dev->txc_lock, mtx_plain);
   simple_mtx_init(&dev->bo_refs_lock, mtx_plain);
   simple_mtx_init(&dev->bda_lock, mtx_plain);
   list_inithead(&dev->bda);
   simple_mtx_init(&dev->tls_lock, mtx_plain);
   dev->bo_refs = _mesa_hash_table_u64_create(NULL);

   uint32_t *p = calloc(4096, sizeof(uint32_t)), c = 0;
   if (!p) {
      tvk_device_free_bos(dev);
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   const uint64_t code = dev->code.offset;
   const uint64_t pcp = dev->uniforms.offset, aux = dev->uniforms.offset + (1 << 16);

   const uint64_t pvp = dev->uniforms.offset + (2 << 16), pfp = dev->uniforms.offset + (3 << 16);
   const uint64_t pgp = dev->uniforms.offset + (4 << 16);
   const uint64_t tls = dev->tls.offset, stack = dev->stack.offset, txc = dev->txc.offset;

   /* 2D: como nv50_screen_init_hwctx (para BlitImage) */
   OUT1(TVK_SUBC_2D, NV01_SUBCHAN_OBJECT, TVK_HANDLE_2D);
   OUT_MTHD(TVK_SUBC_2D, NV50_2D_DMA_NOTIFY, 4);
   OUT(TVK_NOTIFIER); OUT(TVK_CTXDMA_VRAM); OUT(TVK_CTXDMA_VRAM); OUT(TVK_CTXDMA_VRAM);
   OUT1(TVK_SUBC_2D, NV50_2D_OPERATION, NV50_2D_OPERATION_SRCCOPY);
   OUT1(TVK_SUBC_2D, NV50_2D_CLIP_ENABLE, 0);
   OUT1(TVK_SUBC_2D, NV50_2D_COLOR_KEY_ENABLE, 0);
   OUT1(TVK_SUBC_2D, NV50_2D_SET_PIXELS_FROM_MEMORY_SAFE_OVERLAP, 1);
   OUT1(TVK_SUBC_2D, NV50_2D_COND_MODE, NV50_2D_COND_MODE_ALWAYS);

   /* 3D: como nv50_screen_init_hwctx */
   OUT1(TVK_SUBC_3D, NV01_SUBCHAN_OBJECT, TVK_HANDLE_3D);
   OUT1(TVK_SUBC_3D, NV50_3D_COND_MODE, NV50_3D_COND_MODE_ALWAYS);
   OUT1(TVK_SUBC_3D, NV50_3D_DMA_NOTIFY, TVK_NOTIFIER);
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_DMA_ZETA, 11);
   for (unsigned i = 0; i < 11; i++)
      OUT(TVK_CTXDMA_VRAM);
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_DMA_COLOR(0), NV50_3D_DMA_COLOR__LEN);
   for (unsigned i = 0; i < NV50_3D_DMA_COLOR__LEN; i++)
      OUT(TVK_CTXDMA_VRAM);
   OUT1(TVK_SUBC_3D, NV50_3D_REG_MODE, NV50_3D_REG_MODE_STRIPED);
   OUT1(TVK_SUBC_3D, NV50_3D_UNK1400_LANES, 0xf);
   OUT1(TVK_SUBC_3D, NV50_3D_WATCHDOG_TIMER, 0x18);
   /* sin compresión: los tipos de memoria que usamos no la piden */
   OUT1(TVK_SUBC_3D, NV50_3D_ZETA_COMP_ENABLE, 0);
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_RT_COMP_ENABLE(0), 8);
   for (unsigned i = 0; i < 8; i++)
      OUT(0);
   OUT1(TVK_SUBC_3D, NV50_3D_RT_CONTROL, 1);
   OUT1(TVK_SUBC_3D, NV50_3D_CSAA_ENABLE, 0);
   OUT1(TVK_SUBC_3D, NV50_3D_MULTISAMPLE_ENABLE, 0);
   OUT1(TVK_SUBC_3D, NV50_3D_MULTISAMPLE_MODE, NV50_3D_MULTISAMPLE_MODE_MS1);
   OUT1(TVK_SUBC_3D, NV50_3D_MULTISAMPLE_CTRL, 0);
   OUT1(TVK_SUBC_3D, NV50_3D_PRIM_RESTART_WITH_DRAW_ARRAYS, 1);
   OUT1(TVK_SUBC_3D, NV50_3D_BLEND_SEPARATE_ALPHA, 1);
   OUT1(TVK_SUBC_3D, NVA0_3D_TEX_MISC, NVA0_3D_TEX_MISC_SEAMLESS_CUBE_MAP);   /* Vulkan filtra los cubos sin costuras */
   OUT1(TVK_SUBC_3D, NV50_3D_SCREEN_Y_CONTROL, 0);
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_WINDOW_OFFSET_X, 2);
   OUT(0); OUT(0);
   OUT1(TVK_SUBC_3D, NV50_3D_ZCULL_REGION, 0x3f);
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_VP_ADDRESS_HIGH, 2);
   OUT(code >> 32); OUT(code);
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_FP_ADDRESS_HIGH, 2);
   OUT((code + (1u << TVK_CODE_SEG_LOG2)) >> 32); OUT(code + (1u << TVK_CODE_SEG_LOG2));
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_GP_ADDRESS_HIGH, 2);
   OUT((code + (2u << TVK_CODE_SEG_LOG2)) >> 32); OUT(code + (2u << TVK_CODE_SEG_LOG2));
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_LOCAL_ADDRESS_HIGH, 3);
   OUT(tls >> 32); OUT(tls); OUT(util_logbase2(dev->tls_bytes / 8));
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_STACK_ADDRESS_HIGH, 3);
   OUT(stack >> 32); OUT(stack); OUT(4);
   /* buffers de constantes: empuje de vértices y fragmentos, y AUX (compartidos con el cálculo) */
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_CB_DEF_ADDRESS_HIGH, 3);
   OUT(pvp >> 32); OUT(pvp); OUT((TVK_CB_PVP << 16) | 0x0000);
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_CB_DEF_ADDRESS_HIGH, 3);
   OUT(pfp >> 32); OUT(pfp); OUT((TVK_CB_PFP << 16) | 0x0000);
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_CB_DEF_ADDRESS_HIGH, 3);
   OUT(pgp >> 32); OUT(pgp); OUT((TVK_CB_PGP << 16) | 0x0000);
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_CB_DEF_ADDRESS_HIGH, 3);
   OUT(aux >> 32); OUT(aux); OUT((TVK_CB_AUX << 16) | 0x0000);
   p[c++] = tvk_pkhdr_ni(TVK_SUBC_3D, NV50_3D_SET_PROGRAM_CB, 3);
   OUT((TVK_CB_AUX << 12) | 0xf01);
   OUT((TVK_CB_AUX << 12) | 0xf21);
   OUT((TVK_CB_AUX << 12) | 0xf31);
   /* desplazamiento de cada muestra dentro de su bloque, por modo (nv50_upload_ms_info): lo usa texelFetch
    * en imágenes con muestras */
   static const uint8_t ms_xy[4][8][2] = {
      { { 0, 0 } },
      { { 0, 0 }, { 1, 0 } },
      { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 1 } },
      { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 1 }, { 2, 0 }, { 3, 0 }, { 2, 1 }, { 3, 1 } },
   };
   OUT1(TVK_SUBC_3D, NV50_3D_CB_ADDR, (TVK_CB_AUX_MS_OFFSET << (8 - 2)) | TVK_CB_AUX);
   p[c++] = tvk_pkhdr_ni(TVK_SUBC_3D, NV50_3D_CB_DATA(0), 64);
   for (unsigned m = 0; m < 4; m++)
      for (unsigned s = 0; s < 8; s++) {
         OUT(ms_xy[m][s][0]);
         OUT(ms_xy[m][s][1]);
      }
   /* lecturas de vértices fuera del buffer → 0 */
   OUT1(TVK_SUBC_3D, NV50_3D_CB_ADDR, (TVK_CB_AUX_RUNOUT_OFFSET << (8 - 2)) | TVK_CB_AUX);
   p[c++] = tvk_pkhdr_ni(TVK_SUBC_3D, NV50_3D_CB_DATA(0), 4);
   OUT(0); OUT(0); OUT(0); OUT(0);
   OUT1(TVK_SUBC_3D, NV50_3D_CB_ADDR, (TVK_CB_AUX_UNOS_OFFSET << (8 - 2)) | TVK_CB_AUX);
   OUT1(TVK_SUBC_3D, NV50_3D_CB_DATA(0), 0xffffffff);
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_VERTEX_RUNOUT_ADDRESS_HIGH, 2);
   OUT((aux + TVK_CB_AUX_RUNOUT_OFFSET) >> 32); OUT(aux + TVK_CB_AUX_RUNOUT_OFFSET);
   for (unsigned i = 0; i < 3; i++)
      OUT1(TVK_SUBC_3D, NV50_3D_TEX_LIMITS(i), 0x54);
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_TIC_ADDRESS_HIGH, 3);
   OUT(txc >> 32); OUT(txc); OUT(TVK_TIC_COUNT - 1);
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_TSC_ADDRESS_HIGH, 3);
   OUT((txc + TVK_TSC_OFFSET) >> 32); OUT(txc + TVK_TSC_OFFSET); OUT(TVK_TIC_COUNT - 1);
   OUT1(TVK_SUBC_3D, NV50_3D_LINKED_TSC, 0);
   OUT1(TVK_SUBC_3D, NV50_3D_CLIP_RECTS_EN, 0);
   OUT1(TVK_SUBC_3D, NV50_3D_CLIP_RECTS_MODE, NV50_3D_CLIP_RECTS_MODE_INSIDE_ANY);
   OUT_MTHD(TVK_SUBC_3D, NV50_3D_CLIP_RECT_HORIZ(0), 16);
   for (unsigned i = 0; i < 16; i++)
      OUT(0);
   OUT1(TVK_SUBC_3D, NV50_3D_CLIPID_ENABLE, 0);
   OUT1(TVK_SUBC_3D, NV50_3D_VIEWPORT_TRANSFORM_EN, 1);
   for (unsigned i = 0; i < 16; i++) {
      OUT_MTHD(TVK_SUBC_3D, NV50_3D_DEPTH_RANGE_NEAR(i), 2);
      OUT(0x00000000); OUT(0x3f800000);   /* 0.0, 1.0 */
      OUT_MTHD(TVK_SUBC_3D, NV50_3D_VIEWPORT_HORIZ(i), 2);
      OUT(8192 << 16); OUT(8192 << 16);
   }
   OUT1(TVK_SUBC_3D, NV50_3D_VIEW_VOLUME_CLIP_CTRL, 0x1080);
   OUT1(TVK_SUBC_3D, NV50_3D_CLEAR_FLAGS, NV50_3D_CLEAR_FLAGS_CLEAR_RECT_VIEWPORT);
   for (unsigned i = 0; i < 16; i++) {
      OUT_MTHD(TVK_SUBC_3D, NV50_3D_SCISSOR_ENABLE(i), 3);
      OUT(1); OUT(8192 << 16); OUT(8192 << 16);
   }
   OUT1(TVK_SUBC_3D, NV50_3D_RASTERIZE_ENABLE, 1);
   OUT1(TVK_SUBC_3D, NV50_3D_POINT_RASTER_RULES, NV50_3D_POINT_RASTER_RULES_OGL);
   /* puntos: tamaño 1 si el shader no escribe gl_PointSize; gl_PointCoord con el origen arriba */
   OUT1(TVK_SUBC_3D, NV50_3D_POINT_SIZE, fui(1.0f));
   OUT1(TVK_SUBC_3D, NV50_3D_POINT_SPRITE_CTRL, NV50_3D_POINT_SPRITE_CTRL_COORD_ORIGIN_UPPER_LEFT);
   OUT1(TVK_SUBC_3D, NV50_3D_POINT_SMOOTH_ENABLE, 0);
   OUT1(TVK_SUBC_3D, NV50_3D_FRAG_COLOR_CLAMP_EN, 0);   /* Vulkan no limita el color */
   OUT1(TVK_SUBC_3D, NV50_3D_EDGEFLAG, 1);
   OUT1(TVK_SUBC_3D, NV50_3D_VB_ELEMENT_BASE, 0);
   OUT1(TVK_SUBC_3D, NV84_3D_VERTEX_ID_BASE, 0);
   OUT1(TVK_SUBC_3D, NV50_3D_UNK0FDC, 1);
   OUT1(TVK_SUBC_3D, NV50_3D_UNK19C0, 1);
   OUT1(TVK_SUBC_3D, NV50_3D_CODE_CB_FLUSH, 0);

   /* Cálculo */
   OUT1(TVK_SUBC_CP, NV01_SUBCHAN_OBJECT, TVK_HANDLE_CP);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_UNK02A0, 1);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_COND_MODE, NV50_COMPUTE_COND_MODE_ALWAYS);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_DMA_STACK, TVK_CTXDMA_VRAM);
   OUT_MTHD(TVK_SUBC_CP, NV50_COMPUTE_STACK_ADDRESS_HIGH, 2);
   OUT(dev->stack.offset >> 32); OUT(dev->stack.offset);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_STACK_SIZE_LOG, 4);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_UNK0290, 1);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_LANES32_ENABLE, 1);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_REG_MODE, NV50_COMPUTE_REG_MODE_STRIPED);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_UNK0384, 0x100);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_DMA_GLOBAL, TVK_CTXDMA_VRAM);
   for (unsigned i = 0; i < 16; i++) {
      OUT_MTHD(TVK_SUBC_CP, NV50_COMPUTE_GLOBAL_ADDRESS_HIGH(i), 2);
      OUT(0); OUT(0);
      OUT1(TVK_SUBC_CP, NV50_COMPUTE_GLOBAL_LIMIT(i), i == 15 ? ~0u : 0);
      OUT1(TVK_SUBC_CP, NV50_COMPUTE_GLOBAL_MODE(i), NV50_COMPUTE_GLOBAL_MODE_LINEAR);
   }
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_LOCAL_WARPS_LOG_ALLOC, 7);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_LOCAL_WARPS_NO_CLAMP, 1);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_STACK_WARPS_LOG_ALLOC, 7);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_STACK_WARPS_NO_CLAMP, 1);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_USER_PARAM_COUNT, 0);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_DMA_TEXTURE, TVK_CTXDMA_VRAM);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_TEX_LIMITS, 0x54);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_LINKED_TSC, 0);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_DMA_TIC, TVK_CTXDMA_VRAM);
   OUT_MTHD(TVK_SUBC_CP, NV50_COMPUTE_TIC_ADDRESS_HIGH, 3);
   OUT(dev->txc.offset >> 32); OUT(dev->txc.offset); OUT(2048 - 1);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_DMA_TSC, TVK_CTXDMA_VRAM);
   OUT_MTHD(TVK_SUBC_CP, NV50_COMPUTE_TSC_ADDRESS_HIGH, 3);
   OUT((dev->txc.offset + 65536) >> 32); OUT(dev->txc.offset + 65536); OUT(2048 - 1);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_DMA_CODE_CB, TVK_CTXDMA_VRAM);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_DMA_LOCAL, TVK_CTXDMA_VRAM);
   OUT_MTHD(TVK_SUBC_CP, NV50_COMPUTE_LOCAL_ADDRESS_HIGH, 2);
   OUT(dev->tls.offset >> 32); OUT(dev->tls.offset);
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_LOCAL_SIZE_LOG, util_logbase2(dev->tls_bytes / 8));
   OUT_MTHD(TVK_SUBC_CP, NV50_COMPUTE_CB_DEF_ADDRESS_HIGH, 3);
   OUT(pcp >> 32); OUT(pcp); OUT((TVK_CB_PCP << 16) | 0x0000);
   OUT_MTHD(TVK_SUBC_CP, NV50_COMPUTE_CB_DEF_ADDRESS_HIGH, 3);
   OUT(aux >> 32); OUT(aux); OUT((TVK_CB_AUX << 16) | 0x0000);
   /* AUX: dirección de la zona que leen las barreras de memoria global */
   OUT1(TVK_SUBC_CP, NV50_COMPUTE_CB_ADDR, (TVK_CB_AUX_MEMBAR_OFFSET << (8 - 2)) | TVK_CB_AUX);
   p[c++] = tvk_pkhdr_ni(TVK_SUBC_CP, NV50_COMPUTE_CB_DATA(0), 1);
   OUT(aux + TVK_CB_AUX_MEMBAR_OFFSET);

   assert(c <= 4096);
   ret = tvk_device_run(dev, p, c * 4, NULL, 0, NULL, 0);
   if (!ret)
      ret = tvk_device_wait_idle(dev);
   free(p);
   if (ret) {
      tvk_device_free_bos(dev);
      return vk_errorf(dev, VK_ERROR_INITIALIZATION_FAILED, "estado de cálculo: %s",
                       strerror(-ret));
   }
   return VK_SUCCESS;
}

/* ---- Dispositivo ---- */

VKAPI_ATTR VkResult VKAPI_CALL
tvk_CreateDevice(VkPhysicalDevice physicalDevice,
                 const VkDeviceCreateInfo *pCreateInfo,
                 const VkAllocationCallbacks *pAllocator,
                 VkDevice *pDevice)
{
   if (getenv("TVK_BACKTRACE")) {
      signal(SIGABRT, tvk_traza);
      signal(SIGSEGV, tvk_traza);
   }
   VK_FROM_HANDLE(tvk_physical_device, pdev, physicalDevice);
   VkResult result;

   struct tvk_device *dev = vk_zalloc2(&pdev->vk.instance->alloc, pAllocator, sizeof(*dev), 8,
                                       VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!dev)
      return vk_error(pdev, VK_ERROR_OUT_OF_HOST_MEMORY);

   struct vk_device_dispatch_table dispatch_table;
   /* Command buffers secundarios: lo que se graba en ellos va a la cola genérica del runtime
    * (vk_cmd_enqueue) y CmdExecuteCommands lo reproduce en el primario con cmd_dispatch */
   vk_device_dispatch_table_from_entrypoints(&dispatch_table,
                                             &vk_cmd_enqueue_unless_primary_device_entrypoints, true);
   vk_device_dispatch_table_from_entrypoints(&dispatch_table, &tvk_device_entrypoints, false);
   vk_device_dispatch_table_from_entrypoints(&dispatch_table, &wsi_device_entrypoints, false);

   vk_device_dispatch_table_from_entrypoints(&dev->cmd_dispatch, &tvk_device_entrypoints, true);
   vk_device_dispatch_table_from_entrypoints(&dev->cmd_dispatch, &wsi_device_entrypoints, false);
   vk_device_dispatch_table_from_entrypoints(&dev->cmd_dispatch, &vk_common_device_entrypoints, false);

   result = vk_device_init(&dev->vk, &pdev->vk, &dispatch_table, pCreateInfo, pAllocator);
   if (result != VK_SUCCESS)
      goto fail_alloc;
   dev->vk.command_dispatch_table = &dev->cmd_dispatch;

   dev->fd = open(pdev->render_path, O_RDWR | O_CLOEXEC);
   if (dev->fd < 0) {
      result = vk_errorf(pdev, VK_ERROR_INITIALIZATION_FAILED, "no se puede abrir %s",
                         pdev->render_path);
      goto fail_init;
   }
   vk_device_set_drm_fd(&dev->vk, dev->fd);
   /* el envío espera con la CPU: si un semáforo timeline espera un valor que aún nadie ha enviado
    * (wait-before-signal), el runtime pasa la cola a un hilo propio en lugar de bloquear vkQueueSubmit */
   dev->vk.submit_mode = VK_QUEUE_SUBMIT_MODE_THREADED_ON_DEMAND;
   dev->vk.command_buffer_ops = &tvk_cmd_buffer_ops;

   int ret = tvk_channel_new(dev->fd, &dev->chan);
   if (ret) {
      result = vk_errorf(pdev, VK_ERROR_INITIALIZATION_FAILED, "CHANNEL_ALLOC: %s",
                         strerror(-ret));
      goto fail_fd;
   }
   util_dynarray_init(&dev->old_rings, NULL);
   if (tvk_ring_new(dev, TVK_RING_SIZE)) {
      result = vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      goto fail_chan;
   }
   result = tvk_channel_init_state(dev);
   if (result != VK_SUCCESS)
      goto fail_chan;
   result = tvk_device_init_engines(dev);
   if (result != VK_SUCCESS)
      goto fail_chan;
   dev->vk.shader_ops = &tvk_device_shader_ops;

   /* caché de los pipelines creados sin caché propia (la que va a disco) */
   dev->vk.mem_cache = vk_pipeline_cache_create(&dev->vk,
                                                &(struct vk_pipeline_cache_create_info){ .weak_ref = true },
                                                NULL);
   if (!dev->vk.mem_cache) {
      result = vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
      goto fail_chan;
   }

   if (pCreateInfo->queueCreateInfoCount > 0) {
      result = tvk_queue_init(dev, &dev->queue, &pCreateInfo->pQueueCreateInfos[0]);
      if (result != VK_SUCCESS)
         goto fail_cache;
   }

   result = tvk_meta_init(dev);
   if (result != VK_SUCCESS) {
      if (dev->queue.vk.base.device)
         tvk_queue_finish(dev, &dev->queue);
      goto fail_cache;
   }

   *pDevice = tvk_device_to_handle(dev);
   return VK_SUCCESS;

fail_cache:
   vk_pipeline_cache_destroy(dev->vk.mem_cache, NULL);
fail_chan:
   tvk_device_free_bos(dev);
   tvk_device_free_rings(dev);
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

   tvk_meta_finish(dev);
   if (dev->queue.vk.base.device)
      tvk_queue_finish(dev, &dev->queue);
   vk_pipeline_cache_destroy(dev->vk.mem_cache, NULL);
   if (dev->fs_vacio)
      dev->fs_vacio->vk.ops->destroy(&dev->vk, &dev->fs_vacio->vk, &dev->vk.alloc);
   tvk_device_free_bos(dev);
   tvk_device_free_rings(dev);
   simple_mtx_destroy(&dev->code_lock);
   simple_mtx_destroy(&dev->txc_lock);
   _mesa_hash_table_u64_destroy(dev->bo_refs);
   simple_mtx_destroy(&dev->bo_refs_lock);
   simple_mtx_destroy(&dev->bda_lock);
   if (dev->tls_nuevo.handle)
      tvk_bo_free(dev->fd, &dev->tls_nuevo);
   simple_mtx_destroy(&dev->tls_lock);
   tvk_channel_free(&dev->chan);
   close(dev->fd);
   vk_device_finish(&dev->vk);
   vk_free(&dev->vk.alloc, dev);
}

/* ---- Memoria ---- */

uint32_t
tvk_memory_type_bits(struct tvk_physical_device *pdev, uint8_t kind)
{
   uint32_t bits = 0;
   for (uint32_t i = 0; i < pdev->type_count; i++) {
      if (pdev->mem[i].kind == kind)
         bits |= 1u << i;
   }
   return bits;
}

/* Una memoria más sobre el BO compartido handle */
static void
tvk_bo_ref(struct tvk_device *dev, uint32_t handle)
{
   simple_mtx_lock(&dev->bo_refs_lock);
   uintptr_t n = (uintptr_t)_mesa_hash_table_u64_search(dev->bo_refs, handle);
   _mesa_hash_table_u64_insert(dev->bo_refs, handle, (void *)(n + 1));
   simple_mtx_unlock(&dev->bo_refs_lock);
}

/* Si el BO es compartido y aún lo usa otra memoria: no se cierra (devuelve false) */
static bool
tvk_bo_unref(struct tvk_device *dev, uint32_t handle)
{
   bool cerrar = true;
   simple_mtx_lock(&dev->bo_refs_lock);
   uintptr_t n = (uintptr_t)_mesa_hash_table_u64_search(dev->bo_refs, handle);
   if (n > 1) {
      _mesa_hash_table_u64_insert(dev->bo_refs, handle, (void *)(n - 1));
      cerrar = false;
   } else if (n) {
      _mesa_hash_table_u64_remove(dev->bo_refs, handle);
   }
   simple_mtx_unlock(&dev->bo_refs_lock);
   return cerrar;
}

static bool
tvk_bo_compartido(struct tvk_device *dev, uint32_t handle)
{
   simple_mtx_lock(&dev->bo_refs_lock);
   bool r = _mesa_hash_table_u64_search(dev->bo_refs, handle) != NULL;
   simple_mtx_unlock(&dev->bo_refs_lock);
   return r;
}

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

   const struct tvk_mem_type *mt = &pdev->mem[pAllocateInfo->memoryTypeIndex];
   uint32_t domain = mt->domain;
   mem->kind = mt->kind;

   /* Memoria de otro (dma-buf): el BO ya trae su tipo de almacenamiento */
   const VkImportMemoryFdInfoKHR *imp =
      vk_find_struct_const(pAllocateInfo->pNext, IMPORT_MEMORY_FD_INFO_KHR);
   if (imp && imp->handleType) {
      int ret = tvk_bo_import(dev->fd, imp->fd, &mem->bo);
      if (ret) {
         vk_device_memory_destroy(&dev->vk, pAllocator, &mem->vk);
         return vk_errorf(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE, "importar dma-buf: %s", strerror(-ret));
      }
      mem->kind = (mem->bo.tile_flags >> 8) & 0xff;
      /* si ya estaba abierto aquí (exportado por este dispositivo), su memoria ya cuenta */
      tvk_bo_ref(dev, mem->bo.handle);
      close(imp->fd);   /* la especificación: al importar bien, el fd pasa a ser nuestro */
      *pMem = tvk_device_memory_to_handle(mem);
      return VK_SUCCESS;
   }

   /* Páginas grandes de 64 KiB en la VM de Tesla: alinear así evita mezclar tamaños de página */
   uint64_t size = align64(pAllocateInfo->allocationSize, 4096);
   int ret = tvk_bo_new(dev->fd, size, 0x10000, domain, 0, (uint32_t)mt->kind << 8, &mem->bo);
   if (ret) {
      vk_device_memory_destroy(&dev->vk, pAllocator, &mem->vk);
      return vk_errorf(dev, domain == NOUVEAU_GEM_DOMAIN_VRAM ?
                            VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_ERROR_OUT_OF_HOST_MEMORY,
                       "GEM_NEW de %" PRIu64 " bytes: %s", size, strerror(-ret));
   }

   /* direcciones de buffer: la ranura g[] global cubre 4 GiB y la textura de los gráficos 2 GiB */
   const VkMemoryAllocateFlagsInfo *fi = vk_find_struct_const(pAllocateInfo->pNext, MEMORY_ALLOCATE_FLAGS_INFO);
   if (fi && (fi->flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT)) {
      if (mem->bo.offset + size > (1ull << 31)) {
         tvk_bo_free(dev->fd, &mem->bo);
         vk_device_memory_destroy(&dev->vk, pAllocator, &mem->vk);
         return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY, "dirección de buffer por encima de 2 GiB");
      }
      mem->bda = true;
      if (getenv("TVK_DEBUG_BDA"))
         fprintf(stderr, "tesla: bda 0x%" PRIx64 " +0x%" PRIx64 " dominio %u tipo %u\n", mem->bo.offset, size, domain, pAllocateInfo->memoryTypeIndex);
      simple_mtx_lock(&dev->bda_lock);
      list_addtail(&mem->bda_link, &dev->bda);
      dev->bda_count++;
      simple_mtx_unlock(&dev->bda_lock);
   }
   mem->heap = pdev->types[pAllocateInfo->memoryTypeIndex].heapIndex;
   mem->contada = size;
   p_atomic_add(&pdev->heap_used[mem->heap], size);
   *pMem = tvk_device_memory_to_handle(mem);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_GetMemoryFdKHR(VkDevice device, const VkMemoryGetFdInfoKHR *pGetFdInfo, int *pFd)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_device_memory, mem, pGetFdInfo->memory);
   int ret = tvk_bo_export(dev->fd, &mem->bo, pFd);
   if (!ret && !mem->exported && !tvk_bo_compartido(dev, mem->bo.handle))
      tvk_bo_ref(dev, mem->bo.handle);   /* la propia memoria: 1 */
   mem->exported = true;
   if (ret)
      return vk_errorf(dev, VK_ERROR_TOO_MANY_OBJECTS, "exportar dma-buf: %s", strerror(-ret));
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_GetMemoryFdPropertiesKHR(VkDevice device, VkExternalMemoryHandleTypeFlagBits handleType, int fd,
                             VkMemoryFdPropertiesKHR *pMemoryFdProperties)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   struct tvk_physical_device *pdev = tvk_device_physical(dev);
   if (handleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT &&
       handleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   struct tvk_bo bo;
   int ret = tvk_bo_import(dev->fd, fd, &bo);
   if (ret)
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   pMemoryFdProperties->memoryTypeBits = tvk_memory_type_bits(pdev, (bo.tile_flags >> 8) & 0xff);
   /* GEM da el mismo handle a cada importación del mismo BO: si lo usa una memoria nuestra no se cierra */
   if (!tvk_bo_compartido(dev, bo.handle)) {
      struct drm_gem_close c = { .handle = bo.handle };
      drmIoctl(dev->fd, DRM_IOCTL_GEM_CLOSE, &c);
   }
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetPhysicalDeviceExternalBufferProperties(VkPhysicalDevice physicalDevice,
                                              const VkPhysicalDeviceExternalBufferInfo *pInfo,
                                              VkExternalBufferProperties *pProps)
{
   VkExternalMemoryHandleTypeFlags fd_types = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT |
                                              VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
   if (!pInfo->flags && (pInfo->handleType & fd_types)) {
      pProps->externalMemoryProperties = (VkExternalMemoryProperties) {
         .externalMemoryFeatures = VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT |
                                   VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT,
         .exportFromImportedHandleTypes = fd_types,
         .compatibleHandleTypes = fd_types,
      };
   } else {
      pProps->externalMemoryProperties = (VkExternalMemoryProperties) {
         .compatibleHandleTypes = pInfo->handleType,
      };
   }
}

/* Quita el mapeo de la memoria; con reservar, deja el hueco reservado (VK_MEMORY_UNMAP_RESERVE_BIT_EXT) */
static void
tvk_memory_unmap(struct tvk_device_memory *mem, bool reservar)
{
   if (!mem->bo.map)
      return;
   const uint64_t size = mem->map_size ? mem->map_size : mem->bo.size;
   if (reservar)
      mmap(mem->bo.map, size, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
   else
      munmap(mem->bo.map, size);
   mem->bo.map = NULL;
   mem->map_size = 0;
}

VKAPI_ATTR void VKAPI_CALL
tvk_FreeMemory(VkDevice device, VkDeviceMemory _mem, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_device_memory, mem, _mem);
   if (!mem)
      return;

   tvk_txc_free(dev, false, mem->ssbo_tic);
   if (mem->bda) {
      simple_mtx_lock(&dev->bda_lock);
      list_del(&mem->bda_link);
      dev->bda_count--;
      simple_mtx_unlock(&dev->bda_lock);
   }
   if (mem->contada)
      p_atomic_add(&tvk_device_physical(dev)->heap_used[mem->heap], -(int64_t)mem->contada);
   tvk_memory_unmap(mem, false);   /* (un mapeo colocado no tiene el tamaño del BO) */
   if (!tvk_bo_unref(dev, mem->bo.handle)) {
      tvk_bo_unmap(&mem->bo);   /* otra memoria sigue con el BO */
      mem->bo.handle = 0;
   }
   tvk_bo_free(dev->fd, &mem->bo);
   vk_device_memory_destroy(&dev->vk, pAllocator, &mem->vk);
}

/* Los shaders gráficos no tienen memoria global: un SSBO se lee con texelFetch de una textura de buffer R32UI que
 * cubre toda la VkDeviceMemory (una TIC por memoria, no por desplazamiento: los dinámicos cambian en cada draw). */
uint16_t
tvk_memory_ssbo_tic(struct tvk_device *dev, struct tvk_device_memory *mem)
{
   uint16_t id = p_atomic_read(&mem->ssbo_tic);
   if (id)
      return id;
   const uint64_t addr = mem->bo.offset;
   const uint32_t n = MIN2(mem->bo.size / 4, 1u << 27);   /* maxTexelBufferElements */
   const uint32_t tic[8] = {
      tvk_format(VK_FORMAT_R32_UINT)->tic,
      (uint32_t)addr,
      0x00001000 | G80_TIC_2_BORDER_SOURCE_COLOR | G80_TIC_2_LAYOUT_PITCH |
         G80_TIC_2_TEXTURE_TYPE_ONE_D_BUFFER | ((addr >> 32) & 0xff),
      0, n, 0, 0, 0,
   };
   id = tvk_txc_alloc(dev, false, tic);
   if (!id)
      return 0;
   uint16_t prev = p_atomic_cmpxchg(&mem->ssbo_tic, 0, id);
   if (prev) {
      tvk_txc_free(dev, false, id);
      return prev;
   }
   return id;
}

/* La memoria global en los shaders gráficos: RGBA32UI desde la dirección 0, 2^27 texels (2 GiB) */
uint16_t
tvk_global_tic(struct tvk_device *dev)
{
   uint16_t id = p_atomic_read(&dev->global_tic);
   if (id)
      return id;
   const uint32_t tic[8] = {
      tvk_format(VK_FORMAT_R32G32B32A32_UINT)->tic,
      0,
      0x00001000 | G80_TIC_2_BORDER_SOURCE_COLOR | G80_TIC_2_LAYOUT_PITCH | G80_TIC_2_TEXTURE_TYPE_ONE_D_BUFFER,
      0, 1u << 27, 0, 0, 0,
   };
   id = tvk_txc_alloc(dev, false, tic);
   if (!id)
      return 0;
   uint16_t prev = p_atomic_cmpxchg(&dev->global_tic, 0, id);
   if (prev) {
      tvk_txc_free(dev, false, id);
      return prev;
   }
   return id;
}

VKAPI_ATTR VkDeviceAddress VKAPI_CALL
tvk_GetBufferDeviceAddress(VkDevice device, const VkBufferDeviceAddressInfo *pInfo)
{
   VK_FROM_HANDLE(tvk_buffer, buf, pInfo->buffer);
   return buf->addr;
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

   /* VK_EXT_map_memory_placed (Wine en wow64 pone los mapeos por debajo de 4 GiB): toda la memoria (sin
    * memoryMapRangePlaced) en la dirección pedida */
   const VkMemoryMapPlacedInfoEXT *pl = (pMemoryMapInfo->flags & VK_MEMORY_MAP_PLACED_BIT_EXT) ?
      vk_find_struct_const(pMemoryMapInfo->pNext, MEMORY_MAP_PLACED_INFO_EXT) : NULL;
   if (pl && pl->pPlacedAddress) {
      const uint64_t size = MIN2(align64(mem->vk.size, 4096), mem->bo.size);
      void *m = mmap(pl->pPlacedAddress, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, dev->fd,
                     mem->bo.map_handle);
      if (m == MAP_FAILED)
         return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED, "mmap colocado: %s", strerror(errno));
      mem->bo.map = m;
      mem->map_size = size;
      *ppData = m;
      return VK_SUCCESS;
   }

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
      tvk_memory_unmap(mem, pMemoryUnmapInfo->flags & VK_MEMORY_UNMAP_RESERVE_BIT_EXT);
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

/* Vulkan 1.2: sin bufferDeviceAddressCaptureReplay no hay direcciones que capturar */
VKAPI_ATTR uint64_t VKAPI_CALL
tvk_GetBufferOpaqueCaptureAddress(VkDevice device, const VkBufferDeviceAddressInfo *pInfo)
{
   return 0;
}

VKAPI_ATTR uint64_t VKAPI_CALL
tvk_GetDeviceMemoryOpaqueCaptureAddress(VkDevice device, const VkDeviceMemoryOpaqueCaptureAddressInfo *pInfo)
{
   return 0;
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
      .memoryTypeBits = tvk_memory_type_bits(pdev, 0),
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
