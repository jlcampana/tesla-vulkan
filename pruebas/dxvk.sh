#!/usr/bin/env bash
# D3D9 con Wine y DXVK sobre tesla, en el equipo de pruebas. Todo queda en ~/vk (nada en el sistema):
#   ~/vk/wine          Wine portátil (Kron4ek, wow64: los .exe de 32 bits van sin bibliotecas i386)
#   ~/vk/dxvk          DXVK (2.2: la última que no pide escrituras desde el fragment shader)
#   ~/vk/wine-prefijo  el prefijo de Wine
# Las descargas van a fuentes/descargas.
# Sin monitor conectado (lo normal en el equipo de pruebas) Wine no ve pantallas por Wayland ni por X11 y DXVK no
# encuentra adaptadores: por omisión se usa el driver gráfico «null» de Wine (un monitor virtual; DXVK presenta por
# GDI, que no se ve, y la prueba lee el back buffer). Con monitor: WINE_GRAFICOS=wayland, que necesita libxkbregistry
# y libwayland-client 1.26 (no están en Debian 13; se sacan de los .deb a ~/vk/wine-libs).
#   pruebas/dxvk.sh [64|32]...
set -euo pipefail
cd "$(dirname "$0")/.."
[ -f local.env ] && . ./local.env
MAC=${MAC:?pon MAC=usuario@equipo (o créalo en local.env)}
WINE=wine-11.23-amd64-wow64
DXVK=dxvk-2.2
D=fuentes/descargas
mkdir -p "$D"
[ -f "$D/$WINE.tar.xz" ] || curl -sSL -o "$D/$WINE.tar.xz" \
   "https://github.com/Kron4ek/Wine-Builds/releases/download/11.23/$WINE.tar.xz"
[ -f "$D/$DXVK.tar.gz" ] || curl -sSL -o "$D/$DXVK.tar.gz" \
   "https://github.com/doitsujin/dxvk/releases/download/v2.2/$DXVK.tar.gz"

podman build -q -t tesla-mingw pruebas/d3d9 >/dev/null
podman run --rm -v "$PWD:/v:Z" tesla-mingw bash -euc '
  mkdir -p /v/fuentes/salida/win
  x86_64-w64-mingw32-gcc -O1 -Wall -o /v/fuentes/salida/win/d3d9-64.exe /v/pruebas/d3d9/d3d9.c -ld3d9 -lgdi32
  i686-w64-mingw32-gcc -O1 -Wall -o /v/fuentes/salida/win/d3d9-32.exe /v/pruebas/d3d9/d3d9.c -ld3d9 -lgdi32'

ssh "$MAC" "mkdir -p vk/win; test -x vk/wine/bin/wine && test -d vk/dxvk/x64" 2>/dev/null || {
   scp -q "$D/$WINE.tar.xz" "$D/$DXVK.tar.gz" "$MAC":vk/
   ssh "$MAC" "cd vk && rm -rf wine dxvk && tar xf $WINE.tar.xz && mv $WINE wine && tar xf $DXVK.tar.gz && mv $DXVK dxvk && rm $WINE.tar.xz $DXVK.tar.gz"
}
# libxkbregistry (Debian 13) y libwayland-client 1.26 (trixie-backports: el winewayland de Wine 11 usa wl_fixes)
WL=libwayland-client0_1.26.0-1~bpo13+1_amd64.deb
[ -f "$D/$WL" ] || curl -sSL -o "$D/$WL" "http://deb.debian.org/debian/pool/main/w/wayland/$WL"
[ -e "$D/wine-libs/libwayland-client.so.0" ] || podman run --rm -v "$PWD/$D:/d:Z" tesla-mesa bash -euc "
  cd /tmp && apt-get update -qq >/dev/null && apt-get download -qq libxkbregistry0 && dpkg -x libxkbregistry0_*.deb x
  dpkg -x /d/$WL x
  mkdir -p /d/wine-libs && cp -a x/usr/lib/x86_64-linux-gnu/libxkbregistry.so.0* x/usr/lib/x86_64-linux-gnu/libwayland-client.so.0* /d/wine-libs/"
scp -q fuentes/salida/win/*.exe "$MAC":vk/win/
scp -qr "$D/wine-libs" "$MAC":vk/
BITS=${*:-64 32}
ssh "$MAC" "BITS='$BITS' GRAFICOS='${WINE_GRAFICOS:-null}' bash -s" <<'FIN'
set -u
cd ~/vk
export PATH=~/vk/wine/bin:$PATH WINEPREFIX=~/vk/wine-prefijo WINEDEBUG=-all
export VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json XDG_RUNTIME_DIR=/run/user/$(id -u) WAYLAND_DISPLAY=wayland-1
export LD_LIBRARY_PATH=~/vk/wine-libs
unset DISPLAY
if [ ! -d "$WINEPREFIX" ]; then
   WINEDLLOVERRIDES="mscoree,mshtml=" wineboot -i >/dev/null 2>&1
   wineserver -w
fi
wine reg add 'HKCU\Software\Wine\Drivers' /v Graphics /d $GRAFICOS /f >/dev/null 2>&1
cp dxvk/x64/*.dll "$WINEPREFIX/drive_c/windows/system32/"
cp dxvk/x32/*.dll "$WINEPREFIX/drive_c/windows/syswow64/"
for b in $BITS; do
   echo "== d3d9 $b bits"
   DXVK_LOG_LEVEL=warn DXVK_LOG_PATH=none WINEDLLOVERRIDES="d3d9=n" timeout 120 wine win/d3d9-$b.exe 2>&1 | tr -d '\r' | grep -v "^$" | tail -20
done
wineserver -k 2>/dev/null; true
FIN
