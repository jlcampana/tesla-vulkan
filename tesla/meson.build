# Driver Vulkan «tesla» para GeForce Tesla (nv50), pensado para la GeForce 320M del Mac mini 2010.
# Vive en el repo macmini (vulkan/tesla/) y compilar.sh lo copia a src/tesla/ del árbol de Mesa.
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

tvk_files = files(
  'tvk_cmd_buffer.c',
  'tvk_device.c',
  'tvk_drm.c',
  'tvk_drm.h',
  'tvk_instance.c',
  'tvk_physical_device.c',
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
]

libtvk = static_library(
  'tvk',
  [tvk_entrypoints, tvk_files, sha1_h],
  include_directories : [inc_include, inc_src, include_directories('../nouveau/drm')],
  dependencies : tvk_deps,
  c_args : [no_override_init_args],
  gnu_symbol_visibility : 'hidden',
)

libvulkan_tesla = shared_library(
  'vulkan_tesla',
  link_whole : [libtvk],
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
    '--api-version', '1.0', '--xml', '@INPUT1@',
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
