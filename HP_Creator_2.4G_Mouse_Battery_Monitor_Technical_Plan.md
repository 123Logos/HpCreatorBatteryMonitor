# HP Creator 2.4G 鼠标电量监视器（超轻量化液态玻璃版）技术方案

为 Windows 平台打造一款极简、超低资源占用的自用桌面悬浮小组件，用于实时监控 **2.4G 接收器连接的 HP Creator（930/935）无线鼠标** 的电量。本文档整理了 Windows 原生液态玻璃实现思路、2.4G 鼠标电量读取参考项目、技术架构以及分阶段开发路线，可作为项目开发蓝图。

---

## 1. 项目定位与性能目标

| 指标 | 目标值 | 实现策略 |
| --- | --- | --- |
| **常驻内存 (RAM)** | **3 MB ~ 10 MB** | 抛弃 Electron/WebView2/Qt，采用纯原生 Win32 + D3D11 |
| **常态 CPU 占用** | **< 0.1%** | HID 电量低频轮询（30~60 秒/次），渲染走事件驱动与 GPU 零拷贝 |
| **常态 GPU 占用** | **0% ~ 1%（峰值）** | 仅在悬浮窗下方画面变动时，按需触发 GPU Shader 计算 |
| **窗口尺寸** | **< 100 px 宽度** | 默认 `88px × 28px` 胶囊形态，支持托盘右键配置 |
| **安装包/单文件体积** | **< 1 MB** | 静态编译单可执行文件（`.exe`），无运行时依赖 |

---

## 2. 全网开源调研

### 2.1 Windows「液态玻璃（Liquid Glass）」实现方案对比

要在 Windows 上做出类似 Apple 液态玻璃的**边缘折射扭曲 + 菲涅耳高光 + 轻微色散 + 背景模糊**效果，传统的系统毛玻璃（Acrylic/Mica）无法完整实现。需要实时获取小窗背后的桌面像素，并经过 GPU 着色器（Shader）处理。

开源社区中可参考的高性能技术链路为：**`DXGI Desktop Duplication (DDA)` + `Direct3D 11 (HLSL)` + `DirectComposition`**。

#### 参考开源项目

1. **`hicccc77/electron-liquid-glass`**
   - **技术栈**：DXGI Desktop Duplication + D3D11 + DirectComposition。
   - **借鉴点**：将液态玻璃渲染为一个全局独立的原生低延迟窗口。虽然它是为 Electron 编写的原生插件，但其底层的 C++ D3D11 抓屏、折射 Shader 与 DirectComposition 合成逻辑可以直接剥离复用，去掉 Electron 外壳即可实现轻量化。

2. **`wynter-yaxley/atrium-desktop`**
   - **技术栈**：Win32 + Direct3D 11 + DirectComposition。
   - **借鉴点**：纯原生 Windows 11 液态玻璃桌面组件架构，适合参考其窗口样式、无边框透明合成以及高 DPI 适配方式。

3. **`TixXin/Fuyu`**
   - **技术栈**：Rust + Win32 + DXGI Desktop Duplication。
   - **借鉴点**：在 Windows 上使用 DXGI 采集显示器画面并透出到悬浮岛状窗口的 Rust 工程实践。

### 2.2 2.4G 鼠标电量与 HP Creator 协议调研

2.4G 无线鼠标不像蓝牙（BLE BAS 协议）那样具有统一标准，通常通过 USB HID 的自定义 Usage Page 收发私有指令。以下项目可作为协议和实现参考。

#### 核心突破：HP Creator 930 / 935 开源协议参考

**`pop-os/mouse-configurator`**

- **价值**：这是专门为 **HP 935 Creator 无线鼠标** 开发的开源配置工具。
- **关键发现**：社区实测确认 **HP 930（银色）与 HP 935（黑色）共用相同的 PCB 与固件**，该工具可直接识别并驱动两者。可以查阅该仓库源码，提取 HP Creator 2.4G 接收器的 **VID/PID、HID Interface 编号以及通信报文格式**，以降低协议逆向成本。

#### 同类 2.4G 电量监控开源项目

- **`sdparklab/Voltide`**：轻量级 Windows 系统托盘 2.4G 无线外设电量监控工具，内置 25+ 品牌适配，无需安装厂商后台驱动，适合参考其 HID 设备枚举与托盘交互设计。
- **`KaBanei/peripheral-battery`**：MIT 协议的 Windows 托盘 2.4G/蓝牙外设电量监视器，架构简洁。
- **`battery-hub/battery-hub`**：支持对未知 HID 无线设备进行 30 秒自动扫描（在扫描时开关鼠标电源以捕获主动上报的电量包）。如果 HP Creator 固件版本与 `mouse-configurator` 有差异，可以使用该项目或 `Wireshark + USBPcap` 辅助嗅探电量字节位。
- **`JKWTCN/BatteryMonitor`**：支持 2.4G、蓝牙和手柄的 Windows 电量监控工具（使用 Qt 6 编写，可仅参考其 HID 读取逻辑，不建议照搬 Qt 界面）。

---

## 3. 技术选型决策

### 编程语言：**C++20（首选）** 或 **Rust（备选）**

#### 为什么选 C++20（Win32 + D3D11 + Direct2D）

- 调用 `DXGI`、`Direct3D 11`、`DirectComposition`、`DirectWrite` 和 `Win32 Shell_NotifyIcon` 时无需 FFI 胶水层，微软官方头文件开箱即用。
- 配合 `hidapi`（单 C 文件），编译出的 `.exe` 体积预计可控制在 **300 KB ~ 600 KB**，内存占用有机会压缩到 **5 MB 以内**。

#### 为什么选 Rust（`windows-rs` + `hidapi`）

- 内存安全，Cargo 包管理体验好，`windows-rs` 对 DirectComposition / D3D11 的绑定较完善，体积预计约 **1 MB ~ 2 MB**，内存同样可保持较低水平。

> **避坑提示**：切勿使用 Electron、Tauri（WebView2 常驻内存也在 40 MB+）、WPF 或 Qt，否则仅 UI 框架开销就可能超出“超轻量化”的初衷。

---

## 4. 系统架构设计

```text
+-------------------------------------------------------------------+
|                        主进程 (单 EXE, ~5MB RAM)                    |
+-------------------------------------------------------------------+
|                                                                   |
|  [1. 托盘与配置模块 (Win32)]        [2. HID 电量采集线程 (低频唤醒)]  |
|   - Shell_NotifyIconW 托盘图标      - 监听 WM_DEVICECHANGE 插拔    |
|   - 右键菜单 (设置/穿透/自启/退出)   - 定时(30s~60s)发送 HID 查询包  |
|   - config.ini 本地配置持久化       - 解析 HP Creator 电量 & 充电态 |
|                 |                                 |               |
|                 v                                 v               |
|  +-------------------------------------------------------------+  |
|  |       [3. 液态玻璃渲染引擎 (GPU / D3D11 + DComp)]             |  |
|  |  1) DXGI Desktop Duplication 获取桌面纹理 (显存零拷贝)         |  |
|  |  2) DirtyRect 检测: 仅当 88x28 小窗区域像素变化时才唤醒渲染     |  |
|  |  3) HLSL Pixel Shader: SDF 胶囊折射 + 色散 + 高斯/Kawase模糊   |  |
|  |  4) Direct2D/DirectWrite: 叠加极简电量图标与百分比文字         |  |
|  |  5) DirectComposition: 提交至无边框置顶透明窗口               |  |
|  +-------------------------------------------------------------+  |
+-------------------------------------------------------------------+
```

---

## 5. 核心关键技术与难点解决方案

### 5.1 防止“无限套娃”重影（最关键的一行 API）

由于 `DXGI Desktop Duplication` 会抓取整个桌面，如果不做隔离，小窗可能会把自身也抓进去再折射一遍，导致画面发白或出现无限镜像。

**解法**：在创建窗口后，调用 Windows 10 2004+ 支持的 API：

```cpp
// 让 DXGI 抓屏与系统录屏自动忽略本窗口，避免递归重影
SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
```

### 5.2 如何调用 NVIDIA 独立显卡且保持极低占用？

#### 1. 指定 NVIDIA 独显执行

在程序入口导出 NVIDIA Optimus 环境变量符号：

```cpp
extern "C" {
    __declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
}
```

或者使用 `IDXGIFactory6::EnumAdapterByGpuPreference(..., DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE)` 显式选择高性能 GPU 来创建 `ID3D11Device`。

> **注意**：如果是双显卡（核显 + 独显）笔记本，且显示器直连核显，DXGI 抓屏必须在输出桌面的 Adapter 上执行；台式机显示器直连 NVIDIA 显卡时，全链路才可能在 NVIDIA 显存内完成零拷贝。

#### 2. “零空闲消耗”的脏矩形按需渲染

- 不要写 `while(true)` 进行 60 FPS 空转循环。
- 利用 `IDXGIOutputDuplication::AcquireNextFrame(timeout)` 阻塞等待桌面更新。
- 拿到新帧后，调用 `GetFrameDirtyRects` 检查变动区域是否与小窗的矩形（例如 `90×28` 区域）有交集。**如果没有交集，直接跳过 Shader 计算和 Present。** 这样在静态阅读、写代码时可以避免不必要的渲染工作。
- 当小窗下方的窗口移动、播放视频或小窗自身移动时，再按需触发 GPU Shader 渲染；计算区域仅为 **小于 `100px × 32px`** 的纹理块。

### 5.3 液态玻璃 HLSL Shader 核心数学逻辑

在 Pixel Shader 中，针对小窗的 UV 坐标（归一化到 `[-1, 1]`）：

1. **SDF（有向距离场）**：计算圆角胶囊（Rounded Box）到边缘的距离 `d`。
2. **边缘透镜折射**：当像素靠近玻璃边缘时，根据 SDF 的梯度（法线向量 `n`）和折射率（IOR，约 `1.45`），对背景纹理采样坐标施加偏移：

   $$\text{UV}_{\text{refract}} = \text{UV} + \vec{n} \cdot \text{smoothstep}(0, \text{edgeWidth}, -d) \cdot \text{refractionStrength}$$

3. **色散（Chromatic Aberration）**：对 R、G、B 三个通道分别使用微小的偏移差（如 `0.98x`、`1.00x`、`1.02x`）采样背景，获得光学玻璃质感。
4. **菲涅耳高光（Specular Rim）**：在胶囊顶部与边缘叠加一层微弱的白色半透明描边光效，随背景亮度自适应调整对比度（暗背景提亮边框，亮背景加深微阴影）。

### 5.4 无感悬浮窗与托盘交互

#### 窗口属性

```cpp
WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP
```

- 不出现在任务栏和 `Alt+Tab` 列表中。
- 点击或刷新时不抢占当前游戏/软件的输入焦点。

#### UI 布局（小于 100 px）

- 胶囊尺寸：宽 `84px` × 高 `26px`。
- 左侧：极简矢量电池图标，随电量绿/黄/红平滑变色，充电时显示闪电符号。
- 右侧：清晰的无衬线数字，例如 `86%`。

#### 系统托盘右键菜单

- 立即刷新电量。
- 锁定小窗位置 / 开启鼠标穿透（`WS_EX_TRANSPARENT`）。
- 渲染模式切换：`NVIDIA 液态玻璃（实时折射）` / `极简模式（静态毛玻璃，省电）`。
- 折射强度与模糊度微调。
- 开机自启动（写入注册表 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`）。
- 退出。

---

## 6. 分阶段开发路线图

### Phase 1：HP Creator 2.4G HID 协议验证（1 天）

1. 查阅 `pop-os/mouse-configurator` 源码，确认 HP 930/935 的 `VID`、`PID` 与电量查询指令。
2. 使用 C++（`hidapi`）或 Python（`pyhidapi`）编写一个约 50 行的命令行脚本，测试插入 2.4G 接收器时能否稳定读取电量百分比与充电状态。
3. **兜底方案**：若指令不匹配，安装 `USBPcap + Wireshark`，打开一次官方 HP Accessory Center，过滤 USB HID 报文，尝试捕获明文指令。

### Phase 2：Win32 无边框托盘与电量逻辑（1 天）

1. 搭建纯 Win32 窗口框架与 `Shell_NotifyIconW` 托盘右键菜单。
2. 接入后台电量轮询线程（支持睡眠唤醒和 USB 热插拔自动重连）。
3. 使用 Direct2D / DirectWrite 绘制小于 `100px` 的胶囊内电池图标与百分比文字。

### Phase 3：GPU D3D11 液态玻璃管线（2~3 天）

1. 集成 `DXGI Desktop Duplication` 与 `WDA_EXCLUDEFROMCAPTURE` 防套娃机制。
2. 编写并调优液态玻璃 HLSL Shader（SDF 胶囊 + 边缘折射 + 色散 + Dual Kawase 模糊）。
3. 接入 `DirectComposition`，将 SwapChain 透明合成到窗口。

### Phase 4：性能压榨与自用打磨（1 天）

1. 加入 `DirtyRects` 脏区域判断与全屏游戏自动隐藏 / 降频逻辑。
2. 使用 Windows 任务管理器与 GPU-Z 验证静态占用（目标：RAM < 8 MB、CPU < 0.1%、静态 GPU 占用尽可能接近 0）。
3. 静态链接编译为单个 `.exe`，配置开机自启动。

---

## 7. 下一步开发建议

确定首选 **C++20** 还是 **Rust** 后，可以先从以下任一方向开始：

- **Phase 1**：生成 HP Creator HID 电量探测脚本，优先验证 2.4G 接收器的电量读取协议。
- **Phase 3**：编写 D3D11 + DirectComposition 液态玻璃核心 Shader 与窗口骨架代码。

建议优先完成 **Phase 1**。只有先确认 HP Creator 2.4G 接收器能够稳定返回电量数据，后续 UI 和渲染开发才有明确的数据接口。
