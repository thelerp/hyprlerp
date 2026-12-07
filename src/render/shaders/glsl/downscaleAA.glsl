#ifndef DOWNSCALE_AA_GLSL
#define DOWNSCALE_AA_GLSL

vec4 sampleDownscaleAA(sampler2D s, vec2 uv, vec2 boxTopLeft, vec2 boxFullSize) {
    vec2 dx        = dFdx(uv);
    vec2 dy        = dFdy(uv);
    vec2 texSize   = vec2(textureSize(s, 0));
    vec2 footprint = (abs(dx) + abs(dy)) * texSize;
    vec2 edgeDist  = min(gl_FragCoord.xy - boxTopLeft, boxTopLeft + boxFullSize - gl_FragCoord.xy);
    if (max(footprint.x, footprint.y) > 1.25 && min(edgeDist.x, edgeDist.y) > 1.0) {
        vec2 o1 = dx * 0.35 + dy * 0.12;
        vec2 o2 = -dx * 0.12 + dy * 0.35;
        return (texture(s, uv + o1) + texture(s, uv - o1) + texture(s, uv + o2) + texture(s, uv - o2)) * 0.25;
    }
    return texture(s, uv);
}

#ifdef GL_OES_EGL_image_external_essl3
vec4 sampleDownscaleAA(samplerExternalOES s, vec2 uv, vec2 boxTopLeft, vec2 boxFullSize) {
    vec2 dx        = dFdx(uv);
    vec2 dy        = dFdy(uv);
    vec2 texSize   = vec2(textureSize(s, 0));
    vec2 footprint = (abs(dx) + abs(dy)) * texSize;
    vec2 edgeDist  = min(gl_FragCoord.xy - boxTopLeft, boxTopLeft + boxFullSize - gl_FragCoord.xy);
    if (max(footprint.x, footprint.y) > 1.25 && min(edgeDist.x, edgeDist.y) > 1.0) {
        vec2 o1 = dx * 0.35 + dy * 0.12;
        vec2 o2 = -dx * 0.12 + dy * 0.35;
        return (texture(s, uv + o1) + texture(s, uv - o1) + texture(s, uv + o2) + texture(s, uv - o2)) * 0.25;
    }
    return texture(s, uv);
}
#endif

#endif
