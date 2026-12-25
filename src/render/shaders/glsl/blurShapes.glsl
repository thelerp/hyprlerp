#ifndef BLUR_SHAPES_GLSL
#define BLUR_SHAPES_GLSL

#ifndef USE_BLUR_SHAPE_SINGLE
#define USE_BLUR_SHAPE_SINGLE 0
#endif

uniform int  blurShapeCount;
uniform vec4 blurShapeExtents[24];
uniform vec2 blurShapeParams[24];
uniform vec2 blurShapeBlend;

// Exact C1 polynomial smooth-minimum with exact analytical gradient (envelope theorem: df/du = 0).
void blurSminGrad(float a, vec2 ga, float b, vec2 gb, float k, out float dOut, out vec2 gOut) {
    if (k <= 1e-4) {
        if (a <= b) {
            dOut = a;
            gOut = ga;
        } else {
            dOut = b;
            gOut = gb;
        }
        return;
    }
    float u = clamp(0.5 + 0.5 * (b - a) / k, 0.0, 1.0);
    dOut    = mix(b, a, u) - k * u * (1.0 - u);
    gOut    = mix(gb, ga, u);
}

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

    vec2  qBox  = pAbs - halfSz;
    // Circle fast path (arg2 == 1.0, e.g. round buttons).
    if (abs(halfSz.x - halfSz.y) < 0.5 && r >= min(halfSz.x, halfSz.y) - 0.5) {
        float pLen = length(pAbs);
        sdOut      = pLen - r;
        gAbsOut    = pLen > 1e-5 ? (pAbs / pLen) : vec2(1.0, 0.0);
        return;
    }
    float rLead = r * 1.528665;
    vec2  qLead = qBox + vec2(rLead);

    // Fast paths for flat interior/edge regions outside the corner lead radius.
    if (qLead.x <= 0.0 && qLead.y <= 0.0) {
        sdOut   = max(qBox.x, qBox.y);
        gAbsOut = qBox.x > qBox.y ? vec2(1.0, 0.0) : vec2(0.0, 1.0);
        return;
    }
    if (qLead.x <= 0.0 && qBox.y >= -r) {
        sdOut   = qBox.y;
        gAbsOut = vec2(0.0, 1.0);
        return;
    }
    if (qLead.y <= 0.0 && qBox.x >= -r) {
        sdOut   = qBox.x;
        gAbsOut = vec2(1.0, 0.0);
        return;
    }

    float rEff  = mix(rLead, r, max(arg2.x, arg2.y));
    vec2  qEff  = qBox + vec2(rEff);
    vec2  qNorm = max(qLead / max(rLead, 1e-5), vec2(0.0));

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

float blurShapeSingle0(vec2 pos, out int bestIdx, out float minSd, out vec2 bestGrad) {
    bestIdx  = -1;
    minSd    = 1e9;
    bestGrad = vec2(0.0);

    vec4  ext = blurShapeExtents[0];
    float sa  = blurShapeParams[0].y;
    if (ext.z <= 0.0 || ext.w <= 0.0 || sa <= 1e-4)
        return 0.0;
    vec2  halfSz = 0.5 * ext.zw;
    vec2  p      = pos - (ext.xy + halfSz);
    vec2  pAbs   = abs(p);
    float boxSd  = max(pAbs.x - halfSz.x, pAbs.y - halfSz.y);
    if (boxSd > 2.5)
        return 0.0;
    float r = clamp(blurShapeParams[0].x, 0.0, min(halfSz.x, halfSz.y));
    float sd;
    vec2  gAbs;
    blurSupercircleSdf(pAbs, halfSz, r, blurContinuousArg2(halfSz, r), sd, gAbs);
    float aa = max((gAbs.x + gAbs.y) * 0.72, 0.80);
    bestIdx  = 0;
    minSd    = sd;
    bestGrad = gAbs * vec2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
    return smoothstep(aa, -aa, sd) * sa;
}

float blurShapeCoverageAndBestGrad(vec2 pos, out int bestIdx, out float minSd, out vec2 bestGrad) {
    // Compile-time single-shape specialization (zero loops, zero pull-constant array loads -> SIMD16 on iGPU).
#if USE_BLUR_SHAPE_SINGLE
    return blurShapeSingle0(pos, bestIdx, minSd, bestGrad);
#else
    // Constant-index-0 push-constant fast path: avoids 24-iteration loop and indirect pull-constant
    // uniform array loads on single-shape surfaces and per-tile split panels (Dock, Control Center, menus).
    if (blurShapeCount == 1)
        return blurShapeSingle0(pos, bestIdx, minSd, bestGrad);

    bestIdx  = -1;
    minSd    = 1e9;
    bestGrad = vec2(0.0);

    // Exact analytical polynomial smooth-union metaball (zero JFA passes):
    // shape 0 blends with shapes 1..N-1 using blurShapeBlend.x; shapes 1..N-1 blend via blurShapeBlend.y.
    if (blurShapeCount >= 2 && (blurShapeBlend.x > 1e-4 || blurShapeBlend.y > 1e-4)) {
        vec4  ext0 = blurShapeExtents[0];
        float sa0  = blurShapeParams[0].y;
        if (ext0.z <= 0.0 || ext0.w <= 0.0 || sa0 <= 1e-4)
            return 0.0;

        float halfH0 = 0.5 * ext0.w;
        float dyRow  = pos.y - (ext0.y + halfH0);
        float dClamp = abs(dyRow) - halfH0;
        if (dClamp > 2.5)
            return 0.0;

        vec2  hs0 = 0.5 * ext0.zw;
        vec2  p0  = pos - (ext0.xy + hs0);
        float r0  = clamp(blurShapeParams[0].x, 0.0, min(hs0.x, hs0.y));
        float dp;
        vec2  gAbs0;
        blurSupercircleSdf(abs(p0), hs0, r0, blurContinuousArg2(hs0, r0), dp, gAbs0);
        vec2  gp      = gAbs0 * vec2(p0.x >= 0.0 ? 1.0 : -1.0, p0.y >= 0.0 ? 1.0 : -1.0);
        float rawMin  = dp;
        bestIdx       = 0;

        float db      = 1e9;
        vec2  gb      = vec2(0.0);
        bool  hasGrp  = false;
        for (int i = 1; i < 24; ++i) {
            if (i >= blurShapeCount)
                break;
            vec4  ext = blurShapeExtents[i];
            float sa  = blurShapeParams[i].y;
            if (ext.z <= 0.0 || ext.w <= 0.0 || sa <= 1e-4)
                continue;
            vec2  hs = 0.5 * ext.zw;
            vec2  p  = pos - (ext.xy + hs);
            float r  = clamp(blurShapeParams[i].x, 0.0, min(hs.x, hs.y));
            // Exact horizontal cull: if this shape's lower bound exceeds db + blurShapeBlend.y, smin has strictly zero effect.
            if (hasGrp && (abs(p.x) - hs.x) >= db + blurShapeBlend.y)
                continue;
            float ds;
            vec2  gAbs;
            blurSupercircleSdf(abs(p), hs, r, blurContinuousArg2(hs, r), ds, gAbs);
            vec2  gs = gAbs * vec2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
            if (ds < rawMin) {
                rawMin  = ds;
                bestIdx = i;
            }
            if (!hasGrp) {
                db     = ds;
                gb     = gs;
                hasGrp = true;
            } else {
                blurSminGrad(db, gb, ds, gs, blurShapeBlend.y, db, gb);
            }
        }

        float d = dp;
        vec2  g = gp;
        if (hasGrp)
            blurSminGrad(dp, gp, db, gb, blurShapeBlend.x, d, g);

        // Clamp vertically to primary row height so overlapping metaball circles never bulge past the bar.
        if (dClamp > d) {
            d = dClamp;
            g = vec2(0.0, dyRow >= 0.0 ? 1.0 : -1.0);
        }

        float gLen = length(g);
        bestGrad   = gLen > 1e-4 ? (g / gLen) : vec2(0.0, -1.0);
        minSd      = d;
        float aa   = max((abs(bestGrad.x) + abs(bestGrad.y)) * 0.72, 0.80);
        return smoothstep(aa, -aa, d) * sa0;
    }

    float maxCov = 0.0;
    for (int i = 0; i < 24; ++i) {
        if (i >= blurShapeCount)
            break;
        vec4  ext = blurShapeExtents[i];
        float sa  = blurShapeParams[i].y;
        if (ext.z <= 0.0 || ext.w <= 0.0 || sa <= 1e-4)
            continue;
        vec2  halfSz = 0.5 * ext.zw;
        vec2  p      = pos - (ext.xy + halfSz);
        vec2  pAbs   = abs(p);
        float boxSd  = max(pAbs.x - halfSz.x, pAbs.y - halfSz.y);
        // Strictly outside the AABB by >2.5 px: coverage is 0 and liquidEffect (>1.25 px) never activates.
        if (boxSd > 2.5)
            continue;
        float r = clamp(blurShapeParams[i].x, 0.0, min(halfSz.x, halfSz.y));
        float sd;
        vec2  gAbs;
        blurSupercircleSdf(pAbs, halfSz, r, blurContinuousArg2(halfSz, r), sd, gAbs);
        float aa  = max((gAbs.x + gAbs.y) * 0.72, 0.80);
        float cov = smoothstep(aa, -aa, sd) * sa;
        maxCov    = max(maxCov, cov);
        if (sd < minSd) {
            minSd    = sd;
            bestIdx  = i;
            bestGrad = gAbs * vec2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
        }
    }
    return maxCov;
#endif
}

#endif
