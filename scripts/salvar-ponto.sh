#!/bin/bash
# Salva o ponto de restauração em /Library/G15Restore e instala o serviço que o aplica quando pedido no OpenCore.
# Uso (root): salvar-ponto.sh <config.plist> <uuid-da-partição-EFI> [aux-kc] [kext-a-ignorar ...]
set -euo pipefail
[ "$(id -u)" = 0 ] || { echo "rode como root" >&2; exit 1; }
AQUI=$(cd "$(dirname "$0")" && pwd)
CFG=$1; UUID=$2; KC=${3:-/Library/KernelCollections/AuxiliaryKernelExtensions.kc}
shift 2; [ $# -gt 0 ] && shift
B=/Library/G15Restore
rm -rf "$B/ponto.novo"; mkdir -p "$B/ponto.novo/Extensions"
cp -p "$KC" "$B/ponto.novo/AuxiliaryKernelExtensions.kc"
for k in /Library/Extensions/*.kext; do
  n=$(basename "$k")
  for ignorar in "$@"; do [ "$n" = "$ignorar" ] && continue 2; done
  ditto "$k" "$B/ponto.novo/Extensions/$n"
done
cp "$CFG" "$B/ponto.novo/config.plist"
echo "$UUID" > "$B/ponto.novo/efi-uuid"
rm -rf "$B/ponto.anterior"; [ -d "$B/ponto" ] && mv "$B/ponto" "$B/ponto.anterior"
mv "$B/ponto.novo" "$B/ponto"
install -m 755 -o root -g wheel "$AQUI/restaurar.sh" "$B/restaurar.sh"
install -m 644 -o root -g wheel "$AQUI/com.local.g15-restaurar.plist" /Library/LaunchDaemons/com.local.g15-restaurar.plist
launchctl bootout system/com.local.g15-restaurar 2>/dev/null || true
launchctl bootstrap system /Library/LaunchDaemons/com.local.g15-restaurar.plist
echo "ponto salvo em $B/ponto: $(ls "$B/ponto/Extensions" | wc -l | tr -d ' ') kexts"
