#pragma once

#include "config.h"
#include "glass_renderer.h"
#include "hp_hid.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>

#include <string>

namespace app {

class TrayWindow {
public:
    TrayWindow();
    ~TrayWindow();

    TrayWindow(const TrayWindow&) = delete;
    TrayWindow& operator=(const TrayWindow&) = delete;

    bool Initialize(HINSTANCE hInst, bool enableDebugLog = false);
    int  RunMessageLoop();
    void Shutdown();

private:
    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static void CALLBACK    WinEventProcStatic(HWINEVENTHOOK hWinEventHook, DWORD event,
                                               HWND hwnd, LONG idObject, LONG idChild,
                                               DWORD idEventThread, DWORD dwmsEventTime);
    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void ComputeDefaultPosition(int& outX, int& outY) const;
    void ApplyWindowStyles();
    void UpdateAlwaysOnTopHook();
    void UnhookAlwaysOnTop();
    bool NeedsTopmostReinforce() const;
    void ReinforceTopmost(bool force = false);
    void ApplyWindowPositionAndSize(bool resetToDefault = false);
    void ApplyCurrentExpandedGeometry(bool dragging);
    void NotifyRendererGeometry(bool dragging);

    void ToggleExpanded();
    void StepExpandAnimation();
    void SyncCollapsedAnchorFromCurrentRect();
    void SyncChargingPillGeometry();
    bool IsChargingVisual() const;
    int  EffectiveCollapsedWidthDip() const;

    void AddOrUpdateTrayIcon(bool add);
    void RemoveTrayIcon();
    HICON CreateDynamicBatteryIcon(int percent, bool charging, bool connected) const;
    void ShowContextMenu();
    void HandleMenuCommand(UINT cmdId);

    void OnBatteryUpdated();
    void CheckFullscreenAutoHide();

    HINSTANCE     hInst_             = nullptr;
    HWND          hwnd_              = nullptr;
    HDEVNOTIFY    devNotify_         = nullptr;
    HWINEVENTHOOK fgEventHook_       = nullptr;
    UINT          taskbarCreatedMsg_ = 0;

    Config     cfg_{};
    UINT       dpi_               = 96;
    bool       enableDebugLog_    = false;

    // Click vs Drag state (4px movement threshold, monotonic latch survives ReleaseCapture)
    bool       mouseDown_             = false;
    bool       dragging_              = false;
    bool       hasDraggedDuringPress_ = false;
    bool       trackingLeave_         = false;
    POINT      dragStartCursor_{};
    POINT      dragStartWin_{};
    POINT      lastMovedWin_{};

    // Click-to-expand capsule state (~64 DIP height)
    bool       expanded_          = false;
    float      expandProgress_    = 0.0f;
    float      animFrom_          = 0.0f;
    float      animTo_            = 0.0f;
    ULONGLONG  animStartTick_     = 0;
    bool       animActive_        = false;
    bool       growLeft_          = true;
    bool       growUp_            = true;
    POINT      collapsedAnchor_{}; // Physical screen top-left of collapsed pill

    // Fullscreen auto-hide state
    bool       hiddenByFullscreen_ = false;

    // Tray icon handle
    HICON      trayIcon_          = nullptr;
    bool       trayAdded_         = false;

    hp::BatteryMonitor       batteryMonitor_;
    hp::BatteryStatus        latestStatus_{};
    gfx::LiquidGlassRenderer renderer_;
};

} // namespace app
