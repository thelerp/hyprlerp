#include "HalfResMipCache.hpp"

#include "../OpenGL.hpp"
#include "../Renderer.hpp"
#include "../../helpers/cm/ColorManagement.hpp"

#include <algorithm>
#include <drm_fourcc.h>

using namespace Render;
using namespace Render::GL;
using namespace NColorManagement;

void CHalfResMipCache::evict(GLuint texID) {
    if (texID != 0)
        m_entries.erase(texID);
}

void CHalfResMipCache::tickFrame() {
    ++m_frame;
    if (!m_entries.empty() && (m_frame % 60 == 0))
        std::erase_if(m_entries, [this](const auto& kv) { return (m_frame - kv.second.lastUsedFrame) > 120; });
}

bool CHalfResMipCache::trimIdle(std::chrono::steady_clock::time_point now, std::chrono::seconds maxIdle, bool aggressive) {
    if (m_entries.empty())
        return false;

    if (aggressive) {
        m_entries.clear();
        return false;
    }

    std::erase_if(m_entries, [&](const auto& kv) { return (now - kv.second.lastUsed) >= maxIdle; });
    return !m_entries.empty();
}

void CHalfResMipCache::clear() {
    m_entries.clear();
}

SP<ITexture> CHalfResMipCache::get(CHyprOpenGLImpl& gl, CRenderContext& ctx, const SP<ITexture>& tex) {
    if (!tex || !tex->ok() || tex->m_texID == 0 || tex->m_size.x < 128.0 || tex->m_size.y < 128.0)
        return nullptr;

    // Keep HDR / wide-gamut / 10-bit surfaces on their native full-precision texture.
    if (tex->m_imageDescription) {
        const auto tf = tex->m_imageDescription->value().transferFunction;
        if (tf != CM_TRANSFER_FUNCTION_SRGB && tf != CM_TRANSFER_FUNCTION_GAMMA22)
            return nullptr;
    }

    const int halfW = std::max(1, sc<int>(tex->m_size.x) / 2);
    const int halfH = std::max(1, sc<int>(tex->m_size.y) / 2);

    if (!m_entries.contains(tex->m_texID) && m_entries.size() >= 16) {
        auto oldest = std::ranges::min_element(m_entries, [](const auto& a, const auto& b) { return a.second.lastUsedFrame < b.second.lastUsedFrame; });
        if (oldest != m_entries.end())
            m_entries.erase(oldest);
    }

    auto&          entry      = m_entries[tex->m_texID];
    const Vector2D targetSize = {sc<double>(halfW), sc<double>(halfH)};
    const bool     needsInit  = !entry.fb || !entry.fb->isAllocated() || entry.fb->m_size != targetSize || entry.srcSize != tex->m_size || entry.generation != tex->m_generation;

    if (needsInit) {
        if (!entry.fb) {
            entry.fb = makeShared<CGLFramebuffer>();
            entry.fb->setMipmapped(true);
        }
        if (!entry.fb->isAllocated() || entry.fb->m_size != targetSize) {
            if (!entry.fb->alloc(halfW, halfH, DRM_FORMAT_ABGR8888)) {
                m_entries.erase(tex->m_texID);
                return nullptr;
            }
        }

        const bool prevBlend = gl.blendEnabled();
        {
            auto guard = Render::renderer()->bindTempFB(ctx, entry.fb);
            gl.setViewport(0, 0, halfW, halfH);
            gl.disableScissor();
            gl.blend(false);

            gl.setActiveTexture(GL_TEXTURE0);
            tex->bind();
            tex->setTexParameter(GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            tex->setTexParameter(GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            tex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            tex->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_LINEAR);

            const auto proj = Mat3x3::outputProjection(targetSize, HYPRUTILS_TRANSFORM_NORMAL).projectBox({0.0, 0.0, targetSize.x, targetSize.y}, HYPRUTILS_TRANSFORM_NORMAL, 0.0);
            auto       shader = gl.useShader(gl.getShaderVariant(SH_FRAG_PASSTHRURGBA));
            shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, proj.getMatrix());
            shader->setUniformInt(SHADER_TEX, 0);
            gl.bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            tex->unbind();

            if (auto mipTex = entry.fb->getTexture()) {
                mipTex->bind();
                glGenerateMipmap(GL_TEXTURE_2D);
                mipTex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
                mipTex->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                mipTex->minFilter          = GL_LINEAR_MIPMAP_NEAREST;
                mipTex->magFilter          = GL_LINEAR;
                mipTex->m_type             = tex->m_type;
                mipTex->m_opaque           = tex->m_opaque;
                mipTex->m_imageDescription = tex->m_imageDescription;
                mipTex->unbind();
            }
        }
        gl.blend(prevBlend);

        entry.srcSize    = tex->m_size;
        entry.generation = tex->m_generation;
    }

    entry.lastUsedFrame = m_frame;
    entry.lastUsed      = std::chrono::steady_clock::now();
    gl.scheduleIdleVramTrim();
    return entry.fb ? entry.fb->getTexture() : nullptr;
}
