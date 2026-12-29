# 图标说明

- 母题：机械模式旋钮（方案 10，100% CoreGraphics 纯矢量绘制，蓝核显 / 绿独显双刻度）
- App 母版：`brand/icon-1024.png` → `assets/AppIcon.icns`（1024×1024 RGBA，824×824 连续圆角矩形居中留边，四角 alpha=0）
- Tray 母版：
  - `brand/tray-igpu.svg` → `assets/trayIgpuTemplate.png` / `@2x`（iGPU D3cold：拨盘指向左上）
  - `brand/tray-hybrid.svg` → `assets/trayHybridTemplate.png` / `@2x`（iGPU·D0：左上指针 + 右上唤醒点）
  - `brand/tray-dgpu.svg` → `assets/trayDgpuTemplate.png` / `@2x`（RTX 5070：实心反白指向右上）
- 规则：Tray 仅纯黑 `#000000` + alpha、透明背景、`template = YES`、代码内不调用 `resize`/`setSize:`；App 图标按 Apple 模板留边距且不设 template
- 加载代码位置：`LegionMuxMenu.m`（`loadTemplateTrayImageNamed:`、`applicationDidFinishLaunching:`、`refreshStatusAllowKernelMeasure:`）
- 打包配置：`Info.plist` `CFBundleIconFile = AppIcon`；`build.sh` 复制 `assets/AppIcon.icns` 与 `assets/tray*Template*.png` 到 `Contents/Resources/`
- 导出命令：
  ```bash
  mkdir -p /tmp/mux_app.iconset
  for s in 16 32 128 256 512; do
    sips -z $s $s brand/icon-1024.png --out /tmp/mux_app.iconset/icon_${s}x${s}.png
    sips -z $((s*2)) $((s*2)) brand/icon-1024.png --out /tmp/mux_app.iconset/icon_${s}x${s}@2x.png
  done
  iconutil -c icns /tmp/mux_app.iconset -o assets/AppIcon.icns
  ```
- 版本：2026-12-29（方案 10 定版）
