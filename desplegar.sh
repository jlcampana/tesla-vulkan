#!/usr/bin/env bash
# Copia el driver «tesla» compilado al equipo de pruebas (sin root): ~/vk/tesla/ con su manifiesto ICD.
# Para usarlo allí:  VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json vulkaninfo
set -euo pipefail
cd "$(dirname "$0")"
# El equipo con la gráfica: MAC=usuario@equipo, o en el fichero local.env (fuera de git)
[ -f local.env ] && . ./local.env
MAC=${MAC:?pon MAC=usuario@equipo (o créalo en local.env)}
strip --strip-debug -o fuentes/salida/libvulkan_tesla.min.so fuentes/salida/libvulkan_tesla.so
ssh "$MAC" 'mkdir -p ~/vk/tesla'
scp -q fuentes/salida/libvulkan_tesla.min.so "$MAC":vk/tesla/libvulkan_tesla.so
ssh "$MAC" 'cat > ~/vk/tesla/tesla_icd.json <<FIN
{
    "ICD": {
        "api_version": "1.2.0",
        "library_path": "$HOME/vk/tesla/libvulkan_tesla.so"
    },
    "file_format_version": "1.0.0"
}
FIN
ls -la ~/vk/tesla'
