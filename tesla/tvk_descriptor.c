/*
 * Descriptores. Tesla no tiene tablas de descriptores que lean los shaders: los buffers se programan en
 * ranuras del hardware (g[] y c[]) al lanzar el trabajo, así que un conjunto de descriptores es solo
 * memoria de la CPU con dirección, tamaño y BO de cada buffer.
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

#include <string.h>

#include "drm-uapi/nouveau_drm.h"
#include "util/mesa-blake3.h"
#include "vk_alloc.h"
#include "vk_descriptors.h"
#include "vk_descriptor_update_template.h"
#include "vk_format.h"

static bool
tvk_descriptor_has_sampler(VkDescriptorType type)
{
   return type == VK_DESCRIPTOR_TYPE_SAMPLER || type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
}

static bool
tvk_descriptor_is_dynamic(VkDescriptorType type)
{
   return type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
          type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_CreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo *pCreateInfo,
                              const VkAllocationCallbacks *pAllocator,
                              VkDescriptorSetLayout *pSetLayout)
{
   VK_FROM_HANDLE(tvk_device, dev, device);

   uint32_t binding_count = 0, imm_count = 0;
   for (uint32_t i = 0; i < pCreateInfo->bindingCount; i++) {
      const VkDescriptorSetLayoutBinding *b = &pCreateInfo->pBindings[i];
      binding_count = MAX2(binding_count, b->binding + 1);
      if (tvk_descriptor_has_sampler(b->descriptorType) && b->pImmutableSamplers)
         imm_count += b->descriptorCount;
   }

   size_t bsize = sizeof(struct tvk_descriptor_set_layout) +
                  binding_count * sizeof(struct tvk_descriptor_set_binding);
   struct tvk_descriptor_set_layout *layout =
      vk_descriptor_set_layout_zalloc(&dev->vk, bsize + imm_count * sizeof(uint16_t), pCreateInfo);
   if (!layout)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   layout->binding_count = binding_count;
   layout->imm = (uint16_t *)((char *)layout + bsize);

   struct vk_sorted_bindings *sorted = NULL;
   VkResult result = vk_create_sorted_bindings(&dev->vk, pCreateInfo, pAllocator, &sorted);
   if (result != VK_SUCCESS) {
      vk_descriptor_set_layout_unref(&dev->vk, &layout->vk);
      return result;
   }

   struct mesa_blake3 h;
   _mesa_blake3_init(&h);
   _mesa_blake3_update(&h, &binding_count, sizeof(binding_count));

   uint32_t desc = 0, dyn = 0, imm = 0;
   for (uint32_t b = 0; b < binding_count; b++)
      layout->binding[b].imm_index = -1;
   for (uint32_t i = 0; i < sorted->count; i++) {
      const VkDescriptorSetLayoutBinding *b = &sorted->bindings[i];
      struct tvk_descriptor_set_binding *bd = &layout->binding[b->binding];
      bd->type = b->descriptorType;
      bd->count = b->descriptorCount;
      bd->desc_index = desc;
      if (b->descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
         /* descriptorCount son bytes; sin descriptor propio (el del BO es el del conjunto) */
         bd->count = 0;
         bd->inline_off = layout->inline_bytes;
         bd->inline_size = b->descriptorCount;
         layout->inline_bytes += align(b->descriptorCount, 256);
      }
      if (tvk_descriptor_has_sampler(b->descriptorType) && b->pImmutableSamplers) {
         bd->imm_index = imm;
         for (uint32_t j = 0; j < b->descriptorCount; j++) {
            VK_FROM_HANDLE(tvk_sampler, smp, b->pImmutableSamplers[j]);
            layout->imm[imm++] = smp->tsc;
         }
      }
      desc += bd->count;
      if (tvk_descriptor_is_dynamic(b->descriptorType)) {
         bd->dynamic_index = dyn;
         dyn += b->descriptorCount;
      }
      _mesa_blake3_update(&h, &b->binding, sizeof(b->binding));
      _mesa_blake3_update(&h, bd, sizeof(*bd));
   }
   if (layout->inline_bytes)
      layout->inline_desc = desc++;
   layout->desc_count = desc;
   layout->vk.dynamic_descriptor_count = dyn;
   _mesa_blake3_final(&h, layout->vk.blake3);

   vk_destroy_sorted_bindings(&dev->vk, pAllocator, sorted);

   *pSetLayout = tvk_descriptor_set_layout_to_handle(layout);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetDescriptorSetLayoutSupport(VkDevice device,
                                  const VkDescriptorSetLayoutCreateInfo *pCreateInfo,
                                  VkDescriptorSetLayoutSupport *pSupport)
{
   bool ok = true;
   for (uint32_t i = 0; i < pCreateInfo->bindingCount; i++) {
      if (pCreateInfo->pBindings[i].binding >= 64)
         ok = false;
   }
   pSupport->supported = ok;
}

/* ---- Pools y conjuntos ---- */

VKAPI_ATTR VkResult VKAPI_CALL
tvk_CreateDescriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo *pCreateInfo,
                         const VkAllocationCallbacks *pAllocator, VkDescriptorPool *pPool)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   struct tvk_descriptor_pool *pool =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*pool), VK_OBJECT_TYPE_DESCRIPTOR_POOL);
   if (!pool)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   list_inithead(&pool->sets);
   *pPool = tvk_descriptor_pool_to_handle(pool);
   return VK_SUCCESS;
}

static void
tvk_descriptor_set_free(struct tvk_device *dev, struct tvk_descriptor_set *set)
{
   list_del(&set->link);
   tvk_bo_free(dev->fd, &set->inl);
   vk_descriptor_set_layout_unref(&dev->vk, &set->layout->vk);
   vk_object_free(&dev->vk, NULL, set);
}

/* Juegos de push descriptors: fuera de cualquier pool, del command buffer */
struct tvk_descriptor_set *
tvk_push_set_alloc(struct tvk_device *dev, struct tvk_descriptor_set_layout *layout)
{
   struct tvk_descriptor_set *set =
      vk_object_zalloc(&dev->vk, NULL, sizeof(*set) + layout->desc_count * sizeof(set->desc[0]),
                       VK_OBJECT_TYPE_DESCRIPTOR_SET);
   if (!set)
      return NULL;
   list_inithead(&set->link);
   vk_descriptor_set_layout_ref(&layout->vk);
   set->layout = layout;
   for (uint32_t b = 0; b < layout->binding_count; b++) {
      const struct tvk_descriptor_set_binding *bd = &layout->binding[b];
      if (bd->imm_index < 0)
         continue;
      for (uint32_t j = 0; j < bd->count; j++)
         set->desc[bd->desc_index + j].tsc = layout->imm[bd->imm_index + j];
   }
   return set;
}

void
tvk_push_set_free(struct tvk_device *dev, struct tvk_descriptor_set *set)
{
   tvk_descriptor_set_free(dev, set);
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_ResetDescriptorPool(VkDevice device, VkDescriptorPool descriptorPool,
                        VkDescriptorPoolResetFlags flags)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_descriptor_pool, pool, descriptorPool);
   list_for_each_entry_safe(struct tvk_descriptor_set, set, &pool->sets, link)
      tvk_descriptor_set_free(dev, set);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
tvk_DestroyDescriptorPool(VkDevice device, VkDescriptorPool descriptorPool,
                          const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_descriptor_pool, pool, descriptorPool);
   if (!pool)
      return;
   tvk_ResetDescriptorPool(device, descriptorPool, 0);
   vk_object_free(&dev->vk, pAllocator, pool);
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_AllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo *pAllocateInfo,
                           VkDescriptorSet *pDescriptorSets)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   VK_FROM_HANDLE(tvk_descriptor_pool, pool, pAllocateInfo->descriptorPool);

   for (uint32_t i = 0; i < pAllocateInfo->descriptorSetCount; i++) {
      VK_FROM_HANDLE(tvk_descriptor_set_layout, layout, pAllocateInfo->pSetLayouts[i]);
      struct tvk_descriptor_set *set =
         vk_object_zalloc(&dev->vk, NULL, sizeof(*set) + layout->desc_count * sizeof(set->desc[0]),
                          VK_OBJECT_TYPE_DESCRIPTOR_SET);
      if (!set) {
         for (uint32_t j = 0; j < i; j++) {
            VK_FROM_HANDLE(tvk_descriptor_set, s, pDescriptorSets[j]);
            tvk_descriptor_set_free(dev, s);
            pDescriptorSets[j] = VK_NULL_HANDLE;
         }
         return vk_error(dev, VK_ERROR_OUT_OF_POOL_MEMORY);
      }
      vk_descriptor_set_layout_ref(&layout->vk);
      set->layout = layout;
      list_addtail(&set->link, &pool->sets);
      if (layout->inline_bytes) {
         if (tvk_bo_new(dev->fd, align(layout->inline_bytes, 4096), 0x1000, NOUVEAU_GEM_DOMAIN_GART, 0, 0,
                        &set->inl) ||
             tvk_bo_map(dev->fd, &set->inl)) {
            tvk_descriptor_set_free(dev, set);
            for (uint32_t j = 0; j < i; j++) {
               VK_FROM_HANDLE(tvk_descriptor_set, s, pDescriptorSets[j]);
               tvk_descriptor_set_free(dev, s);
               pDescriptorSets[j] = VK_NULL_HANDLE;
            }
            return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
         }
         memset(set->inl.map, 0, layout->inline_bytes);
         set->desc[layout->inline_desc] = (struct tvk_descriptor) {
            .addr = set->inl.offset, .range = layout->inline_bytes, .bo = &set->inl };
      }
      /* los samplers inmutables ya están puestos y las escrituras no los cambian */
      for (uint32_t b = 0; b < layout->binding_count; b++) {
         const struct tvk_descriptor_set_binding *bd = &layout->binding[b];
         if (bd->imm_index < 0)
            continue;
         for (uint32_t j = 0; j < bd->count; j++)
            set->desc[bd->desc_index + j].tsc = layout->imm[bd->imm_index + j];
      }
      pDescriptorSets[i] = tvk_descriptor_set_to_handle(set);
   }
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_FreeDescriptorSets(VkDevice device, VkDescriptorPool descriptorPool, uint32_t count,
                       const VkDescriptorSet *pDescriptorSets)
{
   VK_FROM_HANDLE(tvk_device, dev, device);
   for (uint32_t i = 0; i < count; i++) {
      VK_FROM_HANDLE(tvk_descriptor_set, set, pDescriptorSets[i]);
      if (set)
         tvk_descriptor_set_free(dev, set);
   }
   return VK_SUCCESS;
}

/* Posición del descriptor (enlace, elemento) en el conjunto; los elementos sobrantes pasan al enlace
 * siguiente, como dice la especificación */
static struct tvk_descriptor *
tvk_set_desc_b(struct tvk_descriptor_set *set, uint32_t binding, uint32_t elem,
               const struct tvk_descriptor_set_binding **bd)
{
   const struct tvk_descriptor_set_layout *l = set->layout;
   while (binding < l->binding_count && elem >= l->binding[binding].count) {
      elem -= l->binding[binding].count;
      binding++;
   }
   if (binding >= l->binding_count)
      return NULL;
   if (bd)
      *bd = &l->binding[binding];
   return &set->desc[l->binding[binding].desc_index + elem];
}

static struct tvk_descriptor *
tvk_set_desc(struct tvk_descriptor_set *set, uint32_t binding, uint32_t elem)
{
   return tvk_set_desc_b(set, binding, elem, NULL);
}

/* Bytes [off, off + n) de un bloque inline */
static void
tvk_inline_write(struct tvk_descriptor_set *set, uint32_t binding, uint32_t off, const void *data, uint32_t n)
{
   const struct tvk_descriptor_set_layout *l = set->layout;
   if (binding >= l->binding_count || !set->inl.map)
      return;
   const struct tvk_descriptor_set_binding *bd = &l->binding[binding];
   if (bd->type != VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK || off >= bd->inline_size)
      return;
   memcpy((char *)set->inl.map + bd->inline_off + off, data, MIN2(n, bd->inline_size - off));
}

VKAPI_ATTR void VKAPI_CALL
tvk_UpdateDescriptorSets(VkDevice device, uint32_t writeCount,
                         const VkWriteDescriptorSet *pWrites, uint32_t copyCount,
                         const VkCopyDescriptorSet *pCopies)
{
   for (uint32_t w = 0; w < writeCount; w++) {
      const VkWriteDescriptorSet *wr = &pWrites[w];
      VK_FROM_HANDLE(tvk_descriptor_set, set, wr->dstSet);
      switch (wr->descriptorType) {
      case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK: {
         /* dstArrayElement y descriptorCount son bytes */
         const VkWriteDescriptorSetInlineUniformBlock *ib =
            vk_find_struct_const(wr->pNext, WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK);
         if (ib)
            tvk_inline_write(set, wr->dstBinding, wr->dstArrayElement, ib->pData, ib->dataSize);
         break;
      }
      case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
      case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
      case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
      case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
         for (uint32_t i = 0; i < wr->descriptorCount; i++) {
            struct tvk_descriptor *d = tvk_set_desc(set, wr->dstBinding, wr->dstArrayElement + i);
            const VkDescriptorBufferInfo *bi = &wr->pBufferInfo[i];
            VK_FROM_HANDLE(tvk_buffer, buf, bi->buffer);
            if (!d)
               continue;
            if (!buf || !buf->mem) {
               *d = (struct tvk_descriptor) { 0 };
               continue;
            }
            d->addr = buf->addr + bi->offset;
            d->range = vk_buffer_range(&buf->vk, bi->offset, bi->range);
            d->bo = &buf->mem->bo;
         }
         break;
      case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
      case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
      case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:   /* como una imagen muestreada (texelFetch) */
      case VK_DESCRIPTOR_TYPE_SAMPLER:
         for (uint32_t i = 0; i < wr->descriptorCount; i++) {
            const struct tvk_descriptor_set_binding *bd;
            struct tvk_descriptor *d =
               tvk_set_desc_b(set, wr->dstBinding, wr->dstArrayElement + i, &bd);
            const VkDescriptorImageInfo *ii = &wr->pImageInfo[i];
            if (!d)
               continue;
            if (wr->descriptorType != VK_DESCRIPTOR_TYPE_SAMPLER) {
               VK_FROM_HANDLE(tvk_image_view, view, ii->imageView);
               d->bo = NULL;
               d->tic = 0;
               d->view = NULL;
               if (view && view->tic) {
                  struct tvk_image *img = tvk_view_image(view);
                  d->bo = img->mem ? &img->mem->bo : NULL;
                  d->tic = view->tic;
                  d->view = view;
               }
            }
            if (wr->descriptorType != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE &&
                wr->descriptorType != VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT && bd->imm_index < 0) {
               VK_FROM_HANDLE(tvk_sampler, smp, ii->sampler);
               d->tsc = smp ? smp->tsc : 0;
            }
         }
         break;
      case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
         /* en cálculo, una ranura g[] (tvk_storage_info); en gráficos se lee con la TIC */
         for (uint32_t i = 0; i < wr->descriptorCount; i++) {
            struct tvk_descriptor *d = tvk_set_desc(set, wr->dstBinding, wr->dstArrayElement + i);
            VK_FROM_HANDLE(tvk_image_view, view, wr->pImageInfo[i].imageView);
            if (!d)
               continue;
            *d = (struct tvk_descriptor) { 0 };
            if (!view)
               continue;
            struct tvk_image *img = tvk_view_image(view);
            d->bo = img->mem ? &img->mem->bo : NULL;
            d->tic = view->tic;
            d->view = view;
         }
         break;
      case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
      case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
         for (uint32_t i = 0; i < wr->descriptorCount; i++) {
            struct tvk_descriptor *d = tvk_set_desc(set, wr->dstBinding, wr->dstArrayElement + i);
            VK_FROM_HANDLE(tvk_buffer_view, view, wr->pTexelBufferView[i]);
            if (!d)
               continue;
            *d = (struct tvk_descriptor) { 0 };
            if (!view)
               continue;
            struct tvk_buffer *buf = container_of(view->vk.buffer, struct tvk_buffer, vk);
            if (!buf->mem)
               continue;
            d->bo = &buf->mem->bo;
            d->tic = view->tic;
            d->addr = buf->addr + view->vk.offset;
            d->range = view->vk.range;
            d->bpp = vk_format_get_blocksize(view->vk.format);
            d->pformat = vk_format_to_pipe_format(view->vk.format);
         }
         break;
      default:
         /* almacenamiento, adjuntos de entrada…: todavía no */
         break;
      }
   }

   for (uint32_t c = 0; c < copyCount; c++) {
      const VkCopyDescriptorSet *cp = &pCopies[c];
      VK_FROM_HANDLE(tvk_descriptor_set, src, cp->srcSet);
      VK_FROM_HANDLE(tvk_descriptor_set, dst, cp->dstSet);
      if (cp->srcBinding < src->layout->binding_count &&
          src->layout->binding[cp->srcBinding].type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
         const struct tvk_descriptor_set_binding *sb = &src->layout->binding[cp->srcBinding];
         tvk_inline_write(dst, cp->dstBinding, cp->dstArrayElement,
                          (const char *)src->inl.map + sb->inline_off + cp->srcArrayElement, cp->descriptorCount);
         continue;
      }
      for (uint32_t i = 0; i < cp->descriptorCount; i++) {
         struct tvk_descriptor *s = tvk_set_desc(src, cp->srcBinding, cp->srcArrayElement + i);
         struct tvk_descriptor *d = tvk_set_desc(dst, cp->dstBinding, cp->dstArrayElement + i);
         if (s && d)
            *d = *s;
      }
   }
}

/* Plantillas (Vulkan 1.1): cada entrada se pasa a escrituras normales, elemento a elemento */
VKAPI_ATTR void VKAPI_CALL
tvk_UpdateDescriptorSetWithTemplate(VkDevice device, VkDescriptorSet descriptorSet,
                                    VkDescriptorUpdateTemplate descriptorUpdateTemplate, const void *pData)
{
   VK_FROM_HANDLE(vk_descriptor_update_template, tmpl, descriptorUpdateTemplate);
   for (uint32_t e = 0; e < tmpl->entry_count; e++) {
      const struct vk_descriptor_template_entry *en = &tmpl->entries[e];
      if (en->type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
         VK_FROM_HANDLE(tvk_descriptor_set, set, descriptorSet);
         tvk_inline_write(set, en->binding, en->array_element, (const char *)pData + en->offset, en->array_count);
         continue;
      }
      for (uint32_t j = 0; j < en->array_count; j++) {
         const void *src = (const char *)pData + en->offset + j * en->stride;
         VkWriteDescriptorSet wr = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = descriptorSet,
            .dstBinding = en->binding,
            .dstArrayElement = en->array_element + j,
            .descriptorCount = 1,
            .descriptorType = en->type,
         };
         switch (en->type) {
         case VK_DESCRIPTOR_TYPE_SAMPLER:
         case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
         case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
         case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
         case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
            wr.pImageInfo = src;
            break;
         case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
         case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            wr.pTexelBufferView = src;
            break;
         case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
         case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
         case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
         case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
            wr.pBufferInfo = src;
            break;
         default:
            continue;
         }
         tvk_UpdateDescriptorSets(device, 1, &wr, 0, NULL);
      }
   }
}
