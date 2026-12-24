#version 300 es
#define ALLOW_INCLUDES
#extension GL_ARB_shading_language_include : enable

precision highp float;

in vec2           v_texcoord;
uniform sampler2D tex;
uniform sampler2D sharpTex;
uniform float     noise;
uniform float     brightness;

#include "defines.h"
#if USE_CM
const int sourceTF = SOURCE_TF;
const int targetTF = TARGET_TF;
#include "CM.glsl"
#endif

#include "blurFinish.glsl"
#include "liquidEffect.glsl"

layout(location = 0) out vec4 fragColor;

void main() {
    float uvScale  = liquidUvScale > 0.0 ? liquidUvScale : 1.0;
    vec2  baseUV   = v_texcoord * uvScale;
    vec4  pixColor = liquidEffectDual(tex, sharpTex, baseUV, dFdx(baseUV), dFdy(baseUV));

    fragColor = blurFinish(pixColor, v_texcoord, noise, brightness
#if USE_CM
                           ,
                           sourceTF, targetTF, convertMatrix, srcTFRange, dstTFRange
#endif
    );
}
