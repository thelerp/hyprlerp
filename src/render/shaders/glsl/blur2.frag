#version 300 es
#define ALLOW_INCLUDES
#extension GL_ARB_shading_language_include : enable

precision         highp float;

#include "defines.h"

#ifndef USE_BLUR_FINISH
#define USE_BLUR_FINISH 0
#endif

#ifndef USE_CM
#define USE_CM 0
#endif

uniform sampler2D tex;
uniform float     radius;
uniform vec2      halfpixel;

#if USE_BLUR_FINISH
uniform float noise;
uniform float brightness;
uniform float contrast;

#if USE_CM
const int sourceTF = SOURCE_TF;
const int targetTF = TARGET_TF;
#include "CM.glsl"
#endif

#include "gain.glsl"
#include "blurFinish.glsl"
#endif

in vec2           v_texcoord;
layout(location = 0) out vec4 fragColor;

#include "blur2.glsl"

void main() {
    vec4 pixColor = blur2(v_texcoord, tex, radius, halfpixel);
#if USE_BLUR_FINISH
    if (pixColor.a > 0.0) {
        if (contrast != 1.0)
            pixColor.rgb = gain(pixColor.rgb / pixColor.a, contrast) * pixColor.a;
        if (brightness > 1.0)
            pixColor.rgb *= brightness;
    }

    pixColor = blurFinish(pixColor, v_texcoord, noise, brightness
#if USE_CM
                          ,
                          sourceTF, targetTF, convertMatrix, srcTFRange, dstTFRange
#endif
    );
#endif
    fragColor = pixColor;
}
