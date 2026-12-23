#version 300 es
precision highp float;

uniform sampler2D distTex;
uniform ivec2     maskSize;
uniform ivec2     direction;

layout(location = 0) out vec4 fragColor;

void main() {
    // 5-tap hardware-bilinear Gaussian matching the 9-tap discrete weights
    // (84, 72, 45, 20, 6) / 370 (sum = 1.0).
    const float W0  = 0.22702702;
    const float W12 = 0.31621622;
    const float O12 = 1.38461538;
    const float W34 = 0.07027027;
    const float O34 = 3.23076923;

    ivec2       hiInt      = maskSize - ivec2(1);
    vec4        c0         = texelFetch(distTex, clamp(ivec2(gl_FragCoord.xy), ivec2(0), hiInt), 0);

    vec2        invTexSize = 1.0 / vec2(textureSize(distTex, 0));
    vec2        lo         = vec2(0.5);
    vec2        hi         = vec2(maskSize) - vec2(0.5);
    vec2        p          = clamp(gl_FragCoord.xy, lo, hi);
    vec2        dir        = vec2(direction);

    vec4        cp1        = texture(distTex, clamp(p + dir * O12, lo, hi) * invTexSize);
    vec4        cm1        = texture(distTex, clamp(p - dir * O12, lo, hi) * invTexSize);
    vec4        cp2        = texture(distTex, clamp(p + dir * O34, lo, hi) * invTexSize);
    vec4        cm2        = texture(distTex, clamp(p - dir * O34, lo, hi) * invTexSize);

    float       accD       = c0.r * W0 + (cp1.r + cm1.r) * W12 + (cp2.r + cm2.r) * W34;
    vec2        accN       = c0.ba * W0 + (cp1.ba + cm1.ba) * W12 + (cp2.ba + cm2.ba) * W34;

    fragColor = vec4(accD, c0.g, accN.x, accN.y);
}
