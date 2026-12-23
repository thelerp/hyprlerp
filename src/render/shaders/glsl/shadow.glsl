#ifndef ALLOW_INCLUDES
#define ALLOW_INCLUDES
#extension GL_ARB_shading_language_include : enable
#endif
#ifndef SHADOW_GLSL
#define SHADOW_GLSL

#include "defines.h"
#include "rounding.glsl"
#if USE_CM
#include "cm_helpers.glsl"
#endif
#if USE_GRADIENT
#include "gradient.glsl"
#endif

float shadowFalloff(float t, float shadowPower) {
    if (abs(shadowPower - 2.0) < 1e-3)
        return t * t;
    if (abs(shadowPower - 1.0) < 1e-3)
        return t;
    if (abs(shadowPower - 3.0) < 1e-3)
        return t * t * t;
    if (abs(shadowPower - 4.0) < 1e-3) {
        float t2 = t * t;
        return t2 * t2;
    }
    return pow(t, shadowPower);
}

float pixAlphaRoundedDistance(float distanceToCorner, float radius, float range, float shadowPower) {
    if (distanceToCorner > radius)
        return 0.0;

    if (distanceToCorner > radius - range)
        return shadowFalloff((radius - distanceToCorner) / range, shadowPower);

    return 1.0;
}

float modifiedLength(vec2 a, float roundingPower) {
    return distanceWithRounding(abs(a), roundingPower);
}

bool pointInRoundedRect(vec2 pixCoord, vec2 tl, vec2 br, vec4 radii, float roundingPower) {
    if (pixCoord.x < tl.x || pixCoord.x > br.x || pixCoord.y < tl.y || pixCoord.y > br.y)
        return false;

    vec2  center = (tl + br) * 0.5;
    vec2  rel    = pixCoord - center;
    float radius = cornerRadius(radii, rel);
    if (radius <= 0.0)
        return true;

    vec2 halfSize = (br - tl) * 0.5;
    radius        = min(radius, min(halfSize.x, halfSize.y));

    vec2 delta = abs(rel) - (halfSize - vec2(radius));
    if (delta.x <= 0.0 || delta.y <= 0.0)
        return true;

    return distanceWithRounding(delta, roundingPower) <= radius;
}

#if USE_MIRROR
vec4[2]
#else
vec4
#endif
    getShadow(vec4 pixColor, vec4 colorSRGB, vec2 v_texcoord, vec4 borderRadii, float roundingPower, vec2 topLeft, vec2 fullSize, float range, float shadowPower, vec2 bottomRight,
              vec2 windowTopLeft, vec2 windowBottomRight, vec4 windowRadius, float alpha
#if USE_GRADIENT
              ,
              int gradientLength, vec4 gradient[10], float angle, int gradient2Length, vec4 gradient2[10], float angle2, float gradientLerp
#endif
#if USE_CM
              ,
              int srcTF
#endif
    ) {
    vec2 pixCoord = fullSize * v_texcoord;
    if (pointInRoundedRect(pixCoord, windowTopLeft, windowBottomRight, windowRadius, roundingPower)) {
#if USE_MIRROR
        vec4[2] pixColors;
        pixColors[0] = vec4(0.0);
        pixColors[1] = vec4(0.0);
        return pixColors;
#else
        return vec4(0.0);
#endif
    }

#if USE_GRADIENT
    if (gradientLength > 0 || gradient2Length > 0)
        pixColor = getColorForCoord(v_texcoord, gradientLength, gradient, angle, gradient2Length, gradient2, angle2, gradientLerp);
#endif

    pixColor.a *= alpha;

    vec2  boxCenter    = (topLeft + bottomRight) * 0.5;
    vec2  rel          = pixCoord - boxCenter;
    float borderRadius = cornerRadius(borderRadii, rel);
    vec2  cornerHalf   = (bottomRight - topLeft) * 0.5 - vec2(borderRadius);
    vec2  cornerDelta  = abs(rel) - cornerHalf;

    if (cornerDelta.x > 0.0 && cornerDelta.y > 0.0) {
        float falloffRadius = range + borderRadius;
        pixColor.a *= pixAlphaRoundedDistance(distanceWithRounding(cornerDelta, roundingPower), falloffRadius, range, shadowPower);
    } else {
        vec2  edgeDist = min(pixCoord, fullSize - pixCoord);
        float smallest = min(edgeDist.x, edgeDist.y);
        if (smallest < range)
            pixColor.a *= shadowFalloff(smallest / range, shadowPower);
    }

    if (pixColor.a == 0.0) {
#if USE_MIRROR
        vec4[2] pixColors;
        pixColors[0] = vec4(0.0);
        pixColors[1] = vec4(0.0);
        return pixColors;
#else
        return vec4(0.0);
#endif
    }

    // premultiply
#if USE_CM
    pixColor.rgb = toLinearRGB(pixColor.rgb, srcTF);
    pixColor.rgb *= pixColor.a;
    pixColor.rgb = fromLinearRGB(pixColor.rgb, srcTF);
#else
    pixColor.rgb *= pixColor.a;
#endif

#if USE_MIRROR
    vec4[2] pixColors;
    pixColors[0]   = pixColor;
    pixColors[1]   = colorSRGB;
    pixColors[1].a = pixColor.a;
    pixColors[1].rgb *= pixColors[1].a;
    return pixColors;
#else
    return pixColor;
#endif
}
#endif
