// ============================================================================
// HP Creator 2.4G Mouse Battery Monitor v1.2 - Liquid Glass HLSL Shaders (SM 5.0)
// Upgrades in v1.2:
//   - Light Mode: STRICTLY 0.0 gray/white interior wash (100% pure crystal clear)
//   - Convex Lens Optical Magnification (1.05x .. 1.12x) + nonlinear SDF rim refraction
//   - GPU-side Porter-Duff SrcOver compositing of cached D2D UI texture (t2)
//     for zero CPU D2D redraws during drag & video playback!
// ============================================================================

cbuffer BlurParams : register(b0) {
    float2 gTexelSize;     // 1.0 / srcTextureSize
    float  gBlurOffset;    // Kawase offset radius
    float  gPad0;
};

cbuffer GlassParams : register(b0) {
    float2 gWindowSize;    // Swapchain size in physical pixels
    float2 gCaptureSize;   // Padded capture texture size in physical pixels
    float2 gCaptureOffset; // Offset of window top-left inside capture texture (px)
    float  gDpiScale;      // Physical px / DIPs (e.g., 1.0, 1.25, 1.5, 2.0)
    float  gRefractStr;    // User refraction strength (0.6 Subtle, 1.0 Balanced, 1.45 Vivid)
    float  gBlurMix;       // Blur blend factor
    float  gHasBackdrop;   // 1.0 if real desktop texture available, 0.0 fallback
    float  gThemeMode;     // 0.0 = Dark translucent, 1.0 = Light 100% pure crystal clear
    float  gCornerDip;     // Target corner radius in DIPs
    float  gExpandProg;    // 0.0 = collapsed pill, 1.0 = expanded card
    float  gHasUiOverlay;  // 1.0 if cached D2D UI texture is bound to t2
    float2 gPad1;
};

Texture2D    gSharpBg     : register(t0);
Texture2D    gBlurBg      : register(t1);
Texture2D    gUiOverlay   : register(t2);
SamplerState gLinearClamp : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

// Fullscreen triangle (zero vertex buffer overhead)
VSOut VS_Fullscreen(uint vid : SV_VertexID) {
    VSOut o;
    float2 p = float2((vid == 1) ? 3.0 : -1.0, (vid == 2) ? -3.0 : 1.0);
    o.pos = float4(p, 0.0, 1.0);
    o.uv  = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
    return o;
}

// Dual Kawase Downsample (5 taps)
float4 PS_KawaseDown(VSOut i) : SV_Target {
    float2 hs = gTexelSize * (0.5 + gBlurOffset);
    float3 sum = gSharpBg.Sample(gLinearClamp, i.uv).rgb * 4.0;
    sum += gSharpBg.Sample(gLinearClamp, i.uv + float2(-hs.x, -hs.y)).rgb;
    sum += gSharpBg.Sample(gLinearClamp, i.uv + float2( hs.x, -hs.y)).rgb;
    sum += gSharpBg.Sample(gLinearClamp, i.uv + float2(-hs.x,  hs.y)).rgb;
    sum += gSharpBg.Sample(gLinearClamp, i.uv + float2( hs.x,  hs.y)).rgb;
    return float4(sum * 0.125, 1.0);
}

// Dual Kawase Upsample (8 taps)
float4 PS_KawaseUp(VSOut i) : SV_Target {
    float2 hp = gTexelSize * (0.5 + gBlurOffset);
    float3 sum = 0.0;
    sum += gSharpBg.Sample(gLinearClamp, i.uv + float2(-hp.x * 2.0, 0.0)).rgb;
    sum += gSharpBg.Sample(gLinearClamp, i.uv + float2(-hp.x,  hp.y)).rgb * 2.0;
    sum += gSharpBg.Sample(gLinearClamp, i.uv + float2(0.0,  hp.y * 2.0)).rgb;
    sum += gSharpBg.Sample(gLinearClamp, i.uv + float2( hp.x,  hp.y)).rgb * 2.0;
    sum += gSharpBg.Sample(gLinearClamp, i.uv + float2( hp.x * 2.0, 0.0)).rgb;
    sum += gSharpBg.Sample(gLinearClamp, i.uv + float2( hp.x, -hp.y)).rgb * 2.0;
    sum += gSharpBg.Sample(gLinearClamp, i.uv + float2(0.0, -hp.y * 2.0)).rgb;
    sum += gSharpBg.Sample(gLinearClamp, i.uv + float2(-hp.x, -hp.y)).rgb * 2.0;
    return float4(sum / 12.0, 1.0);
}

// Exact analytical Rounded Box / Capsule SDF (in physical pixels)
float SdfRoundedBox(float2 p, float2 halfExtents, float radius) {
    float2 q = abs(p) - (halfExtents - radius);
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;
}

// Analytical outward unit normal of the Rounded Box SDF
float2 GradRoundedBox(float2 p, float2 halfExtents, float radius) {
    const float eps = 0.5;
    float dx = SdfRoundedBox(p + float2(eps, 0.0), halfExtents, radius)
             - SdfRoundedBox(p - float2(eps, 0.0), halfExtents, radius);
    float dy = SdfRoundedBox(p + float2(0.0, eps), halfExtents, radius)
             - SdfRoundedBox(p - float2(0.0, eps), halfExtents, radius);
    float2 g = float2(dx, dy);
    float len = length(g);
    return (len > 1e-4) ? (g / len) : float2(0.0, -1.0);
}

float Luma(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

// Premultiplied Porter-Duff SrcOver: cached GPU D2D UI over glass backdrop
float4 CompositeUiOver(float4 glassPremul, float2 uv) {
    if (gHasUiOverlay < 0.5) return glassPremul;
    float4 ui = gUiOverlay.Sample(gLinearClamp, uv);
    float3 outRgb = ui.rgb + glassPremul.rgb * (1.0 - ui.a);
    float  outA   = ui.a + glassPremul.a * (1.0 - ui.a);
    return float4(saturate(outRgb), saturate(outA));
}

// Main Liquid Glass Optical Composer (v1.2: Convex Lens Magnification + Pure Clear Light Mode)
float4 PS_LiquidGlass(VSOut i) : SV_Target {
    float2 fragPx  = i.uv * gWindowSize;
    float2 center  = gWindowSize * 0.5;
    float2 p       = fragPx - center;

    // Reserve a crisp 1.75 DIP outer margin for AA + soft floating elevation shadow
    float  margin  = 1.75 * gDpiScale;
    float2 halfExt = max(center - margin, float2(2.0, 2.0));
    float  radius  = min(halfExt.y, gCornerDip * gDpiScale);

    float  d       = SdfRoundedBox(p, halfExt, radius);
    float  edgeAA  = max(0.75, 0.65 * gDpiScale);
    float  inside  = smoothstep(edgeAA, -edgeAA, d);

    float  isLight = step(0.5, gThemeMode);
    float  dShadow = SdfRoundedBox(p - float2(0.0, 0.95 * gDpiScale), halfExt, radius);
    float  shadStr = lerp(0.28, 0.18, isLight);
    float  shadowA = (1.0 - inside) * exp(-max(dShadow, 0.0) * (1.35 / gDpiScale)) * shadStr;
    if (inside < 0.001) {
        return CompositeUiOver(float4(0.0, 0.0, 0.0, shadowA), i.uv);
    }

    // Distance inward from capsule boundary (>= 0 inside)
    float  depthIn   = max(-d, 0.0);
    float  rimWidth  = min(radius * 0.96, 11.0 * gDpiScale);
    float  tRim      = saturate(1.0 - depthIn / max(rimWidth, 1.0)); // 1 at rim, 0 at flat core

    // =========================================================================
    // 1. CONVEX LENS MAGNIFICATION (1.05x .. 1.12x) + NONLINEAR RIM REFRACTION
    // =========================================================================
    // Pull sampling coordinates smoothly toward capsule center so content underneath
    // appears magnified like a real convex liquid-glass water droplet:
    //   0.6x Subtle -> ~1.05x, 1.0x Balanced -> ~1.085x, 1.45x Vivid -> ~1.12x
    float  magFactor   = 1.0 + clamp(0.085 * gRefractStr, 0.03, 0.14);
    // Dome weight: strongest magnification in the curved center, blending into steep rim bend
    float2 magOffsetPx = p * (1.0 / magFactor - 1.0);

    // Nonlinear Snell edge meniscus bending along analytical SDF outward normal
    float  lensSlope   = pow(tRim, 1.55);
    float2 outwardN    = GradRoundedBox(p, halfExt, radius);
    float  rimBendPx   = 9.2 * gDpiScale * gRefractStr;
    float2 rimOffsetPx = -outwardN * lensSlope * rimBendPx;

    float2 baseBgUv    = (gCaptureOffset + fragPx) / gCaptureSize;
    float2 totalDispUv = (magOffsetPx + rimOffsetPx) / gCaptureSize;

    // Prismatic chromatic dispersion concentrated along the curved glass rim (R < G < B)
    float  caSpread    = (0.018 + 0.22 * lensSlope) * gRefractStr;
    float2 uvR         = saturate(baseBgUv + totalDispUv * (1.0 - caSpread));
    float2 uvG         = saturate(baseBgUv + totalDispUv);
    float2 uvB         = saturate(baseBgUv + totalDispUv * (1.0 + caSpread));

    float3 refracted;
    if (gHasBackdrop > 0.5) {
        // Light mode stays ultra-clear crystal with delicate optical blur; rim is razor-sharp lens
        float baseBlur   = lerp(gBlurMix * 0.72, gBlurMix * 0.34, isLight);
        float blurWeight = saturate(baseBlur * (1.0 - 0.78 * pow(tRim, 1.25)));

        float3 sharpRgb = float3(
            gSharpBg.Sample(gLinearClamp, uvR).r,
            gSharpBg.Sample(gLinearClamp, uvG).g,
            gSharpBg.Sample(gLinearClamp, uvB).b
        );
        float3 blurRgb = float3(
            gBlurBg.Sample(gLinearClamp, uvR).r,
            gBlurBg.Sample(gLinearClamp, uvG).g,
            gBlurBg.Sample(gLinearClamp, uvB).b
        );
        refracted = lerp(sharpRgb, blurRgb, blurWeight);
    } else {
        float gGrad = saturate(0.5 - p.y / (gWindowSize.y * 1.1));
        refracted = lerp(float3(0.08, 0.10, 0.14), float3(0.18, 0.22, 0.28), gGrad);
    }

    float  bgLum = Luma(refracted);
    float3 glassCol;

    // Directional Fresnel key (top-left) + bounce (bottom-right) for razor-thin glass edge specular
    float2 keyDir    = normalize(float2(-0.30, -0.95));
    float2 fillDir   = normalize(float2( 0.34,  0.94));
    float  keySpec   = saturate(dot(outwardN, keyDir));
    float  fillSpec  = saturate(dot(outwardN, fillDir));
    // Hairline specular strictly hugging the outer ~1.1 DIP glass boundary (zero interior haze)
    float  hairline  = exp(-abs(depthIn - 0.55 * gDpiScale) * (2.25 / gDpiScale));

    if (isLight > 0.5) {
        // === LIGHT MODE v1.2: 100% PURE CRYSTAL CLEAR (tintMix = 0.0, wash = 0.0) ===
        glassCol = refracted;

        // Strictly razor-thin optical edge Fresnel highlight (zero interior gray/white veil!)
        float rimSpec = hairline * (0.22 + 0.64 * pow(keySpec, 1.5) + 0.26 * pow(fillSpec, 2.0));
        glassCol     += float3(1.0, 1.0, 1.0) * rimSpec * lerp(0.92, 0.70, bgLum);

        // Ultra-fine 0.9 DIP refractive outer glass edge contour on very bright backgrounds
        float outerContour = smoothstep(0.95 * gDpiScale, 0.0, depthIn) * 0.14 * smoothstep(0.55, 0.96, bgLum);
        glassCol          *= (1.0 - outerContour);
    } else {
        // === DARK MODE v1.2: Ultra-Translucent Crystal Obsidian ===
        float3 darkCrystal = float3(0.025, 0.035, 0.060);
        float  tintMix     = lerp(0.05, 0.15, smoothstep(0.32, 0.92, bgLum));
        glassCol           = lerp(refracted, darkCrystal, tintMix);

        float rimSpec = hairline * (0.24 + 0.58 * pow(keySpec, 1.5) + 0.22 * pow(fillSpec, 2.0));
        glassCol     += float3(0.97, 0.99, 1.0) * rimSpec * lerp(0.90, 0.72, bgLum);

        float outerBevel = smoothstep(1.05 * gDpiScale, 0.0, depthIn) * 0.15 * smoothstep(0.52, 0.96, bgLum);
        glassCol        *= (1.0 - outerBevel);
    }

    float  glassAlpha = inside;
    float3 outRgb     = saturate(glassCol) * glassAlpha;
    float  outA       = saturate(glassAlpha + shadowA * (1.0 - glassAlpha));
    return CompositeUiOver(float4(outRgb, outA), i.uv);
}

// Power-saving static frosted capsule (zero capture, 0% idle GPU, Dual-Theme + Cached UI)
float4 PS_MinimalFrost(VSOut i) : SV_Target {
    float2 fragPx  = i.uv * gWindowSize;
    float2 center  = gWindowSize * 0.5;
    float2 p       = fragPx - center;

    float  margin  = 1.75 * gDpiScale;
    float2 halfExt = max(center - margin, float2(2.0, 2.0));
    float  radius  = min(halfExt.y, gCornerDip * gDpiScale);

    float  d       = SdfRoundedBox(p, halfExt, radius);
    float  edgeAA  = max(0.75, 0.65 * gDpiScale);
    float  inside  = smoothstep(edgeAA, -edgeAA, d);

    float  isLight = step(0.5, gThemeMode);
    float  dShadow = SdfRoundedBox(p - float2(0.0, 0.95 * gDpiScale), halfExt, radius);
    float  shadowA = (1.0 - inside) * exp(-max(dShadow, 0.0) * (1.30 / gDpiScale)) * 0.22;
    if (inside < 0.001) {
        return CompositeUiOver(float4(0.0, 0.0, 0.0, shadowA), i.uv);
    }

    float  depthIn  = max(-d, 0.0);
    float2 outwardN = GradRoundedBox(p, halfExt, radius);
    float  yNorm    = p.y / max(halfExt.y, 1.0);
    float  hairline = exp(-abs(depthIn - 0.60 * gDpiScale) * (2.0 / gDpiScale));
    float  keySpec  = saturate(dot(outwardN, normalize(float2(-0.28, -0.96))));

    float3 baseCol;
    float  alpha;
    if (isLight > 0.5) {
        baseCol = float3(0.98, 0.99, 1.0);
        // Ultra-airy crystal glass edge with minimal interior tint
        alpha   = inside * (0.14 + 0.36 * hairline * (0.4 + 0.6 * keySpec));
    } else {
        baseCol = lerp(float3(0.08, 0.10, 0.14), float3(0.14, 0.17, 0.22), smoothstep(0.85, -0.85, yNorm));
        baseCol += float3(0.96, 0.98, 1.0) * hairline * (0.24 + 0.40 * keySpec);
        alpha   = inside * 0.62;
    }

    float outA = saturate(alpha + shadowA * (1.0 - alpha));
    return CompositeUiOver(float4(saturate(baseCol) * alpha, outA), i.uv);
}

// GPU 1x1 Core Text-Region WCAG Linear Average Pass (v1.7)
// Samples strictly the central 65% text region (excluding distorted rim) and converts
// each tap from sRGB -> linear light (C^2.2) before averaging so CPU computes exact WCAG L_lin.
float4 PS_AvgBackdrop1x1(VSOut i) : SV_Target {
    float2 uvMin    = gCaptureOffset / max(gCaptureSize, float2(1.0, 1.0));
    float2 uvSpan   = gWindowSize / max(gCaptureSize, float2(1.0, 1.0));
    float2 coreMin  = uvMin + uvSpan * 0.175;
    float2 coreSpan = uvSpan * 0.65;

    float3 linSum = 0.0;
    [unroll]
    for (int y = 0; y < 4; ++y) {
        float fy = (float(y) + 0.5) * 0.25;
        [unroll]
        for (int x = 0; x < 4; ++x) {
            float fx    = (float(x) + 0.5) * 0.25;
            float2 uv   = saturate(coreMin + coreSpan * float2(fx, fy));
            float3 srgb = saturate(gBlurBg.Sample(gLinearClamp, uv).rgb);
            linSum     += pow(max(srgb, 1e-5), 2.2);
        }
    }
    return float4(saturate(linSum * 0.0625), 1.0);
}
