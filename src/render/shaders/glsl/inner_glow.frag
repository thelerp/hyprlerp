#version 300 es
#define ALLOW_INCLUDES
#extension GL_ARB_shading_language_include : enable

#include "defines.h"

#ifndef USE_GRADIENT
#define USE_GRADIENT 0
#endif

precision     highp float;
in vec4       v_color;
in vec2       v_texcoord;

#if USE_CM && (USE_TONEMAP || USE_SDR_MOD)
uniform mat3  targetPrimariesXYZ;
#endif
uniform vec2  topLeft;
uniform vec2  bottomRight;
uniform vec2  fullSize;
uniform vec4  radius;
uniform float roundingPower;
uniform float range;
uniform float shadowPower;

#if USE_GRADIENT
// Gradients are in OkLabA!!!! {l, a, b, alpha}
uniform vec4  gradient[10];
uniform vec4  gradient2[10];
uniform int   gradientLength;
uniform int   gradient2Length;
uniform float angle;
uniform float angle2;
uniform float gradientLerp;
#endif
uniform float alpha;

#if USE_CM
const int     sourceTF = SOURCE_TF;
const int     targetTF = TARGET_TF;
#include "CM.glsl"
#endif

#if USE_GRADIENT
#include "inner_glow.glsl"
#else
#include "rounding.glsl"

float innerGlowAlphaSolid(float distFromEdge, float r, float glowPower) {
    if (distFromEdge >= r)
        return 0.0;

    if (distFromEdge <= 0.0)
        return 1.0;

    float t = 1.0 - distFromEdge / r;
    if (glowPower == 1.0)
        return t;
    if (glowPower == 2.0)
        return t * t;
    if (glowPower == 3.0)
        return t * t * t;
    if (glowPower == 4.0) {
        float t2 = t * t;
        return t2 * t2;
    }
    return pow(t, glowPower);
}

float innerGlowSminSolid(float a, float b, float k) {
    float h = max(k - abs(a - b), 0.0) / k;
    return min(a, b) - h * h * h * k * (1.0 / 6.0);
}
#endif

layout(location = 0) out vec4 fragColor;
#if USE_MIRROR
layout(location = 1) out vec4 mirrorColor;
#endif
void main() {
    vec4 pixColor = v_color;
#if USE_GRADIENT
#if USE_MIRROR
    vec4[2] pixColors =
#else
    fragColor =
#endif
        getInnerGlow(pixColor, v_texcoord, radius, roundingPower, topLeft, fullSize, range, shadowPower, bottomRight, gradientLength, gradient, angle, gradient2Length, gradient2,
                     angle2, gradientLerp, alpha
#if USE_CM
                     ,
                     sourceTF, targetTF, convertMatrix, srcTFRange, dstTFRange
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
#endif
        );
#if USE_MIRROR
    fragColor   = pixColors[0];
    mirrorColor = pixColors[1];
#endif
#else
    vec2  pixCoord    = fullSize * v_texcoord;
    vec2  cornerCoord = pixCoord - fullSize * 0.5;
    float cornerR     = cornerRadius(radius, cornerCoord);
    cornerCoord       = abs(cornerCoord) - (fullSize * 0.5 - cornerR);
    cornerCoord      += vec2(1.0) / fullSize;

    float cornerAlpha = 1.0;
    if (cornerR > 0.0 && min(cornerCoord.x, cornerCoord.y) > 0.0) {
        float dist = distanceWithRounding(cornerCoord, roundingPower);
        if (dist > cornerR + SMOOTHING_CONSTANT) {
            fragColor = vec4(0.0);
#if USE_MIRROR
            mirrorColor = vec4(0.0);
#endif
            return;
        }
        cornerAlpha = 1.0 - smoothstep(cornerR - SMOOTHING_CONSTANT, cornerR + SMOOTHING_CONSTANT, dist);
    }

    float distT        = pixCoord.y;
    float distB        = fullSize.y - pixCoord.y;
    float distL        = pixCoord.x;
    float distR        = fullSize.x - pixCoord.x;
    float k            = range;
    float distFromEdge = innerGlowSminSolid(innerGlowSminSolid(distT, distB, k), innerGlowSminSolid(distL, distR, k), k);

    float additionalAlpha = alpha * innerGlowAlphaSolid(distFromEdge, range, shadowPower);
    pixColor.a *= cornerAlpha;
    if (additionalAlpha == 0.0 || pixColor.a == 0.0) {
        fragColor = vec4(0.0);
#if USE_MIRROR
        mirrorColor = vec4(0.0);
#endif
        return;
    }

    pixColor.rgb *= pixColor.a;

#if USE_CM
#if USE_MIRROR
    vec4[2] pixColors =
#else
    fragColor =
#endif
        doColorManagement(pixColor, additionalAlpha, sourceTF, targetTF, convertMatrix, srcTFRange, dstTFRange, 0.0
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
#if USE_MIRROR
    fragColor   = pixColors[0];
    mirrorColor = pixColors[1];
#endif
#else
    fragColor = pixColor * additionalAlpha;
#if USE_MIRROR
    mirrorColor = fragColor;
#endif
#endif
#endif
}
