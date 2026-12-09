#include "tray_window.h"

#include <initguid.h>
#include <dbt.h>
#include <dwmapi.h>
#include <hidclass.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace app {

namespace {

constexpr wchar_t  kWindowClassName[] = L"HpMouseLiquidGlassPillWnd";
constexpr UINT     kMsgTrayIcon       = WM_APP + 101;
constexpr UINT     kMsgBatteryUpdate  = WM_APP + 102;
constexpr UINT_PTR kTimerFullscreen   = 1;
constexpr UINT_PTR kTimerExpandAnim   = 2;
constexpr UINT_PTR kTimerDevDebounce  = 3;
constexpr UINT_PTR kTimerTopmostCheck = 4;

// Explicit GUID_DEVINTERFACE_HID {4D1E55B2-F16F-11CF-88CB-001111000030}
constexpr GUID kGuidDevInterfaceHid = {
    0x4D1E55B2, 0xF16F, 0x11CF, {0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}
};

constexpr int   kDragThresholdPx      = 4;     // >= 4px movement switches click -> drag
constexpr int   kChargingPillWidthDip = 132;   // Widens gracefully when charging to show "充电中" with zero overlap
constexpr int   kExpandedWidthDip     = 152;   // Compact glass card width when expanded
constexpr int   kExpandedHeightDip    = 64;    // ~64px height when expanded
constexpr float kExpandAnimMs         = 160.0f;

// Context Menu Command IDs
enum MenuCmd : UINT {
    IDM_REFRESH         = 1001,
    IDM_TOGGLE_EXPAND   = 1002,
    IDM_LOCK            = 1003,
    IDM_ALWAYS_ON_TOP   = 1007,
    IDM_CLICK_THROUGH   = 1004,
    IDM_HIDE_FULLSCREEN = 1005,
    IDM_RESET_POS       = 1006,
    IDM_THEME_LIGHT     = 1008,
    IDM_THEME_DARK      = 1009,
    IDM_INK_AUTO        = 1014,
    IDM_INK_BLACK       = 1012,
    IDM_INK_WHITE       = 1013,
    IDM_MODE_LIQUID     = 1010,
    IDM_MODE_MINIMAL    = 1011,
    IDM_REFRACT_SUBTLE  = 1020,
    IDM_REFRACT_BAL     = 1021,
    IDM_REFRACT_VIVID   = 1022,
    IDM_BLUR_CRISP      = 1030,
    IDM_BLUR_BAL        = 1031,
    IDM_BLUR_FROSTED    = 1032,
    IDM_AUTOSTART       = 1050,
    IDM_OPEN_LOG        = 1051,
    IDM_EXIT            = 1099
};

int DipToPx(int dip, UINT dpi) {
    return MulDiv(dip, static_cast<int>(dpi), 96);
}

int DipFloatToPx(float dip, UINT dpi) {
    return static_cast<int>(std::lround(dip * static_cast<float>(dpi) / 96.0f));
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool ApproxEq(float a, float b) {
    return std::fabs(a - b) < 0.08f;
}

TrayWindow* gActiveTrayWindow = nullptr;

} // namespace

TrayWindow::TrayWindow() = default;

TrayWindow::~TrayWindow() {
    Shutdown();
}

bool TrayWindow::Initialize(HINSTANCE hInst, bool enableDebugLog) {
    hInst_          = hInst;
    enableDebugLog_ = enableDebugLog;
    cfg_            = LoadConfig();
    taskbarCreatedMsg_ = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc{sizeof(WNDCLASSEXW)};
    wc.lpfnWndProc   = &TrayWindow::WndProcStatic;
    wc.hInstance     = hInst_;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWindowClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    dpi_ = GetDpiForSystem();

    DWORD exStyle = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP;
    if (cfg_.alwaysOnTop) exStyle |= WS_EX_TOPMOST;
    if (cfg_.clickThrough) exStyle |= WS_EX_TRANSPARENT;

    hwnd_ = CreateWindowExW(
        exStyle,
        kWindowClassName,
        L"HP Creator Battery Glass",
        WS_POPUP,
        0, 0, DipToPx(cfg_.width, dpi_), DipToPx(cfg_.height, dpi_),
        nullptr, nullptr, hInst_, this);
    if (!hwnd_) return false;

    UINT wDpi = GetDpiForWindow(hwnd_);
    if (wDpi > 0) dpi_ = wDpi;

    // Exclude our floating pill from DXGI DDA & BitBlt capture -> zero recursive self-mirroring!
    SetWindowDisplayAffinity(hwnd_, WDA_EXCLUDEFROMCAPTURE);

    ApplyWindowPositionAndSize(cfg_.posX < 0 || cfg_.posY < 0);

    // Explicitly register GUID_DEVINTERFACE_HID ({4D1E55B2-F16F-11CF-88CB-001111000030})
    DEV_BROADCAST_DEVICEINTERFACE_W filter{};
    filter.dbcc_size       = sizeof(filter);
    filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    filter.dbcc_classguid  = kGuidDevInterfaceHid;
    devNotify_ = RegisterDeviceNotificationW(hwnd_, &filter, DEVICE_NOTIFY_WINDOW_HANDLE);

    if (!renderer_.Initialize(hwnd_, cfg_, dpi_)) {
        return false;
    }

    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    NotifyRendererGeometry(false);

    gActiveTrayWindow = this;
    UpdateAlwaysOnTopHook();

    AddOrUpdateTrayIcon(true);

    batteryMonitor_.Start(cfg_.pollIntervalSec,
                          enableDebugLog_ ? GetDebugLogPath() : L"",
                          enableDebugLog_,
                          [hwnd = hwnd_](const hp::BatteryStatus&) {
                              PostMessageW(hwnd, kMsgBatteryUpdate, 0, 0);
                          });

    SetTimer(hwnd_, kTimerFullscreen, 1500, nullptr);
    return true;
}

int TrayWindow::RunMessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

void TrayWindow::Shutdown() {
    UnhookAlwaysOnTop();
    if (gActiveTrayWindow == this) {
        gActiveTrayWindow = nullptr;
    }
    if (hwnd_) {
        KillTimer(hwnd_, kTimerFullscreen);
        KillTimer(hwnd_, kTimerExpandAnim);
        KillTimer(hwnd_, kTimerDevDebounce);
        KillTimer(hwnd_, kTimerTopmostCheck);
    }
    batteryMonitor_.Stop();
    renderer_.Shutdown();
    RemoveTrayIcon();
    if (trayIcon_) {
        DestroyIcon(trayIcon_);
        trayIcon_ = nullptr;
    }
    if (devNotify_) {
        UnregisterDeviceNotification(devNotify_);
        devNotify_ = nullptr;
    }
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

void TrayWindow::ComputeDefaultPosition(int& outX, int& outY) const {
    RECT workArea{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    const int w       = DipToPx(cfg_.width, dpi_);
    const int h       = DipToPx(cfg_.height, dpi_);
    const int marginX = DipToPx(16, dpi_);
    const int marginY = DipToPx(12, dpi_);
    outX = workArea.right - w - marginX;
    outY = workArea.bottom - h - marginY;
}

void TrayWindow::ApplyWindowStyles() {
    if (!hwnd_) return;
    LONG_PTR exStyle = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    exStyle |= (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP);
    if (cfg_.alwaysOnTop) {
        exStyle |= WS_EX_TOPMOST;
    } else {
        exStyle &= ~static_cast<LONG_PTR>(WS_EX_TOPMOST);
    }
    if (cfg_.clickThrough) {
        exStyle |= WS_EX_TRANSPARENT;
    } else {
        exStyle &= ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
    }
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, exStyle);
    SetWindowPos(hwnd_, cfg_.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    UpdateAlwaysOnTopHook();
}

void TrayWindow::UpdateAlwaysOnTopHook() {
    if (cfg_.alwaysOnTop && hwnd_) {
        if (!fgEventHook_) {
            fgEventHook_ = SetWinEventHook(
                EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                nullptr, &TrayWindow::WinEventProcStatic,
                0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        }
        ReinforceTopmost(/*force=*/true);
    } else {
        UnhookAlwaysOnTop();
    }
}

void TrayWindow::UnhookAlwaysOnTop() {
    if (hwnd_) {
        KillTimer(hwnd_, kTimerTopmostCheck);
    }
    if (fgEventHook_) {
        UnhookWinEvent(fgEventHook_);
        fgEventHook_ = nullptr;
    }
}

bool TrayWindow::NeedsTopmostReinforce() const {
    if (!hwnd_ || !cfg_.alwaysOnTop || hiddenByFullscreen_ || !IsWindowVisible(hwnd_)) return false;
    if ((GetWindowLongPtrW(hwnd_, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) return true;

    RECT myRc{};
    if (!GetWindowRect(hwnd_, &myRc) || IsRectEmpty(&myRc)) return false;

    // Walk windows strictly above us in Z-order; only reinforce if a visible, uncloaked window
    // actually overlaps our capsule (avoids perturbing DWM/Edge MPO when already unobstructed!).
    for (HWND w = GetWindow(hwnd_, GW_HWNDPREV); w != nullptr; w = GetWindow(w, GW_HWNDPREV)) {
        if (!IsWindowVisible(w) || IsIconic(w)) continue;

        BOOL cloaked = FALSE;
        if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
            continue;
        }

        RECT wr{};
        if (!GetWindowRect(w, &wr) || IsRectEmpty(&wr)) continue;

        RECT inter{};
        if (IntersectRect(&inter, &myRc, &wr)) {
            return true;
        }
    }
    return false;
}

void TrayWindow::ReinforceTopmost(bool force) {
    if (!hwnd_ || !cfg_.alwaysOnTop || hiddenByFullscreen_ || !IsWindowVisible(hwnd_)) return;
    if (!force && !NeedsTopmostReinforce()) return;
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING);
}

void CALLBACK TrayWindow::WinEventProcStatic(HWINEVENTHOOK, DWORD event, HWND hwndFg,
                                             LONG idObject, LONG, DWORD, DWORD) {
    if (event != EVENT_SYSTEM_FOREGROUND || idObject != OBJID_WINDOW) return;
    TrayWindow* self = gActiveTrayWindow;
    if (!self || !self->hwnd_ || !self->cfg_.alwaysOnTop || hwndFg == self->hwnd_) return;
    // Defer 120ms asynchronously (coalesced) so we NEVER interrupt DWM/Edge mid-teardown
    // when closing a Bilibili video tab or switching hardware-accelerated pages!
    SetTimer(self->hwnd_, kTimerTopmostCheck, 120, nullptr);
}

void TrayWindow::ApplyWindowPositionAndSize(bool resetToDefault) {
    if (!hwnd_) return;
    const int baseW = DipToPx(cfg_.width, dpi_);
    const int baseH = DipToPx(cfg_.height, dpi_);

    int x = cfg_.posX;
    int y = cfg_.posY;
    if (resetToDefault || x < -10000 || y < -10000) {
        ComputeDefaultPosition(x, y);
        cfg_.posX = x;
        cfg_.posY = y;
        SaveConfig(cfg_);
    } else {
        POINT testPt{x + baseW / 2, y + baseH / 2};
        HMONITOR mon = MonitorFromPoint(testPt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof(MONITORINFO)};
        if (GetMonitorInfoW(mon, &mi)) {
            x = std::clamp<int>(x, mi.rcMonitor.left, std::max<int>(mi.rcMonitor.left, mi.rcMonitor.right - baseW));
            y = std::clamp<int>(y, mi.rcMonitor.top, std::max<int>(mi.rcMonitor.top, mi.rcMonitor.bottom - baseH));
        }
    }

    collapsedAnchor_ = {x, y};
    if (resetToDefault) {
        expanded_       = false;
        expandProgress_ = 0.0f;
        animActive_     = false;
        KillTimer(hwnd_, kTimerExpandAnim);
    }
    ApplyCurrentExpandedGeometry(false);
}

bool TrayWindow::IsChargingVisual() const {
    return latestStatus_.charging;
}

int TrayWindow::EffectiveCollapsedWidthDip() const {
    return IsChargingVisual() ? std::max(cfg_.width, kChargingPillWidthDip) : cfg_.width;
}

void TrayWindow::SyncChargingPillGeometry() {
    if (!hwnd_) return;
    // Anchor smartly so widening from 88 -> 132 DIP near right edge grows cleanly leftward
    HMONITOR mon = MonitorFromPoint(collapsedAnchor_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(MONITORINFO)};
    if (GetMonitorInfoW(mon, &mi)) {
        const int baseW = DipToPx(cfg_.width, dpi_);
        growLeft_ = (collapsedAnchor_.x + baseW / 2) > (mi.rcWork.left + mi.rcWork.right) / 2;
    }
    ApplyCurrentExpandedGeometry(false);
}

void TrayWindow::ApplyCurrentExpandedGeometry(bool dragging) {
    if (!hwnd_) return;
    const int   collapsedW = EffectiveCollapsedWidthDip();
    const float wDip       = static_cast<float>(collapsedW) + (kExpandedWidthDip - collapsedW) * expandProgress_;
    const float hDip       = static_cast<float>(cfg_.height) + (kExpandedHeightDip - cfg_.height) * expandProgress_;
    const int   curW       = DipFloatToPx(wDip, dpi_);
    const int   curH       = DipFloatToPx(hDip, dpi_);
    const int   baseW      = DipToPx(cfg_.width, dpi_);
    const int   baseH      = DipToPx(cfg_.height, dpi_);

    int x = collapsedAnchor_.x - (growLeft_ ? (curW - baseW) : 0);
    int y = collapsedAnchor_.y - (growUp_ ? (curH - baseH) : 0);

    // Keep within monitor bounds during expansion / charging widen
    HMONITOR mon = MonitorFromPoint(collapsedAnchor_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(MONITORINFO)};
    if (GetMonitorInfoW(mon, &mi)) {
        x = std::clamp<int>(x, mi.rcMonitor.left, std::max<int>(mi.rcMonitor.left, mi.rcMonitor.right - curW));
        y = std::clamp<int>(y, mi.rcMonitor.top, std::max<int>(mi.rcMonitor.top, mi.rcMonitor.bottom - curH));
    }

    SetWindowPos(hwnd_, cfg_.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, x, y, curW, curH, SWP_NOACTIVATE);
    NotifyRendererGeometry(dragging);
}

void TrayWindow::SyncCollapsedAnchorFromCurrentRect() {
    if (!hwnd_) return;
    RECT rc{};
    GetWindowRect(hwnd_, &rc);
    const int curW  = rc.right - rc.left;
    const int curH  = rc.bottom - rc.top;
    const int baseW = DipToPx(cfg_.width, dpi_);
    const int baseH = DipToPx(cfg_.height, dpi_);
    collapsedAnchor_.x = rc.left + (growLeft_ ? (curW - baseW) : 0);
    collapsedAnchor_.y = rc.top + (growUp_ ? (curH - baseH) : 0);
}

void TrayWindow::NotifyRendererGeometry(bool dragging) {
    if (!hwnd_) return;
    RECT rc{};
    GetWindowRect(hwnd_, &rc);
    renderer_.UpdateWindowGeometry(rc, dpi_, dragging, expandProgress_);
}

void TrayWindow::ToggleExpanded() {
    expanded_ = !expanded_;

    if (expanded_) {
        // Choose expansion direction smartly so the card never clips off bottom/right edges
        RECT rc{};
        GetWindowRect(hwnd_, &rc);
        HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof(MONITORINFO)};
        if (GetMonitorInfoW(mon, &mi)) {
            const int cx = (rc.left + rc.right) / 2;
            const int cy = (rc.top + rc.bottom) / 2;
            growLeft_ = cx > (mi.rcWork.left + mi.rcWork.right) / 2;
            growUp_   = cy > (mi.rcWork.top + mi.rcWork.bottom) / 2;
        }
    } else {
        renderer_.UpdateHoverState(false);
    }

    animFrom_      = expandProgress_;
    animTo_        = expanded_ ? 1.0f : 0.0f;
    animStartTick_ = GetTickCount64();
    animActive_    = true;
    SetTimer(hwnd_, kTimerExpandAnim, 15, nullptr);
    StepExpandAnimation();
}

void TrayWindow::StepExpandAnimation() {
    if (!animActive_) return;
    const ULONGLONG elapsed = GetTickCount64() - animStartTick_;
    const float t = std::clamp(static_cast<float>(elapsed) / kExpandAnimMs, 0.0f, 1.0f);
    // Cubic ease-out for Apple-like springy deceleration
    const float inv  = 1.0f - t;
    const float ease = 1.0f - inv * inv * inv;
    expandProgress_  = animFrom_ + (animTo_ - animFrom_) * ease;

    ApplyCurrentExpandedGeometry(false);

    if (t >= 1.0f) {
        expandProgress_ = animTo_;
        animActive_     = false;
        KillTimer(hwnd_, kTimerExpandAnim);
        ApplyCurrentExpandedGeometry(false);
    }
}

HICON TrayWindow::CreateDynamicBatteryIcon(int percent, bool charging, bool connected) const {
    constexpr int kSz = 32;
    BITMAPV5HEADER bi{};
    bi.bV5Size        = sizeof(BITMAPV5HEADER);
    bi.bV5Width       = kSz;
    bi.bV5Height      = -kSz;
    bi.bV5Planes      = 1;
    bi.bV5BitCount    = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask     = 0x00FF0000;
    bi.bV5GreenMask   = 0x0000FF00;
    bi.bV5BlueMask    = 0x000000FF;
    bi.bV5AlphaMask   = 0xFF000000;

    uint32_t* px = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP hColor = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi),
                                      DIB_RGB_COLORS, reinterpret_cast<void**>(&px), nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hColor || !px) return nullptr;

    std::memset(px, 0, kSz * kSz * sizeof(uint32_t));

    auto putPx = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (x < 0 || x >= kSz || y < 0 || y >= kSz) return;
        px[y * kSz + x] = (static_cast<uint32_t>(a) << 24) |
                          (static_cast<uint32_t>(r) << 16) |
                          (static_cast<uint32_t>(g) << 8)  |
                          static_cast<uint32_t>(b);
    };

    // Multi-color graded battery fill (charging priority green; >50% green, 21~50% amber, <=20% red)
    uint8_t fillR = 48, fillG = 209, fillB = 88;
    if (!charging && percent >= 0) {
        if (percent > 50) {
            fillR = 48;  fillG = 209; fillB = 88;
        } else if (percent > 20) {
            fillR = 255; fillG = 199; fillB = 36;
        } else {
            fillR = 255; fillG = 69;  fillB = 58;
        }
    }
    const uint8_t fillA = (connected || percent >= 0 || charging) ? 255 : 140;

    for (int y = 6; y <= 25; ++y) {
        for (int x = 2; x <= 26; ++x) {
            bool corner = ((x == 2 || x == 26) && (y == 6 || y == 25));
            if (corner) continue;
            bool border = (x == 2 || x == 3 || x == 25 || x == 26 || y == 6 || y == 7 || y == 24 || y == 25);
            if (border) {
                putPx(x, y, 255, 255, 255, 245);
            } else {
                putPx(x, y, 20, 24, 32, 195);
            }
        }
    }
    // Terminal nub
    for (int y = 12; y <= 19; ++y) {
        for (int x = 28; x <= 30; ++x) {
            putPx(x, y, 255, 255, 255, 240);
        }
    }

    // Charge fill bar
    if (percent >= 0) {
        int maxW  = 19;
        int fillW = std::clamp(static_cast<int>(std::lround(maxW * (percent / 100.0))), 2, maxW);
        for (int y = 10; y <= 21; ++y) {
            for (int x = 5; x < 5 + maxW; ++x) {
                if (x < 5 + fillW) {
                    putPx(x, y, fillR, fillG, fillB, fillA);
                } else {
                    putPx(x, y, 255, 255, 255, 58);
                }
            }
        }
    }

    HBITMAP hMask = CreateBitmap(kSz, kSz, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon    = TRUE;
    ii.hbmColor = hColor;
    ii.hbmMask  = hMask;
    HICON hIcon = CreateIconIndirect(&ii);

    DeleteObject(hMask);
    DeleteObject(hColor);
    return hIcon;
}

void TrayWindow::AddOrUpdateTrayIcon(bool add) {
    if (!hwnd_) return;

    const bool connected = (latestStatus_.state == hp::ConnectionState::Connected);
    const int  pct       = latestStatus_.percent;
    const bool charging  = latestStatus_.charging;

    HICON newIcon = CreateDynamicBatteryIcon(pct, charging, connected);
    if (newIcon) {
        if (trayIcon_) DestroyIcon(trayIcon_);
        trayIcon_ = newIcon;
    }

    NOTIFYICONDATAW nid{};
    nid.cbSize           = sizeof(NOTIFYICONDATAW);
    nid.hWnd             = hwnd_;
    nid.uID              = 1;
    nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kMsgTrayIcon;
    nid.hIcon            = trayIcon_ ? trayIcon_ : LoadIconW(nullptr, IDI_APPLICATION);

    std::wstring tip;
    if (latestStatus_.state == hp::ConnectionState::Connected) {
        tip = L"HP Creator 2.4G: " + std::to_wstring(latestStatus_.percent) + L"%";
        if (latestStatus_.charging) tip += L" (充电中)";
        if (!latestStatus_.firmwareVersion.empty()) {
            tip += L" | FW " + Utf8ToWide(latestStatus_.firmwareVersion);
        }
    } else if (latestStatus_.state == hp::ConnectionState::Sleeping) {
        tip = L"HP Creator 2.4G: 鼠标休眠中";
        if (latestStatus_.percent >= 0) {
            tip += L" (" + std::to_wstring(latestStatus_.percent) + L"%)";
        }
    } else {
        tip = L"HP Creator 2.4G: 未检测到接收器";
    }
    tip += L"\n" + renderer_.GetGpuSummary();

    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);

    if (add || !trayAdded_) {
        if (Shell_NotifyIconW(NIM_ADD, &nid)) {
            trayAdded_ = true;
        }
    } else {
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
}

void TrayWindow::RemoveTrayIcon() {
    if (!trayAdded_ || !hwnd_) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(NOTIFYICONDATAW);
    nid.hWnd   = hwnd_;
    nid.uID    = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    trayAdded_ = false;
}

void TrayWindow::ShowContextMenu() {
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) return;

    std::wstring header;
    if (latestStatus_.state == hp::ConnectionState::Connected) {
        header = L"HP Creator · " + std::to_wstring(latestStatus_.percent) + L"%";
        if (latestStatus_.charging) header += L" ⚡";
        if (!latestStatus_.firmwareVersion.empty()) {
            header += L"  (FW " + Utf8ToWide(latestStatus_.firmwareVersion) + L")";
        }
    } else if (latestStatus_.state == hp::ConnectionState::Sleeping) {
        header = L"HP Creator · 鼠标休眠中";
    } else {
        header = L"HP Creator · 未连接接收器";
    }

    AppendMenuW(hMenu, MF_STRING | MF_GRAYED, 0, header.c_str());
    AppendMenuW(hMenu, MF_STRING | MF_GRAYED, 0, renderer_.GetGpuSummary().c_str());
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(hMenu, MF_STRING, IDM_REFRESH, L"立即刷新电量");
    AppendMenuW(hMenu, MF_STRING, IDM_TOGGLE_EXPAND, expanded_ ? L"收起详情卡片" : L"展开详情卡片");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(hMenu, MF_STRING | (cfg_.locked ? MF_CHECKED : 0), IDM_LOCK, L"锁定小窗位置");
    AppendMenuW(hMenu, MF_STRING | (cfg_.alwaysOnTop ? MF_CHECKED : 0), IDM_ALWAYS_ON_TOP, L"锁定最顶层（Always on Top）");
    AppendMenuW(hMenu, MF_STRING | (cfg_.clickThrough ? MF_CHECKED : 0), IDM_CLICK_THROUGH, L"开启鼠标穿透");
    AppendMenuW(hMenu, MF_STRING | (cfg_.hideInFullscreen ? MF_CHECKED : 0), IDM_HIDE_FULLSCREEN, L"全屏游戏自动隐藏");
    AppendMenuW(hMenu, MF_STRING, IDM_RESET_POS, L"重置位置到右下角");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    // Dual Liquid Glass Theme Submenu
    HMENU hThemeMenu = CreatePopupMenu();
    AppendMenuW(hThemeMenu, MF_STRING | (cfg_.theme == GlassTheme::Light ? MF_CHECKED : 0),
                IDM_THEME_LIGHT, L"浅色模式（Apple 纯透明液态玻璃）");
    AppendMenuW(hThemeMenu, MF_STRING | (cfg_.theme == GlassTheme::Dark ? MF_CHECKED : 0),
                IDM_THEME_DARK, L"深色模式（高通透暗调液态玻璃）");
    AppendMenuW(hMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(hThemeMenu), L"玻璃主题风格");

    // Ink Color Submenu (Auto GPU luminance + manual Black/White)
    HMENU hInkMenu = CreatePopupMenu();
    AppendMenuW(hInkMenu, MF_STRING | (cfg_.inkColor == InkColor::Auto ? MF_CHECKED : 0),
                IDM_INK_AUTO, L"自动（随背景切换 · 浅色默认）");
    AppendMenuW(hInkMenu, MF_STRING | (cfg_.inkColor == InkColor::Black ? MF_CHECKED : 0),
                IDM_INK_BLACK, L"黑色字体与图标");
    AppendMenuW(hInkMenu, MF_STRING | (cfg_.inkColor == InkColor::White ? MF_CHECKED : 0),
                IDM_INK_WHITE, L"白色字体与图标（深色默认）");
    AppendMenuW(hMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(hInkMenu), L"字体与图标颜色");

    // Render Mode Submenu
    HMENU hModeMenu = CreatePopupMenu();
    AppendMenuW(hModeMenu, MF_STRING | (cfg_.renderMode == RenderMode::LiquidGlass ? MF_CHECKED : 0),
                IDM_MODE_LIQUID, L"NVIDIA 液态玻璃（实时折射）");
    AppendMenuW(hModeMenu, MF_STRING | (cfg_.renderMode == RenderMode::MinimalFrost ? MF_CHECKED : 0),
                IDM_MODE_MINIMAL, L"极简模式（静态毛玻璃 · 省电）");
    AppendMenuW(hMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(hModeMenu), L"渲染模式");

    // Refraction Submenu
    HMENU hRefractMenu = CreatePopupMenu();
    AppendMenuW(hRefractMenu, MF_STRING | (ApproxEq(cfg_.refractionStrength, 0.6f) ? MF_CHECKED : 0),
                IDM_REFRACT_SUBTLE, L"柔和 (0.6x)");
    AppendMenuW(hRefractMenu, MF_STRING | (ApproxEq(cfg_.refractionStrength, 1.0f) ? MF_CHECKED : 0),
                IDM_REFRACT_BAL, L"均衡 (1.0x)");
    AppendMenuW(hRefractMenu, MF_STRING | (ApproxEq(cfg_.refractionStrength, 1.45f) ? MF_CHECKED : 0),
                IDM_REFRACT_VIVID, L"晶莹 (1.45x)");
    AppendMenuW(hMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(hRefractMenu), L"玻璃折射强度");

    // Blur Submenu
    HMENU hBlurMenu = CreatePopupMenu();
    AppendMenuW(hBlurMenu, MF_STRING | (ApproxEq(cfg_.blurStrength, 0.55f) ? MF_CHECKED : 0),
                IDM_BLUR_CRISP, L"通透 (0.55x)");
    AppendMenuW(hBlurMenu, MF_STRING | (ApproxEq(cfg_.blurStrength, 1.0f) ? MF_CHECKED : 0),
                IDM_BLUR_BAL, L"标准 (1.0x)");
    AppendMenuW(hBlurMenu, MF_STRING | (ApproxEq(cfg_.blurStrength, 1.55f) ? MF_CHECKED : 0),
                IDM_BLUR_FROSTED, L"磨砂 (1.55x)");
    AppendMenuW(hMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(hBlurMenu), L"背景模糊度");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(hMenu, MF_STRING | (IsAutoStartEnabled() ? MF_CHECKED : 0), IDM_AUTOSTART, L"开机自启动");
    if (enableDebugLog_) {
        AppendMenuW(hMenu, MF_STRING, IDM_OPEN_LOG, L"查看 HID 调试日志");
    }
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, IDM_EXIT, L"退出");

    POINT pt{};
    GetCursorPos(&pt);

    SetForegroundWindow(hwnd_);
    UINT cmd = static_cast<UINT>(TrackPopupMenu(
        hMenu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
        pt.x, pt.y, 0, hwnd_, nullptr));
    PostMessageW(hwnd_, WM_NULL, 0, 0);

    DestroyMenu(hMenu);
    if (cmd != 0) {
        HandleMenuCommand(cmd);
    }
}

void TrayWindow::HandleMenuCommand(UINT cmdId) {
    switch (cmdId) {
        case IDM_REFRESH:
            batteryMonitor_.RequestImmediateRefresh();
            renderer_.RequestRedraw();
            break;
        case IDM_TOGGLE_EXPAND:
            ToggleExpanded();
            break;
        case IDM_LOCK:
            cfg_.locked = !cfg_.locked;
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_ALWAYS_ON_TOP:
            cfg_.alwaysOnTop = !cfg_.alwaysOnTop;
            SaveConfig(cfg_);
            ApplyWindowStyles();
            break;
        case IDM_CLICK_THROUGH:
            cfg_.clickThrough = !cfg_.clickThrough;
            SaveConfig(cfg_);
            ApplyWindowStyles();
            break;
        case IDM_HIDE_FULLSCREEN:
            cfg_.hideInFullscreen = !cfg_.hideInFullscreen;
            SaveConfig(cfg_);
            if (!cfg_.hideInFullscreen && hiddenByFullscreen_) {
                hiddenByFullscreen_ = false;
                ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
                ReinforceTopmost();
                renderer_.SetVisible(true);
            }
            break;
        case IDM_RESET_POS:
            ApplyWindowPositionAndSize(true);
            break;
        case IDM_THEME_LIGHT:
            cfg_.theme    = GlassTheme::Light;
            cfg_.inkColor = InkColor::Auto; // Auto-link: Light pure-clear defaults to Auto GPU adaptive ink
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_THEME_DARK:
            cfg_.theme    = GlassTheme::Dark;
            cfg_.inkColor = InkColor::White; // Auto-link: Dark theme defaults to crisp White ink
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_INK_AUTO:
            cfg_.inkColor = InkColor::Auto;
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_INK_BLACK:
            cfg_.inkColor = InkColor::Black;
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_INK_WHITE:
            cfg_.inkColor = InkColor::White;
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_MODE_LIQUID:
            cfg_.renderMode = RenderMode::LiquidGlass;
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_MODE_MINIMAL:
            cfg_.renderMode = RenderMode::MinimalFrost;
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_REFRACT_SUBTLE:
            cfg_.refractionStrength = 0.6f;
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_REFRACT_BAL:
            cfg_.refractionStrength = 1.0f;
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_REFRACT_VIVID:
            cfg_.refractionStrength = 1.45f;
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_BLUR_CRISP:
            cfg_.blurStrength = 0.55f;
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_BLUR_BAL:
            cfg_.blurStrength = 1.0f;
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_BLUR_FROSTED:
            cfg_.blurStrength = 1.55f;
            SaveConfig(cfg_);
            renderer_.UpdateConfig(cfg_);
            break;
        case IDM_AUTOSTART:
            SetAutoStartEnabled(!IsAutoStartEnabled());
            break;
        case IDM_OPEN_LOG: {
            std::wstring logPath = GetDebugLogPath();
            ShellExecuteW(nullptr, L"open", logPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        case IDM_EXIT:
            PostQuitMessage(0);
            break;
        default:
            break;
    }
}

void TrayWindow::OnBatteryUpdated() {
    const bool prevCharging = IsChargingVisual();
    latestStatus_ = batteryMonitor_.GetStatus();
    renderer_.UpdateBattery(latestStatus_);
    if (IsChargingVisual() != prevCharging) {
        SyncChargingPillGeometry();
    }
    AddOrUpdateTrayIcon(false);
}

void TrayWindow::CheckFullscreenAutoHide() {
    if (!hwnd_) return;

    bool shouldHide = false;
    if (cfg_.hideInFullscreen && !dragging_) {
        QUERY_USER_NOTIFICATION_STATE quns{};
        if (SUCCEEDED(SHQueryUserNotificationState(&quns)) &&
            quns == QUNS_RUNNING_D3D_FULL_SCREEN) {
            shouldHide = true;
        } else {
            HWND fg = GetForegroundWindow();
            if (fg && fg != hwnd_ && IsWindowVisible(fg)) {
                wchar_t cls[64]{};
                GetClassNameW(fg, cls, 64);
                const bool isDesktopShell =
                    (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
                     wcscmp(cls, L"Shell_TrayWnd") == 0);
                if (!isDesktopShell) {
                    RECT fgRect{};
                    GetWindowRect(fg, &fgRect);
                    HMONITOR pillMon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
                    HMONITOR fgMon   = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
                    if (pillMon == fgMon) {
                        MONITORINFO mi{sizeof(MONITORINFO)};
                        if (GetMonitorInfoW(pillMon, &mi)) {
                            const bool coversAll =
                                fgRect.left <= mi.rcMonitor.left &&
                                fgRect.top <= mi.rcMonitor.top &&
                                fgRect.right >= mi.rcMonitor.right &&
                                fgRect.bottom >= mi.rcMonitor.bottom;
                            LONG style = GetWindowLongW(fg, GWL_STYLE);
                            const bool borderlessOrFull = !(style & WS_CAPTION);
                            if (coversAll && borderlessOrFull) {
                                shouldHide = true;
                            }
                        }
                    }
                }
            }
        }
    }

    if (shouldHide && !hiddenByFullscreen_) {
        hiddenByFullscreen_ = true;
        ShowWindow(hwnd_, SW_HIDE);
        renderer_.SetVisible(false);
    } else if (!shouldHide && hiddenByFullscreen_) {
        hiddenByFullscreen_ = false;
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        ReinforceTopmost();
        renderer_.SetVisible(true);
    }
}

LRESULT CALLBACK TrayWindow::WndProcStatic(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    TrayWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<TrayWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<TrayWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->WndProc(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT TrayWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (taskbarCreatedMsg_ != 0 && msg == taskbarCreatedMsg_) {
        trayAdded_ = false;
        AddOrUpdateTrayIcon(true);
        return 0;
    }

    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE; // Never steal focus from games or active windows

        case WM_NCHITTEST:
            return cfg_.clickThrough ? HTTRANSPARENT : HTCLIENT;

        case WM_LBUTTONDOWN:
            if (!cfg_.clickThrough) {
                mouseDown_             = true;
                dragging_              = false;
                hasDraggedDuringPress_ = false;
                GetCursorPos(&dragStartCursor_);
                RECT rc{};
                GetWindowRect(hwnd, &rc);
                dragStartWin_ = {rc.left, rc.top};
                lastMovedWin_ = dragStartWin_;
                SetCapture(hwnd);
            }
            return 0;

        case WM_MOUSEMOVE:
            if (mouseDown_) {
                if (!cfg_.locked) {
                    POINT cur{};
                    GetCursorPos(&cur);
                    const int dx = cur.x - dragStartCursor_.x;
                    const int dy = cur.y - dragStartCursor_.y;
                    if (!dragging_ && (std::abs(dx) >= kDragThresholdPx || std::abs(dy) >= kDragThresholdPx)) {
                        dragging_              = true;
                        hasDraggedDuringPress_ = true;
                    }
                    if (dragging_) {
                        const int newX = dragStartWin_.x + dx;
                        const int newY = dragStartWin_.y + dy;
                        if (newX != lastMovedWin_.x || newY != lastMovedWin_.y) {
                            lastMovedWin_ = {newX, newY};
                            SetWindowPos(hwnd, HWND_TOPMOST, newX, newY, 0, 0,
                                         SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
                            SyncCollapsedAnchorFromCurrentRect();
                            NotifyRendererGeometry(true);
                        }
                    }
                }
            } else if (expanded_ && expandProgress_ > 0.7f) {
                if (!trackingLeave_) {
                    TRACKMOUSEEVENT tme{sizeof(TRACKMOUSEEVENT), TME_LEAVE, hwnd, 0};
                    TrackMouseEvent(&tme);
                    trackingLeave_ = true;
                }
                RECT rc{};
                GetClientRect(hwnd, &rc);
                const float dipW = static_cast<float>(rc.right - rc.left) * 96.0f / static_cast<float>(dpi_);
                const float dipH = static_cast<float>(rc.bottom - rc.top) * 96.0f / static_cast<float>(dpi_);
                const float mx   = static_cast<float>(GET_X_LPARAM(lParam)) * 96.0f / static_cast<float>(dpi_);
                const float my   = static_cast<float>(GET_Y_LPARAM(lParam)) * 96.0f / static_cast<float>(dpi_);
                const D2D1_RECT_F btn = gfx::GetLockButtonRectDip(dipW, dipH);
                const bool overLock = (mx >= btn.left - 2.0f && mx <= btn.right + 2.0f &&
                                       my >= btn.top - 2.0f && my <= btn.bottom + 2.0f);
                renderer_.UpdateHoverState(overLock);
            }
            return 0;

        case WM_MOUSELEAVE:
            trackingLeave_ = false;
            renderer_.UpdateHoverState(false);
            return 0;

        case WM_LBUTTONUP: {
            if (mouseDown_) {
                // CRITICAL: Snapshot drag state BEFORE ReleaseCapture(), because ReleaseCapture()
                // synchronously dispatches WM_CAPTURECHANGED which clears dragging_!
                const bool didDrag = dragging_ || hasDraggedDuringPress_;
                mouseDown_             = false;
                dragging_              = false;
                hasDraggedDuringPress_ = false;

                if (GetCapture() == hwnd) ReleaseCapture();

                if (didDrag) {
                    // Strictly forbidden from toggling expand/collapse or firing button clicks after drag!
                    SyncCollapsedAnchorFromCurrentRect();
                    cfg_.posX = collapsedAnchor_.x;
                    cfg_.posY = collapsedAnchor_.y;
                    SaveConfig(cfg_);
                    NotifyRendererGeometry(false);
                    return 0;
                }

                // Pure stationary click (< 4px travel)
                RECT rc{};
                GetClientRect(hwnd, &rc);
                const float dipW = static_cast<float>(rc.right - rc.left) * 96.0f / static_cast<float>(dpi_);
                const float dipH = static_cast<float>(rc.bottom - rc.top) * 96.0f / static_cast<float>(dpi_);
                const float cx   = static_cast<float>(GET_X_LPARAM(lParam)) * 96.0f / static_cast<float>(dpi_);
                const float cy   = static_cast<float>(GET_Y_LPARAM(lParam)) * 96.0f / static_cast<float>(dpi_);

                bool handledLockClick = false;
                if (expanded_ && expandProgress_ > 0.7f) {
                    const D2D1_RECT_F btn = gfx::GetLockButtonRectDip(dipW, dipH);
                    if (cx >= btn.left - 2.5f && cx <= btn.right + 2.5f &&
                        cy >= btn.top - 2.5f && cy <= btn.bottom + 2.5f) {
                        cfg_.locked = !cfg_.locked;
                        SaveConfig(cfg_);
                        renderer_.UpdateConfig(cfg_);
                        handledLockClick = true;
                    }
                }
                if (!handledLockClick) {
                    ToggleExpanded();
                }
            }
            return 0;
        }

        case WM_CAPTURECHANGED:
            if (mouseDown_ || dragging_) {
                const bool wasDragging = dragging_ || hasDraggedDuringPress_;
                mouseDown_             = false;
                dragging_              = false;
                hasDraggedDuringPress_ = false;
                if (wasDragging) {
                    SyncCollapsedAnchorFromCurrentRect();
                    cfg_.posX = collapsedAnchor_.x;
                    cfg_.posY = collapsedAnchor_.y;
                    SaveConfig(cfg_);
                    NotifyRendererGeometry(false);
                }
            }
            return 0;

        case WM_RBUTTONUP:
            ShowContextMenu();
            return 0;

        case WM_DPICHANGED: {
            dpi_ = HIWORD(wParam);
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            collapsedAnchor_ = {suggested->left, suggested->top};
            ApplyCurrentExpandedGeometry(dragging_);
            return 0;
        }

        case WM_DISPLAYCHANGE:
            ApplyWindowPositionAndSize(false);
            renderer_.NotifyDisplayChange();
            return 0;

        case WM_DEVICECHANGE:
            if (wParam == DBT_DEVICEREMOVECOMPLETE) {
                // Immediate disconnect refresh + 300ms debounce in case of rapid replug
                batteryMonitor_.NotifyDeviceChange();
                SetTimer(hwnd, kTimerDevDebounce, 300, nullptr);
            } else if (wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVNODES_CHANGED) {
                // 300ms debounce so all HID collections (MI_01&Col01) finish Windows PnP init,
                // then immediately SetEvent to wake HID thread (<1s reconnect!)
                SetTimer(hwnd, kTimerDevDebounce, 300, nullptr);
            }
            return TRUE;

        case WM_POWERBROADCAST:
            if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                batteryMonitor_.RequestImmediateRefresh();
                renderer_.RequestRedraw();
            }
            return TRUE;

        case WM_TIMER:
            if (wParam == kTimerFullscreen) {
                CheckFullscreenAutoHide();
            } else if (wParam == kTimerExpandAnim) {
                StepExpandAnimation();
            } else if (wParam == kTimerDevDebounce) {
                KillTimer(hwnd, kTimerDevDebounce);
                batteryMonitor_.NotifyDeviceChange();
            } else if (wParam == kTimerTopmostCheck) {
                KillTimer(hwnd, kTimerTopmostCheck);
                if (cfg_.hideInFullscreen) {
                    CheckFullscreenAutoHide();
                }
                ReinforceTopmost(/*force=*/false);
            }
            return 0;

        case kMsgBatteryUpdate:
            OnBatteryUpdated();
            return 0;

        case kMsgTrayIcon:
            if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) {
                ShowContextMenu();
            } else if (LOWORD(lParam) == WM_LBUTTONDBLCLK) {
                batteryMonitor_.RequestImmediateRefresh();
            }
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace app
