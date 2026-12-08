#pragma once

#include <string>

namespace app {

enum class RenderMode : int {
    LiquidGlass  = 0, // NVIDIA / D3D11 real-time convex refraction + dispersion + Kawase blur
    MinimalFrost = 1  // Power-saving static frosted capsule (zero capture)
};

enum class GlassTheme : int {
    Dark  = 0, // Ultra-translucent smoked obsidian glass
    Light = 1  // Apple-style 100% pure clear liquid glass (zero gray/white tint)
};

enum class InkColor : int {
    White = 0, // Crisp pure white text & battery icon (default for Dark theme)
    Black = 1, // Crisp Apple charcoal-black text & battery icon
    Auto  = 2  // Auto GPU luminance-adaptive black/white ink (default for Light theme)
};

struct Config {
    int        posX               = -1;    // -1 = auto position bottom-right of primary work area
    int        posY               = -1;
    int        width              = 88;    // Collapsed DIPs (< 100px pill)
    int        height             = 26;    // Collapsed DIPs
    bool       locked             = false;
    bool       alwaysOnTop        = true;  // Enhanced Always-on-Top via EVENT_SYSTEM_FOREGROUND hook
    bool       clickThrough       = false;
    RenderMode renderMode         = RenderMode::LiquidGlass;
    GlassTheme theme              = GlassTheme::Light; // Default Apple pure-clear Liquid Glass
    InkColor   inkColor           = InkColor::Auto;    // Light -> Auto default, Dark -> White default
    float      refractionStrength = 1.0f;  // 0.6 (Subtle), 1.0 (Balanced), 1.45 (Vivid)
    float      blurStrength       = 1.0f;  // 0.55 (Crisp), 1.0 (Balanced), 1.55 (Frosted)
    int        pollIntervalSec    = 45;
    bool       hideInFullscreen   = true;
    bool       demoMode           = false;
    int        demoPercent        = 86;
};

std::wstring GetExeDirectory();
std::wstring GetConfigIniPath();
std::wstring GetDebugLogPath();

Config LoadConfig();
void   SaveConfig(const Config& cfg);

bool IsAutoStartEnabled();
bool SetAutoStartEnabled(bool enable);

} // namespace app
