#!/usr/bin/env bash
# Compila las pruebas del driver en el contenedor (Debian 13) y las copia al equipo de pruebas (~/vk/).
set -euo pipefail
cd "$(dirname "$0")/.."
# El equipo con la gráfica: MAC=usuario@equipo, o en el fichero local.env (fuera de git)
[ -f local.env ] && . ./local.env
MAC=${MAC:?pon MAC=usuario@equipo (o créalo en local.env)}
INC="-I/v/tesla -I/v/fuentes/mesa/include -I/v/fuentes/mesa/src -I/v/fuentes/mesa/src/nouveau/drm -I/usr/include/libdrm"
podman run --rm -v "$PWD:/v:Z" tesla-mesa bash -euc "
  mkdir -p /v/fuentes/salida/spv
  for s in /v/pruebas/shaders/*.comp; do
    n=\$(basename \$s .comp)
    env=vulkan1.0; case \$n in v11_*) env=vulkan1.1;; v12_*) env=vulkan1.2;; v13_*) env=vulkan1.3;; esac
    glslangValidator -V --target-env \$env --vn \$n -o /v/fuentes/salida/spv/\$n.spv.h \$s >/tmp/g.log || { cat /tmp/g.log; exit 1; }
  done
  for s in /v/pruebas/shaders/*.vert /v/pruebas/shaders/*.frag /v/pruebas/shaders/*.geom; do
    n=\$(basename \$s | tr . _)
    glslangValidator -V --target-env vulkan1.0 --vn \$n -o /v/fuentes/salida/spv/\$n.spv.h \$s >/tmp/g.log || { cat /tmp/g.log; exit 1; }
  done
  gcc -O1 -g -Wall -I/v/fuentes/salida/spv -o /v/fuentes/salida/calculo /v/pruebas/calculo.c -lvulkan
  gcc -O1 -g -Wall -I/v/fuentes/salida/spv -o /v/fuentes/salida/triangulo /v/pruebas/triangulo.c -lvulkan
  gcc -O1 -g -Wall -I/v/fuentes/salida/spv -o /v/fuentes/salida/formatos /v/pruebas/formatos.c -lvulkan -lm
  gcc -O1 -g -Wall -I/v/fuentes/salida/spv -o /v/fuentes/salida/estado /v/pruebas/estado.c -lvulkan -lm
  gcc -O1 -g -Wall -I/v/fuentes/salida/spv -o /v/fuentes/salida/imagenes /v/pruebas/imagenes.c -lvulkan -lm
  gcc -O1 -g -Wall -I/v/fuentes/salida/spv -o /v/fuentes/salida/array_stride /v/pruebas/array_stride.c -lvulkan -lm
  gcc -O1 -g -Wall -I/v/fuentes/salida/spv -o /v/fuentes/salida/robusto /v/pruebas/robusto.c -lvulkan -lm
  gcc -O1 -g -Wall -I/v/fuentes/salida/spv -o /v/fuentes/salida/muestras /v/pruebas/muestras.c -lvulkan -lm
  gcc -O1 -g -Wall -I/v/fuentes/salida/spv -o /v/fuentes/salida/geometria /v/pruebas/geometria.c -lvulkan -lm
  gcc -O1 -g -Wall -I/v/fuentes/salida/spv -o /v/fuentes/salida/xfb /v/pruebas/xfb.c -lvulkan -lm
  gcc -O1 -g -Wall -I/v/fuentes/salida/spv -o /v/fuentes/salida/v11 /v/pruebas/v11.c -lvulkan -lm
  gcc -O1 -g -Wall -I/v/fuentes/salida/spv -o /v/fuentes/salida/extensiones /v/pruebas/extensiones.c -lvulkan -lm
  gcc -O1 -g -Wall -shared -fPIC -o /v/fuentes/salida/pila.so /v/pruebas/pila.c
  gcc -O1 -g -Wall -o /v/fuentes/salida/memoria /v/pruebas/memoria.c -lvulkan
  gcc -O1 -g -Wall -o /v/fuentes/salida/copia /v/pruebas/copia.c -lvulkan
  gcc -O1 -g -Wall $INC -o /v/fuentes/salida/m2mf /v/pruebas/m2mf.c /v/tesla/tvk_drm.c -ldrm
"
scp -q fuentes/salida/memoria fuentes/salida/m2mf fuentes/salida/copia fuentes/salida/calculo fuentes/salida/triangulo fuentes/salida/formatos fuentes/salida/estado fuentes/salida/imagenes fuentes/salida/array_stride fuentes/salida/robusto fuentes/salida/muestras fuentes/salida/geometria fuentes/salida/xfb fuentes/salida/v11 fuentes/salida/extensiones fuentes/salida/pila.so "$MAC":vk/
