#!/usr/bin/env bash
# Compila el CTS de Vulkan (deqp-vk, VK-GL-CTS) y deqp-runner en un contenedor Debian 13, para lanzarlos en el
# equipo de pruebas con cts/lanzar-cts.sh.
#   fuentes/cts       VK-GL-CTS (fuera de git) con sus fuentes externas
#   fuentes/cts-obra  la compilación; deqp-vk en external/vulkancts/modules/vulkan/, deqp-runner en bin/
set -euo pipefail
cd "$(dirname "$0")/.."
CTS=fuentes/cts
ETIQUETA=vulkan-cts-1.3.10.0
if [ ! -d "$CTS/.git" ]; then
  git clone --depth 1 -b "$ETIQUETA" https://github.com/KhronosGroup/VK-GL-CTS.git "$CTS"
  (cd "$CTS" && python3 external/fetch_sources.py)
fi
podman build -q -t tesla-cts cts >/dev/null
mkdir -p fuentes/cts-obra
podman run --rm -v "$PWD/fuentes:/f:Z" tesla-cts bash -euc '
  cd /f/cts-obra
  [ -f build.ninja ] || cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DDEQP_TARGET=default /f/cts
  ninja -j4 deqp-vk
  [ -x bin/deqp-runner ] || CARGO_HOME=/f/cts-obra/cargo cargo install --locked --root /f/cts-obra deqp-runner
'
echo "listo: fuentes/cts-obra/external/vulkancts/modules/vulkan/deqp-vk"
