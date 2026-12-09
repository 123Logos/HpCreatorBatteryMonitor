# HP Creator 2.4G 鼠标液态玻璃电量监视器 (`HpMouseBatteryGlass`自用项目)

基于纯原生 **C++20 + Win32 + Direct3D 11 + HLSL + DirectComposition + Direct2D/DirectWrite + 静态 vendored `hidapi`** 打造的超轻量化桌面悬浮胶囊电量小组件，专为 **HP Creator 930 / 935（2.4G 接收器 `VID 0x03F0 / PID 0x544A` 及蓝牙 `PID 0x524A`）** 无线鼠标设计。

## 交付产物

- **主程序单文件**：`release/HpMouseBatteryGlass.exe`（Release `/MT` 静态链接单文件，无任何第三方或 VC++ 运行时 DLL 依赖）
- **Phase 1 协议探测工具**：`build/hp_hid_probe.exe`（命令行实时枚举与报文调试工具）
- **同目录运行文件**：
  - `config.ini`（自动生成）：位置、锁定、穿透、主题、字色、渲染模式、折射/模糊度、全屏隐藏、轮询间隔等持久化配置
  - `hid_debug.log`（**默认关闭、零磁盘写入**）：仅在通过命令行参数 `--debug-hid` 或 `--dump-hid` 启动时生成

## 核心特性（v1.8 拖动实时动态背景 + WCAG 精准自适应字色）

1. **真实 HP Creator 930/935 HID 协议与智能充电联动**：
   - 参考 `pop-os/mouse-configurator` 协议规范（Signature `0x0CF3`，Report ID `0x01`，电池查询 `kind=5`，电池事件 `kind=6`，固件查询 `kind=0/1`），完整解析 `kind=6` 协议报文。
   - **电量上升智能推断充电态 + 硬件标志位兜底**：针对 HP Creator 930/935 2.4G 固件无独立充电标志位的硬件特性，在持续连接期间自动追踪有效电量——一旦检测到 `newBattery > lastBattery` 立即进入充电态；若电量开始下降、连续 **12 分钟** 未再上涨或鼠标断连重连，则自动退出充电态（同时保留 `chargeByte[5]` 硬件标志位判断作为兼容兜底）。
   - **常驻零功耗推送监听 + `< 1 秒` 极速热插拔重连**：显式注册 `GUID_DEVINTERFACE_HID`（`{4D1E55B2-F16F-11CF-88CB-001111000030}`）+ 300ms 防抖唤醒 Windows Event + 插拔后极速连发握手，实现 2.4G 接收器重新插回 1 秒内秒连。
   - **零默认磁盘 I/O**：常规启动完全不写 `hid_debug.log`，仅在命令行附加 `--debug-hid` 时记录纯净协议变化日志（亦保留 `--dump-hid` 一次性诊断参数）。
   - **多色分级电量条与充电视觉联动**：电池外框跟随当前字体颜色，电量填充条按电量直观分级（`>50%` 通透绿 / `21%~50%` 暖琥珀黄 / `<=20%` 警示红）；充电态优先呈现 Apple 翡翠绿填充 + 白色闪电与绿色“充电中”胶囊延展。
   - 支持 USB `WM_DEVICECHANGE` 热插拔自动重连、系统睡眠唤醒（`WM_POWERBROADCAST`）立即刷新、休眠状态记忆上次电量。
2. **极速低延迟液态玻璃光学 + GPU 自适应字色管线**：
   - **0 延迟队列与单帧直出**：DirectComposition SwapChain 开启 `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` + `SetMaximumFrameLatency(1)`，`Present(0, 0)` 后立即 `DCompDevice->Commit()`；渲染线程通过 MMCSS `"Window Manager"` + `THREAD_PRIORITY_ABOVE_NORMAL` 极速唤醒。
   - **动态画面全速跟随、拖动永不定格、静态 0% GPU**：硬件 DDA 与 `DwmFlush()` 对齐的 Optimus 区域 Diff 双轨无人工低帧上限；UI 线程通过无锁原子坐标与渲染线程彻底解耦，长按/拖动期间抓屏持续实时运行（背后视频/动图全程流畅播放），同时基于带充足边距的实时动态纹理实现 0 延迟 UV 补绘。
   - **双主题 + 凸透镜放大光学（`1.05x ~ 1.12x`）**：浅色模式 100% 纯净透明（`tintMix = 0`），深色模式极低暗调通透，结合解析 SDF 法线实现非线性折射弯曲与 R/G/B 棱镜色散。
   - **WCAG 线性感知自适应字色（自动 / 黑色 / 白色）**：GPU 仅采样胶囊中心 65% 核心文字区，逐点转线性亮度（$C^{2.2}$）并计算 WCAG 相对亮度 $L_{\text{lin}} = 0.2126 R_{\text{lin}} + 0.7152 G_{\text{lin}} + 0.0722 B_{\text{lin}}$，通过双缓冲 Ping-Pong Staging 以 `55ms` 极速非阻塞 `DO_NOT_WAIT` 回读，结合 WCAG 滞回区间（`>0.23` 切黑字、`<0.14` 切白字）与 1px 反色微光晕，中灰/明暗交界清晰锐利。
   - **GPU 离屏缓存 UI**：Direct2D 文字与图标缓存为离屏 GPU 纹理，拖动与视频播放期间 **0 次 CPU D2D 重绘**。
3. **强化置顶与点击展开卡片**：
   - 默认 `88×26 DIP` 圆角胶囊，`WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP`。
   - **智能防干扰置顶（Always on Top）**：支持托盘与 `config.ini` 开关（默认开启），通过 `SetWinEventHook(EVENT_SYSTEM_FOREGROUND)` 120ms 异步合并 + 真实 Z-Order 遮挡检测（`DWMWA_CLOAKED` 过滤），仅在被遮挡时轻触补置顶，绝不干扰浏览器视频销毁。
   - **4px 阈值状态机**：展开态拖拽松手绝不误触收起；单击平滑展开为 `152×64 DIP` 详情卡片，展示连接/充电状态、同步时间与一键“固定/解锁悬浮窗”图标按钮。

## 从源码编译

需要 Visual Studio 2022（MSVC x64）、CMake、Ninja 与 Windows 10/11 SDK（含 `fxc.exe`）：

```cmd
call "D:\visuals\VC\Auxiliary\Build\vcvars64.bat"
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

## 由Gemini生成。
