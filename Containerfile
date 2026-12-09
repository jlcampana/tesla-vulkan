# Compilar Mesa (el driver Vulkan «tesla») en Debian 13, la misma glibc que el equipo de pruebas; x86-64 genérico.
FROM docker.io/library/debian:13

RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates git build-essential pkg-config meson ninja-build bison flex \
      python3-mako python3-yaml python3-packaging python3-ply \
      libdrm-dev libexpat1-dev zlib1g-dev libzstd-dev libelf-dev \
      libwayland-dev wayland-protocols libwayland-bin \
      libx11-dev libxcb1-dev libx11-xcb-dev libxcb-dri3-dev libxcb-present-dev libxcb-shm0-dev \
      libxcb-randr0-dev libxcb-sync-dev libxshmfence-dev libxrandr-dev libxext-dev libxfixes-dev libxxf86vm-dev \
      glslang-tools spirv-tools libvulkan-dev vulkan-tools rsync \
 && rm -rf /var/lib/apt/lists/*
