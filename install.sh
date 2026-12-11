#!/bin/bash
# XeGfx on a Dell G15 5530 (Intel 8086:a78b), macOS Tahoe 26.7.3 (25G342).
# Run from the unpacked release folder:
#   sudo bash install.sh /Volumes/<your EFI>/EFI/OC/config.plist
# It saves a restore point first (Aux KC, /Library/Extensions, your config.plist), then installs.
set -euo pipefail
die() { echo "ERROR: $*" >&2; exit 1; }
[ "$(id -u)" = 0 ] || die "run with sudo"
CFG=${1:?usage: sudo bash install.sh /Volumes/<EFI>/EFI/OC/config.plist}
HERE=$(cd "$(dirname "$0")" && pwd)
E=/Library/Extensions; G=/Library/GPUBundles
[ -f "$CFG" ] || die "config.plist not found: $CFG"
[ -d "$HERE/kexts/XeGfx.kext" ] || die "binaries missing: use the release archive, not a git clone"
ioreg -l -w0 | grep -qi '"device-id" = <8ba70000>' || die "no Intel 8086:a78b GPU found; this package is only for it"
BUILD=$(sw_vers -buildVersion)
[ "$BUILD" = 25G342 ] || [ "${FORCE:-}" = 1 ] || die "tested only on 25G342, this is $BUILD (FORCE=1 to try anyway)"
[ ! -d $E/XeGfx.kext ] || die "XeGfx is already installed"
( cd "$HERE" && shasum -a 256 -c SHA256SUMS --quiet ) || die "checksum mismatch, download again"
MP=$(df "$CFG" | awk 'NR==2' | sed 's#.*% *##')
UUID=$(diskutil info "$MP" | awk -F': *' '/Volume UUID|Partition UUID/{print $2; exit}')
[ -n "$UUID" ] || die "could not identify the EFI partition of $CFG"
TMP=$(mktemp -d)
/usr/bin/python3 -I "$HERE/scripts/set-config.py" "$CFG" "$TMP/config.plist"
plutil -lint "$TMP/config.plist" >/dev/null

echo "== saving restore point"
bash "$HERE/scripts/salvar-ponto.sh" "$CFG" "$UUID"
cp "$CFG" "$CFG.before-xegfx"

echo "== installing"
rm -rf "$(dirname "$CFG")/Kexts/G15BacklightPanel.kext"
cp -R "$HERE/kexts/G15BacklightPanel.kext" "$(dirname "$CFG")/Kexts/"
for k in XeGfx XeGfxAccel XeGfxIntelFB XeGfxAGDC; do ditto "$HERE/kexts/$k.kext" "$E/$k.kext"; done
mkdir -p $G
ditto "$HERE/bundles/NVMTLDriverXe.bundle" $G/NVMTLDriverXe.bundle
ditto "$HERE/bundles/nvmtl-xe" $G/nvmtl-xe
echo '!*' > $G/nvmtl-xe-allow.txt; chmod 644 $G/nvmtl-xe-allow.txt
for p in $E/XeGfx.kext $E/XeGfxAccel.kext $E/XeGfxIntelFB.kext $E/XeGfxAGDC.kext $G/NVMTLDriverXe.bundle $G/nvmtl-xe; do
  chown -R root:wheel $p; chmod -R go-w,a+rX $p
  xattr -dr com.apple.quarantine $p 2>/dev/null || true
done
bash "$HERE/scripts/xegfx-preparar.sh" "$TMP/config.plist" xegfx-ativo.sh
echo
echo "Done. Reboot. To go back: sudo /Library/G15Restore/xegfx/teste.sh reverter"
