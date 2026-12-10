/*
 * Consultas (queries): oclusión, marcas de tiempo y transform feedback, como nv50_query_hw.c.
 * Oclusión y tiempo ocupan 16 bytes en un BO de GART mapeado: QUERY_GET escribe
 * { secuencia, valor de 32 bits, marca de tiempo de 64 bits }. La secuencia (1) dice que está lista.
 * Transform feedback ocupa 48: los contadores (primitivas escritas y generadas) se ponen a cero al empezar
 * con COUNTER_RESET y al terminar se escriben con la forma de 64 bits ({ valor de 64 bits, tiempo }) en +16 y
 * +32; luego una valla corta (solo la secuencia) en +0. Así el resultado es el valor final, sin restas, y
 * CmdCopyQueryPoolResults lo copia con M2MF.
 * Primitivas generadas (VK_EXT_primitives_generated_query, 48 bytes): solo el contador GENERATED_PRIMITIVES en
 * +16. Es el mismo que el de las necesarias de XFB: si las dos están activas a la vez, la que empieza después no lo
 * pone a 0 sino que guarda una foto (XFB en +48, generadas en +32) y al acabar una parada al enviar la resta en la
 * CPU antes de escribir la secuencia.
 * Estadísticas del pipeline (160 bytes): igual, con los 8 contadores de nv50 en +16 + 16·i; las invocaciones de
 * cálculo (sin contador) en +144, copiadas al acabar desde un contador del command buffer (cmd->stat); la
 * teselación no existe y da 0.
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

#include "util/bitscan.h"
#include "util/os_time.h"

#include <string.h>

#include "drm-uapi/nouveau_drm.h"
#include "nv50/nv50_3d.xml.h"
#include "vk_query_pool.h"

struct tvk_query_pool {
   struct vk_query_pool vk;
   struct tvk_bo bo;
   uint32_t stride;   /* bytes por consulta */
};

/* Estadísticas: QUERY_GET (forma de 64 bits) y COUNTER_RESET de cada contador, en el orden de los bits de
 * VkQueryPipelineStatisticFlagBits (como nv50_query_hw.c) */
static const uint32_t stat_get[8] = {
   0x00801002, /* VFETCH, VERTICES */
   0x01801002, /* VFETCH, PRIMS */
   0x02802002, /* VP, LAUNCHES */
   0x03806002, /* GP, LAUNCHES */
   0x04806002, /* GP, PRIMS_OUT */
   0x07804002, /* RAST, PRIMS_IN */
   0x08804002, /* RAST, PRIMS_OUT */
   0x0980a002, /* ROP, PIXELS */
};
static const uint32_t stat_reset[8] = {
   NV50_3D_COUNTER_RESET_VFETCH_VERTICES, NV50_3D_COUNTER_RESET_VFETCH_PRIMITIVES,
   NV50_3D_COUNTER_RESET_VP_LAUNCHES, NV50_3D_COUNTER_RESET_GP_LAUNCHES,
   NV50_3D_COUNTER_RESET_GP_PRIMITIVES_OUT, NV50_3D_COUNTER_RESET_RAST_PRIMITIVES_PRECLIP,
   NV50_3D_COUNTER_RESET_RAST_PRIMITIVES_POSTCLIP, NV50_3D_COUNTER_RESET_FP_PIXELS,
};
#define STAT_CS_OFF 144
#define SIN_VALOR UINT32_MAX   /* el valor es 0 (teselación) */

/* Valores de una consulta: cuántos, dónde están y si son de 64 bits */
static void
query_values(const struct tvk_query_pool *pool, uint32_t *n, uint32_t off[11], bool *is64)
{
   switch (pool->vk.query_type) {
   case VK_QUERY_TYPE_PIPELINE_STATISTICS:
      *n = 0, *is64 = true;
      u_foreach_bit(b, pool->vk.pipeline_statistics)
         off[(*n)++] = b < 8 ? 16 + 16 * b : b == 10 ? STAT_CS_OFF : SIN_VALOR;
      break;
   case VK_QUERY_TYPE_TIMESTAMP:
      *n = 1, off[0] = 8, *is64 = true;
      break;
   case VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT:
      *n = 2, off[0] = 16, off[1] = 32, *is64 = true;   /* escritas, necesarias */
      break;
   case VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT:
      *n = 1, off[0] = 16, *is64 = true;
      break;
   default:
      *n = 1, off[0] = 4, *is64 = false;
      break;
   }
}

VK_DEFINE_NONDISP_HANDLE_CASTS(tvk_query_pool, vk.base, VkQueryPool, VK_OBJECT_TYPE_QUERY_POOL)

VKAPI_ATTR VkResult VKAPI_CALL
tvk_CreateQueryPool(VkDevice device, const VkQueryPoolCreateInfo *pCreateInfo,
                    const VkAllocationCallbacks *pAllocator, VkQueryPool *pQueryPool)
{
   VK_FROM_HANDLE(tvk_device, dev, device);

   if (pCreateInfo->queryType != VK_QUERY_TYPE_OCCLUSION &&
       pCreateInfo->queryType != VK_QUERY_TYPE_TIMESTAMP &&
       pCreateInfo->queryType != VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT &&
       pCreateInfo->queryType != VK_QUERY_TYPE_PIPELINE_STATISTICS &&
       pCreateInfo->queryType != VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT)
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT, "tipo de consulta %d sin hacer",
                       pCreateInfo->queryType);

   struct tvk_query_pool *pool = vk_query_pool_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*pool));
   if (!pool)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   pool->stride = pCreateInfo->queryType == VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT ? 64 :
                  pCreateInfo->queryType == VK_QUERY_TYPE_PIPELINE_STATISTICS ? 160 :
                  pCreateInfo->queryType == VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT ? 48 : 16;
   uint64_t size = align64((uint64_t)pCreateInfo->queryCount * pool->stride, 4096);
   if (tvk_bo_new(dev->fd, size, 0x1000, NOUVEAU_GEM_DOMAIN_GART, 0, 0, &pool->bo) ||
       tvk_bo_map(dev->fd, &pool->bo)) {
      tvk_bo_free(dev->fd, &pool->bo);
      vk_query_pool_destroy(&dev->vk, pAllocator, &pool->vk);
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
   memset(pool->bo.map, 0, size);

   *pQueryPool = tvk_query_pool_to_handle(pool);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
tvk_DestroyQueryPool(VkDevice device, VkQueryPool queryPool, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_query_pool, pool, queryPool);
   if (!pool)
      return;
   tvk_bo_free(dev->fd, &pool->bo);
   vk_query_pool_destroy(&dev->vk, pAllocator, &pool->vk);
}

VKAPI_ATTR void VKAPI_CALL
tvk_ResetQueryPool(VkDevice device, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount)
{
   VK_FROM_HANDLE(tvk_query_pool, pool, queryPool);
   memset((char *)pool->bo.map + (uint64_t)firstQuery * pool->stride, 0, (uint64_t)queryCount * pool->stride);
}

/* Ceros en la memoria temporal del command buffer, para borrar con M2MF */
static uint64_t
cmd_zeros(struct tvk_cmd_buffer *cmd, uint32_t size)
{
   struct tvk_bo *bo;
   uint32_t off;
   void *map;
   if (tvk_cmd_upload(cmd, size, 16, &bo, &off, &map) != VK_SUCCESS)
      return 0;
   memset(map, 0, size);
   return bo->offset + off;
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdResetQueryPool(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery,
                      uint32_t queryCount)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_query_pool, pool, queryPool);

   uint32_t size = queryCount * pool->stride;
   uint32_t chunk = MIN2(size, 16384);
   uint64_t zeros = cmd_zeros(cmd, chunk);
   if (!zeros)
      return;
   tvk_cmd_serialize(cmd);
   tvk_cmd_ref_bo(cmd, &pool->bo, true);
   for (uint32_t done = 0; done < size; done += chunk)
      tvk_cmd_m2mf_copy(cmd, pool->bo.offset + (uint64_t)firstQuery * pool->stride + done, zeros,
                        MIN2(chunk, size - done));
   tvk_cmd_serialize(cmd);
}

static void
query_get(struct tvk_cmd_buffer *cmd, struct tvk_query_pool *pool, uint32_t query, uint32_t off, uint32_t get);

/* Empieza una consulta que lee GENERATED_PRIMITIVES (i: 0 XFB, 1 generadas); foto: dónde guardarla si es anidada */
static void
gen_empezar(struct tvk_cmd_buffer *cmd, struct tvk_query_pool *pool, uint32_t query, unsigned i, uint32_t foto)
{
   cmd->gen.anidada[i] = cmd->gen.activas > 0;
   cmd->gen.activas++;
   if (cmd->gen.anidada[i])
      query_get(cmd, pool, query, foto, 0x06805002);
   else
      tvk_cmd_1(cmd, TVK_SUBC_3D, NV50_3D_COUNTER_RESET, NV50_3D_COUNTER_RESET_GENERATED_PRIMITIVES);
}

/* Tras escribir el valor final en fin: si era anidada, la parada que le resta la foto */
static void
gen_acabar(struct tvk_cmd_buffer *cmd, struct tvk_query_pool *pool, uint32_t query, unsigned i, uint32_t fin,
           uint32_t foto)
{
   if (cmd->gen.activas)
      cmd->gen.activas--;
   if (!cmd->gen.anidada[i])
      return;
   cmd->gen.anidada[i] = false;
   const uint64_t base = (uint64_t)query * pool->stride;
   struct tvk_cmd_indirect ind = {
      .at = util_dynarray_num_elements(&cmd->cmds, uint32_t),
      .ib_at = util_dynarray_num_elements(&cmd->ibs, struct tvk_cmd_ib),
      .kind = TVK_IND_QUERY_SUB,
      .bo = &pool->bo,
      .offset = base + fin,
      .count_offset = base + foto,
   };
   util_dynarray_append(&cmd->indirect, ind);
}

static void
query_get(struct tvk_cmd_buffer *cmd, struct tvk_query_pool *pool, uint32_t query, uint32_t off, uint32_t get)
{
   uint64_t addr = pool->bo.offset + (uint64_t)query * pool->stride + off;
   tvk_cmd_ref_bo(cmd, &pool->bo, true);
   uint32_t *p = tvk_cmd_mthd(cmd, TVK_SUBC_3D, NV50_3D_QUERY_ADDRESS_HIGH, 4);
   p[0] = addr >> 32;
   p[1] = (uint32_t)addr;
   p[2] = 1;   /* secuencia = lista */
   p[3] = get;
}

/* Multiview: una consulta en un render pass con N vistas ocupa N seguidas. Las vistas se dibujan en bucle, así que
 * el total ya está en la primera; las demás quedan disponibles con 0 (el reinicio las dejó a cero) */
static void
query_vistas_extra(struct tvk_cmd_buffer *cmd, struct tvk_query_pool *pool, uint32_t query)
{
   if (!cmd->gfx.rp.active || !cmd->gfx.rp.view_mask)
      return;
   const uint32_t n = util_bitcount(cmd->gfx.rp.view_mask);
   for (uint32_t k = 1; k < n; k++)
      query_get(cmd, pool, query + k, 0, 0x00005010);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdBeginQueryIndexedEXT(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query,
                            VkQueryControlFlags flags, uint32_t index)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_query_pool, pool, queryPool);

   if (pool->vk.query_type == VK_QUERY_TYPE_OCCLUSION) {
      tvk_cmd_1(cmd, TVK_SUBC_3D, NV50_3D_COUNTER_RESET, NV50_3D_COUNTER_RESET_SAMPLECNT);
      tvk_cmd_1(cmd, TVK_SUBC_3D, NV50_3D_SAMPLECNT_ENABLE, 1);
   } else if (pool->vk.query_type == VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT) {
      tvk_cmd_1(cmd, TVK_SUBC_3D, NV50_3D_COUNTER_RESET, NV50_3D_COUNTER_RESET_TRANSFORM_FEEDBACK);
      gen_empezar(cmd, pool, query, 0, 48);
   } else if (pool->vk.query_type == VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT) {
      tvk_xfb_contar(cmd, true);
      gen_empezar(cmd, pool, query, 1, 32);
   } else if (pool->vk.query_type == VK_QUERY_TYPE_PIPELINE_STATISTICS) {
      for (unsigned i = 0; i < 8; i++)
         tvk_cmd_1(cmd, TVK_SUBC_3D, NV50_3D_COUNTER_RESET, stat_reset[i]);
      struct tvk_bo *bo;
      uint32_t off;
      void *map;
      if (tvk_cmd_upload(cmd, 8, 8, &bo, &off, &map) != VK_SUCCESS)
         return;
      cmd->stat.cell = map;
      cmd->stat.addr = bo->offset + off;
      cmd->stat.sum = 0;
   }
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdEndQueryIndexedEXT(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query,
                          uint32_t index)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_query_pool, pool, queryPool);

   if (pool->vk.query_type == VK_QUERY_TYPE_OCCLUSION) {
      query_get(cmd, pool, query, 0, 0x0100f002);   /* ZCULL/ROP: muestras que pasaron */
      tvk_cmd_1(cmd, TVK_SUBC_3D, NV50_3D_SAMPLECNT_ENABLE, 0);
   } else if (pool->vk.query_type == VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT) {
      query_get(cmd, pool, query, 16, 0x05805002);   /* primitivas escritas */
      query_get(cmd, pool, query, 32, 0x06805002);   /* primitivas generadas */
      gen_acabar(cmd, pool, query, 0, 32, 48);
      query_get(cmd, pool, query, 0, 0x00005010);    /* valla: la secuencia */
   } else if (pool->vk.query_type == VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT) {
      query_get(cmd, pool, query, 16, 0x06805002);
      gen_acabar(cmd, pool, query, 1, 16, 32);
      query_get(cmd, pool, query, 0, 0x00005010);
      tvk_xfb_contar(cmd, false);
   } else if (pool->vk.query_type == VK_QUERY_TYPE_PIPELINE_STATISTICS) {
      if (cmd->stat.cell) {
         /* invocaciones de cálculo: lo de los directos, más lo que sumen los indirectos al enviar */
         struct tvk_stat_cell c = { cmd->stat.cell, cmd->stat.sum };
         *c.map = c.base;
         util_dynarray_append(&cmd->stat_cells, c);
         tvk_cmd_ref_bo(cmd, &pool->bo, true);
         tvk_cmd_m2mf_copy(cmd, pool->bo.offset + (uint64_t)query * pool->stride + STAT_CS_OFF,
                           cmd->stat.addr, 8);
         cmd->stat.cell = NULL;
      }
      for (unsigned i = 0; i < 8; i++)
         query_get(cmd, pool, query, 16 + 16 * i, stat_get[i]);
      query_get(cmd, pool, query, 0, 0x00005010);
   }
   query_vistas_extra(cmd, pool, query);
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdWriteTimestamp2(VkCommandBuffer commandBuffer, VkPipelineStageFlags2 stage,
                       VkQueryPool queryPool, uint32_t query)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_query_pool, pool, queryPool);

   if (stage != VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT)
      tvk_cmd_serialize(cmd);
   query_get(cmd, pool, query, 0, 0x00005002);
   /* multiview: N marcas de tiempo, todas con el mismo instante */
   if (cmd->gfx.rp.active && cmd->gfx.rp.view_mask)
      for (uint32_t k = 1; k < util_bitcount(cmd->gfx.rp.view_mask); k++)
         query_get(cmd, pool, query + k, 0, 0x00005002);
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_GetQueryPoolResults(VkDevice device, VkQueryPool queryPool, uint32_t firstQuery,
                        uint32_t queryCount, size_t dataSize, void *pData, VkDeviceSize stride,
                        VkQueryResultFlags flags)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_query_pool, pool, queryPool);

   if (vk_device_is_lost(&dev->vk))
      return VK_ERROR_DEVICE_LOST;

   uint32_t n, off[11];
   bool is64;
   query_values(pool, &n, off, &is64);

   VkResult result = VK_SUCCESS;
   for (uint32_t i = 0; i < queryCount; i++) {
      const char *q = (const char *)pool->bo.map + (uint64_t)(firstQuery + i) * pool->stride;
      volatile const uint32_t *seq = (const uint32_t *)q;
      bool avail = *seq == 1;
      if (!avail && (flags & VK_QUERY_RESULT_WAIT_BIT)) {
         /* el envío es síncrono: si no está ya, como mucho falta que termine la GPU; con la cola en su hilo
          * (semáforos timeline esperando) puede que aún no se haya enviado, así que se reintenta un rato */
         for (int t = 0; !avail && t < 5000; t++) {
            tvk_bo_wait(dev->fd, &pool->bo, false, false);
            avail = *seq == 1;
            if (!avail)
               os_time_sleep(1000);
         }
      }
      if (!avail)
         result = VK_NOT_READY;

      char *dst = (char *)pData + i * stride;
      bool write = avail || (flags & VK_QUERY_RESULT_PARTIAL_BIT);
      for (uint32_t k = 0; k < n; k++) {
         uint64_t v = off[k] == SIN_VALOR ? 0 :
                      is64 ? *(const uint64_t *)(q + off[k]) : *(const uint32_t *)(q + off[k]);
         if (!write)
            continue;
         if (flags & VK_QUERY_RESULT_64_BIT)
            ((uint64_t *)dst)[k] = v;
         else
            ((uint32_t *)dst)[k] = v;
      }
      if (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) {
         if (flags & VK_QUERY_RESULT_64_BIT)
            ((uint64_t *)dst)[n] = avail;
         else
            ((uint32_t *)dst)[n] = avail;
      }
   }
   return result;
}

VKAPI_ATTR void VKAPI_CALL
tvk_CmdCopyQueryPoolResults(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery,
                            uint32_t queryCount, VkBuffer dstBuffer, VkDeviceSize dstOffset,
                            VkDeviceSize stride, VkQueryResultFlags flags)
{
   VK_FROM_HANDLE(tvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(tvk_query_pool, pool, queryPool);
   VK_FROM_HANDLE(tvk_buffer, dst, dstBuffer);

   uint32_t n, off[11];
   bool is64;
   query_values(pool, &n, off, &is64);
   const bool r64 = flags & VK_QUERY_RESULT_64_BIT;
   const uint32_t elem = r64 ? 8 : 4;
   uint64_t zeros = cmd_zeros(cmd, 16);

   /* las consultas pueden venir de este mismo command buffer: que termine lo anterior */
   tvk_cmd_serialize(cmd);
   tvk_cmd_ref_bo(cmd, &pool->bo, false);
   tvk_cmd_ref_bo(cmd, &dst->mem->bo, true);
   for (uint32_t i = 0; i < queryCount; i++) {
      uint64_t src = pool->bo.offset + (uint64_t)(firstQuery + i) * pool->stride;
      uint64_t d = dst->addr + dstOffset + i * stride;
      /* valores (de 64 bits a 32: la mitad baja) */
      for (uint32_t k = 0; k < n; k++) {
         if (off[k] == SIN_VALOR) {
            tvk_cmd_m2mf_copy(cmd, d + k * elem, zeros, elem);
         } else if (r64 && !is64) {
            tvk_cmd_m2mf_copy(cmd, d + k * elem, src + off[k], 4);
            tvk_cmd_m2mf_copy(cmd, d + k * elem + 4, zeros, 4);
         } else {
            tvk_cmd_m2mf_copy(cmd, d + k * elem, src + off[k], elem);
         }
      }
      /* disponibilidad = la secuencia (0 o 1) */
      if (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) {
         tvk_cmd_m2mf_copy(cmd, d + n * elem, src, 4);
         if (r64)
            tvk_cmd_m2mf_copy(cmd, d + n * elem + 4, zeros, 4);
      }
   }
   tvk_cmd_serialize(cmd);
}
