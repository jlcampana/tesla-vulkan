/*
 * Shaders: SPIR-V → NIR (runtime de Mesa) → código máquina de Tesla con el compilador codegen de nouveau
 * (nv50_ir, el mismo que usa el driver OpenGL nv50). De momento solo cálculo.
 *
 * Recursos en Tesla (no hay direcciones de 64 bits en los shaders):
 *  - SSBO → ranuras de memoria global g[0..14] (GLOBAL(i) del objeto de cálculo)
 *  - UBO  → buffers de constantes c1..c14
 *  - constantes de empuje → c0 (buffer PCP, se rellena con CB_DATA en cada dispatch)
 *  - c15 = AUX (lo usa el compilador: tamaños de buffers, dirección para las barreras de memoria)
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

#include <string.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/spirv/nir_spirv.h"
#include "codegen/nv50_ir_driver.h"
#include "util/mesa-blake3.h"
#include "util/u_math.h"
#include "vk_alloc.h"
#include "vk_nir.h"

static const struct nir_shader_compiler_options *
tvk_get_nir_options(struct vk_physical_device *vk_pdev, mesa_shader_stage stage,
                    const struct vk_pipeline_robustness_state *rs)
{
   struct tvk_physical_device *pdev = container_of(vk_pdev, struct tvk_physical_device, vk);
   return nv50_ir_nir_shader_compiler_options(pdev->chipset, stage);
}

static struct spirv_to_nir_options
tvk_get_spirv_options(struct vk_physical_device *vk_pdev, mesa_shader_stage stage,
                      const struct vk_pipeline_robustness_state *rs)
{
   return (struct spirv_to_nir_options) {
      .environment = NIR_SPIRV_VULKAN,
      .ubo_addr_format = nir_address_format_32bit_index_offset,
      .ssbo_addr_format = nir_address_format_32bit_index_offset,
      .phys_ssbo_addr_format = nir_address_format_64bit_global,
      .push_const_addr_format = nir_address_format_32bit_offset,
      .shared_addr_format = nir_address_format_32bit_offset,
      .min_ubo_alignment = 256,
      .min_ssbo_alignment = 256,
   };
}

static void
tvk_preprocess_nir(struct vk_physical_device *vk_pdev, nir_shader *nir,
                   const struct vk_pipeline_robustness_state *rs)
{
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

   nir_lower_compute_system_values_options csv = {
      .has_base_workgroup_id = false,
   };
   NIR_PASS(_, nir, nir_lower_compute_system_values, &csv);
   NIR_PASS(_, nir, nir_lower_system_values);
}

/* Lo que influye en la compilación además del SPIR-V: de momento nada (solo cálculo) */
static void
tvk_hash_state(struct vk_physical_device *vk_pdev, const struct vk_graphics_pipeline_state *state,
               const struct vk_features *enabled_features, VkShaderStageFlags stages,
               blake3_hash blake3_out)
{
   struct mesa_blake3 h;
   _mesa_blake3_init(&h);
   _mesa_blake3_update(&h, &stages, sizeof(stages));
   _mesa_blake3_final(&h, blake3_out);
}

/* ---- Descriptores → ranuras ---- */

struct tvk_slot_map {
   /* base de ranura por (conjunto, enlace); -1 si no es un buffer */
   int16_t base[TVK_MAX_SETS][64];
};

static void
tvk_build_slots(struct tvk_shader *sh, struct tvk_slot_map *map,
                uint32_t set_count, struct vk_descriptor_set_layout * const *set_layouts)
{
   memset(map, 0xff, sizeof(*map));
   for (uint32_t s = 0; s < MIN2(set_count, TVK_MAX_SETS); s++) {
      if (!set_layouts[s])
         continue;
      struct tvk_descriptor_set_layout *l = tvk_set_layout(set_layouts[s]);
      for (uint32_t b = 0; b < MIN2(l->binding_count, 64); b++) {
         const struct tvk_descriptor_set_binding *bd = &l->binding[b];
         bool dyn = bd->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC ||
                    bd->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
         bool ssbo = bd->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                     bd->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
         bool ubo = bd->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                    bd->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
         if (!ssbo && !ubo)
            continue;
         uint8_t *count = ssbo ? &sh->ssbo_count : &sh->ubo_count;
         struct tvk_slot *slots = ssbo ? sh->ssbo : sh->ubo;
         uint32_t max = ssbo ? TVK_MAX_SSBOS : TVK_MAX_UBOS;
         /* los UBO empiezan en c1 (c0 son las constantes de empuje) */
         map->base[s][b] = *count + (ubo ? 1 : 0);
         for (uint32_t i = 0; i < bd->count && *count < max; i++) {
            slots[(*count)++] = (struct tvk_slot) {
               .set = s,
               .dynamic = dyn,
               .dynamic_index = dyn ? bd->dynamic_index + i : 0,
               .desc_index = bd->desc_index + i,
            };
         }
      }
   }
}

static bool
tvk_lower_descriptors_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct tvk_slot_map *map = data;

   switch (intr->intrinsic) {
   case nir_intrinsic_vulkan_resource_index: {
      uint32_t set = nir_intrinsic_desc_set(intr);
      uint32_t binding = nir_intrinsic_binding(intr);
      int base = (set < TVK_MAX_SETS && binding < 64) ? map->base[set][binding] : -1;
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *idx = nir_iadd_imm(b, intr->src[0].ssa, base < 0 ? 0 : base);
      nir_def *res = nir_vec2(b, idx, nir_imm_int(b, 0));
      nir_def_rewrite_uses(&intr->def, res);
      nir_instr_remove(&intr->instr);
      return true;
   }
   case nir_intrinsic_vulkan_resource_reindex: {
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *idx = nir_iadd(b, nir_channel(b, intr->src[0].ssa, 0), intr->src[1].ssa);
      nir_def *res = nir_vec2(b, idx, nir_channel(b, intr->src[0].ssa, 1));
      nir_def_rewrite_uses(&intr->def, res);
      nir_instr_remove(&intr->instr);
      return true;
   }
   case nir_intrinsic_load_vulkan_descriptor:
      nir_def_rewrite_uses(&intr->def, intr->src[0].ssa);
      nir_instr_remove(&intr->instr);
      return true;
   default:
      return false;
   }
}

/* nv50 solo sabe leer el grupo y el hilo local: el ID global se calcula */
static bool
tvk_lower_global_id_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   nir_def *v;
   b->cursor = nir_before_instr(&intr->instr);
   switch (intr->intrinsic) {
   case nir_intrinsic_load_base_global_invocation_id:
   case nir_intrinsic_load_base_workgroup_id:
      v = nir_imm_zero(b, intr->def.num_components, intr->def.bit_size);
      break;
   case nir_intrinsic_load_global_invocation_id: {
      nir_def *wg = nir_load_workgroup_id(b);
      nir_def *size = nir_imm_ivec3(b, b->shader->info.workgroup_size[0],
                                    b->shader->info.workgroup_size[1],
                                    b->shader->info.workgroup_size[2]);
      v = nir_iadd(b, nir_imul(b, wg, size), nir_load_local_invocation_id(b));
      if (intr->def.bit_size == 64)
         v = nir_u2u64(b, v);
      break;
   }
   default:
      return false;
   }
   nir_def_rewrite_uses(&intr->def, v);
   nir_instr_remove(&intr->instr);
   return true;
}

/* Constantes de empuje → c0; memoria compartida desplazada tras los datos del grid */
static bool
tvk_lower_push_shared_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_load_push_constant: {
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *off = nir_iadd_imm(b, intr->src[0].ssa, nir_intrinsic_base(intr));
      nir_def *v = nir_load_ubo(b, intr->def.num_components, intr->def.bit_size,
                                nir_imm_int(b, 0), off,
                                .align_mul = 4, .align_offset = 0,
                                .range_base = 0, .range = TVK_MAX_PUSH);
      nir_def_rewrite_uses(&intr->def, v);
      nir_instr_remove(&intr->instr);
      return true;
   }
   case nir_intrinsic_load_shared:
   case nir_intrinsic_shared_atomic:
   case nir_intrinsic_shared_atomic_swap:
   case nir_intrinsic_store_shared: {
      unsigned src = intr->intrinsic == nir_intrinsic_store_shared ? 1 : 0;
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *off = nir_iadd_imm(b, intr->src[src].ssa,
                                  TVK_SHARED_BASE + nir_intrinsic_base(intr));
      nir_src_rewrite(&intr->src[src], off);
      nir_intrinsic_set_base(intr, 0);
      return true;
   }
   default:
      return false;
   }
}

static void
tvk_shared_type_info(const struct glsl_type *type, unsigned *size, unsigned *align)
{
   glsl_get_natural_size_align_bytes(type, size, align);
}

static void
tvk_lower_nir(nir_shader *nir, const struct tvk_slot_map *map)
{
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_descriptors_instr,
            nir_metadata_control_flow, (void *)map);

   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
            nir_address_format_32bit_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo | nir_var_mem_ssbo,
            nir_address_format_32bit_index_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
            nir_address_format_64bit_global);

   if (nir->info.stage == MESA_SHADER_COMPUTE) {
      if (!nir->info.shared_memory_explicit_layout)
         NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared,
                  tvk_shared_type_info);
      NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared,
               nir_address_format_32bit_offset);
   }

   NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_push_shared_instr,
            nir_metadata_control_flow, NULL);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_global_id_instr,
            nir_metadata_control_flow, NULL);

   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_variables,
            nir_var_shader_temp | nir_var_function_temp | nir_var_mem_shared |
            nir_var_mem_ubo | nir_var_mem_ssbo | nir_var_mem_push_const, NULL);

   /* el compilador nv50 cuenta las ranuras g[] con num_ssbos */
   nir->info.num_ssbos = TVK_MAX_SSBOS;
}

/* ---- Objeto vk_shader ---- */

static void
tvk_shader_destroy(struct vk_device *vk_dev, struct vk_shader *vk_shader,
                   const VkAllocationCallbacks *pAllocator)
{
   struct tvk_shader *sh = container_of(vk_shader, struct tvk_shader, vk);
   free(sh->code);
   vk_shader_free(vk_dev, pAllocator, &sh->vk);
}

static bool
tvk_shader_serialize(struct vk_device *vk_dev, const struct vk_shader *vk_shader,
                     struct blob *blob)
{
   /* El código lleva saltos absolutos ya recolocados: no se guarda en caché (aún) */
   return false;
}

static const struct vk_shader_ops tvk_shader_ops = {
   .destroy = tvk_shader_destroy,
   .serialize = tvk_shader_serialize,
};

static VkResult
tvk_deserialize(struct vk_device *vk_dev, struct blob_reader *blob, uint32_t binary_version,
                const VkAllocationCallbacks *pAllocator, struct vk_shader **shader_out)
{
   return vk_error(vk_dev, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
}

/* Sube el código al segmento FP (por la BAR) */
static VkResult
tvk_upload_code(struct tvk_device *dev, struct tvk_shader *sh)
{
   uint32_t size = align(sh->code_size, 0x40);

   simple_mtx_lock(&dev->code_lock);
   if (dev->code_fp_used + size > (1u << TVK_CODE_SEG_LOG2)) {
      simple_mtx_unlock(&dev->code_lock);
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY, "sin sitio para el código de shaders");
   }
   sh->code_base = dev->code_fp_used;
   dev->code_fp_used += size;
   simple_mtx_unlock(&dev->code_lock);

   char *dst = (char *)dev->code.map + (TVK_CODE_SEG_FP << TVK_CODE_SEG_LOG2) + sh->code_base;
   memcpy(dst, sh->code, sh->code_size);
   __sync_synchronize();
   return VK_SUCCESS;
}

static VkResult
tvk_compile_shader(struct tvk_device *dev, struct vk_shader_compile_info *info,
                   const VkAllocationCallbacks *pAllocator, struct vk_shader **out)
{
   struct tvk_physical_device *pdev = tvk_device_physical(dev);
   nir_shader *nir = info->nir;

   if (nir->info.stage != MESA_SHADER_COMPUTE) {
      ralloc_free(nir);
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT, "de momento solo shaders de cálculo");
   }

   struct tvk_shader *sh = vk_shader_zalloc(&dev->vk, &tvk_shader_ops, nir->info.stage,
                                            pAllocator, sizeof(*sh));
   if (!sh) {
      ralloc_free(nir);
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   struct tvk_slot_map map;
   tvk_build_slots(sh, &map, info->set_layout_count, info->set_layouts);
   tvk_lower_nir(nir, &map);

   sh->block[0] = nir->info.workgroup_size[0];
   sh->block[1] = nir->info.workgroup_size[1];
   sh->block[2] = nir->info.workgroup_size[2];

   struct nv50_ir_prog_info pi = {0};
   struct nv50_ir_prog_info_out po = {0};
   pi.type = nir->info.stage;
   pi.target = pdev->chipset;
   pi.bin.nir = nir;
   pi.bin.smemSize = nir->info.shared_size + TVK_SHARED_BASE;
   pi.optLevel = 3;
   pi.dbgFlags = (getenv("TVK_DEBUG_SHADER") ? NV50_IR_DEBUG_BASIC : 0);
   pi.io.auxCBSlot = 15;
   pi.io.bufInfoBase = TVK_CB_AUX_BUF_INFO(0);
   pi.io.membarOffset = TVK_CB_AUX_MEMBAR_OFFSET;
   pi.io.gmemMembar = 15;
   pi.io.msInfoCBSlot = 15;
   pi.io.genUserClip = -1;
   pi.prop.cp.inputOffset = 0x14;

   if (getenv("TVK_DEBUG_SHADER"))
      nir_print_shader(nir, stderr);

   int ret = nv50_ir_generate_code(&pi, &po);
   ralloc_free(nir);
   if (ret) {
      vk_shader_free(&dev->vk, pAllocator, &sh->vk);
      return vk_errorf(dev, VK_ERROR_UNKNOWN, "el compilador nv50 falló (%d)", ret);
   }

   sh->code = po.bin.code;
   sh->code_size = po.bin.codeSize;
   sh->max_gpr = MAX2(4, (po.bin.maxGPR >> 1) + 1);
   sh->tls_space = po.bin.tlsSpace;
   sh->smem_size = po.bin.smemSize;
   sh->num_barriers = po.numBarriers;
   sh->vk.scratch_size = po.bin.tlsSpace;

   if (sh->tls_space > dev->tls_bytes) {
      free(po.bin.relocData);
      tvk_shader_destroy(&dev->vk, &sh->vk, pAllocator);
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "el shader necesita %u bytes de memoria local por hilo", sh->tls_space);
   }

   VkResult result = tvk_upload_code(dev, sh);
   if (result == VK_SUCCESS && po.bin.relocData) {
      /* saltos absolutos: se recolocan a la posición final y se vuelve a copiar */
      nv50_ir_relocate_code(po.bin.relocData, sh->code, sh->code_base, 0, 0);
      char *dst = (char *)dev->code.map + (TVK_CODE_SEG_FP << TVK_CODE_SEG_LOG2) + sh->code_base;
      memcpy(dst, sh->code, sh->code_size);
      __sync_synchronize();
   }
   free(po.bin.relocData);
   free(po.bin.fixupData);
   if (result != VK_SUCCESS) {
      tvk_shader_destroy(&dev->vk, &sh->vk, pAllocator);
      return result;
   }

   if (getenv("TVK_DEBUG_SHADER"))
      fprintf(stderr, "tesla: shader de cálculo %u bytes en 0x%x, %u GPR, %u B compartida, "
              "%u B local, ssbo %u, ubo %u\n", sh->code_size, sh->code_base, sh->max_gpr,
              sh->smem_size, sh->tls_space, sh->ssbo_count, sh->ubo_count);

   *out = &sh->vk;
   return VK_SUCCESS;
}

static VkResult
tvk_compile_shaders(struct vk_device *vk_dev, uint32_t shader_count,
                    struct vk_shader_compile_info *infos,
                    const struct vk_graphics_pipeline_state *state,
                    const struct vk_features *enabled_features,
                    const VkAllocationCallbacks *pAllocator,
                    struct vk_shader **shaders_out)
{
   struct tvk_device *dev = container_of(vk_dev, struct tvk_device, vk);
   VkResult result = VK_SUCCESS;

   for (uint32_t i = 0; i < shader_count; i++) {
      if (result == VK_SUCCESS)
         result = tvk_compile_shader(dev, &infos[i], pAllocator, &shaders_out[i]);
      else
         ralloc_free(infos[i].nir);
      if (result != VK_SUCCESS)
         shaders_out[i] = NULL;
   }
   if (result != VK_SUCCESS) {
      for (uint32_t i = 0; i < shader_count; i++) {
         if (shaders_out[i]) {
            vk_shader_destroy(vk_dev, shaders_out[i], pAllocator);
            shaders_out[i] = NULL;
         }
      }
   }
   return result;
}

static void
tvk_cmd_bind_shaders(struct vk_command_buffer *vk_cmd, uint32_t stage_count,
                     const mesa_shader_stage *stages, struct vk_shader ** const shaders)
{
   struct tvk_cmd_buffer *cmd = container_of(vk_cmd, struct tvk_cmd_buffer, vk);
   for (uint32_t i = 0; i < stage_count; i++) {
      if (stages[i] == MESA_SHADER_COMPUTE)
         cmd->cs.shader = shaders[i] ? container_of(shaders[i], struct tvk_shader, vk) : NULL;
   }
}

const struct vk_device_shader_ops tvk_device_shader_ops = {
   .get_nir_options = tvk_get_nir_options,
   .get_spirv_options = tvk_get_spirv_options,
   .preprocess_nir = tvk_preprocess_nir,
   .hash_state = tvk_hash_state,
   .compile = tvk_compile_shaders,
   .deserialize = tvk_deserialize,
   .cmd_bind_shaders = tvk_cmd_bind_shaders,
};
