#include "LerpAppColor.hpp"

#include "../../../desktop/view/window/Window.hpp"
#include "../../../protocols/core/Compositor.hpp"
#include "../../Texture.hpp"

#include <hyprgraphics/egl/Egl.hpp>

#include <GLES3/gl32.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_map>
#include <vector>

namespace {
    // Clear of any 1px top-edge frame highlight.
    constexpr double SAMPLE_Y  = 2;
    constexpr double AGREEMENT = 0.75;

    using Shown = std::vector<std::optional<std::array<double, 3>>>;

    // Reads stored pixels directly; shm textures are not swizzled on readback.
    std::optional<std::vector<uint8_t>> readRow(const SP<Render::ITexture>& tex, int x, int y, int width) {
        GLint previousRead = 0, previousPack = 0;
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousRead);
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &previousPack);
        for (int i = 0; i < 8 && glGetError() != GL_NO_ERROR; ++i) {}

        GLuint fb = 0;
        glGenFramebuffers(1, &fb);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fb);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex->m_texID, 0);

        std::vector<uint8_t> row(sc<size_t>(width) * 4);
        bool                 read = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        if (read) {
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            glReadPixels(x, y, width, 1, GL_RGBA, GL_UNSIGNED_BYTE, row.data());
            read = glGetError() == GL_NO_ERROR;
            glBindBuffer(GL_PIXEL_PACK_BUFFER, previousPack);
        }

        glBindFramebuffer(GL_READ_FRAMEBUFFER, previousRead);
        glDeleteFramebuffers(1, &fb);
        if (!read)
            return std::nullopt;
        return row;
    }

    std::array<double, 4> swizzled(const uint8_t* px, const std::optional<std::array<GLint, 4>>& swizzle, bool opaque) {
        const std::array<double, 4> stored = {px[0] / 255.0, px[1] / 255.0, px[2] / 255.0, px[3] / 255.0};
        auto                        out    = stored;
        if (swizzle) {
            for (int i = 0; i < 4; ++i) {
                switch ((*swizzle)[i]) {
                    case GL_RED: out[i] = stored[0]; break;
                    case GL_GREEN: out[i] = stored[1]; break;
                    case GL_BLUE: out[i] = stored[2]; break;
                    case GL_ALPHA: out[i] = stored[3]; break;
                    case GL_ZERO: out[i] = 0; break;
                    default: out[i] = 1; break;
                }
            }
        }
        if (opaque)
            out[3] = 1;
        return out;
    }

    void lay(const SP<CWLSurfaceResource>& surface, const Vector2D& offset, double x0, double y, Shown& shown) {
        const auto& state = surface->m_current;
        const auto  tex   = state.texture;
        // External (YUV) textures cannot attach to an FBO; rotated buffers are skipped.
        if (!surface->m_mapped || !tex || !tex->ok() || tex->m_texID == 0 || tex->m_type == Render::TEXTURE_EXTERNAL ||
            state.transform != WL_OUTPUT_TRANSFORM_NORMAL || state.size.x <= 0 || state.size.y <= 0)
            return;
        const double ly = y - offset.y;
        if (ly < 0 || ly >= state.size.y)
            return;

        const double shift = x0 + 0.5 - offset.x;
        const int    first = std::max(0, sc<int>(std::ceil(-shift)));
        const int    last  = std::min(sc<int>(shown.size()), sc<int>(std::ceil(state.size.x - shift)));
        if (last <= first)
            return;

        const double scale  = std::max(1, state.scale);
        const CBox   source = state.viewport.hasSource ? state.viewport.source : CBox{{}, state.bufferSize / scale};
        const auto   pixel  = [&](double lx) { return (source.pos() + Vector2D{lx, ly} * (source.size() / state.size)) * scale; };

        const int by  = sc<int>(std::floor(pixel(0).y));
        const int bx0 = std::max(0, sc<int>(std::floor(pixel(first + shift).x)));
        const int bx1 = std::min(sc<int>(tex->m_size.x), sc<int>(std::floor(pixel(last - 1 + shift).x)) + 1);
        if (by < 0 || by >= tex->m_size.y || bx1 <= bx0)
            return;
        const auto pixels = readRow(tex, bx0, by, bx1 - bx0);
        if (!pixels)
            return;

        const auto format  = tex->isDMA() ? nullptr : Hyprgraphics::Egl::getPixelFormatFromDRM(tex->m_drmFormat);
        const auto swizzle = format ? format->swizzle : std::nullopt;
        const bool opaque  = tex->m_type == Render::TEXTURE_RGBX || tex->m_opaque;
        for (int i = first; i < last; ++i) {
            const int bx = sc<int>(std::floor(pixel(i + shift).x)) - bx0;
            if (bx < 0 || bx >= bx1 - bx0)
                continue;
            const auto c = swizzled(&(*pixels)[sc<size_t>(bx) * 4], swizzle, opaque);
            if (c[3] >= 0.98)
                shown[i] = std::array<double, 3>{c[0], c[1], c[2]};
        }
    }
}

std::optional<CHyprColor> LerpDecor::AppColor::top(PHLWINDOW window) {
    const auto root = window ? window->resource() : nullptr;
    if (!root || root->m_current.size.x <= 0 || root->m_current.size.y <= 0)
        return std::nullopt;

    // Exclude client-drawn shadow margins via XDG geometry when present.
    CBox box = {{}, root->m_current.size};
    if (!window->backend().isX11() && !window->backend().geometry().box.empty())
        box = window->backend().geometry().box;

    Shown shown(sc<size_t>(std::max(0.0, std::floor(box.w * 0.8))));
    if (shown.size() < 8)
        return std::nullopt;
    const double x0 = box.x + box.w * 0.1, y = box.y + SAMPLE_Y;
    root->breadthfirst([&](SP<CWLSurfaceResource> surface, const Vector2D& offset, void*) { lay(surface, offset, x0, y, shown); }, nullptr);

    // Bucket nearby colours (5 bits/channel) and average the dominant bucket.
    std::unordered_map<uint32_t, std::pair<int, std::array<double, 3>>> groups;
    for (const auto& c : shown) {
        if (!c)
            continue;
        const auto key = (sc<uint32_t>((*c)[0] * 255) >> 3) << 10 | (sc<uint32_t>((*c)[1] * 255) >> 3) << 5 | (sc<uint32_t>((*c)[2] * 255) >> 3);
        auto& [count, sum] = groups[key];
        ++count;
        for (int ch = 0; ch < 3; ++ch)
            sum[ch] += (*c)[ch];
    }

    const auto best = std::ranges::max_element(groups, {}, [](const auto& g) { return g.second.first; });
    if (best == groups.end() || best->second.first < shown.size() * AGREEMENT)
        return std::nullopt;
    const auto& [count, sum] = best->second;
    return CHyprColor{sc<float>(sum[0] / count), sc<float>(sum[1] / count), sc<float>(sum[2] / count), 1.F};
}
