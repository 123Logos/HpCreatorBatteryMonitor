#include "glass_renderer.h"

#include <avrt.h>
#include <dwmapi.h>

#include "vs_fullscreen.h"
#include "ps_kawase_down.h"
#include "ps_kawase_up.h"
#include "ps_liquid_glass.h"
#include "ps_minimal_frost.h"
#include "ps_avg_luma.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace gfx {

namespace {

struct alignas(16) BlurConstants {
    float texelSizeX;
    float texelSizeY;
    float blurOffset;
    float pad0;
};

struct alignas(16) GlassConstants {
    float windowW;
    float windowH;
    float captureW;
    float captureH;
    float captureOffX;
    float captureOffY;
    float dpiScale;
    float refractStr;
    float blurMix;
    float hasBackdrop;
    float themeMode;
    float cornerDip;
    float expandProg;
    float hasUiOverlay;
    float pad0;
    float pad1;
};

bool RectsIntersect(const RECT& a, const RECT& b) {
    return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
}

bool RectsEqual(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

std::wstring Utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

} // namespace

LiquidGlassRenderer::LiquidGlassRenderer() {
    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

LiquidGlassRenderer::~LiquidGlassRenderer() {
    Shutdown();
    if (wakeEvent_) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
}

bool LiquidGlassRenderer::Initialize(HWND hwnd, const app::Config& initialCfg, UINT initialDpi) {
    hwnd_ = hwnd;
    RECT initRc{};
    GetWindowRect(hwnd_, &initRc);
    liveLeft_.store(initRc.left, std::memory_order_relaxed);
    liveTop_.store(initRc.top, std::memory_order_relaxed);
    liveRight_.store(initRc.right, std::memory_order_relaxed);
    liveBottom_.store(initRc.bottom, std::memory_order_relaxed);
    liveDragging_.store(false, std::memory_order_relaxed);
    geomSeq_.store(1, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        state_.cfg            = initialCfg;
        state_.dpi            = initialDpi ? initialDpi : 96;
        state_.visible        = true;
        state_.expandProgress = 0.0f;
        state_.dirtyUiContent = true;
        state_.dirtyGeom      = true;
        state_.dirtyConfig    = true;
        state_.windowRect     = initRc;
    }

    if (!CreateRenderDevice()) return false;
    if (!CreateShaders()) return false;

    RECT rc{};
    GetWindowRect(hwnd_, &rc);
    const UINT w = static_cast<UINT>(std::max<LONG>(16, rc.right - rc.left));
    const UINT h = static_cast<UINT>(std::max<LONG>(16, rc.bottom - rc.top));
    if (!CreateSwapChainAndDComp(w, h, initialDpi ? initialDpi : 96)) return false;

    running_.store(true);
    worker_ = std::thread(&LiquidGlassRenderer::WorkerLoop, this);
    return true;
}

void LiquidGlassRenderer::Shutdown() {
    if (running_.exchange(false)) {
        if (wakeEvent_) SetEvent(wakeEvent_);
        if (worker_.joinable()) worker_.join();
    }
    ReleaseDuplication();
    ReleaseReusableDib();

    if (frameLatencyWaitable_) {
        CloseHandle(frameLatencyWaitable_);
        frameLatencyWaitable_ = nullptr;
    }

    brushChargingGreen_.Reset();
    brushCutout_.Reset();
    brushSoft_.Reset();
    brushHalo_.Reset();
    brushPrimary_.Reset();
    d2dUiBitmap_.Reset();
    uiOverlaySrv_.Reset();
    uiOverlayTex_.Reset();
    d2dCtx_.Reset();
    d2dDevice_.Reset();
    d2dFactory_.Reset();
    textFormatBadge_.Reset();
    textFormatDetailSub_.Reset();
    textFormatDetailTitle_.Reset();
    textFormatChargingPill_.Reset();
    textFormatBold_.Reset();
    textFormatSemiBold_.Reset();
    dwriteFactory_.Reset();
    dcompVisual_.Reset();
    dcompTarget_.Reset();
    dcompDevice_.Reset();
    backBufferRtv_.Reset();
    swapChain2_.Reset();
    swapChain_.Reset();
    bgSrv_.Reset();
    bgTex_.Reset();
    blurHalfSrv_.Reset();
    blurHalfRtv_.Reset();
    blurHalfTex_.Reset();
    blurFullSrv_.Reset();
    blurFullRtv_.Reset();
    blurFullTex_.Reset();
    lumaStagingTex_[0].Reset();
    lumaStagingTex_[1].Reset();
    lumaPendingIdx_ = -1;
    lumaRtv_.Reset();
    lumaRtTex_.Reset();
    cbGlass_.Reset();
    cbBlur_.Reset();
    linearClampSampler_.Reset();
    psAvgLuma_.Reset();
    psMinimalFrost_.Reset();
    psLiquidGlass_.Reset();
    psKawaseUp_.Reset();
    psKawaseDown_.Reset();
    vsFullscreen_.Reset();
    renderCtx_.Reset();
    renderDevice_.Reset();
    dxgiFactory_.Reset();
}

void LiquidGlassRenderer::UpdateConfig(const app::Config& cfg) {
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        const bool uiChanged =
            (state_.cfg.theme != cfg.theme) ||
            (state_.cfg.inkColor != cfg.inkColor) ||
            (state_.cfg.locked != cfg.locked);
        if (state_.cfg.inkColor != cfg.inkColor && cfg.inkColor == app::InkColor::Auto) {
            resetAutoInkFlag_ = true;
        }
        state_.cfg         = cfg;
        state_.dirtyConfig = true;
        if (uiChanged) state_.dirtyUiContent = true;
    }
    if (wakeEvent_) SetEvent(wakeEvent_);
}

void LiquidGlassRenderer::UpdateBattery(const hp::BatteryStatus& status) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (state_.battery.state != status.state ||
            state_.battery.percent != status.percent ||
            state_.battery.charging != status.charging ||
            state_.battery.chargeState != status.chargeState ||
            state_.battery.lastSyncClock != status.lastSyncClock ||
            state_.battery.pid != status.pid) {
            state_.dirtyUiContent = true;
            changed               = true;
        }
        state_.battery = status;
    }
    if (changed && wakeEvent_) SetEvent(wakeEvent_);
}

RECT LiquidGlassRenderer::ReadLiveWindowRect() const {
    RECT rc{};
    rc.left   = liveLeft_.load(std::memory_order_acquire);
    rc.top    = liveTop_.load(std::memory_order_acquire);
    rc.right  = liveRight_.load(std::memory_order_acquire);
    rc.bottom = liveBottom_.load(std::memory_order_acquire);
    return rc;
}

void LiquidGlassRenderer::UpdateWindowGeometry(const RECT& screenRect, UINT dpi,
                                               bool isDragging, float expandProgress) {
    const LONG  oldW = liveRight_.load(std::memory_order_relaxed) - liveLeft_.load(std::memory_order_relaxed);
    const LONG  oldH = liveBottom_.load(std::memory_order_relaxed) - liveTop_.load(std::memory_order_relaxed);
    const LONG  newW = screenRect.right - screenRect.left;
    const LONG  newH = screenRect.bottom - screenRect.top;
    const bool  wasDragging = liveDragging_.load(std::memory_order_relaxed);

    // Lock-free atomic coordinate publish: UI thread WM_MOUSEMOVE NEVER stalls on stateMutex_!
    liveLeft_.store(screenRect.left, std::memory_order_relaxed);
    liveTop_.store(screenRect.top, std::memory_order_relaxed);
    liveRight_.store(screenRect.right, std::memory_order_relaxed);
    liveBottom_.store(screenRect.bottom, std::memory_order_relaxed);
    liveDragging_.store(isDragging, std::memory_order_relaxed);
    geomSeq_.fetch_add(1, std::memory_order_release);

    // Pure translation drag (same size, already dragging) -> zero mutex lock, instant wake!
    if (isDragging && wasDragging && oldW == newW && oldH == newH) {
        if (wakeEvent_) SetEvent(wakeEvent_);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        const LONG  sOldW  = state_.windowRect.right - state_.windowRect.left;
        const LONG  sOldH  = state_.windowRect.bottom - state_.windowRect.top;
        const UINT  newDpi = dpi ? dpi : state_.dpi;
        const float newExp = std::clamp(expandProgress, 0.0f, 1.0f);

        // CRITICAL CPU OPTIMIZATION: During pure translation drag (same size, same DPI, same expandProgress),
        // DO NOT mark dirtyUiContent! D2D UI stays cached on NVIDIA VRAM -> 0 CPU D2D redraws!
        if (sOldW != newW || sOldH != newH || state_.dpi != newDpi ||
            std::fabs(state_.expandProgress - newExp) > 1e-4f) {
            state_.dirtyUiContent = true;
        }

        state_.windowRect     = screenRect;
        state_.dpi            = newDpi;
        state_.isDragging     = isDragging;
        state_.expandProgress = newExp;
        state_.dirtyGeom      = true;
    }
    if (wakeEvent_) SetEvent(wakeEvent_);
}

void LiquidGlassRenderer::UpdateHoverState(bool lockHovered) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (state_.lockHovered != lockHovered) {
            state_.lockHovered    = lockHovered;
            state_.dirtyUiContent = true;
            changed               = true;
        }
    }
    if (changed && wakeEvent_) SetEvent(wakeEvent_);
}

void LiquidGlassRenderer::SetVisible(bool visible) {
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (state_.visible == visible) return;
        state_.visible     = visible;
        state_.dirtyConfig = true;
    }
    if (wakeEvent_) SetEvent(wakeEvent_);
}

void LiquidGlassRenderer::RequestRedraw() {
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        state_.dirtyUiContent = true;
        state_.dirtyConfig    = true;
    }
    if (wakeEvent_) SetEvent(wakeEvent_);
}

void LiquidGlassRenderer::NotifyDisplayChange() {
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        state_.displayChanged = true;
        state_.dirtyGeom      = true;
    }
    if (wakeEvent_) SetEvent(wakeEvent_);
}

std::wstring LiquidGlassRenderer::GetGpuSummary() const {
    std::lock_guard<std::mutex> lock(infoMutex_);
    std::wstring s = renderAdapterName_.empty() ? L"D3D11 GPU" : renderAdapterName_;
    if (usingRegionalDiffFallback_) {
        s += L" (Live Diff)";
    } else if (!captureAdapterName_.empty()) {
        if (zeroCopyDda_) {
            s += L" (Zero-Copy DDA)";
        } else {
            s += L" (Hybrid DDA)";
        }
    }
    return s;
}

bool LiquidGlassRenderer::CreateRenderDevice() {
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&dxgiFactory_));
    if (FAILED(hr)) return false;

    ComPtr<IDXGIAdapter1> chosenAdapter;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> cand;
        if (FAILED(dxgiFactory_->EnumAdapterByGpuPreference(
                i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&cand)))) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        cand->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        chosenAdapter = cand;
        {
            std::lock_guard<std::mutex> lock(infoMutex_);
            renderAdapterName_ = desc.Description;
            renderAdapterLuid_ = desc.AdapterLuid;
        }
        break;
    }

    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL actualLevel{};

    hr = D3D11CreateDevice(
        chosenAdapter.Get(),
        chosenAdapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        flags,
        levels,
        static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION,
        &renderDevice_,
        &actualLevel,
        &renderCtx_);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
            &renderDevice_, &actualLevel, &renderCtx_);
        if (FAILED(hr)) return false;
    }

    ComPtr<IDXGIDevice1> dxgiDev1;
    if (SUCCEEDED(renderDevice_.As(&dxgiDev1))) {
        dxgiDev1->SetMaximumFrameLatency(1);
    }

    ComPtr<IDXGIDevice> dxgiDev;
    if (FAILED(renderDevice_.As(&dxgiDev))) return false;

    D2D1_FACTORY_OPTIONS d2dOpts{};
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1),
                                 &d2dOpts, reinterpret_cast<void**>(d2dFactory_.GetAddressOf())))) {
        return false;
    }
    if (FAILED(d2dFactory_->CreateDevice(dxgiDev.Get(), &d2dDevice_))) return false;
    if (FAILED(d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dCtx_))) return false;
    d2dCtx_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    d2dCtx_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    d2dCtx_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), &brushPrimary_);
    d2dCtx_->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.42f), &brushHalo_);
    d2dCtx_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f), &brushSoft_);
    d2dCtx_->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.08f, 0.12f, 0.88f), &brushCutout_);
    d2dCtx_->CreateSolidColorBrush(D2D1::ColorF(0.188f, 0.820f, 0.345f, 0.96f), &brushChargingGreen_);

    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf())))) {
        return false;
    }

    auto makeFont = [&](DWRITE_FONT_WEIGHT weight, float size, DWRITE_TEXT_ALIGNMENT align,
                        ComPtr<IDWriteTextFormat>& outFmt) -> bool {
        HRESULT fhr = dwriteFactory_->CreateTextFormat(
            L"Segoe UI Variable Small", nullptr, weight,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &outFmt);
        if (FAILED(fhr)) {
            fhr = dwriteFactory_->CreateTextFormat(
                L"Segoe UI", nullptr, weight,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &outFmt);
        }
        if (FAILED(fhr)) return false;
        outFmt->SetTextAlignment(align);
        outFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        outFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        return true;
    };

    if (!makeFont(DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.5f, DWRITE_TEXT_ALIGNMENT_CENTER, textFormatSemiBold_))
        return false;
    if (!makeFont(DWRITE_FONT_WEIGHT_BOLD, 12.8f, DWRITE_TEXT_ALIGNMENT_CENTER, textFormatBold_))
        return false;
    if (!makeFont(DWRITE_FONT_WEIGHT_SEMI_BOLD, 10.6f, DWRITE_TEXT_ALIGNMENT_CENTER, textFormatChargingPill_))
        return false;
    if (!makeFont(DWRITE_FONT_WEIGHT_SEMI_BOLD, 10.5f, DWRITE_TEXT_ALIGNMENT_LEADING, textFormatDetailTitle_))
        return false;
    if (!makeFont(DWRITE_FONT_WEIGHT_REGULAR, 9.2f, DWRITE_TEXT_ALIGNMENT_LEADING, textFormatDetailSub_))
        return false;
    if (!makeFont(DWRITE_FONT_WEIGHT_SEMI_BOLD, 9.0f, DWRITE_TEXT_ALIGNMENT_TRAILING, textFormatBadge_))
        return false;

    return true;
}

bool LiquidGlassRenderer::CreateShaders() {
    if (FAILED(renderDevice_->CreateVertexShader(g_VS_Fullscreen, sizeof(g_VS_Fullscreen), nullptr, &vsFullscreen_)))
        return false;
    if (FAILED(renderDevice_->CreatePixelShader(g_PS_KawaseDown, sizeof(g_PS_KawaseDown), nullptr, &psKawaseDown_)))
        return false;
    if (FAILED(renderDevice_->CreatePixelShader(g_PS_KawaseUp, sizeof(g_PS_KawaseUp), nullptr, &psKawaseUp_)))
        return false;
    if (FAILED(renderDevice_->CreatePixelShader(g_PS_LiquidGlass, sizeof(g_PS_LiquidGlass), nullptr, &psLiquidGlass_)))
        return false;
    if (FAILED(renderDevice_->CreatePixelShader(g_PS_MinimalFrost, sizeof(g_PS_MinimalFrost), nullptr, &psMinimalFrost_)))
        return false;
    if (FAILED(renderDevice_->CreatePixelShader(g_PS_AvgBackdrop1x1, sizeof(g_PS_AvgBackdrop1x1), nullptr, &psAvgLuma_)))
        return false;

    D3D11_SAMPLER_DESC samp{};
    samp.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU       = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressV       = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressW       = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samp.MaxLOD         = D3D11_FLOAT32_MAX;
    if (FAILED(renderDevice_->CreateSamplerState(&samp, &linearClampSampler_))) return false;

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.Usage     = D3D11_USAGE_DEFAULT;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.ByteWidth = sizeof(BlurConstants);
    if (FAILED(renderDevice_->CreateBuffer(&cbDesc, nullptr, &cbBlur_))) return false;

    cbDesc.ByteWidth = sizeof(GlassConstants);
    if (FAILED(renderDevice_->CreateBuffer(&cbDesc, nullptr, &cbGlass_))) return false;

    return EnsureLumaTargets();
}

bool LiquidGlassRenderer::EnsureLumaTargets() {
    if (lumaRtTex_ && lumaRtv_ && lumaStagingTex_[0] && lumaStagingTex_[1]) return true;

    D3D11_TEXTURE2D_DESC rtDesc{};
    rtDesc.Width      = 1;
    rtDesc.Height     = 1;
    rtDesc.MipLevels  = 1;
    rtDesc.ArraySize  = 1;
    rtDesc.Format     = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtDesc.SampleDesc = {1, 0};
    rtDesc.Usage      = D3D11_USAGE_DEFAULT;
    rtDesc.BindFlags  = D3D11_BIND_RENDER_TARGET;
    if (FAILED(renderDevice_->CreateTexture2D(&rtDesc, nullptr, &lumaRtTex_))) return false;
    if (FAILED(renderDevice_->CreateRenderTargetView(lumaRtTex_.Get(), nullptr, &lumaRtv_))) return false;

    D3D11_TEXTURE2D_DESC stDesc = rtDesc;
    stDesc.Usage                = D3D11_USAGE_STAGING;
    stDesc.BindFlags            = 0;
    stDesc.CPUAccessFlags       = D3D11_CPU_ACCESS_READ;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(renderDevice_->CreateTexture2D(&stDesc, nullptr, &lumaStagingTex_[i]))) return false;
    }
    lumaWriteIdx_   = 0;
    lumaPendingIdx_ = -1;
    return true;
}

bool LiquidGlassRenderer::ResolveEffectiveBlackInk(const SharedState& s) const {
    if (s.cfg.inkColor == app::InkColor::Black) return true;
    if (s.cfg.inkColor == app::InkColor::White) return false;
    // InkColor::Auto
    if (s.cfg.renderMode == app::RenderMode::MinimalFrost || !hasBackdrop_ || !autoInkInitialized_) {
        return (s.cfg.theme == app::GlassTheme::Light);
    }
    return autoInkIsBlack_;
}

bool LiquidGlassRenderer::TryHarvestGpuLumaSample(const SharedState& s) {
    if (lumaPendingIdx_ < 0 || lumaPendingIdx_ > 1 || !lumaStagingTex_[lumaPendingIdx_] || !renderCtx_) {
        return false;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = renderCtx_->Map(lumaStagingTex_[lumaPendingIdx_].Get(), 0, D3D11_MAP_READ,
                                 D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
        return false; // Strict non-blocking: never stall GPU or DWM!
    }
    if (FAILED(hr)) {
        lumaPendingIdx_ = -1;
        return false;
    }

    // Shader already averaged per-tap linear RGB (C_lin = C^2.2) across the center 65% text region
    const auto* px   = static_cast<const uint8_t*>(mapped.pData);
    const float linR = static_cast<float>(px[0]) / 255.0f;
    const float linG = static_cast<float>(px[1]) / 255.0f;
    const float linB = static_cast<float>(px[2]) / 255.0f;
    renderCtx_->Unmap(lumaStagingTex_[lumaPendingIdx_].Get(), 0);
    lumaPendingIdx_ = -1;

    // WCAG 2.1 linear relative luminance: L_lin = 0.2126 R_lin + 0.7152 G_lin + 0.0722 B_lin
    const float lLin = 0.2126f * linR + 0.7152f * linG + 0.0722f * linB;

    const bool prevEffective = ResolveEffectiveBlackInk(s);
    if (!autoInkInitialized_) {
        autoInkIsBlack_     = (lLin >= 0.179f); // WCAG equal-contrast midpoint (0.179)
        autoInkInitialized_ = true;
    } else if (lLin > 0.23f) {
        autoInkIsBlack_ = true;  // Bright backdrop -> crisp Black ink
    } else if (lLin < 0.14f) {
        autoInkIsBlack_ = false; // Dark / mid-gray backdrop -> crisp White ink
    }
    // In [0.14, 0.23] WCAG hysteresis deadband: hold previous ink to prevent boundary flicker!

    const bool newEffective = ResolveEffectiveBlackInk(s);
    if (newEffective != prevEffective) {
        uiCacheValid_ = false;
        return true;
    }
    return false;
}

bool LiquidGlassRenderer::CreateSwapChainAndDComp(UINT width, UINT height, UINT dpi) {
    width  = std::max<UINT>(16, width);
    height = std::max<UINT>(16, height);

    if (swapChain_ && swapW_ == width && swapH_ == height && swapDpi_ == dpi) {
        return true;
    }

    backBufferRtv_.Reset();
    if (renderCtx_) {
        renderCtx_->OMSetRenderTargets(0, nullptr, nullptr);
        renderCtx_->Flush();
    }

    if (!swapChain_) {
        DXGI_SWAP_CHAIN_DESC1 scDesc{};
        scDesc.Width       = width;
        scDesc.Height      = height;
        scDesc.Format      = DXGI_FORMAT_B8G8R8A8_UNORM;
        scDesc.SampleDesc  = {1, 0};
        scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scDesc.BufferCount = 2;
        scDesc.Scaling     = DXGI_SCALING_STRETCH;
        scDesc.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        scDesc.AlphaMode   = DXGI_ALPHA_MODE_PREMULTIPLIED;
        scDesc.Flags       = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

        HRESULT hr = dxgiFactory_->CreateSwapChainForComposition(
            renderDevice_.Get(), &scDesc, nullptr, &swapChain_);
        if (FAILED(hr)) return false;

        if (SUCCEEDED(swapChain_.As(&swapChain2_))) {
            swapChain2_->SetMaximumFrameLatency(1);
            frameLatencyWaitable_ = swapChain2_->GetFrameLatencyWaitableObject();
        }

        ComPtr<IDXGIDevice> dxgiDev;
        if (FAILED(renderDevice_.As(&dxgiDev))) return false;

        if (FAILED(DCompositionCreateDevice(dxgiDev.Get(), IID_PPV_ARGS(&dcompDevice_)))) return false;
        if (FAILED(dcompDevice_->CreateTargetForHwnd(hwnd_, TRUE, &dcompTarget_))) return false;
        if (FAILED(dcompDevice_->CreateVisual(&dcompVisual_))) return false;
        if (FAILED(dcompVisual_->SetContent(swapChain_.Get()))) return false;
        if (FAILED(dcompTarget_->SetRoot(dcompVisual_.Get()))) return false;
        if (FAILED(dcompDevice_->Commit())) return false;
    } else {
        HRESULT hr = swapChain_->ResizeBuffers(
            2, width, height, DXGI_FORMAT_B8G8R8A8_UNORM,
            DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
        if (FAILED(hr)) return false;
        if (dcompDevice_) dcompDevice_->Commit();
    }

    ComPtr<ID3D11Texture2D> backBuf;
    if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuf)))) return false;
    if (FAILED(renderDevice_->CreateRenderTargetView(backBuf.Get(), nullptr, &backBufferRtv_))) return false;

    swapW_   = width;
    swapH_   = height;
    swapDpi_ = dpi;
    return EnsureUiOverlayTexture(width, height, dpi);
}

bool LiquidGlassRenderer::EnsureUiOverlayTexture(UINT width, UINT height, UINT dpi) {
    width  = std::max<UINT>(16, width);
    height = std::max<UINT>(16, height);
    if (uiOverlayTex_ && uiOverlaySrv_ && d2dUiBitmap_ &&
        uiTexW_ == width && uiTexH_ == height && uiTexDpi_ == dpi) {
        return true;
    }

    if (d2dCtx_) d2dCtx_->SetTarget(nullptr);
    d2dUiBitmap_.Reset();
    uiOverlaySrv_.Reset();
    uiOverlayTex_.Reset();
    uiCacheValid_ = false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width      = width;
    td.Height     = height;
    td.MipLevels  = 1;
    td.ArraySize  = 1;
    td.Format     = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc = {1, 0};
    td.Usage      = D3D11_USAGE_DEFAULT;
    td.BindFlags  = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(renderDevice_->CreateTexture2D(&td, nullptr, &uiOverlayTex_))) return false;
    if (FAILED(renderDevice_->CreateShaderResourceView(uiOverlayTex_.Get(), nullptr, &uiOverlaySrv_))) return false;

    ComPtr<IDXGISurface> uiSurface;
    if (FAILED(uiOverlayTex_.As(&uiSurface))) return false;

    D2D1_BITMAP_PROPERTIES1 bp{};
    bp.pixelFormat.format    = DXGI_FORMAT_B8G8R8A8_UNORM;
    bp.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    bp.dpiX                  = static_cast<float>(dpi);
    bp.dpiY                  = static_cast<float>(dpi);
    bp.bitmapOptions         = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;

    if (FAILED(d2dCtx_->CreateBitmapFromDxgiSurface(uiSurface.Get(), &bp, &d2dUiBitmap_))) {
        return false;
    }
    d2dCtx_->SetDpi(static_cast<float>(dpi), static_cast<float>(dpi));

    uiTexW_   = width;
    uiTexH_   = height;
    uiTexDpi_ = dpi;
    return true;
}

bool LiquidGlassRenderer::EnsureCaptureTextures(UINT capW, UINT capH) {
    capW = std::max<UINT>(16, capW);
    capH = std::max<UINT>(16, capH);
    if (bgTex_ && capW_ == capW && capH_ == capH) return true;

    bgSrv_.Reset();
    bgTex_.Reset();
    blurHalfSrv_.Reset();
    blurHalfRtv_.Reset();
    blurHalfTex_.Reset();
    blurFullSrv_.Reset();
    blurFullRtv_.Reset();
    blurFullTex_.Reset();

    auto createTex = [&](UINT w, UINT h, UINT bindFlags, ComPtr<ID3D11Texture2D>& tex,
                         ComPtr<ID3D11ShaderResourceView>& srv, ComPtr<ID3D11RenderTargetView>* rtv) -> bool {
        D3D11_TEXTURE2D_DESC td{};
        td.Width      = w;
        td.Height     = h;
        td.MipLevels  = 1;
        td.ArraySize  = 1;
        td.Format     = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc = {1, 0};
        td.Usage      = D3D11_USAGE_DEFAULT;
        td.BindFlags  = bindFlags;
        if (FAILED(renderDevice_->CreateTexture2D(&td, nullptr, &tex))) return false;
        if (FAILED(renderDevice_->CreateShaderResourceView(tex.Get(), nullptr, &srv))) return false;
        if (rtv) {
            if (FAILED(renderDevice_->CreateRenderTargetView(tex.Get(), nullptr, rtv->GetAddressOf())))
                return false;
        }
        return true;
    };

    const UINT halfW = std::max<UINT>(8, capW / 2);
    const UINT halfH = std::max<UINT>(8, capH / 2);

    if (!createTex(capW, capH, D3D11_BIND_SHADER_RESOURCE, bgTex_, bgSrv_, nullptr)) return false;
    if (!createTex(halfW, halfH, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                   blurHalfTex_, blurHalfSrv_, &blurHalfRtv_)) return false;
    if (!createTex(capW, capH, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                   blurFullTex_, blurFullSrv_, &blurFullRtv_)) return false;

    capW_        = capW;
    capH_        = capH;
    bgBlurReady_ = false;
    return true;
}

void LiquidGlassRenderer::ReleaseDuplication() {
    duplication_.Reset();
    captureStagingTex_[0].Reset();
    captureStagingTex_[1].Reset();
    captureStagingWriteIdx_ = 0;
    captureStagingReadIdx_  = -1;
    stagingW_ = 0;
    stagingH_ = 0;
    captureCtx_.Reset();
    captureDevice_.Reset();
    currentMonitor_ = nullptr;
}

bool LiquidGlassRenderer::EnsureDuplicationForMonitor(HMONITOR hMon) {
    if (!hMon) return false;
    if (duplication_ && currentMonitor_ == hMon) return true;
    // Once a monitor definitively reports DXGI_ERROR_UNSUPPORTED (Optimus hybrid),
    // never spam DWM with repeated DuplicateOutput attempts until WM_DISPLAYCHANGE!
    if (ddaUnsupportedOnMonitor_ && currentMonitor_ == hMon) {
        return false;
    }

    const ULONGLONG now = GetTickCount64();
    if ((now - lastDdaRetryTick_) < 1500ULL) {
        return false;
    }
    lastDdaRetryTick_ = now;

    ReleaseDuplication();

    ComPtr<IDXGIAdapter1> foundAdapter;
    ComPtr<IDXGIOutput1>  foundOutput1;
    ComPtr<IDXGIOutput5>  foundOutput5;
    DXGI_ADAPTER_DESC1    adapterDesc{};
    DXGI_OUTPUT_DESC      outputDesc{};

    for (UINT ai = 0;; ++ai) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(dxgiFactory_->EnumAdapters1(ai, &adapter))) break;
        for (UINT oi = 0;; ++oi) {
            ComPtr<IDXGIOutput> output;
            if (FAILED(adapter->EnumOutputs(oi, &output))) break;
            DXGI_OUTPUT_DESC od{};
            output->GetDesc(&od);
            if (od.Monitor == hMon) {
                if (SUCCEEDED(output.As(&foundOutput1))) {
                    output.As(&foundOutput5);
                    foundAdapter = adapter;
                    adapter->GetDesc1(&adapterDesc);
                    outputDesc = od;
                    break;
                }
            }
        }
        if (foundOutput1) break;
    }

    if (!foundOutput1) {
        currentMonitor_          = hMon;
        ddaUnsupportedOnMonitor_ = true;
        return false;
    }

    const bool sameAdapter =
        (adapterDesc.AdapterLuid.LowPart == renderAdapterLuid_.LowPart &&
         adapterDesc.AdapterLuid.HighPart == renderAdapterLuid_.HighPart);

    if (sameAdapter) {
        captureDevice_ = renderDevice_;
        captureCtx_    = renderCtx_;
    } else {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL fl{};
        HRESULT hr = D3D11CreateDevice(
            foundAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
            levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
            &captureDevice_, &fl, &captureCtx_);
        if (FAILED(hr)) {
            currentMonitor_          = hMon;
            ddaUnsupportedOnMonitor_ = true;
            return false;
        }
    }

    HRESULT hr = E_FAIL;
    if (foundOutput5) {
        const DXGI_FORMAT fmts[] = {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM};
        hr = foundOutput5->DuplicateOutput1(captureDevice_.Get(), 0, 2, fmts, &duplication_);
    }
    if (FAILED(hr)) {
        hr = foundOutput1->DuplicateOutput(captureDevice_.Get(), &duplication_);
    }

    if (FAILED(hr)) {
        ReleaseDuplication();
        currentMonitor_          = hMon;
        ddaUnsupportedOnMonitor_ = (hr == DXGI_ERROR_UNSUPPORTED);
        {
            std::lock_guard<std::mutex> lock(infoMutex_);
            usingRegionalDiffFallback_ = true;
        }
        return false;
    }

    currentMonitor_          = hMon;
    outputDesktopCoords_     = outputDesc.DesktopCoordinates;
    ddaUnsupportedOnMonitor_ = false;
    {
        std::lock_guard<std::mutex> lock(infoMutex_);
        captureAdapterName_        = adapterDesc.Description;
        zeroCopyDda_               = sameAdapter;
        usingRegionalDiffFallback_ = false;
    }
    return true;
}

bool LiquidGlassRenderer::EnsureReusableDib(UINT capW, UINT capH) {
    capW = std::max<UINT>(16, capW);
    capH = std::max<UINT>(16, capH);
    if (dibBmp_ && dibMemDc_ && dibBits_ && dibW_ == capW && dibH_ == capH) {
        return true;
    }
    ReleaseReusableDib();

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return false;
    dibMemDc_ = CreateCompatibleDC(screenDc);
    ReleaseDC(nullptr, screenDc);
    if (!dibMemDc_) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = static_cast<LONG>(capW);
    bmi.bmiHeader.biHeight      = -static_cast<LONG>(capH);
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    dibBmp_ = CreateDIBSection(dibMemDc_, &bmi, DIB_RGB_COLORS, &dibBits_, nullptr, 0);
    if (!dibBmp_ || !dibBits_) {
        ReleaseReusableDib();
        return false;
    }
    dibOldObj_ = SelectObject(dibMemDc_, dibBmp_);
    dibW_      = capW;
    dibH_      = capH;
    prevDiffPixels_.assign(static_cast<size_t>(capW) * capH * 4, 0);
    lastDiffCapRect_ = {};
    return true;
}

void LiquidGlassRenderer::ReleaseReusableDib() {
    if (dibMemDc_) {
        if (dibOldObj_) {
            SelectObject(dibMemDc_, dibOldObj_);
            dibOldObj_ = nullptr;
        }
        DeleteDC(dibMemDc_);
        dibMemDc_ = nullptr;
    }
    if (dibBmp_) {
        DeleteObject(dibBmp_);
        dibBmp_ = nullptr;
    }
    dibBits_ = nullptr;
    dibW_    = 0;
    dibH_    = 0;
    prevDiffPixels_.clear();
    lastDiffCapRect_ = {};
}

int LiquidGlassRenderer::CaptureRegionalDiff(const RECT& capRect, UINT capW, UINT capH,
                                             bool forceUpload, bool skipDiffCopy) {
    if (!EnsureCaptureTextures(capW, capH)) return -1;
    if (!EnsureReusableDib(capW, capH)) return -1;

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return -1;

    BOOL ok = BitBlt(dibMemDc_, 0, 0, static_cast<int>(capW), static_cast<int>(capH),
                     screenDc, capRect.left, capRect.top, SRCCOPY);
    ReleaseDC(nullptr, screenDc);
    if (!ok) return -1;

    if (skipDiffCopy) {
        // Active drag fast-path: skip CPU memcmp/memcpy and upload straight to NVIDIA GPU
        lastDiffCapRect_ = {};
        renderCtx_->UpdateSubresource(bgTex_.Get(), 0, nullptr, dibBits_, capW * 4, 0);
        return 1;
    }

    const size_t totalBytes = static_cast<size_t>(capW) * capH * 4;
    const bool   rectMoved  = !RectsEqual(capRect, lastDiffCapRect_);
    const bool   pixelsDiff = forceUpload || rectMoved || (prevDiffPixels_.size() != totalBytes) ||
                              (std::memcmp(prevDiffPixels_.data(), dibBits_, totalBytes) != 0);

    if (!pixelsDiff) {
        return 0; // Identical backdrop behind pill -> 0 GPU work!
    }

    if (prevDiffPixels_.size() != totalBytes) prevDiffPixels_.resize(totalBytes);
    std::memcpy(prevDiffPixels_.data(), dibBits_, totalBytes);
    lastDiffCapRect_ = capRect;

    renderCtx_->UpdateSubresource(bgTex_.Get(), 0, nullptr, dibBits_, capW * 4, 0);
    return 1;
}

int LiquidGlassRenderer::CopyDesktopRegionFastInLock(ID3D11Texture2D* desktopTex,
                                                     const RECT& srcRectInOutput,
                                                     UINT capW, UINT capH,
                                                     UINT& outCopyW, UINT& outCopyH) {
    if (!desktopTex || !bgTex_) return 0;

    D3D11_TEXTURE2D_DESC dDesc{};
    desktopTex->GetDesc(&dDesc);

    const UINT srcLeft   = static_cast<UINT>(std::clamp<LONG>(srcRectInOutput.left, 0, static_cast<LONG>(dDesc.Width - 1)));
    const UINT srcTop    = static_cast<UINT>(std::clamp<LONG>(srcRectInOutput.top, 0, static_cast<LONG>(dDesc.Height - 1)));
    const UINT srcRight  = static_cast<UINT>(std::clamp<LONG>(srcRectInOutput.right, srcLeft + 1, static_cast<LONG>(dDesc.Width)));
    const UINT srcBottom = static_cast<UINT>(std::clamp<LONG>(srcRectInOutput.bottom, srcTop + 1, static_cast<LONG>(dDesc.Height)));
    const UINT copyW     = std::min(capW, srcRight - srcLeft);
    const UINT copyH     = std::min(capH, srcBottom - srcTop);
    outCopyW             = copyW;
    outCopyH             = copyH;

    D3D11_BOX srcBox{srcLeft, srcTop, 0, srcLeft + copyW, srcTop + copyH, 1};

    // Fast path (same adapter): single GPU-to-GPU CopySubresourceRegion, then caller immediately calls ReleaseFrame()!
    if (captureDevice_.Get() == renderDevice_.Get()) {
        renderCtx_->CopySubresourceRegion(bgTex_.Get(), 0, 0, 0, 0, desktopTex, 0, &srcBox);
        return 1;
    }

    // Cross-adapter path: ONLY issue GPU CopySubresourceRegion into ping-pong staging here!
    // NEVER call Map() or UpdateSubresource() while holding IDXGIOutputDuplication::AcquireNextFrame!
    if (!captureStagingTex_[0] || !captureStagingTex_[1] || stagingW_ != capW || stagingH_ != capH) {
        captureStagingTex_[0].Reset();
        captureStagingTex_[1].Reset();
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width          = capW;
        sd.Height         = capH;
        sd.MipLevels      = 1;
        sd.ArraySize      = 1;
        sd.Format         = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc     = {1, 0};
        sd.Usage          = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (int i = 0; i < 2; ++i) {
            if (FAILED(captureDevice_->CreateTexture2D(&sd, nullptr, &captureStagingTex_[i]))) {
                return 0;
            }
        }
        stagingW_               = capW;
        stagingH_               = capH;
        captureStagingWriteIdx_ = 0;
        captureStagingReadIdx_  = -1;
    }

    captureCtx_->CopySubresourceRegion(captureStagingTex_[captureStagingWriteIdx_].Get(),
                                       0, 0, 0, 0, desktopTex, 0, &srcBox);
    captureStagingReadIdx_  = captureStagingWriteIdx_;
    captureStagingWriteIdx_ ^= 1;
    return 2;
}

bool LiquidGlassRenderer::UploadCrossAdapterStagingAfterUnlock(UINT copyW, UINT copyH) {
    if (captureStagingReadIdx_ < 0 || captureStagingReadIdx_ > 1 ||
        !captureStagingTex_[captureStagingReadIdx_] || !captureCtx_ || !renderCtx_ || !bgTex_) {
        return false;
    }

    // Non-blocking readback strictly AFTER ReleaseFrame()!
    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = captureCtx_->Map(captureStagingTex_[captureStagingReadIdx_].Get(), 0,
                                  D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (FAILED(hr)) {
        return false; // DXGI_ERROR_WAS_STILL_DRAWING -> skip without blocking DWM!
    }

    D3D11_BOX dstBox{0, 0, 0, copyW, copyH, 1};
    renderCtx_->UpdateSubresource(bgTex_.Get(), 0, &dstBox, mapped.pData, mapped.RowPitch, 0);
    captureCtx_->Unmap(captureStagingTex_[captureStagingReadIdx_].Get(), 0);
    captureStagingReadIdx_ = -1;
    return true;
}

void LiquidGlassRenderer::RebuildUiOverlayTexture(const SharedState& s) {
    if (!d2dCtx_ || !EnsureUiOverlayTexture(swapW_, swapH_, swapDpi_) || !d2dUiBitmap_) return;

    // Ensure t2 SRV is unbound before D2D renders to uiOverlayTex_
    ID3D11ShaderResourceView* nullSrv = nullptr;
    renderCtx_->PSSetShaderResources(2, 1, &nullSrv);

    const float dipW = static_cast<float>(swapW_) * 96.0f / static_cast<float>(swapDpi_);
    const float dipH = static_cast<float>(swapH_) * 96.0f / static_cast<float>(swapDpi_);

    const bool isLightTheme = (s.cfg.theme == app::GlassTheme::Light);
    const bool isBlackInk   = ResolveEffectiveBlackInk(s);
    const bool connected    = (s.battery.state == hp::ConnectionState::Connected);
    const bool sleeping     = (s.battery.state == hp::ConnectionState::Sleeping);
    const int  percent      = s.battery.percent;
    const bool charging     = s.battery.charging;
    const bool chargeFull   = (s.battery.chargeState == hp::ChargeState::Full);
    const float fillFrac    = (percent >= 0) ? std::clamp(static_cast<float>(percent) / 100.0f, 0.0f, 1.0f) : 0.0f;
    const float topRowH     = 26.0f;

    // Primary ink RGB & contrasting micro-halo RGB
    const float inkR  = isBlackInk ? 0.07f : 1.0f;
    const float inkG  = isBlackInk ? 0.08f : 1.0f;
    const float inkB  = isBlackInk ? 0.11f : 1.0f;
    const float haloR = isBlackInk ? 1.0f  : 0.0f;
    const float haloG = isBlackInk ? 1.0f  : 0.0f;
    const float haloB = isBlackInk ? 1.0f  : 0.0f;

    // Apple charging emerald green (#30D158 on dark/white-ink, crisp #1FB847 on light/black-ink)
    const float chgR  = isBlackInk ? 0.122f : 0.188f;
    const float chgG  = isBlackInk ? 0.722f : 0.820f;
    const float chgB  = isBlackInk ? 0.278f : 0.345f;

    d2dCtx_->SetTarget(d2dUiBitmap_.Get());
    d2dCtx_->BeginDraw();
    d2dCtx_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    auto drawColoredText = [&](const wchar_t* text, IDWriteTextFormat* fmt,
                               const D2D1_RECT_F& rc, float r, float g, float b, float alpha) {
        const UINT32 len = static_cast<UINT32>(wcslen(text));
        if (len == 0) return;

        // Restrained 1px opposing soft halo/shadow for razor-sharp readability on mid-gray & split borders:
        //   White ink -> soft dark shadow rgba(0, 0, 0, 0.38)
        //   Black ink -> soft light glow  rgba(255, 255, 255, 0.45)
        const float keyHaloA  = (isBlackInk ? 0.45f : 0.38f) * alpha;
        const float rimHaloA  = (isBlackInk ? 0.18f : 0.15f) * alpha;

        brushHalo_->SetColor(D2D1::ColorF(haloR, haloG, haloB, rimHaloA));
        d2dCtx_->DrawTextW(text, len, fmt, D2D1::RectF(rc.left - 0.65f, rc.top, rc.right - 0.65f, rc.bottom), brushHalo_.Get());
        d2dCtx_->DrawTextW(text, len, fmt, D2D1::RectF(rc.left + 0.65f, rc.top, rc.right + 0.65f, rc.bottom), brushHalo_.Get());
        d2dCtx_->DrawTextW(text, len, fmt, D2D1::RectF(rc.left, rc.top - 0.65f, rc.right, rc.bottom - 0.65f), brushHalo_.Get());

        brushHalo_->SetColor(D2D1::ColorF(haloR, haloG, haloB, keyHaloA));
        d2dCtx_->DrawTextW(text, len, fmt, D2D1::RectF(rc.left, rc.top + 0.90f, rc.right, rc.bottom + 0.90f), brushHalo_.Get());

        brushPrimary_->SetColor(D2D1::ColorF(r, g, b, alpha));
        d2dCtx_->DrawTextW(text, len, fmt, rc, brushPrimary_.Get());
    };

    auto drawCrispText = [&](const wchar_t* text, IDWriteTextFormat* fmt,
                             const D2D1_RECT_F& rc, float alpha) {
        drawColoredText(text, fmt, rc, inkR, inkG, inkB, alpha);
    };

    // =========================================================================
    // TOP ROW (0 .. 26 DIP): Battery (Green bar when charging, Monochrome otherwise) + %
    // =========================================================================
    const float mainAlpha = (connected || percent >= 0) ? (isBlackInk ? 0.94f : 0.98f) : 0.68f;
    const float batW      = 21.0f;
    const float batH      = 10.6f;
    const float batX      = 10.5f;
    const float batY      = (topRowH - batH) * 0.5f;

    // Soft 1px opposing halo behind battery shell & terminal nub for crisp contrast on mid-gray borders
    brushHalo_->SetColor(D2D1::ColorF(haloR, haloG, haloB, isBlackInk ? 0.45f : 0.38f));
    d2dCtx_->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(batX, batY + 0.85f, batX + batW, batY + batH + 0.85f), 2.8f, 2.8f),
        brushHalo_.Get(), 1.65f);
    brushHalo_->SetColor(D2D1::ColorF(haloR, haloG, haloB, isBlackInk ? 0.24f : 0.20f));
    d2dCtx_->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(batX, batY, batX + batW, batY + batH), 2.8f, 2.8f),
        brushHalo_.Get(), 2.30f);

    const float pad       = 2.0f;
    const float maxInnerW = batW - pad * 2.0f;
    brushSoft_->SetColor(D2D1::ColorF(inkR, inkG, inkB, sleeping ? 0.12f : (isBlackInk ? 0.16f : 0.22f)));
    d2dCtx_->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(batX + pad, batY + pad, batX + batW - pad, batY + batH - pad), 1.3f, 1.3f),
        brushSoft_.Get());

    brushPrimary_->SetColor(D2D1::ColorF(inkR, inkG, inkB, sleeping ? 0.64f : 0.90f));
    d2dCtx_->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(batX, batY, batX + batW, batY + batH), 2.8f, 2.8f),
        brushPrimary_.Get(), 1.25f);

    const float nubH = 4.4f;
    brushHalo_->SetColor(D2D1::ColorF(haloR, haloG, haloB, isBlackInk ? 0.38f : 0.32f));
    d2dCtx_->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(batX + batW + 0.8f, batY + (batH - nubH) * 0.5f + 0.75f,
                                      batX + batW + 3.0f, batY + (batH + nubH) * 0.5f + 0.75f),
                          1.0f, 1.0f),
        brushHalo_.Get());
    d2dCtx_->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(batX + batW + 1.0f, batY + (batH - nubH) * 0.5f,
                                      batX + batW + 2.8f, batY + (batH + nubH) * 0.5f),
                          0.9f, 0.9f),
        brushPrimary_.Get());

    // Charge fill bar: Priority Apple Green when charging; classic multi-color graded fill otherwise!
    //   > 50%: translucent green | 21%..50%: warm amber | <= 20%: alert red
    if (percent >= 0) {
        const float innerW = std::max(1.8f, maxInnerW * fillFrac);
        const D2D1_ROUNDED_RECT fillRR = D2D1::RoundedRect(
            D2D1::RectF(batX + pad, batY + pad, batX + pad + innerW, batY + batH - pad), 1.3f, 1.3f);

        float fillR = chgR;
        float fillG = chgG;
        float fillB = chgB;
        float fillA = sleeping ? 0.62f : 0.92f;

        if (!charging) {
            if (percent > 50) {
                // High (> 50%): translucent Apple green
                fillR = isBlackInk ? 0.122f : 0.188f;
                fillG = isBlackInk ? 0.722f : 0.820f;
                fillB = isBlackInk ? 0.278f : 0.345f;
            } else if (percent > 20) {
                // Medium (21%..50%): warm amber / yellow
                fillR = isBlackInk ? 0.902f : 1.000f;
                fillG = isBlackInk ? 0.584f : 0.780f;
                fillB = isBlackInk ? 0.000f : 0.140f;
            } else {
                // Low (<= 20%): alert red
                fillR = isBlackInk ? 0.898f : 1.000f;
                fillG = isBlackInk ? 0.224f : 0.271f;
                fillB = isBlackInk ? 0.208f : 0.227f;
            }
        }
        brushChargingGreen_->SetColor(D2D1::ColorF(fillR, fillG, fillB, fillA));
        d2dCtx_->FillRoundedRectangle(fillRR, brushChargingGreen_.Get());
    }

    // Crisp lightning bolt inside battery when charging
    if (charging) {
        ComPtr<ID2D1PathGeometry> bolt;
        if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&bolt))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(bolt->Open(&sink))) {
                const float cx = batX + batW * 0.5f;
                const float cy = batY + batH * 0.5f;
                sink->BeginFigure(D2D1::Point2F(cx + 1.1f, cy - 3.6f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(cx - 2.1f, cy + 0.4f));
                sink->AddLine(D2D1::Point2F(cx + 0.2f, cy + 0.4f));
                sink->AddLine(D2D1::Point2F(cx - 1.1f, cy + 3.6f));
                sink->AddLine(D2D1::Point2F(cx + 2.1f, cy - 0.4f));
                sink->AddLine(D2D1::Point2F(cx - 0.2f, cy - 0.4f));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                // Pure white bolt pops crisply over Apple green fill bar
                brushCutout_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f));
                d2dCtx_->FillGeometry(bolt.Get(), brushCutout_.Get());
            }
        }
    }

    wchar_t pctLabel[16]{};
    if (percent >= 0) {
        std::swprintf(pctLabel, 16, L"%d%%", percent);
    } else if (sleeping) {
        std::swprintf(pctLabel, 16, L"zZ");
    } else {
        std::swprintf(pctLabel, 16, L"--%%");
    }

    IDWriteTextFormat* mainFmt = isLightTheme ? textFormatBold_.Get() : textFormatSemiBold_.Get();
    const float pctLeft = batX + batW + 4.5f;

    // Collapsed charging pill widens gracefully to ~132 DIP to display "[Green Battery] 40% 充电中" with zero overlap!
    const bool showCollapsedChargeTag = charging && (s.expandProgress < 0.25f) && (dipW >= 112.0f);
    const float pctRight = showCollapsedChargeTag
                               ? (pctLeft + 41.0f)
                               : ((s.expandProgress > 0.1f) ? (pctLeft + 44.0f) : (dipW - 6.0f));
    drawCrispText(pctLabel, mainFmt, D2D1::RectF(pctLeft, -0.3f, pctRight, topRowH - 0.3f), mainAlpha);

    if (showCollapsedChargeTag) {
        const float tagAlpha = 1.0f - std::clamp(s.expandProgress / 0.25f, 0.0f, 1.0f);
        const wchar_t* chgTag = chargeFull ? L"已充满" : L"充电中";
        drawColoredText(chgTag, textFormatChargingPill_.Get(),
                        D2D1::RectF(pctRight - 1.0f, -0.3f, dipW - 8.5f, topRowH - 0.3f),
                        chgR, chgG, chgB, 0.98f * tagAlpha);
    }

    // =========================================================================
    // EXPANDED DRAWER (26 .. 64 DIP): Status (Green when charging!) + Sync + Lock
    // =========================================================================
    const float detailAlpha = std::clamp((s.expandProgress - 0.30f) / 0.70f, 0.0f, 1.0f);
    if (detailAlpha > 0.01f && dipH > 38.0f) {
        const wchar_t* badge = (s.battery.pid == hp::kHpBtPid) ? L"BT" : L"2.4G";
        drawCrispText(badge, textFormatBadge_.Get(),
                      D2D1::RectF(dipW - 46.0f, 0.0f, dipW - 10.5f, topRowH),
                      0.78f * detailAlpha);

        brushSoft_->SetColor(D2D1::ColorF(inkR, inkG, inkB, (isBlackInk ? 0.16f : 0.22f) * detailAlpha));
        d2dCtx_->DrawLine(D2D1::Point2F(10.5f, 27.5f), D2D1::Point2F(dipW - 10.5f, 27.5f),
                          brushSoft_.Get(), 0.75f);

        std::wstring statusText;
        bool statusIsGreen = false;
        if (charging) {
            statusText    = chargeFull ? L"2.4G 已充满" : L"2.4G 充电中";
            statusIsGreen = true;
        } else if (s.battery.state == hp::ConnectionState::Connected) {
            statusText = L"2.4G 已连接";
        } else if (sleeping) {
            statusText = L"2.4G 休眠中";
        } else {
            statusText = L"未连接接收器";
        }

        std::wstring syncText;
        if (!s.battery.lastSyncClock.empty()) {
            syncText = L"同步于 " + Utf8ToWideLocal(s.battery.lastSyncClock);
        } else if (s.battery.state == hp::ConnectionState::Disconnected) {
            syncText = L"请插入 2.4G 接收器";
        } else {
            syncText = L"等待鼠标唤醒...";
        }

        const D2D1_RECT_F lockBtn        = GetLockButtonRectDip(dipW, dipH);
        const float       textRightLimit = lockBtn.left - 5.0f;

        if (statusIsGreen) {
            drawColoredText(statusText.c_str(), textFormatDetailTitle_.Get(),
                            D2D1::RectF(10.5f, 30.5f, textRightLimit, 45.5f),
                            chgR, chgG, chgB, 0.98f * detailAlpha);
        } else {
            drawCrispText(statusText.c_str(), textFormatDetailTitle_.Get(),
                          D2D1::RectF(10.5f, 30.5f, textRightLimit, 45.5f),
                          0.94f * detailAlpha);
        }
        drawCrispText(syncText.c_str(), textFormatDetailSub_.Get(),
                      D2D1::RectF(10.5f, 45.0f, textRightLimit, 59.0f),
                      0.76f * detailAlpha);

        // ---- Interactive Pin / Lock Button ----
        const bool locked  = s.cfg.locked;
        const bool hovered = s.lockHovered;

        const float bgAlpha = (locked ? 0.20f : (hovered ? 0.14f : 0.07f)) * detailAlpha;
        const float bdAlpha = (locked ? 0.48f : (hovered ? 0.36f : 0.22f)) * detailAlpha;
        const D2D1_ROUNDED_RECT btnRR = D2D1::RoundedRect(lockBtn, 7.0f, 7.0f);

        brushSoft_->SetColor(D2D1::ColorF(inkR, inkG, inkB, bgAlpha));
        d2dCtx_->FillRoundedRectangle(btnRR, brushSoft_.Get());
        brushPrimary_->SetColor(D2D1::ColorF(inkR, inkG, inkB, bdAlpha));
        d2dCtx_->DrawRoundedRectangle(btnRR, brushPrimary_.Get(), 0.9f);

        const float cx      = (lockBtn.left + lockBtn.right) * 0.5f;
        const float cy      = (lockBtn.top + lockBtn.bottom) * 0.5f;
        const float bw      = 9.0f;
        const float bh      = 6.8f;
        const float bodyTop = cy - 0.8f;

        brushHalo_->SetColor(D2D1::ColorF(haloR, haloG, haloB, 0.28f * detailAlpha));
        d2dCtx_->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cx - bw * 0.5f, bodyTop + 0.65f,
                                          cx + bw * 0.5f, bodyTop + bh + 0.65f), 1.8f, 1.8f),
            brushHalo_.Get());

        brushPrimary_->SetColor(D2D1::ColorF(inkR, inkG, inkB, (locked ? 0.94f : 0.82f) * detailAlpha));

        const D2D1_ROUNDED_RECT lockBody = D2D1::RoundedRect(
            D2D1::RectF(cx - bw * 0.5f, bodyTop, cx + bw * 0.5f, bodyTop + bh), 1.8f, 1.8f);
        if (locked) {
            d2dCtx_->FillRoundedRectangle(lockBody, brushPrimary_.Get());
        } else {
            d2dCtx_->DrawRoundedRectangle(lockBody, brushPrimary_.Get(), 1.25f);
        }

        ComPtr<ID2D1PathGeometry> shackle;
        if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&shackle))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(shackle->Open(&sink))) {
                const float r           = 2.7f;
                const float shackleTopY = bodyTop - 3.6f;
                if (locked) {
                    sink->BeginFigure(D2D1::Point2F(cx - r, bodyTop + 0.3f), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddLine(D2D1::Point2F(cx - r, shackleTopY + r));
                    sink->AddArc(D2D1::ArcSegment(
                        D2D1::Point2F(cx + r, shackleTopY + r),
                        D2D1::SizeF(r, r), 0.0f,
                        D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                    sink->AddLine(D2D1::Point2F(cx + r, bodyTop + 0.3f));
                } else {
                    sink->BeginFigure(D2D1::Point2F(cx - r, bodyTop + 0.3f), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddLine(D2D1::Point2F(cx - r, shackleTopY + r - 0.9f));
                    sink->AddArc(D2D1::ArcSegment(
                        D2D1::Point2F(cx + r, shackleTopY + r - 0.9f),
                        D2D1::SizeF(r, r), 0.0f,
                        D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                }
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                d2dCtx_->DrawGeometry(shackle.Get(), brushPrimary_.Get(), 1.3f);
            }
        }
    }

    d2dCtx_->EndDraw();
    d2dCtx_->SetTarget(nullptr);
    uiCacheValid_ = true;
}

void LiquidGlassRenderer::RenderFrameGpu(const SharedState& s, bool hasBackdrop,
                                         UINT capW, UINT capH, float capOffX, float capOffY,
                                         bool allowLumaSample,
                                         ID3D11ShaderResourceView* sharpOverride,
                                         ID3D11ShaderResourceView* blurOverride,
                                         bool skipBlurPasses) {
    // Wait on DXGI frame-latency waitable object (max latency = 1) to eliminate frame queueing lag!
    if (frameLatencyWaitable_) {
        WaitForSingleObject(frameLatencyWaitable_, 16);
    }

    // Rebuild cached GPU UI texture ONLY if UI content changed (never during drag!)
    if (!uiCacheValid_) {
        RebuildUiOverlayTexture(s);
    }

    const float dpiScale   = static_cast<float>(swapDpi_) / 96.0f;
    const bool  liquidMode = (s.cfg.renderMode == app::RenderMode::LiquidGlass);
    const bool  isLight    = (s.cfg.theme == app::GlassTheme::Light);

    ID3D11ShaderResourceView* activeSharpSrv = sharpOverride ? sharpOverride : bgSrv_.Get();
    ID3D11ShaderResourceView* activeBlurSrv  = blurOverride ? blurOverride : blurFullSrv_.Get();

    renderCtx_->IASetInputLayout(nullptr);
    renderCtx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    renderCtx_->VSSetShader(vsFullscreen_.Get(), nullptr, 0);
    ID3D11SamplerState* samps[] = {linearClampSampler_.Get()};
    renderCtx_->PSSetSamplers(0, 1, samps);

    if (!skipBlurPasses && liquidMode && hasBackdrop && activeSharpSrv && blurHalfRtv_ && blurFullRtv_) {
        const UINT halfW = std::max<UINT>(8, capW / 2);
        const UINT halfH = std::max<UINT>(8, capH / 2);

        // Pass 1: Dual Kawase Downsample
        {
            BlurConstants bc{};
            bc.texelSizeX = 1.0f / static_cast<float>(capW);
            bc.texelSizeY = 1.0f / static_cast<float>(capH);
            bc.blurOffset = 0.68f * s.cfg.blurStrength;
            renderCtx_->UpdateSubresource(cbBlur_.Get(), 0, nullptr, &bc, 0, 0);

            D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(halfW), static_cast<float>(halfH), 0.0f, 1.0f};
            renderCtx_->RSSetViewports(1, &vp);
            ID3D11RenderTargetView* rtvs[] = {blurHalfRtv_.Get()};
            renderCtx_->OMSetRenderTargets(1, rtvs, nullptr);
            ID3D11ShaderResourceView* srvs[] = {activeSharpSrv};
            renderCtx_->PSSetShaderResources(0, 1, srvs);
            ID3D11Buffer* cbs[] = {cbBlur_.Get()};
            renderCtx_->PSSetConstantBuffers(0, 1, cbs);
            renderCtx_->PSSetShader(psKawaseDown_.Get(), nullptr, 0);
            renderCtx_->Draw(3, 0);
        }

        // Pass 2: Dual Kawase Upsample
        {
            BlurConstants bc{};
            bc.texelSizeX = 1.0f / static_cast<float>(halfW);
            bc.texelSizeY = 1.0f / static_cast<float>(halfH);
            bc.blurOffset = 1.05f * s.cfg.blurStrength;
            renderCtx_->UpdateSubresource(cbBlur_.Get(), 0, nullptr, &bc, 0, 0);

            D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(capW), static_cast<float>(capH), 0.0f, 1.0f};
            renderCtx_->RSSetViewports(1, &vp);
            ID3D11RenderTargetView* rtvs[] = {blurFullRtv_.Get()};
            renderCtx_->OMSetRenderTargets(1, rtvs, nullptr);
            ID3D11ShaderResourceView* srvs[] = {blurHalfSrv_.Get()};
            renderCtx_->PSSetShaderResources(0, 1, srvs);
            renderCtx_->PSSetShader(psKawaseUp_.Get(), nullptr, 0);
            renderCtx_->Draw(3, 0);
        }

        ID3D11ShaderResourceView* nullSrvs[2] = {nullptr, nullptr};
        renderCtx_->PSSetShaderResources(0, 2, nullSrvs);
    }

    // Pass 3: Single-Pass NVIDIA GPU Optical Liquid Glass + Cached D2D UI Composite
    {
        const float clearZero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        renderCtx_->ClearRenderTargetView(backBufferRtv_.Get(), clearZero);

        D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(swapW_), static_cast<float>(swapH_), 0.0f, 1.0f};
        renderCtx_->RSSetViewports(1, &vp);
        ID3D11RenderTargetView* rtvs[] = {backBufferRtv_.Get()};
        renderCtx_->OMSetRenderTargets(1, rtvs, nullptr);

        GlassConstants gc{};
        gc.windowW      = static_cast<float>(swapW_);
        gc.windowH      = static_cast<float>(swapH_);
        gc.captureW     = static_cast<float>(std::max<UINT>(1, capW));
        gc.captureH     = static_cast<float>(std::max<UINT>(1, capH));
        gc.captureOffX  = capOffX;
        gc.captureOffY  = capOffY;
        gc.dpiScale     = dpiScale;
        gc.refractStr   = s.cfg.refractionStrength;
        gc.blurMix      = std::clamp(0.35f + 0.35f * s.cfg.blurStrength, 0.15f, 0.90f);
        gc.hasBackdrop  = (liquidMode && hasBackdrop && activeSharpSrv) ? 1.0f : 0.0f;
        gc.themeMode    = isLight ? 1.0f : 0.0f;
        gc.cornerDip    = 13.5f;
        gc.expandProg   = s.expandProgress;
        gc.hasUiOverlay = (uiOverlaySrv_ && uiCacheValid_) ? 1.0f : 0.0f;

        renderCtx_->UpdateSubresource(cbGlass_.Get(), 0, nullptr, &gc, 0, 0);
        ID3D11Buffer* cbs[] = {cbGlass_.Get()};
        renderCtx_->PSSetConstantBuffers(0, 1, cbs);

        ID3D11ShaderResourceView* srvs[3] = {
            liquidMode ? activeSharpSrv : nullptr,
            liquidMode ? activeBlurSrv : nullptr,
            uiOverlaySrv_.Get()
        };
        renderCtx_->PSSetShaderResources(0, 3, srvs);
        renderCtx_->PSSetShader(liquidMode ? psLiquidGlass_.Get() : psMinimalFrost_.Get(), nullptr, 0);
        renderCtx_->Draw(3, 0);

        ID3D11ShaderResourceView* nullSrvs[3] = {nullptr, nullptr, nullptr};
        renderCtx_->PSSetShaderResources(0, 3, nullSrvs);
        renderCtx_->OMSetRenderTargets(0, nullptr, nullptr);
    }

    // Pass 4 (Optional, ~55ms throttled): GPU 1x1 Core-65% WCAG Linear Average via Ping-Pong Staging
    if (allowLumaSample && s.cfg.inkColor == app::InkColor::Auto &&
        liquidMode && hasBackdrop && activeBlurSrv && psAvgLuma_ && lumaRtv_ &&
        lumaStagingTex_[lumaWriteIdx_] && lumaPendingIdx_ < 0) {
        const ULONGLONG now = GetTickCount64();
        if (!autoInkInitialized_ || (now - lastLumaSampleTick_) >= 55ULL) {
            D3D11_VIEWPORT vp1{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
            renderCtx_->RSSetViewports(1, &vp1);
            ID3D11RenderTargetView* lumaRtvs[] = {lumaRtv_.Get()};
            renderCtx_->OMSetRenderTargets(1, lumaRtvs, nullptr);
            ID3D11ShaderResourceView* lumaSrvs[2] = {nullptr, activeBlurSrv};
            renderCtx_->PSSetShaderResources(0, 2, lumaSrvs);
            ID3D11Buffer* cbs[] = {cbGlass_.Get()};
            renderCtx_->PSSetConstantBuffers(0, 1, cbs);
            renderCtx_->PSSetShader(psAvgLuma_.Get(), nullptr, 0);
            renderCtx_->Draw(3, 0);

            ID3D11ShaderResourceView* nullSrvs2[2] = {nullptr, nullptr};
            renderCtx_->PSSetShaderResources(0, 2, nullSrvs2);
            renderCtx_->OMSetRenderTargets(0, nullptr, nullptr);

            // Copy to inactive ping-pong staging slot; read back asynchronously via DO_NOT_WAIT on a later tick
            renderCtx_->CopyResource(lumaStagingTex_[lumaWriteIdx_].Get(), lumaRtTex_.Get());
            lumaPendingIdx_     = lumaWriteIdx_;
            lumaWriteIdx_       ^= 1;
            lastLumaSampleTick_ = now;
        }
    }

    // Zero-double-VSync submit: Present(0, 0) + immediate DirectComposition Commit!
    swapChain_->Present(0, 0);
    if (dcompDevice_) {
        dcompDevice_->Commit();
    }
}

void LiquidGlassRenderer::WorkerLoop() {
    // Boost render thread via MMCSS "Window Manager" (+ ABOVE_NORMAL) for instant wakeup!
    DWORD  mmTaskIdx = 0;
    HANDLE mmHandle  = AvSetMmThreadCharacteristicsW(L"Window Manager", &mmTaskIdx);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    bool      trimmedAfterStartup = false;
    ULONGLONG lastMotionTick      = GetTickCount64();
    uint64_t  lastRenderedGeomSeq = 0;

    auto trimIdleMemory = [&]() {
        ComPtr<IDXGIDevice3> dxgi3;
        if (renderDevice_ && SUCCEEDED(renderDevice_.As(&dxgi3))) {
            dxgi3->Trim();
        }
        if (captureDevice_ && captureDevice_.Get() != renderDevice_.Get()) {
            ComPtr<IDXGIDevice3> cap3;
            if (SUCCEEDED(captureDevice_.As(&cap3))) {
                cap3->Trim();
            }
        }
        SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
        trimmedAfterStartup = true;
    };

    auto computeCapRect = [](const RECT& winRc, const RECT& monBounds, int padPx,
                             UINT& outW, UINT& outH) -> RECT {
        RECT r{};
        r.left   = std::max(monBounds.left,   winRc.left   - padPx);
        r.top    = std::max(monBounds.top,    winRc.top    - padPx);
        r.right  = std::min(monBounds.right,  winRc.right  + padPx);
        r.bottom = std::min(monBounds.bottom, winRc.bottom + padPx);
        outW     = static_cast<UINT>(std::max<LONG>(16, r.right - r.left));
        outH     = static_cast<UINT>(std::max<LONG>(16, r.bottom - r.top));
        return r;
    };

    auto canReprojectLiveBg = [&](const RECT& winRc, const RECT& monBounds, int minMarginPx) -> bool {
        if (!hasBackdrop_ || !bgBlurReady_ || !bgSrv_ || !blurFullSrv_) return false;
        const LONG needL = std::max(monBounds.left,   winRc.left   - minMarginPx);
        const LONG needT = std::max(monBounds.top,    winRc.top    - minMarginPx);
        const LONG needR = std::min(monBounds.right,  winRc.right  + minMarginPx);
        const LONG needB = std::min(monBounds.bottom, winRc.bottom + minMarginPx);
        return lastBgTexRect_.left <= needL && lastBgTexRect_.top <= needT &&
               lastBgTexRect_.right >= needR && lastBgTexRect_.bottom >= needB;
    };

    while (running_.load()) {
        SharedState s;
        bool doResetAutoInk = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            s = state_;
            if (state_.dirtyUiContent) {
                uiCacheValid_ = false;
            }
            doResetAutoInk        = resetAutoInkFlag_;
            resetAutoInkFlag_     = false;
            state_.dirtyUiContent = false;
            state_.dirtyGeom      = false;
            state_.dirtyConfig    = false;
            state_.displayChanged = false;
        }
        if (doResetAutoInk) {
            autoInkInitialized_ = false;
            lastLumaSampleTick_ = 0;
        }

        // Read lock-free atomic live window rect & drag state (always up-to-date!)
        const uint64_t curGeomSeq = geomSeq_.load(std::memory_order_acquire);
        const RECT     curWinRect = ReadLiveWindowRect();
        const bool     isDragging = liveDragging_.load(std::memory_order_acquire);
        const bool     geomMoved  = (curGeomSeq != lastRenderedGeomSeq) || s.dirtyGeom;
        s.windowRect = curWinRect;
        s.isDragging = isDragging;

        if (s.displayChanged) {
            ReleaseDuplication();
            ddaUnsupportedOnMonitor_ = false;
            lastDdaRetryTick_        = 0;
            hasBackdrop_             = false;
            bgBlurReady_             = false;
        }

        // Hidden (fullscreen game) -> release capture resources and sleep (0% CPU, 0% GPU)
        if (!s.visible) {
            ReleaseDuplication();
            ReleaseReusableDib();
            hasBackdrop_ = false;
            bgBlurReady_ = false;
            WaitForSingleObject(wakeEvent_, INFINITE);
            continue;
        }

        const UINT winW = static_cast<UINT>(std::max<LONG>(16, curWinRect.right - curWinRect.left));
        const UINT winH = static_cast<UINT>(std::max<LONG>(16, curWinRect.bottom - curWinRect.top));
        if (winW != swapW_ || winH != swapH_ || s.dpi != swapDpi_) {
            CreateSwapChainAndDComp(winW, winH, s.dpi);
            s.dirtyConfig = true;
        }

        // Minimal Frost power-saving mode: render ONLY on state changes, zero capture!
        if (s.cfg.renderMode == app::RenderMode::MinimalFrost) {
            ReleaseDuplication();
            ReleaseReusableDib();
            hasBackdrop_    = false;
            bgBlurReady_    = false;
            lumaPendingIdx_ = -1;
            if (!uiCacheValid_ || geomMoved || s.dirtyConfig) {
                RenderFrameGpu(s, false, winW, winH, 0.0f, 0.0f, false);
                lastRenderedGeomSeq = curGeomSeq;
                trimIdleMemory();
            }
            WaitForSingleObject(wakeEvent_, INFINITE);
            continue;
        }

        // ---- Liquid Glass Mode ----
        const float dpiScale  = static_cast<float>(s.dpi) / 96.0f;
        const int   basePadPx = std::max(20, static_cast<int>(std::lround(26.0f * dpiScale)));
        // Generous capture margin while dragging so rapid moves between live frames never clip out-of-bounds!
        const int   capPadPx  = isDragging ? std::max(88, static_cast<int>(std::lround(112.0f * dpiScale))) : basePadPx;

        HMONITOR   hMon     = MonitorFromRect(&curWinRect, MONITOR_DEFAULTTONEAREST);
        const bool ddaReady = EnsureDuplicationForMonitor(hMon);

        RECT monBounds = outputDesktopCoords_;
        if (!ddaReady || (monBounds.right <= monBounds.left)) {
            MONITORINFO mi{sizeof(MONITORINFO)};
            if (GetMonitorInfoW(hMon, &mi)) {
                monBounds = mi.rcMonitor;
            } else {
                monBounds = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
            }
        }

        UINT       capW    = 16;
        UINT       capH    = 16;
        const RECT capRect = computeCapRect(curWinRect, monBounds, capPadPx, capW, capH);

        // Harvest any pending non-blocking 1x1 GPU luminance readback (0ms GPU stall!)
        const bool lumaFlipped = TryHarvestGpuLumaSample(s);

        // =====================================================================
        // STEP 1 (DECOUPLED): Instant 0-lag UV re-projection when coordinates moved!
        // Uses the ALREADY-LIVE dynamic bgTex_/blurFullTex_ WITHOUT pausing capture!
        // =====================================================================
        const bool canReproj = canReprojectLiveBg(curWinRect, monBounds, basePadPx);
        if (geomMoved && canReproj && !s.dirtyConfig && uiCacheValid_ && !lumaFlipped) {
            const float rOffX = static_cast<float>(curWinRect.left - lastBgTexRect_.left);
            const float rOffY = static_cast<float>(curWinRect.top  - lastBgTexRect_.top);
            RenderFrameGpu(s, true, lastBgTexW_, lastBgTexH_, rOffX, rOffY,
                           /*allowLumaSample=*/true, nullptr, nullptr, /*skipBlurPasses=*/true);
            lastRenderedGeomSeq = curGeomSeq;
            lastMotionTick      = GetTickCount64();

            // On Path B, if a fresh live video capture happened < 14ms ago, wake instantly on next move
            // while still guaranteeing ~65Hz live video refresh when >= 14ms elapses!
            if (!ddaReady && (GetTickCount64() - lastLiveCaptureTick_) < 14ULL) {
                WaitForSingleObject(wakeEvent_, 4);
                continue;
            }
        } else if (!uiCacheValid_ || s.dirtyConfig || lumaFlipped || (geomMoved && !canReproj)) {
            // Need fresh backdrop (T=0, or dragged beyond cached margin) or UI/config/auto-ink rebuild
            bool needFreshBg = !hasBackdrop_ || (geomMoved && !canReproj);
            if (needFreshBg) {
                if (CaptureRegionalDiff(capRect, capW, capH, true, /*skipDiffCopy=*/false) >= 0) {
                    hasBackdrop_         = true;
                    lastBgTexRect_       = capRect;
                    lastBgTexW_          = capW;
                    lastBgTexH_          = capH;
                    bgBlurReady_         = false;
                    lastLiveCaptureTick_ = GetTickCount64();
                }
            }
            const bool  useExistingBlur = bgBlurReady_ && !s.dirtyConfig && canReprojectLiveBg(curWinRect, monBounds, basePadPx);
            const UINT  renderCapW      = hasBackdrop_ ? lastBgTexW_ : capW;
            const UINT  renderCapH      = hasBackdrop_ ? lastBgTexH_ : capH;
            const float renderOffX      = hasBackdrop_ ? static_cast<float>(curWinRect.left - lastBgTexRect_.left) : 0.0f;
            const float renderOffY      = hasBackdrop_ ? static_cast<float>(curWinRect.top  - lastBgTexRect_.top)  : 0.0f;
            const bool  allowSample     = geomMoved || s.dirtyConfig || !autoInkInitialized_;

            RenderFrameGpu(s, hasBackdrop_, renderCapW, renderCapH, renderOffX, renderOffY,
                           allowSample, nullptr, nullptr, /*skipBlurPasses=*/useExistingBlur);
            if (hasBackdrop_ && !useExistingBlur) {
                bgBlurReady_ = true;
            }
            lastRenderedGeomSeq = curGeomSeq;
            if (!trimmedAfterStartup && !isDragging) {
                trimIdleMemory();
            }
            if (lumaFlipped && !ddaReady && !isDragging) {
                WaitForSingleObject(wakeEvent_, 32);
                continue;
            }
        }

        // =====================================================================
        // STEP 2A: Hardware DXGI Desktop Duplication (ALWAYS LIVE, EVEN DURING DRAG!)
        // =====================================================================
        if (ddaReady && duplication_) {
            // Always size textures for the live latest window rect BEFORE acquiring the frame lock!
            const RECT liveRcPre = ReadLiveWindowRect();
            UINT       preW      = 16;
            UINT       preH      = 16;
            computeCapRect(liveRcPre, monBounds, capPadPx, preW, preH);
            EnsureCaptureTextures(preW, preH);

            DXGI_OUTDUPL_FRAME_INFO frameInfo{};
            ComPtr<IDXGIResource>   desktopRes;
            // Short 4ms timeout while dragging so coordinate updates are NEVER starved!
            const UINT acqTimeout = isDragging ? 4U : ((lumaPendingIdx_ >= 0) ? 16U : 250U);
            HRESULT    hr         = duplication_->AcquireNextFrame(acqTimeout, &frameInfo, &desktopRes);

            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                if (!trimmedAfterStartup && !isDragging) {
                    trimIdleMemory();
                }
                continue;
            }

            if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) {
                ReleaseDuplication();
                continue;
            }

            if (FAILED(hr)) {
                WaitForSingleObject(wakeEvent_, isDragging ? 8 : 100);
                continue;
            }

            // Re-read real-time latest atomic window rect right before copying!
            const RECT liveRcCopy = ReadLiveWindowRect();
            UINT       liveCapW   = 16;
            UINT       liveCapH   = 16;
            const RECT liveCapRc  = computeCapRect(liveRcCopy, monBounds, capPadPx, liveCapW, liveCapH);

            RECT capInOutput{
                liveCapRc.left   - outputDesktopCoords_.left,
                liveCapRc.top    - outputDesktopCoords_.top,
                liveCapRc.right  - outputDesktopCoords_.left,
                liveCapRc.bottom - outputDesktopCoords_.top
            };

            bool intersectsPill = !hasBackdrop_;
            if (!intersectsPill && frameInfo.TotalMetadataBufferSize > 0) {
                if (moveMetaBuf_.size() < frameInfo.TotalMetadataBufferSize) {
                    moveMetaBuf_.resize(frameInfo.TotalMetadataBufferSize);
                }
                UINT moveBytes = 0;
                if (SUCCEEDED(duplication_->GetFrameMoveRects(
                        static_cast<UINT>(moveMetaBuf_.size()),
                        reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(moveMetaBuf_.data()),
                        &moveBytes))) {
                    const UINT  moveCount = moveBytes / sizeof(DXGI_OUTDUPL_MOVE_RECT);
                    const auto* moves     = reinterpret_cast<const DXGI_OUTDUPL_MOVE_RECT*>(moveMetaBuf_.data());
                    for (UINT i = 0; i < moveCount; ++i) {
                        if (RectsIntersect(moves[i].DestinationRect, capInOutput)) {
                            intersectsPill = true;
                            break;
                        }
                    }
                }

                if (!intersectsPill) {
                    if (dirtyMetaBuf_.size() < frameInfo.TotalMetadataBufferSize) {
                        dirtyMetaBuf_.resize(frameInfo.TotalMetadataBufferSize);
                    }
                    UINT dirtyBytes = 0;
                    if (SUCCEEDED(duplication_->GetFrameDirtyRects(
                            static_cast<UINT>(dirtyMetaBuf_.size()),
                            reinterpret_cast<RECT*>(dirtyMetaBuf_.data()),
                            &dirtyBytes))) {
                        const UINT  dirtyCount = dirtyBytes / sizeof(RECT);
                        const auto* dirtyRects = reinterpret_cast<const RECT*>(dirtyMetaBuf_.data());
                        for (UINT i = 0; i < dirtyCount; ++i) {
                            if (RectsIntersect(dirtyRects[i], capInOutput)) {
                                intersectsPill = true;
                                break;
                            }
                        }
                    }
                }
            } else if (!intersectsPill && frameInfo.LastPresentTime.QuadPart != 0 && frameInfo.AccumulatedFrames > 0) {
                intersectsPill = true;
            }

            // ONLY perform GPU CopySubresourceRegion while holding the DDA frame lock!
            int  copyKind = 0;
            UINT copyW    = liveCapW;
            UINT copyH    = liveCapH;
            if (intersectsPill && desktopRes && capW_ == liveCapW && capH_ == liveCapH) {
                ComPtr<ID3D11Texture2D> desktopTex;
                if (SUCCEEDED(desktopRes.As(&desktopTex))) {
                    copyKind = CopyDesktopRegionFastInLock(desktopTex.Get(), capInOutput, liveCapW, liveCapH, copyW, copyH);
                }
            }

            // IMMEDIATELY release DWM desktop frame lock BEFORE any Map, Shader, Present, or Commit!
            desktopRes.Reset();
            duplication_->ReleaseFrame();

            bool copied = (copyKind == 1);
            if (copyKind == 2) {
                copied = UploadCrossAdapterStagingAfterUnlock(copyW, copyH);
            }

            if (copied) {
                hasBackdrop_         = true;
                lastBgTexRect_       = liveCapRc;
                lastBgTexW_          = liveCapW;
                lastBgTexH_          = liveCapH;
                lastLiveCaptureTick_ = GetTickCount64();

                SharedState latest;
                {
                    std::lock_guard<std::mutex> lock(stateMutex_);
                    latest = state_;
                    if (state_.dirtyUiContent) uiCacheValid_ = false;
                    state_.dirtyUiContent = false;
                    state_.dirtyConfig    = false;
                }
                const uint64_t postSeq = geomSeq_.load(std::memory_order_acquire);
                const RECT     postRc  = ReadLiveWindowRect();
                latest.windowRect      = postRc;
                latest.isDragging      = liveDragging_.load(std::memory_order_acquire);

                if (latest.visible && latest.cfg.renderMode == app::RenderMode::LiquidGlass) {
                    const float pOffX = static_cast<float>(postRc.left - liveCapRc.left);
                    const float pOffY = static_cast<float>(postRc.top  - liveCapRc.top);
                    RenderFrameGpu(latest, true, liveCapW, liveCapH, pOffX, pOffY, /*allowLumaSample=*/true);
                    bgBlurReady_        = true;
                    lastRenderedGeomSeq = postSeq;
                }
            }
            continue;
        }

        // =====================================================================
        // STEP 2B: Live Regional Diff Watch (Optimus DDA Fallback — ALWAYS LIVE!)
        // Runs BOTH when stationary AND while holding/dragging over video/GIFs!
        // =====================================================================
        if (lumaPendingIdx_ >= 0 && !isDragging) {
            WaitForSingleObject(wakeEvent_, 10);
            continue;
        }

        // Always capture around the real-time atomic window rect!
        const RECT liveRcB  = ReadLiveWindowRect();
        UINT       liveCapW = 16;
        UINT       liveCapH = 16;
        const RECT liveCapB = computeCapRect(liveRcB, monBounds, capPadPx, liveCapW, liveCapH);

        int             diffRes = CaptureRegionalDiff(liveCapB, liveCapW, liveCapH, !hasBackdrop_, /*skipDiffCopy=*/false);
        const ULONGLONG now     = GetTickCount64();
        if (diffRes >= 0) {
            lastLiveCaptureTick_ = now;
        }

        if (diffRes == 1) {
            hasBackdrop_   = true;
            lastBgTexRect_ = liveCapB;
            lastBgTexW_    = liveCapW;
            lastBgTexH_    = liveCapH;
            lastMotionTick = now;

            SharedState latest;
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                latest = state_;
                if (state_.dirtyUiContent) uiCacheValid_ = false;
                state_.dirtyUiContent = false;
                state_.dirtyConfig    = false;
            }
            const uint64_t postSeq = geomSeq_.load(std::memory_order_acquire);
            const RECT     postRc  = ReadLiveWindowRect();
            latest.windowRect      = postRc;
            latest.isDragging      = liveDragging_.load(std::memory_order_acquire);

            if (latest.visible && latest.cfg.renderMode == app::RenderMode::LiquidGlass) {
                const float pOffX = static_cast<float>(postRc.left - liveCapB.left);
                const float pOffY = static_cast<float>(postRc.top  - liveCapB.top);
                RenderFrameGpu(latest, true, liveCapW, liveCapH, pOffX, pOffY, /*allowLumaSample=*/true);
                bgBlurReady_        = true;
                lastRenderedGeomSeq = postSeq;
            }

            if (latest.isDragging) {
                // During drag, wait on wakeEvent_ (instant <0.05ms wakeup if cursor moves, ~65Hz live video if held!)
                WaitForSingleObject(wakeEvent_, 14);
            } else {
                // Stationary video/scroll: sync directly to DWM's next composition frame!
                if (FAILED(DwmFlush())) {
                    WaitForSingleObject(wakeEvent_, 8);
                }
            }
        } else {
            const ULONGLONG idleMs = now - lastMotionTick;
            DWORD           waitMs = isDragging ? 14 : 12;
            if (!isDragging && idleMs > 900) {
                waitMs = 45; // Responsive <=45ms scroll start, 0% GPU on static desktop!
                if (!trimmedAfterStartup) {
                    trimIdleMemory();
                }
            }
            WaitForSingleObject(wakeEvent_, waitMs);
        }
    }

    if (mmHandle) {
        AvRevertMmThreadCharacteristics(mmHandle);
    }
}

} // namespace gfx
