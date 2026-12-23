#ifndef BLUR_SHAPES_GLSL
#define BLUR_SHAPES_GLSL

uniform int  blurShapeCount;
uniform vec4 blurShapeExtents[24];
uniform vec2 blurShapeParams[24];

float blurShapeSdf(vec4 ext, float rad, vec2 pos) {
    vec2  halfSz = 0.5 * ext.zw;
    vec2  center = ext.xy + halfSz;
    float r      = clamp(rad, 0.0, min(halfSz.x, halfSz.y));
    vec2  p      = pos - center;
    vec2  b      = max(halfSz - vec2(r), vec2(0.0));
    vec2  q      = abs(p) - b;
    return length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - r;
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
        if (ext.z > 0.0 && ext.w > 0.0 && sa > 1e-4) {
            float sd  = blurShapeSdf(ext, blurShapeParams[i].x, pos);
            float cov = clamp(0.5 - sd, 0.0, 1.0) * sa;
            maxCov    = max(maxCov, cov);
            if (sd < minSd) {
                minSd   = sd;
                bestIdx = i;
            }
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
