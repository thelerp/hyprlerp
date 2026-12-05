#version 300 es
#define ALLOW_INCLUDES
#extension GL_ARB_shading_language_include : enable

#include "defines.h"

precision         highp float;
in vec2           v_texcoord;
uniform sampler2D tex;
#if USE_BLUR
uniform vec2      uvSize;
uniform vec2      uvOffset;
uniform sampler2D blurredBG;
uniform float     blurAlpha;
#include "blurShapes.glsl"
#if USE_LIQUID_FINISH
#include "liquidEffect.glsl"
#endif
#endif
#if USE_BLUR_MATTE
uniform sampler2D blurAlphaMatte;
#endif

uniform float alpha;
uniform vec4  liquidKey;

#if USE_DISCARD
uniform bool  discardOpaque;
uniform bool  discardAlpha;
uniform float discardAlphaValue;
#endif

#if USE_TINT
uniform vec3 tint;
#endif

#if USE_ROUNDING
uniform float radius;
uniform float roundingPower;
uniform vec2  topLeft;
uniform vec2  fullSize;
#include "rounding.glsl"
#else
const float radius        = 0.0;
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

vec4 sampleSurface(sampler2D s, vec2 uv) {
#if USE_ROUNDING
    vec2 dx        = dFdx(uv);
    vec2 dy        = dFdy(uv);
    vec2 texSize   = vec2(textureSize(s, 0));
    vec2 footprint = (abs(dx) + abs(dy)) * texSize;
    vec2 edgeDist  = min(gl_FragCoord.xy - topLeft, topLeft + fullSize - gl_FragCoord.xy);
    if (max(footprint.x, footprint.y) > 1.25 && min(edgeDist.x, edgeDist.y) > 1.0) {
        vec2 o1 = dx * 0.35 + dy * 0.12;
        vec2 o2 = -dx * 0.12 + dy * 0.35;
        return (texture(s, uv + o1) + texture(s, uv - o1) + texture(s, uv + o2) + texture(s, uv - o2)) * 0.25;
    }
#endif
    return texture(s, uv);
}

void main() {
#if USE_MOTION_BLUR
    vec4 pixColor = motionBlurSample(tex, motionPrevBox, motionCurrBox, motionSourceBox, motionSourceTexOrigin, motionSourceTexSize, motionSamples, USE_RGBA == 1);
#if USE_BLUR_MATTE
    float blurAlphaMask =
        clamp(motionBlurSample(blurAlphaMatte, motionPrevBox, motionCurrBox, motionSourceBox, motionSourceTexOrigin, motionSourceTexSize, motionSamples, true).r, 0.0, 1.0);
#endif
#else
#if USE_RGBA
    vec4 pixColor = sampleSurface(tex, v_texcoord);
#else
    vec4 pixColor = vec4(sampleSurface(tex, v_texcoord).rgb, 1.0);
#endif
#if USE_BLUR_MATTE
    float blurAlphaMask = clamp(texture(blurAlphaMatte, v_texcoord).r, 0.0, 1.0);
#endif
#endif

    float shapeAlpha  = pixColor.a;
    float keyCoverage = 0.0;
    if (liquidKey.a > 0.0 && pixColor.a >= 3.0 / 255.0) {
        vec3  kCol    = liquidKey.rgb / liquidKey.a;
        float cMin    = min(pixColor.r, min(pixColor.g, pixColor.b));
        float cMax    = max(pixColor.r, max(pixColor.g, pixColor.b));
        bool  matched = false;
        if ((cMax - cMin) <= 3.0 / 255.0) {
            float avg  = (pixColor.r + pixColor.g + pixColor.b) / 3.0;
            float kAvg = (kCol.r + kCol.g + kCol.b) / 3.0;
            float estFg, keyA;
            vec3  fgCol;
            if (avg >= pixColor.a * kAvg - 1.5 / 255.0) {
                estFg = clamp((avg - pixColor.a * kAvg) / max(1.0 - kAvg, 1e-4), 0.0, pixColor.a);
                keyA  = pixColor.a - estFg;
                fgCol = vec3(estFg);
            } else {
                keyA  = clamp(avg / max(kAvg, 1e-4), 0.0, pixColor.a);
                estFg = pixColor.a - keyA;
                fgCol = vec3(0.0);
            }
            if (keyA >= 2.5 / 255.0 && keyA <= liquidKey.a * (1.0 - estFg) + 0.004) {
                float cov   = clamp(keyA / max(liquidKey.a * (1.0 - estFg), 1e-4), 0.0, 1.0);
                keyCoverage = clamp((cov - estFg) / max(1.0 - estFg, 1e-4), 0.0, 1.0);
                pixColor    = vec4(fgCol, estFg);
                matched     = true;
            }
        }
        if (!matched && pixColor.a >= liquidKey.a - 0.004) {
            float fgA = clamp((pixColor.a - liquidKey.a) / max(1.0 - liquidKey.a, 1e-4), 0.0, 1.0);
            vec3  lo  = (1.0 - fgA) * liquidKey.rgb - vec3(2.5 / 255.0);
            vec3  hi  = vec3(fgA) + (1.0 - fgA) * liquidKey.rgb + vec3(2.5 / 255.0);
            if (all(greaterThanEqual(pixColor.rgb, lo)) && all(lessThanEqual(pixColor.rgb, hi))) {
                vec3 fgRGB  = clamp(pixColor.rgb - (1.0 - fgA) * liquidKey.rgb, vec3(0.0), vec3(fgA));
                pixColor    = vec4(fgRGB, fgA);
                keyCoverage = 1.0;
            }
        }
    }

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
                          maxLuminance, dstMaxLuminance, dstRefLuminance, srcRefLuminance, tonemapMode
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
    float shapeCoverage = hasBlurShapes ? blurShapeCoverage(gl_FragCoord.xy) : 1.0;
#if USE_LIQUID_FINISH
    float liquidScale = liquidUvScale > 0.0 ? liquidUvScale : 1.0;
    vec2  liquidUV    = blurUV * liquidScale;
    vec2  liquidDx    = dFdx(liquidUV);
    vec2  liquidDy    = dFdy(liquidUV);
    vec4  cachedLiquidCol = vec4(0.0);
    bool  hasCachedLiquid = false;
#endif
#if USE_BLUR_MATTE
    float pixBlurAlphaMask = hasBlurShapes ? blurAlphaMask * blurAlpha * shapeCoverage : (liquidKey.a > 0.0 ? blurAlphaMask * blurAlpha * keyCoverage : blurAlphaMask * blurAlpha);
#if USE_DISCARD
    if (!hasBlurShapes && discardAlpha && liquidKey.a <= 0.0 && pixColor.a <= discardAlphaValue)
        pixBlurAlphaMask = 0.0;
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
#if USE_DISCARD
    float pixBlurAlphaMask = (hasBlurShapes ? shapeCoverage : (liquidKey.a > 0.0 ? keyCoverage : (discardAlpha && pixColor.a <= discardAlphaValue ? 0.0 : 1.0))) * blurAlpha;
#else
    float pixBlurAlphaMask = (hasBlurShapes ? shapeCoverage : (liquidKey.a > 0.0 ? keyCoverage : 1.0)) * blurAlpha;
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
        cachedLiquidCol = liquidEffect(blurredBG, liquidUV, liquidDx, liquidDy);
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
    float mirrorBlurAlphaMask = hasBlurShapes ? blurAlphaMask * blurAlpha * shapeCoverage : (liquidKey.a > 0.0 ? blurAlphaMask * blurAlpha * keyCoverage : blurAlphaMask * blurAlpha);
#if USE_DISCARD
    if (!hasBlurShapes && discardAlpha && liquidKey.a <= 0.0 && mirrorColor.a <= discardAlphaValue)
        mirrorBlurAlphaMask = 0.0;
#endif
    vec4  blurredMirrorColor = texture(blurredBG, blurUV);
#if USE_BLUR_PROPORTIONAL
    float t                  = 1.0 - pixColor.a;
    float blurredMirrorAlpha = 1.0 - t * t * t;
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
#if USE_DISCARD
        float mirrorBlurAlphaMask = (hasBlurShapes ? shapeCoverage : (liquidKey.a > 0.0 ? keyCoverage : (discardAlpha && mirrorColor.a <= discardAlphaValue ? 0.0 : 1.0))) * blurAlpha;
#else
        float mirrorBlurAlphaMask = (hasBlurShapes ? shapeCoverage : (liquidKey.a > 0.0 ? keyCoverage : 1.0)) * blurAlpha;
#endif
#if USE_BLUR_PROPORTIONAL
        float t                  = 1.0 - pixColor.a;
        float blurredMirrorAlpha = 1.0 - t * t * t;
#else
        float blurredMirrorAlpha = 1.0;
#endif
        float mirrorBlurBgAlpha  = (1.0 - mirrorColor.a) * mirrorBlurAlphaMask * blurredMirrorAlpha;
#if USE_LIQUID_FINISH
        if (mirrorBlurBgAlpha > 1e-4) {
            vec4 blurredMirrorColor = hasCachedLiquid ? cachedLiquidCol : liquidEffect(blurredBG, liquidUV, liquidDx, liquidDy);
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
