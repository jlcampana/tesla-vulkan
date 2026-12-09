# Fase 2 — Vulkan para la GeForce 320M (estudio de viabilidad)

Fecha: 2026-12-09. Código mirado: Linux `master` (b83b037, 2026-12-08, solo `drivers/gpu/drm/nouveau` e
`include/uapi/drm`) y Mesa `main` (f4a7eab, 2026-12-09), en `vulkan/fuentes/` (fuera de git).

## La tarjeta

- GeForce 320M = **MCP89**, chipset **0xaf**, familia **Tesla (nv50)**, gráfica integrada (memoria compartida con
  el sistema). En Mesa usa la clase 3D **NVA3_3D** (la más moderna de Tesla) y la de cálculo `NV50_COMPUTE`.
- Generación Direct3D 10: sin teselación, sin «bindless», direcciones de 32 bits en los shaders de cálculo.
- Hoy: OpenGL 3.3 y **OpenGL ES 3.1** con el driver `nv50` de Mesa (gallium). Ningún Vulkan (ni el de NVIDIA:
  su driver 340 nunca lo tuvo; **NVK** empieza en Kepler, y en Kepler se queda en Vulkan 1.2).

## Lo que exige Vulkan 1.0 y lo que tiene Tesla

| Requisito de Vulkan 1.0 | MCP89 (según el driver `nv50`) | |
|---|---|---|
| Shaders de cálculo, grupos ≥128 hilos, ≥16 KB compartida | 512 hilos por grupo, 16 KB de memoria compartida | ✓ |
| Buffers e imágenes de almacenamiento (≥4 por etapa) | 16 «globals» (buffers + imágenes), **solo en cálculo** | ✓ en cálculo |
| Leer buffers de almacenamiento en shaders de dibujo | No hay memoria global fuera de cálculo | ⚠ emular con texturas de buffer |
| Escribir desde vértices/fragmentos | No | ✓ (es opcional en Vulkan) |
| Uniformes (≥12 por etapa), texturas (≥16), samplers (≥16) | 14 constbufs, 16 texturas y samplers por etapa | ✓ justo |
| `robustBufferAccess` (obligatorio) | — | ⚠ comprobaciones de límites en el compilador |
| Alguna compresión de texturas (BC, ETC2 o ASTC) | BC (DXT) | ✓ |
| 4 juegos de descriptores enlazados | Tablas fijas de ranuras | ⚠ traducir al dibujar |
| Atómicos en cálculo | Sí (`OP_ATOM` en el emisor de Tesla) | ✓ |

Conclusión: un **Vulkan 1.0 casi completo** es posible; conforme (que pase todo el CTS) seguramente no, por detalles
como `robustBufferAccess` estricto o la precisión. Para apps normales debería bastar.

## Lo que se puede reutilizar de Mesa

| Pieza | Tamaño | Para qué |
|---|---|---|
| `src/vulkan/runtime` | ~58 000 líneas | Base común de los drivers Vulkan: instancia, objetos, pases de render, sincronización, colas. |
| `src/vulkan/wsi` | — | Ventanas (Wayland/X11) con dma-buf: `vkcube` en niri. |
| `spirv_to_nir` | — | SPIR-V → NIR, igual que el resto de drivers. |
| `src/gallium/drivers/nouveau/codegen` | ~45 000 líneas | **El compilador de shaders de nouveau**: NIR → `nv50_ir` → código máquina de Tesla (`nv50_ir_emit_nv50.cpp`). Ya lo usa el driver OpenGL con NIR. |
| `src/gallium/drivers/nouveau/nv50` | ~20 500 líneas | **Referencia** de cómo programar la tarjeta: estado 3D, texturas y su formato en memoria (tiling), cálculo (`nv50_compute.c`), formatos, consultas. |
| `src/nouveau/vulkan` (NVK) | ~37 000 líneas | **Referencia** de arquitectura de un Vulkan para NVIDIA (descriptores, colas, pipelines), aunque su código es Kepler+. |

Código nuevo estimado: **15 000–25 000 líneas** de C (la capa Vulkan para Tesla) más ajustes al compilador.

## El kernel: un obstáculo importante

NVK usa la interfaz moderna de nouveau (`VM_INIT`/`VM_BIND`/`EXEC`: el driver gestiona las direcciones de la GPU).
En `nouveau_uvmm.c` el mapeo solo acepta los VMM de **Fermi, Maxwell y Pascal** (`NVIF_CLASS_VMM_GF100/GM200/GP100`);
Tesla (`NVIF_CLASS_VMM_NV50`) cae en `default:` → `WARN_ON` y `-ENOSYS`.

Opciones:
1. **Interfaz clásica (`GEM_PUSHBUF`, la de libdrm_nouveau)**, la que usa hoy el driver OpenGL `nv50`: el kernel
   asigna la dirección de cada buffer y la sincronización es implícita. Sin «sparse binding» (opcional en Vulkan).
   **Funciona con el kernel de Debian tal cual.** ← recomendada
2. Parchear el kernel para que `VM_BIND` acepte Tesla (añadir el caso `nv50_vmm_map_v0`): más parecido a NVK, pero
   obliga a mantener un kernel propio en el Mac mini.

## Riesgos

- **Solo se puede probar en el Mac mini real** (QEMU no emula la tarjeta). Desarrollo por SSH; cuelgues de la GPU
  (hay que poder reiniciar el Mac a distancia o tener a mano el botón).
- Documentación de NVIDIA para Tesla: la hay pública (cabeceras de clases en `src/nouveau/headers` y en
  open-gpu-doc), más lo que hace `nv50` de Mesa y rnndb/envytools.
- Rendimiento: la 320M es modesta y la memoria es compartida; Vulkan no la hará más rápida que OpenGL.
- Tamaño del proyecto: mucho trabajo; el objetivo intermedio útil es `vkcube`, el final, apps como Zed.

## Plan por fases

| Fase | Qué | Prueba de que funciona |
|---|---|---|
| 0. Entorno | Mac mini instalado (USB); compilar Mesa para el Core 2 Duo (contenedor Debian 13, como `compilar/`) y desplegar por SSH; herramientas: `vulkaninfo`, `vkcube`, CTS (dEQP-VK) por partes. Volcar los shaders y comandos que genera el driver OpenGL como referencia. | `glxinfo`/`es2_info` con nouveau en el Mac |
| 1. Esqueleto | Driver ICD nuevo dentro de un fork de Mesa (`src/nouveau/vulkan-tesla`, nombre por decidir) con el runtime común: instancia, dispositivo físico (detecta el 0xaf), dispositivo lógico, memoria (BOs de libdrm_nouveau, mapear), buffers. | `vulkaninfo` lo lista |
| 2. Comandos | Cola con `GEM_PUSHBUF`, `vkCmdCopyBuffer`/`FillBuffer` (M2MF/2D), fences y semáforos (espera de BOs, syncobj si hay). | Copia de buffer correcta |
| 3. Cálculo | SPIR-V → NIR → codegen nv50; lanzar con `NV50_COMPUTE`; descriptores → «globals» y constbufs. | Un shader de cálculo que suma vectores |
| 4. Gráficos | Imágenes y tiling, render targets, pipelines → estado 3D, dibujo, WSI. | **`vkcube` en niri** |
| 5. Ampliar | Lo que falte (consultas, blits, formatos), CTS por grupos, rendimiento; probar apps (Zed). | Zed arranca |

La fase 0 necesita el Mac mini instalado. Mientras tanto se puede adelantar el esqueleto (fase 1) compilándolo aquí,
aunque solo se pueda probar de verdad en el Mac.
