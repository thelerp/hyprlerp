#ifndef BLUR_SHAPES_GLSL
#define BLUR_SHAPES_GLSL

uniform int  blurShapeCount;
uniform vec4 blurShapeExtents[24];
uniform vec2 blurShapeParams[24];

// Continuous-corner blend factor per axis: 0 = continuous supercircle, 1 = pure circular arc.
vec2 blurContinuousArg2(vec2 halfSz, float radius) {
    if (radius <= 1e-4)
        return vec2(1.0);
    return clamp(vec2(2.8915570) - 1.4457785 * (2.0 * halfSz) / (1.528665 * radius), vec2(0.0), vec2(1.0));
}

// Rational degree-4 continuous supercircle SDF (1.528665 lead ratio) with smooth circular arc blend.
// Shared between blur clip coverage and analytical Liquid Glass refraction/rim passes.
void blurSupercircleSdf(vec2 pAbs, vec2 halfSz, float radius, vec2 arg2, out float sdOut, out vec2 gAbsOut) {
    float r = abs(radius);
    if (r <= 1e-4) {
        vec2  q    = pAbs - halfSz;
        vec2  posQ = max(q, vec2(0.0));
        float pLen = length(posQ);
        sdOut      = pLen + min(max(q.x, q.y), 0.0);
        vec2 gCor  = pLen > 1e-6 ? (posQ / pLen) : vec2(0.0);
        vec2 gEdg  = q.x > q.y ? vec2(1.0, 0.0) : vec2(0.0, 1.0);
        gAbsOut    = (gCor.x + gCor.y) > 0.0 ? gCor : gEdg;
        return;
    }

    float rLead = r * 1.528665;
    float rEff  = mix(rLead, r, max(arg2.x, arg2.y));
    vec2  qEff  = pAbs - halfSz + vec2(rEff);
    vec2  qNorm = max((pAbs - halfSz + vec2(rLead)) / max(rLead, 1e-5), vec2(0.0));

    float L  = length(qNorm);
    float mx = max(qNorm.x, qNorm.y);
    float mn = min(qNorm.x, qNorm.y);
    float t  = mx > 0.0 ? clamp(mn / mx, 0.0, 1.0) : 0.0;

    float poly   = (((-0.926054 * t + 3.15601) * t - 3.64122) * t + 1.26803) * t + 0.268531;
    float dSuper = (L + 1.0) - 1.0 / max(1.0 - t * t * clamp(L, 0.0, 1.0) * poly, 1e-4);

    vec2  qCirc = max(qNorm * 1.528665 - vec2(0.528665), vec2(0.0));
    float dCirc = length(qCirc) * 0.65416556 + 0.34583443;

    float dBlend;
    if (mx <= 0.0) {
        dBlend = mix(dSuper, dCirc, max(arg2.x, arg2.y)) - 1.0;
    } else {
        float mX = mix(dSuper, dCirc, arg2.x);
        float mY = mix(dSuper, dCirc, arg2.y);
        float s  = qNorm.y > qNorm.x ? 1.0 : -1.0;
        dBlend   = mix(mX, mY, clamp(0.5 - s + s * t, 0.0, 1.0)) - 1.0;
    }

    sdOut = min(max(qEff.x, qEff.y), 0.0) + rLead * dBlend;

    vec2  posQ = max(qEff, vec2(0.0));
    float pLen = length(posQ);
    vec2  gCor = pLen > 1e-6 ? (posQ / pLen) : vec2(0.0);
    vec2  gEdg = qEff.x > qEff.y ? vec2(1.0, 0.0) : vec2(0.0, 1.0);
    gAbsOut    = (gCor.x + gCor.y) > 0.0 ? gCor : gEdg;
}

float blurShapeSdfWithGrad(vec4 ext, float rad, vec2 pos, out vec2 gAbs) {
    vec2  halfSz = 0.5 * ext.zw;
    vec2  p      = pos - (ext.xy + halfSz);
    float r      = clamp(rad, 0.0, min(halfSz.x, halfSz.y));
    float sd;
    blurSupercircleSdf(abs(p), halfSz, r, blurContinuousArg2(halfSz, r), sd, gAbs);
    return sd;
}

float blurShapeSdf(vec4 ext, float rad, vec2 pos) {
    vec2 gAbs;
    return blurShapeSdfWithGrad(ext, rad, pos, gAbs);
}

float blurShapeCoverageAndBest(vec2 pos, out int bestIdx, out float minSd) {
    float maxCov = 0.0;
    bestIdx      = -1;
    minSd        = 1e9;
    for (int i = 0; i < 24; ++i) {
        if (i >= blurShapeCount)
            break;
        vec4  ext = blurShapeExtents[i];
        float sa  = blurShapeParams[i].y;
        if (ext.z <= 0.0 || ext.w <= 0.0 || sa <= 1e-4)
            continue;
        vec2  gAbs;
        float sd  = blurShapeSdfWithGrad(ext, blurShapeParams[i].x, pos, gAbs);
        float aa  = max((gAbs.x + gAbs.y) * 0.72, 0.80);
        float cov = smoothstep(aa, -aa, sd) * sa;
        maxCov    = max(maxCov, cov);
        if (sd < minSd) {
            minSd   = sd;
            bestIdx = i;
        }
    }
    return maxCov;
}

float blurShapeCoverage(vec2 pos) {
    int   unusedIdx;
    float unusedSd;
    return blurShapeCoverageAndBest(pos, unusedIdx, unusedSd);
}

#endif
