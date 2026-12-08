#include "config.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>

namespace app {

namespace {

constexpr wchar_t kSection[]      = L"Settings";
constexpr wchar_t kRunRegPath[]   = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"HpMouseLiquidGlass";

float ReadIniFloat(const wchar_t* section, const wchar_t* key, float defVal, const wchar_t* path) {
    wchar_t buf[64]{};
    wchar_t defStr[64]{};
    std::swprintf(defStr, 64, L"%.3f", defVal);
    GetPrivateProfileStringW(section, key, defStr, buf, 64, path);
    try {
        return std::stof(buf);
    } catch (...) {
        return defVal;
    }
}

void WriteIniInt(const wchar_t* section, const wchar_t* key, int val, const wchar_t* path) {
    wchar_t buf[32]{};
    std::swprintf(buf, 32, L"%d", val);
    WritePrivateProfileStringW(section, key, buf, path);
}

void WriteIniFloat(const wchar_t* section, const wchar_t* key, float val, const wchar_t* path) {
    wchar_t buf[32]{};
    std::swprintf(buf, 32, L"%.2f", val);
    WritePrivateProfileStringW(section, key, buf, path);
}

} // namespace

std::wstring GetExeDirectory() {
    wchar_t exePath[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0) return L".";
    std::filesystem::path p(exePath);
    return p.parent_path().wstring();
}

std::wstring GetConfigIniPath() {
    return (std::filesystem::path(GetExeDirectory()) / L"config.ini").wstring();
}

std::wstring GetDebugLogPath() {
    return (std::filesystem::path(GetExeDirectory()) / L"hid_debug.log").wstring();
}

Config LoadConfig() {
    Config cfg{};
    const std::wstring path = GetConfigIniPath();

    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        SaveConfig(cfg);
        return cfg;
    }

    cfg.posX               = static_cast<int>(GetPrivateProfileIntW(kSection, L"PosX", cfg.posX, path.c_str()));
    cfg.posY               = static_cast<int>(GetPrivateProfileIntW(kSection, L"PosY", cfg.posY, path.c_str()));
    cfg.width              = std::clamp(static_cast<int>(GetPrivateProfileIntW(kSection, L"Width", cfg.width, path.c_str())), 68, 98);
    cfg.height             = std::clamp(static_cast<int>(GetPrivateProfileIntW(kSection, L"Height", cfg.height, path.c_str())), 22, 34);
    cfg.locked             = GetPrivateProfileIntW(kSection, L"Locked", 0, path.c_str()) != 0;
    cfg.alwaysOnTop        = GetPrivateProfileIntW(kSection, L"AlwaysOnTop", 1, path.c_str()) != 0;
    cfg.clickThrough       = GetPrivateProfileIntW(kSection, L"ClickThrough", 0, path.c_str()) != 0;
    int mode               = static_cast<int>(GetPrivateProfileIntW(kSection, L"RenderMode", 0, path.c_str()));
    cfg.renderMode         = (mode == 1) ? RenderMode::MinimalFrost : RenderMode::LiquidGlass;
    int themeVal           = static_cast<int>(GetPrivateProfileIntW(kSection, L"Theme", static_cast<int>(cfg.theme), path.c_str()));
    cfg.theme              = (themeVal == 0) ? GlassTheme::Dark : GlassTheme::Light;
    // Smart default if InkColor not yet present in an older config.ini: Light->Auto, Dark->White
    const int defInk       = (cfg.theme == GlassTheme::Light) ? static_cast<int>(InkColor::Auto) : static_cast<int>(InkColor::White);
    int inkVal             = static_cast<int>(GetPrivateProfileIntW(kSection, L"InkColor", defInk, path.c_str()));
    if (inkVal == 0) {
        cfg.inkColor = InkColor::White;
    } else if (inkVal == 1) {
        cfg.inkColor = InkColor::Black;
    } else {
        cfg.inkColor = InkColor::Auto;
    }
    cfg.refractionStrength = std::clamp(ReadIniFloat(kSection, L"RefractionStrength", cfg.refractionStrength, path.c_str()), 0.2f, 2.0f);
    cfg.blurStrength       = std::clamp(ReadIniFloat(kSection, L"BlurStrength", cfg.blurStrength, path.c_str()), 0.2f, 2.0f);
    cfg.pollIntervalSec    = std::clamp(static_cast<int>(GetPrivateProfileIntW(kSection, L"PollIntervalSec", cfg.pollIntervalSec, path.c_str())), 15, 300);
    cfg.hideInFullscreen   = GetPrivateProfileIntW(kSection, L"HideInFullscreen", 1, path.c_str()) != 0;
    cfg.demoMode           = GetPrivateProfileIntW(kSection, L"DemoMode", 0, path.c_str()) != 0;
    cfg.demoPercent        = std::clamp(static_cast<int>(GetPrivateProfileIntW(kSection, L"DemoPercent", cfg.demoPercent, path.c_str())), 1, 100);
    return cfg;
}

void SaveConfig(const Config& cfg) {
    const std::wstring path = GetConfigIniPath();
    WriteIniInt(kSection, L"PosX", cfg.posX, path.c_str());
    WriteIniInt(kSection, L"PosY", cfg.posY, path.c_str());
    WriteIniInt(kSection, L"Width", cfg.width, path.c_str());
    WriteIniInt(kSection, L"Height", cfg.height, path.c_str());
    WriteIniInt(kSection, L"Locked", cfg.locked ? 1 : 0, path.c_str());
    WriteIniInt(kSection, L"AlwaysOnTop", cfg.alwaysOnTop ? 1 : 0, path.c_str());
    WriteIniInt(kSection, L"ClickThrough", cfg.clickThrough ? 1 : 0, path.c_str());
    WriteIniInt(kSection, L"RenderMode", static_cast<int>(cfg.renderMode), path.c_str());
    WriteIniInt(kSection, L"Theme", static_cast<int>(cfg.theme), path.c_str());
    WriteIniInt(kSection, L"InkColor", static_cast<int>(cfg.inkColor), path.c_str());
    WriteIniFloat(kSection, L"RefractionStrength", cfg.refractionStrength, path.c_str());
    WriteIniFloat(kSection, L"BlurStrength", cfg.blurStrength, path.c_str());
    WriteIniInt(kSection, L"PollIntervalSec", cfg.pollIntervalSec, path.c_str());
    WriteIniInt(kSection, L"HideInFullscreen", cfg.hideInFullscreen ? 1 : 0, path.c_str());
    WriteIniInt(kSection, L"DemoMode", cfg.demoMode ? 1 : 0, path.c_str());
    WriteIniInt(kSection, L"DemoPercent", cfg.demoPercent, path.c_str());
}

bool IsAutoStartEnabled() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegPath, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD size = 0;
    bool exists = (RegQueryValueExW(hKey, kRunValueName, nullptr, &type, nullptr, &size) == ERROR_SUCCESS) &&
                  (type == REG_SZ || type == REG_EXPAND_SZ) && size > 2;
    RegCloseKey(hKey);
    return exists;
}

bool SetAutoStartEnabled(bool enable) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegPath, 0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    bool ok = false;
    if (enable) {
        wchar_t exePath[MAX_PATH]{};
        DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        if (len > 0) {
            std::wstring quoted = L"\"" + std::wstring(exePath) + L"\"";
            const DWORD bytes = static_cast<DWORD>((quoted.size() + 1) * sizeof(wchar_t));
            ok = (RegSetValueExW(hKey, kRunValueName, 0, REG_SZ,
                                 reinterpret_cast<const BYTE*>(quoted.c_str()), bytes) == ERROR_SUCCESS);
        }
    } else {
        LONG rc = RegDeleteValueW(hKey, kRunValueName);
        ok = (rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND);
    }
    RegCloseKey(hKey);
    return ok;
}

} // namespace app
