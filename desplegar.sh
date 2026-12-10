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
# a un temporal y luego mv: los procesos que tienen cargada la anterior (el CTS) siguen con ella
scp -q fuentes/salida/libvulkan_tesla.min.so "$MAC":vk/tesla/libvulkan_tesla.so.nueva
ssh "$MAC" 'mv -f ~/vk/tesla/libvulkan_tesla.so.nueva ~/vk/tesla/libvulkan_tesla.so
cat > ~/vk/tesla/tesla_icd.json.nuevo <<FIN
{
    "ICD": {
        "api_version": "1.3.0",
        "library_path": "$HOME/vk/tesla/libvulkan_tesla.so"
    },
    "file_format_version": "1.0.0"
}
FIN
mv -f ~/vk/tesla/tesla_icd.json.nuevo ~/vk/tesla/tesla_icd.json
ls -la ~/vk/tesla'
