#!/bin/bash
# Restaura o ponto salvo por salvar-ponto.sh: Aux KC, /Library/Extensions e o config.plist do OpenCore.
#   restaurar.sh --se-pedido           (LaunchDaemon: só age se a entrada do OpenCore gravou a NVRAM; reinicia no fim)
#   restaurar.sh [--ensaio]            (no macOS, como root; --ensaio só mostra o que faria)
#   bash "/Volumes/Mac OS - Dados/Library/G15Restore/restaurar.sh" "/Volumes/Mac OS - Dados"   (Recovery)
set -u
ENSAIO=0; PEDIDO=0; RAIZ=""
for a in "$@"; do
  case "$a" in
    --ensaio) ENSAIO=1 ;;
    --se-pedido) PEDIDO=1 ;;
    *) RAIZ="$a" ;;
  esac
done
B="$RAIZ/Library/G15Restore"; P="$B/ponto"; EXT="$RAIZ/Library/Extensions"
KC="$RAIZ/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
VAR=g15restaurar

if [ "$PEDIDO" = 1 ]; then
  nvram "$VAR" >/dev/null 2>&1 || exit 0
fi

diz() { echo "$(date '+%F %T') $*" | tee -a "$B/restaurar.log"; }
faz() { if [ "$ENSAIO" = 1 ]; then echo "ENSAIO: $*"; else "$@"; fi; }

[ -s "$P/AuxiliaryKernelExtensions.kc" ] && [ -d "$P/Extensions" ] || { diz "ERRO: ponto salvo incompleto em $P; nada foi alterado"; exit 1; }
diz "inicio (ensaio=$ENSAIO pedido=$PEDIDO raiz='${RAIZ:-/}')"
# apaga o pedido antes de qualquer coisa: uma falha no meio não pode virar laço de reinícios
[ "$PEDIDO" = 1 ] && faz nvram -d "$VAR"

FORA="$B/removidos/$(date +%Y%m%d-%H%M%S)"
faz mkdir -p "$FORA"
faz cp -p "$KC" "$FORA/AuxiliaryKernelExtensions.kc"

# kexts que não existiam no ponto salvo saem da pasta (guardadas, não apagadas)
for k in "$EXT"/*.kext; do
  [ -d "$k" ] || continue
  n=$(basename "$k")
  [ -d "$P/Extensions/$n" ] || { diz "retirando $n"; faz mv "$k" "$FORA/$n"; }
done
for k in "$P/Extensions"/*.kext; do
  [ -d "$k" ] || continue
  n=$(basename "$k")
  [ -d "$EXT/$n" ] && faz mv "$EXT/$n" "$FORA/$n"
  faz ditto "$k" "$EXT/$n" || diz "ERRO ao repor $n"
done

faz cp -p "$P/AuxiliaryKernelExtensions.kc" "$KC.g15" && faz mv -f "$KC.g15" "$KC" && diz "Aux KC restaurada" || diz "ERRO na Aux KC"

# config.plist do OpenCore, na partição EFI registrada no ponto salvo
if [ -s "$P/config.plist" ] && [ -s "$P/efi-uuid" ]; then
  U=$(cat "$P/efi-uuid"); MP=""
  for _ in 1 2 3 4 5 6; do
    diskutil mount "$U" >/dev/null 2>&1 && MP=$(diskutil info "$U" | sed -n 's/.*Mount Point: *//p')
    [ -n "$MP" ] && break
    sleep 5
  done
  if [ -n "$MP" ] && [ -f "$MP/EFI/OC/config.plist" ]; then
    faz cp "$MP/EFI/OC/config.plist" "$FORA/config.plist"
    faz cp "$P/config.plist" "$MP/EFI/OC/config.plist" && diz "config.plist restaurado em $MP"
  else
    diz "AVISO: EFI $U não montou; config.plist não foi restaurado"
  fi
fi

faz sync
diz "fim; versão anterior guardada em $FORA"
if [ "$PEDIDO" = 1 ] && [ "$ENSAIO" = 0 ]; then
  diz "reiniciando"
  shutdown -r now
fi
