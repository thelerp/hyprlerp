#pragma once

#include "../Context.hpp"
#include "../Shader.hpp"
#include "../Framebuffer.hpp"
#include "../../output/Monitor.hpp"

namespace Render::GL::Detail {
    inline ShaderFeatureFlags globalFeatures(CRenderContext& ctx) {
        return ctx.m_data.pMonitor && ctx.m_data.pMonitor->needsUnmodifiedCopy() && ctx.m_data.currentFB->getMirrorTexture() ? SH_FEAT_MIRROR : SH_FEAT_UNKNOWN;
    }
}
