#!/usr/bin/env bash
# Copia el driver «tesla» compilado al Mac mini (sin root): ~/vk/tesla/ con su manifiesto ICD.
# Para usarlo allí:  VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json vulkaninfo
set -euo pipefail
cd "$(dirname "$0")"
MAC=${MAC:-pandi@192.168.1.91}
strip --strip-debug -o fuentes/salida/libvulkan_tesla.min.so fuentes/salida/libvulkan_tesla.so
ssh "$MAC" 'mkdir -p ~/vk/tesla'
scp -q fuentes/salida/libvulkan_tesla.min.so "$MAC":vk/tesla/libvulkan_tesla.so
ssh "$MAC" 'cat > ~/vk/tesla/tesla_icd.json <<FIN
{
    "ICD": {
        "api_version": "1.0.0",
        "library_path": "$HOME/vk/tesla/libvulkan_tesla.so"
    },
    "file_format_version": "1.0.0"
}
FIN
ls -la ~/vk/tesla'
