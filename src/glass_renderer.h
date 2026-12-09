#pragma once

#include "config.h"
#include "hp_hid.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <d3d11.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gfx {

// Shared geometry helper so Win32 hit-testing matches Direct2D lock button to the exact DIP
inline D2D1_RECT_F GetLockButtonRectDip(float dipW, float dipH) {
    const float btnSz    = 24.0f;
    const float rightPad = 9.0f;
    const float rowTop   = 29.0f;
    const float rowH     = (dipH - rowTop);
    const float x        = dipW - rightPad - btnSz;
    const float y        = rowTop + (rowH - btnSz) * 0.5f - 1.0f;
    return D2D1::RectF(x, y, x + btnSz, y + btnSz);
}

class LiquidGlassRenderer {
public:
    LiquidGlassRenderer();
    ~LiquidGlassRenderer();

    LiquidGlassRenderer(const LiquidGlassRenderer&) = delete;
    LiquidGlassRenderer& operator=(const LiquidGlassRenderer&) = delete;

    bool Initialize(HWND hwnd, const app::Config& initialCfg, UINT initialDpi);
    void Shutdown();

    void UpdateConfig(const app::Config& cfg);
    void UpdateBattery(const hp::BatteryStatus& status);
    void UpdateWindowGeometry(const RECT& screenRect, UINT dpi, bool isDragging, float expandProgress);
    void UpdateHoverState(bool lockHovered);
    void SetVisible(bool visible);
    void RequestRedraw();
    void NotifyDisplayChange();

    std::wstring GetGpuSummary() const;

private:
    struct SharedState {
        app::Config       cfg{};
        hp::BatteryStatus battery{};
        RECT              windowRect{0, 0, 88, 26};
        UINT              dpi            = 96;
        bool              visible        = true;
        bool              isDragging     = false;
        float             expandProgress = 0.0f;
        bool              lockHovered    = false;
        bool              dirtyUiContent = true; // Only true when D2D overlay bitmap needs rebuild!
        bool              dirtyGeom      = true; // Window moved / resized
        bool              dirtyConfig    = true; // Shader / render config changed
        bool              displayChanged = false;
    };

    bool CreateRenderDevice();
    bool CreateShaders();
    bool CreateSwapChainAndDComp(UINT width, UINT height, UINT dpi);
    bool EnsureUiOverlayTexture(UINT width, UINT height, UINT dpi);
    bool EnsureCaptureTextures(UINT capW, UINT capH);
    bool EnsureDuplicationForMonitor(HMONITOR hMon);
    void ReleaseDuplication();

    // Reusable GDI regional diff capture (zero per-frame allocs, WDA_EXCLUDEFROMCAPTURE-safe)
    bool EnsureReusableDib(UINT capW, UINT capH);
    void ReleaseReusableDib();
    // Returns: 1 = pixels changed & uploaded to bgTex_, 0 = identical (0% GPU!), -1 = capture failed
    int  CaptureRegionalDiff(const RECT& capRect, UINT capW, UINT capH, bool forceUpload, bool skipDiffCopy);

    // Zero-lag drag backdrop cache (captured once at drag start, released on drag end -> <5MB idle RAM)
    bool EnsureDragBackdropCache(HMONITOR hMon, const RECT& monBounds, float blurStrength);
    void ReleaseDragBackdropCache();

    // Fast GPU-only copy while holding DXGI DDA frame lock (NEVER calls Map/Flush before ReleaseFrame!)
    // Returns: 1 = copied directly to bgTex_ (same adapter), 2 = copied to cross-adapter staging (upload after ReleaseFrame), 0 = failed
    int  CopyDesktopRegionFastInLock(ID3D11Texture2D* desktopTex, const RECT& srcRectInOutput,
                                     UINT capW, UINT capH, UINT& outCopyW, UINT& outCopyH);
    // Called strictly AFTER duplication_->ReleaseFrame() on cross-adapter systems (non-blocking Map)
    bool UploadCrossAdapterStagingAfterUnlock(UINT copyW, UINT copyH);

    // GPU 1x1 Backdrop Luminance Auto-Ink helpers (double-buffered ping-pong staging, strict DO_NOT_WAIT)
    bool EnsureLumaTargets();
    bool ResolveEffectiveBlackInk(const SharedState& s) const;
    bool TryHarvestGpuLumaSample(const SharedState& s);

    // Rebuilds cached offscreen GPU texture ONLY when UI content (battery/ink/expand/hover/size) changes
    void RebuildUiOverlayTexture(const SharedState& s);

    // Pure GPU render pass (Zero Direct2D CPU work during drag & video playback!)
    void RenderFrameGpu(const SharedState& s, bool hasBackdrop, UINT capW, UINT capH,
                        float capOffX, float capOffY, bool allowLumaSample,
                        ID3D11ShaderResourceView* sharpOverride = nullptr,
                        ID3D11ShaderResourceView* blurOverride = nullptr,
                        bool skipBlurPasses = false);

    void WorkerLoop();

    HWND   hwnd_      = nullptr;
    HANDLE wakeEvent_ = nullptr;

    mutable std::mutex stateMutex_;
    SharedState        state_{};
    std::atomic<bool>  running_{false};
    std::thread        worker_;

    // GPU identity info
    mutable std::mutex infoMutex_;
    std::wstring       renderAdapterName_;
    std::wstring       captureAdapterName_;
    bool               zeroCopyDda_               = false;
    bool               usingRegionalDiffFallback_ = false;
    LUID               renderAdapterLuid_{};

    // Primary Render Device (High-Performance NVIDIA GPU)
    Microsoft::WRL::ComPtr<IDXGIFactory6>          dxgiFactory_;
    Microsoft::WRL::ComPtr<ID3D11Device>           renderDevice_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext>    renderCtx_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1>        swapChain_;
    Microsoft::WRL::ComPtr<IDXGISwapChain2>        swapChain2_;
    HANDLE                                         frameLatencyWaitable_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> backBufferRtv_;

    // DirectComposition
    Microsoft::WRL::ComPtr<IDCompositionDevice>    dcompDevice_;
    Microsoft::WRL::ComPtr<IDCompositionTarget>    dcompTarget_;
    Microsoft::WRL::ComPtr<IDCompositionVisual>    dcompVisual_;

    // GPU-Cached Offscreen Direct2D UI Overlay Texture (bound to Pixel Shader slot t2)
    UINT                                            uiTexW_   = 0;
    UINT                                            uiTexH_   = 0;
    UINT                                            uiTexDpi_ = 96;
    bool                                            uiCacheValid_ = false;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>         uiOverlayTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> uiOverlaySrv_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1>            d2dUiBitmap_;

    // Direct2D & DirectWrite (invoked ONLY on UI state changes, never during drag!)
    Microsoft::WRL::ComPtr<ID2D1Factory1>          d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1Device>            d2dDevice_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext>     d2dCtx_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush>   brushPrimary_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush>   brushHalo_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush>   brushSoft_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush>   brushCutout_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush>   brushChargingGreen_;
    Microsoft::WRL::ComPtr<IDWriteFactory>         dwriteFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>      textFormatSemiBold_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>      textFormatBold_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>      textFormatChargingPill_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>      textFormatDetailTitle_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>      textFormatDetailSub_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>      textFormatBadge_;

    // Precompiled HLSL Pipeline Objects
    Microsoft::WRL::ComPtr<ID3D11VertexShader>     vsFullscreen_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>      psKawaseDown_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>      psKawaseUp_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>      psLiquidGlass_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>      psMinimalFrost_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>      psAvgLuma_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState>     linearClampSampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer>           cbBlur_;
    Microsoft::WRL::ComPtr<ID3D11Buffer>           cbGlass_;

    // Offscreen Backdrop & Dual Kawase Blur Targets
    UINT                                            swapW_   = 0;
    UINT                                            swapH_   = 0;
    UINT                                            swapDpi_ = 96;
    UINT                                            capW_    = 0;
    UINT                                            capH_    = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>         bgTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> bgSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>         blurHalfTex_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView>  blurHalfRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> blurHalfSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>         blurFullTex_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView>  blurFullRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> blurFullSrv_;

    // GPU 1x1 Average Luminance Readback Targets (Double-Buffered Ping-Pong Staging, strict DO_NOT_WAIT)
    Microsoft::WRL::ComPtr<ID3D11Texture2D>         lumaRtTex_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView>  lumaRtv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>         lumaStagingTex_[2];
    int                                             lumaWriteIdx_       = 0;
    int                                             lumaPendingIdx_     = -1;
    ULONGLONG                                       lastLumaSampleTick_ = 0;
    bool                                            autoInkInitialized_ = false;
    bool                                            autoInkIsBlack_     = true;
    bool                                            resetAutoInkFlag_   = false;

    // DXGI Desktop Duplication
    HMONITOR                                        currentMonitor_ = nullptr;
    RECT                                            outputDesktopCoords_{};
    Microsoft::WRL::ComPtr<ID3D11Device>            captureDevice_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext>     captureCtx_;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication>  duplication_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>         captureStagingTex_[2];
    int                                             captureStagingWriteIdx_ = 0;
    int                                             captureStagingReadIdx_  = -1;
    UINT                                            stagingW_ = 0;
    UINT                                            stagingH_ = 0;
    std::vector<uint8_t>                            moveMetaBuf_;
    std::vector<uint8_t>                            dirtyMetaBuf_;
    bool                                            ddaUnsupportedOnMonitor_ = false;
    ULONGLONG                                       lastDdaRetryTick_        = 0;

    // Reusable GDI DIB for Regional Diff Fallback & Active Drag Capture
    HDC                                             dibMemDc_  = nullptr;
    HBITMAP                                         dibBmp_    = nullptr;
    HGDIOBJ                                         dibOldObj_ = nullptr;
    void*                                           dibBits_   = nullptr;
    UINT                                            dibW_      = 0;
    UINT                                            dibH_      = 0;
    std::vector<uint8_t>                            prevDiffPixels_;
    RECT                                            lastDiffCapRect_{};
    bool                                            hasBackdrop_ = false;

    // Zero-lag drag monitor backdrop cache (exists ONLY during active drag)
    bool                                             dragCacheValid_ = false;
    HMONITOR                                         dragCacheMon_   = nullptr;
    RECT                                             dragCacheRect_{};
    UINT                                             dragCacheW_     = 0;
    UINT                                             dragCacheH_     = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>          dragBgTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> dragBgSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>          dragBlurTex_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView>   dragBlurRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> dragBlurSrv_;
};

} // namespace gfx
