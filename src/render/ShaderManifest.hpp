#pragma once

#include "ShaderLoader.hpp"

#include <array>
#include <string>
#include <vector>

namespace Render {
    inline const std::vector<std::string> SHADER_INCLUDES = {
        "defines.h",       "constants.h",      "cm_helpers.glsl", "rounding.glsl", "CM.glsl",         "tonemap.glsl",     "gain.glsl",     "border.glsl",      "shadow.glsl",
        "inner_glow.glsl", "blurprepare.glsl", "blur1.glsl",      "blur2.glsl",    "blurFinish.glsl", "blurShapes.glsl", "motion_blur.glsl", "gradient.glsl", "glassFinish.glsl",
        "fluidJar.glsl",   "liquidEffect.glsl", "downscaleAA.glsl", "liquidKey.glsl",
    };

    // order matters, see ePreparedFragmentShader
    inline const std::array<std::string, SH_FRAG_LAST> FRAG_SHADERS = {
        "quad.frag",
        "passthru.frag",
        "rgbamatte.frag",
        "ext.frag",
        "blur1.frag",
        "blur2.frag",
        "blurprepare.frag",
        "blurfinish.frag",
        "shadow.frag",
        "inner_glow.frag",
        "surface.frag",
        "border.frag",
        "glitch.frag",
        "frostfinish.frag",
        "ripplefinish.frag",
        "dropsfinish.frag",
        "waterstep.frag",
        "waterfinish.frag",
        "fluidjarinit.frag",
        "fluidjarstep.frag",
        "fluidjargraph.frag",
        "fluidjartrack.frag",
        "fluidjarvisual.frag",
        "fluidjarresample.frag",
        "fluidjarhistoryresample.frag",
        "fluidjartrackingresample.frag",
        "fluidjarfinish.frag",
        "prismfinish.frag",
        "heatshimmerfinish.frag",
        "acrylicfinish.frag",
        "aurorafinish.frag",
        "hazefinish.frag",
        "liquidfinish.frag",
        "liquidmask.frag",
        "liquidjfa.frag",
        "liquidsdf.frag",
        "liquidsmooth.frag",
    };
}
