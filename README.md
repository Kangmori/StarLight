# StarLight

极简 Windows 托盘显示器亮度调节器，纯 Win32 C++17（无 CRT）。

## 系统要求

- Windows 10（1507+）/ Windows 11，x64；Windows 11 ARM64 可通过 x64 仿真运行。
- HDR 模式下调整 SDR 亮度需要 Windows 10 1709+，且显示器已开启 HDR。
- 外接显示器在 SDR 模式下需要显示器支持并开启 DDC/CI。
- 内置显示器通过 ACPI 背光（IOCTL / WMI）调节。
- 从源码构建需要安装带 C++ 桌面开发工作负载的 Visual Studio 2019 或更新版本。

## 使用

- 运行 `bin\StarLight.exe` 后会在系统托盘显示太阳图标（自动适配浅色/深色任务栏）。
- **左键单击**托盘图标：弹出/收起亮度面板。
  - 拖动滑块或点击轨道直接调整；鼠标滚轮每次 ±5。
  - 方向键 ±1，`PageUp`/`PageDown` ±10，`Tab` 切换显示器，`Esc` 关闭面板。
- **右键单击**托盘图标：菜单仅包含“退出”。

## 后端选择规则

每个已连接的显示器按以下顺序自动选择调节方式：

1. **内置屏**（笔记本内屏）：优先使用 `\\.\LCD` IOCTL；失败时回退到 WMI（`root\WMI` `WmiMonitorBrightness`）。
2. **外接屏且 HDR 已激活**：调整 SDR 白电平（80–480 nits，映射到 0–100）。
3. **外接屏，SDR 模式**：通过 DDC/CI VCP `0x10`（`dxva2`）调节硬件亮度。
4. 均不支持时显示“不支持亮度调节”。

## 构建

运行 `build.cmd`（依赖 Visual Studio x64 工具链），输出位于 `bin\StarLight.exe`。

## 开机自启

如需开机自启，请按 `Win + R` 打开 `shell:startup`，将 `bin\StarLight.exe` 的快捷方式放入该文件夹即可。
