English | [中文](README.zh-CN.md)

# Legion-Pro-5-macOS-Dynamic-MUX

Live internal-panel display MUX switching (`Intel Arrow Lake-HX iGPU <-> NVIDIA RTX 5070 Laptop GPU`) on macOS **26.7.3** (**25G342**) for the Lenovo Legion Pro 5 2025 (`16IAX10`, `8086:7D67` + `10de:2D58`, Parade `PS8371` MUX, Samsung OLED `ATNA60HS01-0` `4c83:420a`), without restarting WindowServer or rebooting.

## What this repo holds

- **patches/**: seven diffs (`xegfx-mux.patch`, `nullmoth-nvrm-mux.patch`, `620-mux-probe.patch`, `legionhybrid-mux.patch`, `nullmoth-341-perf-and-linear-barrier.patch`, `nullmoth-341-translate-no-whole-cfg-flatten.patch`, `xemtl-dgpu-list-dual-display.patch`) plus `patches/extra/nvrm/nvrm_mux_probe.{c,h}`. No proprietary NVIDIA blobs or prebuilt kexts are redistributed here.
- **legion-mux/**: C coordinator CLI (`legion-mux`) sharing the state machine in **mux-core/mux_proto.h** and unit test **mux-core/test_mux_fsm.c**.
- **legion-mux-menu/**: macOS menu bar utility (`LegionMuxMenu.app`) that polls `sysctlbyname` every 2 s, toggles the MUX via `sudo -n /usr/local/bin/legion-mux toggle`, and switches back to iGPU before system sleep by default.
- **docs/INTEGRATION.md**: patch apply order, boot-args, AuxKC rebuild command, install, uninstall, and rollback steps.

## How switching works on 16IAX10

Path A (GSP native mux) returns `0x56` (`NV_ERR_NOT_SUPPORTED`) from `GET_DISP_MUX_STATUS` and `RUN_PRE_DISP_MUX_OPERATIONS(0x731161)` on this laptop. Path B drives the hardware directly:

1. `to-dgpu`: opens an `NVRM` user client to wake the dGPU from `D3cold` (`rtd3_state=3`) and waits until both `debug.legionhybrid_rtd3_state == 0` and IORegistry `nvrm-pm != "suspended"` (timeout 10000 ms).
2. Parks only internal Pipe A zero-copy flips via `debug.nvaccel_xeflip_panel_park=1` (keeping `debug.nvaccel_xeflip=1` so an external monitor on Intel Pipe C stays zero-copy), parks `XeGfxIntelFB`, zeros OLED TCON nits (`DPCD 0x354`), and tears down Pipe A (`debug.xegfx_mux_op=1`).
3. Switches `PS8371` via ACPI PCH GPIO `0x00160C97` (`mux lrst 1`, `mux dgpu`, `mux lrst 2`), triggers `dpy_longpulse_on` + `debug.nvrmfb_hotplug=1`. `NVRMFB` holds eDP backlight at `0%` (`debug.nvrmfb_mux_blank=1`, 3000 ms safety timer), clears scanout memory to `0x00000000`, blocks flat or blue-lifted fade LUTs during a 6000 ms reconnect window, and releases backlight after 2 accepted `flipToMemory` frames.
4. `to-igpu`: blanks `NVRMFB`, fires `dpy_longpulse_off` + `debug.nvrmfb_hotplug=1` (cancelling the blank timer on disconnect), switches `PS8371` back to iGPU, runs `debug.xegfx_mux_op=2` (restores `DPCD 0x720..0x727`, `DPCD 0x10a=0x00` ASSR off, `DPCD 0x107=0x80` MSA ignore, 9-byte Intel OUI at `0x300`), unparks `XeGfxIntelFB` (restores saved brightness), and clears `debug.nvaccel_xeflip_panel_park=0`.

## Issues found and fixed during bring-up

- **Internal OLED snow flash / black screen after returning to iGPU**: NVIDIA enabled ASSR (`DPCD 0x10a=0x01`) while Intel `DP_TP_CTL_A=0x80040300` used standard scrambling (`0x00`), switched `DPCD 0x720..0x727` to VESA backlight mode, left `"NVIDIA"` in `0x303..0x308`, and boot snapshot ran before `DPCD 0x107=0x80` was set. Fixed in `xg_display_s3.c` and `intelfb.cpp`.
- **Dim 5% screen and parked brightness dropping to 0**: `XeGfxBacklight::setDisplay()` now rejects `NVRMNVDAFramebuffer`, `doIntegerSet()` is a no-op while parked, and `NVRMFB` starts eDP AUX backlight at 65% if DPCD mode was inactive or under 20%.
- **External Pipe C monitor tearing when switching internal panel to dGPU**: the old coordinator turned off `debug.nvaccel_xeflip` globally, dropping Pipe C (`2560x1440@144 Hz`) from zero-copy GGTT flips to CPU `memcpy` (1.6-11.0 ms per frame). Replaced with `debug.nvaccel_xeflip_panel_park`, which parks only Pipe A and blocks Pipe A from claiming `gXfExtPipe`.
- **Occasional internal-only dark-blue flash**: `NVRMFB` previously lit eDP backlight ~1.85 s before `flipToMemory #1` and only ignored all-black LUTs (while `XeGfxExtFB` ignores `setGammaTable`). Added `debug.nvrmfb_mux_blank`, `fKva` zeroing on `switchMode`/`reflip`, 0-nit blanking before `PS8371` transitions in `xg_display_s3.c`, and solid/blue-lifted fade LUT filtering in `nvrmSetGamma()` for 6000 ms after reconnect.

## v1.1.0 changes

- **legion-mux** caches `debug.nvrm_mux_state` in `/tmp/legion-mux-nvrm.cache` (keyed by `kern.boottime`), so `status` no longer wakes a `D3cold` dGPU; pass `--live` to force a live read.
- Added `legion-mux app list [--json]`, `add <entry>`, `remove <entry>...`, and `active [--json]` backed by `/Library/GPUBundles/nvmtl-dgpu.txt`. `app active` returns empty immediately when `rtd3_state == 3` or `nvrm-pm == "suspended"`.
- **LegionMuxMenu.app** gained an Optimus per-app GPU submenu: active RTX 5070 consumer list with quit confirmation, running GUI app toggles with async restart prompt, whitelist management, `.app` picker, and one-shot `NVMTL_GPU=nvidia` launch. Restart and quit alerts display the target app's own icon.
- Added **brand/** (`icon-1024.png`, 3 Tray SVGs, `ICON.md`) and **assets/** (10-size `AppIcon.icns` and 3-state pure-black alpha template Tray PNGs) for the Precision Mode Dial icon set, plus a `Check for Updates` menu item backed by GitHub Releases API with SemVer comparison, trusted-host validation, and in-place zip update.
- GitHub Release ships `LegionMuxMenu-v1.1.0-macOS-x86_64.zip` (`LegionMuxMenu.app`, `legion-mux`, `com.kslengyu.legionmux.menu.plist`, and `install.sh`). Extract and run `bash install.sh`.

## v1.0.1 changes

- **iGPU -> dGPU hotplug `WindowServer` crash (`CoreDisplay::displayConnectChange+56/+60`)**: `NVRMFB` prestarts 2 offline FB slots when `nvrmmux=arm` is set, and `LegionHybrid` waits for WindowServer to open the FB before bringing the dGPU online.
- **dGPU-boot -> iGPU external monitor black screen with backlight (`0xe00002be`)**: `XeGfxExtFB` handles `kIOHardwareCursorAttribute` and publishes placeholder `NVRMTiming` and a scanout buffer on empty boot to work around macOS 26 `IOFramebuffer::open()` leaving `%r13d` unset when offline.
- **dGPU RTD3 `D3cold -> D0` phantom internal eDP `0x100`**: `NVRM` sends `dpy_longpulse_off` during `gpuResume()` when `nvrmmux=arm` and `MXDS == 1`, and `NVRMFB` guards wake retries with `!fDpyLost` on disconnected `fb0`.
- **`LegionMuxMenu` showing unavailable after boot**: `LegionHybrid` refreshes `debug.legionhybrid_mux_state` read-only via `EDP1.MXDS(0)` during `start()` and sysctl reads.
- **External Pipe C (`2560x1440@144 Hz`) tearing**: `XeGfx` reserves 8 x 40 MiB `PIN_NOEVICT` GGTT `drm_mm_node` slots at Stage 4 (4 Pipe A + 4 Pipe C, published on `IGPU` as `xegfx-xeflip-ggtt-slots`), and `XeGfxAccel` uses them directly instead of scanning GGTT holes. Pipe C also gained `l10r` 10-bit support and same-resolution replug reset.
- **Internal OLED brightness dropping to `3/1024` or `0` on boot, HiDPI mode switch, and hotplug**: `XeGfxIntelFB` ignores `linear-*` writebacks on `AppleBacklightDisplay` (keeping the plain `AppleDisplay` path unchanged), suppresses spurious `brightness = 0` blanking and low `brightness-probe` bursts during display reconfig windows, and updates linear keys in `xifbBlPublish()`.

## Userspace GPU driver patches

- **nullmoth-341-perf-and-linear-barrier.patch**: fixes mixed-linear barrier propagation via `_parent`/`_viewParent` in `NVMTLDriver`, caches static `CFSTR` property keys in `NVMTLDevice.m`, scopes `<surfpin>` default-ON to `WindowServer` with a 64-entry 2-hit filter, deduplicates per-CB surface-in tracking (`_surfInDone[32]`), and enables async small-surface staging uploads (`<= 1 MiB` in `WindowServer`, `<= 4 MiB` in apps) while keeping write-after-read barriers.
- **nullmoth-341-translate-no-whole-cfg-flatten.patch**: gates `renest_whole_cfg_dispatch` in `translator/translator/src/native/emitter/functions.rs` to `has_convergent_barrier || (candidate.len() <= 16 && crate::native::cfg::loop_forest_is_empty(&candidate))`. Without this guard, multi-loop fragment shaders that hit `selection:cross-arm-shared` bypass `reloop_nest` and flatten the entire function into a single switch state machine.
- **xemtl-dgpu-list-dual-display.patch**: updates `nvmtl_gpu_env_allows()` in `XeMTLDriver` so `nvmtl-dgpu.txt` routing still applies in dual-display setups (`!nv_headless && wants_dgpu && !uses_gl`).

## Measured results (16IAX10, macOS 26.7.3)

- Distinct macOS wallpapers confirmed on RTX 5070 vs Intel iGPU; WindowServer PID `207` stayed running across all switches.
- Cold `D3cold` (`rtd3_state=3`) wake to `nvrm-pm` leaving `"suspended"`: 4950 ms and 2450 ms across two cold wakes, 0 `EIO`, 0 ghost displays.
- External `LG ULTRAGEAR` (`2560x1440@144 Hz`, Intel Pipe C) stayed active while internal OLED moved to dGPU: `debug.nvaccel_xeflip=1`, `debug.nvaccel_xeflip_panel_park=1`, `ext_flips` rose `1269 -> 2434` with `xegfx_iop_vbl_hit` flat at `138` (0 CPU-copy fallbacks).
- After `to-igpu`: `debug.nvaccel_xeflip_panel_park=0`, internal Pipe A `flips` rose `633 -> 663`, `debug.xeintelfb_brightness` held at `264-266`, `debug.xeintelfb_hw_hz` read `6000` (idle) and `16519-16520` (active).
- `debug.nvrmfb_mux_blank` held `1` from `t=0` to `t=1.6 s` after `to-dgpu` and released to `0` by `t=2.0 s` (ahead of the 3000 ms safety timer).
- 2 consecutive `toggle` round trips completed with `RC=0` and 0 new crash reports.
- `v1.0.1` dGPU boot -> iGPU hotplug -> dGPU hotplug + live MUX toggle: 0 WindowServer crashes. `debug.nvaccel_xeflip=1` with `4+4` `i915-reserved` GGTT slots (`81000000 83800000 86000000 88800000` and `8b000000 8d800000 90000000 92800000`); Pipe C `debug.nvaccel_xeflip_ext_flips=1975`, `debug.xegfx_iop_ok_h1=1975` (`debug.nvaccel_xeflip_copied=0`); `debug.xeintelfb_brightness` held at `549` (`563/1024`, NVRAM `3%02`, `debug.xeintelfb_blank=0`).
- `HORIZON_FRAGMENT_SHADER` (`915x573`, 78 blocks / 7 `while` loops) after `nullmoth-341-translate-no-whole-cfg-flatten.patch`: SPIR-V dropped from `169,384 B` (1 loop, 78-case `OpSwitch`, 473 phis / 11,862 incoming edges) to `67,872 B` (7 loops, 158 phis / 298 incoming edges), shader time dropped from `289.8 ms` to `0.49 ms` with identical rendered pixel output (`px_t109 = [100,102,156,156]`).
- Active Home ripple on `LG ULTRAGEAR` (`2560x1440@144 Hz`) with all three userspace patches: CDP `rAF` rose from `11.2 FPS` to `143.6 FPS` (`p50=6.9 ms`, `p95=8.4 ms`, `max=8.8 ms`, `over16=0`, `over33=0`), `debug.nvaccel_iop_flips` rose from `9.6/s` to `140.5/s` (avg flip `208.9 us`), `debug.nvaccel_surface_gpu_timeouts` dropped from `+17` to `0`, `debug.nvaccel_res_new` dropped from `140.5/s` to `10.0/s` (`0-1.0/s` idle), and RTX 5070 GPU Core usage dropped from `99%` to `0-26%`.

## Safety gating

Without boot-args, the kext changes stay read-only (`EPERM` or `NV_ERR_NOT_SUPPORTED`). Live switching requires these four boot-args (one probe flag and three arm flags):

```text
nvrmmuxprobe=1 nvrmmux=arm xegfxmux=arm legionhybrid=arm
```

`MXDM` writes remain blocked at runtime so firmware BIOS state is never mutated.

## Quick build (userspace tools)

```bash
bash legion-mux/build.sh
bash legion-mux-menu/build.sh
```

See [docs/INTEGRATION.md](docs/INTEGRATION.md) for patch application, AuxKC rebuilding, installation, and rollback.

## Limitations

- Only Path B (ACPI direct `PS8371` + `dpy_longpulse_on/off`) works on `16IAX10`; GSP native mux returns `NV_ERR_NOT_SUPPORTED` (`0x56`).
- Earlier test runs logged `CoreDisplayXPCService` crashes at `14:15:46`, `14:41:20`, and `15:03:15` (not hit during the latest 2-cycle toggle check).
- Non-interactive `ssh` shells do not include `/usr/local/bin` in `PATH`; call `/usr/local/bin/legion-mux` by full path.
- Prebuilt kexts are not distributed in this repository or release archive; apply the patches to each upstream tree and build locally.
- Tested only on Lenovo Legion Pro 5 2025 (`16IAX10`) with Samsung `ATNA60HS01-0` and `PS8371`.

## Upstream projects

- NullMoth (`PolyForm-Noncommercial-1.0.0`): https://github.com/nullmoth/nvidia-macos-driver
- LY-NullMoth (Legion `3.4.1` fork, branch `legion-3.4.1`, `PolyForm-Noncommercial-1.0.0`): https://github.com/KSLengYu/LY-NullMoth/tree/legion-3.4.1
- WTLIntelGfx (`BSD-2-Clause` + `PolyForm-Noncommercial-1.0.0`): https://github.com/watchthelight-labs/WTLIntelGfx
- NVIDIA open-gpu-kernel-modules 620.70.06 (`MIT` / `GPL-2.0`): https://github.com/NVIDIA/open-gpu-kernel-modules
- LegionHybrid (`BSD-2-Clause`): https://github.com/KSLengYu/LegionHybrid

## License

Original code in `legion-mux/`, `legion-mux-menu/`, `mux-core/`, and `docs/` is licensed under Apache-2.0. Files under `patches/` remain under their respective upstream licenses listed above (see **LICENSE** and **NOTICE**).
