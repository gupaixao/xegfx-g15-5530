# XeGfx on the Dell G15 5530 (Intel 8086:a78b)

Experimental Intel Xe graphics on macOS: [WTLIntelGfx](https://github.com/watchthelight-labs/WTLIntelGfx) (Linux i915 inside XNU, Metal through Mesa ANV) with the fixes needed to get a desktop on Raptor Lake-HX, packaged to be installed. The driver itself is watchthelight's work.

**Testers and contributors are welcome.** Try it, [open an issue](../../issues/new/choose) with your result, or send a pull request: see [CONTRIBUTING.md](CONTRIBUTING.md). The installer accepts only GPU `8086:a78b`; if you have a close one (`a788`, `a7a0`, `4688`), open an issue.

**This is an experiment, one day old, tested on exactly one machine. It can panic or leave you with a black screen. Have a bootable rescue USB and a backup.**

## State on 10 Dec 2026

Tested on: Dell G15 5530, i5-13450HX, UHD 0xA78B rev 04, 1920x1080 120 Hz panel, macOS Tahoe 26.7.3 (25G342), OpenCore.

| | |
|---|---|
| Native boot (the kext matches the GPU at boot, no WindowServer restart) | works |
| Accelerated desktop, Metal 3 | works |
| Internal panel at 120 Hz with a real vblank interrupt | works |
| Brightness slider and keys | works |
| Hardware video decode and encode | **none** (H.264, HEVC, VP9, AV1 all run on the CPU) |
| Smoothness | scrolling is about 37 fps, not 120 |
| Sleep / wake | not implemented as far as I know, not tested |
| External displays on the Intel GPU | not tested; the NVIDIA GPU is disabled (`-nvoff`), so no HDMI |
| GPU hang from [WhateverXe #239](https://github.com/b00t0x/WhateverXe/issues/239) | none seen in normal use so far; reproducer results will be posted in that issue |

Known problems:

- `spindump` / `stackshot` panicked the machine twice (`mp_kdp_enter() timed-out ... after NMI`). Cause unknown. Do not run them.
- The last plugin change (UUID `7E0B0D0E`, fixes black blocks while scrolling) was only exercised with an equivalent runtime override in place. This package does not ship the override.
- The kernel kext still carries timing counters (`debug.xegfx_eb`) used to find the slow submission path.

## What was fixed on top of upstream `137618a`

- Raptor Lake-HX bring-up: HuC and GuC firmware linked in, firmware framebuffer kept in the GGTT, panel timing from EDID, hardware cursor on display 12.
- Native boot path (`xegfxboot=1`), including the first WindowServer crash (AGDC and IOP published too late).
- Real vblank interrupt (the desktop was stuck at 30 Hz) and panel backlight through the PCH PWM.
- Submission stalls: Mesa reused a GPU address while the old buffer was still busy, so i915 waited about 25 ms per eviction. Submission went from 8.8 ms to 0.6 ms.
- Plugin: lock contention in the compositor, self-sampling render targets, black blocks at texture barriers, read-only userptr.

The driver source is in the [`source`](../../tree/source) branch. Full diffs are in [`patches/`](patches/): WTLIntelGfx on `137618a`, Mesa on `bffd919`, libdrm on `b97cbde`.

## Install

Download the archive from [Releases](../../releases). Cloning the repository does not give you the binaries.

Requirements: the same GPU, macOS 26.7.3 (25G342), OpenCore with Lilu, Command Line Tools (for `python3`), and your EFI partition mounted.

```sh
tar -xzf xegfx-g15-5530-20261210.tar.gz
cd xegfx-g15-5530-20261210
sudo bash install.sh /Volumes/<your EFI>/EFI/OC/config.plist
sudo reboot
```

What the installer does:

1. Saves a restore point in `/Library/G15Restore` (auxiliary kernel collection, `/Library/Extensions`, your `config.plist`). A copy of your config also stays next to it as `config.plist.before-xegfx`.
2. Changes your `config.plist` ([`scripts/set-config.py`](scripts/set-config.py)): disables WhateverXe, WhateverGreen and XeGuC; adds `G15BacklightPanel.kext`; unblocks `IONDRVSupport`; sets `SecureBootModel=Disabled`, `csr-active-config=430a0000` and the boot-args `xegfxboot=1 -nvoff nvfb=0 nvaccel=0 amfi_get_out_of_my_way=0x1 amfi=0x80 ipc_control_port_options=0`. **This lowers SIP and AMFI protection.**
3. Installs the four XeGfx kexts in `/Library/Extensions` and the Metal plugin in `/Library/GPUBundles`, moves Apple's `AppleIntelTGL*` kexts aside and rebuilds the auxiliary kernel collection.
4. Adds a LaunchDaemon that watches each boot. If no frames reach the screen, or the driver reports a hang while confirming (first 3 minutes), it restores the restore point and reboots.

The installer was put together from the scripts I use, but **it has not been run on a second machine**. Read it before running it.

## Check

```sh
kmutil showloaded | grep watchthelight
system_profiler SPDisplaysDataType | grep -E 'Chipset|Metal|Hz'
cat /Library/G15Restore/xegfx/resultado/*-ativo/ativo.log | tail -3   # ends with "CONFIRMADO" (confirmed)
sysctl -b debug.xegfx_log | grep -iE 'GPU HANG|wedged|resetting'      # should print nothing
```

My builds: XeGfx `6B498417`, XeGfxAccel `7E5065CF`, XeGfxIntelFB `434EB15E`, XeGfxAGDC `F3BAF472`, plugin `7E0B0D0E`, ANV `35C193CD`. The published `XeGfx` and ANV binaries have the build path rewritten and are re-signed; the code and UUIDs are the same.

## Uninstall

```sh
sudo /Library/G15Restore/xegfx/teste.sh reverter      # restores and reboots
```

If macOS does not start, boot Recovery, open Terminal and run (adjust the volume name):

```sh
bash "/Volumes/Macintosh HD - Data/Library/G15Restore/restaurar.sh" "/Volumes/Macintosh HD - Data"
```

The restore script puts your saved `config.plist` back. Its messages are in Portuguese.

## Reproducing the hang

```sh
swiftc -O tools/repro-vision.swift -o /tmp/repro-vision
/tmp/repro-vision --paralelo 8 --segundos 600
```

Run two copies at once for the faster trigger. The tool stops on an Apple `.gpuRestart` report, which XeGfx does not write, so also watch `sysctl -b debug.xegfx_log`.

## Credits and licences

- [watchthelight-labs/WTLIntelGfx](https://github.com/watchthelight-labs/WTLIntelGfx): the driver (BSD-2-Clause, see [`NOTICE`](NOTICE) for the per-folder licences).
- [nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver): the Metal plugin, the accelerator kexts and the shader translator binary (**PolyForm Noncommercial 1.0.0: no commercial use**).
- [Mesa](https://gitlab.freedesktop.org/mesa/mesa) and libdrm (MIT), [drm-kmod](https://github.com/freebsd/drm-kmod) and Linux i915 (MIT), FreeBSD LinuxKPI (BSD), [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (LGPL-3.0), LLVM (Apache-2.0 with LLVM exception), zstd (BSD).
- Intel GuC and HuC firmware from linux-firmware, linked into `XeGfx.kext` ([`licenses/LICENSE.i915`](licenses/LICENSE.i915)).

No Apple binaries are included.
