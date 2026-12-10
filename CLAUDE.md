# tesla-vulkan — notas de desarrollo

Responder siempre en español.

## Reglas
- Repo **público**: nada de datos de la red local, usuarios, contraseñas ni tokens (el equipo de pruebas va en
  `local.env`, fuera de git).
- No tocar el árbol de Mesa salvo `src/tesla/` (lo copia `compilar.sh`) y `parches/`: el AGENTS.md de Mesa prohíbe a la
  IA cambiar `src/nouveau` y `src/gallium/drivers/nouveau`; el codegen nv50 se usa tal cual. Nada de MR ni comentarios
  en Mesa.
- Probar siempre en el hardware real (`./compilar.sh && ./desplegar.sh && pruebas/compilar-pruebas.sh`, luego
  `./triangulo`, `./calculo` y vkcube) y mirar el dmesg.

## Historia y estructura
Decisión del usuario (2026-12-09): construir un driver Vulkan para Tesla como proyecto, aunque sea largo.
Estudio de viabilidad en `ESTUDIO.md`. Resumen: MCP89 = chipset 0xaf, clase NVA3_3D, GLES 3.1 en nv50;
Vulkan 1.0 casi completo es viable (cálculo sí, memoria global solo en cálculo). VM_BIND del kernel no admite Tesla →
usar la interfaz clásica GEM_PUSHBUF (libdrm_nouveau) como el driver GL nv50. Reutilizar runtime Vulkan de Mesa y el
compilador codegen (nv50_ir, emisor nv50); NVK y nv50 gallium como referencia. Solo se puede probar en el Mac real.
Fuentes de linux (sparse) y mesa en `fuentes/` (fuera de git).
Driver **«tesla»** (prefijo `tvk_`) en `tesla/`; `compilar.sh` lo copia a `src/tesla/` de Mesa (main), aplica
`parches/` (opción `-Dvulkan-drivers=tesla`) y compila en podman Debian 13 (`Containerfile`, obra en
`fuentes/obra`); `desplegar.sh` lo deja en el equipo de pruebas en `~/vk/tesla/` (sin root):
`VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json`. vulkan-tools extraído sin root en `~/vk/raiz/usr/bin/`. Pruebas en
`pruebas/`. Interfaz con el kernel propia (`tvk_drm.c`: GETPARAM, GEM_NEW, mmap, CPU_PREP), no libdrm_nouveau.
En el equipo de pruebas el usuario va en el grupo `render` (la gráfica sin sesión abierta); `MAC=` o `local.env`
(fuera de git) dicen cuál es.
- Fase 1 hecha (2026-12-09): vulkaninfo lista «NVIDIA GeForce 320M (MCP89) (NVAF, tesla)»; memoria VRAM 256 MB
  (+ tipo mapeable por la BAR) y GART; `pruebas/memoria.c` reserva, mapea, escribe/lee, enlaza buffers, valla (syncobj).
- Fase 2 hecha (2026-12-09): canal (CHANNEL_ALLOC con ctxdma 0xbeef0201/0202 + notificador 0xbeef0301), objetos
  por NVIF (route 0xff, token = canal), GEM_PUSHBUF. M2MF en el subcanal 5 (como nv50). Command buffers grabados en
  memoria y copiados a un BO GART al terminar; envío **síncrono** (espera con CPU_PREP al último BO de órdenes y
  luego señala). CopyBuffer/UpdateBuffer/FillBuffer (relleno = patrón + M2MF). `pruebas/m2mf.c` (sin Vulkan) y
  `pruebas/copia.c`: 8 MiB RAM→VRAM→RAM bien, ~550 MB/s. Compilar pruebas: `pruebas/compilar-pruebas.sh`.
- Fase 3 (cálculo) funcionando (2026-12-09): shaders con el runtime vk_shader de Mesa (`tvk_shader.c`): SPIR-V → NIR →
  codegen nv50_ir del driver OpenGL (se compila desde `src/gallium/drivers/nouveau/codegen` sin tocarlo: el AGENTS.md de
  Mesa prohíbe a la IA cambiar src/nouveau y src/gallium/drivers/nouveau). SSBO → ranuras g[0..14], UBO → c1..c14,
  constantes de empuje → c0 (CB_DATA en cada dispatch), c15 = AUX. Memoria compartida desplazada 0x20 (s[0..0x14] lleva
  el grid). Código en el segmento FP del objeto 3D (el cálculo lo toma de ahí), subido por la BAR; reparto sin liberar.
  Descriptores (`tvk_descriptor.c`) solo de buffers, en memoria de la CPU. Clase de cálculo 0x50c0 (como nv50 en NVAF).
  **Anillo de órdenes por dispositivo** (1 MiB GART, nunca se libera): si se libera un BO de órdenes y otro reutiliza su
  dirección virtual, el DMA pusher lee lo antiguo (INVALID_CMD «push 00400040»). `pruebas/calculo.c` (simple, completo
  con UBO/empuje/grid 2D, compartida con barrera) bien. Depuración: TVK_DEBUG_SHADER=1, TVK_DEBUG_PUSH=1; sin gdb en
  el equipo de pruebas, calculo.c imprime la pila (addr2line con fuentes/salida/libvulkan_tesla.so). (Entonces faltaban
  DispatchIndirect, imágenes/texturas, caché de shaders y scratch > 256 B/hilo; ya están.)
- Fase 4 (gráficos) funcionando (2026-12-09): **vkcube --wsi wayland bien en el Mac mini** (~83 fps con MAILBOX).
  X11 (2026-12-10): `DISPLAY=:0 vkcube --wsi xcb|xlib` bien con Xwayland (xwayland-satellite de niri) en IMMEDIATE y
  MAILBOX; con FIFO va a 1 fps porque la ventana queda fuera de la vista (Xwayland frena sus fotogramas), no el driver.
  Formatos en `tvk_format.c`; el tipo de almacenamiento (kind) va en el BO → un tipo de memoria Vulkan por kind
  (lineal + 5 en mosaico) y cada imagen pide el suyo. Imágenes en mosaico (`tvk_image.c`, TIC/TSC escritos por la BAR
  al crear vista/sampler), copias imagen↔buffer por M2MF (`tvk_cmd_image.c`), render passes del runtime, dibujado
  (`tvk_cmd_draw.c`: todo el estado 3D se reemite en cada draw; índices leídos por el FIFO con una entrada IB),
  varyings y enlace VP→FP portados de nv50_program.c. Cara frontal: el sentido del hardware ya es el de Vulkan.
  WSI de Mesa con copia a buffer lineal exportado como dma-buf (sin modificadores), BGRA8 primero.
  dma-buf: GEM da el mismo handle a cada importación de un BO en el mismo fd, así que los BOs compartidos
  (exportados o importados) se cuentan en `dev->bo_refs` (handle → memorias) y solo se cierra el handle con la
  última; GetMemoryFdProperties cierra el suyo si no lo usa ninguna memoria (antes se quedaba abierto). Prueba
  extensiones `dmabuf` (antes, liberar la importada cerraba el BO de la original: «Unknown handle» al enviar). Consultas de
  oclusión y tiempo (`tvk_query.c`). Pruebas: `pruebas/triangulo.c` (borrado, triángulo, profundidad, índices,
  textura, cara_cw/ccw). `TVK_DEBUG_VOLCAR=f.ppm` guarda un fotograma presentado (con la sesión bloqueada niri no
  enseña la ventana ni deja capturar, y da 1 aviso de fotograma por segundo). `LD_PRELOAD=~/vk/pila.so` imprime la
  pila al caerse. Imágenes y samplers separados (unidades TIC y TSC independientes, LINKED_TSC 0) e inmutables.
  Sesión 2: secundarios (vk_cmd_enqueue del runtime + `cmd_dispatch`; needs_cmd_queue en los secundarios), BlitImage
  con el motor 2D (objeto 0x502d en el subcanal 4, como nv50_blit_eng2d), ClearColor/DepthStencilImage (RT0/zeta a
  mano), eventos (palabra en GART), buffer views y texel buffers (TIC ONE_D_BUFFER); las unidades sin sampler llevan
  `dev->null_tsc` (sin TSC válido texelFetch devuelve 0); gl_FragCoord/gl_PointCoord → entradas con
  nir_lower_sysvals_to_varyings (el codegen no entiende load_frag_coord). Pruebas texel, blit, blit_espejo, limpiar,
  evento, secundario.
  Draws: `tvk_emit_draw` común; VB_INSTANCE_BASE = firstInstance; first_vertex/base_instance/draw_id van en AUX+0x700
  (CB_DATA en cada draw; el codegen nv50 no tiene registro para SV_BASEINSTANCE) y el shader los lee de c15. El divisor
  de VERTEX_ARRAY_FETCH se escribe siempre (es persistente). **Indirectos**: el hardware no lee argumentos de memoria;
  se graban como `tvk_cmd_indirect` y `tvk_run_cmd` (envío) manda hasta ahí, espera, lee los argumentos con la CPU y
  genera los draws. Pruebas instancias, inst_indices, indirecto, indirecto_idx.
  Imágenes 1D, cubo y 3D (`tvk_view_tic` por tipo de vista). 3D en mosaico **sin profundidad** (bloques de ≤32 filas,
  como nv50 para 3D): cada nivel lleva sus rebanadas seguidas y `tvk_image_layer_size(img, nivel)` da el paso entre
  rebanadas (arrays: layer_stride); `tvk_image_addr` vale para capa o rebanada (copias, blit, borrado, RT). Pruebas
  cubo, tex3d, array, tex1d.
  DispatchIndirect igual que los draws (`tvk_cmd_indirect.dispatch`; estado en `tvk_flush_compute`, lanzamiento en
  `tvk_emit_dispatch`); calculo.c `indirecto` con los argumentos escritos por la GPU. Pruebas mezcla, plantilla
  (D24S8) y consultas (oclusión = 1024 muestras exactas, marcas de tiempo crecientes).
  Comprimidos BC1–BC5 (`fmt->blk` = 4; bpp por bloque, kind 0x70): disposición, copias y subresource layout en
  bloques (`tvk_fmt_blocks`); solo en mosaico. BC6H/BC7 son de Fermi (nv50_formats: uso `t` = 0 en nv50): van
  emulados (`TVK_FMT_EMUL`, blk = 0): la imagen guarda RGBA8 (BC7, sRGB con TVK_FMT_SRGB) o RGBA16F (BC6H, alfa 1) y
  CopyBufferToImage pone una parada `TVK_IND_DECODE` que descomprime con util/format/u_format_bptc en la memoria de
  subida (tvk_decodificar en tvk_device.c) y luego M2MF a la imagen. Los bloques originales se guardan además en una
  «sombra» lineal detrás de la imagen (`img->sombra`, `sombra_capa`, `sombra_nivel[]`; solo la toca M2MF, así que el
  kind de las páginas da igual): CopyImageToBuffer lee de ella, CopyImage entre emulados copia lo descomprimido y la
  sombra, hacia un formato de 16 bytes por texel o bloque copia la sombra y desde uno lo copia a la sombra y lo
  descomprime con otra parada (`tvk_descomprimir_a_imagen`, vía la memoria de subida). Solo se escriben con copias
  (no son render target ni almacenamiento), así que la sombra no se desincroniza. Con eso `textureCompressionBC` está
  encendido (DXVK 1.10 lo exige). Pruebas bc1 (triangulo), formatos lee BC6H/BC7, formatos bloques (3×2 bloques,
  rowLength y offset, BlitImage a RGBA8) y formatos bloques_copia.
  Tabla de formatos ampliada con nv50_formats.c (enteros sin filtro lineal, mezcla ni blit: `TVK_FMT_INT`; swizzle
  ONE → ONE_INT en enteros). `pruebas/formatos.c` (lee/escribe/borra/vertices, un formato por línea). A2B10G10R10_SNORM
  como textura sale UNORM en el hardware: solo vértice.
  Features de estado encendidas con `pruebas/estado.c` (independentBlend, fillModeNonSolid, depthClamp, depthBiasClamp,
  wideLines, logicOp, depthBounds, samplerAnisotropy, largePoints; occlusionQueryPrecise por `consultas`; inheritedQueries por `consulta_sec`: los secundarios
  se reproducen en el primario, así que la consulta abierta en él los cuenta). Puntos:
  POINT_SIZE 1 al iniciar, POINT_SPRITE_ENABLE en listas de puntos y modo de polígono POINT, gl_PointCoord (entrada
  PCOORD, semántica 20) con POINT_COORD_REPLACE_MAP como nv50_sprite_coords_validate. Lo común de las pruebas nuevas
  está en `pruebas/comun.h`.
  Distancias de recorte/eliminación (el runtime ya las junta; mapa tras la posición, CLIP_DISTANCE_ENABLE/MODE).
  imageCubeArray (prueba cubo_array) y shaderImageGatherExtended: los desplazamientos de textura no inmediatos y
  textureGatherOffsets se bajan con nir_lower_tex (el hardware solo tiene inmediatos). textureGather con componente
  ≠ 0: el emisor nv50 ignora `gatherComp` (el hardware devuelve la fuente X de la TIC), así que el shader usa otra
  unidad (`tvk_slot.comp`) y al enlazar va la TIC de la vista con ese componente en X (`tvk_view_gather_tic`, creada
  la primera vez; el descriptor guarda la vista). Visto una vez (no reproducido en 23 pasadas): `consultas` sin dibujar nada,
  oclusión 0, justo después de desplegar.
  dualSrcBlend sin cambios en el driver (el codegen pone el índice 1 en COLOR1; prueba doble_fuente).
  VK_KHR_draw_indirect_count: como los indirectos, con `count_bo` leído por la CPU al enviar (pruebas ind_cuenta,
  ind_cuenta_idx).
  Caché de shaders: `serialize`/`deserialize` guardan el código final y la recolocación del codegen (RelocInfo +
  RelocEntry de 20 B; RelocEntry::apply borra los bits, así que se recoloca otra vez en la nueva posición);
  `dev->vk.mem_cache` (la de los pipelines sin caché) y disco (`disk_cache_create("tesla_af", sha de compilación)`).
  Prueba estado `cache` (shader con bucle cargado en otra posición); `TVK_DEBUG_CACHE=1` avisa al cargar.
  Imágenes de almacenamiento (`pruebas/imagenes.c`): en cálculo, ranuras g[] detrás de los SSBO (el codegen suma
  `num_ssbos` = `sh->ssbo_count` al índice de `image_*`; `sh->img[]`), GLOBAL(i) con el modo de mosaico y los 12 datos
  de superficie en AUX BUF_INFO (`tvk_storage_info`, como nv50_compute_validate_surfaces); 3D = rebanadas apiladas en y
  (mosaico sin profundidad); arrays: filas entre capas = layer_stride/pitch, así que con uso STORAGE el layer_stride se
  alinea a una fila de bloques del nivel 0 (en niveles > 0 con varias capas puede no cuadrar: aviso). Solo en mosaico
  (las features de almacenamiento no salen en lineal). Texel buffers de almacenamiento: g[] lineal, por eso
  minTexelBufferOffsetAlignment = 256. En gráficos no hay memoria global: imageLoad → txf e imageSize → txs con la TIC de
  la vista (las vistas con uso STORAGE también tienen TIC); escrituras y atómicos se quitan con aviso.
  Sin formato en el shader (shaderStorageImage{Read,Write}WithoutFormat, que DXVK 1.10 exige): el codegen
  (handleSUSTP/SULDP) necesita el formato al compilar, así que `tvk_lower_image_sin_formato` hace una cadena de if
  sobre los formatos de almacenamiento del mismo tipo (float/int/uint) comparando con el enum pipe_format que el
  driver deja en la palabra libre 0x14 del bloque de la superficie (TVK_SU_INFO_FORMAT; texel buffers: d->pformat).
  Pruebas imagenes `sin_formato` y `texel_sin_fmt`.
  Índices calculados en arrays de descriptores (shader{UniformBuffer,SampledImage,StorageBuffer,StorageImage}
  ArrayDynamicIndexing): la unidad de textura y las ranuras c[]/g[] van en la instrucción, así que `tvk_cadena` hace
  una cadena de if que clona el acceso por elemento (texturas y samplers en tvk_lower_tex_instr, anidadas si van con
  índices distintos; imágenes en tvk_image_emite; UBO/SSBO en tvk_lower_buf_dyn_instr tras explicit_io, sobre todas
  las ranuras del shader). Texturas en cálculo: `tvk_emit_textures` (compartida con el 3D, etapa 3 = objeto de cálculo,
  BIND_TIC/BIND_TSC y TIC/TSC_FLUSH del CP); antes no se ligaban y leían 0. Prueba imagenes `indices`.
  SSBO en los shaders gráficos (lectura, que Vulkan 1.0 exige; el 3D no tiene memoria global): cada SSBO de un
  VS/GS/FS tiene además una unidad de textura (`tvk_slot.ssbo`, `sh->ssbo_unit[]`) con la TIC R32UI de toda su
  VkDeviceMemory (`tvk_memory_ssbo_tic`, una por memoria y no por desplazamiento: los dinámicos cambian en cada
  draw); {desplazamiento en palabras, tamaño} en AUX `TVK_CB_AUX_SSBO(etapa, i)` y `tvk_lower_ssbo_gfx_instr` hace
  un texelFetch por palabra (fuera del tamaño, 0; get_ssbo_size del AUX). Solo 32 bits; escrituras y atómicos se
  quitan con aviso. TIC de 2^27 palabras como máximo (512 MiB de memoria). Prueba imagenes `ssbo_graficos`.
  Opciones de NIR propias (`tvk_nir_opts`: copia de las del codegen, que no se toca): lower_int64_options = ~0 y
  `nir_lower_int64` en tvk_lower_nir (shaderInt64; quedan pack/unpack, constantes y cargas de 64 bits, que el codegen
  sí sabe), lower_mul_high (el MUL alto que expande nv50 con productos de 16 bits pierde acarreos: umulExtended y la
  multiplicación de 64 bits salían mal) y `nir_lower_alu` (bitfieldReverse y bitCount: las opciones de nv50 piden
  bajarlos pero el codegen no la llama; OpenGL 3.3 no los tenía). ufind_msb/ifind_msb/find_lsb (findMSB, findLSB y
  la división de 64 bits): Tesla no tiene BFIND y NIR solo los baja a uclz/find_msb_rev, así que
  `tvk_lower_find_msb_instr` hace una búsqueda binaria. Límite conocido: la negación entera suelta es un CVT que
  satura (−INT_MIN da INT_MAX); no tiene arreglo sin tocar el codegen (no conoce isub y su algebraic crea ineg de
  x·−1), y en 64 bits afecta a multiplicaciones por constantes negativas con la palabra baja 0x80000000. Prueba v11
  `int64`.
  vkmark (extraído en ~/vk/raiz, LD_LIBRARY_PATH a su lib) va entero sin ventana (`--winsys headless`, 129 puntos);
  con `--winsys wayland` se cae su plugin al crear la ventana con niri (wl_proxy_get_version de NULL), no el driver.
  robustBufferAccess (`pruebas/robusto.c`): las ranuras g[] ya cortan en su límite, pero cada acceso fuera da una
  trampa (TRAP_MP GLOBAL_LIMIT_READ en el dmesg), así que con la robustez del pipeline activada los SSBO pasan por
  nir_lower_robust_access (tamaño de AUX con BUFQ; lectura fuera → desplazamiento 0, escritura/atómico en un if).
  UBO (fuera del buffer de constantes da 0) y vértices (VERTEX_ARRAY_LIMIT) no dan trampa.
  Multimuestreo 4x (`pruebas/muestras.c`): las 2x2 muestras de un píxel son un bloque de la superficie (ms_x = ms_y = 1,
  todo en muestras: RT/ZETA_HORIZ, copias, 2D, TIC TWO_D_NO_MIPMAP de 2w x 2h); tipos de memoria con muestras sin
  compresión (0x78 32 bits, 0x7c 64, 0x6e Z16, 0x1a Z24S8, 0x42 Z32F; 128 bits igual): TVK_MAX_MEMORY_TYPES 16 (con 8
  se desbordaba). Solo 4x: las posiciones de 2x y 8x de nv50 van en otro orden que las estándar de Vulkan.
  Resolución con el motor 2D (`tvk_resolve`: bilineal, ORIGIN_CORNER, centro del bloque; enteros = muestra 0), al
  acabar el render pass y en ResolveImage. AUX: tabla de desplazamientos por muestra (MS_OFFSET, al iniciar),
  (ms_x, ms_y) por unidad de textura (TEX_MS + 0x100 en el FP), posiciones (SAMPLE_OFFSET). Sombreado por muestra:
  SAMPLE_SHADING (1 si no; 0 da INVALID_VALUE) y FP_MULTISAMPLE si el FS lee gl_SampleID/Position o hay
  minSampleShading (va en hash_state).
  Shaders de geometría (`pruebas/geometria.c`): segmento GP del código, slots como el VP (también gl_Layer y
  gl_ViewportIndex), c0 de empuje en el buffer 124 y UBO en 48+j; el VP → GP con el mapa de nv50_vp_gp_mapping y el
  GP → FP con GP_RESULT_MAP (mapa iniciado a 0x80). Recursos por etapa del hardware (0 VP, 1 GP, 2 FP). Invocaciones:
  el hardware no las tiene; `tvk_lower_gs_invocations` mete el cuerpo en un bucle de N vueltas con EndPrimitive
  (vertices_out × N, máximo 1024). gl_PrimitiveID y gl_Layer en el FS → entradas (como valor del sistema el codegen
  lee la dirección del GS y no dibujaba nada).
  **TLB del PFIFO**: el kernel no la descarga nunca (nv50_vmm_flush no incluye el FIFO), así que el FIFO no ve bien
  los BOs nuevos (lee ceros o datos viejos). Los índices que se leían con una entrada IB desde el BO del usuario
  fallaban de vez en cuando (consultas, inst_indices, plantilla: «no dibuja nada»; con una cuarentena de BOs que
  obliga a direcciones nuevas, 19 de 20). Ahora `tvk_device_run` los copia al anillo con la CPU al enviar (salvo
  si la GPU escribe ese BO en las mismas órdenes, o si no caben sin hacer crecer el anillo); vkmark igual (129).
  Transform feedback (`pruebas/xfb.c`): estado de STRMOUT en el shader a partir de `nir->xfb_info` (`tvk_xfb_state`,
  como nv50_program_create_strmout_state: un buffer intercalado con el paso de Vulkan; varios, separados con
  num_attribs = paso/4); el registro de cada salida sale de po.out[] por semántica TGSI (tgsi_get_gl_varying_semantic).
  Buffers, desplazamientos (STRMOUT_OFFSET) y LIMIT_MODE_OFFSET al empezar; cada draw solo pone STRMOUT_MAP (en
  el enlace; las salidas que el FP no lee se añaden al mapa). Contadores: al acabar, consulta 0x0d005002|b<<5 a la
  memoria de subida y M2MF de los 4 bytes (+4) al contador; al reanudar y en DrawIndirectByteCount se leen con la
  CPU al enviar (`tvk_cmd_indirect.kind`), no con el FIFO. Pipelines sin FS → `tvk_fs_vacio`. Consultas de XFB
  (`tvk_query.c`, 64 bytes): COUNTER_RESET de TRANSFORM_FEEDBACK y GENERATED_PRIMITIVES al empezar, y al acabar
  QUERY_GET 0x05805002 / 0x06805002 (forma de 64 bits: { valor u64, tiempo }) en +16/+32 y una valla corta
  0x00005010 en +0; el valor final es el resultado, así que CopyQueryPoolResults es una copia M2MF (prueba xfb
  `consulta`).
  Estadísticas del pipeline (160 bytes por consulta): igual que XFB con los 8 contadores de nv50 (VFETCH vértices y
  primitivas, VP, GP, GP prims, RAST pre/post recorte, ROP píxeles = FS) en +16 + 16·i. El cálculo no tiene
  contador: con la consulta activa, los dispatch directos suman al grabar (`cmd->stat.sum`) y los indirectos al
  enviar (`tvk_cmd_indirect.stat_cell`) en un u64 de la memoria de subida que el final copia con M2MF a +144;
  cada envío lo devuelve primero a la suma de los directos (`cmd->stat_cells`). Teselación: 0. Pruebas geometria
  `estadisticas` (todo exacto: FS = 1024 píxeles) y v11 `estadisticas` (directo + indirecto, enviado dos veces).
  primitives_generated_query (48 bytes): contador GENERATED_PRIMITIVES, que solo cuenta con STRMOUT_ENABLE; sin
  XFB activo, `tvk_xfb_contar` lo enciende con los 4 buffers de tamaño 0 (y EndTransformFeedback lo deja así si
  la consulta sigue). Comparte contador con la consulta de XFB: la primera de las dos que empieza lo pone a 0; si
  la otra ya estaba activa (`cmd->gen`, en el mismo command buffer por fuerza), no lo toca y guarda una foto (XFB
  +48, generadas +32) que una parada `TVK_IND_QUERY_SUB` resta en la CPU antes de la valla. Pruebas xfb
  `generadas` (descarte, dibujo, GS, captura dentro) y `anidadas` (los dos órdenes). Sin varios flujos de XFB; límites por debajo de los mínimos de la especificación
  (paso 256: 64 atributos por buffer).
  Varios viewports (multiViewport, 16): VIEWPORT_*/DEPTH_RANGE/SCISSOR por índice; gl_ViewportIndex solo desde el GS
  (el VS no puede en nv50). Prueba geometria `viewports`.
  **Vulkan 1.2** (antes 1.1; apiVersion del dispositivo, de la instancia y del manifiesto ICD: meson.build
  `--api-version` y `desplegar.sh`; con el manifiesto en una versión menor el cargador la baja y no da las funciones
  nuevas, vkCmdDispatchBase = NULL). Para 1.2: shaderSubgroupExtendedTypes (sin tipos pequeños, no cambia nada),
  drawIndirectCount, extensiones que solo declaran (shader_float_controls, spirv_1_4, subgroup_extended_types,
  separate_stencil_usage) y GetBufferOpaqueCaptureAddress/GetDeviceMemoryOpaqueCaptureAddress a 0; sin
  bufferDeviceAddress (no hay memoria global en los gráficos) ni descriptorIndexing. Prueba v11 `v12` (shaders v12_* con
  --target-env vulkan1.2). Multiview: el draw se repite por vista con LAYER fijo (`tvk_draw.view_mask`) y gl_ViewIndex en AUX+0x70c;
  borrados de loadOp y ClearAttachments en las capas de las vistas; sin multiviewGeometryShader (el GS escribe LAYER).
  DispatchBase: base del grid en AUX+0x710 sumada a gl_WorkGroupID (`tvk_lower_base_wg_instr`). Plantillas de
  descriptores → escrituras normales. Subgrupos de 1 invocación (nv50 no tiene vote/ballot; solo BASIC en cálculo):
  `tvk_lower_subgroup_instr`, que también baja gl_LocalInvocationIndex (el codegen no lo tiene) y va tras
  nir_lower_system_values. Pruebas `pruebas/v11.c` (shaders v11_* con --target-env vulkan1.1) y geometria `multiview`.
  Extensiones sueltas (`pruebas/extensiones.c`): dynamic_rendering, imageless_framebuffer, create_renderpass2 (el
  runtime), extended_dynamic_state 1 y 2 (todo el estado ya sale de dynamic_graphics_state en cada draw),
  index_type_uint8 (ya estaba VB_ELEMENT_U8), host_query_reset, timeline_semaphore (syncobj con timeline de nouveau).
  Envío THREADED_ON_DEMAND: el envío espera con la CPU, así que con una espera antes de la señal el runtime pasa la
  cola a su hilo (con IMMEDIATE vkQueueSubmit se bloqueaba); por eso GetQueryPoolResults con WAIT reintenta un rato.
  depth_stencil_resolve: solo SAMPLE_ZERO: `tvk_resolve` con muestreo puntual de la muestra 0 (formato 2D en crudo
  por bpp), al acabar el render pass (`rp.zs_resolve`; un aspecto con NONE se repone después, ver más abajo).
  **Copias de un aspecto de D24S8/X8_D24** (`tvk_copia_zs_partido`): la palabra del hardware es Z24 << 8 | S8 y antes
  se copiaba entera (el estarcido escribía 4 bytes por texel en un buffer de 1). Ahora: imagen → temporal lineal
  (subida), M2MF con una «línea» por texel (3 bytes de profundidad desde +1 o 1 de estarcido, pasos 4 ↔ 4/1) y, al
  escribir, temporal → imagen (el otro aspecto se conserva). Lento en imágenes grandes (2047 texels por lanzamiento).
  CopyImage de un solo aspecto entre D24S8: las dos a temporales, los bytes del aspecto de uno a otro con M2MF (trozos
  de 3 o 1 bytes con paso 4) y el segundo al destino (`tvk_copia_imagen_zs_partido`). Pruebas extensiones
  `resolver_z`, `aspectos`, `borra_zs` (ClearDepthStencilImage: D24S8 por aspectos, D32F y D16).
  push_descriptor: un juego mutable por punto de enlace en el command buffer (`cmd->push_set`, fuera de los pools;
  los juegos se leen al grabar, así que reescribirlo no cambia los draws anteriores); prueba v11 `push`.
  vertex_attribute_divisor: el divisor ya venía del runtime; el 0 se escribe como UINT32_MAX (prueba extensiones
  `divisor`).
  conditional_rendering: COND_ADDRESS/COND_MODE del 3D y del cálculo sobre 32 bytes de la memoria de subida a cero
  con el valor (M2MF, entre serializaciones) en la palabra 1; NOT_EQUAL (o EQUAL si es invertida) compara las dos
  mitades, así que vale cualquier valor de 32 bits. Los borrados de imagen y de loadOp se sacan de la condición
  (`tvk_cond_pausa`); el 2D y el M2MF no la miran. Los indirectos, generados al enviar, heredan el estado. Las
  consultas se escriben aunque la condición sea falsa. Las invocaciones de cálculo de las estadísticas (que suma la
  CPU) bajo una condición: el dispatch directo deja una parada `TVK_IND_COND_STAT` y el indirecto mira la condición
  al resolverse; los dos leen el valor copiado en el bloque y solo suman si pasa. Pruebas extensiones
  `condicional` y v11 `condicional`.
  alphaToOne: el hardware no hace caso de MULTISAMPLE_CTRL_ALPHA_TO_ONE con MULTISAMPLE_ENABLE a 0, así que con 1
  muestra se enciende MULTISAMPLE_ENABLE (los bordes de los triángulos no cambian; prueba muestras `alfa_uno_1`).
  sampler_mirror_clamp_to_edge: el TSC ya tenía MIRROR_ONCE_CLAMP_TO_EDGE; solo faltaba anunciarlo (prueba estado
  `espejo`).
- custom_border_color: el runtime deja el color en `smp->vk.border_color_value` y la TSC lo guarda tal cual (bits
  crudos, también los enteros). El hardware no le aplica el swizzle de la TIC (de ahí el quirk de nv50 en GL), así
  que vale sin formato (`customBorderColorWithoutFormat`). Prueba estado `borde` (RGBA8, BGRA8, blanco opaco).
- maintenance4: GetDevice{Buffer,Image}MemoryRequirements ya existían (crean y destruyen el objeto); los pipelines
  no guardan el layout (ranuras resueltas al compilar, layouts de juego con referencias del runtime). `maxBufferSize`
  2 GiB. Prueba v11 `m4`; el shader `v13_tam.comp` se compila para vulkan1.3 (`LocalSizeId` solo sale en SPIR-V 1.6) y
  la prueba baja la palabra de versión a 1.5 (OpExecutionModeId es de 1.2).
- depth_stencil_resolve independiente: el motor 2D resuelve la palabra entera de D24S8; si un aspecto va con NONE, la
  región del destino se guarda antes en un temporal lineal (`tvk_zs_guardar`) y ese aspecto se repone después con los
  trozos de M2MF (`tvk_zs_restaurar`). independentResolve también (solo hay SAMPLE_ZERO). Prueba extensiones
  `resolver_z`.
- Memoria local (scratch): empieza con 256 B por hilo; un shader que pida más llama a `tvk_tls_crecer` al crearse
  (potencia de 2, hasta `TVK_TLS_MAX` = 4 KiB): BO nuevo en `dev->tls_nuevo` bajo `tls_lock`, y el siguiente envío
  (`tvk_tls_aplicar`, en el hilo de la cola con la gráfica parada) reprograma LOCAL_ADDRESS/SIZE del 3D y del
  cálculo y libera el viejo. Prueba v11 `local` (array de 2 KiB por hilo con índices dinámicos).
- depth_clip_enable: nv50 no separa recorte y clamp de profundidad (gallium igual): DEPTH_CLAMP_NEAR/FAR si
  `vk_rasterization_state_depth_clip_enable` es falso. provoking_vertex: PROVOKING_VERTEX_LAST ya salía del estado
  (sin `transformFeedbackPreservesProvokingVertex`). Pruebas estado `depth_clip` y `provocador`.
- line_rasterization (KHR y EXT): Bresenham es lo normal de nv50; RECTANGULAR_SMOOTH → LINE_SMOOTH_ENABLE; punteado
  LINE_STIPPLE = patrón << 8 | (factor − 1), como gallium. Sin líneas rectangulares. Prueba estado `punteado`.
- memory_budget: `pdev->heap_used[]` suma lo que reserva este proceso (no las importadas); presupuesto = el montón
  (el del sistema, como mucho lo usado más la RAM libre). Prueba extensiones `presupuesto`.
- shader_demote_to_helper_invocation: el DISCARD de nv50 ya es demote (`discard_is_demote`; spirv_to_nir convierte
  OpKill en demote). helperInvocationEXT con `nir_lower_is_helper_invocation` y load_helper_invocation = falso (nv50 no
  distingue los ayudantes de verdad y el emisor no sabe leer SV_THREAD_KILL). Las salidas del FS van a temporales
  (`nir_lower_io_vars_to_temporaries`): leer una salida daba load_output, que el codegen toma por leer el framebuffer
  (LAYER/SAMPLE_INDEX, abortaba). Prueba estado `demote` (dFdx de helperInvocationEXT en los píxeles vecinos).
- vertex_input_dynamic_state: gratis, los atributos ya se emiten de `dyn->vi` en cada draw y el shader no depende
  del formato. Prueba extensiones `vi` (dos SetVertexInputEXT con pasos/desplazamientos/formatos distintos).
- Lote de extensiones casi gratis: copy_commands2 y synchronization2 (el driver ya implementaba las variantes 2; el
  runtime da las 1), load_store_op_none (NONE no borra y el store se ignora), primitive_topology_list_restart (el
  reinicio de nv50 vale para listas), shader_expect_assume (spirv_to_nir los ignora).
- terminate_invocation: `nir_lower_terminate_to_demote` + `nir_lower_halt_to_return` + `nir_lower_returns` (el codegen
  no sabe de halt). Prueba estado `terminar`: bucle del que solo se sale terminando.
- zero_initialize_workgroup_memory: `nir_zero_initialize_shared_memory` tras bajar shared, y otra vez
  tvk_lower_subgroup_instr por el load_local_invocation_index que mete. Prueba v11 `cero` (sin la bajada leía basura).
- Cubos sin costuras: `NVA0_3D_TEX_MISC = SEAMLESS_CUBE_MAP` en la inicialización (antes 0, como GL: filtraba con
  costuras). En cálculo sin comprobar: la clase NV50_COMPUTE (0x50c0) no tiene TEX_MISC (NVA3_COMPUTE sí, pero MCP89 no
  la usa). Por ser global no hay EXT_non_seamless_cube_map. Prueba triangulo `costuras` (lineal junto a la arista
  +X/+Z = mitad rojo, mitad amarillo).
- color_write_enable: gratis, COLOR_MASK se emite en cada draw con `color_write_enables`. Prueba extensiones `escritura`.
- integer_dot_product: nir_opt_algebraic baja los dot 4×8/2×16 (las opciones de nv50 no tienen has_*dot) y las sumas
  saturadas (lower_*add_sat). Sin shaderInt8 solo valen los empaquetados y los vectores de 32 bits. Prueba v11 `punto`.
- pipeline_creation_feedback y cache_control: los da el runtime (vk_pipeline). La prueba v11 `retro` cambia una
  constante del SPIR-V por una al azar: si no, el shader sale de la caché de disco y FAIL_ON_PIPELINE_COMPILE_REQUIRED
  crea el pipeline (válido, pero la prueba no comprobaría nada).
- inline_uniform_block: los bloques de un conjunto van a un BO GART propio (`set->inl`, cada bloque alineado a 256) que
  se ve como **un solo UBO** (descriptor `layout->inline_desc`): vulkan_resource_index da (ranura, desplazamiento del
  bloque). Así 12 UBO + 4 bloques caben en las 14 ranuras c[]. Escritura, copia y plantilla con `tvk_inline_write`.
  Prueba v11 `inline`.
- image_robustness: `nir_lower_robust_access` sobre image_deref_* (las superficies g[] no comprueban límites: imageLoad
  fuera leía basura). El paso compara la coordenada de 4 componentes con el tamaño replicado (xyyy): antes se ponen a
  0 las de relleno (`tvk_coord_ceros_instr`), que eran indefinidas. texelFetch fuera ya da 0. Prueba robusto `imagenes`.
- bufferDeviceAddress: Tesla no tiene direcciones globales de 64 bits. En cálculo, una ranura g[] más
  (`tvk_slot.global`, tras las de los conjuntos y antes de las imágenes) con base 0 y límite 4 GiB: load/store/atomic
  _global → *_ssbo con los 32 bits bajos. En gráficos, una unidad de textura con la TIC RGBA32UI de [0, 2 GiB)
  (`tvk_global_tic`; R32 solo llegaría a 512 MiB): texelFetch de addr>>4 y la palabra (addr>>2)&3; sin escrituras.
  Los BO caen hacia 0x20000000; una memoria con DEVICE_ADDRESS por encima de 2 GiB da OUT_OF_DEVICE_MEMORY. Los envíos
  de un command buffer que usa la memoria global (`cmd->usa_global`) llevan todas las memorias con dirección
  (`dev->bda`, sin repetir handles). Pruebas v11 `bda` (lista enlazada, escritura, atómico) y extensiones `bda` (FS).
- compilar-pruebas.sh enseña los errores de glslang (antes iban a /dev/null y con set -e se paraba sin decir nada,
  dejando en el Mac los binarios viejos).
- vulkanMemoryModel(+DeviceScope): solo anunciarlo; el codegen ya convierte las barreras con ámbito en MEMBAR CTA/GL.
  Prueba v11 `modelo` (controlBarrier acquire/release, atomicStore/atomicLoad con semántica).
- **Vulkan 1.3**: apiVersion 1.3 en el dispositivo, la instancia, meson.build (`--api-version`) y desplegar.sh.
  Lo que faltaba: private_data y tooling_info (del runtime), texel_buffer_alignment (256, sin la variante de un
  texel), subgroup_size_control (min=max=1, requiredSubgroupSizeStages=COMPUTE, maxComputeWorkgroupSubgroups=512)
  y computeFullSubgroups. Prueba v11 `v13` (features obligatorias, propiedades, órdenes del núcleo, datos privados,
  herramientas); v11 crea ahora la instancia con 1.3.
- **DXVK**: el DXVK actual pide fragmentStoresAndAtomics (Tesla no escribe en memoria desde gráficos), shaderInt16,
  8/16 bits en SSBO, descriptorIndexing con update-after-bind, scalarBlockLayout y maintenance5/6. DXVK 2.0–2.2
  piden por base 1.3 + bufferDeviceAddress, vulkanMemoryModel, robustness2 (robustBufferAccess2 y nullDescriptor);
  el resto lo pide el frontend según el nivel: D3D9 solo cosas que ya hay. Objetivo: DXVK 2.2 con D3D9.
  Código de DXVK en fuentes/dxvk (fuera de git) para mirar los requisitos.
- VK_EXT_robustness2: lecturas de SSBO acotadas con `tvk_robust_load_instr` (dentro de un if; 0 fuera, sin tocar
  memoria); nir_lower_robust_access sigue con escrituras y atómicos (sus lecturas van al desplazamiento 0, que es
  semántica de robustez 1). Con nullDescriptor activado los SSBO y las imágenes se acotan siempre (un descriptor nulo
  tiene tamaño 0; su ranura g[] lleva a la dirección 0, que da trampa), y el bit va en `tvk_hash_state`. UBO nulo o sin
  descriptor → `dev->ceros` (256 bytes a cero en GART, en todos los envíos): un c[] sin buffer lee la dirección 0 y da
  TRAP_CCACHE. robustUniformBufferAccessSizeAlignment 256 (lo de fuera del c[] da 0), Storage 4. Texturas, texel
  buffers e imágenes nulos y buffers de vértices nulos ya daban 0. Prueba robusto `nulos` (ROB_TODO=1 enseña todos
  los fallos).
- CTS: cts/compilar-cts.sh (VK-GL-CTS vulkan-cts-1.3.10.0 en fuentes/cts, obra en fuentes/cts-obra, imagen
  tesla-cts = tesla-mesa + cmake, libpng, libgl/egl-dev, cargo; también deqp-runner 0.24). cts/lanzar-cts.sh PARTE…
  (partes = ficheros de mustpass/main/vk-default; FILTRO=regex, FRACCION=n) copia deqp-vk, datos y listas a ~/vk/cts
  (sin rsync en el Mac: tar por ssh si cambia la huella del binario), lanza deqp-runner con 2 hilos y trae
  failures.csv/results.csv a fuentes/cts-res/PARTE. Un caso suelto: en ~/vk/cts, `./deqp-vk --deqp-case=…
  --deqp-log-filename=/tmp/x.qpa --deqp-archive-dir=$HOME/vk/cts` y grep de ERROR/<Result en el .qpa; MESA_DEBUG=1
  enseña los mensajes del codegen.
- CTS api.info (2026-12-10): 5695 bien, 37 mal. Quedan: BLIT_SRC/DST en formatos que el motor 2D no convierte
  (enteros, 16 bits, snorm, srgb, comprimidos…: hace falta blit por shader) y maxTransformFeedbackBufferDataSize/
  Stride 256 (Vulkan pide 512; límite de nv50).
- Input attachments (núcleo 1.0, faltaban): el descriptor como una imagen muestreada (TIC de la vista, que ahora se
  crea también con INPUT_ATTACHMENT), ranura de textura, y en tvk_preprocess_nir del FS nir_lower_input_attachments
  antes de pasar gl_FragCoord a entrada (el codegen no sabe load_frag_coord) + `tvk_ia_sin_capa_instr` (sin capa:
  la vista 2D tiene TIC TWO_D; sin multiview la capa es 0) + dce. CTS renderpass input: 113 bien, 1 mal
  (attachment_allocation.input_output.14, muchos formatos).
- pointSizeRange hasta 64 (como nv50 de GL); maxMipLevels según la extensión (3D: 12).
- **D3D9 con DXVK 2.2 funciona** (64 y 32 bits): `pruebas/dxvk.sh [64|32]` (Wine 11.23 wow64 de Kron4ek y DXVK 2.2
  en ~/vk del Mac, prefijo ~/vk/wine-prefijo; descargas en fuentes/descargas; .exe con mingw en la imagen
  tesla-mingw, pruebas/d3d9/Containerfile). Lo que hizo falta:
  - Sin monitor conectado al Mac (DP y HDMI «disconnected») niri no anuncia wl_output y Wine no ve pantallas ni por
    Wayland ni por X11 («Failed to read display config», DXVK sin adaptadores) → driver gráfico «null» de Wine por
    omisión (DXVK presenta por GDI); `WINE_GRAFICOS=wayland` con monitor. winewayland de Wine 11 necesita
    libxkbregistry y libwayland-client 1.26 (wl_fixes), que se sacan de los .deb a ~/vk/wine-libs.
  - Una ventana oculta no tiene superficie con winewayland: la prueba hace ShowWindow.
  - 32 bits (wow64): VK_EXT_map_memory_placed (mmap MAP_FIXED de toda la memoria en la dirección de Wine; RESERVE →
    mmap PROT_NONE; `mem->map_size`, que FreeMemory respeta) + anunciar KHR_map_memory2. Prueba extensiones
    `colocado`.
  - deviceUUID como nv_device_uuid (chipset, fabricante, dispositivo, PCI) y VK_EXT_pci_bus_info: Wine empareja la
    GPU de Vulkan con la de EGL (nouveau GL) por UUID.
- **BlitImage con vk_meta** (`tvk_meta.c`): el motor 2D fallaba en 91 de 675 casos del CTS de blit de color (16 bits,
  snorm, RG, 565, emulados, enteros; DATA_ERROR) y no separaba los aspectos de D24S8; vk_meta (dynamic rendering, push
  descriptors, `use_rect_list_pipeline`: su VS + GS para la capa y la topología META_RECT_LIST = 11 cae en TRIANGLES
  en `tvk_prim`) los pasa todos. Sus buffers (`cmd_bind_map_buffer`) van a la memoria de subida con una
  tvk_device_memory de mentira (`cmd->meta_mems`). Antes y después se guarda/repone el estado gráfico (cmd->gfx, el
  estado dinámico, vi/sl y el push set 0, que se aparta); todo se reemite en cada draw. Sin stencil export: el
  estarcido va por pasadas de discard. Vista de solo estarcido de D24S8 → `tvk_tic_estarcido` (G24R8 UINT, fuente R;
  antes leía la profundidad). BLIT_SRC/DST en todo lo muestreable/dibujable en mosaico. Resolución sigue con el 2D.
  desplegar.sh copia a un temporal y hace mv (no pisa la .so que tiene cargada un CTS en marcha).
- ClearColorImage: el color se empaqueta con la CPU (`util_format_pack_rgba`: sRGB, 565, 4444, e5b9g9r9… exactos) y se
  borra con un RT entero del mismo tamaño (R8/R16/R32/RG32/RGBA32_UINT), que escribe los bits tal cual; vale también
  para formatos que no son render target. CTS image_clearing clear_color_image: 723 bien (antes 24 mal).
- unnormalizedCoordinates: en Tesla van en la TIC, no en la TSC (el bit de la TSC es de Kepler). Cada unidad de
  textura apunta la unidad de sampler con la que se usa (`tvk_slot.smp_par`, en tvk_lower_tex_instr; 0xff si son
  varias) y `dev->tsc_unnorm` marca los samplers no normalizados; al enlazar, con uno de esos va
  `tvk_view_unnorm_tic`: sin NORMALIZED_COORDS y **como RECT de GL** (TWO_D_NO_MIPMAP con la dirección, el tamaño y
  el mosaico del nivel de la vista; solo quitar el bit no hacía nada). CTS pipeline.sampler: 23 arreglados.
- Muestrear profundidad da (D, 0, 0, 1) (antes (D, D, D, 1) como en GL): todos los casos de pipeline.sampler con
  formatos de profundidad fallaban.
- Color de borde según la vista (como PIPE_QUIRK_TEXTURE_BORDER_COLOR_SWIZZLE_NV50 de GL). Visto en el hardware con
  bordes de prueba: sin gather devuelve el borde XYZW **sin reordenar** (solo aplica las fuentes ZERO/ONE de la TIC);
  textureGather devuelve siempre borde.x; en texturas enteras el componente del borde sale 0 (ni en crudo ni como
  float: sin arreglo, ~500 casos de border_swizzle con enteros). Cada vista guarda `borde_clave` (de dónde sale cada
  salida: 0, 1 o R..A del borde, tras el swizzle y con 0/1 donde el formato no tiene componente) y cada sampler con
  CLAMP_TO_BORDER crea TSC variantes por clave (`tvk_sampler_tsc_borde`, hasta 8; `dev->tsc_smp` entrada →
  sampler). Al enlazar, cada unidad de sampler toma la clave de la unidad de textura con la que va (`smp_par`, que
  ahora se apunta en la unidad final, tras el gather). Los gather de un componente ≠ 0 tienen también su propia unidad
  de sampler (borde con ese componente en X, `tvk_borde_gather`). CTS border_swizzle (1/8): 2507 bien, 533 mal (todo
  enteros salvo 1).
- textureGather con comparación: el hardware devuelve la profundidad sin comparar. `tvk_lower_gather_cmp_instr` quita
  la comparación y compara en el shader (referencia OP texel) con la operación del sampler, que el driver escribe en
  AUX `TVK_CB_AUX_CMP(etapa, unidad)` si el shader lo usa (`sh->gather_cmp`; `smp->cmp`). CTS glsl.texture_gather
  depth32f (1/6): 45 bien.
- Variables globales del shader (shader_temp) → locales con nir_lower_global_vars_to_local en todas las etapas (antes
  solo VS/GS/FS): el codegen solo baja function_temp y en cálculo abortaba con «couldn't get DataFile for op
  store_deref» (27 caídas de robustness).
- Números de enlace dispersos (el CTS usa 0x7ffe y 0xfffe): el mapa de ranuras del shader usa índices compactos por
  conjunto (`map->bnum`, `tvk_map_idx`); antes solo veía los enlaces < 64. binding_model.shader_access: 27 arreglados.
- Resolución multimuestra de color con vk_meta (`tvk_meta_resolve`, una región por capa); el motor 2D promediaba
  mal snorm y otros formatos. Profundidad/estarcido siguen con el 2D (muestra 0). Los 59 casos de resolve pasan.
- bind_point graphics_compute: escriben en SSBO desde gráficos (Tesla no puede); sin arreglo.
- Memoria global (direcciones de buffer): alguna pasada del nivel 1 del codegen nv50 estropea los accesos a g[]
  (escrituras perdidas, datos en el registro de dirección → fallos de página, a veces VK_ERROR_UNKNOWN al compilar).
  Los shaders con memoria global se compilan con optLevel 0 (`TVK_GOPT=1` para volver al 3, `TVK_OPT=n` fuerza
  cualquiera). La ranura global escribe tamaño 0xffffffff en AUX. ssbo.phys: todos pasan. Los BDA de fragmentos
  usan imageStore desde fragmentos (Tesla no puede). `TVK_DEBUG_BDA=1` imprime dirección/dominio de cada memoria BDA.
- Ojo al probar con variables: `VAR=$e` con e vacío deja VAR definida (getenv no es NULL).
- Fallos del codegen nv50 sorteados en `tvk_lower_final_instr` (última pasada NIR antes del codegen):
  - image_atomic_swap: from_nir no añade src[4] (src_components[4] = 0) → aserción en handleSUREDP. Se pasa
    num_components = 2 con src[3] = (comparación, dato). CAS de imagen: los 64 casos pasan.
  - image_load recortado a < 4 componentes → handleSULDP lee getDef(1..3). Se amplía a 4.
  - Atómico compartido sin usar el resultado → la DCE deja el ld.lock con flagsDef colgando (aserción en
    emitFlagsWr). Se guarda el resultado en s[0x1c] (libre, antes de TVK_SHARED_BASE).
  - load_shared: LoadPropagation mete s[] como operando del uso aunque haya escrituras o barreras entre medias. Un
    AND con 0xffffffff de AUX (TVK_CB_AUX_UNOS_OFFSET, escrito al iniciar) fija la lectura. memory_model
    write_after_read con payload compartido: pasan.
- `TVK_BACKTRACE=1`: traza al abortar o en SIGSEGV; resolver aquí con
  `addr2line -f -C -e fuentes/salida/libvulkan_tesla.so 0x...` (en el Mac no hay gdb).
- FP_CONTROL_MULTIPLE_RESULTS: numColourResults de from_nir cuenta variables (un array `out vec4 o[3]` es una) y
  sin el bit el hardware repite el resultado 0 en todos los RT; se cuentan las salidas de color. output_location:
  30/30. Entradas y salidas con índice dinámico → cadenas de accesos directos (preprocesado).
- `TVK_DEBUG_SHADER` también imprime las tablas in/out (sn, si, máscara, hw) de los shaders gráficos.
- Pendiente (raro en la práctica): imágenes de almacenamiento con capas en niveles > 0 y cubos con capa base
  (shader_access storage_image *_base_mip / cube*_base_slice, 78 casos); descriptorset_random con 12 UBO + bloques
  inline en 3-4 conjuntos (faltan ranuras: c0 son las constantes de empuje).
- GS con una sola invocación que lee gl_InvocationID: = 0 (el codegen no tiene sreg y abortaba). geometry.instanced
  pasan. Pendiente: invocaciones emuladas en bucle cuyo total pasa de 1024 componentes de salida
  (output_vary_by_*_instancing); haría falta repetir el draw por invocación.
- Transform feedback: maxTransformFeedbackBufferDataSize/Stride = 512 (el mínimo de la especificación; el CTS
  fallaba todos los simple.* por eso). Con un buffer (intercalado) el paso llega a 2048; con varios (separado) el
  hardware solo da 64 atributos por buffer (256 bytes): limitación conocida. transform_feedback: 2 fallos en ~250.
- Repetición de los 374 fallos de la pasada amplia (2026-12-10): 254 Pass, 117 Fail, 2 Crash (antes 183/175/11).
- interpolateAtSample/AtOffset: from_nir usa PIXLD e interpolación con desplazamiento (nv50 no los tiene: abortaba).
  `tvk_lower_interp_at_instr`: valor + ddx·dx + ddy·dy (posición de muestra de AUX SAMPLE_OFFSET; sin ffma, nv50
  no la tiene). Las entradas centroid/sample se leen de una copia sin centroid que comparte driver_location.
  sample_interpolate_at_* y sample_interpolation_consistency: 18/18. Con minSampleShading > 0 los fixups fuerzan
  la interpolación por muestra (force_persample_interp) y el desplazamiento se cuenta desde gl_SamplePosition.
  Índice no uniforme en el array de entradas (nonuniform_interpolant_indexing): se calcula cada elemento con sus
  derivadas en todos los píxeles y se escoge con bcsel; por eso en el FS las entradas indirectas se bajan a if/else
  después de esta pasada (en tvk_lower_nir) y no en el preproceso. multisample_interpolation + min_sample_shading:
  77/77; glsl.indexing.varying_array: 64/64.
- DXVK con monitor (2026-12-10): `WINE_GRAFICOS=wayland pruebas/dxvk.sh` → 64 y 32 bits «todo bien», presentando
  por una swapchain Vulkan real de tesla en la sesión niri (R8G8B8A8_UNORM, MAILBOX y FIFO, 5 imágenes).
- Multiview y consultas: una consulta (o marca de tiempo) dentro de un render pass con N vistas ocupa N seguidas;
  el total va en la primera y las demás se marcan disponibles con 0 (`query_vistas_extra`). multiview *queries*: 84/84.
- EXTENDED_USAGE en GetPhysicalDeviceImageFormatProperties: funciones = unión de los formatos compatibles (misma
  clase de tamaño; comprimidos solo con su par sRGB/lineal; profundidad no). extended_usage_bit_compatibility:
  1658 Pass, 0 Fail.
- Limitación: vistas sRGB con swizzle que mueve el alfa a RGB o RGB al alfa (image_view ...srgb.component_swizzle
  a_r_g_b/b_a_r_g/g_b_a_r: 63 fallos). nv50 hace la conversión sRGB en los canales RGB de salida, tras el swizzle.
- Dynamic rendering suspendido/reanudado: con RESUMING no se aplican los loadOp y con SUSPENDING no se resuelve al
  acabar. dynamic_rendering basic: 15/15; random + basic de primario y secundarios: 415/415.
- `RELEASE=1 ./compilar.sh`: buildtype release, NDEBUG, CFLAGS -march=core2 -msse4.1 (P8600; gcc 14 no tiene
  -march=penryn y -Dc_args con coma no se separa) → fuentes/salida/release/. Suite propia entera con ella.
- gl_ClipDistance[i] con i dinámico en GS (entrada compacta): el codegen cuenta el índice en vec4 y no en
  componentes. Opciones NIR de tesla con support_indirect_inputs/outputs = 0 → nir_lower_indirect_derefs_to_if_else_trees
  también baja los arrays compactos. clipping.user_defined *dynamic_index*: 64/64; clipping entero sin fallos.
- EarlyFragmentTests + gl_FragDepth: la salida de profundidad pasa a shader_temp (se ignora, como pide la
  especificación). early_fragment: 22/22.
- XFB con un solo buffer de Vulkan escrito que no es el 0 (xfb_buffer = 1): el modo separado con buffers vacíos
  delante escribía desplazado. Ahora va intercalado en la ranura 0 del hardware (so_unico/so_hw0; Begin/End
  traducen índices de Vulkan ↔ ranuras). transform_feedback (todo menos fuzz + 100 fuzz): 55545 Pass, 1 Fail.
  Quedan 2 fuzz con structs anidados (random_vertex.nested_structs_instance_arrays.44, random_geometry...27).
