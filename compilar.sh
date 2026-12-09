#!/usr/bin/env bash
# Compila el driver Vulkan «tesla» (GeForce 320M) dentro de Mesa, en un contenedor Debian 13.
#   tesla/          el driver (se copia a src/tesla/ del árbol de Mesa)
#   parches/*.patch los enganches en el meson de Mesa
#   fuentes/mesa    Mesa (fuera de git); se compila en fuentes/obra
# Resultado: fuentes/salida/libvulkan_tesla.so
set -euo pipefail
cd "$(dirname "$0")"
AQUI=$PWD
MESA=$AQUI/fuentes/mesa
IMAGEN=tesla-mesa

# Mesa en la versión con la que se ha probado (el driver usa su runtime Vulkan y el compilador nv50)
MESA_COMMIT=f4a7eabe72a5a70ae38f9f9ffd35259f562b7c7b
if [ ! -d "$MESA/.git" ]; then
  mkdir -p fuentes
  git clone https://gitlab.freedesktop.org/mesa/mesa.git "$MESA"
  git -C "$MESA" checkout -q "$MESA_COMMIT"
fi

podman build -q -t "$IMAGEN" . >/dev/null

# Enganches de meson (una sola vez) y el driver
for p in parches/*.patch; do
  if git -C "$MESA" apply --check "$AQUI/$p" 2>/dev/null; then git -C "$MESA" apply "$AQUI/$p"; fi
done
rsync -a --delete tesla/ "$MESA/src/tesla/"

mkdir -p fuentes/obra fuentes/salida
podman run --rm -v "$AQUI/fuentes:/f:Z" "$IMAGEN" bash -euc '
  cd /f/mesa
  if [ ! -f /f/obra/build.ninja ]; then
    meson setup /f/obra --buildtype=debugoptimized -Db_ndebug=false \
      -Dvulkan-drivers=tesla -Dgallium-drivers= -Dplatforms=wayland,x11 \
      -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Degl=disabled -Dgbm=disabled -Dglx=disabled \
      -Dllvm=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled \
      -Dbuild-tests=false -Dvideo-codecs= -Dvulkan-layers= -Dtools= -Dxmlconfig=disabled -Dzstd=enabled
  fi
  ninja -C /f/obra
  cp /f/obra/src/tesla/libvulkan_tesla.so /f/salida/
'
ls -la fuentes/salida/
