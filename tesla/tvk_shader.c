/*
 * Shaders: SPIR-V → NIR (runtime de Mesa) → código máquina de Tesla con el compilador codegen de nouveau
 * (nv50_ir, el mismo que usa el driver OpenGL nv50). Cálculo, vértices y fragmentos.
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
#include "compiler/nir/nir_control_flow.h"
#include "compiler/spirv/nir_spirv.h"
#include "c11/threads.h"
#include "codegen/nv50_ir_driver.h"
#include "nv50/nv50_3d.xml.h"
#include "pipe/p_shader_tokens.h"
#include "tgsi/tgsi_from_mesa.h"
#include "compiler/nir/nir_xfb_info.h"
#include "util/blob.h"
#include "util/format/u_format.h"
#include "util/log.h"
#include "util/mesa-blake3.h"
#include "util/u_atomic.h"
#include "util/u_math.h"
#include "vk_alloc.h"
#include "vk_nir.h"
#include "vk_pipeline.h"
#include "vk_graphics_state.h"

static struct nir_shader_compiler_options tvk_nir_opts[MESA_SHADER_STAGES];
static int tvk_opts_chipset;

static void
tvk_init_nir_options(void)
{
   for (unsigned st = 0; st < MESA_SHADER_STAGES; st++) {
      tvk_nir_opts[st] = *nv50_ir_nir_shader_compiler_options(tvk_opts_chipset, st);
      tvk_nir_opts[st].lower_int64_options = ~0;
      /* el MUL alto que expande el codegen de nv50 (con multiplicaciones de 16 bits) pierde acarreos: umul_high e
       * imul_high los baja nir_lower_alu (los usan la multiplicación de 64 bits y umulExtended/imulExtended) */
      tvk_nir_opts[st].lower_mul_high = true;
      /* las E/S indirectas de arrays compactos (gl_ClipDistance[i] en un bucle) el codegen las cuenta en ranuras vec4
       * y no en componentes: sin esto nir_lower_indirect_derefs_to_if_else_trees se las salta */
      tvk_nir_opts[st].support_indirect_inputs = 0;
      tvk_nir_opts[st].support_indirect_outputs = 0;
      /* (la negación entera suelta de nv50 es un CVT que satura: −INT_MIN da INT_MAX. No tiene arreglo aquí:
       * el codegen no conoce isub y su nir_opt_algebraic vuelve a crear ineg, p. ej. de x · −1) */
   }
}

static const struct nir_shader_compiler_options *
tvk_get_nir_options(struct vk_physical_device *vk_pdev, mesa_shader_stage stage,
                    const struct vk_pipeline_robustness_state *rs)
{
   struct tvk_physical_device *pdev = container_of(vk_pdev, struct tvk_physical_device, vk);
   /* las del codegen, pero con todo lo de 64 bits bajado a 32 (shaderInt64: tvk_lower_nir llama a
    * nir_lower_int64; el codegen no lo hace, en OpenGL lo hacía el frontend). Todos los Tesla dan las mismas. */
   static once_flag once = ONCE_FLAG_INIT;
   tvk_opts_chipset = pdev->chipset;
   call_once(&once, tvk_init_nir_options);
   return &tvk_nir_opts[stage];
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

/* Invocaciones del GS: el hardware no las tiene. El cuerpo va en un bucle de N vueltas (gl_InvocationID = vuelta)
 * con un EndPrimitive al final de cada una; así se conserva el orden (primitiva, invocación). */
static bool
tvk_lower_gs_invocations(nir_shader *nir)
{
   const unsigned n = nir->info.gs.invocations;
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   if (n <= 1) {
      /* una sola invocación: gl_InvocationID = 0 (el codegen no tiene registro para leerlo) */
      bool progress = false;
      nir_foreach_block(block, impl) {
         nir_foreach_instr_safe(instr, block) {
            if (instr->type != nir_instr_type_intrinsic ||
                nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_invocation_id)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            nir_builder b = nir_builder_at(nir_before_instr(instr));
            nir_def_replace(&intr->def, nir_imm_zero(&b, 1, intr->def.bit_size));
            progress = true;
         }
      }
      return nir_progress(progress, impl, nir_metadata_control_flow);
   }
   nir_variable *iv = nir_local_variable_create(impl, glsl_uint_type(), "invocacion");

   /* gl_InvocationID → la variable del bucle */
   nir_builder b = nir_builder_create(impl);
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic != nir_intrinsic_load_invocation_id)
            continue;
         b.cursor = nir_before_instr(instr);
         nir_def_replace(&intr->def, nir_load_var(&b, iv));
      }
   }

   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));
   b.cursor = nir_before_impl(impl);
   nir_store_var(&b, iv, nir_imm_int(&b, 0), 1);
   nir_loop *loop = nir_push_loop(&b);
   {
      nir_def *i = nir_load_var(&b, iv);
      nir_break_if(&b, nir_uge_imm(&b, i, n));
      nir_cf_reinsert(&body, b.cursor);
      b.cursor = nir_after_cf_list(&loop->body);
      nir_end_primitive(&b, .stream_id = 0);
      nir_store_var(&b, iv, nir_iadd_imm(&b, nir_load_var(&b, iv), 1), 1);
   }
   nir_pop_loop(&b, loop);
   nir_progress(true, impl, nir_metadata_none);

   if (nir->info.gs.vertices_out * n > 1024)
      mesa_logw("tesla: GS con %u invocaciones de %u vértices: pasa de los 1024 del hardware",
                n, nir->info.gs.vertices_out);
   nir->info.gs.vertices_out = MIN2(nir->info.gs.vertices_out * n, 1024);
   nir->info.gs.invocations = 1;
   BITSET_CLEAR(nir->info.system_values_read, SYSTEM_VALUE_INVOCATION_ID);
   return true;
}

static bool tvk_lower_subgroup_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data);

/* Los fetch de nir_lower_input_attachments llevan capa (is_array): se quita */
static bool
tvk_ia_sin_capa_instr(nir_builder *b, nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   nir_deref_instr *d = nir_get_tex_deref(tex, nir_tex_src_texture_deref);
   if (!d || !tex->is_array)
      return false;
   nir_variable *var = nir_deref_instr_get_variable(d);
   if (!var)
      return false;
   const enum glsl_sampler_dim dim = glsl_get_sampler_dim(glsl_without_array(var->type));
   if (dim != GLSL_SAMPLER_DIM_SUBPASS && dim != GLSL_SAMPLER_DIM_SUBPASS_MS)
      return false;
   const int c = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   b->cursor = nir_before_instr(instr);
   nir_src_rewrite(&tex->src[c].src, nir_trim_vector(b, tex->src[c].src.ssa, 2));
   tex->is_array = false;
   tex->coord_components = 2;
   return true;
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
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_subgroup_instr, nir_metadata_control_flow, NULL);
   if (nir->info.stage == MESA_SHADER_GEOMETRY)
      NIR_PASS(_, nir, tvk_lower_gs_invocations);

   /* input attachments: subpassLoad → texelFetch en la posición del fragmento, con la unidad de textura de su vista
    * (se reparten como las imágenes muestreadas). Sin multiview la capa es siempre 0: el fetch va sin capa, porque
    * la vista 2D tiene una TIC TWO_D. Antes de pasar gl_FragCoord a entrada: el codegen no sabe load_frag_coord */
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      bool ia = false;
      const nir_input_attachment_options ia_opts = { 0 };
      NIR_PASS(ia, nir, nir_lower_input_attachments, &ia_opts);
      if (ia)
      {
         NIR_PASS(_, nir, nir_shader_instructions_pass, tvk_ia_sin_capa_instr, nir_metadata_control_flow, NULL);
         NIR_PASS(_, nir, nir_opt_dce);   /* (la carga de gl_Layer que queda sin usar) */
      }
   }

   /* gl_FragCoord, gl_PointCoord, gl_PrimitiveID y gl_Layer: el compilador nv50 los quiere como entradas
    * (POSITION, PCOORD, PRIMID, LAYER); como valor del sistema lee gl_PrimitiveID donde está en el GS */
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      const nir_lower_sysvals_to_varyings_options sv = { .frag_coord = true, .point_coord = true,
                                                         .primitive_id = true, .layer_id = true };
      NIR_PASS(_, nir, nir_lower_sysvals_to_varyings, &sv);
   }

   /* Un shader de vértices puede leer lo que ya escribió (vkcube lee gl_Position): el compilador
    * no sabe leer salidas, así que van a temporales y se escriben al final */
   if (nir->info.stage == MESA_SHADER_VERTEX || nir->info.stage == MESA_SHADER_GEOMETRY) {
      NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries, nir_shader_get_entrypoint(nir),
               nir_var_shader_out);
      NIR_PASS(_, nir, nir_lower_global_vars_to_local);
      NIR_PASS(_, nir, nir_lower_var_copies);
      NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   }

   /* entradas y salidas con índice dinámico (arrays recorridos en un bucle): el codegen no sabe leerlas (los
    * atributos o varyings indirectos salían mal), así que se pasan a una cadena de accesos directos */
   /* (en el fragment shader las entradas, después de emular interpolateAt*: tvk_lower_nir) */
   if (nir->info.stage != MESA_SHADER_COMPUTE)
      NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees,
               nir->info.stage == MESA_SHADER_FRAGMENT ? nir_var_shader_out : nir_var_shader_in | nir_var_shader_out,
               UINT32_MAX);
}

/* Lo que influye en la compilación además del SPIR-V: el sombreado por muestra del fragment shader */
static float
tvk_min_sample_shading(const struct vk_graphics_pipeline_state *state)
{
   return state && state->ms && state->ms->sample_shading_enable ? MAX2(state->ms->min_sample_shading, 1e-6f)
                                                                  : 0.0f;
}

static void
tvk_hash_state(struct vk_physical_device *vk_pdev, const struct vk_graphics_pipeline_state *state,
               const struct vk_features *enabled_features, VkShaderStageFlags stages,
               blake3_hash blake3_out)
{
   struct mesa_blake3 h;
   _mesa_blake3_init(&h);
   _mesa_blake3_update(&h, &stages, sizeof(stages));
   const bool nulos = enabled_features->nullDescriptor;   /* acota siempre los SSBO y las imágenes */
   _mesa_blake3_update(&h, &nulos, sizeof(nulos));
   if (stages & VK_SHADER_STAGE_FRAGMENT_BIT) {
      const float m = tvk_min_sample_shading(state);
      _mesa_blake3_update(&h, &m, sizeof(m));
   }
   _mesa_blake3_final(&h, blake3_out);
}

/* ---- Descriptores → ranuras ---- */

struct tvk_slot_map {
   /* base de ranura por (conjunto, enlace); -1 si no es un buffer */
   int16_t base[TVK_MAX_SETS][64];
   /* unidad de textura (TIC) y de sampler (TSC) por (conjunto, enlace); -1 si no tiene */
   int16_t tex[TVK_MAX_SETS][64];
   int16_t smp[TVK_MAX_SETS][64];
   int16_t img[TVK_MAX_SETS][64];   /* almacenamiento: en cálculo índice en sh->img, en gráficos unidad TIC */
   int32_t off[TVK_MAX_SETS][64];   /* bloques inline: desplazamiento en el UBO del conjunto (-1 si no) */
   int16_t global;                  /* memoria global: ranura g[] (cálculo) o unidad de textura (gráficos); -1 */
   struct tvk_shader *sh;   /* para añadir unidades de textureGather de otro componente */
   /* los índices [64] son compactos: el k-ésimo enlace que existe en el conjunto (los números de enlace pueden ser
    * cualquiera, el CTS usa 0x7ffe y 0xfffe); bnum da su número */
   uint32_t bnum[TVK_MAX_SETS][64];
   uint8_t nb[TVK_MAX_SETS];
};

/* Índice compacto del enlace (set, binding) en el mapa, o -1 */
static int
tvk_map_idx(const struct tvk_slot_map *map, uint32_t set, uint32_t binding)
{
   if (set >= TVK_MAX_SETS)
      return -1;
   for (unsigned k = 0; k < map->nb[set]; k++)
      if (map->bnum[set][k] == binding)
         return k;
   return -1;
}

static void
tvk_build_slots(struct tvk_shader *sh, struct tvk_slot_map *map,
                uint32_t set_count, struct vk_descriptor_set_layout * const *set_layouts, bool global)
{
   memset(map, 0xff, sizeof(*map));
   memset(map->nb, 0, sizeof(map->nb));
   memset(sh->ssbo_unit, 0xff, sizeof(sh->ssbo_unit));
   for (uint32_t s = 0; s < MIN2(set_count, TVK_MAX_SETS); s++) {
      if (!set_layouts[s])
         continue;
      struct tvk_descriptor_set_layout *l = tvk_set_layout(set_layouts[s]);
      for (uint32_t bn = 0; bn < l->binding_count && map->nb[s] < 64; bn++) {
         const struct tvk_descriptor_set_binding *bd = &l->binding[bn];
         /* los huecos entre números de enlace no existen (count 0; los bloques inline también tienen 0) */
         if (!bd->count && bd->type != VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK)
            continue;
         const uint32_t b = map->nb[s]++;
         map->bnum[s][b] = bn;
         bool dyn = bd->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC ||
                    bd->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
         bool ssbo = bd->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                     bd->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
         bool ubo = bd->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                    bd->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
         bool has_tex = bd->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                        bd->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                        bd->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT ||
                        bd->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
         bool has_smp = bd->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                        bd->type == VK_DESCRIPTOR_TYPE_SAMPLER;
         if (has_tex) {
            map->tex[s][b] = sh->tex_count;
            for (uint32_t i = 0; i < bd->count && sh->tex_count < TVK_MAX_TEXTURES; i++)
               sh->tex[sh->tex_count++] = (struct tvk_slot) { .set = s, .desc_index = bd->desc_index + i };
         }
         if (has_smp) {
            map->smp[s][b] = sh->smp_count;
            for (uint32_t i = 0; i < bd->count && sh->smp_count < TVK_MAX_TEXTURES; i++)
               sh->smp[sh->smp_count++] = (struct tvk_slot) { .set = s, .desc_index = bd->desc_index + i };
         }
         if (has_tex || has_smp)
            continue;
         if (bd->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
             bd->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
            const bool cs = sh->vk.stage == MESA_SHADER_COMPUTE;
            uint8_t *count = cs ? &sh->img_count : &sh->tex_count;
            struct tvk_slot *slots = cs ? sh->img : sh->tex;
            const uint32_t max = cs ? TVK_MAX_IMAGES : TVK_MAX_TEXTURES;
            map->img[s][b] = *count;
            for (uint32_t i = 0; i < bd->count && *count < max; i++)
               slots[(*count)++] = (struct tvk_slot) { .set = s, .desc_index = bd->desc_index + i };
            continue;
         }
         if (bd->type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
            /* todos los bloques del conjunto comparten un UBO: la ranura se crea con el primero */
            int slot = -1;
            for (uint32_t b2 = 0; b2 < b; b2++)
               if (l->binding[map->bnum[s][b2]].type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK &&
                   map->base[s][b2] >= 0)
                  slot = map->base[s][b2];
            if (slot < 0 && sh->ubo_count < TVK_MAX_UBOS) {
               slot = sh->ubo_count + 1;
               sh->ubo[sh->ubo_count++] = (struct tvk_slot) { .set = s, .desc_index = l->inline_desc };
            }
            map->base[s][b] = slot;
            map->off[s][b] = bd->inline_off;
            continue;
         }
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
            /* en los gráficos un SSBO se lee como textura de buffer: también una unidad de textura */
            if (ssbo && sh->vk.stage != MESA_SHADER_COMPUTE && sh->tex_count < TVK_MAX_TEXTURES) {
               struct tvk_slot t = slots[*count - 1];
               t.ssbo = 1;
               sh->ssbo_unit[*count - 1] = sh->tex_count;
               sh->tex[sh->tex_count++] = t;
            }
         }
      }
   }
   /* direcciones de buffer: una ranura más, después de las de los conjuntos (en cálculo antes de las imágenes, que
    * van tras los SSBO) */
   if (global) {
      if (sh->vk.stage == MESA_SHADER_COMPUTE && sh->ssbo_count < TVK_MAX_SSBOS) {
         map->global = sh->ssbo_count;
         sh->ssbo[sh->ssbo_count++] = (struct tvk_slot) { .global = 1 };
      } else if (sh->vk.stage != MESA_SHADER_COMPUTE && sh->tex_count < TVK_MAX_TEXTURES) {
         map->global = sh->tex_count;
         sh->tex[sh->tex_count++] = (struct tvk_slot) { .global = 1 };
      }
   }
}

/* ¿Usa el shader direcciones de buffer (PhysicalStorageBuffer)? */
static bool
tvk_usa_global(nir_shader *nir)
{
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_deref &&
                nir_deref_mode_may_be(nir_instr_as_deref(instr), nir_var_mem_global))
               return true;
            if (instr->type == nir_instr_type_intrinsic) {
               switch (nir_instr_as_intrinsic(instr)->intrinsic) {
               case nir_intrinsic_load_global:
               case nir_intrinsic_load_global_constant:
               case nir_intrinsic_store_global:
               case nir_intrinsic_global_atomic:
               case nir_intrinsic_global_atomic_swap:
                  return true;
               default:
                  break;
               }
            }
         }
      }
   }
   return false;
}

/* Palabra de 32 bits en la dirección a (alineada a 4) con la textura RGBA32UI de la memoria global */
static nir_def *
tvk_global_palabra(nir_builder *b, unsigned unit, nir_def *a)
{
   nir_tex_instr *tex = nir_tex_instr_create(b->shader, 1);
   tex->op = nir_texop_txf;
   tex->sampler_dim = GLSL_SAMPLER_DIM_BUF;
   tex->dest_type = nir_type_uint32;
   tex->coord_components = 1;
   tex->texture_index = unit;
   tex->sampler_index = 0;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_ushr_imm(b, a, 4));
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(b, &tex->instr);
   return nir_vector_extract(b, &tex->def, nir_iand_imm(b, nir_ushr_imm(b, a, 2), 3));
}

/* Memoria global (bufferDeviceAddress). En cálculo, accesos a la ranura g[] que cubre los 4 GiB bajos con los 32
 * bits bajos de la dirección; en gráficos (sin memoria global ni escrituras) lecturas de la textura de [0, 2 GiB). */
static bool
tvk_lower_global_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct tvk_slot_map *map = data;
   const bool cs = b->shader->info.stage == MESA_SHADER_COMPUTE;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *r = NULL;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_global:
   case nir_intrinsic_load_global_constant: {
      nir_def *a = nir_unpack_64_2x32_split_x(b, intr->src[0].ssa);
      const unsigned nc = intr->def.num_components, bs = intr->def.bit_size;
      if (cs) {
         r = nir_load_ssbo(b, nc, bs, nir_imm_int(b, map->global), a,
                           .access = nir_intrinsic_access(intr), .align_mul = nir_intrinsic_align_mul(intr),
                           .align_offset = nir_intrinsic_align_offset(intr));
         break;
      }
      nir_def *comp[NIR_MAX_VEC_COMPONENTS];
      for (unsigned c = 0; c < nc; c++) {
         nir_def *ac = nir_iadd_imm(b, a, c * bs / 8);
         if (bs == 64) {
            comp[c] = nir_pack_64_2x32_split(b, tvk_global_palabra(b, map->global, ac),
                                             tvk_global_palabra(b, map->global, nir_iadd_imm(b, ac, 4)));
         } else if (bs == 32) {
            comp[c] = tvk_global_palabra(b, map->global, ac);
         } else {
            nir_def *w = tvk_global_palabra(b, map->global, nir_iand_imm(b, ac, ~3u));
            nir_def *v = nir_ubitfield_extract(b, w, nir_imul_imm(b, nir_iand_imm(b, ac, 3), 8),
                                               nir_imm_int(b, bs));
            comp[c] = nir_u2uN(b, v, bs);
         }
      }
      r = nir_vec(b, comp, nc);
      break;
   }
   case nir_intrinsic_store_global: {
      if (!cs) {
         mesa_logw_once("tesla: escritura en memoria global desde un shader gráfico (no se puede)");
         break;
      }
      nir_def *a = nir_unpack_64_2x32_split_x(b, intr->src[1].ssa);
      nir_store_ssbo(b, intr->src[0].ssa, nir_imm_int(b, map->global), a,
                     .write_mask = nir_intrinsic_write_mask(intr), .access = nir_intrinsic_access(intr),
                     .align_mul = nir_intrinsic_align_mul(intr), .align_offset = nir_intrinsic_align_offset(intr));
      break;
   }
   case nir_intrinsic_global_atomic:
   case nir_intrinsic_global_atomic_swap: {
      const bool swap = intr->intrinsic == nir_intrinsic_global_atomic_swap;
      if (!cs) {
         mesa_logw_once("tesla: atómico en memoria global desde un shader gráfico (no se puede)");
         r = nir_imm_zero(b, 1, intr->def.bit_size);
         break;
      }
      nir_def *a = nir_unpack_64_2x32_split_x(b, intr->src[0].ssa);
      if (swap)
         r = nir_ssbo_atomic_swap(b, intr->def.bit_size, nir_imm_int(b, map->global), a, intr->src[1].ssa,
                                  intr->src[2].ssa, .atomic_op = nir_intrinsic_atomic_op(intr));
      else
         r = nir_ssbo_atomic(b, intr->def.bit_size, nir_imm_int(b, map->global), a, intr->src[1].ssa,
                             .atomic_op = nir_intrinsic_atomic_op(intr));
      break;
   }
   default:
      return false;
   }
   if (r)
      nir_def_rewrite_uses(&intr->def, r);
   nir_instr_remove(&intr->instr);
   return true;
}

static bool
tvk_lower_descriptors_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct tvk_slot_map *map = data;

   switch (intr->intrinsic) {
   case nir_intrinsic_vulkan_resource_index: {
      uint32_t set = nir_intrinsic_desc_set(intr);
      uint32_t binding = nir_intrinsic_binding(intr);
      const int k = tvk_map_idx(map, set, binding);
      int base = k >= 0 ? map->base[set][k] : -1;
      int off = k >= 0 ? map->off[set][k] : -1;
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *idx = nir_iadd_imm(b, intr->src[0].ssa, base < 0 ? 0 : base);
      nir_def *res = nir_vec2(b, idx, nir_imm_int(b, off < 0 ? 0 : off));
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

/* Índices dinámicos en arrays de descriptores (shader*ArrayDynamicIndexing): el hardware lleva la unidad de
 * textura, la ranura c[] y la g[] en la instrucción, así que se elige al ejecutar con una cadena de if (un
 * índice fuera del array da el último elemento: el resultado no está definido en Vulkan). emite(b, i, data)
 * genera el acceso al elemento i y devuelve su resultado (NULL si no tiene). */
typedef nir_def *(*tvk_emite_fn)(nir_builder *b, unsigned i, void *data);

static nir_def *
tvk_cadena(nir_builder *b, nir_def *idx, unsigned i, unsigned n, tvk_emite_fn emite, void *data)
{
   if (i + 1 >= n)
      return emite(b, i, data);
   nir_push_if(b, nir_ieq_imm(b, idx, i));
   nir_def *a = emite(b, i, data);
   nir_push_else(b, NULL);
   nir_def *e = tvk_cadena(b, idx, i + 1, n, emite, data);
   nir_pop_if(b, NULL);
   return a ? nir_if_phi(b, a, e) : NULL;
}

/* Un deref de imagen o sampler: unidad del elemento 0, índice dinámico (NULL si es constante) y longitud */
struct tvk_deref_unit {
   unsigned unit;
   nir_def *dyn;
   unsigned len;
};

static struct tvk_deref_unit
tvk_deref_unit(const struct tvk_slot_map *map, nir_src src, const int16_t units[TVK_MAX_SETS][64], unsigned max)
{
   nir_deref_instr *deref = nir_src_as_deref(src);
   struct tvk_deref_unit r = { 0, NULL, 1 };
   uint32_t elem = 0;
   if (deref->deref_type == nir_deref_type_array) {
      if (nir_src_is_const(deref->arr.index))
         elem = nir_src_as_uint(deref->arr.index);
      else
         r.dyn = deref->arr.index.ssa;
      deref = nir_deref_instr_parent(deref);
   }
   nir_variable *var = nir_deref_instr_get_variable(deref);
   uint32_t set = var->data.descriptor_set, binding = var->data.binding;
   const int k = tvk_map_idx(map, set, binding);
   int unit = k >= 0 ? units[set][k] : -1;
   r.unit = unit < 0 ? 0 : unit + elem;
   if (r.dyn) {
      unsigned len = glsl_type_is_array(var->type) ? glsl_get_length(var->type) : 0;
      r.len = MAX2(1, MIN2(len ? len : max, max > r.unit ? max - r.unit : 1));
   }
   return r;
}

/* Texturas: la deref de la variable → unidad de textura (TIC) y de sampler (TSC), las mismas */
/* gather de verde, azul o alfa: otra unidad con la misma imagen y una TIC con ese componente en X */
static void
tvk_tex_gather_comp(struct tvk_shader *sh, nir_tex_instr *tex)
{
   if (tex->op != nir_texop_tg4 || !tex->component || tex->is_shadow)
      return;
   struct tvk_slot slot = sh->tex[tex->texture_index];
   slot.comp = tex->component;
   unsigned u;
   for (u = 0; u < sh->tex_count; u++)
      if (!sh->tex[u].global && sh->tex[u].set == slot.set && sh->tex[u].desc_index == slot.desc_index &&
          sh->tex[u].comp == slot.comp)
         break;
   if (u == sh->tex_count && sh->tex_count < TVK_MAX_TEXTURES)
      sh->tex[sh->tex_count++] = slot;
   if (u < sh->tex_count) {
      tex->texture_index = u;
      /* y su propia unidad de sampler: el borde va en la TSC y para el gather tiene que llevar ese componente en X
       * (tvk_borde_gather), distinto del de los accesos normales con el mismo sampler */
      if (tex->sampler_index < sh->smp_count) {
         struct tvk_slot s2 = sh->smp[tex->sampler_index];
         s2.comp = tex->component;
         unsigned v;
         for (v = 0; v < sh->smp_count; v++)
            if (sh->smp[v].set == s2.set && sh->smp[v].desc_index == s2.desc_index && sh->smp[v].comp == s2.comp)
               break;
         if (v == sh->smp_count && sh->smp_count < TVK_MAX_TEXTURES)
            sh->smp[sh->smp_count++] = s2;
         if (v < sh->smp_count)
            tex->sampler_index = v;
      }
      tex->component = 0;
   }
}

struct tvk_tex_dyn {
   nir_tex_instr *tex;
   struct tvk_shader *sh;
   struct tvk_deref_unit t, s;
   unsigned ti;            /* elemento de textura ya elegido (cadena de sampler anidada) */
};

static nir_def *tvk_tex_emite_s(nir_builder *b, unsigned i, void *data);

static nir_def *
tvk_tex_emite_final(nir_builder *b, struct tvk_tex_dyn *d, unsigned ti, unsigned si)
{
   nir_tex_instr *c = nir_instr_as_tex(nir_instr_clone(b->shader, &d->tex->instr));
   c->texture_index = d->t.unit + ti;
   c->sampler_index = d->s.unit + si;
   tvk_tex_gather_comp(d->sh, c);
   nir_builder_instr_insert(b, &c->instr);
   return &c->def;
}

static nir_def *
tvk_tex_emite_t(nir_builder *b, unsigned i, void *data)
{
   struct tvk_tex_dyn *d = data;
   if (d->s.dyn && d->s.dyn != d->t.dyn) {
      d->ti = i;
      return tvk_cadena(b, d->s.dyn, 0, d->s.len, tvk_tex_emite_s, d);
   }
   return tvk_tex_emite_final(b, d, i, d->s.dyn ? i : 0);
}

static nir_def *
tvk_tex_emite_s(nir_builder *b, unsigned i, void *data)
{
   struct tvk_tex_dyn *d = data;
   return tvk_tex_emite_final(b, d, d->ti, i);
}

/* textureGather con comparación: el hardware devuelve la profundidad sin comparar, así que se recoge sin comparación
 * y se compara en el shader (referencia OP texel) con la operación del sampler, que el driver deja en AUX al enlazar
 * (TVK_CB_AUX_CMP) */
static bool
tvk_lower_gather_cmp_instr(nir_builder *b, nir_instr *instr, void *data)
{
   struct tvk_shader *sh = data;
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   if (tex->op != nir_texop_tg4 || !tex->is_shadow)
      return false;
   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_comparator);
   if (ci < 0 || tex->sampler_index >= TVK_MAX_TEXTURES)
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *ref = tex->src[ci].src.ssa;
   nir_tex_instr_remove_src(tex, ci);
   tex->is_shadow = false;
   const unsigned stage = b->shader->info.stage == MESA_SHADER_VERTEX ? 0 :
                          b->shader->info.stage == MESA_SHADER_GEOMETRY ? 1 :
                          b->shader->info.stage == MESA_SHADER_COMPUTE ? 3 : 2;
   nir_def *op = nir_load_ubo(b, 1, 32, nir_imm_int(b, 15),
                              nir_imm_int(b, TVK_CB_AUX_CMP(stage, tex->sampler_index)),
                              .align_mul = 4, .align_offset = 0, .range_base = 0, .range = ~0);
   sh->gather_cmp |= 1u << tex->sampler_index;
   b->cursor = nir_after_instr(&tex->instr);
   nir_def *t = &tex->def;
   nir_def *r = nir_vec4(b, ref, ref, ref, ref);
   const struct { VkCompareOp op; nir_def *v; } casos[] = {
      { VK_COMPARE_OP_NEVER, nir_imm_false(b) },
      { VK_COMPARE_OP_LESS, nir_flt(b, r, t) },
      { VK_COMPARE_OP_EQUAL, nir_feq(b, r, t) },
      { VK_COMPARE_OP_LESS_OR_EQUAL, nir_fge(b, t, r) },
      { VK_COMPARE_OP_GREATER, nir_flt(b, t, r) },
      { VK_COMPARE_OP_NOT_EQUAL, nir_fneu(b, r, t) },
      { VK_COMPARE_OP_GREATER_OR_EQUAL, nir_fge(b, r, t) },
   };
   nir_def *res = nir_ine_imm(b, nir_imm_ivec4(b, 1, 1, 1, 1), 0);   /* ALWAYS */
   for (unsigned i = 0; i < ARRAY_SIZE(casos); i++) {
      nir_def *v = casos[i].v;
      if (v->num_components == 1)
         v = nir_vec4(b, v, v, v, v);
      res = nir_bcsel(b, nir_ieq_imm(b, op, casos[i].op), v, res);
   }
   nir_def *f = nir_b2f32(b, res);
   nir_def_rewrite_uses_after(&tex->def, f);
   return true;
}

static bool
tvk_lower_tex_instr(nir_builder *b, nir_instr *instr, void *data)
{
   const struct tvk_slot_map *map = data;
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);

   int idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   if (idx < 0)
      return false;
   struct tvk_tex_dyn d = { .tex = tex, .sh = map->sh };
   d.t = tvk_deref_unit(map, tex->src[idx].src, map->tex, map->sh->tex_count);
   nir_tex_instr_remove_src(tex, idx);
   d.s = (struct tvk_deref_unit) { 0, NULL, 1 };
   idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
   if (idx >= 0) {
      d.s = tvk_deref_unit(map, tex->src[idx].src, map->smp, map->sh->smp_count);
      nir_tex_instr_remove_src(tex, idx);
   }
   tex->texture_index = d.t.unit;
   tex->sampler_index = d.s.unit;
   if (!d.t.dyn && !d.s.dyn) {
      tvk_tex_gather_comp(map->sh, tex);
      /* con qué sampler se usa la unidad final (coordenadas no normalizadas y color de borde según la vista: se
       * eligen TIC y TSC al enlazar) */
      if (idx >= 0 && tex->texture_index < map->sh->tex_count) {
         uint8_t *par = &map->sh->tex[tex->texture_index].smp_par;
         const unsigned su = tex->sampler_index;
         *par = !*par || *par == su + 1 ? su + 1 : 0xff;
      }
      return true;
   }
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *r = d.t.dyn ? tvk_cadena(b, d.t.dyn, 0, d.t.len, tvk_tex_emite_t, &d)
                        : tvk_cadena(b, d.s.dyn, 0, d.s.len, tvk_tex_emite_s, &d);
   nir_def_rewrite_uses(&tex->def, r);
   nir_instr_remove(&tex->instr);
   return true;
}

/* imageLoad/imageStore sin formato en el shader (shaderStorage{Read,Write}WithoutFormat): el codegen necesita
 * el formato al compilar, así que se elige al ejecutar entre los formatos de almacenamiento del mismo tipo
 * (float, int o uint) con el enum pipe_format de la vista que el driver deja en el bloque de la superficie */
static nir_def *
tvk_image_sin_formato(nir_builder *b, nir_intrinsic_instr *intr, nir_def *fmt,
                      const enum pipe_format *f, unsigned n)
{
   const bool dest = nir_intrinsic_infos[intr->intrinsic].has_dest;
   if (!n)
      return dest ? nir_imm_zero(b, intr->def.num_components, intr->def.bit_size) : NULL;
   nir_push_if(b, nir_ieq_imm(b, fmt, f[0]));
   nir_intrinsic_instr *c = nir_instr_as_intrinsic(nir_instr_clone(b->shader, &intr->instr));
   nir_intrinsic_set_format(c, f[0]);
   nir_builder_instr_insert(b, &c->instr);
   nir_push_else(b, NULL);
   nir_def *e = tvk_image_sin_formato(b, intr, fmt, f + 1, n - 1);
   nir_pop_if(b, NULL);
   return dest ? nir_if_phi(b, &c->def, e) : NULL;
}

static nir_def *
tvk_lower_image_sin_formato(nir_builder *b, nir_intrinsic_instr *intr, unsigned g)
{
   if ((intr->intrinsic != nir_intrinsic_image_load && intr->intrinsic != nir_intrinsic_image_store) ||
       nir_intrinsic_format(intr) != PIPE_FORMAT_NONE)
      return nir_intrinsic_infos[intr->intrinsic].has_dest ? &intr->def : NULL;
   const nir_alu_type t = nir_alu_type_get_base_type(intr->intrinsic == nir_intrinsic_image_load
                                                        ? nir_intrinsic_dest_type(intr)
                                                        : nir_intrinsic_src_type(intr));
   enum pipe_format todos[64], f[64];
   const unsigned total = tvk_storage_pipe_formats(todos, ARRAY_SIZE(todos));
   unsigned n = 0;
   for (unsigned i = 0; i < total; i++) {
      const bool u = util_format_is_pure_uint(todos[i]), si = util_format_is_pure_sint(todos[i]);
      if (t == nir_type_uint ? u : t == nir_type_int ? si : !u && !si)
         f[n++] = todos[i];
   }
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *fmt = nir_load_ubo(b, 1, 32, nir_imm_int(b, 15),
                               nir_imm_int(b, TVK_CB_AUX_BUF_INFO(g) + TVK_SU_INFO_FORMAT),
                               .align_mul = 4, .align_offset = 0, .range_base = 0, .range = ~0);
   nir_def *r = tvk_image_sin_formato(b, intr, fmt, f, n);
   if (r)
      nir_def_rewrite_uses(&intr->def, r);
   nir_instr_remove(&intr->instr);
   return r;
}

/* Imágenes de almacenamiento. En cálculo, image_deref_* → image_* con el índice de la imagen (el codegen
 * le suma num_ssbos para la ranura g[]). En gráficos no hay memoria global: imageLoad → texelFetch e
 * imageSize → textureSize con la TIC de la vista; las escrituras y atómicos no se pueden (las features
 * fragmentStoresAndAtomics y vertexPipelineStoresAndAtomics están apagadas). */
/* imageLoad e imageSize de la unidad de textura unit en un shader gráfico */
static nir_def *
tvk_image_gfx(nir_builder *b, nir_intrinsic_instr *intr, unsigned unit)
{
   enum glsl_sampler_dim dim = nir_intrinsic_image_dim(intr);
   const bool cube = dim == GLSL_SAMPLER_DIM_CUBE;
   bool array = nir_intrinsic_image_array(intr);
   if (cube) {
      dim = GLSL_SAMPLER_DIM_2D;
      array = true;
   }
   const bool buf = dim == GLSL_SAMPLER_DIM_BUF;
   nir_def *res;

   switch (intr->intrinsic) {
   case nir_intrinsic_image_deref_load:
   case nir_intrinsic_image_deref_size: {
      const bool load = intr->intrinsic == nir_intrinsic_image_deref_load;
      const unsigned n = glsl_get_sampler_dim_coordinate_components(dim) + array;
      nir_tex_instr *tex = nir_tex_instr_create(b->shader, (load ? 1 : 0) + (buf ? 0 : 1));
      tex->op = load ? nir_texop_txf : nir_texop_txs;
      tex->sampler_dim = dim;
      tex->is_array = array;
      tex->dest_type = load ? nir_intrinsic_dest_type(intr) : nir_type_int32;
      tex->coord_components = load ? n : 0;
      tex->texture_index = unit;
      tex->sampler_index = 0;
      unsigned s = 0;
      if (load)
         tex->src[s++] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(b, intr->src[1].ssa, n));
      if (!buf)
         tex->src[s++] = nir_tex_src_for_ssa(nir_tex_src_lod, load ? intr->src[3].ssa : intr->src[1].ssa);
      nir_def_init(&tex->instr, &tex->def, load ? 4 : n, 32);
      nir_builder_instr_insert(b, &tex->instr);
      res = &tex->def;
      if (!load && cube && nir_intrinsic_image_array(intr))
         res = nir_vec3(b, nir_channel(b, res, 0), nir_channel(b, res, 1),
                        nir_udiv_imm(b, nir_channel(b, res, 2), 6));
      res = nir_pad_vector_imm_int(b, res, 0, MAX2(res->num_components, intr->def.num_components));
      res = nir_trim_vector(b, res, intr->def.num_components);
      break;
   }
   case nir_intrinsic_image_deref_samples:
      res = nir_imm_int(b, 1);
      break;
   default:
      mesa_logw_once("tesla: escritura o atómico de imagen en un shader gráfico (no se puede)");
      res = nir_intrinsic_infos[intr->intrinsic].has_dest ?
            nir_imm_zero(b, intr->def.num_components, intr->def.bit_size) : NULL;
      break;
   }
   return res;
}


struct tvk_img_dyn {
   nir_intrinsic_instr *intr;
   struct tvk_shader *sh;
   struct tvk_deref_unit u;
};

/* La capa de una superficie de cálculo empieza en la fila de bloques
 * z * STRIDE_Y más un posible desplazamiento horizontal. La parte entera
 * ya la añade nv50_ir. Sumar sólo el resto y el acarreo a la fila siguiente.
 * Las comprobaciones de robustez se han hecho con la coordenada original. */
static nir_def *
tvk_array_coords(nir_builder *b, nir_intrinsic_instr *intr, unsigned g)
{
   const enum glsl_sampler_dim dim = nir_intrinsic_image_dim(intr);
   if (!(dim == GLSL_SAMPLER_DIM_CUBE ||
         (dim == GLSL_SAMPLER_DIM_2D && nir_intrinsic_image_array(intr))) ||
       intr->intrinsic == nir_intrinsic_image_deref_size ||
       intr->intrinsic == nir_intrinsic_image_deref_samples)
      return NULL;

   nir_def *pos = intr->src[1].ssa;
   nir_def *info = nir_load_ubo(b, 3, 32, nir_imm_int(b, 15),
                                nir_imm_int(b, TVK_CB_AUX_BUF_INFO(g) + 9 * 4),
                                .align_mul = 4, .align_offset = 0, .range_base = 0, .range = ~0);
   nir_def *shift = nir_channel(b, info, 0);
   nir_def *pitch = nir_channel(b, info, 1);
   nir_def *step = nir_channel(b, info, 2);
   nir_push_if(b, nir_ine_imm(b, step, 0));
   nir_def *z = nir_channel(b, pos, 2);
   nir_def *x = nir_iadd(b, nir_channel(b, pos, 0), nir_imul(b, z, step));
   nir_def *carry = nir_udiv(b, x, pitch);
   nir_def *xy = nir_vec2(b, nir_isub(b, x, nir_imul(b, carry, pitch)),
                          nir_iadd(b, nir_channel(b, pos, 1), nir_ishl(b, carry, shift)));
   nir_push_else(b, NULL);
   nir_def *original = nir_trim_vector(b, pos, 2);
   nir_pop_if(b, NULL);
   nir_def *out = nir_if_phi(b, xy, original);
   return nir_vec4(b, nir_channel(b, out, 0), nir_channel(b, out, 1),
                   nir_channel(b, pos, 2), nir_channel(b, pos, 3));
}

/* El acceso al elemento i del array (unit + i): en cálculo, una copia con el índice de la imagen */
static nir_def *
tvk_image_emite(nir_builder *b, unsigned i, void *data)
{
   struct tvk_img_dyn *d = data;
   const unsigned unit = d->u.unit + i;
   if (b->shader->info.stage != MESA_SHADER_COMPUTE)
      return tvk_image_gfx(b, d->intr, unit);
   if (d->sh->ssbo_count + unit >= TVK_MAX_SSBOS)
      mesa_logw("tesla: demasiados SSBO e imágenes de almacenamiento (%u + %u)", d->sh->ssbo_count, unit + 1);
   nir_def *idx = nir_imm_int(b, unit);   /* antes de la copia, que lo usa */
   nir_def *coords = tvk_array_coords(b, d->intr, d->sh->ssbo_count + unit);
   nir_intrinsic_instr *c = nir_instr_as_intrinsic(nir_instr_clone(b->shader, &d->intr->instr));
   nir_builder_instr_insert(b, &c->instr);
   if (coords)
      nir_src_rewrite(&c->src[1], coords);
   nir_rewrite_image_intrinsic(c, idx, false);
   return tvk_lower_image_sin_formato(b, c, d->sh->ssbo_count + unit);
}

static bool
tvk_lower_image_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct tvk_slot_map *map = data;
   switch (intr->intrinsic) {
   case nir_intrinsic_image_deref_load:
   case nir_intrinsic_image_deref_store:
   case nir_intrinsic_image_deref_atomic:
   case nir_intrinsic_image_deref_atomic_swap:
   case nir_intrinsic_image_deref_size:
   case nir_intrinsic_image_deref_samples:
      break;
   default:
      return false;
   }
   const bool cs = b->shader->info.stage == MESA_SHADER_COMPUTE;
   struct tvk_img_dyn d = { intr, map->sh };
   d.u = tvk_deref_unit(map, intr->src[0], map->img, cs ? map->sh->img_count : map->sh->tex_count);
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *r = d.u.dyn ? tvk_cadena(b, d.u.dyn, 0, d.u.len, tvk_image_emite, &d) : tvk_image_emite(b, 0, &d);
   if (r)
      nir_def_rewrite_uses(&intr->def, r);
   nir_instr_remove(&intr->instr);
   return true;
}
/* image_atomic_swap: from_nir solo añade src[4] según src_components[4], que es 0 (tamaño variable), así que el dato
 * nuevo no llega y handleSUREDP lee fuera de las fuentes (aserción). src[3] sí se añade con num_components
 * componentes: con num_components = 2 y src[3] = (comparación, dato) las fuentes quedan como las espera. Es lo último
 * antes del codegen (el NIR sigue siendo válido: src[4] y el resultado también pasan a 2 componentes). */
static bool
tvk_lower_final_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   /* image_load: handleSULDP usa siempre 4 resultados (NIR los recorta si sobran) */
   if (intr->intrinsic == nir_intrinsic_image_load && intr->num_components < 4) {
      const unsigned n = intr->num_components;
      intr->num_components = 4;
      intr->def.num_components = 4;
      b->cursor = nir_after_instr(&intr->instr);
      nir_def_rewrite_uses_after(&intr->def, nir_trim_vector(b, &intr->def, n));
      return true;
   }
   /* atómico de memoria compartida sin usar el resultado: la DCE del codegen deja el ld.lock con flagsDef apuntando a
    * un resultado que ya no existe (aserción en emitFlagsWr). Un uso: se guarda en s[0x1c] (libre, antes de
    * TVK_SHARED_BASE) */
   if ((intr->intrinsic == nir_intrinsic_shared_atomic || intr->intrinsic == nir_intrinsic_shared_atomic_swap) &&
       nir_def_is_unused(&intr->def) && intr->def.bit_size == 32) {
      b->cursor = nir_after_instr(&intr->instr);
      nir_store_shared(b, &intr->def, nir_imm_int(b, 0x1c), .base = 0, .align_mul = 4, .write_mask = 1);
      return true;
   }
   /* load_shared: LoadPropagation del codegen mete la lectura de s[] como operando del uso, esté donde esté, aunque
    * haya escrituras o barreras entre medias (write_after_read). Un AND con un 0xffffffff que no conoce (AUX) la usa
    * en su sitio y los usos de después leen el registro */
   if (intr->intrinsic == nir_intrinsic_load_shared && intr->def.bit_size == 32 &&
       !nir_def_is_unused(&intr->def)) {
      b->cursor = nir_after_instr(&intr->instr);
      nir_def *unos = nir_load_ubo(b, 1, 32, nir_imm_int(b, 15), nir_imm_int(b, TVK_CB_AUX_UNOS_OFFSET),
                                   .align_mul = 4, .align_offset = 0, .range_base = 0, .range = ~0);
      nir_def *v = nir_iand(b, &intr->def, unos);
      nir_def_rewrite_uses_after(&intr->def, v);
      return true;
   }
   if (intr->intrinsic != nir_intrinsic_image_atomic_swap || intr->num_components != 1)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *cmp = intr->src[3].ssa, *val = intr->src[4].ssa;
   nir_src_rewrite(&intr->src[3], nir_vec2(b, cmp, val));
   nir_src_rewrite(&intr->src[4], nir_vec2(b, val, val));
   intr->num_components = 2;
   intr->def.num_components = 2;
   b->cursor = nir_after_instr(&intr->instr);
   nir_def *r = nir_channel(b, &intr->def, 0);
   nir_def_rewrite_uses_after(&intr->def, r);
   return true;
}

/* Rehace el deref d sobre var; si ind no es NULL, ese paso (un índice dinámico) pasa a ser el elemento k */
static nir_deref_instr *
tvk_rehacer_deref(nir_builder *b, nir_deref_instr *d, nir_variable *var, nir_deref_instr *ind, unsigned k)
{
   if (d->deref_type == nir_deref_type_var)
      return nir_build_deref_var(b, var);
   nir_deref_instr *p = tvk_rehacer_deref(b, nir_deref_instr_parent(d), var, ind, k);
   if (d->deref_type == nir_deref_type_struct)
      return nir_build_deref_struct(b, p, d->strct.index);
   if (d == ind)
      return nir_build_deref_array_imm(b, p, k);
   return nir_build_deref_array(b, p, d->arr.index.ssa);
}

/* valor en el centro + derivadas por el desplazamiento (sin ffma: nv50 no la tiene y from_nir aborta) */
static nir_def *
tvk_interp_desplazado(nir_builder *b, nir_deref_instr *d, nir_def *off)
{
   nir_def *v = nir_load_deref(b, d);
   return nir_fadd(b, v, nir_fadd(b, nir_fmul(b, nir_ddx(b, v), nir_channel(b, off, 0)),
                                  nir_fmul(b, nir_ddy(b, v), nir_channel(b, off, 1))));
}

/* interpolateAtSample/AtOffset: from_nir usa PIXLD e interpolación con desplazamiento, que nv50 no tiene (abortaba o
 * daba basura). Valor en el centro + derivadas por el desplazamiento (la posición de la muestra está en AUX) */
struct tvk_interp_at {
   struct hash_table *copias;
   bool por_muestra;
};

static bool
tvk_lower_interp_at_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_interp_deref_at_sample &&
       intr->intrinsic != nir_intrinsic_interp_deref_at_offset)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *off;
   if (intr->intrinsic == nir_intrinsic_interp_deref_at_offset) {
      off = intr->src[1].ssa;
   } else {
      nir_def *pos = nir_load_ubo(b, 2, 32, nir_imm_int(b, 15),
                                  nir_iadd_imm(b, nir_imul_imm(b, intr->src[1].ssa, 8), TVK_CB_AUX_SAMPLE_OFFSET),
                                  .align_mul = 8, .align_offset = 0, .range_base = 0, .range = ~0);
      off = nir_fadd_imm(b, pos, -0.5f);
   }
   /* centroid/sample no cuentan: se lee una copia de la variable sin ellos (from_nir la interpola en el centro
    * con el modo explícito de su barycentric; tvk_compile_fs le da el mismo driver_location) */
   nir_deref_instr *d = nir_src_as_deref(intr->src[0]);
   nir_variable *var = nir_deref_instr_get_variable(d);
   struct tvk_interp_at *ia = data;
   /* con minSampleShading las entradas se interpolan en la muestra actual (force_persample_interp): el
    * desplazamiento se cuenta desde ella y no desde el centro */
   if (ia->por_muestra)
      off = nir_fsub(b, off, nir_fadd_imm(b, nir_load_sample_pos(b), -0.5f));
   nir_variable *lee = var;
   if (var && (var->data.centroid || var->data.sample)) {
      struct hash_table *copias = ia->copias;
      struct hash_entry *he = _mesa_hash_table_search(copias, var);
      nir_variable *c;
      if (he) {
         c = he->data;
      } else {
         c = nir_variable_clone(var, b->shader);
         c->data.centroid = c->data.sample = false;
         nir_shader_add_variable(b->shader, c);
         _mesa_hash_table_insert(copias, var, c);
      }
      lee = c;
   }
   /* un índice dinámico en el array de entradas puede variar dentro del quad (nonuniform): las derivadas se
    * calculan para cada elemento en todos los píxeles y luego se escoge (en una rama de un if, como lo dejaría
    * nir_lower_indirect_derefs_to_if_else_trees, faltarían los vecinos) */
   nir_deref_instr *ind = NULL;
   for (nir_deref_instr *e = d; e->deref_type != nir_deref_type_var; e = nir_deref_instr_parent(e))
      if (e->deref_type == nir_deref_type_array && !nir_src_is_const(e->arr.index) &&
          glsl_type_is_array(nir_deref_instr_parent(e)->type))
         ind = e;
   nir_def *r;
   if (!lee) {
      r = tvk_interp_desplazado(b, d, off);
   } else if (!ind) {
      r = tvk_interp_desplazado(b, tvk_rehacer_deref(b, d, lee, NULL, 0), off);
   } else {
      nir_def *i = ind->arr.index.ssa;
      const unsigned n = glsl_get_length(nir_deref_instr_parent(ind)->type);
      r = tvk_interp_desplazado(b, tvk_rehacer_deref(b, d, lee, ind, 0), off);
      for (unsigned k = 1; k < n; k++)
         r = nir_bcsel(b, nir_ieq_imm(b, i, k), tvk_interp_desplazado(b, tvk_rehacer_deref(b, d, lee, ind, k), off), r);
   }
   nir_def_replace(&intr->def, r);
   return true;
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

/* DispatchBase: gl_WorkGroupID lleva la base, que va en el AUX (se escribe en cada dispatch) */
static bool
tvk_lower_base_wg_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_workgroup_id)
      return false;
   b->cursor = nir_after_instr(&intr->instr);
   nir_def *base = nir_load_ubo(b, 3, 32, nir_imm_int(b, 15), nir_imm_int(b, TVK_CB_AUX_BASE_WG_OFFSET),
                                .align_mul = 16, .align_offset = 0, .range_base = 0, .range = ~0);
   nir_def *v = nir_iadd(b, &intr->def, nir_trim_vector(b, base, intr->def.num_components));
   nir_def_rewrite_uses_after(&intr->def, v);
   return true;
}

/* Subgrupos de 1 invocación (nv50 no tiene vote ni ballot): las operaciones básicas son triviales.
 * gl_SubgroupID = gl_LocalInvocationIndex, que también se baja aquí. */
static bool
tvk_lower_subgroup_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   nir_def *v;
   b->cursor = nir_before_instr(&intr->instr);
   switch (intr->intrinsic) {
   case nir_intrinsic_elect:
      v = nir_imm_true(b);
      break;
   case nir_intrinsic_load_subgroup_size:
      v = nir_imm_int(b, 1);
      break;
   case nir_intrinsic_load_subgroup_invocation:
      v = nir_imm_int(b, 0);
      break;
   case nir_intrinsic_load_subgroup_id:
   case nir_intrinsic_load_local_invocation_index:   /* el codegen nv50 no lo tiene */
   case nir_intrinsic_load_num_subgroups: {
      const uint16_t *s = b->shader->info.workgroup_size;
      if (intr->intrinsic == nir_intrinsic_load_num_subgroups) {
         v = nir_imm_int(b, s[0] * s[1] * s[2]);
      } else {
         nir_def *id = nir_load_local_invocation_id(b);
         v = nir_iadd(b, nir_channel(b, id, 0),
                      nir_imul_imm(b, nir_iadd(b, nir_channel(b, id, 1),
                                               nir_imul_imm(b, nir_channel(b, id, 2), s[1])), s[0]));
      }
      break;
   }
   case nir_intrinsic_barrier:
      /* subgroupBarrier: un subgrupo es una invocación; queda la barrera de memoria */
      if (nir_intrinsic_execution_scope(intr) == SCOPE_SUBGROUP) {
         nir_intrinsic_set_execution_scope(intr, SCOPE_NONE);
         return true;
      }
      return false;
   default:
      return false;
   }
   nir_def_replace(&intr->def, v);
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
   /* el codegen nv50 no tiene registro para estos: van en el AUX (c15), escritos en cada draw */
   case nir_intrinsic_load_first_vertex:
   case nir_intrinsic_load_base_vertex:
   case nir_intrinsic_load_base_instance:
   case nir_intrinsic_load_draw_id:
   case nir_intrinsic_load_view_index: {
      b->cursor = nir_before_instr(&intr->instr);
      unsigned k = intr->intrinsic == nir_intrinsic_load_base_instance ? 1 :
                   intr->intrinsic == nir_intrinsic_load_draw_id ? 2 :
                   intr->intrinsic == nir_intrinsic_load_view_index ? 3 : 0;
      nir_def *v = nir_load_ubo(b, 1, 32, nir_imm_int(b, 15), nir_imm_int(b, TVK_CB_AUX_DRAW_OFFSET + k * 4),
                                .align_mul = 4, .align_offset = 0,
                                .range_base = 0, .range = ~0);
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

/* El hardware solo tiene desplazamientos de textura inmediatos: los calculados van a la coordenada */
static bool
tvk_offset_no_inmediato(const nir_instr *instr, const void *data)
{
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   int i = nir_tex_instr_src_index(tex, nir_tex_src_offset);
   return i >= 0 && !nir_src_is_const(tex->src[i].src);
}

/* robustBufferAccess en los SSBO: el hardware ya no deja pasar de la ranura g[], pero cada acceso fuera
 * salta como trampa (TRAP_MP GLOBAL_LIMIT_READ en el dmesg); se acotan en el shader con el tamaño de AUX */
static bool
tvk_robust_filter(const nir_intrinsic_instr *intr, const void *data)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
      return true;
   default:
      return false;
   }
}

/* Lecturas de SSBO acotadas (robustBufferAccess2): dentro de un if, para no tocar la memoria (que daría trampa, y
 * con un descriptor nulo no hay), y 0 fuera. nir_lower_robust_access en cambio lee el desplazamiento 0. */
static bool
tvk_robust_load_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_ssbo)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   const unsigned bytes = intr->def.num_components * intr->def.bit_size / 8;
   nir_def *size = nir_get_ssbo_size(b, 32, intr->src[0].ssa);
   nir_def *valid = nir_ult(b, nir_iadd_imm(b, intr->src[1].ssa, bytes - 1), size);
   nir_def *zero = nir_imm_zero(b, intr->def.num_components, intr->def.bit_size);
   nir_push_if(b, valid);
   nir_instr *copia = nir_instr_clone(b->shader, &intr->instr);
   nir_builder_instr_insert(b, copia);
   nir_pop_if(b, NULL);
   nir_def *r = nir_if_phi(b, &nir_instr_as_intrinsic(copia)->def, zero);
   nir_def_rewrite_uses(&intr->def, r);
   nir_instr_remove(&intr->instr);
   return true;
}

static bool
tvk_robust_img_filter(const nir_intrinsic_instr *intr, const void *data)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_image_deref_load:
   case nir_intrinsic_image_deref_store:
   case nir_intrinsic_image_deref_atomic:
   case nir_intrinsic_image_deref_atomic_swap:
      return true;
   default:
      return false;
   }
}

/* nir_lower_robust_access compara la coordenada entera (4 componentes) con el tamaño (las que tenga, la última
 * repetida): las componentes de relleno, indefinidas, pasan a 0 */
static bool
tvk_coord_ceros_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (!tvk_robust_img_filter(intr, NULL))
      return false;
   const unsigned n = nir_image_intrinsic_coord_components(intr);
   nir_def *c = intr->src[1].ssa;
   if (n >= c->num_components)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *comp[NIR_MAX_VEC_COMPONENTS];
   for (unsigned i = 0; i < c->num_components; i++)
      comp[i] = i < n ? nir_channel(b, c, i) : nir_imm_intN_t(b, 0, c->bit_size);
   nir_src_rewrite(&intr->src[1], nir_vec(b, comp, c->num_components));
   return true;
}

/* UBO y SSBO con índice de buffer calculado: la ranura c[] o g[] va en la instrucción */
struct tvk_buf_dyn {
   nir_intrinsic_instr *intr;
   unsigned base;
};

static nir_def *
tvk_buf_emite(nir_builder *b, unsigned i, void *data)
{
   struct tvk_buf_dyn *d = data;
   nir_def *idx = nir_imm_int(b, d->base + i);
   nir_intrinsic_instr *c = nir_instr_as_intrinsic(nir_instr_clone(b->shader, &d->intr->instr));
   nir_builder_instr_insert(b, &c->instr);
   nir_src_rewrite(nir_get_io_index_src(c), idx);
   return nir_intrinsic_infos[c->intrinsic].has_dest ? &c->def : NULL;
}

static bool
tvk_lower_buf_dyn_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct tvk_shader *sh = data;
   unsigned base, n;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_ubo:
      base = 1;   /* c0: constantes de empuje */
      n = sh->ubo_count;
      break;
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
   case nir_intrinsic_get_ssbo_size:
      base = 0;
      n = sh->ssbo_count;
      break;
   default:
      return false;
   }
   nir_src *src = nir_get_io_index_src(intr);
   if (!src || nir_src_is_const(*src) || !n)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   struct tvk_buf_dyn d = { intr, base };
   nir_def *idx = nir_iadd_imm(b, src->ssa, -(int)base);
   nir_def *r = tvk_cadena(b, idx, 0, n, tvk_buf_emite, &d);
   if (r)
      nir_def_rewrite_uses(&intr->def, r);
   nir_instr_remove(&intr->instr);
   return true;
}

/* SSBO en un shader gráfico (no hay memoria global fuera del cálculo): cada palabra con texelFetch de la textura
 * de buffer R32UI de su memoria, desde el desplazamiento del descriptor (AUX); fuera del rango da 0. Escrituras y
 * atómicos no se pueden (vertexPipelineStoresAndAtomics y fragmentStoresAndAtomics están apagadas). */
static nir_def *
tvk_ssbo_palabra(nir_builder *b, unsigned unit, nir_def *coord)
{
   nir_tex_instr *tex = nir_tex_instr_create(b->shader, 1);
   tex->op = nir_texop_txf;
   tex->sampler_dim = GLSL_SAMPLER_DIM_BUF;
   tex->dest_type = nir_type_uint32;
   tex->coord_components = 1;
   tex->texture_index = unit;
   tex->sampler_index = unit;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(b, &tex->instr);
   return nir_channel(b, &tex->def, 0);
}

static bool
tvk_lower_ssbo_gfx_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct tvk_shader *sh = data;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_get_ssbo_size:
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
      break;
   default:
      return false;
   }
   b->cursor = nir_before_instr(&intr->instr);
   const unsigned stage = b->shader->info.stage == MESA_SHADER_VERTEX ? 0 :
                          b->shader->info.stage == MESA_SHADER_GEOMETRY ? 1 : 2;
   nir_src *isrc = nir_get_io_index_src(intr);
   const unsigned i = nir_src_is_const(*isrc) ? nir_src_as_uint(*isrc) : TVK_MAX_SSBOS;
   const unsigned unit = i < TVK_MAX_SSBOS ? sh->ssbo_unit[i] : 0xff;
   nir_def *res = NULL;
   if (intr->intrinsic == nir_intrinsic_load_ssbo || intr->intrinsic == nir_intrinsic_get_ssbo_size) {
      if (unit == 0xff || (intr->intrinsic == nir_intrinsic_load_ssbo && intr->def.bit_size != 32)) {
         mesa_logw_once("tesla: SSBO de un shader gráfico sin unidad de textura o de %u bits",
                        intr->def.bit_size);
         res = nir_imm_zero(b, intr->def.num_components, intr->def.bit_size);
      } else {
         nir_def *info = nir_load_ubo(b, 2, 32, nir_imm_int(b, 15), nir_imm_int(b, TVK_CB_AUX_SSBO(stage, i)),
                                      .align_mul = 8, .align_offset = 0, .range_base = 0, .range = ~0);
         nir_def *base = nir_channel(b, info, 0), *size = nir_channel(b, info, 1);
         if (intr->intrinsic == nir_intrinsic_get_ssbo_size) {
            res = size;
         } else {
            nir_def *c[NIR_MAX_VEC_COMPONENTS];
            for (unsigned k = 0; k < intr->def.num_components; k++) {
               nir_def *byte = nir_iadd_imm(b, intr->src[1].ssa, 4 * k);
               nir_def *v = tvk_ssbo_palabra(b, unit, nir_iadd(b, base, nir_ushr_imm(b, byte, 2)));
               c[k] = nir_bcsel(b, nir_ult(b, byte, size), v, nir_imm_int(b, 0));
            }
            res = nir_vec(b, c, intr->def.num_components);
         }
      }
   } else {
      mesa_logw_once("tesla: escritura o atómico de SSBO en un shader gráfico (no se puede)");
      if (nir_intrinsic_infos[intr->intrinsic].has_dest)
         res = nir_imm_zero(b, intr->def.num_components, intr->def.bit_size);
   }
   if (res)
      nir_def_rewrite_uses(&intr->def, res);
   nir_instr_remove(&intr->instr);
   return true;
}

/* findMSB/findLSB (y la división de 64 bits de nir_lower_int64): Tesla no tiene BFIND y NIR solo sabe bajar
 * ufind_msb a uclz o a find_msb_rev, que tampoco tiene. Búsqueda binaria en 5 pasos; 0 → -1. */
static nir_def *
tvk_ufind_msb(nir_builder *b, nir_def *x)
{
   nir_def *r = nir_imm_int(b, 0), *v = x;
   for (unsigned s = 16; s; s >>= 1) {
      nir_def *c = nir_uge_imm(b, v, 1u << s);
      v = nir_bcsel(b, c, nir_ushr_imm(b, v, s), v);
      r = nir_bcsel(b, c, nir_iadd_imm(b, r, s), r);
   }
   return nir_bcsel(b, nir_ieq_imm(b, x, 0), nir_imm_int(b, -1), r);
}

static bool
tvk_lower_find_msb_instr(nir_builder *b, nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *alu = nir_instr_as_alu(instr);
   if ((alu->op != nir_op_ufind_msb && alu->op != nir_op_ifind_msb && alu->op != nir_op_find_lsb) ||
       nir_src_bit_size(alu->src[0].src) != 32)
      return false;
   b->cursor = nir_before_instr(instr);
   nir_def *x = nir_ssa_for_alu_src(b, alu, 0);
   if (alu->op == nir_op_ifind_msb)   /* negativos: el primer 0 desde arriba */
      x = nir_bcsel(b, nir_ilt_imm(b, x, 0), nir_inot(b, x), x);
   else if (alu->op == nir_op_find_lsb)
      x = nir_iand(b, x, nir_ineg(b, x));
   nir_def_replace(&alu->def, tvk_ufind_msb(b, x));
   return true;
}

static bool
tvk_lower_helper_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_helper_invocation)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def_replace(&intr->def, nir_imm_false(b));
   return true;
}


static void
tvk_lower_nir(nir_shader *nir, const struct tvk_slot_map *map, bool robust_ssbo, bool robust_img)
{
   /* robustImageAccess: el hardware no comprueba los límites de las superficies (g[] o TIC); cada acceso a una
    * imagen se compara con su tamaño (las lecturas de fuera dan 0, las escrituras se descartan) */
   if (robust_img) {
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_coord_ceros_instr, nir_metadata_control_flow, NULL);
      NIR_PASS(_, nir, nir_lower_robust_access, tvk_robust_img_filter, NULL);
   }

   /* demote: el hardware no sabe si un hilo es ayudante; se lleva en una variable, que empieza en falso (nv50 no
    * distingue los ayudantes de verdad, como en GL; el emisor no sabe leer SV_THREAD_KILL) */
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      /* leer una salida (o1 = o0) es válido, pero el codegen toma load_output en el FS por leer el framebuffer (pide
       * LAYER y SAMPLE_INDEX, que nv50 no tiene): las salidas a temporales que se copian al final */
      /* terminateInvocation: demote y salir (el codegen no entiende halt: pasa a return, y los return a flujo) */
      bool term = false;
      NIR_PASS(term, nir, nir_lower_terminate_to_demote);
      if (term) {
         NIR_PASS(_, nir, nir_lower_halt_to_return);
         NIR_PASS(_, nir, nir_lower_returns);
      }
      struct tvk_interp_at ia = {
         .copias = _mesa_pointer_hash_table_create(NULL),
         .por_muestra = map->sh->gfx.min_sample_shading > 0.0f,
      };
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_interp_at_instr, nir_metadata_control_flow, &ia);
      _mesa_hash_table_destroy(ia.copias, NULL);
      NIR_PASS(_, nir, nir_lower_indirect_derefs_to_if_else_trees, nir_var_shader_in, UINT32_MAX);
      /* EarlyFragmentTests: la profundidad ya está probada y escrita antes del shader, así que lo que escriba en
       * gl_FragDepth se ignora (si se exportara, el hardware haría el test tarde con ese valor) */
      if (nir->info.fs.early_fragment_tests) {
         nir_foreach_shader_out_variable(var, nir) {
            if (var->data.location == FRAG_RESULT_DEPTH) {
               var->data.mode = nir_var_shader_temp;
               nir->info.outputs_written &= ~BITFIELD64_BIT(FRAG_RESULT_DEPTH);
            }
         }
         nir_fixup_deref_modes(nir);
      }
      NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries, nir_shader_get_entrypoint(nir), nir_var_shader_out);
      NIR_PASS(_, nir, nir_lower_global_vars_to_local);
      NIR_PASS(_, nir, nir_lower_var_copies);
      NIR_PASS(_, nir, nir_lower_is_helper_invocation);
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_helper_instr, nir_metadata_control_flow, NULL);
   }
   /* variables globales del shader (shader_temp): el codegen solo baja las locales (function_temp); en cálculo
    * llegaban como store_deref y abortaba */
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_descriptors_instr,
            nir_metadata_control_flow, (void *)map);
   NIR_PASS(_, nir, nir_shader_instructions_pass, tvk_lower_tex_instr,
            nir_metadata_control_flow, (void *)map);
   NIR_PASS(_, nir, nir_shader_instructions_pass, tvk_lower_gather_cmp_instr,
            nir_metadata_control_flow, map->sh);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_image_instr,
            nir_metadata_none, (void *)map);

   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
            nir_address_format_32bit_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo | nir_var_mem_ssbo,
            nir_address_format_32bit_index_offset);
   if (robust_ssbo) {
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_robust_load_instr, nir_metadata_none, NULL);
      NIR_PASS(_, nir, nir_lower_robust_access, tvk_robust_filter, NULL);
   }
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
            nir_address_format_64bit_global);
   if (map->global >= 0)
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_global_instr, nir_metadata_none, (void *)map);
   /* enteros de 64 bits → pares de 32 (quedan los pack/unpack, las constantes y las cargas de 64 bits) */
   NIR_PASS(_, nir, nir_lower_int64);
   /* bitfieldReverse y bitCount: las opciones de nv50 piden bajarlos, pero lo hace nir_lower_alu y el codegen no
    * la llama (en OpenGL no hacían falta: Tesla es GL 3.3) */
   NIR_PASS(_, nir, nir_lower_alu);
   NIR_PASS(_, nir, nir_shader_instructions_pass, tvk_lower_find_msb_instr, nir_metadata_control_flow, NULL);

   if (nir->info.stage == MESA_SHADER_COMPUTE) {
      if (!nir->info.shared_memory_explicit_layout)
         NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared,
                  tvk_shared_type_info);
      NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared,
               nir_address_format_32bit_offset);
      /* zero_initialize_workgroup_memory: cada hilo pone a cero su parte y barrera; el paso usa
       * load_local_invocation_index, que hay que volver a bajar */
      if (nir->info.zero_initialize_shared_memory && nir->info.shared_size > 0) {
         nir->info.shared_size = align(nir->info.shared_size, 4);
         NIR_PASS(_, nir, nir_zero_initialize_shared_memory, nir->info.shared_size, 4);
         NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_subgroup_instr, nir_metadata_control_flow, NULL);
      }
   }

   NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_push_shared_instr,
            nir_metadata_control_flow, NULL);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_global_id_instr,
            nir_metadata_control_flow, NULL);
   if (nir->info.stage == MESA_SHADER_COMPUTE)
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_base_wg_instr,
               nir_metadata_control_flow, NULL);

   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_buf_dyn_instr, nir_metadata_none, map->sh);
   if (nir->info.stage != MESA_SHADER_COMPUTE)
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_ssbo_gfx_instr, nir_metadata_control_flow,
               map->sh);
   /* textureGatherOffsets → cuatro gathers; desplazamientos calculados → coordenadas */
   const nir_lower_tex_options tex_opts = {
      .lower_tg4_offsets = true,
      .lower_offset_filter = tvk_offset_no_inmediato,
   };
   if (nir->info.stage != MESA_SHADER_COMPUTE || nir->info.num_textures) {
      bool progress = false;
      NIR_PASS(progress, nir, nir_lower_tex, &tex_opts);
      if (progress)
         NIR_PASS(_, nir, nir_opt_constant_folding);
   }
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_variables,
            nir_var_shader_temp | nir_var_function_temp | nir_var_mem_shared |
            nir_var_mem_ubo | nir_var_mem_ssbo | nir_var_mem_push_const, NULL);

   /* el compilador nv50 pone las imágenes de almacenamiento tras los num_ssbos primeros g[] */
   nir->info.num_ssbos = nir->info.stage == MESA_SHADER_COMPUTE ? map->sh->ssbo_count : 0;

   /* E/S: el compilador usa driver_location como índice. En los vértices, el atributo i del
    * hardware = location i de Vulkan; el resto, por orden de location. */
   if (nir->info.stage == MESA_SHADER_VERTEX) {
      unsigned n = 0;
      nir_foreach_shader_in_variable(var, nir) {
         var->data.driver_location = var->data.location - VERT_ATTRIB_GENERIC0;
         n = MAX2(n, var->data.driver_location +
                     glsl_count_attribute_slots(var->type, true));
      }
      nir->num_inputs = n;
   } else if (nir->info.stage != MESA_SHADER_COMPUTE) {
      /* las copias sin centroid de interpolateAt* (misma location que otra entrada) comparten su ranura */
      nir_variable *copias[32];
      unsigned nc = 0;
      nir_foreach_shader_in_variable_safe(var, nir) {
         nir_foreach_shader_in_variable(o, nir) {
            if (o == var)
               break;
            if (o->data.location == var->data.location && o->data.location_frac == var->data.location_frac &&
                nc < ARRAY_SIZE(copias)) {
               exec_node_remove(&var->node);
               copias[nc++] = var;
               break;
            }
         }
      }
      nir_assign_io_var_locations(nir, nir_var_shader_in);
      for (unsigned i = 0; i < nc; i++) {
         nir_foreach_shader_in_variable(o, nir)
            if (o->data.location == copias[i]->data.location && o->data.location_frac == copias[i]->data.location_frac)
               copias[i]->data.driver_location = o->data.driver_location;
         nir_shader_add_variable(nir, copias[i]);
      }
   }
   if (nir->info.stage != MESA_SHADER_COMPUTE)
      nir_assign_io_var_locations(nir, nir_var_shader_out);
}

/* ---- Transform feedback ---- */

/* El estado de STRMOUT del último paso antes del rasterizado, a partir de las salidas de XFB del SPIR-V.
 * Con un solo buffer va intercalado (con el paso de Vulkan); con varios, separado: el hardware usa como
 * paso num_attribs·4, así que num_attribs = paso/4 y los huecos quedan sin atributo. */
static void
tvk_xfb_state(struct tvk_gfx_prog *prog, const nir_xfb_info *xfb, const struct nv50_ir_prog_info_out *po)
{
   if (!xfb || !xfb->output_count)
      return;
   unsigned base[4] = { 0 }, nb = util_last_bit(xfb->buffers_written);
   memset(prog->so_map, 0xff, sizeof(prog->so_map));
   prog->so_unico = util_bitcount(xfb->buffers_written) == 1;
   prog->so_hw0 = prog->so_unico ? ffs(xfb->buffers_written) - 1 : 0;
   if (prog->so_unico) {
      for (unsigned i = 0; i < xfb->output_count; i++) {
         const nir_xfb_output_info *o = &xfb->outputs[i];
         const unsigned end = o->offset / 4 - o->component_offset + util_last_bit(o->component_mask);
         prog->so_num_attribs[0] = MAX2(prog->so_num_attribs[0], end);
      }
      prog->so_ctrl = NV50_3D_STRMOUT_BUFFERS_CTRL_INTERLEAVED |
                      (MIN2(xfb->buffers[prog->so_hw0].stride, NV50_3D_STRMOUT_BUFFERS_CTRL_STRIDE__MAX - 4)
                       << NV50_3D_STRMOUT_BUFFERS_CTRL_STRIDE__SHIFT);
   } else {
      for (unsigned b = 0; b < nb; b++)
         if (xfb->buffers_written & (1 << b))
            prog->so_num_attribs[b] = MIN2(xfb->buffers[b].stride / 4, NV50_3D_STRMOUT_NUM_ATTRIBS__MAX);
      prog->so_ctrl = nb << NV50_3D_STRMOUT_BUFFERS_CTRL_SEPARATE__SHIFT;
   }
   for (unsigned b = 1; b < 4; b++)
      base[b] = align(base[b - 1] + prog->so_num_attribs[b - 1], 4);
   prog->so_map_size = MIN2(base[3] + prog->so_num_attribs[3], sizeof(prog->so_map));

   for (unsigned i = 0; i < xfb->output_count; i++) {
      const nir_xfb_output_info *o = &xfb->outputs[i];
      unsigned sn, si;
      tgsi_get_gl_varying_semantic(o->location, true, &sn, &si);
      unsigned r;
      for (r = 0; r < po->numOutputs; r++)
         if (po->out[r].sn == sn && po->out[r].si == si)
            break;
      if (r == po->numOutputs) {
         mesa_logw("tesla: salida de XFB %u sin registro", o->location);
         continue;
      }
      u_foreach_bit(c, o->component_mask) {
         const unsigned at = base[prog->so_unico ? 0 : o->buffer] + o->offset / 4 - o->component_offset + c;
         if (at < prog->so_map_size && (po->out[r].mask & (1 << c)))
            prog->so_map[at] = po->out[r].slot[c];
      }
   }
}

/* ---- Ranuras de varyings (nv50_program.c) ---- */

static inline unsigned
tvk_bitcount4(uint32_t v)
{
   return util_bitcount(v & 0xf);
}

static int
tvk_vertprog_assign_slots(struct nv50_ir_prog_info_out *info)
{
   struct tvk_gfx_prog *prog = info->driverPriv;
   unsigned i, n = 0, c;

   for (i = 0; i < info->numInputs && i < 16; ++i) {
      prog->in[i] = (struct tvk_varying) {
         .id = i, .sn = info->in[i].sn, .si = info->in[i].si, .hw = n, .mask = info->in[i].mask,
      };
      prog->attrs[(4 * i) / 32] |= (uint32_t)info->in[i].mask << ((4 * i) % 32);
      for (c = 0; c < 4; ++c)
         if (info->in[i].mask & (1 << c))
            info->in[i].slot[c] = n++;
      if (info->in[i].sn == TGSI_SEMANTIC_PRIMID)
         prog->attrs[2] |= NV50_3D_VP_GP_BUILTIN_ATTR_EN_PRIMITIVE_ID;
   }
   prog->in_nr = info->numInputs;

   for (i = 0; i < info->numSysVals; ++i) {
      switch (info->sv[i].sn) {
      case SYSTEM_VALUE_INSTANCE_ID:
         prog->attrs[2] |= NV50_3D_VP_GP_BUILTIN_ATTR_EN_INSTANCE_ID;
         break;
      case SYSTEM_VALUE_VERTEX_ID:
         prog->attrs[2] |= NV50_3D_VP_GP_BUILTIN_ATTR_EN_VERTEX_ID;
         prog->attrs[2] |= NV50_3D_VP_GP_BUILTIN_ATTR_EN_VERTEX_ID_DRAW_ARRAYS_ADD_START;
         break;
      case SYSTEM_VALUE_PRIMITIVE_ID:
         prog->attrs[2] |= NV50_3D_VP_GP_BUILTIN_ATTR_EN_PRIMITIVE_ID;
         break;
      default:
         break;
      }
   }
   /* sin entradas el hardware no dibuja: se finge la primera */
   if (!prog->attrs[0] && !prog->attrs[1] && !prog->attrs[2])
      prog->attrs[0] |= 0xf;

   if (info->io.vertexId < info->numSysVals)
      info->sv[info->io.vertexId].slot[0] = n++;
   if (info->io.instanceId < info->numSysVals)
      info->sv[info->io.instanceId].slot[0] = n++;

   n = 0;
   for (i = 0; i < info->numOutputs && i < 16; ++i) {
      switch (info->out[i].sn) {
      case TGSI_SEMANTIC_PSIZE:
         prog->psiz = i;
         break;
      case TGSI_SEMANTIC_CLIPDIST:
         prog->clpd[info->out[i].si] = n;
         break;
      case TGSI_SEMANTIC_BCOLOR:
         prog->bfc[info->out[i].si] = i;
         break;
      case TGSI_SEMANTIC_LAYER:
         prog->has_layer = true;
         prog->layerid = n;
         break;
      case TGSI_SEMANTIC_VIEWPORT_INDEX:
         prog->has_viewport = true;
         prog->viewportid = n;
         break;
      default:
         break;
      }
      prog->out[i] = (struct tvk_varying) {
         .id = i, .sn = info->out[i].sn, .si = info->out[i].si, .hw = n, .mask = info->out[i].mask,
      };
      for (c = 0; c < 4; ++c)
         if (info->out[i].mask & (1 << c))
            info->out[i].slot[c] = n++;
   }
   prog->out_nr = info->numOutputs;
   prog->max_out = MAX2(n, 1);
   if (prog->psiz < info->numOutputs)
      prog->psiz = prog->out[prog->psiz].hw;
   return 0;
}

static int
tvk_fragprog_assign_slots(struct nv50_ir_prog_info_out *info)
{
   struct tvk_gfx_prog *prog = info->driverPriv;
   unsigned i, n, m, c, nvary, nflat, nintp = 0;

   /* entradas no planas primero; la posición no va en el RESULT_MAP */
   for (m = 0, i = 0; i < info->numInputs; ++i) {
      if (info->in[i].sn != TGSI_SEMANTIC_POSITION)
         m += info->in[i].flat ? 0 : 1;
   }
   for (n = 0, i = 0; i < info->numInputs; ++i) {
      if (info->in[i].sn == TGSI_SEMANTIC_POSITION) {
         prog->interp |= info->in[i].mask << 24;
         for (c = 0; c < 4; ++c)
            if (info->in[i].mask & (1 << c))
               info->in[i].slot[c] = nintp++;
      } else {
         unsigned j = info->in[i].flat ? m++ : n++;
         if (j >= 16)
            continue;
         if (info->in[i].sn == TGSI_SEMANTIC_COLOR)
            prog->bfc[info->in[i].si] = j;
         else if (info->in[i].sn == TGSI_SEMANTIC_PRIMID)
            prog->attrs[2] |= NV50_3D_VP_GP_BUILTIN_ATTR_EN_PRIMITIVE_ID;
         prog->in[j] = (struct tvk_varying) {
            .id = i, .mask = info->in[i].mask, .sn = info->in[i].sn, .si = info->in[i].si,
            .linear = info->in[i].linear,
         };
         prog->in_nr++;
      }
   }
   if (!(prog->interp & (8 << 24))) {
      ++nintp;
      prog->interp |= 8 << 24;
   }
   for (i = 0; i < prog->in_nr; ++i) {
      int j = prog->in[i].id;
      prog->in[i].hw = nintp;
      for (c = 0; c < 4; ++c)
         if (prog->in[i].mask & (1 << c))
            info->in[j].slot[c] = nintp++;
   }
   nflat = (n < m) ? (nintp - prog->in[n].hw) : 0;
   nintp -= tvk_bitcount4(prog->interp >> 24);
   nvary = nintp - nflat;
   prog->interp |= nvary << NV50_3D_FP_INTERPOLANT_CTRL_COUNT_NONFLAT__SHIFT;
   prog->interp |= nintp << NV50_3D_FP_INTERPOLANT_CTRL_COUNT__SHIFT;

   prog->colors = 4 << NV50_3D_SEMANTIC_COLOR_FFC0_ID__SHIFT;
   for (i = 0; i < 2; ++i)
      if (prog->bfc[i] < 0xff)
         prog->colors += tvk_bitcount4(prog->in[prog->bfc[i]].mask) << 16;

   /* numColourResults cuenta variables (un array de salidas es una): se cuentan las salidas de color */
   unsigned ncolor = 0;
   for (i = 0; i < info->numOutputs; ++i)
      ncolor += info->out[i].sn == TGSI_SEMANTIC_COLOR;
   if (MAX2(ncolor, info->prop.fp.numColourResults) > 1)
      prog->fp_flags[0] |= NV50_3D_FP_CONTROL_MULTIPLE_RESULTS;
   for (i = 0; i < info->numOutputs && i < 16; ++i) {
      prog->out[i] = (struct tvk_varying) {
         .id = i, .sn = info->out[i].sn, .si = info->out[i].si, .mask = info->out[i].mask,
      };
      if (i == info->io.fragDepth || i == info->io.sampleMask)
         continue;
      prog->out[i].hw = info->out[i].si * 4;
      for (c = 0; c < 4; ++c)
         info->out[i].slot[c] = prog->out[i].hw + c;
      prog->max_out = MAX2(prog->max_out, prog->out[i].hw + 4);
   }
   if (info->io.sampleMask < 80)
      info->out[info->io.sampleMask].slot[0] = prog->max_out++;
   if (info->io.fragDepth < 80)
      info->out[info->io.fragDepth].slot[2] = prog->max_out++;
   if (!prog->max_out)
      prog->max_out = 4;
   return 0;
}

static int
tvk_assign_slots(struct nv50_ir_prog_info_out *info)
{
   switch (info->type) {
   case MESA_SHADER_VERTEX:
   case MESA_SHADER_GEOMETRY:
      return tvk_vertprog_assign_slots(info);
   case MESA_SHADER_FRAGMENT:
      return tvk_fragprog_assign_slots(info);
   case MESA_SHADER_COMPUTE:
      return 0;
   default:
      return -1;
   }
}

/* ---- Objeto vk_shader ---- */

static void
tvk_shader_destroy(struct vk_device *vk_dev, struct vk_shader *vk_shader,
                   const VkAllocationCallbacks *pAllocator)
{
   struct tvk_shader *sh = container_of(vk_shader, struct tvk_shader, vk);
   free(sh->code);
   free(sh->reloc);
   vk_shader_free(vk_dev, pAllocator, &sh->vk);
}

/* Tamaño de los datos de recolocación del codegen: RelocInfo (4 palabras) + RelocEntry de 20 bytes
 * (data, mask, offset, int8 bitPos, enum type) */
static uint32_t
tvk_reloc_size(const void *reloc)
{
   return reloc ? 16 + ((const uint32_t *)reloc)[3] * 20 : 0;
}

#define TVK_SHADER_DATA_OFFSET offsetof(struct tvk_shader, max_gpr)

/* Para la caché: el código final (las correcciones de interpolación no cambian) y su recolocación, que
 * se vuelve a aplicar al cargarlo en otra posición (RelocEntry::apply borra los bits antes) */
static bool
tvk_shader_serialize(struct vk_device *vk_dev, const struct vk_shader *vk_shader,
                     struct blob *blob)
{
   const struct tvk_shader *sh = container_of(vk_shader, struct tvk_shader, vk);
   blob_write_uint32(blob, sh->vk.stage);
   blob_write_uint32(blob, sh->code_size);
   blob_write_bytes(blob, sh->code, sh->code_size);
   blob_write_uint32(blob, sh->reloc_size);
   blob_write_bytes(blob, sh->reloc, sh->reloc_size);
   blob_write_bytes(blob, (const char *)sh + TVK_SHADER_DATA_OFFSET,
                    sizeof(*sh) - TVK_SHADER_DATA_OFFSET);
   return !blob->out_of_memory;
}

static const struct vk_shader_ops tvk_shader_ops = {
   .destroy = tvk_shader_destroy,
   .serialize = tvk_shader_serialize,
};

static VkResult tvk_alloc_code(struct tvk_device *dev, struct tvk_shader *sh);
static void tvk_write_code(struct tvk_device *dev, struct tvk_shader *sh);

static VkResult
tvk_deserialize(struct vk_device *vk_dev, struct blob_reader *blob, uint32_t binary_version,
                const VkAllocationCallbacks *pAllocator, struct vk_shader **shader_out)
{
   struct tvk_device *dev = container_of(vk_dev, struct tvk_device, vk);
   const mesa_shader_stage stage = blob_read_uint32(blob);
   if (blob->overrun || (stage != MESA_SHADER_VERTEX && stage != MESA_SHADER_FRAGMENT &&
                         stage != MESA_SHADER_GEOMETRY && stage != MESA_SHADER_COMPUTE))
      return vk_error(dev, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);

   struct tvk_shader *sh = vk_shader_zalloc(&dev->vk, &tvk_shader_ops, stage, pAllocator, sizeof(*sh));
   if (!sh)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   sh->code_size = blob_read_uint32(blob);
   const void *code = blob_read_bytes(blob, sh->code_size);
   sh->reloc_size = blob_read_uint32(blob);
   const void *reloc = blob_read_bytes(blob, sh->reloc_size);
   blob_copy_bytes(blob, (char *)sh + TVK_SHADER_DATA_OFFSET, sizeof(*sh) - TVK_SHADER_DATA_OFFSET);
   if (blob->overrun || !sh->code_size || (sh->reloc_size && tvk_reloc_size(reloc) != sh->reloc_size)) {
      vk_shader_free(&dev->vk, pAllocator, &sh->vk);
      return vk_error(dev, VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT);
   }
   sh->code = malloc(sh->code_size);
   sh->reloc = sh->reloc_size ? malloc(sh->reloc_size) : NULL;
   if (!sh->code || (sh->reloc_size && !sh->reloc)) {
      tvk_shader_destroy(&dev->vk, &sh->vk, pAllocator);
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   memcpy(sh->code, code, sh->code_size);
   if (sh->reloc_size)
      memcpy(sh->reloc, reloc, sh->reloc_size);
   sh->vk.scratch_size = sh->tls_space;

   VkResult result = tvk_tls_crecer(dev, sh->tls_space);
   if (result == VK_SUCCESS)
      result = tvk_alloc_code(dev, sh);
   if (result != VK_SUCCESS) {
      tvk_shader_destroy(&dev->vk, &sh->vk, pAllocator);
      return result;
   }
   if (sh->reloc)
      nv50_ir_relocate_code(sh->reloc, sh->code, sh->code_base, 0, 0);
   tvk_write_code(dev, sh);
   if (getenv("TVK_DEBUG_CACHE"))
      fprintf(stderr, "tesla: shader %s de la caché (%u bytes en 0x%x)\n", mesa_shader_stage_name(stage),
              sh->code_size, sh->code_base);
   *shader_out = &sh->vk;
   return VK_SUCCESS;
}

static unsigned
tvk_code_segment(mesa_shader_stage stage)
{
   return stage == MESA_SHADER_VERTEX ? TVK_CODE_SEG_VP :
          stage == MESA_SHADER_GEOMETRY ? TVK_CODE_SEG_GP : TVK_CODE_SEG_FP;
}

/* Reserva sitio en el segmento de su etapa (el cálculo va en el de FP) */
static VkResult
tvk_alloc_code(struct tvk_device *dev, struct tvk_shader *sh)
{
   unsigned seg = tvk_code_segment(sh->vk.stage);
   uint32_t size = align(sh->code_size, 0x40);

   simple_mtx_lock(&dev->code_lock);
   if (dev->code_used[seg] + size > (1u << TVK_CODE_SEG_LOG2)) {
      simple_mtx_unlock(&dev->code_lock);
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY, "sin sitio para el código de shaders");
   }
   sh->code_base = dev->code_used[seg];
   dev->code_used[seg] += size;
   simple_mtx_unlock(&dev->code_lock);
   return VK_SUCCESS;
}

/* Copia el código (ya recolocado) por la BAR */
static void
tvk_write_code(struct tvk_device *dev, struct tvk_shader *sh)
{
   unsigned seg = tvk_code_segment(sh->vk.stage);
   char *dst = (char *)dev->code.map + ((size_t)seg << TVK_CODE_SEG_LOG2) + sh->code_base;
   memcpy(dst, sh->code, sh->code_size);
   __sync_synchronize();
}

static VkResult
tvk_compile_shader(struct tvk_device *dev, struct vk_shader_compile_info *info,
                   const struct vk_graphics_pipeline_state *state,
                   const VkAllocationCallbacks *pAllocator, struct vk_shader **out)
{
   struct tvk_physical_device *pdev = tvk_device_physical(dev);
   nir_shader *nir = info->nir;
   mesa_shader_stage stage = nir->info.stage;

   if (stage != MESA_SHADER_COMPUTE && stage != MESA_SHADER_VERTEX &&
       stage != MESA_SHADER_GEOMETRY && stage != MESA_SHADER_FRAGMENT) {
      ralloc_free(nir);
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT, "etapa de shader no admitida");
   }

   struct tvk_shader *sh = vk_shader_zalloc(&dev->vk, &tvk_shader_ops, stage,
                                            pAllocator, sizeof(*sh));
   if (!sh) {
      ralloc_free(nir);
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   if (stage == MESA_SHADER_FRAGMENT) {
      /* muestras: leer gl_SampleID/gl_SamplePosition o interpolar con «sample» obliga a ir por muestra */
      if (BITSET_TEST(nir->info.system_values_read, SYSTEM_VALUE_SAMPLE_ID) ||
          BITSET_TEST(nir->info.system_values_read, SYSTEM_VALUE_SAMPLE_POS) ||
          nir->info.fs.uses_sample_qualifier || nir->info.fs.uses_sample_shading)
         sh->gfx.fp_ms |= TVK_FP_PER_SAMPLE;
      if (nir->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_SAMPLE_MASK))
         sh->gfx.fp_ms |= TVK_FP_SAMPLE_MASK;
      sh->gfx.min_sample_shading = tvk_min_sample_shading(state);
   }

   struct tvk_slot_map map;
   const bool global = tvk_usa_global(nir);
   tvk_build_slots(sh, &map, info->set_layout_count, info->set_layouts, global);
   map.sh = sh;
   /* con nullDescriptor se acota siempre: un descriptor nulo tiene tamaño 0 y su ranura no lleva a ninguna memoria */
   const bool nulos = dev->vk.enabled_features.nullDescriptor;
   tvk_lower_nir(nir, &map, nulos || (info->robustness &&
                 info->robustness->storage_buffers != VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT),
                 nulos || (info->robustness &&
                 info->robustness->images != VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DISABLED_EXT));

   if (stage == MESA_SHADER_COMPUTE) {
      sh->block[0] = nir->info.workgroup_size[0];
      sh->block[1] = nir->info.workgroup_size[1];
      sh->block[2] = nir->info.workgroup_size[2];
   }

   /* valores «sin usar» como nv50_program_translate */
   const uint8_t undef = stage == MESA_SHADER_VERTEX ? 0x40 : 0x80;
   sh->gfx.bfc[0] = sh->gfx.bfc[1] = 0xff;
   sh->gfx.clpd[0] = sh->gfx.clpd[1] = undef;
   sh->gfx.psiz = undef;

   struct nv50_ir_prog_info pi = {0};
   struct nv50_ir_prog_info_out po = {0};
   pi.type = stage;
   pi.target = pdev->chipset;
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, tvk_lower_final_instr, nir_metadata_control_flow, NULL);
   pi.bin.nir = nir;
   pi.bin.smemSize = stage == MESA_SHADER_COMPUTE ? nir->info.shared_size + TVK_SHARED_BASE : 0;
   /* con memoria global (direcciones de buffer) alguna pasada del nivel 1 del codegen estropea los accesos (datos en
    * el registro de dirección, escrituras perdidas): sin optimizar van bien. TVK_OPT: para depurar el codegen */
   pi.optLevel = getenv("TVK_OPT") ? atoi(getenv("TVK_OPT")) : global && !getenv("TVK_GOPT") ? 0 : 3;
   pi.dbgFlags = (getenv("TVK_DEBUG_SHADER") ? NV50_IR_DEBUG_BASIC : 0);
   pi.io.auxCBSlot = 15;
   pi.io.bufInfoBase = TVK_CB_AUX_BUF_INFO(0);
   pi.io.membarOffset = TVK_CB_AUX_MEMBAR_OFFSET;
   pi.io.gmemMembar = 15;
   pi.io.msInfoCBSlot = 15;
   pi.io.msInfoBase = TVK_CB_AUX_MS_OFFSET;
   pi.io.sampleInfoBase = TVK_CB_AUX_SAMPLE_OFFSET;
   pi.io.suInfoBase = TVK_CB_AUX_TEX_MS_OFFSET;
   pi.io.ucpBase = 0;
   pi.io.genUserClip = 0;
   pi.assignSlots = tvk_assign_slots;
   if (stage == MESA_SHADER_COMPUTE)
      pi.prop.cp.inputOffset = 0x14;
   po.driverPriv = &sh->gfx;

   if (getenv("TVK_DEBUG_SHADER"))
      nir_print_shader(nir, stderr);

   /* las salidas de XFB: se miran después de compilar (hacen falta los registros) */
   nir_xfb_info *xfb = NULL;
   if ((stage == MESA_SHADER_VERTEX || stage == MESA_SHADER_GEOMETRY) && nir->xfb_info) {
      const size_t xfb_size = nir_xfb_info_size(nir->xfb_info->output_count);
      if ((xfb = malloc(xfb_size)))
         memcpy(xfb, nir->xfb_info, xfb_size);
   }

   int ret = nv50_ir_generate_code(&pi, &po);
   ralloc_free(nir);
   if (!ret)
      tvk_xfb_state(&sh->gfx, xfb, &po);
   free(xfb);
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

   sh->gfx.clip_enable = (1 << po.io.clipDistances) - 1;
   sh->gfx.cull_enable = ((1 << po.io.cullDistances) - 1) << po.io.clipDistances;
   for (unsigned i = 0; i < po.io.cullDistances; ++i)
      sh->gfx.clip_mode |= 1u << ((po.io.clipDistances + i) * 4);
   if (stage == MESA_SHADER_FRAGMENT) {
      if (po.prop.fp.writesDepth) {
         sh->gfx.fp_flags[0] |= NV50_3D_FP_CONTROL_EXPORTS_Z;
         sh->gfx.fp_flags[1] = 0x11;
      }
      if (po.prop.fp.usesDiscard)
         sh->gfx.fp_flags[0] |= NV50_3D_FP_CONTROL_USES_KIL;
   } else if (stage == MESA_SHADER_GEOMETRY) {
      sh->gfx.gp_prim = po.prop.gp.outputPrim == MESA_PRIM_LINE_STRIP ? NV50_3D_GP_OUTPUT_PRIMITIVE_TYPE_LINE_STRIP :
                        po.prop.gp.outputPrim == MESA_PRIM_TRIANGLE_STRIP ?
                        NV50_3D_GP_OUTPUT_PRIMITIVE_TYPE_TRIANGLE_STRIP : NV50_3D_GP_OUTPUT_PRIMITIVE_TYPE_POINTS;
      sh->gfx.gp_vert_count = CLAMP(po.prop.gp.maxVertices, 1, 1024);
   }

   VkResult result = tvk_tls_crecer(dev, sh->tls_space);
   if (result == VK_SUCCESS)
      result = tvk_alloc_code(dev, sh);
   if (result == VK_SUCCESS) {
      /* saltos absolutos: se recolocan a la posición final; con minSampleShading las entradas se interpolan en la
       * muestra (force_persample_interp de nv50; tvk_lower_interp_at_instr lo tiene en cuenta) */
      if (po.bin.relocData)
         nv50_ir_relocate_code(po.bin.relocData, sh->code, sh->code_base, 0, 0);
      if (po.bin.fixupData)
         nv50_ir_apply_fixups(po.bin.fixupData, sh->code, stage == MESA_SHADER_FRAGMENT && sh->gfx.min_sample_shading > 0.0f,
                              false, 0xff, false);
      tvk_write_code(dev, sh);
   }
   /* la recolocación se guarda para la caché */
   sh->reloc = po.bin.relocData;
   sh->reloc_size = tvk_reloc_size(po.bin.relocData);
   free(po.bin.fixupData);
   if (result != VK_SUCCESS) {
      tvk_shader_destroy(&dev->vk, &sh->vk, pAllocator);
      return result;
   }

   if (getenv("TVK_DEBUG_SHADER"))
      fprintf(stderr, "tesla: shader %s %u bytes en 0x%x, %u GPR, %u salidas, %u B compartida, "
              "%u B local, ssbo %u, ubo %u, tex %u\n", mesa_shader_stage_name(stage),
              sh->code_size, sh->code_base, sh->max_gpr, sh->gfx.max_out, sh->smem_size,
              sh->tls_space, sh->ssbo_count, sh->ubo_count, sh->tex_count);
   if (getenv("TVK_DEBUG_SHADER") && stage != MESA_SHADER_COMPUTE) {
      for (unsigned i = 0; i < sh->gfx.in_nr; i++)
         fprintf(stderr, "tesla:   in[%u] id %u sn %u si %u mask %x hw %u\n", i, sh->gfx.in[i].id, sh->gfx.in[i].sn,
                 sh->gfx.in[i].si, sh->gfx.in[i].mask, sh->gfx.in[i].hw);
      for (unsigned i = 0; i < sh->gfx.out_nr; i++)
         fprintf(stderr, "tesla:   out[%u] id %u sn %u si %u mask %x hw %u\n", i, sh->gfx.out[i].id,
                 sh->gfx.out[i].sn, sh->gfx.out[i].si, sh->gfx.out[i].mask, sh->gfx.out[i].hw);
   }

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
         result = tvk_compile_shader(dev, &infos[i], state, pAllocator, &shaders_out[i]);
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

/* Fragment shader vacío para los pipelines que no tienen (rasterizer discard, solo transform feedback) */
struct tvk_shader *
tvk_fs_vacio(struct tvk_device *dev)
{
   struct tvk_shader *sh = p_atomic_read(&dev->fs_vacio);
   if (sh)
      return sh;
   struct tvk_physical_device *pdev = tvk_device_physical(dev);
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  tvk_get_nir_options(&pdev->vk, MESA_SHADER_FRAGMENT, NULL),
                                                  "tvk_vacio");
   nir_shader_gather_info(b.shader, b.impl);
   struct vk_shader_compile_info info = { .stage = MESA_SHADER_FRAGMENT, .nir = b.shader };
   struct vk_shader *out = NULL;
   if (tvk_compile_shader(dev, &info, NULL, &dev->vk.alloc, &out) != VK_SUCCESS)
      return NULL;
   sh = container_of(out, struct tvk_shader, vk);
   struct tvk_shader *old = p_atomic_cmpxchg(&dev->fs_vacio, NULL, sh);
   if (old) {
      tvk_shader_destroy(&dev->vk, &sh->vk, &dev->vk.alloc);
      return old;
   }
   return sh;
}

static void
tvk_cmd_bind_shaders(struct vk_command_buffer *vk_cmd, uint32_t stage_count,
                     const mesa_shader_stage *stages, struct vk_shader ** const shaders)
{
   struct tvk_cmd_buffer *cmd = container_of(vk_cmd, struct tvk_cmd_buffer, vk);
   for (uint32_t i = 0; i < stage_count; i++) {
      struct tvk_shader *sh = shaders[i] ? container_of(shaders[i], struct tvk_shader, vk) : NULL;
      switch (stages[i]) {
      case MESA_SHADER_COMPUTE:
         cmd->cs.shader = sh;
         break;
      case MESA_SHADER_VERTEX:
         cmd->gfx.vs = sh;
         cmd->gfx.dirty |= TVK_DIRTY_SHADERS;
         break;
      case MESA_SHADER_GEOMETRY:
         cmd->gfx.gs = sh;
         cmd->gfx.dirty |= TVK_DIRTY_SHADERS;
         break;
      case MESA_SHADER_FRAGMENT:
         cmd->gfx.fs = sh;
         cmd->gfx.dirty |= TVK_DIRTY_SHADERS;
         break;
      default:
         break;
      }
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
   .cmd_set_dynamic_graphics_state = vk_cmd_set_dynamic_graphics_state,
};
