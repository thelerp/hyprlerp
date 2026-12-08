#include "Kawase.hpp"

#include "../../BackdropHash.hpp"
#include "../../OpenGL.hpp"
#include "../../Renderer.hpp"
#include "../../../config/ConfigValue.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

using namespace Render;
using namespace Render::GL;
using namespace NColorManagement;

namespace {
    namespace BH = Render::BackdropHash;

    uint64_t g_kawaseCacheHits   = 0;
    uint64_t g_kawaseCacheMisses = 0;

    void configureMipTexture(const SP<ITexture>& tex) {
        if (!tex)
            return;
        tex->bind();
        tex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        tex->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        tex->setTexParameter(GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        tex->setTexParameter(GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    void releaseBlurFB(SP<CGLFramebuffer>& fb) {
        if (!fb)
            return;
        fb->release();
        fb.reset();
    }
}

SKawaseCacheStats Render::GL::kawaseCacheStats() {
    return {.hits = g_kawaseCacheHits, .misses = g_kawaseCacheMisses};
}

static SCMSettings blurIntermediateCMSettings(CRenderContext& ctx, bool toIntermediate) {
    const auto WORKBUFFER   = g_pHyprRenderer->workBufferImageDescription(ctx);
    const auto INTERMEDIATE = getDefaultImageDescription();

    const auto SOURCE = toIntermediate ? WORKBUFFER : INTERMEDIATE;

    auto       settings = toIntermediate ? g_pHyprRenderer->getCMSettings(ctx, WORKBUFFER, INTERMEDIATE) : g_pHyprRenderer->getCMSettings(ctx, INTERMEDIATE, WORKBUFFER);

    settings.srcTFRange = {.min = SOURCE->value().getTFMinLuminance(), .max = SOURCE->value().getTFMaxLuminance()};
    auto& range         = toIntermediate ? settings.dstTFRange : settings.srcTFRange;
    range.max           = std::max(range.max, sc<float>(WORKBUFFER->value().luminances.max));
    return settings;
}

CDualKawaseBlurProvider::CDualKawaseBlurProvider(CHyprOpenGLImpl& impl) : CDualKawaseBlurProvider(impl, makeUnique<CDefaultBlurMaterial>()) {
    ;
}

CDualKawaseBlurProvider::CDualKawaseBlurProvider(CHyprOpenGLImpl& impl, UP<IGLBlurMaterial> material) : m_impl(impl), m_material(std::move(material)) {
    RASSERT(m_material, "Cannot create a dual Kawase blur provider without a material");
    ;
}

eBlurType CDualKawaseBlurProvider::type() const noexcept {
    return m_material->type();
}

bool CDualKawaseBlurProvider::isAnimated(CRenderContext& ctx) const noexcept {
    return m_material->isAnimated(ctx);
}

bool CDualKawaseBlurProvider::requiresLiveBlur() const noexcept {
    return m_material->requirements().liveBlur;
}

float Render::GL::dualKawaseDamageRadius(int64_t size, int64_t passes) {
    const auto blurPasses       = std::clamp(passes, sc<int64_t>(1), sc<int64_t>(8));
    const auto accumulatedScale = (1 << blurPasses) - 1;
    return 2.F * std::max(size, sc<int64_t>(1)) * accumulatedScale;
}

void CDualKawaseBlurProvider::expandDamage(CRegion& damage, float multiplier) const {
    damage.expand(damageRadius() * multiplier);
}

void CDualKawaseBlurProvider::expandDamage(const CRenderContext& ctx, CRegion& damage, float multiplier) const {
    damage.expand((ctx.m_data.pMonitor ? damageRadius(ctx) : damageRadius()) * multiplier);
}

float CDualKawaseBlurProvider::damageRadius() const {
    static auto PBLURSIZE   = CConfigValue<Config::INTEGER>("decoration:blur:size");
    static auto PBLURPASSES = CConfigValue<Config::INTEGER>("decoration:blur:passes");

    const auto  passes       = m_material->blurPasses(*PBLURPASSES);
    const float kawaseRadius = passes > 0 ? dualKawaseDamageRadius(m_material->blurSizeForDamage(*PBLURSIZE), passes) : 0.F;
    return kawaseRadius + m_material->sampleRadius();
}

float CDualKawaseBlurProvider::damageRadius(const CRenderContext& ctx) const {
    static auto PBLURSIZE   = CConfigValue<Config::INTEGER>("decoration:blur:size");
    static auto PBLURPASSES = CConfigValue<Config::INTEGER>("decoration:blur:passes");

    const auto  passes       = m_material->blurPasses(ctx, *PBLURPASSES);
    const float kawaseRadius = passes > 0 ? dualKawaseDamageRadius(m_material->blurSizeForDamage(ctx, *PBLURSIZE), passes) : 0.F;
    return kawaseRadius + m_material->sampleRadius(ctx);
}

CDualKawaseBlurProvider::SMonitorBlurPyramid* CDualKawaseBlurProvider::acquirePyramid(CRenderContext& ctx, DRMFormat format, int64_t maxLevel, bool needHalfUp) {
    const auto pMonitor = ctx.m_data.pMonitor;
    if (!pMonitor)
        return nullptr;

    std::erase_if(m_pyramids, [](const auto& p) { return p.monitor.expired(); });

    SMonitorBlurPyramid* found = nullptr;
    for (auto& p : m_pyramids) {
        if (p.monitor == pMonitor) {
            found = &p;
            break;
        }
    }
    if (!found) {
        m_pyramids.emplace_back(SMonitorBlurPyramid{.monitor = pMonitor});
        found = &m_pyramids.back();
    }

    const Vector2D monSize = pMonitor->m_transformedSize;
    if (found->monitorSize != monSize || found->format != format) {
        for (auto& lvl : found->levels)
            lvl.reset();
        found->halfUp.reset();
        found->entries.clear();
        found->paramsHash  = 0;
        found->monitorSize = monSize;
        found->format      = format;
    }

    const int monW    = std::max(1, sc<int>(monSize.x));
    const int monH    = std::max(1, sc<int>(monSize.y));
    const int clamped = std::clamp<int>(sc<int>(maxLevel), 0, 8);
    auto      ensureFB = [&](SP<CGLFramebuffer>& fb, const std::string& name, int w, int h) -> bool {
        if (!fb)
            fb = makeShared<CGLFramebuffer>(name);
        if (!fb->isAllocated() || sc<int>(fb->m_size.x) != w || sc<int>(fb->m_size.y) != h || fb->m_drmFormat != format) {
            if (!fb->alloc(w, h, format))
                return false;
            configureMipTexture(fb->getTexture());
            found->entries.clear();
        }
        return true;
    };

    for (int i = 1; i <= clamped; ++i) {
        const int lvlW = std::max(1, (monW + (1 << i) - 1) >> i);
        const int lvlH = std::max(1, (monH + (1 << i) - 1) >> i);
        if (!ensureFB(found->levels[i], "kawase-mip-" + std::to_string(i), lvlW, lvlH))
            return nullptr;
    }
    for (int i = clamped + 1; i < sc<int>(found->levels.size()); ++i)
        releaseBlurFB(found->levels[i]);

    if (needHalfUp) {
        const int halfW = std::max(1, (monW + 1) >> 1);
        const int halfH = std::max(1, (monH + 1) >> 1);
        if (!ensureFB(found->halfUp, "kawase-half-up", halfW, halfH))
            return nullptr;
    } else
        releaseBlurFB(found->halfUp);

    return found;
}

SP<CGLFramebuffer> CDualKawaseBlurProvider::blurGL(CRenderContext& ctx, SP<CGLFramebuffer> source, float strength, const CRegion& originalDamage, const SBlurContext& context) {
    TRACY_GPU_ZONE("RenderBlurFramebufferWithDamage");
    auto&             m_renderData = ctx.m_data;

    const auto        BLENDBEFORE = m_impl.m_blend;
    const auto        monW        = sc<int>(m_renderData.pMonitor->m_transformedSize.x);
    const auto        monH        = sc<int>(m_renderData.pMonitor->m_transformedSize.y);
    const CScopeGuard restoreState([&] {
        m_impl.blend(BLENDBEFORE);
        m_impl.setViewport(0, 0, monW, monH);
    });
    m_impl.blend(false);
    m_impl.setCapStatus(GL_STENCIL_TEST, false);

    CBox                       MONITORBOX = {0, 0, m_renderData.pMonitor->m_transformedSize.x, m_renderData.pMonitor->m_transformedSize.y};
    const auto&                glMatrix   = g_pHyprRenderer->projectBoxToTarget(ctx, MONITORBOX);

    static auto                PBLURSIZE             = CConfigValue<Config::INTEGER>("decoration:blur:size");
    static auto                PBLURPASSES           = CConfigValue<Config::INTEGER>("decoration:blur:passes");
    static auto                PBLURVIBRANCY         = CConfigValue<Config::FLOAT>("decoration:blur:vibrancy");
    static auto                PBLURVIBRANCYDARKNESS = CConfigValue<Config::FLOAT>("decoration:blur:vibrancy_darkness");
    static auto                PBLURCONTRAST         = CConfigValue<Config::FLOAT>("decoration:blur:contrast");
    static auto                PBLURBRIGHTNESS       = CConfigValue<Config::FLOAT>("decoration:blur:brightness");

    const auto                 BLUR_PASSES = std::clamp<int64_t>(m_material->blurPasses(ctx, *PBLURPASSES), 0, 8);
    const float                BLUR_RADIUS = m_material->blurSize(ctx, *PBLURSIZE, strength);

    CRegion                    outputDamage{originalDamage};
    outputDamage.intersect(MONITORBOX);

    const SBlurMaterialContext materialContext{
        .blurContext  = context,
        .outputDamage = outputDamage,
        .strength     = strength,
    };
    m_material->prepareForFrame(ctx, materialContext);

    const auto MATERIAL_REQUIREMENTS   = m_material->requirements();
    const bool REQUIRES_PREPARED_INPUT = MATERIAL_REQUIREMENTS.preparedInput;
    const bool RAW_BACKDROP            = MATERIAL_REQUIREMENTS.rawBackdrop;
    const bool skipCM                  = !m_impl.m_cmSupported || !g_pHyprRenderer->workBufferImageDescription(ctx)->needsCM(getDefaultImageDescription());
    const bool skipPrepare             = RAW_BACKDROP && skipCM && !REQUIRES_PREPARED_INPUT;
    const bool cacheableMaterial = (RAW_BACKDROP || MATERIAL_REQUIREMENTS.finishFragment == SH_FRAG_BLURFINISH) && !REQUIRES_PREPARED_INPUT;
    const bool halfResFinish     = cacheableMaterial && BLUR_PASSES >= 1;
    const bool singlePassHalfUp  = halfResFinish && BLUR_PASSES == 1;
    const bool directFinish      = context.skipFinish && RAW_BACKDROP && skipCM && halfResFinish && !outputDamage.empty();

    SP<CGLFramebuffer> POUTPUTFB;
    if (!directFinish) {
        POUTPUTFB = dynamicPointerCast<CGLFramebuffer>(g_pHyprRenderer->getWorkBuffer(ctx));
        if (!POUTPUTFB)
            return nullptr;
    }

    const DRMFormat      pyramidFormat = POUTPUTFB ? POUTPUTFB->m_drmFormat : source->m_drmFormat;
    const bool           wantCache     = ctx.m_backdropHash != 0 && halfResFinish && !ctx.readOnlyEffects() && ctx.m_mode == RENDER_MODE_NORMAL &&
        source == ctx.m_data.currentFB && !outputDamage.empty();

    SMonitorBlurPyramid* pyramid = BLUR_PASSES > 0 ? acquirePyramid(ctx, pyramidFormat, BLUR_PASSES, singlePassHalfUp) : nullptr;
    if (BLUR_PASSES == 0 && ctx.m_data.pMonitor) {
        for (auto& p : m_pyramids) {
            if (p.monitor != ctx.m_data.pMonitor)
                continue;
            for (auto& lvl : p.levels)
                releaseBlurFB(lvl);
            releaseBlurFB(p.halfUp);
            p.entries.clear();
            break;
        }
    }
    if (BLUR_PASSES > 0 && !pyramid)
        return nullptr;

    const bool canUseCache = pyramid && wantCache;
    const auto cacheFB     = pyramid ? (singlePassHalfUp ? pyramid->halfUp : pyramid->levels[1]) : SP<CGLFramebuffer>{};

    auto findCacheEntry = [](SMonitorBlurPyramid& p, uint64_t hash) -> SKawaseCacheEntry* {
        for (auto& e : p.entries) {
            if (e.belowHash == hash)
                return &e;
        }
        return nullptr;
    };

    auto evictCacheRegion = [](SMonitorBlurPyramid& p, const CRegion& written, uint64_t keepHash) {
        for (auto& e : p.entries) {
            if (e.belowHash != keepHash)
                e.validRegion.subtract(written);
        }
        std::erase_if(p.entries, [](const auto& e) { return e.validRegion.empty(); });
    };

    CRegion kawaseTargetDamage = outputDamage;
    bool    cacheHit           = false;
    if (canUseCache) {
        uint64_t paramsHash = BH::SEED;
        BH::mix(paramsHash, sc<uint64_t>(BLUR_PASSES));
        BH::mixFloat(paramsHash, BLUR_RADIUS);
        BH::mix(paramsHash, (skipPrepare ? 1ULL : 0ULL) | (RAW_BACKDROP ? 2ULL : 0ULL) | (skipCM ? 4ULL : 0ULL));
        if (!RAW_BACKDROP) {
            BH::mixFloat(paramsHash, *PBLURVIBRANCY);
            BH::mixFloat(paramsHash, *PBLURVIBRANCYDARKNESS);
            BH::mixFloat(paramsHash, *PBLURCONTRAST);
            BH::mixFloat(paramsHash, *PBLURBRIGHTNESS);
        }
        if (pyramid->paramsHash != paramsHash) {
            pyramid->entries.clear();
            pyramid->paramsHash = paramsHash;
        }

        const float        samplePad   = std::ceil(m_material->sampleRadius(ctx)) + 2.F;
        const CRegion      cacheNeeded = outputDamage.copy().expand(samplePad).intersect(MONITORBOX);
        SKawaseCacheEntry* entry       = findCacheEntry(*pyramid, ctx.m_backdropHash);
        CRegion            missing     = entry ? cacheNeeded.copy().subtract(entry->validRegion) : cacheNeeded.copy();

        if (missing.empty()) {
            cacheHit = true;
            g_kawaseCacheHits++;
        } else {
            g_kawaseCacheMisses++;
            kawaseTargetDamage = std::move(missing);
        }
    }

    SP<CGLFramebuffer> currentRenderToFB = source;
    SP<CGLFramebuffer> PPREPAREDFB;

    if (!cacheHit) {
        CRegion workingDamage{kawaseTargetDamage};
        workingDamage.expand(damageRadius(ctx));
        workingDamage.intersect(MONITORBOX);

        if (!skipPrepare) {
            PPREPAREDFB = dynamicPointerCast<CGLFramebuffer>(g_pHyprRenderer->getWorkBuffer(ctx));
            if (!PPREPAREDFB)
                return nullptr;

            PPREPAREDFB->bind();
            PPREPAREDFB->clearAfterInvalidation();
            m_impl.setViewport(0, 0, monW, monH);

            m_impl.setActiveTexture(GL_TEXTURE0);
            auto currentTex = source->getTexture();
            currentTex->bind();
            currentTex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);

            WP<CShader> shader;
            if (!skipCM) {
                const auto settings = blurIntermediateCMSettings(ctx, /* toIntermediate */ true);
                shader              = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLURPREPARE, SH_FEAT_CM, settings.sourceTF, settings.targetTF));

                m_impl.passCMUniforms(shader, g_pHyprRenderer->workBufferImageDescription(ctx), getDefaultImageDescription(), false, -1.F, -1, settings);
            } else
                shader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLURPREPARE));

            shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, glMatrix.getMatrix());
            shader->setUniformFloat(SHADER_CONTRAST, RAW_BACKDROP ? 1.0F : *PBLURCONTRAST);
            shader->setUniformFloat(SHADER_BRIGHTNESS, RAW_BACKDROP ? 1.0F : *PBLURBRIGHTNESS);
            shader->setUniformInt(SHADER_TEX, 0);

            glBindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
            if (!workingDamage.empty()) {
                workingDamage.forEachRect([this, &ctx](const auto& RECT) {
                    m_impl.scissor(ctx, &RECT, false);
                    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                });
            }
            glBindVertexArray(0);
            currentRenderToFB = PPREPAREDFB;
        }

        if (BLUR_PASSES > 0 && !workingDamage.empty()) {
            auto runMipPass = [&](WP<CShader> shader, ePreparedFragmentShader frag, const SP<CGLFramebuffer>& srcFB, const SP<CGLFramebuffer>& dstFB, const CRegion& monDamage) {
                const int  dstW = std::max(1, sc<int>(dstFB->m_size.x));
                const int  dstH = std::max(1, sc<int>(dstFB->m_size.y));
                const float srcW = std::max(1.F, sc<float>(srcFB->m_size.x));
                const float srcH = std::max(1.F, sc<float>(srcFB->m_size.y));

                dstFB->bind();
                m_impl.setViewport(0, 0, dstW, dstH);

                m_impl.setActiveTexture(GL_TEXTURE0);
                auto srcTex = srcFB->getTexture();
                configureMipTexture(srcTex);

                const auto levelProj = Mat3x3::outputProjection({sc<double>(dstW), sc<double>(dstH)}, HYPRUTILS_TRANSFORM_NORMAL)
                                           .projectBox({0.0, 0.0, sc<double>(dstW), sc<double>(dstH)}, HYPRUTILS_TRANSFORM_NORMAL, 0.0);

                shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, levelProj.getMatrix());
                shader->setUniformFloat(SHADER_RADIUS, BLUR_RADIUS);
                if (frag == SH_FRAG_BLUR1) {
                    shader->setUniformFloat2(SHADER_HALFPIXEL, 1.0f / srcW, 1.0f / srcH);
                    shader->setUniformInt(SHADER_PASSES, sc<int>(BLUR_PASSES));
                    shader->setUniformFloat(SHADER_VIBRANCY, RAW_BACKDROP ? 0.0F : *PBLURVIBRANCY);
                    shader->setUniformFloat(SHADER_VIBRANCY_DARKNESS, RAW_BACKDROP ? 0.0F : *PBLURVIBRANCYDARKNESS);
                } else
                    shader->setUniformFloat2(SHADER_HALFPIXEL, 0.25f / srcW, 0.25f / srcH);
                shader->setUniformInt(SHADER_TEX, 0);

                CRegion levelDamage = monDamage.copy();
                levelDamage.scale({sc<double>(dstW) / MONITORBOX.width, sc<double>(dstH) / MONITORBOX.height});
                levelDamage.expand(2.0);
                levelDamage.intersect(CBox{0.0, 0.0, sc<double>(dstW), sc<double>(dstH)});

                glBindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
                if (!levelDamage.empty()) {
                    levelDamage.forEachRect([this, &ctx](const auto& RECT) {
                        m_impl.scissor(ctx, &RECT, false);
                        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                    });
                }
                glBindVertexArray(0);
            };

            auto downShader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR1));
            for (int64_t i = 1; i <= BLUR_PASSES; ++i) {
                const auto& srcFB = (i == 1) ? currentRenderToFB : pyramid->levels[i - 1];
                runMipPass(downShader, SH_FRAG_BLUR1, srcFB, pyramid->levels[i], workingDamage);
            }

            if (singlePassHalfUp) {
                auto           upShader   = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR2));
                const CRegion& passDamage = canUseCache ? kawaseTargetDamage : workingDamage;
                runMipPass(upShader, SH_FRAG_BLUR2, pyramid->levels[1], pyramid->halfUp, passDamage);
                currentRenderToFB = pyramid->halfUp;
            } else {
                const int64_t minUpPass = halfResFinish ? 1 : 0;
                if (BLUR_PASSES - 1 >= minUpPass) {
                    auto upShader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR2));
                    for (int64_t i = BLUR_PASSES - 1; i >= minUpPass; --i) {
                        const CRegion& passDamage = (canUseCache && i == minUpPass) ? kawaseTargetDamage : workingDamage;
                        if (i == 0) {
                            auto fullUpFB = dynamicPointerCast<CGLFramebuffer>(g_pHyprRenderer->getWorkBuffer(ctx));
                            if (!fullUpFB)
                                return nullptr;
                            fullUpFB->bind();
                            fullUpFB->clearAfterInvalidation();
                            runMipPass(upShader, SH_FRAG_BLUR2, pyramid->levels[1], fullUpFB, passDamage);
                            currentRenderToFB = fullUpFB;
                        } else {
                            runMipPass(upShader, SH_FRAG_BLUR2, pyramid->levels[i + 1], pyramid->levels[i], passDamage);
                        }
                    }
                }

                if (halfResFinish)
                    currentRenderToFB = pyramid->levels[1];
            }

            if (canUseCache) {
                evictCacheRegion(*pyramid, kawaseTargetDamage.copy().expand(4.F).intersect(MONITORBOX), ctx.m_backdropHash);
                auto* entry = findCacheEntry(*pyramid, ctx.m_backdropHash);
                if (!entry) {
                    if (pyramid->entries.size() >= 16)
                        pyramid->entries.erase(pyramid->entries.begin());
                    pyramid->entries.emplace_back(SKawaseCacheEntry{.belowHash = ctx.m_backdropHash});
                    entry = &pyramid->entries.back();
                }
                entry->validRegion.add(kawaseTargetDamage);
            } else {
                evictCacheRegion(*pyramid, workingDamage.copy().expand(2.F).intersect(MONITORBOX), 0);
            }
        }
    } else {
        currentRenderToFB = cacheFB;
    }

    if (directFinish) {
        if (context.skippedFinishOut)
            *context.skippedFinishOut = true;
        if (currentRenderToFB && currentRenderToFB->getTexture()) {
            m_impl.setActiveTexture(GL_TEXTURE0);
            configureMipTexture(currentRenderToFB->getTexture());
        }
        return currentRenderToFB;
    }

    {
        static auto PBLURNOISE = CConfigValue<Config::FLOAT>("decoration:blur:noise");

        POUTPUTFB->bind();
        POUTPUTFB->clearAfterInvalidation();
        m_impl.setViewport(0, 0, monW, monH);

        m_impl.setActiveTexture(GL_TEXTURE0);
        auto currentTex = currentRenderToFB->getTexture();
        configureMipTexture(currentTex);

        if (REQUIRES_PREPARED_INPUT && PPREPAREDFB) {
            m_impl.setActiveTexture(GL_TEXTURE1);
            auto preparedTex = PPREPAREDFB->getTexture();
            preparedTex->bind();
            preparedTex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            m_impl.setActiveTexture(GL_TEXTURE0);
        }

        WP<CShader> shader;
        if (!skipCM) {
            const auto settings = blurIntermediateCMSettings(ctx, /* toIntermediate */ false);
            shader              = m_impl.useShader(m_impl.getShaderVariant(MATERIAL_REQUIREMENTS.finishFragment, SH_FEAT_CM, settings.sourceTF, settings.targetTF));

            m_impl.passCMUniforms(shader, getDefaultImageDescription(), g_pHyprRenderer->workBufferImageDescription(ctx), false, -1.F, -1, settings);
        } else
            shader = m_impl.useShader(m_impl.getShaderVariant(MATERIAL_REQUIREMENTS.finishFragment));

        shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, glMatrix.getMatrix());
        shader->setUniformFloat(SHADER_NOISE, RAW_BACKDROP ? 0.0F : *PBLURNOISE);
        shader->setUniformFloat(SHADER_BRIGHTNESS, RAW_BACKDROP ? 1.0F : *PBLURBRIGHTNESS);
        shader->setUniformInt(SHADER_TEX, 0);
        if (REQUIRES_PREPARED_INPUT)
            shader->setUniformInt(SHADER_SHARP_TEX, 1);
        if (RAW_BACKDROP)
            shader->setUniformFloat(SHADER_LIQUID_UV_SCALE, 1.0F);
        m_material->bindFinish(ctx, shader, materialContext);

        glBindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
        if (!outputDamage.empty()) {
            outputDamage.forEachRect([this, &ctx](const auto& RECT) {
                m_impl.scissor(ctx, &RECT, false /* this region is already transformed */);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            });
        }
        glBindVertexArray(0);
    }

    POUTPUTFB->getTexture()->unbind();
    return POUTPUTFB;
}
