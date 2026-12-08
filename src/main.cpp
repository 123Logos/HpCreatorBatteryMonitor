#include "config.h"
#include "hp_hid.h"
#include "tray_window.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cwchar>

// Explicitly request NVIDIA Optimus / AMD Switchable High-Performance Discrete GPU
extern "C" {
    __declspec(dllexport) DWORD NvOptimusEnablement                  = 0x00000001;
    __declspec(dllexport) int   AmdPowerXpressRequestHighPerformance = 1;
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR lpCmdLine, int) {
    // Support CLI diagnostic mode: HpMouseBatteryGlass.exe --dump-hid
    if (lpCmdLine && std::wcsstr(lpCmdLine, L"--dump-hid") != nullptr) {
        hp::DumpFullHidSnapshot(app::GetDebugLogPath());
        return 0;
    }

    // Prevent duplicate background instances
    HANDLE singleMutex = CreateMutexW(nullptr, TRUE, L"Local\\HpCreatorMouseLiquidGlassSingleInstance");
    if (singleMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(singleMutex);
        return 0;
    }

    // Per-Monitor DPI Awareness v2 for razor-sharp rendering across mixed-DPI displays
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Optional CLI diagnostic logging flag: --debug-hid (default OFF = zero disk I/O)
    const bool debugHid = (lpCmdLine && std::wcsstr(lpCmdLine, L"--debug-hid") != nullptr);

    app::TrayWindow appWindow;
    int exitCode = 1;
    if (appWindow.Initialize(hInstance, debugHid)) {
        exitCode = appWindow.RunMessageLoop();
        appWindow.Shutdown();
    }

    if (singleMutex) {
        ReleaseMutex(singleMutex);
        CloseHandle(singleMutex);
    }
    return exitCode;
}
