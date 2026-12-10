# Driver Vulkan «tesla» para GeForce Tesla (nv50), pensado para la GeForce 320M del Mac mini 2010.
# Vive en el repo tesla-vulkan (tesla/) y compilar.sh lo copia a src/tesla/ del árbol de Mesa.
# SPDX-License-Identifier: MIT

tvk_entrypoints = custom_target(
  'tvk_entrypoints',
  input : [vk_entrypoints_gen, vk_api_xml],
  output : ['tvk_entrypoints.h', 'tvk_entrypoints.c'],
  command : [
    prog_python, '@INPUT0@', '--xml', '@INPUT1@', '--proto', '--weak',
    '--out-h', '@OUTPUT0@', '--out-c', '@OUTPUT1@', '--prefix', 'tvk',
    vulkan_gen_beta_arg,
  ],
  depend_files : vk_entrypoints_gen_depend_files,
)

# Compilador de shaders codegen (nv50_ir) del driver OpenGL nouveau. El subdirectorio gallium se
# procesa después que este, así que se compila aquí con sus propios ficheros.
tvk_nouveau_dir = '../gallium/drivers/nouveau/'
tvk_codegen_files = files(
  tvk_nouveau_dir + 'codegen/nv50_ir.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_bb.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_build_util.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_emit_nv50.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_from_nir.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_graph.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_lowering_helper.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_lowering_nv50.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_peephole.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_print.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_ra.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_serialize.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_ssa.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_target.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_target_nv50.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_util.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_emit_gv100.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_emit_gk110.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_emit_gm107.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_emit_nvc0.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_lowering_gv100.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_lowering_gm107.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_lowering_nvc0.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_target_gv100.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_target_gm107.cpp',
  tvk_nouveau_dir + 'codegen/nv50_ir_target_nvc0.cpp',
  '../gallium/auxiliary/tgsi/tgsi_from_mesa.c',
)

libtvk_codegen = static_library(
  'tvk_codegen',
  tvk_codegen_files,
  include_directories : [inc_src, inc_include, inc_gallium, inc_gallium_aux],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil, idep_nir_headers],
)

tvk_files = files(
  'tvk_cmd_buffer.c',
  'tvk_cmd_draw.c',
  'tvk_cmd_image.c',
  'tvk_cmd_meta.c',
  'tvk_meta.c',
  'tvk_event.c',
  'tvk_descriptor.c',
  'tvk_device.c',
  'tvk_shader.c',
  'tvk_drm.c',
  'tvk_drm.h',
  'tvk_format.c',
  'tvk_image.c',
  'tvk_instance.c',
  'tvk_physical_device.c',
  'tvk_query.c',
  'tvk_private.h',
)

tvk_deps = [
  dep_libdrm,
  idep_mesautil,
  idep_vulkan_runtime,
  idep_vulkan_runtime_headers,
  idep_vulkan_util,
  idep_vulkan_util_headers,
  idep_vulkan_wsi,
  idep_vulkan_wsi_headers,
  idep_nir,
]

libtvk = static_library(
  'tvk',
  [tvk_entrypoints, tvk_files, sha1_h],
  include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux,
                         include_directories('../nouveau/drm', '../gallium/drivers/nouveau')],
  dependencies : tvk_deps,
  c_args : [no_override_init_args],
  gnu_symbol_visibility : 'hidden',
)

libvulkan_tesla = shared_library(
  'vulkan_tesla',
  link_whole : [libtvk],
  link_with : [libtvk_codegen],
  dependencies : [idep_nir],
  link_args : [ld_args_build_id, ld_args_bsymbolic, ld_args_gc_sections],
  gnu_symbol_visibility : 'hidden',
  install : true,
)

tesla_icd = custom_target(
  'tesla_icd',
  input : [vk_icd_gen, vk_api_xml],
  output : 'tesla_icd.' + vulkan_manifest_suffix,
  command : [
    prog_python, '@INPUT0@',
    '--api-version', '1.3', '--xml', '@INPUT1@',
    '--sizeof-pointer', sizeof_pointer,
    '--icd-lib-path', vulkan_icd_lib_path,
    '--icd-filename', libname_prefix + 'vulkan_tesla.' + libname_suffix,
    '--out', '@OUTPUT@',
  ],
  build_by_default : true,
  install_dir : with_vulkan_icd_dir,
  install_tag : 'runtime',
  install : true,
)
