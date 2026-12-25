#ifndef ALLOW_INCLUDES
#define ALLOW_INCLUDES
#extension GL_ARB_shading_language_include : enable
#endif

#include "blurShapes.glsl"

uniform sampler2D liquidSdf;
uniform vec4      liquidSdfRect;
uniform vec4      liquidShapeExtent;
uniform vec4      liquidShapeRadius;
uniform float     liquidBezel;
uniform float     liquidThickness;
uniform float     liquidDispersion;
uniform float     liquidTint;
uniform vec3      liquidTintColor;
uniform float     liquidSaturation;
uniform float     liquidDark;
uniform float     liquidRim;
uniform float     liquidSplay;
uniform float     liquidUvScale;
uniform float     liquidPxScale;
uniform float     liquidGrain;
uniform float     liquidStrength;
uniform float     liquidStyle; // 0 = Regular (Dark/Light adaptive), 1 = Clear (Dock), 2 = Control (Control Center)
uniform vec2      liquidLightDir;
uniform vec3      liquidPointer;

const vec2 liquidDefaultLight = vec2(0.0, -1.0);

struct LiquidOpticalParams {
    float ovalization;
    float innerAmtDp;
    float innerHeightDp;
    float outerAmtDp;
    float outerHeightDp;
    float refDist0;
    float refDist1;
    float refOpacity;
    float blurFillDarken;
    float maxSharp;
    float earlyDp;
    bool  isClear;
    bool  isControl;
    bool  isLightRegular;
};

// ── Math & Color Utilities ──

float liquidHash(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

vec3 liquidUnpremul(vec4 c) {
    return clamp(c.rgb / max(c.a, 1e-3), vec3(0.0), vec3(4.0));
}

// Quarter-circle displacement profile: amount at depth=0, smoothly 0 at depth=height.
float liquidQc(float depthDp, float amountDp, float heightDp) {
    if (heightDp <= 1e-4)
        return 0.0;
    float t = clamp(depthDp / heightDp, 0.0, 1.0);
    return amountDp * (1.0 - sqrt(clamp(t * (2.0 - t), 0.0, 1.0)));
}

// Degree-5 Gaussian CDF approximation for analytic inner ring shadow falloff.
float liquidGaussianCdf(float x) {
    float t  = clamp(0.25 * x + 0.5, 0.0, 1.0) * 4.0 - 2.0;
    float t2 = t * t;
    return (((0.00295448 * t2 - 0.0344543) * t2 + 0.168213) * t2 - 0.560546) * t + 0.5;
}

// BT.709 YCC tone & saturation composite: algebraic identity Y' + sat * (RGB - Y) (exact to 7 digits).
vec3 liquidYccComposite(vec3 rgb, float whitePt, float blackPt, float sat, vec4 fillCol) {
    float y      = dot(rgb, vec3(0.21260, 0.71520, 0.07220));
    float y2     = (whitePt - blackPt) * y + blackPt;
    vec3  outRgb = vec3(y2) + (rgb - vec3(y)) * sat;
    return outRgb * (1.0 - fillCol.a) + fillCol.rgb * fillCol.a;
}

// Saturation-preserving luminance headroom compression.
vec3 liquidMaxLumaCompress(vec3 rgb, float maxLumaComp) {
    if (maxLumaComp <= 1e-4)
        return rgb;
    float L = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
    float f = clamp(1.0 - L * maxLumaComp, 0.0, 1.0);
    return mix(vec3(f * L), f * rgb, 1.0 + 0.30 * (1.0 - f));
}

// Saturation-boosting rim color matrix.
vec3 liquidVibrantRim(vec3 bg) {
    vec3 v = vec3(
         2.6705 * bg.r - 1.1088 * bg.g - 0.1117 * bg.b + 0.05,
        -0.3295 * bg.r + 1.8914 * bg.g - 0.1119 * bg.b + 0.05,
        -0.3297 * bg.r - 1.1084 * bg.g + 2.8881 * bg.b + 0.05
    );
    return clamp(v, 0.0, 1.25);
}

vec3 liquidApplyGrain(vec3 col) {
    if (liquidGrain > 1e-4)
        col += (liquidHash(gl_FragCoord.xy) + liquidHash(gl_FragCoord.xy * 1.7 + 17.0) - 1.0) * liquidGrain;
    return col;
}

// ── Geometry Helpers (reusing canonical blurSupercircleSdf from blurShapes.glsl) ──

vec2 liquidOvalizeNormal(vec2 gRaw, vec2 p, vec2 halfSz, float ovalization) {
    vec2  ovalV   = vec2(p.x, p.y * halfSz.x / max(halfSz.y, 1.0));
    float ovalL   = length(ovalV);
    vec2  ovalN   = ovalL > 1e-4 ? (ovalV / ovalL) : gRaw;
    vec2  blended = mix(gRaw, ovalN, clamp(ovalization, 0.0, 1.0));
    float bLen    = length(blended);
    return bLen > 1e-4 ? (blended / bLen) : gRaw;
}

void liquidRoundedRectSdf(vec4 ext, vec4 radii, vec2 pos, float minDist,
                          out float depthPx, out vec2 gRaw) {
    vec2  halfSz = 0.5 * ext.zw;
    vec2  p      = pos - (ext.xy + halfSz);
    vec2  row    = mix(radii.xy, radii.wz, step(0.0, p.y));
    float r      = clamp(mix(row.x, row.y, step(0.0, p.x)), 0.0, min(halfSz.x, halfSz.y));
    vec2  sgn    = vec2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);

    float sd;
    vec2  gAbs;
    blurSupercircleSdf(abs(p), halfSz, r, blurContinuousArg2(halfSz, r), sd, gAbs);
    gRaw    = gAbs * sgn;
    depthPx = max(-sd, minDist);
}

// ── Material Stages ──

float liquidEarlyDp(float minDimDp, bool isControl, bool isClear) {
    return (isControl || isClear) ? 26.0 : max(55.0 * clamp(minDimDp / 200.0, 0.14, 1.0) + 1.0, 21.5);
}

LiquidOpticalParams liquidResolveParams(float minDimDp, float strength) {
    LiquidOpticalParams p;
    p.isClear        = (liquidStyle > 0.5 && liquidStyle < 1.5);
    p.isControl      = (liquidStyle >= 1.5);
    p.isLightRegular = (!p.isClear && !p.isControl && liquidDark <= 0.5);

    float sizeFrac  = clamp(minDimDp / 200.0, 0.14, 1.0);
    p.earlyDp       = liquidEarlyDp(minDimDp, p.isControl, p.isClear);
    float heightCap = clamp(minDimDp * 0.32 / 20.0, 0.28, 1.0);
    float tileFrac  = clamp(minDimDp / 180.0, 0.26, 1.0);

    if (p.isControl) {
        p.ovalization    = 0.28;
        p.innerAmtDp     = -mix(58.0, 80.0, tileFrac) * strength;
        p.innerHeightDp  =  mix(18.0, 21.0, tileFrac);
        p.outerAmtDp     =  mix(18.0, 30.0, tileFrac) * strength;
        p.outerHeightDp  =  mix(10.0, 16.0, tileFrac);
        p.refDist0       = -15.0 * clamp(minDimDp / 60.0, 0.65, 1.15);
        p.refDist1       = -1.0;
        p.refOpacity     = 0.36;
        p.blurFillDarken = 0.0;
        p.maxSharp       = 0.14;
    } else if (p.isClear) {
        p.ovalization    = 0.34;
        p.innerAmtDp     = -mix(24.0, 64.0, tileFrac) * strength;
        p.innerHeightDp  =  mix(12.5, 20.0, tileFrac);
        p.outerAmtDp     =  40.0 * sizeFrac * strength;
        p.outerHeightDp  =  25.0 * sizeFrac;
        p.refDist0       = -8.0 * heightCap;
        p.refDist1       = -1.0;
        p.refOpacity     = 0.24;
        p.blurFillDarken = 0.0;
        p.maxSharp       = 0.58;
    } else {
        p.ovalization    = 0.30;
        p.innerAmtDp     = -mix(28.0, 64.0, tileFrac) * strength;
        p.innerHeightDp  =  mix(13.0, 20.0, tileFrac);
        p.outerAmtDp     =  50.0 * sizeFrac * strength;
        p.outerHeightDp  =  40.0 * sizeFrac;
        p.refDist0       = -8.0 * heightCap;
        p.refDist1       = -1.0;
        p.refOpacity     = 0.42;
        p.blurFillDarken = liquidDark > 0.5 ? 0.35 : 0.15;
        p.maxSharp       = p.isLightRegular ? 0.18 : 0.24;
    }
    return p;
}

vec3 liquidApplyFaceMatrix(vec3 refracted, out float luma) {
    luma         = dot(refracted, vec3(0.2126, 0.7152, 0.0722));
    float sdrL   = clamp(luma, 0.0, 1.0);
    bool  isClr  = (liquidStyle > 0.5 && liquidStyle < 1.5);
    bool  isCtrl = (liquidStyle >= 1.5);

    if (isCtrl) {
        vec3  comp    = liquidMaxLumaCompress(refracted, 0.12);
        float blackPt = mix(0.065, 0.085, smoothstep(0.35, 0.85, sdrL));
        float effSat  = clamp(max(liquidSaturation, 1.28), 1.0, 1.42);
        return clamp(liquidYccComposite(comp, 0.84, blackPt, effSat, vec4(1.0, 1.0, 1.0, 0.035)), 0.0, 1.25);
    }

    if (isClr) {
        float brightBg = smoothstep(0.60, 0.94, sdrL);
        float whitePt  = mix(1.04, 0.96, brightBg);
        float blackPt  = mix(0.03, 0.08, brightBg);
        vec4  fillCol  = vec4(0.95, 0.96, 0.98, mix(0.02, 0.14, brightBg));
        return clamp(liquidYccComposite(refracted, whitePt, blackPt, clamp(liquidSaturation, 1.0, 1.22), fillCol), 0.0, 1.25);
    }

    if (liquidDark > 0.5) {
        vec3  comp  = liquidMaxLumaCompress(refracted, 0.25);
        float fillA = clamp(liquidTint * 0.68, 0.22, 0.54);
        return clamp(liquidYccComposite(comp, 0.68, 0.08, clamp(liquidSaturation, 1.0, 1.26), vec4(liquidTintColor, fillA)), 0.0, 1.20);
    }

    float fillA = clamp(liquidTint * 0.60 + 0.12 * (1.0 - sdrL), 0.22, 0.52);
    return clamp(liquidYccComposite(refracted, 1.03, 0.24, clamp(liquidSaturation, 1.0, 1.30), vec4(liquidTintColor, fillA)), 0.0, 1.15);
}

vec4 liquidTinted(vec4 c) {
    float luma;
    vec3  col = liquidApplyFaceMatrix(liquidUnpremul(c), luma);
    return vec4(max(col, 0.0) * c.a, c.a);
}

vec4 liquidFlatInterior(sampler2D bgTex, vec2 uv) {
    vec4  c = texture(bgTex, uv);
    float luma;
    vec3  col = liquidApplyGrain(liquidApplyFaceMatrix(liquidUnpremul(c), luma));
    return vec4(max(col, 0.0) * c.a, c.a);
}

vec2 liquidRefractedUV(vec2 baseUV, vec2 dp, vec2 dx, vec2 dy, vec2 uvMin, vec2 uvMax) {
    return clamp(baseUV + dp.x * dx + dp.y * dy, uvMin, uvMax);
}

vec4 liquidSampleDual(sampler2D blurTex, sampler2D sharpBgTex, vec2 uv, float sharpMix) {
    vec4 cb = texture(blurTex, uv);
    if (sharpMix <= 1e-3)
        return cb;
    return mix(cb, texture(sharpBgTex, uv), sharpMix);
}

vec3 liquidApplyRingShadow(vec3 col, vec2 gRaw, float depthDp, float strength, LiquidOpticalParams p) {
    if (p.isClear || depthDp > 21.5)
        return col;
    // First-order SDF projection along outward normal avoids a redundant per-pixel supercircle SDF evaluation.
    float dRingDp = -depthDp - 3.0 * gRaw.y;
    // Both liquidGaussianCdf terms clamp identically to 0.0 once (dRingDp + 4.0) * (0.70710678 / 5.0) <= -2.0.
    if (dRingDp <= -18.15)
        return col;
    float ringOpacity = p.isControl ? 0.065 : (p.isLightRegular ? 0.05 : 0.06);
    float ringRadius  = 5.0;
    float ringStroke  = 4.0;
    float invR        = 0.70710678 / ringRadius;
    float ringBand    = clamp(liquidGaussianCdf(dRingDp * invR) - liquidGaussianCdf((dRingDp + ringStroke) * invR), 0.0, 1.0);
    float ringA       = ringBand * ringOpacity * strength * smoothstep(0.55, 1.45, depthDp);
    return col * (1.0 - ringA);
}

vec3 liquidApplyKeyFillRim(vec3 col, vec2 gRaw, float depthDp, float dpScale, float pxScale,
                           float strength, LiquidOpticalParams p) {
    // Trough (<8.5 dp), razorLip (<2.5 dp), and highlight shoulder (<9.5 dp) all decay below 1e-4 beyond 9.5 dp.
    if (depthDp > 9.5)
        return col;

    float rim = clamp(liquidRim, 0.0, 2.0) * strength;
    vec2  lt  = dot(liquidLightDir, liquidLightDir) > 1e-4 ? liquidLightDir : liquidDefaultLight;

    float dp           = dot(lt, gRaw);
    // Precomputed cos(1.32) / cos(1.309) and 1 / (1 - cos) to avoid per-pixel SFU cos() + division.
    float spreadCos    = p.isClear ? 0.24817545 : 0.25881606;
    float invSpreadDen = p.isClear ? 1.3300974 : 1.3491927;
    vec2  rawLobes     = clamp((vec2(dp, -dp) - vec2(spreadCos)) * invSpreadDen, 0.0, 1.0);
    vec2  curvLobes    = rawLobes / (vec2(1.0) + vec2(0.40) * (vec2(1.0) - rawLobes));
    float dirLit       = clamp(curvLobes.x + curvLobes.y, 0.0, 1.0);

    // Subtle recessed bevel wall on unlit flanks just inside the outer rim.
    float unlitRaw = clamp(1.0 - dirLit * 1.45, 0.0, 1.0);
    if (depthDp > 0.55 && depthDp < 8.5 && unlitRaw > 1e-4) {
        float unlitFlank  = unlitRaw * sqrt(sqrt(unlitRaw));
        float troughRise  = smoothstep(0.55, 1.15, depthDp);
        float troughDecay = exp(-pow(max(depthDp - 1.20, 0.0) * 0.6451613, 1.30));
        float negH        = troughRise * troughDecay * unlitFlank * strength;
        float negBias     = p.isControl ? -0.115 : (p.isClear ? -0.065 : -0.055);
        col = max(col * (1.0 + (negBias * negH) * (3.0 - 2.0 * clamp(col, 0.0, 1.0))), vec3(0.0));
    }

    // Anti-aliased specular rim band + lit 12:00/6:00 Hermite highlight shoulder.
    float diagScale = max(abs(gRaw.x) + abs(gRaw.y), 1.0);
    float fwDp      = max(diagScale * 0.72 / dpScale, 0.40);
    float rimW      = max(mix(0.98, 1.48, dirLit), fwDp * 1.45);
    float tRim      = clamp(depthDp / rimW, 0.0, 1.0);
    float innerEdge = 1.0 - smoothstep(rimW - fwDp * 0.85, rimW + fwDp * 0.65, depthDp);
    float bandFall  = mix(innerEdge, 1.0 - smoothstep(0.0, 1.0, tRim), 0.72);
    float razorLip  = bandFall * innerEdge;
    float shoulder  = 0.0;
    if (dirLit > 1e-4 && depthDp > 0.02) {
        shoulder = smoothstep(0.02, 0.35, depthDp)
                 * exp(-pow(max(depthDp - 0.50, 0.0) * 0.5128205, 1.35))
                 * pow(dirLit, 1.35) * 0.24;
        col = col * (1.0 + (0.30 * shoulder * strength) * (3.0 - 2.0 * clamp(col, 0.0, 1.0)));
    }

    float flankRim = p.isControl ? 0.22 : (p.isClear ? 0.18 : 0.14);
    float rimMask  = razorLip * (flankRim + dirLit * (1.0 - flankRim)) + shoulder * 0.52;

    if (liquidPointer.z > 0.5 && razorLip > 1e-4) {
        vec2  pd = gl_FragCoord.xy - liquidPointer.xy;
        float pr = 110.0 * pxScale;
        rimMask += exp(-dot(pd, pd) / (pr * pr)) * razorLip * 0.28;
    }

    if (rimMask <= 1e-4)
        return col;

    vec3  rimCol  = mix(liquidVibrantRim(col), vec3(1.0), p.isControl ? 0.64 : (p.isLightRegular ? 0.70 : 0.52));
    float rimGain = p.isControl ? 0.96 : (p.isLightRegular ? 1.02 : (p.isClear ? 0.96 : 0.84));
    float rimAmt  = clamp(rimMask * rim * rimGain, 0.0, 0.95);
    vec3  lifted  = max(col, rimCol);
    return mix(col, lifted, rimAmt * 0.52) + rimCol * (rimAmt * 0.48) * (1.0 - clamp(col, 0.0, 1.0) * 0.30);
}

// Evaluates precomputed or on-demand blurShape SDF and returns:
// 0 = outside shape, 1 = flat interior (early out), 2 = active optical rim.
int liquidResolveBlurShape(bool hasPreShape, int preBestIdx, float preMinSd, vec2 preBestGrad,
                           float dpScale, float strength, bool isControl, bool isClear,
                           out float depthPx, out vec2 gRaw, out vec4 ovalExt, out float minDimDp) {
    depthPx  = 0.0;
    gRaw     = vec2(0.0);
    ovalExt  = vec4(0.0);
    minDimDp = 140.0;

    int   bestIdx  = preBestIdx;
    float minSd    = preMinSd;
    vec2  bestGrad = preBestGrad;
    if (!hasPreShape)
        blurShapeCoverageAndBestGrad(gl_FragCoord.xy, bestIdx, minSd, bestGrad);
    if (bestIdx < 0 || minSd > 1.25)
        return 0;

#if USE_BLUR_SHAPE_SINGLE
    vec4 ext    = blurShapeExtents[0];
    vec4 dimExt = ext;
#else
    vec4 ext    = blurShapeExtents[bestIdx];
    // When smooth-union metaball blending is active, anchor minDimDp to shape 0's row height for consistent optics.
    vec4 dimExt = (blurShapeBlend.x > 1e-4 || blurShapeBlend.y > 1e-4) ? blurShapeExtents[0] : ext;
#endif
    minDimDp = min(dimExt.z, dimExt.w) / dpScale;
    if (strength <= 1e-4 || (-minSd) > liquidEarlyDp(minDimDp, isControl, isClear) * dpScale)
        return 1;

    // Reuse SDF distance and outward gradient already computed during shape coverage.
    depthPx = max(-minSd, 0.001);
    gRaw    = bestGrad;
    ovalExt = ext;
    return 2;
}

// ── Main Entry Points ──

vec4 liquidEffectDualWithShape(sampler2D bgTex, sampler2D sharpBgTex, bool hasSharpTex, vec2 baseUV, vec2 dx, vec2 dy,
                               bool hasPreShape, int preBestIdx, float preMinSd, vec2 preBestGrad) {
    float uvScale  = liquidUvScale > 0.0 ? liquidUvScale : 1.0;
    float pxScale  = liquidPxScale > 0.0 ? liquidPxScale : 1.0;
    // liquidPixelScale(monitorScale) = monitorScale / 1.5, so dpScale = pxScale * 1.5 is physical px per logical dp.
    float dpScale  = max(pxScale * 1.5, 0.5);
    vec2  uvPad    = max(1.5 * (abs(dx) + abs(dy)), vec2(0.001));
    vec2  uvMin    = uvPad;
    vec2  uvMax    = vec2(uvScale) - uvPad;
    vec2  safeUV   = clamp(baseUV, uvMin, uvMax);
    float strength = clamp(liquidStrength, 0.0, 1.0);

    float depthPx    = 0.0;
    vec2  gRaw       = vec2(0.0);
    vec4  ovalExt    = vec4(0.0);
    float minDimDp   = 140.0;

    bool  isClear   = (liquidStyle > 0.5 && liquidStyle < 1.5);
    bool  isControl = (liquidStyle >= 1.5);
    float ovalInit  = isControl ? 0.28 : (isClear ? 0.34 : 0.30);

#if USE_BLUR_SHAPE_SINGLE
    // Compile-time single-shape specialization: strips JFA liquidSdf, liquidRoundedRectSdf,
    // and multi-shape loops so Intel iGPUs keep register pressure low enough for SIMD16.
    int shapeState = liquidResolveBlurShape(hasPreShape, preBestIdx, preMinSd, preBestGrad,
                                            dpScale, strength, isControl, isClear,
                                            depthPx, gRaw, ovalExt, minDimDp);
    if (shapeState == 0)
        return liquidTinted(texture(bgTex, safeUV));
    if (shapeState == 1)
        return liquidFlatInterior(bgTex, safeUV);
#else
    if (liquidSdfRect.z > 0.0 && liquidSdfRect.w > 0.0) {
        vec2 sdfUV = (gl_FragCoord.xy - liquidSdfRect.xy) / liquidSdfRect.zw;
        if (sdfUV.x < 0.0 || sdfUV.y < 0.0 || sdfUV.x > 1.0 || sdfUV.y > 1.0)
            return liquidTinted(texture(bgTex, safeUV));

        vec4 dist = textureLod(liquidSdf, sdfUV, 0.0);
        depthPx   = dist.g;
        if (depthPx <= 0.0 && dist.r <= 0.02)
            return liquidTinted(texture(bgTex, safeUV));

        minDimDp = min(liquidSdfRect.z, liquidSdfRect.w) / dpScale;
        gRaw     = length(dist.ba) > 1e-4 ? normalize(dist.ba) : vec2(0.0);
        ovalExt  = liquidSdfRect;
    } else if (blurShapeCount > 0) {
        int shapeState = liquidResolveBlurShape(hasPreShape, preBestIdx, preMinSd, preBestGrad,
                                                dpScale, strength, isControl, isClear,
                                                depthPx, gRaw, ovalExt, minDimDp);
        if (shapeState == 0)
            return liquidTinted(texture(bgTex, safeUV));
        if (shapeState == 1)
            return liquidFlatInterior(bgTex, safeUV);
    } else if (liquidShapeExtent.z > 0.0 && liquidShapeExtent.w > 0.0) {
        minDimDp = min(liquidShapeExtent.z, liquidShapeExtent.w) / dpScale;
        liquidRoundedRectSdf(liquidShapeExtent, liquidShapeRadius, gl_FragCoord.xy, 0.0, depthPx, gRaw);
        if (depthPx <= 0.0)
            return liquidTinted(texture(bgTex, safeUV));
        ovalExt = liquidShapeExtent;
    } else {
        return liquidTinted(texture(bgTex, safeUV));
    }
#endif

    LiquidOpticalParams p = liquidResolveParams(minDimDp, strength);

    float depthDp = depthPx / dpScale;
    if (strength <= 1e-4 || depthDp > p.earlyDp)
        return liquidFlatInterior(bgTex, safeUV);

    float dSigned  = -depthDp;
    float sizeFrac = clamp(minDimDp / 200.0, 0.14, 1.0);
    float sInDp    = liquidQc(depthDp, p.innerAmtDp, p.innerHeightDp);
    bool  needOval = (abs(sInDp) >= 0.01) || (p.refOpacity > 1e-4 && depthDp < -p.refDist0) || (!p.isControl && !p.isClear);
    vec2  g        = gRaw;
    if (needOval) {
        vec2 halfSz = 0.5 * ovalExt.zw;
        g           = liquidOvalizeNormal(gRaw, gl_FragCoord.xy - (ovalExt.xy + halfSz), halfSz, ovalInit);
    }

    float effDisp  = p.isControl ? 0.0 : clamp(liquidDispersion, 0.0, 0.5);
    float sharpMix = 0.0;
    float disperse = 0.0;
    if ((hasSharpTex || effDisp > 1e-4) && depthDp < p.innerHeightDp) {
        float lensWall = clamp(1.0 - depthDp / max(p.innerHeightDp, 1.0), 0.0, 1.0);
        if (lensWall > 1e-4) {
            if (hasSharpTex)
                sharpMix = clamp(pow(lensWall, 2.2) * p.maxSharp * strength, 0.0, 0.65);
            if (effDisp > 1e-4)
                disperse = effDisp * strength * pow(lensWall, 1.8);
        }
    }

    vec2  dispInPx = g * (sInDp * dpScale);
    vec3  innerRgb;
    float outAlpha;
    bool  sampledSafeUV = false;
    if (abs(sInDp) < 0.01) {
        vec4 c        = texture(bgTex, safeUV);
        innerRgb      = liquidUnpremul(c);
        outAlpha      = c.a;
        sampledSafeUV = true;
    } else if (disperse <= 1e-3 || dot(dispInPx, dispInPx) < 0.25) {
        vec4 c   = liquidSampleDual(bgTex, sharpBgTex, liquidRefractedUV(baseUV, dispInPx, dx, dy, uvMin, uvMax), sharpMix);
        innerRgb = liquidUnpremul(c);
        outAlpha = c.a;
    } else {
        float chSharp = min(sharpMix * 1.10, 0.70);
        vec4  s0      = liquidSampleDual(bgTex, sharpBgTex, liquidRefractedUV(baseUV, dispInPx * (1.0 - disperse), dx, dy, uvMin, uvMax), chSharp);
        vec4  s2      = liquidSampleDual(bgTex, sharpBgTex, liquidRefractedUV(baseUV, dispInPx, dx, dy, uvMin, uvMax), sharpMix);
        vec4  s4      = liquidSampleDual(bgTex, sharpBgTex, liquidRefractedUV(baseUV, dispInPx * (1.0 + disperse), dx, dy, uvMin, uvMax), chSharp);
        innerRgb      = vec3(liquidUnpremul(s0).r, liquidUnpremul(s2).g, liquidUnpremul(s4).b);
        outAlpha      = s2.a;
    }

    if (p.blurFillDarken > 1e-4 && !sampledSafeUV) {
        vec3 bfRgb = liquidUnpremul(texture(bgTex, safeUV));
        innerRgb   = mix(innerRgb, min(innerRgb, bfRgb), p.blurFillDarken * strength);
    }

    vec3 refracted = innerRgb;
    if (p.refOpacity > 1e-4 && depthDp < -p.refDist0) {
        float refMix = clamp((dSigned - p.refDist0) / max(p.refDist1 - p.refDist0, 1e-4), 0.0, 1.0) * p.refOpacity * strength;
        if (refMix > 1e-3) {
            float sOutDp   = liquidQc(depthDp, p.outerAmtDp, p.outerHeightDp);
            vec2 dispOutPx = g * (sOutDp * dpScale);
            vec4 cOut      = liquidSampleDual(bgTex, sharpBgTex, liquidRefractedUV(baseUV, dispOutPx, dx, dy, uvMin, uvMax), min(sharpMix * 1.15, 0.70));
            refracted      = mix(innerRgb, liquidUnpremul(cOut), refMix);
        }
    }

    float luma;
    vec3  col = liquidApplyFaceMatrix(refracted, luma);

    if (!p.isControl && !p.isClear) {
        float bleedH   = 55.0 * sizeFrac;
        float bleedAmt = liquidQc(depthDp, bleedH, bleedH);
        if (bleedAmt > 1e-3) {
            float bleedEnv  = bleedAmt / max(bleedH, 1.0);
            vec2  bleedPx   = g * (bleedAmt * dpScale);
            vec4  cBleed    = texture(bgTex, liquidRefractedUV(baseUV, bleedPx, dx, dy, uvMin, uvMax));
            vec3  bleedRgb  = liquidYccComposite(liquidUnpremul(cBleed), 0.75, 0.125, 1.10, vec4(0.0));
            float faceLuma  = clamp(dot(col, vec3(0.2125, 0.7154, 0.0721)), 0.0, 1.0);
            float bleedTerm = liquidDark > 0.5 ? (1.0 - faceLuma) : faceLuma;
            float bt2       = bleedTerm * bleedTerm;
            float bleedW    = (bt2 * bt2) * 0.24 * bleedEnv * strength;
            col             = mix(col, bleedRgb, clamp(bleedW, 0.0, 0.45));
        }
    }

    col = liquidApplyRingShadow(col, gRaw, depthDp, strength, p);
    col = liquidApplyKeyFillRim(col, gRaw, depthDp, dpScale, pxScale, strength, p);
    col = liquidApplyGrain(col);
    return vec4(max(col, 0.0) * outAlpha, outAlpha);
}

vec4 liquidEffectWithShape(sampler2D bgTex, vec2 baseUV, vec2 dx, vec2 dy, bool hasPreShape, int preBestIdx, float preMinSd, vec2 preBestGrad) {
    return liquidEffectDualWithShape(bgTex, bgTex, false, baseUV, dx, dy, hasPreShape, preBestIdx, preMinSd, preBestGrad);
}

vec4 liquidEffectDual(sampler2D bgTex, sampler2D sharpBgTex, vec2 baseUV, vec2 dx, vec2 dy) {
    return liquidEffectDualWithShape(bgTex, sharpBgTex, true, baseUV, dx, dy, false, -1, 1e9, vec2(0.0));
}
