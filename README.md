# HP Creator 2.4G 鼠标液态玻璃电量监视器 (`HpMouseBatteryGlass`自用项目)

基于纯原生 **C++20 + Win32 + Direct3D 11 + HLSL + DirectComposition + Direct2D/DirectWrite + 静态 vendored `hidapi`** 打造的超轻量化桌面悬浮胶囊电量小组件，专为 **HP Creator 930 / 935（2.4G 接收器 `VID 0x03F0 / PID 0x544A` 及蓝牙 `PID 0x524A`）** 无线鼠标设计。

## 交付产物

- **主程序单文件**：`release/HpMouseBatteryGlass.exe`（Release `/MT` 静态链接单文件，无任何第三方或 VC++ 运行时 DLL 依赖）
- **Phase 1 协议探测工具**：`build/hp_hid_probe.exe`（命令行实时枚举与报文调试工具）
- **同目录运行文件**：
  - `config.ini`（自动生成）：位置、锁定、穿透、主题、字色、渲染模式、折射/模糊度、全屏隐藏、轮询间隔等持久化配置
  - `hid_debug.log`（**默认关闭、零磁盘写入**）：仅在通过命令行参数 `--debug-hid` 或 `--dump-hid` 启动时生成

## 核心特性（v1.5 终极体验版）

1. **真实 HP Creator 930/935 HID 协议与智能充电联动**：
   - 参考 `pop-os/mouse-configurator` 协议规范（Signature `0x0CF3`，Report ID `0x01`，电池查询 `kind=5`，电池事件 `kind=6`，固件查询 `kind=0/1`），完整解析 `kind=6` 协议报文。
   - **电量上升智能推断充电态 + 硬件标志位兜底**：针对 HP Creator 930/935 2.4G 固件无独立充电标志位的硬件特性，在持续连接期间自动追踪有效电量——一旦检测到 `newBattery > lastBattery` 立即进入充电态；若电量开始下降、连续 **12 分钟** 未再上涨或鼠标断连重连，则自动退出充电态（同时保留 `chargeByte[5]` 硬件标志位判断作为兼容兜底）。
   - **常驻零功耗推送监听 + `< 1 秒` 极速热插拔重连**：显式注册 `GUID_DEVINTERFACE_HID`（`{4D1E55B2-F16F-11CF-88CB-001111000030}`）+ 300ms 防抖唤醒 Windows Event + 插拔后极速连发握手，实现 2.4G 接收器重新插回 1 秒内秒连。
   - **零默认磁盘 I/O**：常规启动完全不写 `hid_debug.log`，仅在命令行附加 `--debug-hid` 时记录纯净协议变化日志（亦保留 `--dump-hid` 一次性诊断参数）。
   - **多色分级电量条与充电视觉联动**：电池外框跟随当前字体颜色，电量填充条按电量直观分级（`>50%` 通透绿 / `21%~50%` 暖琥珀黄 / `<=20%` 警示红）；充电态优先呈现 Apple 翡翠绿填充 + 白色闪电与绿色“充电中”胶囊延展。
   - 支持 USB `WM_DEVICECHANGE` 热插拔自动重连、系统睡眠唤醒（`WM_POWERBROADCAST`）立即刷新、休眠状态记忆上次电量。
2. **双主题 + 凸透镜放大光学 + GPU 自适应字色管线**：
   - **浅色模式（100% 纯净透明）**：彻底去除一切灰/白底色混色（`tintMix = 0`），仅靠背景纹理光学折射、微色散与 1px 菲涅耳边缘高光展现真实水晶液滴质感。
   - **深色模式（高通透暗调）**：极低暗调水晶混色（`0.05~0.15`），清澈通透。
   - **凸透镜放大光学（`1.05x ~ 1.12x`）**：中心对背景 UV 施加向心收缩放大，边缘结合解析 SDF 法线做非线性透镜折射弯曲与 R/G/B 棱镜色散。
   - **GPU 极速自适应字色（自动 / 黑色 / 白色）**：浅色模式默认“自动（随背景切换）”，在 NVIDIA GPU 上通过 `PS_AvgBackdrop1x1` 将胶囊区域背景平均为 `1×1` 像素，仅在背景变化或拖动后以 `<= 4Hz`（250ms 节流）非阻塞回读（`D3D11_MAP_FLAG_DO_NOT_WAIT`），按 $L = 0.299R + 0.587G + 0.114B$ 结合滞回区间（`>0.58` 切黑字、`<0.42` 切白字）无闪烁切换字色。
   - **GPU 离屏缓存 UI + 60Hz 拖动节流**：Direct2D 文字与图标缓存为离屏 GPU 纹理，拖动与视频播放期间 **0 次 CPU D2D 重绘**，由 NVIDIA GPU 单 Pass 合成。
   - **静止背景实时监测（真·液态玻璃）**：硬件 DDA（`DirtyRects + MoveRects`）与 Optimus 零分配 DIB 局部像素 Diff 双轨无缝衔接，静止 0% GPU、动态 60Hz 实时折射。
3. **强化置顶与点击展开卡片**：
   - 默认 `88×26 DIP` 圆角胶囊，`WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP`。
   - **锁定最顶层（Always on Top）**：支持托盘与 `config.ini` 开关（默认开启），通过零空转的 `SetWinEventHook(EVENT_SYSTEM_FOREGROUND)` 在窗口焦点切换或点击任务栏时即时强化 `HWND_TOPMOST`。
   - **4px 阈值状态机**：展开态拖拽松手绝不误触收起；单击平滑展开为 `152×64 DIP` 详情卡片，展示连接/充电状态、同步时间与一键“固定/解锁悬浮窗”图标按钮。

## 从源码编译

需要 Visual Studio 2022（MSVC x64）、CMake、Ninja 与 Windows 10/11 SDK（含 `fxc.exe`）：

```cmd
call "D:\visuals\VC\Auxiliary\Build\vcvars64.bat"
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

## 由Gemini生成。
