#!/usr/bin/env bash
# Lanza partes del CTS de Vulkan (deqp-vk, compilado con cts/compilar-cts.sh) en el equipo de pruebas con
# deqp-runner, que aísla los cuelgues y las caídas. Cada parte es un fichero de la lista mustpass
# (external/vulkancts/mustpass/main/vk-default/PARTE.txt, o todos los de un directorio como «pipeline»).
#   cts/lanzar-cts.sh robustness api ...      (sin argumentos, lista las partes)
#   FILTRO='dEQP-VK.api.info.*' cts/lanzar-cts.sh api     (solo las que casen; regex de deqp-runner)
#   FRACCION=10 cts/lanzar-cts.sh glsl                    (una de cada 10)
# Resultados en fuentes/cts-res/PARTE/ (failures.csv, results.csv); en el equipo, ~/vk/cts/res/PARTE.
set -euo pipefail
cd "$(dirname "$0")/.."
[ -f local.env ] && . ./local.env
MAC=${MAC:?pon MAC=usuario@equipo (o créalo en local.env)}
OBRA=fuentes/cts-obra
LISTAS=fuentes/cts/external/vulkancts/mustpass/main/vk-default
if [ $# -eq 0 ]; then
  (cd "$LISTAS" && ls | sed 's/\.txt$//')
  exit 0
fi
BIN=$OBRA/external/vulkancts/modules/vulkan/deqp-vk
[ -x "$BIN" ] || { echo "falta $BIN: cts/compilar-cts.sh" >&2; exit 1; }

# deqp-vk, sus datos, deqp-runner y las listas, si cambió el binario (en el equipo no hay rsync)
huella=$(sha1sum "$BIN" | cut -c1-16)
if [ "$(ssh "$MAC" 'cat vk/cts/huella 2>/dev/null')" != "$huella" ]; then
  ssh "$MAC" 'rm -rf vk/cts/vulkan vk/cts/listas; mkdir -p vk/cts/res'
  scp -q "$BIN" "$OBRA/bin/deqp-runner" "$MAC":vk/cts/
  tar -C "$OBRA/external/vulkancts/modules/vulkan" -czf - vulkan | ssh "$MAC" 'tar -C vk/cts -xzf -'
  tar -C "$(dirname "$LISTAS")" -czf - vk-default | ssh "$MAC" 'tar -C vk/cts -xzf - && mv vk/cts/vk-default vk/cts/listas'
  ssh "$MAC" "echo $huella > vk/cts/huella"
fi

for parte in "$@"; do
  if [ -d "$LISTAS/$parte" ]; then
    listas=$(cd "$LISTAS" && ls "$parte"/*.txt | sed 's|^|listas/|' | tr '\n' ' ')
  else
    [ -f "$LISTAS/$parte.txt" ] || { echo "no existe la parte $parte" >&2; exit 1; }
    listas="listas/$parte.txt"
  fi
  echo "== $parte"
  ssh "$MAC" "PARTE='$parte' LISTAS='$listas' FILTRO='${FILTRO:-}' FRACCION='${FRACCION:-1}' bash -s" <<'FIN'
set -u
cd ~/vk/cts
export VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json MESA_SHADER_CACHE_DISABLE=true
caselist=""
for l in $LISTAS; do caselist="$caselist --caselist $l"; done
inc=""
[ -n "$FILTRO" ] && inc="--include-tests $FILTRO"
rm -rf "res/$PARTE"
a=$(sudo dmesg | wc -l)
./deqp-runner run --deqp ./deqp-vk $caselist $inc --fraction "$FRACCION" --output "res/$PARTE" --jobs 2 \
   --timeout 120 -- --deqp-archive-dir="$HOME/vk/cts" --deqp-log-images=disable \
   --deqp-log-shader-sources=disable 2>&1 | tail -n 12
sudo dmesg | tail -n +$((a+1)) | grep -E "nouveau|segfault" | grep -v brcm | sort | uniq -c | sort -rn | head -5
true
FIN
  mkdir -p "fuentes/cts-res/$parte"
  scp -q "$MAC:vk/cts/res/$parte/failures.csv" "$MAC:vk/cts/res/$parte/results.csv" "fuentes/cts-res/$parte/" 2>/dev/null || true
done
