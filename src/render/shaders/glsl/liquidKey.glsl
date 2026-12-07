#ifndef LIQUID_KEY_GLSL
#define LIQUID_KEY_GLSL

float applyLiquidKey(inout vec4 pixColor, vec4 key) {
    float keyCoverage = 0.0;
    if (key.a <= 0.0 || pixColor.a < 3.0 / 255.0)
        return keyCoverage;

    vec3  kCol    = key.rgb / key.a;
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
        if (keyA >= 2.5 / 255.0 && keyA <= key.a * (1.0 - estFg) + 0.004) {
            float cov   = clamp(keyA / max(key.a * (1.0 - estFg), 1e-4), 0.0, 1.0);
            keyCoverage = clamp((cov - estFg) / max(1.0 - estFg, 1e-4), 0.0, 1.0);
            pixColor    = vec4(fgCol, estFg);
            matched     = true;
        }
    }
    if (!matched && pixColor.a >= key.a - 0.004) {
        float fgA = clamp((pixColor.a - key.a) / max(1.0 - key.a, 1e-4), 0.0, 1.0);
        vec3  lo  = (1.0 - fgA) * key.rgb - vec3(2.5 / 255.0);
        vec3  hi  = vec3(fgA) + (1.0 - fgA) * key.rgb + vec3(2.5 / 255.0);
        if (all(greaterThanEqual(pixColor.rgb, lo)) && all(lessThanEqual(pixColor.rgb, hi))) {
            vec3 fgRGB  = clamp(pixColor.rgb - (1.0 - fgA) * key.rgb, vec3(0.0), vec3(fgA));
            pixColor    = vec4(fgRGB, fgA);
            keyCoverage = 1.0;
        }
    }

    return keyCoverage;
}

#endif
