/*
 * Operaciones con shaders del runtime (vk_meta): lo que el motor 2D no sabe hacer, como BlitImage entre formatos que
 * no convierte (enteros, 16 bits, snorm, comprimidos…). vk_meta dibuja con el propio driver (dynamic rendering,
 * push descriptors, un pipeline suyo), así que el estado gráfico de la aplicación se guarda antes y se devuelve
 * después (como hace NVK).
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

#include "vk_meta.h"

/* Los buffers de vk_meta (vértices de los rectángulos) van en la memoria de subida del command buffer, con una
 * tvk_device_memory de mentira que se libera al reiniciarlo */
static VkResult
tvk_meta_bind_map_buffer(struct vk_command_buffer *vk_cmd, struct vk_meta_device *meta, VkBuffer _buf,
                         void **map_out)
{
   struct tvk_cmd_buffer *cmd = container_of(vk_cmd, struct tvk_cmd_buffer, vk);
   VK_FROM_HANDLE(tvk_buffer, buf, _buf);
   struct tvk_bo *bo;
   uint32_t off;
   void *map;
   VkResult r = tvk_cmd_upload(cmd, buf->vk.size, 256, &bo, &off, &map);
   if (r != VK_SUCCESS)
      return r;
   struct tvk_device_memory *mem = calloc(1, sizeof(*mem));
   if (!mem)
      return vk_error(cmd, VK_ERROR_OUT_OF_HOST_MEMORY);
   mem->bo = *bo;
   mem->bo.map = NULL;   /* no es suyo */
   util_dynarray_append(&cmd->meta_mems, mem);
   buf->mem = mem;
   buf->offset = off;
   buf->addr = bo->offset + off;
   *map_out = map;
   return VK_SUCCESS;
}

VkResult
tvk_meta_init(struct tvk_device *dev)
{
   VkResult r = vk_meta_device_init(&dev->vk, &dev->meta);
   if (r != VK_SUCCESS)
      return r;
   dev->meta.cmd_bind_map_buffer = tvk_meta_bind_map_buffer;
   dev->meta.max_bind_map_buffer_size_B = 64 * 1024;
   /* el VS de nv50 no escribe gl_Layer: las capas, con un GS */
   dev->meta.use_layered_rendering = true;
   dev->meta.use_gs_for_layer = true;
   dev->meta.use_stencil_export = false;
   /* rectángulos con VS (+GS) propios de vk_meta: 6 vértices por rectángulo, la topología META_RECT_LIST (11) se
    * dibuja como lista de triángulos */
   dev->meta.use_rect_list_pipeline = true;
   return VK_SUCCESS;
}

void
tvk_meta_finish(struct tvk_device *dev)
{
   vk_meta_device_finish(&dev->vk, &dev->meta);
}

void
tvk_meta_free_cmd(struct tvk_cmd_buffer *cmd)
{
   util_dynarray_foreach(&cmd->meta_mems, struct tvk_device_memory *, m)
      free(*m);
   util_dynarray_clear(&cmd->meta_mems);
}

/* Estado gráfico de la aplicación: lo que vk_meta cambia (shaders, descriptores y su push set, constantes,
 * vértices, estado dinámico, render pass) */
struct tvk_meta_save {
   __typeof__(((struct tvk_cmd_buffer *)0)->gfx) gfx;
   struct vk_dynamic_graphics_state dyn;
   struct vk_vertex_input_state vi;
   struct vk_sample_locations_state sl;
   struct tvk_descriptor_set *push_set;
};

static void
tvk_meta_begin(struct tvk_cmd_buffer *cmd, struct tvk_meta_save *s)
{
   s->gfx = cmd->gfx;
   s->dyn = cmd->vk.dynamic_graphics_state;
   s->vi = cmd->dyn_vi;
   s->sl = cmd->dyn_sl;
   /* el push set de la aplicación se aparta: vk_meta empuja el suyo (otro layout, otro juego) */
   s->push_set = cmd->push_set[0];
   cmd->push_set[0] = NULL;
}

static void
tvk_meta_end(struct tvk_cmd_buffer *cmd, struct tvk_meta_save *s)
{
   struct tvk_device *dev = container_of(cmd->vk.base.device, struct tvk_device, vk);
   if (cmd->push_set[0])
      tvk_push_set_free(dev, cmd->push_set[0]);
   cmd->push_set[0] = s->push_set;
   cmd->gfx = s->gfx;
   cmd->vk.dynamic_graphics_state = s->dyn;
   cmd->dyn_vi = s->vi;
   cmd->dyn_sl = s->sl;
   cmd->vk.dynamic_graphics_state.vi = &cmd->dyn_vi;
   cmd->vk.dynamic_graphics_state.ms.sample_locations = &cmd->dyn_sl;
   BITSET_ONES(cmd->vk.dynamic_graphics_state.dirty);
   cmd->gfx.dirty = ~0u;
}

void
tvk_meta_blit(struct tvk_cmd_buffer *cmd, const VkBlitImageInfo2 *info)
{
   struct tvk_device *dev = container_of(cmd->vk.base.device, struct tvk_device, vk);
   struct tvk_meta_save *s = malloc(sizeof(*s));
   if (!s) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }
   tvk_meta_begin(cmd, s);
   vk_meta_blit_image2(&cmd->vk, &dev->meta, info);
   tvk_meta_end(cmd, s);
   free(s);
}

/* Resolución de color de un nivel y una capa con shaders (texelFetch de cada muestra): el motor 2D se equivocaba en
 * snorm y otros formatos */
void
tvk_meta_resolve(struct tvk_cmd_buffer *cmd, struct tvk_image *src, uint32_t slevel, uint32_t slayer,
                 VkOffset2D so, struct tvk_image *dst, uint32_t dlevel, uint32_t dlayer, VkOffset2D dof,
                 VkExtent2D ext)
{
   struct tvk_device *dev = container_of(cmd->vk.base.device, struct tvk_device, vk);
   const VkImageResolve2 region = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_RESOLVE_2,
      .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, slevel, slayer, 1 },
      .srcOffset = { so.x, so.y, 0 },
      .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, dlevel, dlayer, 1 },
      .dstOffset = { dof.x, dof.y, 0 },
      .extent = { ext.width, ext.height, 1 },
   };
   const VkResolveImageInfo2 info = {
      .sType = VK_STRUCTURE_TYPE_RESOLVE_IMAGE_INFO_2,
      .srcImage = tvk_image_to_handle(src),
      .srcImageLayout = VK_IMAGE_LAYOUT_GENERAL,
      .dstImage = tvk_image_to_handle(dst),
      .dstImageLayout = VK_IMAGE_LAYOUT_GENERAL,
      .regionCount = 1,
      .pRegions = &region,
   };
   struct tvk_meta_save *s = malloc(sizeof(*s));
   if (!s) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }
   tvk_meta_begin(cmd, s);
   vk_meta_resolve_image2(&cmd->vk, &dev->meta, &info);
   tvk_meta_end(cmd, s);
   free(s);
}
