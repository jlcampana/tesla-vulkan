#!/usr/bin/env bash
# Paquete para publicar: compila la versión de release (RELEASE=1 ./compilar.sh) y deja en fuentes/paquete/
#   tesla-vulkan-x86_64.tar.gz         (tesla-vulkan/: libvulkan_tesla.so, tesla_icd.json, instalar.sh, VERSION, …)
#   tesla-vulkan-x86_64.tar.gz.sha256
# Los nombres no llevan la versión para que siempre se puedan bajar de
# https://github.com/jlcampana/tesla-vulkan/releases/latest/download/tesla-vulkan-x86_64.tar.gz
#   ./empaquetar.sh 0.1.0
set -euo pipefail
cd "$(dirname "$0")"
VERSION=${1:?uso: ./empaquetar.sh VERSIÓN (p. ej. 0.1.0)}
RELEASE=1 ./compilar.sh >/dev/null
P=fuentes/paquete
rm -rf "$P" && mkdir -p "$P/tesla-vulkan"
strip --strip-unneeded -o "$P/tesla-vulkan/libvulkan_tesla.so" fuentes/salida/release/libvulkan_tesla.so
echo "$VERSION ($(git rev-parse --short HEAD))" > "$P/tesla-vulkan/VERSION"
cat > "$P/tesla-vulkan/tesla_icd.json" <<FIN
{
    "ICD": {
        "api_version": "1.3.0",
        "library_path": "/usr/local/lib/tesla/libvulkan_tesla.so"
    },
    "file_format_version": "1.0.0"
}
FIN
cat > "$P/tesla-vulkan/instalar.sh" <<'FIN'
#!/bin/sh
# Instala el driver en /usr/local (necesita root): la biblioteca en /usr/local/lib/tesla y el manifiesto ICD en
# /usr/local/share/vulkan/icd.d, donde lo busca el cargador de Vulkan. Para quitarlo: instalar.sh --quitar
set -e
cd "$(dirname "$0")"
if [ "$1" = --quitar ]; then
  rm -f /usr/local/share/vulkan/icd.d/tesla_icd.json
  rm -rf /usr/local/lib/tesla
  echo "tesla-vulkan quitado"
  exit 0
fi
install -Dm644 libvulkan_tesla.so /usr/local/lib/tesla/libvulkan_tesla.so
install -Dm644 VERSION /usr/local/lib/tesla/VERSION
install -Dm644 tesla_icd.json /usr/local/share/vulkan/icd.d/tesla_icd.json
echo "tesla-vulkan $(cat VERSION) instalado (vulkaninfo --summary para comprobarlo)"
FIN
chmod 755 "$P/tesla-vulkan/instalar.sh"
cp LICENSE "$P/tesla-vulkan/"
cat > "$P/tesla-vulkan/LEEME.txt" <<'FIN'
tesla-vulkan: driver Vulkan experimental para la GeForce 320M (NVIDIA Tesla, MCP89) con nouveau.
https://github.com/jlcampana/tesla-vulkan

Compilado para x86_64 con -march=core2 -msse4.1 (el Core 2 Duo del Mac mini 2010) contra Debian 13.
Necesita el cargador de Vulkan (libvulkan1) y el usuario en el grupo «render».

  sudo ./instalar.sh            instala en /usr/local
  sudo ./instalar.sh --quitar   lo quita
  vulkaninfo --summary          debe salir «NVIDIA GeForce 320M (MCP89) (NVAF, tesla)»
FIN
tar -C "$P" -czf "$P/tesla-vulkan-x86_64.tar.gz" tesla-vulkan
(cd "$P" && sha256sum tesla-vulkan-x86_64.tar.gz > tesla-vulkan-x86_64.tar.gz.sha256)
ls -la "$P"
