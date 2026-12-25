#version 300 es
#define ALLOW_INCLUDES
#extension GL_ARB_shading_language_include : enable

#include "defines.h"

#ifndef USE_GENIE_WARP
#define USE_GENIE_WARP 0
#endif

#ifndef USE_LIQUID_KEY
#define USE_LIQUID_KEY 0
#endif

#ifndef USE_LIQUID_SHARP
#define USE_LIQUID_SHARP 0
#endif

#if USE_EXTERNAL
#extension GL_OES_EGL_image_external_essl3 : require
#endif

precision         highp float;
in vec2           v_texcoord;
#if USE_EXTERNAL
uniform samplerExternalOES tex;
#else
uniform sampler2D tex;
#endif
#if USE_BLUR
uniform vec2      uvSize;
uniform vec2      uvOffset;
uniform sampler2D blurredBG;
uniform float     blurAlpha;
#include "blurShapes.glsl"
#if USE_LIQUID_FINISH
#if USE_LIQUID_SHARP
uniform sampler2D liquidSharpTex;
#endif
#include "liquidEffect.glsl"
#endif
#endif
#if USE_BLUR_MATTE
uniform sampler2D blurAlphaMatte;
#endif

uniform float alpha;
#if USE_LIQUID_KEY
uniform vec4  liquidKey;
#endif

#if USE_DISCARD
uniform bool  discardOpaque;
uniform bool  discardAlpha;
uniform float discardAlphaValue;
#endif

#if USE_TINT
uniform vec3 tint;
#endif

#if USE_ROUNDING
uniform vec4  radius;
uniform float roundingPower;
uniform vec2  topLeft;
uniform vec2  fullSize;
#include "rounding.glsl"
#else
const vec4  radius        = vec4(0.0);
const float roundingPower = 2.0;
#endif

#if USE_MOTION_BLUR
uniform vec4  motionPrevBox;
uniform vec4  motionCurrBox;
uniform vec4  motionSourceBox;
uniform vec2  motionSourceTexOrigin;
uniform vec2  motionSourceTexSize;
uniform int   motionSamples;
#include "motion_blur.glsl"
#endif

#if USE_GENIE_WARP
uniform vec3 genieWarpFunnel;
uniform vec4 genieWarpEdges;
uniform vec4 genieWarpBounds;
#endif

#if USE_GENIE_BLUR
uniform vec4 genieUVRect;
uniform vec3 genieVel;
#endif

#if USE_CM
const int sourceTF = SOURCE_TF;
const int targetTF = TARGET_TF;

#if USE_TONEMAP || USE_SDR_MOD
uniform mat3 targetPrimariesXYZ;
#else
const mat3 targetPrimariesXYZ = mat3(0.0);
#endif

#include "CM.glsl"
#endif

layout(location = 0) out vec4 fragColor;
#if USE_MIRROR
layout(location = 1) out vec4 mirrorColor;
#endif

#include "downscaleAA.glsl"
#if USE_LIQUID_KEY
#include "liquidKey.glsl"
#endif

#if USE_EXTERNAL
vec4 sampleSurface(samplerExternalOES s, vec2 uv) {
#else
vec4 sampleSurface(sampler2D s, vec2 uv) {
#endif
#if USE_DOWNSCALE_AA && USE_ROUNDING
    return sampleDownscaleAA(s, uv, topLeft, fullSize);
#else
    return texture(s, uv);
#endif
}

void main() {
#if USE_GENIE_WARP
    float genieS     = clamp(genieWarpFunnel.x * v_texcoord.y + genieWarpFunnel.y, 0.0, 1.0);
    float geniePull  = genieWarpFunnel.z * (0.5 - 0.5 * cos(3.14159265359 * genieS));
    float genieLeft  = mix(genieWarpEdges.x, genieWarpEdges.z, geniePull);
    float genieRight = mix(genieWarpEdges.y, genieWarpEdges.w, geniePull);
    float genieColT  = (v_texcoord.x - genieLeft) / max(genieRight - genieLeft, 1e-5);
    float genieRawU  = mix(genieWarpEdges.x, genieWarpEdges.y, genieColT);
    float genieFw    = max(fwidth(genieRawU), 1e-5);
    float genieEdgeA = smoothstep(genieWarpBounds.x - genieFw * 0.5, genieWarpBounds.x + genieFw * 0.5, genieRawU) *
        (1.0 - smoothstep(genieWarpBounds.y - genieFw * 0.5, genieWarpBounds.y + genieFw * 0.5, genieRawU));
    float genieTexU = (clamp(genieRawU, genieWarpBounds.x, genieWarpBounds.y) - genieWarpBounds.z) * genieWarpBounds.w;
    vec2  texUV     = vec2(clamp(genieTexU, 0.0, 1.0), v_texcoord.y);
#else
    vec2  texUV = v_texcoord;
#endif

#if USE_MOTION_BLUR
    vec4 pixColor = motionBlurSample(tex, motionPrevBox, motionCurrBox, motionSourceBox, motionSourceTexOrigin, motionSourceTexSize, motionSamples, USE_RGBA == 1);
#if USE_BLUR_MATTE
    float blurAlphaMask =
        clamp(motionBlurSample(blurAlphaMatte, motionPrevBox, motionCurrBox, motionSourceBox, motionSourceTexOrigin, motionSourceTexSize, motionSamples, true).r, 0.0, 1.0);
#endif
#elif USE_GENIE_BLUR
    vec2  genieUVNorm = clamp((texUV - genieUVRect.xy) / max(genieUVRect.zw - genieUVRect.xy, vec2(1e-5)), 0.0, 1.0);
    float genieXSide  = genieUVNorm.x * 2.0 - 1.0;
    vec2  genieV      = vec2((genieVel.y + genieVel.z * genieXSide) * genieUVNorm.y, genieVel.x);
    vec2  geniePixV   = genieV * vec2(textureSize(tex, 0));
    float geniePixLen = length(geniePixV);
    vec4  pixColor;
    if (geniePixLen < 1.5) {
        pixColor = texture(tex, clamp(texUV, genieUVRect.xy, genieUVRect.zw));
#if !USE_RGBA
        pixColor.a = 1.0;
#endif
    } else {
#if !USE_EXTERNAL
        float genieBias = clamp(log2(max(1.0, geniePixLen * (0.65 / 5.0))), 0.0, 1.8);
#endif
        vec4 genieAcc = vec4(0.0);
        for (int i = 0; i < 5; ++i) {
            float t   = float(i - 2) * 0.2;
            float w   = 1.0 - abs(t) * 1.5;
            vec2  uv  = texUV - genieV * t;
            vec2  inB = step(genieUVRect.xy, uv) * step(uv, genieUVRect.zw);
#if USE_EXTERNAL
            vec4  s   = texture(tex, clamp(uv, genieUVRect.xy, genieUVRect.zw));
#else
            vec4  s   = texture(tex, clamp(uv, genieUVRect.xy, genieUVRect.zw), genieBias);
#endif
#if !USE_RGBA
            s.a = 1.0;
#endif
            genieAcc += s * (w * inB.x * inB.y);
        }
        pixColor = genieAcc * (1.0 / 3.2);
    }
#if USE_GENIE_WARP
    pixColor *= genieEdgeA;
#endif
#else
#if USE_RGBA
    vec4 pixColor = sampleSurface(tex, texUV);
#else
    vec4 pixColor = vec4(sampleSurface(tex, texUV).rgb, 1.0);
#endif
#if USE_GENIE_WARP
    pixColor *= genieEdgeA;
#endif
#if USE_BLUR_MATTE
    float blurAlphaMask = clamp(texture(blurAlphaMatte, texUV).r, 0.0, 1.0);
#endif
#endif

    float shapeAlpha  = pixColor.a;
#if USE_LIQUID_KEY
    float keyCoverage = liquidKey.a > 0.0 ? applyLiquidKey(pixColor, liquidKey) : 0.0;
#else
    const float keyCoverage = 0.0;
#endif

#if USE_DISCARD && !USE_BLUR
    if (discardOpaque && pixColor.a * alpha == 1.0)
        discard;

    if (discardAlpha && shapeAlpha <= discardAlphaValue)
        discard;
#endif

#if USE_CM
#if USE_MIRROR
    vec4[2] pixColors =
#else
    pixColor =
#endif
        doColorManagement(pixColor, alpha, sourceTF, targetTF, convertMatrix, srcTFRange, dstTFRange, 0.0
#if USE_ICC
                          ,
                          iccLut3D, iccLutSize
#else
#if USE_TONEMAP || USE_SDR_MOD
                          ,
                          targetPrimariesXYZ
#endif
#if USE_TONEMAP
                          ,
                          maxLuminance, dstMaxLuminance, dstRefLuminance, tonemapMode
#endif
#if USE_SDR_MOD
                          ,
                          sdrSaturation, sdrBrightnessMultiplier
#endif
#endif
        );
#endif
#if USE_MIRROR
#if USE_CM
    pixColor    = pixColors[0];
    mirrorColor = pixColors[1];
#else
    mirrorColor = pixColor;
#endif
#endif

#if USE_TINT
    pixColor.rgb = pixColor.rgb * tint;
#endif

#if !USE_CM
    pixColor *= alpha;
#endif
#if USE_BLUR
#if USE_MOTION_BLUR
    vec2 blurUV = gl_FragCoord.xy / vec2(textureSize(blurredBG, 0));
#else
    vec2 blurUV = v_texcoord * uvSize + uvOffset;
#endif
    bool  hasBlurShapes = blurShapeCount > 0;
    int   bestShapeIdx  = -1;
    float minShapeSd    = 1e9;
    vec2  bestShapeGrad = vec2(0.0);
    float shapeCoverage = 1.0;
    bool  hasPreShape   = false;
    if (hasBlurShapes) {
#if !USE_MIRROR
        if (pixColor.a < 0.9999) {
            shapeCoverage = blurShapeCoverageAndBestGrad(gl_FragCoord.xy, bestShapeIdx, minShapeSd, bestShapeGrad);
            hasPreShape   = true;
        } else {
            shapeCoverage = 0.0;
        }
#else
        shapeCoverage = blurShapeCoverageAndBestGrad(gl_FragCoord.xy, bestShapeIdx, minShapeSd, bestShapeGrad);
        hasPreShape   = true;
#endif
    }
#if USE_LIQUID_FINISH
    float liquidScale = liquidUvScale > 0.0 ? liquidUvScale : 1.0;
    vec2  liquidUV    = blurUV * liquidScale;
    vec2  liquidDx    = dFdx(liquidUV);
    vec2  liquidDy    = dFdy(liquidUV);
    vec4  cachedLiquidCol = vec4(0.0);
    bool  hasCachedLiquid = false;
#endif
#if USE_BLUR_MATTE
#if USE_LIQUID_KEY
    float pixBlurAlphaMask = hasBlurShapes ? blurAlphaMask * blurAlpha * shapeCoverage : (liquidKey.a > 0.0 ? blurAlphaMask * blurAlpha * keyCoverage : blurAlphaMask * blurAlpha);
#if USE_DISCARD
    if (!hasBlurShapes && discardAlpha && liquidKey.a <= 0.0 && pixColor.a <= discardAlphaValue)
        pixBlurAlphaMask = 0.0;
#endif
#else
    float pixBlurAlphaMask = hasBlurShapes ? blurAlphaMask * blurAlpha * shapeCoverage : blurAlphaMask * blurAlpha;
#if USE_DISCARD
    if (!hasBlurShapes && discardAlpha && pixColor.a <= discardAlphaValue)
        pixBlurAlphaMask = 0.0;
#endif
#endif
    vec4  blurredPixColor = texture(blurredBG, blurUV);
#if USE_BLUR_PROPORTIONAL
    float t               = 1.0 - pixColor.a;
    float blurredPixAlpha = 1.0 - t * t * t;
#else
    float blurredPixAlpha = 1.0;
#endif
    float pixBlurBgAlpha  = (1.0 - pixColor.a) * pixBlurAlphaMask * blurredPixAlpha;
    pixColor += blurredPixColor * pixBlurBgAlpha;
#else
#if USE_BLUR_MASK
    float maskAlpha = clamp(pixColor.a, 0.0, 1.0);
    if (maskAlpha <= 0.0)
        discard;
    vec4 blurredPixColor = texture(blurredBG, blurUV);
    pixColor             = vec4(blurredPixColor.rgb * maskAlpha, maskAlpha);
#else
#if USE_BLUR_ALPHA_MASK
    if (pixColor.a <= 0.0 && keyCoverage <= 0.0 && (!hasBlurShapes || shapeCoverage <= 0.0))
        discard;
#endif
#if USE_LIQUID_KEY
#if USE_DISCARD
    float pixBlurAlphaMask = (hasBlurShapes ? shapeCoverage : (liquidKey.a > 0.0 ? keyCoverage : (discardAlpha && pixColor.a <= discardAlphaValue ? 0.0 : 1.0))) * blurAlpha;
#else
    float pixBlurAlphaMask = (hasBlurShapes ? shapeCoverage : (liquidKey.a > 0.0 ? keyCoverage : 1.0)) * blurAlpha;
#endif
#else
#if USE_DISCARD
    float pixBlurAlphaMask = (hasBlurShapes ? shapeCoverage : (discardAlpha && pixColor.a <= discardAlphaValue ? 0.0 : 1.0)) * blurAlpha;
#else
    float pixBlurAlphaMask = (hasBlurShapes ? shapeCoverage : 1.0) * blurAlpha;
#endif
#endif
#if USE_BLUR_PROPORTIONAL
    float t               = 1.0 - pixColor.a;
    float blurredPixAlpha = 1.0 - t * t * t;
#else
    float blurredPixAlpha = 1.0;
#endif
    float pixBlurBgAlpha  = (1.0 - pixColor.a) * pixBlurAlphaMask * blurredPixAlpha;
#if USE_LIQUID_FINISH
    if (pixBlurBgAlpha > 1e-4) {
#if USE_LIQUID_SHARP
        cachedLiquidCol = liquidEffectDualWithShape(blurredBG, liquidSharpTex, true, liquidUV, liquidDx, liquidDy, hasPreShape, bestShapeIdx, minShapeSd, bestShapeGrad);
#else
        cachedLiquidCol = liquidEffectWithShape(blurredBG, liquidUV, liquidDx, liquidDy, hasPreShape, bestShapeIdx, minShapeSd, bestShapeGrad);
#endif
        hasCachedLiquid = true;
        pixColor += cachedLiquidCol * pixBlurBgAlpha;
    }
#else
    vec4  blurredPixColor = texture(blurredBG, blurUV);
    pixColor += blurredPixColor * pixBlurBgAlpha;
#endif
#endif
#endif
#endif
#if USE_ROUNDING && !USE_MOTION_BLUR
    pixColor = rounding(pixColor, radius, roundingPower, topLeft, fullSize);
#endif

    fragColor = pixColor;
#if USE_MIRROR
#if USE_TINT
    mirrorColor.rgb = mirrorColor.rgb * tint;
#endif

#if !USE_CM
    mirrorColor *= alpha;
#endif
#if USE_BLUR
#if USE_BLUR_MATTE
#if USE_LIQUID_KEY
    float mirrorBlurAlphaMask = hasBlurShapes ? blurAlphaMask * blurAlpha * shapeCoverage : (liquidKey.a > 0.0 ? blurAlphaMask * blurAlpha * keyCoverage : blurAlphaMask * blurAlpha);
#if USE_DISCARD
    if (!hasBlurShapes && discardAlpha && liquidKey.a <= 0.0 && mirrorColor.a <= discardAlphaValue)
        mirrorBlurAlphaMask = 0.0;
#endif
#else
    float mirrorBlurAlphaMask = hasBlurShapes ? blurAlphaMask * blurAlpha * shapeCoverage : blurAlphaMask * blurAlpha;
#if USE_DISCARD
    if (!hasBlurShapes && discardAlpha && mirrorColor.a <= discardAlphaValue)
        mirrorBlurAlphaMask = 0.0;
#endif
#endif
    vec4  blurredMirrorColor = texture(blurredBG, blurUV);
#if USE_BLUR_PROPORTIONAL
    float mirrorT            = 1.0 - mirrorColor.a;
    float blurredMirrorAlpha = 1.0 - mirrorT * mirrorT * mirrorT;
#else
    float blurredMirrorAlpha = 1.0;
#endif
    float mirrorBlurBgAlpha  = (1.0 - mirrorColor.a) * mirrorBlurAlphaMask * blurredMirrorAlpha;
    mirrorColor += blurredMirrorColor * mirrorBlurBgAlpha;
#else
#if USE_BLUR_MASK
    float mirrorMaskAlpha = clamp(mirrorColor.a, 0.0, 1.0);
    if (mirrorMaskAlpha > 0.0) {
        vec4 blurredMirrorColor = texture(blurredBG, blurUV);
        mirrorColor             = vec4(blurredMirrorColor.rgb * mirrorMaskAlpha, mirrorMaskAlpha);
    } else
        mirrorColor = vec4(0.0);
#else
#if USE_BLUR_ALPHA_MASK
    if (mirrorColor.a > 0.0 || keyCoverage > 0.0 || (hasBlurShapes && shapeCoverage > 0.0)) {
#endif
#if USE_LIQUID_KEY
#if USE_DISCARD
        float mirrorBlurAlphaMask = (hasBlurShapes ? shapeCoverage : (liquidKey.a > 0.0 ? keyCoverage : (discardAlpha && mirrorColor.a <= discardAlphaValue ? 0.0 : 1.0))) * blurAlpha;
#else
        float mirrorBlurAlphaMask = (hasBlurShapes ? shapeCoverage : (liquidKey.a > 0.0 ? keyCoverage : 1.0)) * blurAlpha;
#endif
#else
#if USE_DISCARD
        float mirrorBlurAlphaMask = (hasBlurShapes ? shapeCoverage : (discardAlpha && mirrorColor.a <= discardAlphaValue ? 0.0 : 1.0)) * blurAlpha;
#else
        float mirrorBlurAlphaMask = (hasBlurShapes ? shapeCoverage : 1.0) * blurAlpha;
#endif
#endif
#if USE_BLUR_PROPORTIONAL
        float mirrorT            = 1.0 - mirrorColor.a;
        float blurredMirrorAlpha = 1.0 - mirrorT * mirrorT * mirrorT;
#else
        float blurredMirrorAlpha = 1.0;
#endif
        float mirrorBlurBgAlpha  = (1.0 - mirrorColor.a) * mirrorBlurAlphaMask * blurredMirrorAlpha;
#if USE_LIQUID_FINISH
        if (mirrorBlurBgAlpha > 1e-4) {
#if USE_LIQUID_SHARP
            vec4 blurredMirrorColor = hasCachedLiquid
                ? cachedLiquidCol
                : liquidEffectDualWithShape(blurredBG, liquidSharpTex, true, liquidUV, liquidDx, liquidDy, hasPreShape, bestShapeIdx, minShapeSd, bestShapeGrad);
#else
            vec4 blurredMirrorColor = hasCachedLiquid ? cachedLiquidCol : liquidEffectWithShape(blurredBG, liquidUV, liquidDx, liquidDy, hasPreShape, bestShapeIdx, minShapeSd, bestShapeGrad);
#endif
            mirrorColor += blurredMirrorColor * mirrorBlurBgAlpha;
        }
#else
        vec4  blurredMirrorColor = texture(blurredBG, blurUV);
        mirrorColor += blurredMirrorColor * mirrorBlurBgAlpha;
#endif
#if USE_BLUR_ALPHA_MASK
    } else
        mirrorColor = vec4(0.0);
#endif
#endif
#endif
#endif
#if USE_ROUNDING && !USE_MOTION_BLUR
    mirrorColor = rounding(mirrorColor, radius, roundingPower, topLeft, fullSize);
#endif

#endif
}
