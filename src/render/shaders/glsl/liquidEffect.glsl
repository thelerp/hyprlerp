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
uniform vec2      liquidLightDir;
uniform vec3      liquidPointer;

const vec3  liquidRimCol       = vec3(0.98, 0.99, 1.0);
const vec2  liquidDefaultLight = vec2(-0.70710678, -0.70710678);
const float liquidGlassEta     = 1.0 / 1.52;
// Paired with liquidSampleRadius() in Liquid.cpp: max |rd.xy / -rd.z| (~0.735 at slope=4, IOR=1.52) * 1.35 ~= 1.0.
const float liquidOpticalScale = 1.35;

float liquidHash(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

vec3 liquidTintColorApply(vec3 col, float tintAmount) {
    float l = dot(col, vec3(0.2126, 0.7152, 0.0722));
    return mix(mix(vec3(l), col, liquidSaturation), liquidTintColor, tintAmount);
}

vec3 liquidUnpremul(vec4 c) {
    return c.rgb / max(c.a, 1e-3);
}

vec4 liquidTinted(vec4 c) {
    vec3 col = liquidTintColorApply(liquidUnpremul(c), liquidTint);
    return vec4(max(col, 0.0) * c.a, c.a);
}

vec2 liquidRefractedUV(vec2 baseUV, vec2 dp, vec2 dx, vec2 dy, vec2 uvMin, vec2 uvMax) {
    return clamp(baseUV + dp.x * dx + dp.y * dy, uvMin, uvMax);
}

vec3 liquidApplyTint(vec3 refracted, out float luma, out vec3 vivid) {
    luma           = dot(refracted, vec3(0.2126, 0.7152, 0.0722));
    vivid          = mix(vec3(luma), refracted, liquidSaturation);
    float sdrLuma  = clamp(luma, 0.0, 1.0);
    float contrast = mix(1.0 - sdrLuma, sdrLuma, liquidDark);
    float tintGate = smoothstep(0.0, 0.05, liquidTint);
    float effTint  = clamp(liquidTint + 0.06 * contrast * tintGate, 0.0, 0.90);
    return mix(vivid, liquidTintColor, effTint) + mix(0.025, 0.0, liquidDark) * tintGate;
}

vec3 liquidApplyGrain(vec3 col) {
    if (liquidGrain > 1e-4)
        col += (liquidHash(gl_FragCoord.xy) + liquidHash(gl_FragCoord.xy * 1.7 + 17.0) - 1.0) * liquidGrain;
    return col;
}

void liquidRoundedRectSdf(vec4 ext, vec4 radii, vec2 pos, float bezel, float pxScale, float minDist, out float t, out float tS, out vec2 g) {
    vec2  halfSz = 0.5 * ext.zw;
    vec2  center = ext.xy + halfSz;
    vec2  p      = pos - center;
    vec2  row    = mix(radii.xy, radii.wz, step(0.0, p.y));
    float r      = clamp(mix(row.x, row.y, step(0.0, p.x)), 0.0, min(halfSz.x, halfSz.y));
    vec2  b      = max(halfSz - vec2(r), vec2(0.0));
    vec2  q      = abs(p) - b;
    float sd     = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - r;
    t            = max(-sd, minDist);

    vec2 sgn = vec2(p.x < 0.0 ? -1.0 : 1.0, p.y < 0.0 ? -1.0 : 1.0);
    if (q.x > 0.0 && q.y > 0.0) {
        tS = t;
        g  = sgn * normalize(q);
    } else {
        float k  = clamp(bezel * 0.4, 4.0 * pxScale, 12.0 * pxScale);
        float h  = clamp(0.5 + 0.5 * (q.x - q.y) / k, 0.0, 1.0);
        float sm = mix(q.y, q.x, h) + k * h * (1.0 - h);
        tS       = max(r - sm, minDist);
        g        = normalize(vec2(h * sgn.x, (1.0 - h) * sgn.y));
    }
}

vec4 liquidFlatInterior(sampler2D bgTex, vec2 uv) {
    vec4  c = texture(bgTex, uv);
    float luma;
    vec3  vivid;
    vec3  col = liquidApplyGrain(liquidApplyTint(liquidUnpremul(c), luma, vivid));
    return vec4(max(col, 0.0) * c.a, c.a);
}

vec4 liquidEffectWithShape(sampler2D bgTex, vec2 baseUV, vec2 dx, vec2 dy, bool hasPreShape, int preBestIdx, float preMinSd) {
    float uvScale = liquidUvScale > 0.0 ? liquidUvScale : 1.0;
    float pxScale = liquidPxScale > 0.0 ? liquidPxScale : 1.0;
    vec2  uvPad   = max(1.5 * (abs(dx) + abs(dy)), vec2(0.001));
    vec2  uvMin   = uvPad;
    vec2  uvMax   = vec2(uvScale) - uvPad;
    vec2  safeUV  = clamp(baseUV, uvMin, uvMax);

    float tS         = 0.0;
    float t          = 0.0;
    vec2  g          = vec2(0.0);
    float shapeScale = 1.0;

    if (liquidSdfRect.z > 0.0 && liquidSdfRect.w > 0.0) {
        vec2 sdfUV = (gl_FragCoord.xy - liquidSdfRect.xy) / liquidSdfRect.zw;
        if (sdfUV.x < 0.0 || sdfUV.y < 0.0 || sdfUV.x > 1.0 || sdfUV.y > 1.0)
            return liquidTinted(texture(bgTex, safeUV));

        vec4 dist = textureLod(liquidSdf, sdfUV, 0.0);
        tS        = dist.r;
        t         = dist.g;
        if (t <= 0.0 && tS <= 0.02)
            return liquidTinted(texture(bgTex, safeUV));

        g = length(dist.ba) > 1e-4 ? normalize(dist.ba) : vec2(0.0);
    } else if (blurShapeCount > 0) {
        int   bestIdx = preBestIdx;
        float minSd   = preMinSd;
        if (!hasPreShape) {
            bestIdx = -1;
            minSd   = 1e9;
            for (int i = 0; i < 24; ++i) {
                if (i >= blurShapeCount)
                    break;
                vec4  ext = blurShapeExtents[i];
                float sa  = blurShapeParams[i].y;
                if (ext.z <= 0.0 || ext.w <= 0.0 || sa <= 1e-4)
                    continue;
                float sd = blurShapeSdf(ext, blurShapeParams[i].x, gl_FragCoord.xy);
                if (sd < minSd) {
                    minSd   = sd;
                    bestIdx = i;
                }
            }
        }
        if (bestIdx < 0 || minSd > 1.0)
            return liquidTinted(texture(bgTex, safeUV));

        vec4  ext    = blurShapeExtents[bestIdx];
        float minDim = min(ext.z, ext.w);
        float refDim = 180.0 * clamp(pxScale, 0.5, 2.5);
        shapeScale   = clamp(minDim / refDim, 0.45, 1.0);
        float effBz  = max(liquidBezel * shapeScale, 1.0);
        // Fast path for flat interiors where smooth corner distance stays past the bezel.
        if (clamp(liquidStrength, 0.0, 1.0) <= 1e-4 || (-minSd >= effBz + 3.0 * pxScale && -minSd > 2.2 * pxScale))
            return liquidFlatInterior(bgTex, safeUV);
        liquidRoundedRectSdf(ext, vec4(blurShapeParams[bestIdx].x), gl_FragCoord.xy, effBz, pxScale, 0.001, t, tS, g);
    } else if (liquidShapeExtent.z > 0.0 && liquidShapeExtent.w > 0.0) {
        liquidRoundedRectSdf(liquidShapeExtent, liquidShapeRadius, gl_FragCoord.xy, liquidBezel, pxScale, 0.0, t, tS, g);
        if (t <= 0.0)
            return liquidTinted(texture(bgTex, safeUV));
    } else {
        return liquidTinted(texture(bgTex, safeUV));
    }

    float strength = clamp(liquidStrength, 0.0, 1.0);
    float bz       = max(liquidBezel * shapeScale, 1.0);
    // Flat interior / frost fast path: skip refraction and rim.
    if (strength <= 1e-4 || (tS >= bz && t > 2.2 * pxScale))
        return liquidFlatInterior(bgTex, safeUV);

    float u        = clamp(tS / bz, 0.0, 1.0);
    float om       = 1.0 - u;
    float slope    = min((om * sqrt(om)) / sqrt(max(u * (2.0 - u), 1e-4)), 4.0);
    vec3  n        = normalize(vec3(g * slope, 1.0));
    vec3  rd       = refract(vec3(0.0, 0.0, -1.0), n, liquidGlassEta);
    vec2  disp     = (rd.xy / max(-rd.z, 0.30)) * (liquidThickness * shapeScale) * liquidOpticalScale * strength;

    float disperse = clamp(liquidDispersion, 0.0, 0.5) * strength;
    vec3  refracted;
    float outAlpha;
    if (disperse <= 1e-3 || dot(disp, disp) < 0.25) {
        vec4 c    = texture(bgTex, liquidRefractedUV(baseUV, disp, dx, dy, uvMin, uvMax));
        refracted = liquidUnpremul(c);
        outAlpha  = c.a;
    } else {
        vec4 s0   = texture(bgTex, liquidRefractedUV(baseUV, disp * (1.0 - disperse), dx, dy, uvMin, uvMax));
        vec4 s2   = texture(bgTex, liquidRefractedUV(baseUV, disp, dx, dy, uvMin, uvMax));
        vec4 s4   = texture(bgTex, liquidRefractedUV(baseUV, disp * (1.0 + disperse), dx, dy, uvMin, uvMax));
        refracted = vec3(liquidUnpremul(s0).r, liquidUnpremul(s2).g, liquidUnpremul(s4).b);
        outAlpha  = s2.a;
    }

    float luma;
    vec3  vivid;
    vec3  col = liquidApplyTint(refracted, luma, vivid);

    float rim     = clamp(liquidRim, 0.0, 2.0) * strength;
    float sp      = clamp(liquidSplay, 0.0, 1.0);
    vec2  light   = dot(liquidLightDir, liquidLightDir) > 1e-4 ? liquidLightDir : liquidDefaultLight;
    float lDot    = dot(g, light);
    float primary = pow(max(lDot, 0.0), mix(4.2, 1.3, sp));
    float opposed = pow(max(-lDot, 0.0), mix(4.8, 1.6, sp)) * mix(0.55, 0.78, sp);
    float dirSpec = primary + opposed;

    float outerEdge = 1.0 - smoothstep(0.0, max(1.1 * pxScale, 0.85), t);
    float sideDark  = outerEdge * (1.0 - clamp(dirSpec, 0.0, 1.0) * 0.75) * mix(0.22, 0.38, liquidDark);
    col            *= 1.0 - sideDark;

    float fresnel    = pow(1.0 - clamp(n.z, 0.0, 1.0), mix(2.6, 1.7, sp));
    float hairline   = smoothstep(0.0, max(0.55 * pxScale, 0.45), t) * (1.0 - smoothstep(max(0.85 * pxScale, 0.70), max(2.15 * pxScale, 1.55), t));
    float splayDecay = mix(2.2 * pxScale, max(bz * 0.42, 6.0 * pxScale), sp);
    float bevelSplay = exp(-max(t - 0.5 * pxScale, 0.0) / splayDecay) * fresnel;
    float rimMask    = hairline * (mix(0.10, 0.22, sp) + dirSpec * 0.68) + bevelSplay * (0.06 + dirSpec * mix(0.08, 0.55, sp));

    if (liquidPointer.z > 0.5) {
        float pd = length(gl_FragCoord.xy - liquidPointer.xy);
        float pr = 120.0 * pxScale;
        rimMask += exp(-(pd * pd) / (pr * pr)) * (hairline * 0.26 + bevelSplay * 0.10);
    }

    float rimHeadroom = mix(1.0, 0.65, smoothstep(0.72, 0.98, luma));
    vec3  spillRim    = mix(liquidRimCol, clamp(vivid * 1.45 + 0.22, 0.0, 1.0), 0.34);
    float rimAmt      = clamp(rimMask * rim * rimHeadroom, 0.0, 0.90);
    col               = mix(col, spillRim, rimAmt * 0.40) + spillRim * (rimAmt * 0.60) * (1.0 - clamp(col, 0.0, 1.0) * 0.40);

    col = liquidApplyGrain(col);
    return vec4(max(col, 0.0) * outAlpha, outAlpha);
}

vec4 liquidEffect(sampler2D bgTex, vec2 baseUV, vec2 dx, vec2 dy) {
    return liquidEffectWithShape(bgTex, baseUV, dx, dy, false, -1, 1e9);
}
