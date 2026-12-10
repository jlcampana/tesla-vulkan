# tesla-vulkan

Driver **Vulkan** experimental para las gráficas NVIDIA **Tesla** (GeForce 8 a GeForce 300), hecho y probado
en la **GeForce 320M** (MCP89, chipset `0xaf`) de un Mac mini de 2010 con Linux y `nouveau`. Hoy esas
gráficas solo tienen OpenGL (driver `nv50` de Mesa); NVK empieza en Kepler.

Es un proyecto personal y está **escrito casi entero por una IA** (Claude) con supervisión humana. No forma
parte de Mesa ni se va a proponer allí.

![vkcube en la GeForce 320M](docs/vkcube.png)

## Estado

Vulkan 1.3 (anunciado; sin conformidad). Funciona `vkcube` (Wayland, y X11 por xcb y xlib con Xwayland), unos 90 fotogramas por segundo en la 320M.

- **Probado**: memoria (VRAM, GART, mapeable por la BAR, un tipo por cada «kind» de mosaico), buffers, copias y
  rellenos (M2MF), shaders de cálculo, imágenes 2D en mosaico, texturas y samplers (también separados e
  inmutables), texel buffers uniformes, render passes, command buffers secundarios (también dentro de una consulta empezada en el primario), dibujado con y sin índices,
  texturas 1D, 2D, arrays, cubos y 3D, texturas comprimidas BC1–BC5 (DXT) y BC6H/BC7 emulados (`textureCompressionBC`: Tesla no los tiene; se descomprimen con la CPU al subirlos y se guardan como RGBA16F o RGBA8, con los bloques originales aparte para las copias hacia fuera), instancias (con `firstInstance`, `gl_InstanceIndex`, `gl_VertexIndex`), draws indirectos (resueltos por la CPU, también `DrawIndirectCount`),
  profundidad, plantilla (stencil), mezcla, eliminación de caras, UBO, constantes de empuje, consultas de oclusión
  y de tiempo, `BlitImage` (con shaders del runtime, vk_meta: todos los formatos muestreables, escala, conversión, espejo, profundidad y estarcido), `ClearColorImage`, eventos,
  `DispatchIndirect`, presentación en Wayland (copia a buffer lineal + dma-buf). Formatos: color de 8, 16 y 32 bits
  por componente (UNORM, SNORM, UINT, SINT, SFLOAT, sRGB), empaquetados 10:10:10:2, 11:11:10, 9:9:9:5, 5:6:5,
  1:5:5:5 y 4:4:4:4, y vértices también SCALED y de 3 componentes (`pruebas/formatos.c` los comprueba uno a uno).
  Estado: blend independiente, polígonos en líneas o puntos, depth clamp, depth bias (con límite), líneas anchas,
  logic op, depth bounds, mezcla de doble fuente, anisotropía, puntos con `gl_PointSize` y `gl_PointCoord`, `gl_ClipDistance` y
  `gl_CullDistance` (`pruebas/estado.c`), caché de shaders (de pipelines y en disco), arrays de cubos y `textureGather` (cualquier componente, desplazamientos
  calculados). Imágenes y texel buffers de almacenamiento en los shaders de cálculo (`imageLoad`, `imageStore`,
  atómicos en r32, `imageSize`; 2D, mip, arrays, 3D, formatos extendidos, también sin formato en el shader), texturas en los shaders de cálculo, lectura de SSBO en los shaders gráficos (como textura de buffer), índices calculados en arrays de UBO, SSBO, texturas e imágenes, y lectura de imágenes de almacenamiento en
  los gráficos (`pruebas/imagenes.c`). `robustBufferAccess` (`pruebas/robusto.c`). Multimuestreo 4x: render passes con resolución, `ResolveImage`, `sampler2DMS`, `gl_SampleID` y `gl_SamplePosition` (`sampleRateShading`), máscara de muestras, alpha to coverage, alpha to one (también con 1 muestra), profundidad con muestras (`pruebas/muestras.c`). Shaders de geometría: amplificación, líneas y puntos, gl_Layer, gl_PrimitiveID, adyacencia, invocaciones, gl_PointSize, varios viewports con gl_ViewportIndex, multiview, consultas de estadísticas del pipeline (`pruebas/geometria.c`; las invocaciones de cálculo en `pruebas/v11.c`). Vulkan 1.1: `vkCmdDispatchBase`, plantillas de descriptores, subgrupos de una invocación en cálculo; Vulkan 1.2 con SPIR-V 1.5, enteros de 64 bits (`shaderInt64`) y findMSB/findLSB/bitCount/bitfieldReverse; VK_KHR_maintenance4 con `LocalSizeId` (`pruebas/v11.c`). Extensiones sueltas: dynamic_rendering, depth_stencil_resolve (muestra 0; cada aspecto por separado), push_descriptor, vertex_attribute_divisor (también 0), sampler_mirror_clamp_to_edge, custom_border_color, depth_clip_enable, provoking_vertex, line_rasterization (Bresenham y suaves, con punteado) y shader_demote_to_helper_invocation (`pruebas/estado.c`), extended_dynamic_state 1 y 2 (también el logic op), imageless_framebuffer, create_renderpass2, timeline_semaphore (con espera antes de la señal), host_query_reset, index_type_uint8, 4444_formats (`pruebas/formatos.c`), conditional_rendering (draws, dispatch y ClearAttachments; `pruebas/v11.c` para el cálculo) y otras sin código propio (`pruebas/extensiones.c`). Copias de un solo aspecto (profundidad o estarcido) de D24S8, también entre imágenes; `ClearDepthStencilImage` por aspectos. VK_EXT_transform_feedback: varios buffers, contadores para reanudar, `DrawIndirectByteCount`, desde el VS o el GS, con o sin rasterizado, con consultas de primitivas escritas y necesarias; VK_EXT_primitives_generated_query (`pruebas/xfb.c`; sin varios flujos). Memoria externa dma-buf: exportar e importar, en el mismo dispositivo o en otro (`extensiones dmabuf`). VK_EXT_memory_budget (`extensiones presupuesto`). VK_EXT_vertex_input_dynamic_state (`extensiones vi`). synchronization2 y copy_commands2 (`extensiones sync2`), load_store_op_none (`extensiones nada`), primitive_topology_list_restart (`extensiones reinicio`), shader_terminate_invocation (`estado terminar`), zero_initialize_workgroup_memory (`v11 cero`), shader_expect_assume, color_write_enable (`extensiones escritura`), shader_integer_dot_product (`v11 punto`), pipeline_creation_feedback/cache_control (`v11 retro`), inline_uniform_block (`v11 inline`), image_robustness (`robusto imagenes`), buffer_device_address (`v11 bda`, `extensiones bda`; direcciones por debajo de 2 GiB, en gráficos solo lectura), vulkan_memory_model con ámbito de dispositivo (`v11 modelo`), private_data, tooling_info, texel_buffer_alignment y subgroup_size_control (tamaño 1). Con eso, Vulkan 1.3 (`v11 v13`). VK_EXT_robustness2 (robustBufferAccess2 y nullDescriptor, `robusto nulos`), lo único que le faltaba a DXVK 2.0–2.2 para D3D9. VK_EXT_map_memory_placed (`extensiones colocado`; Wine la usa en wow64) y VK_EXT_pci_bus_info. Cubos filtrados sin costuras, como pide Vulkan (`triangulo costuras`). `vkmark` completa todas las escenas (129 puntos, sin ventana).
- **Falta**: escrituras y atómicos en shaders gráficos (Tesla solo tiene memoria global en cálculo), multimuestreo de 2 y 8 muestras (sus posiciones no son las estándar de Vulkan).
  El envío a la gráfica es síncrono (se espera a que termine cada envío).

### Vulkan CTS

Pasadas con `deqp-runner` en la 320M (los casos «Skip» son funciones que la gráfica no tiene o que el driver no
anuncia). En una muestra aleatoria de 6000 casos de todo el mustpass (diciembre de 2026) se ejecutaron 1230: pasan
1211 y fallan 19, ningún cuelgue. Los fallos que quedan son límites del hardware: escrituras desde shaders gráficos
(punteros a buffer en fragmentos, `bind_point`, `texel_view_compatible`), imágenes de almacenamiento con capas en
niveles de mip mayores que 0, vistas sRGB con swizzles que mueven el alfa, colores de borde en texturas enteras y
geometry shaders con instancias que superan la salida del hardware.

## Instalar

Cada [release](https://github.com/jlcampana/tesla-vulkan/releases) trae `tesla-vulkan-x86_64.tar.gz`, compilado
en modo release para el Core 2 Duo del Mac mini (`-march=core2 -msse4.1`) contra Debian 13:

```sh
curl -LO https://github.com/jlcampana/tesla-vulkan/releases/latest/download/tesla-vulkan-x86_64.tar.gz
tar xzf tesla-vulkan-x86_64.tar.gz
sudo tesla-vulkan/instalar.sh      # /usr/local/lib/tesla y /usr/local/share/vulkan/icd.d/tesla_icd.json
vulkaninfo --summary
```

Hace falta el cargador de Vulkan (`libvulkan1`) y el usuario en el grupo `render`. `sudo tesla-vulkan/instalar.sh
--quitar` lo quita. El paquete lo genera `./empaquetar.sh VERSIÓN` (`RELEASE=1 ./compilar.sh` y empaquetado).

## Cómo está hecho

- Interfaz clásica de `nouveau` (`GEM_PUSHBUF`; el `VM_BIND` del kernel no admite Tesla), propia, sin
  `libdrm_nouveau` (`tesla/tvk_drm.c`).
- Runtime Vulkan común de Mesa (`src/vulkan/runtime`, WSI incluida).
- Compilador de shaders: SPIR-V → NIR → **codegen nv50** del driver OpenGL de Mesa, usado sin modificar.
- El estado 3D, las tablas de texturas (TIC/TSC), el reparto de varyings y el enlace VP→FP siguen al driver
  `nv50` de gallium. `ESTUDIO.md` es el estudio de viabilidad inicial.

## Compilar y probar

Hace falta `podman`. `compilar.sh` descarga Mesa (commit fijado) en `fuentes/mesa`, le aplica `parches/`
(la opción `-Dvulkan-drivers=tesla`), copia `tesla/` a `src/tesla/` y compila en un contenedor Debian 13:

```sh
./compilar.sh                 # → fuentes/salida/libvulkan_tesla.so
MAC=usuario@equipo ./desplegar.sh      # copia a ~/vk/tesla/ del equipo con la Tesla (o MAC=… en local.env)
MAC=usuario@equipo pruebas/compilar-pruebas.sh
```

En el equipo de pruebas (usuario en el grupo `render`):

```sh
VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json vulkaninfo --summary
VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json vkcube --wsi wayland
cd ~/vk && VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json ./triangulo   # y ./formatos, ./estado, ./imagenes, ./robusto, ./muestras, ./geometria, ./xfb, ./calculo, ./copia, ./memoria
```

Depuración: `TVK_DEBUG_SHADER=1` (código de los shaders), `TVK_DEBUG_PUSH=1` (órdenes enviadas), `TVK_DEBUG_CACHE=1` (shaders cargados de la caché),
`TVK_DEBUG_VOLCAR=f.ppm` (guarda un fotograma presentado), `LD_PRELOAD=~/vk/pila.so` (pila al caerse).

## Licencia

MIT, como Mesa. Partes del código son adaptaciones del driver `nv50` de Mesa (también MIT).

## D3D9 con Wine y DXVK

`pruebas/dxvk.sh` monta en el equipo de pruebas un Wine portátil (Kron4ek, wow64) y DXVK 2.2 en `~/vk`, sin tocar el
sistema, y lanza `pruebas/d3d9/d3d9.c` (borrado, triángulo de función fija, lectura del back buffer y Present) en 64 y
32 bits. DXVK 2.2 es la última versión que no pide escrituras en memoria desde el fragment shader, que Tesla no
tiene; las siguientes no arrancan en esta gráfica.
