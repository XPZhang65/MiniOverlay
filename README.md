# MiniOverlay

一个仿 NVIDIA 性能叠加层（Performance Overlay）的极简 Windows 性能监控小程序：屏幕边缘常驻一条半透明状态条，实时显示 **FPS / 1% LOW / GPU 占用与温度 / CPU 占用与温度**。

> A tiny (~90 KB), zero-dependency, NVIDIA-style performance overlay for Windows written in pure C / Win32 / GDI. Uses **< 1 MB** private working set (~0.75 MB in Task Manager).

## 特性 / Features

- **极简轻量**：单文件纯 C（[overlay.c](overlay.c)），编译后约 **90 KB**，仅依赖 Windows 系统库，**零第三方 DLL**，任务管理器私有工作集实测约 **0.75 MB**。
- **不注入游戏**：通过 ETW 实时监听 DXGI（D3D10/11/12）与 D3D9 `Present` 事件采集前景应用帧率，不注入进程、不触发反作弊；自动追踪完整同名进程树（兼容 Chrome / Edge / Electron GPU 子进程）。
- **前台应用帧率（`FPS`）**。窗口化和全屏游戏共用同一套规则。浮层跟踪可见前台窗口，在同一交换链取得连续有效帧后显示 FPS 和 1% LOW。加载、暂停或采样暂时不可用时显示 `FPS --`。切换窗口后重新采样。
- **桌面帧率（`DWM`）**。Windows 11 的桌面或任务栏处于前台时，浮层从当前显示器的 Compositor Clock 读取合成帧率，无需管理员权限。
- **显卡通用 & 笔记本省电**：支持 NVIDIA / AMD / Intel 显卡（使用标准 D3DKMT + PDH 接口），自动识别前台正在使用的 GPU；混合输出笔记本独显休眠时跳过温度查询，不唤醒独显耗电。
- **完整外观自定义**：
  - **显示位置**：6 个预设位置（自动避开任务栏、全屏时贴边）+ **`Alt+Shift+M` 解锁自由拖动**（按相对比例保存，多屏不同分辨率/DPI 自动适配）。
  - **两级透明度**：整体透明度（25%–100%）与背景透明度（含 `0% 纯文字` 模式）分开可调。
  - **字体颜色**：8 套预设配色 + 系统调色板自定义标签色与数值色（`comdlg32.dll` 按需加载并立即释放）。
  - **字体大小**：7 档预设（12–28 px）+ 滚轮逐像素微调（10–32 px），圆角与间距按比例缩放。
  - **多屏混合 DPI**、**鼠标穿透**、**不抢焦点**、数值不变时跳过重绘不唤醒 DWM。

## 使用说明 / Usage

| 操作 | 方式 |
|---|---|
| 启动 | 直接双击 `MiniOverlay.exe`（会请求 UAC 管理员权限以开启游戏 ETW `FPS` 采集；若点“否”，Win11 下 `DWM` 帧率及 GPU/CPU 数据仍全部正常） |
| 显示 / 隐藏 | `Alt+Shift+F`，或双击托盘图标 |
| 调整位置 | 托盘右键 → `显示位置`；或按 **`Alt+Shift+M`** 解锁（出现细框），左键拖动到任意位置，双击条子或再按 `Alt+Shift+M` 锁定 |
| 调整透明度 | 托盘右键 → `整体透明度` / `背景透明度`；解锁后在条上直接**滚轮**微调整体透明度、**`Ctrl + 滚轮`**微调背景透明度 |
| 调整字体颜色 | 托盘右键 → `字体颜色`（预设主题或分别自定义标签色 / 数值色） |
| 调整字体大小 | 托盘右键 → `字体大小`；解锁后 **`Shift + 滚轮`** 逐像素微调 |
| 退出 | `Alt+Shift+Q`，或托盘右键 → `退出` |
| 保存配置 | 自动写入同目录 `MiniOverlay.ini`，重启自动恢复 |
| 更新并保留设置 | 退出浮层，在原目录替换 `MiniOverlay.exe` 后重新启动，即可沿用位置、透明度、字号和颜色。若换到新目录，请一并复制原来的 `MiniOverlay.ini`。 |
| 开机自启（免 UAC） | 运行 `install-autostart.cmd`（注册最高权限计划任务）；`uninstall-autostart.cmd` 移除 |
| 诊断日志 | `MiniOverlay.exe --dump`：每秒将数据写入同目录 `MiniOverlay.log` |

> 首次运行未经商业签名的 `.exe` 时，Windows SmartScreen 可能会提示未知发布者，点击“更多信息 → 仍要运行”即可；或自行下载源码一键编译。

## 数据来源 / Telemetry Sources

| 指标 | 来源 |
|---|---|
| 前台应用 `FPS` / `1% LOW` | DXGI（事件 42/43、55/56）与 D3D9（事件 1/2）的 ETW 成功提交记录，过滤测试、遮挡及失败帧。FPS 根据同一交换链的提交间隔计算，1% LOW 取最近 10 秒连续帧时间第 99 百分位的倒数。 |
| 桌面合成器 `DWM` / `1% LOW` | Windows 11 Compositor Clock（`DCompositionGetFrameId` / `DCompositionGetStatistics` / `DCompositionGetTargetStatistics`）+ `QueryDisplayConfig` 匹配当前显示器，按 `completedStats.time` 统计 |
| CPU 占用 | `GetSystemTimes` |
| CPU 温度 | Windows `Thermal Zone Information`（ACPI 热区性能计数器，零驱动） |
| GPU 占用 | Windows `GPU Engine` 性能计数器（3D + Compute 引擎，与任务管理器一致） |
| GPU 温度 | `D3DKMTQueryAdapterInfo(KMTQAITYPE_ADAPTERPERFDATA)`（任务管理器同源） |

## 已知限制 / Limitations

- **独占全屏游戏**：由于不注入游戏进程，老式独占全屏（Exclusive Fullscreen）会遮挡外部顶层窗口；请切换为“无边框窗口”（现代 DX12 游戏默认即支持）。
- **Windows 10**：游戏 `FPS` 及 CPU/GPU 数据均正常，但桌面 `DWM` 自动回退依赖 Windows 11 Compositor Clock API。
- **部分台式机 CPU 温度**：极少数台式机主板不通过 ACPI Thermal Zone 上报 CPU 温度，此时 CPU 温度会显示 `--`（其余指标不受影响）。

## 从源码构建 / Build from Source

需要 **Zig**、**MinGW-w64 (`gcc`)** 或 **Visual Studio (`cl`)** 任意一种，直接运行：

```bat
build.bat
```

或使用单条命令（以 MinGW-w64 / Zig 为例）：

```sh
# MinGW-w64
gcc -Os -s -Wall -Wextra -Wl,--subsystem,windows overlay.c -o MiniOverlay.exe -ladvapi32 -lpdh -luser32 -lgdi32 -lshell32

# Zig
zig cc -target x86_64-windows-gnu -Os -s -Wall -Wextra -Wl,--subsystem,windows overlay.c -o MiniOverlay.exe -ladvapi32 -lpdh -luser32 -lgdi32 -lshell32
```

### 帧率回归测试

在 Visual Studio 的 x64 开发者命令提示符中运行以下命令，可验证前台切换、延迟交付和暂停恢复时的帧率读数。测试使用模拟窗口和时钟。

```bat
cl /nologo /O1 /std:c11 /utf-8 tests\frame_source.c /Fe:frame-source-tests.exe /link advapi32.lib pdh.lib user32.lib gdi32.lib shell32.lib
frame-source-tests.exe
```

## 开源协议 / License

本项目采用 [MIT License](LICENSE) 开源——可自由使用、修改、分发与商用，仅需保留版权与许可声明。
