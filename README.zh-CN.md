[English](README.md) | 中文

# Legion-Pro-5-macOS-Dynamic-MUX

在联想 Legion Pro 5 2025（`16IAX10`，`8086:7D67` + `10de:2D58`，Parade `PS8371` MUX，三星 OLED `ATNA60HS01-0` `4c83:420a`）上实现 macOS **26.7.3**（**25G342**）内屏动态显卡直连热切（`Intel Arrow Lake-HX 核显 <-> NVIDIA RTX 5070 Laptop 独显`），不重启 WindowServer，也不重启系统。

## 仓库内容

- **patches/**：7 份补丁（`xegfx-mux.patch`、`nullmoth-nvrm-mux.patch`、`620-mux-probe.patch`、`legionhybrid-mux.patch`、`nullmoth-341-perf-and-linear-barrier.patch`、`nullmoth-341-translate-no-whole-cfg-flatten.patch`、`xemtl-dgpu-list-dual-display.patch`）以及 `patches/extra/nvrm/nvrm_mux_probe.{c,h}`。仓库不包含预编译 kext 或 NVIDIA 闭源固件。
- **legion-mux/**：C 语言协调工具（`legion-mux`），共用 **mux-core/mux_proto.h** 状态机与 **mux-core/test_mux_fsm.c** 单元测试。
- **legion-mux-menu/**：macOS 菜单栏工具（`LegionMuxMenu.app`），每 2 s 通过 `sysctlbyname` 刷新状态，点击调用 `sudo -n /usr/local/bin/legion-mux toggle`，默认在系统睡眠前自动切回核显。
- **docs/INTEGRATION.md**：补丁应用顺序、boot-arg、AuxKC 重建命令、安装卸载与回滚步骤。

## 16IAX10 切换路径

该机型上路径 A（GSP 原生 MUX）调用 `GET_DISP_MUX_STATUS` 和 `RUN_PRE_DISP_MUX_OPERATIONS(0x731161)` 均返回 `0x56`（`NV_ERR_NOT_SUPPORTED`）。实际使用路径 B（ACPI 直切）：

1. `to-dgpu`：打开 `NVRM` user client 唤醒处于 `D3cold`（`rtd3_state=3`）的独显，等待 `debug.legionhybrid_rtd3_state == 0` 且 IORegistry `nvrm-pm != "suspended"`（超时 10000 ms）。
2. 通过 `debug.nvaccel_xeflip_panel_park=1` 只停用内屏 Pipe A 的零拷贝翻页（保持 `debug.nvaccel_xeflip=1`，核显 Pipe C 外接屏继续零拷贝），park `XeGfxIntelFB`，将 OLED TCON 亮度置 0 nits（`DPCD 0x354`），执行 `debug.xegfx_mux_op=1` 关断 Pipe A。
3. 通过 ACPI PCH GPIO `0x00160C97` 切换 `PS8371`（`mux lrst 1`、`mux dgpu`、`mux lrst 2`），发送 `dpy_longpulse_on` 并触发 `debug.nvrmfb_hotplug=1`。`NVRMFB` 将 eDP 背光压到 `0%`（`debug.nvrmfb_mux_blank=1`，3000 ms 自动释放看门狗），清零显存，在 6000 ms 重连窗口内拦截纯色及偏蓝淡变 LUT，等 `flipToMemory` 接收 2 帧后再恢复背光。
4. `to-igpu`：先压黑 `NVRMFB`，发 `dpy_longpulse_off` + `debug.nvrmfb_hotplug=1`（断开时取消看门狗定时器），切回 `PS8371`，执行 `debug.xegfx_mux_op=2`（恢复 `DPCD 0x720..0x727`、`DPCD 0x10a=0x00` 关闭 ASSR、`DPCD 0x107=0x80` 开启 MSA ignore、向 `0x300` 写 9 字节 Intel OUI），unpark `XeGfxIntelFB` 并恢复原亮度，最后清零 `debug.nvaccel_xeflip_panel_park=0`。

## 调试过程中修掉的 4 个问题

- **切回核显后黑屏或不到 1 秒彩噪闪屏**：独显启用了 ASSR（`DPCD 0x10a=0x01`），与 Intel `DP_TP_CTL_A=0x80040300`（标准扰码 `0x00`）错配；同时 `DPCD 0x720..0x727` 被改成 VESA 背光模式、`0x303..0x308` 残留 `"NVIDIA"`、早期快照清掉了 `DPCD 0x107=0x80`。已固化进 `xg_display_s3.c` 和 `intelfb.cpp`。
- **切独显只有 5% 亮度、切回核显亮度变 0**：`XeGfxBacklight::setDisplay()` 现拒绝接管 `NVRMNVDAFramebuffer`，park 态屏蔽 `doIntegerSet()`，`NVRMFB` 在 VESA DPCD 背光未启用或低于 20% 时默认从 65% 起步。
- **内屏切独显后，核显外接显示器移动窗口撕裂**：旧版 `legion-mux` 全局写入 `debug.nvaccel_xeflip=0`，导致 Pipe C（`2560x1440@144 Hz`）从零拷贝 GGTT 翻页退回 CPU `memcpy`（单帧 1.6-11.0 ms）。改为 `debug.nvaccel_xeflip_panel_park`，只停用 Pipe A 且阻止 Pipe A 误占 `gXfExtPipe`。
- **内屏偶发闪一下深蓝色**：`NVRMFB` 此前在首帧 `flipToMemory #1` 前约 1.85 s 就点亮了 eDP 背光，且只拦截全黑 LUT（`XeGfxExtFB` 直接忽略 `setGammaTable`，因此仅内屏出现）。现加入 `debug.nvrmfb_mux_blank`、`switchMode`/`reflip` 清零 `fKva`、`xg_display_s3.c` 切换前 0 nits 黑幕，以及 `nvrmSetGamma()` 6000 ms 内纯色/偏蓝淡变 LUT 拦截。

## v1.1.0 改动

- **legion-mux** 缓存 `debug.nvrm_mux_state` 到 `/tmp/legion-mux-nvrm.cache`（按 `kern.boottime` 校验），`rtd3_state == 3` 时 `status` 不再唤醒处于 `D3cold` 的独显；新增 `--live` 强制实时读取。
- 新增 `legion-mux app list [--json]`、`add <entry>`、`remove <entry>...`、`active [--json]`，统一维护 `/Library/GPUBundles/nvmtl-dgpu.txt`；`app active` 在 `D3cold` 或 `nvrm-pm == "suspended"` 时直接返回空列表，不触发唤醒。
- **LegionMuxMenu.app** 新增「应用显卡分配 (Optimus)」子菜单：显示当前占用 RTX 5070 的进程并支持一键退出、切换前台运行中应用显卡并提供重启弹窗、查看/移出白名单、选择 `.app` 加入独显或用 `NVMTL_GPU=nvidia` 单次启动；重启与退出弹窗显示目标应用自身图标。
- 新增 **brand/**（`icon-1024.png`、3 份 Tray SVG、`ICON.md`）和 **assets/**（10 尺寸 `AppIcon.icns` 及 3 状态纯黑 alpha `template` PNG），启用机械模式旋钮图标；菜单新增「检查更新…」，从 GitHub Releases API 拉取最新版本，支持 SemVer 比对、信任域名校验和一键下载替换更新。
- GitHub Release 附带 `LegionMuxMenu-v1.1.0-macOS-x86_64.zip`（含 `LegionMuxMenu.app`、`legion-mux`、`com.kslengyu.legionmux.menu.plist` 与 `install.sh`）；解压后运行 `bash install.sh` 安装并启动。

## v1.0.1 改动

- **核显插回独显外屏时 WindowServer 崩溃（`CoreDisplay::displayConnectChange+56/+60`）**：`NVRMFB` 在 `nvrmmux=arm` 下预启 2 个离线 FB 槽位，`LegionHybrid` 等待 WindowServer 打开 FB 后再拉起独显。
- **独显启动后插到核显外屏有背光无画面（`0xe00002be`）**：`XeGfxExtFB` 响应 `kIOHardwareCursorAttribute`，并在空启动时发布占位 `NVRMTiming` 与 scanout 缓冲，绕过 macOS 26 `IOFramebuffer::open()` 离线路径未清 `%r13d` 的问题。
- **独显 RTD3 从 `D3cold` 唤醒到 `D0` 出现幽灵内屏 eDP `0x100`**：`NVRM` 在 `nvrmmux=arm` 且 `MXDS == 1` 时于 `gpuResume()` 发送 `dpy_longpulse_off`，`NVRMFB` 对已断开的 `fb0` 用 `!fDpyLost` 拦住唤醒重试。
- **开机后 `LegionMuxMenu` 显示切换不可用**：`LegionHybrid` 在 `start()` 与 sysctl 读取时只读查询 `EDP1.MXDS(0)` 刷新 `debug.legionhybrid_mux_state`。
- **核显外屏 Pipe C（`2560x1440@144 Hz`）撕裂**：`XeGfx` 在 Stage 4 预留 8 个 40 MiB `PIN_NOEVICT` GGTT `drm_mm_node` 槽位（Pipe A 4 个 + Pipe C 4 个，经 `IGPU` 属性 `xegfx-xeflip-ggtt-slots` 发布），`XeGfxAccel` 直接使用不再扫洞；Pipe C 补齐 `l10r` 10-bit 支持及同分辨率热插拔复连重置。
- **内屏 OLED 亮度在开机、切换 HiDPI 与热插拔时掉回 `3/1024` 或 `0`**：`XeGfxIntelFB` 在 `AppleBacklightDisplay` 上忽略 `linear-*` 写回（保留普通 `AppleDisplay` 路径），屏蔽重配窗口内的伪 `brightness = 0` 熄屏和极低 `brightness-probe` 写回，并在 `xifbBlPublish()` 同步回写线性参数。

## 用户态驱动补丁

- **nullmoth-341-perf-and-linear-barrier.patch**：修复 `NVMTLDriver` 通过 `_parent`/`_viewParent` 传递 mixed-linear barrier 的问题，缓存 `NVMTLDevice.m` 里的静态 `CFSTR` key，将 `<surfpin>` 默认开启范围限定为 `WindowServer` 并加 64 项 2-hit 过滤，增加单 CB 级 `_surfInDone[32]` 去重，以及在保留写后读 barrier 的前提下启用小表面异步 staging 上传（`WindowServer` 内 `<= 1 MiB`，应用内 `<= 4 MiB`）。
- **nullmoth-341-translate-no-whole-cfg-flatten.patch**：在 `translator/translator/src/native/emitter/functions.rs` 中将 `renest_whole_cfg_dispatch` 限制为 `has_convergent_barrier || (candidate.len() <= 16 && crate::native::cfg::loop_forest_is_empty(&candidate))`，避免带循环的片段着色器命中 `selection:cross-arm-shared` 后绕过 `reloop_nest` 被整函数拍平为单个 switch 状态机。
- **xemtl-dgpu-list-dual-display.patch**：调整 `XeMTLDriver` 的 `nvmtl_gpu_env_allows()`，在双屏场景（`!nv_headless && wants_dgpu && !uses_gl`）下仍然遵守 `nvmtl-dgpu.txt` 的独显路由。

## 实测数据（16IAX10，macOS 26.7.3）

- 核显与 RTX 5070 状态下确认显示各自独立的 macOS 壁纸；全部切换中 WindowServer PID `207` 未重启。
- `D3cold`（`rtd3_state=3`）冷唤醒至 `nvrm-pm` 退出 `"suspended"`：两次实测分别为 4950 ms 和 2450 ms，0 次 `EIO`，无幽灵显示器。
- 内屏切独显期间，核显 Pipe C 外接 `LG ULTRAGEAR`（`2560x1440@144 Hz`）保持不断流：`debug.nvaccel_xeflip=1`、`debug.nvaccel_xeflip_panel_park=1`，`ext_flips` 从 `1269` 增至 `2434`，`xegfx_iop_vbl_hit` 维持在 `138`（0 次 CPU 拷贝回退）。
- 切回核显后：`debug.nvaccel_xeflip_panel_park=0`，内屏 Pipe A `flips` 从 `633` 增至 `663`，`debug.xeintelfb_brightness` 保持 `264-266`，`debug.xeintelfb_hw_hz` 空闲 `6000`、活跃 `16519-16520`。
- `debug.nvrmfb_mux_blank` 在 `to-dgpu` 后 `t=0` 至 `t=1.6 s` 保持 `1`，`t=2.0 s` 自动释放为 `0`（早于 3000 ms 看门狗）。
- 连续 2 轮 `toggle` 往返均为 `RC=0`，0 个新增崩溃报告。
- `v1.0.1` 独显启动 -> 核显热插拔 -> 独显热插拔及 MUX 热切：0 次 WindowServer 崩溃；`debug.nvaccel_xeflip=1`，`4+4` 组 `i915-reserved` GGTT 槽位（`81000000 83800000 86000000 88800000` 和 `8b000000 8d800000 90000000 92800000`）；Pipe C `debug.nvaccel_xeflip_ext_flips=1975`、`debug.xegfx_iop_ok_h1=1975`（`debug.nvaccel_xeflip_copied=0`）；`debug.xeintelfb_brightness` 保持 `549`（`563/1024`，NVRAM `3%02`，`debug.xeintelfb_blank=0`）。
- 应用 `nullmoth-341-translate-no-whole-cfg-flatten.patch` 后，`HORIZON_FRAGMENT_SHADER`（`915x573`，78 个基本块 / 7 个 `while` 循环）生成的 SPIR-V 从 `169,384 B`（1 个循环、78 分支 `OpSwitch`、473 个 phi / 11,862 条 incoming 边）降到 `67,872 B`（7 个循环、158 个 phi / 298 条 incoming 边），单帧着色耗时从 `289.8 ms` 降到 `0.49 ms`，输出像素逐字节一致（`px_t109 = [100,102,156,156]`）。
- 三份用户态补丁合入后，外接 `LG ULTRAGEAR`（`2560x1440@144 Hz`）首页波纹动效实测：CDP `rAF` 从 `11.2 FPS` 升至 `143.6 FPS`（`p50=6.9 ms`、`p95=8.4 ms`、`max=8.8 ms`、`over16=0`、`over33=0`），`debug.nvaccel_iop_flips` 从 `9.6/s` 升至 `140.5/s`（平均翻页 `208.9 us`），`debug.nvaccel_surface_gpu_timeouts` 从 `+17` 降为 `0`，`debug.nvaccel_res_new` 从 `140.5/s` 降为 `10.0/s`（空闲 `0-1.0/s`），RTX 5070 GPU Core 占用从 `99%` 降到 `0-26%`。

## 安全门控

不加 boot-arg 时所有补丁默认只读（返回 `EPERM` 或 `NV_ERR_NOT_SUPPORTED`）。启用主动热切需同时添加以下 4 个 boot-arg（1 个探测开关 + 3 个 arm 开关）：

```text
nvrmmuxprobe=1 nvrmmux=arm xegfxmux=arm legionhybrid=arm
```

运行期始终禁止写入 `MXDM`，避免修改 BIOS 持久化设置。

## 编译用户态工具

```bash
bash legion-mux/build.sh
bash legion-mux-menu/build.sh
```

补丁应用、AuxKC 重建、安装与回滚步骤见 [docs/INTEGRATION.md](docs/INTEGRATION.md)。

## 局限

- `16IAX10` 只有路径 B（ACPI 直切 `PS8371` + `dpy_longpulse_on/off`）可用；GSP 原生 MUX 返回 `NV_ERR_NOT_SUPPORTED`（`0x56`）。
- 早期测试在 `14:15:46`、`14:41:20`、`15:03:15` 各出现过 1 次 `CoreDisplayXPCService` 崩溃报告，最近 2 轮连续 `toggle` 未复现。
- 非交互 `ssh` 的默认 `PATH` 不含 `/usr/local/bin`，脚本调用需写全路径 `/usr/local/bin/legion-mux`。
- 仓库与 Release 不附带预编译 kext，需自行打补丁编译。
- 仅在 Lenovo Legion Pro 5 2025（`16IAX10`）+ 三星 `ATNA60HS01-0` + `PS8371` 上测过。

## 上游项目

- NullMoth（`PolyForm-Noncommercial-1.0.0`）：https://github.com/nullmoth/nvidia-macos-driver
- LY-NullMoth（Legion `3.4.1` fork，分支 `legion-3.4.1`，`PolyForm-Noncommercial-1.0.0`）：https://github.com/KSLengYu/LY-NullMoth/tree/legion-3.4.1
- WTLIntelGfx（`BSD-2-Clause` + `PolyForm-Noncommercial-1.0.0`）：https://github.com/watchthelight-labs/WTLIntelGfx
- NVIDIA open-gpu-kernel-modules 620.70.06（`MIT` / `GPL-2.0`）：https://github.com/NVIDIA/open-gpu-kernel-modules
- LegionHybrid（`BSD-2-Clause`）：https://github.com/KSLengYu/LegionHybrid

## 许可协议

`legion-mux/`、`legion-mux-menu/`、`mux-core/` 和 `docs/` 下的原创代码采用 Apache-2.0 协议；`patches/` 下的补丁与配套文件分别遵循上述各上游项目的协议（详见 **LICENSE** 与 **NOTICE**）。
