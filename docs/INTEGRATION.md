# Integration Guide

Target tested: Lenovo Legion Pro 5 2025 (`16IAX10`, `8086:7D67` + `10de:2D58`, `PS8371`, Samsung `ATNA60HS01-0`), macOS **26.7.3** (**25G342**).

Back up `/Library/Extensions/*.kext` and `/Library/KernelCollections/AuxiliaryKernelExtensions.kc` before changing anything.

## 1. Apply patches

Create a separate branch in each upstream checkout before applying:

1. `patches/xegfx-mux.patch` (base: `WTLIntelGfx` `0df263e`):
   ```bash
   git -C <WTLIntelGfx> apply --check patches/xegfx-mux.patch
   git -C <WTLIntelGfx> apply patches/xegfx-mux.patch
   ```
   Changes: `xg_display_s3.c`, `xg_display_extdp.c`, `xg_extdp.h`, `xg_extdp_xnu.cpp`, `xg_i915.h`, `xg_kext.cpp`, `XeGfxIntelFB/intelfb.cpp`, `XeGfxExtFB/extfb.cpp`, `XeGfxAccel/accel/xeflip_core.h`, and `XeGfxAccel/accel/xeflip_glue.inc` (`debug.nvaccel_xeflip_panel_park`, Stage 4 `8 x 40 MiB` GGTT slot reservation via `xegfx-xeflip-ggtt-slots`, Pipe C `l10r` and replug reset, `kIOHardwareCursorAttribute` + placeholder timing/scanout, and `AppleBacklightDisplay` reconfig burst filtering).

2. `patches/nullmoth-nvrm-mux.patch` plus `patches/extra/nvrm/nvrm_mux_probe.{c,h}` (base: `nullmoth` `f2ca179` / 3.4.1):
   ```bash
   git -C <nullmoth> apply --check patches/nullmoth-nvrm-mux.patch
   git -C <nullmoth> apply patches/nullmoth-nvrm-mux.patch
   cp patches/extra/nvrm/nvrm_mux_probe.c patches/extra/nvrm/nvrm_mux_probe.h <nullmoth>/kexts/NVRM/
   ```
   Changes: `NVRM` ACPI `MXID`/`LRST`, `debug.nvrm_mux_state` / `debug.nvrm_mux_ctrl` (`dpy_longpulse_on/off`), RTD3 `gpuResume()` `dpy_longpulse_off` suppression when `nvrmmux=arm` and `MXDS == 1`, and `NVRMFB` `pre=2` offline FB slots under `nvrmmux=arm`, `!fDpyLost` wake-retry guards, `debug.nvrmfb_hotplug`, `debug.nvrmfb_mux_blank`, 65% eDP AUX startup floor, `fKva` zeroing on mode switch/reconnect, and solid/blue-lifted fade LUT filtering.

3. `patches/620-mux-probe.patch` (base: NVIDIA `open-gpu-kernel-modules 620.70.06`):
   ```bash
   cd <ogkm-620.70.06>
   git apply --check <this-repo>/patches/620-mux-probe.patch
   git apply <this-repo>/patches/620-mux-probe.patch
   ```
   Touches 5 files (`os_stubs.c`, `os.c`, `acpi_common.c`, `nvkms-rm.c`, `nvkms-dpy.c`): `MuxInit` fallback, DP longpulse notify, and `NVKMS_EDID_READ_MODE_ACPI` 384 B `_DDC` EDID fallback.

4. `patches/legionhybrid-mux.patch` (base: `LegionHybrid` `eb7c8da`):
   ```bash
   git -C <LegionHybrid> apply --check patches/legionhybrid-mux.patch
   git -C <LegionHybrid> apply patches/legionhybrid-mux.patch
   ```
   Changes: `mux status|igpu|dgpu|lrst 0|1|2`, `debug.legionhybrid_mux_state` with read-only `EDP1.MXDS(0)` refresh in `start()` and sysctl reads, `nvAnyFbOpenedByWindowServer()` wait before dGPU wake, and 5-slot `sCacheVt0` cache inside `lhResolveNvFbFunc()`.

## 2. Boot-args

Edit `config.plist` with Python `plistlib` (avoid `PlistBuddy` so backslashes in `nvrtd3res=\_SB.PC00.RP01.PXP` are preserved):

- `nvrmmuxprobe=1`
- `nvrmmux=arm`
- `xegfxmux=arm`
- `legionhybrid=arm`
- `xegfxextdp=desktop` (if driving an external monitor on Intel Pipe C)

Do not combine old binary patches targeting `_nvDPLibSetAdaptiveSync` (old VA `0x405be0`) with a source-rebuilt `NVRM.kext`.

## 3. Build userspace tools

```bash
bash legion-mux/build.sh
bash legion-mux-menu/build.sh
```

## 4. Install kexts and rebuild AuxKC

Copy rebuilt `NVRM.kext`, `NVRMFB.kext`, `XeGfx.kext`, `XeGfxIntelFB.kext`, `XeGfxExtFB.kext`, and `XeGfxAccel.kext` to `/Library/Extensions/` (`root:wheel`, `chmod -R go-w`, remove any `._*` files and quarantine xattrs). Copy `LegionHybrid.kext` to `<EFI>/EFI/OC/Kexts/` with `COPYFILE_DISABLE=1`.

On macOS 26.7.3 without a KDK installed, run in `bash`:

```bash
PARGS=()
for x in /Library/Extensions/*.kext; do [ -d "$x" ] && PARGS+=(-p "$x"); done
sudo kmutil create -n aux --volume-root / --allow-missing-kdk \
  -B /System/Library/KernelCollections/BootKernelExtensions.kc \
  -S /System/Library/KernelCollections/SystemKernelExtensions.kc \
  --repository /Library/Extensions "${PARGS[@]}" \
  -A /tmp/AuxiliaryKernelExtensions.kc.new -z
```

Check `kmutil inspect -a x86_64 -A /tmp/AuxiliaryKernelExtensions.kc.new` for all required bundle IDs before moving it atomically:

```bash
sudo mv -f /tmp/AuxiliaryKernelExtensions.kc.new /Library/KernelCollections/AuxiliaryKernelExtensions.kc
```

## 5. Install CLI and menu bar app

```bash
sudo install -o root -g wheel -m 0755 dist/legion-mux /usr/local/bin/legion-mux
cp -R dist/LegionMuxMenu.app /Applications/LegionMuxMenu.app
cp legion-mux-menu/com.kslengyu.legionmux.menu.plist ~/Library/LaunchAgents/
launchctl bootstrap "gui/$(id -u)" ~/Library/LaunchAgents/com.kslengyu.legionmux.menu.plist
```

`LegionMuxMenu.app` runs `sudo -n /usr/local/bin/legion-mux toggle`, so add a passwordless sudoers entry for `/usr/local/bin/legion-mux` if you want one-click switching without prompts.

## 6. Verification sequence

```bash
sudo /usr/local/bin/legion-mux probe
sudo /usr/local/bin/legion-mux loopback-igpu --dry-run
sudo /usr/local/bin/legion-mux loopback-igpu
sudo /usr/local/bin/legion-mux to-dgpu --dry-run
sudo /usr/local/bin/legion-mux to-dgpu
sudo /usr/local/bin/legion-mux to-igpu
```

Expected on `to-dgpu`: `debug.nvaccel_xeflip=1`, `debug.nvaccel_xeflip_panel_park=1`, `debug.nvrmfb_mux_blank` drops from `1` to `0` within ~2 s.

## 7. Uninstall and rollback

Remove menu bar app:

```bash
launchctl bootout "gui/$(id -u)/com.kslengyu.legionmux.menu"
rm -rf ~/Library/LaunchAgents/com.kslengyu.legionmux.menu.plist /Applications/LegionMuxMenu.app
```

Disable live switching immediately by removing `nvrmmux=arm`, `xegfxmux=arm`, `legionhybrid=arm`, and `nvrmmuxprobe=1` from `boot-args`. Restore your backed-up kexts and `AuxiliaryKernelExtensions.kc`, then reboot.
