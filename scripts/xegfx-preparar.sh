#!/bin/bash
# Prepara o boot de teste do XeGfx: tira o driver da Apple da Aux KC, desliga o WhateverXe e libera o
# framebuffer do firmware (IONDRVSupport) no config.plist do pendrive, e arma o teste de uma vez.
# Uso (root): xegfx-preparar.sh <config-de-teste.plist>     Qualquer falha restaura o ponto salvo.
set -euo pipefail
[ "$(id -u)" = 0 ] || { echo "rode como root" >&2; exit 1; }
AQUI=$(cd "$(dirname "$0")" && pwd); CFG=$1; ROTEIRO=${2:-xegfx-teste.sh}
B=/Library/G15Restore; S=$B/xegfx; EXT=/Library/Extensions
KC=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
K=/System/Library/Kernels/kernel; KARG=(--allow-missing-kdk); [ -f "$K" ] && KARG+=(--kernel "$K")
[ -d "$EXT/XeGfx.kext" ] || { echo "XeGfx não está instalado" >&2; exit 1; }
[ -s "$B/ponto/AuxiliaryKernelExtensions.kc" ] || { echo "sem ponto salvo" >&2; exit 1; }

falhou() { echo "FALHOU: restaurando o ponto salvo"; bash "$B/restaurar.sh"; }
trap falhou ERR

rm -rf "$S/fora"; mkdir -p "$S/fora" "$S/resultado"
for k in AppleIntelTGLGraphics AppleIntelTGLGraphicsFramebuffer AppleIntelTGLCompat; do [ -d "$EXT/$k.kext" ] && mv "$EXT/$k.kext" "$S/fora/"; true; done
rm -f "$KC.g15"
kmutil create -n aux --volume-root / "${KARG[@]}" -B /System/Library/KernelCollections/BootKernelExtensions.kc \
  -S /System/Library/KernelCollections/SystemKernelExtensions.kc --repository "$EXT" -A "$KC.g15" -z > "$S/kmutil.log" 2>&1
INS=$(kmutil inspect -a x86_64 -A "$KC.g15" 2>/dev/null)
grep -q '^org.watchthelight.XeGfx[[:space:]]' <<<"$INS"
! grep -q 'AppleIntelTGL' <<<"$INS"
mv -f "$KC.g15" "$KC"

U=$(cat "$B/ponto/efi-uuid")
diskutil mount "$U" >/dev/null
MP=$(diskutil info "$U" | sed -n 's/.*Mount Point: *//p')
cp "$CFG" "$MP/EFI/OC/config.plist"; sync
cmp "$CFG" "$MP/EFI/OC/config.plist"
diskutil unmount "$U" >/dev/null || true

install -m 755 -o root -g wheel "$AQUI/$ROTEIRO" "$S/teste.sh"
install -m 644 -o root -g wheel "$AQUI/com.local.g15-xegfx.plist" /Library/LaunchDaemons/com.local.g15-xegfx.plist
rm -f "$S/ativando" "$S/rodando"; touch "$S/armado"; sync
echo "pronto: o próximo boot roda $ROTEIRO"
