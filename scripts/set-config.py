#!/usr/bin/env python3
"""Reads your OpenCore config.plist and writes a copy prepared for XeGfx. The input file is not modified."""
import plistlib, sys

src, dst = sys.argv[1], sys.argv[2]
with open(src, "rb") as f:
    c = plistlib.load(f)
GUID = "7C436110-AB2A-4BBB-A880-FE41995C9F82"

for k in c["Kernel"]["Add"]:
    if k["BundlePath"].startswith(("WhateverXe", "WhateverGreen", "XeGuC")) and k.get("Enabled"):
        k["Enabled"] = False
        print("disabled kext:", k["BundlePath"])

if not any(k["BundlePath"] == "G15BacklightPanel.kext" for k in c["Kernel"]["Add"]):
    c["Kernel"]["Add"].append({"Arch": "x86_64", "BundlePath": "G15BacklightPanel.kext",
                               "Comment": "backlight curve for the internal panel", "Enabled": True,
                               "ExecutablePath": "", "MaxKernel": "", "MinKernel": "",
                               "PlistPath": "Contents/Info.plist"})
    print("added kext: G15BacklightPanel.kext")

for b in c["Kernel"].get("Block", []):
    if b.get("Identifier") == "com.apple.iokit.IONDRVSupport" and b.get("Enabled"):
        b["Enabled"] = False
        print("unblocked: com.apple.iokit.IONDRVSupport")

c["Misc"]["Security"]["SecureBootModel"] = "Disabled"

nv = c["NVRAM"]["Add"].setdefault(GUID, {})
want = ["xegfxboot=1", "-nvoff", "nvfb=0", "nvaccel=0", "amfi_get_out_of_my_way=0x1", "amfi=0x80",
        "ipc_control_port_options=0", "keepsyms=1", "debug=0x144", "msgbuf=1048576"]
names = {w.split("=")[0] for w in want}
args = [a for a in nv.get("boot-args", "").split() if a.split("=")[0] not in names]
nv["boot-args"] = " ".join(args + want)
nv["csr-active-config"] = bytes.fromhex("430a0000")
delete = c["NVRAM"].setdefault("Delete", {}).setdefault(GUID, [])
for key in ("boot-args", "csr-active-config"):
    if key not in delete:
        delete.append(key)
print("boot-args:", nv["boot-args"])
print("csr-active-config: 430a0000, SecureBootModel: Disabled")

with open(dst, "wb") as f:
    plistlib.dump(c, f, sort_keys=False)
