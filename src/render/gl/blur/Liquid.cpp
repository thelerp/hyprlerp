#include "Liquid.hpp"

#include "../../OpenGL.hpp"
#include "../../Renderer.hpp"
#include "../../Shader.hpp"
#include "../../ShaderLoader.hpp"
#include "../GLFramebuffer.hpp"
#include "../../../state/MonitorState.hpp"
#include "../../../config/ConfigValue.hpp"
#include "../../../event/EventBus.hpp"
#include "../../../helpers/Color.hpp"
#include "../../../input/InputManager.hpp"
#include "../../../output/Monitor.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <drm_fourcc.h>

using namespace Render;
using namespace Render::GL;

static constexpr double LIQUID_AMBIENT_LIGHT_X = 0.0;
static constexpr double LIQUID_AMBIENT_LIGHT_Y = -1.0;
static uint64_t         g_liquidMaskBuilds     = 0;

eLiquidStyle            Render::GL::liquidStyleForVariant(std::optional<eBlurType> variant) noexcept {
    if (!variant.has_value())
        return eLiquidStyle::REGULAR;
    switch (*variant) {
        case eBlurType::BLUR_LIQUID_CLEAR: return eLiquidStyle::CLEAR;
        case eBlurType::BLUR_LIQUID_CONTROL: return eLiquidStyle::CONTROL;
        default: return eLiquidStyle::REGULAR;
    }
}

float Render::GL::liquidStyleBlurRadius(float baseBlur, eLiquidStyle style) noexcept {
    const float b = std::max(baseBlur, 0.0F);
    if (b <= 0.0F)
        return 0.0F;
    switch (style) {
        case eLiquidStyle::CLEAR: return std::clamp(b * 1.10F, 0.0F, 100.0F);
        case eLiquidStyle::CONTROL: return std::clamp(b * 1.55F, 0.0F, 100.0F);
        case eLiquidStyle::REGULAR:
        default: return std::clamp(b * 3.60F, 0.0F, 100.0F);
    }
}

SLiquidSdfGeometry Render::GL::computeLiquidSdfGeometry(const CBox& box, float minStep) {
    const float maxDim   = std::max(sc<float>(box.width), sc<float>(box.height));
    const float rawStep  = std::ceil((maxDim + (2.0F * sc<float>(LIQUID_SDF_PADDING))) / sc<float>(LIQUID_SDF_MAX_TEXELS - (2 * LIQUID_SDF_PADDING)));
    const float areaDim  = std::sqrt(std::max(sc<float>(box.width), 0.0F) * std::max(sc<float>(box.height), 0.0F));
    const float autoStep = std::clamp(std::ceil(areaDim / LIQUID_SDF_AUTO_TARGET_DIM), 1.0F, 4.0F);
    const float baseStep = minStep >= 1.0F ? std::clamp(std::floor(minStep), 1.0F, 4.0F) : autoStep;
    const float texelPx  = std::max(baseStep, rawStep);
    const float maskW    = std::ceil(sc<float>(box.width) / texelPx) + (2.0F * sc<float>(LIQUID_SDF_PADDING));
    const float maskH    = std::ceil(sc<float>(box.height) / texelPx) + (2.0F * sc<float>(LIQUID_SDF_PADDING));

    return {
        .maskSize = {maskW, maskH},
        .sdfRect  = {box.x - (sc<double>(LIQUID_SDF_PADDING) * texelPx), box.y - (sc<double>(LIQUID_SDF_PADDING) * texelPx), maskW * texelPx, maskH * texelPx},
        .texelPx  = texelPx,
    };
}

Vector2D Render::GL::liquidScratchAllocSize(const Vector2D& currentSize, const Vector2D& neededSize) {
    return {
        std::max(currentSize.x, neededSize.x),
        std::max(currentSize.y, neededSize.y),
    };
}

int Render::GL::liquidJfaInitialStep(float maxDistance, float texelPx) {
    const int reach    = std::max(1, sc<int>(std::ceil(maxDistance / std::max(texelPx, 1.0F))) + 2);
    int       jumpStep = 1;
    while (jumpStep * 2 <= reach)
        jumpStep *= 2;
    return jumpStep;
}

float Render::GL::liquidMaxDistance(float bezelWidth) {
    return std::max(bezelWidth, 1.0F) * 1.25F;
}

float Render::GL::liquidSizeScale(const CBox& box, float pxScale) {
    const float minDim = std::min(sc<float>(box.width), sc<float>(box.height));
    if (minDim <= 0.0F)
        return 1.0F;
    const float refDim = 180.0F * std::clamp(pxScale, 0.5F, 2.5F);
    return std::clamp(minDim / refDim, 0.45F, 1.0F);
}

float Render::GL::liquidMonitorScale(const Vector2D& monitorSize, float scale) {
    const float shortSide = std::min(sc<float>(monitorSize.x), sc<float>(monitorSize.y));
    if (shortSide <= 0.0F)
        return 1.0F;
    const float resRatio = shortSide / 2160.0F;
    const float dpiRatio = std::max(scale, 0.5F) / 1.5F;
    return std::clamp(std::sqrt(resRatio * dpiRatio), 0.40F, 1.50F);
}

float Render::GL::liquidDispersionScale(const Vector2D& monitorSize) {
    const float shortSide = std::min(sc<float>(monitorSize.x), sc<float>(monitorSize.y));
    if (shortSide <= 0.0F)
        return 1.0F;
    return std::clamp(shortSide / 2160.0F, 0.45F, 1.35F);
}

float Render::GL::liquidPixelScale(float scale) {
    if (scale <= 0.0F)
        return 1.0F;
    return std::clamp(scale / 1.5F, 0.65F, 2.0F);
}

Vector2D Render::GL::liquidLightDirection(const CBox& sdfRect, const Vector2D& pointerPx, bool hasPointer, float pxScale) {
    const Vector2D amb = {LIQUID_AMBIENT_LIGHT_X, LIQUID_AMBIENT_LIGHT_Y};

    if (!hasPointer || sdfRect.width <= 0.0 || sdfRect.height <= 0.0)
        return amb;

    const Vector2D center = {sdfRect.x + (sdfRect.width * 0.5), sdfRect.y + (sdfRect.height * 0.5)};
    const Vector2D delta  = pointerPx - center;
    const double   dist   = std::hypot(delta.x, delta.y);
    if (dist < 1e-3)
        return amb;

    const double   reach  = std::max(std::max(sdfRect.width, sdfRect.height) * 1.25, 400.0 * std::clamp(pxScale, 0.5F, 2.5F));
    const double   weight = 0.22 * std::exp(-dist / reach);
    const Vector2D dir    = {delta.x / dist, delta.y / dist};

    Vector2D       blended = {
        amb.x + ((dir.x - amb.x) * weight),
        std::min(-0.25, amb.y + ((dir.y - amb.y) * weight)),
    };
    const double len = std::hypot(blended.x, blended.y);
    return len > 1e-4 ? Vector2D{blended.x / len, blended.y / len} : amb;
}

int64_t Render::GL::liquidBlurPasses(float blurRadius) {
    const float r = std::max(blurRadius, 0.0F);
    if (r <= 0.0F)
        return 0;
    return std::clamp<int64_t>(sc<int64_t>(std::ceil(std::log2(std::max(r, 1.0F) / 8.0F))) + 1, 1, 6);
}

float Render::GL::liquidBlurSize(float blurRadius, int64_t passes, float strength) {
    const float r = std::max(blurRadius, 0.0F);
    if (r <= 0.0F || passes <= 0)
        return 0.0F;
    const uint64_t clamped = sc<uint64_t>(std::clamp<int64_t>(passes, 0, 16));
    return (r / sc<float>(uint64_t{1} << clamped)) * std::clamp(strength, 0.0F, 1.0F);
}

int64_t Render::GL::liquidBlurSizeForDamage(float blurRadius) {
    const float r = std::max(blurRadius, 0.0F);
    if (r <= 0.0F)
        return 0;
    const uint64_t passes = sc<uint64_t>(liquidBlurPasses(r));
    return std::lround(std::ceil(r / sc<float>(uint64_t{1} << passes)));
}

float Render::GL::liquidSampleRadius(float strength, float thickness, float dispersion) {
    if (strength <= 0.0F)
        return 0.0F;

    const float clampedThickness  = std::max(thickness, 0.0F);
    const float clampedDispersion = std::clamp(dispersion, 0.0F, 0.5F);
    return std::ceil(clampedThickness * (1.0F + clampedDispersion)) + 2.0F;
}

float Render::GL::liquidDamageRadius(float blurRadius, float strength, float thickness, float dispersion) {
    const auto  passes       = liquidBlurPasses(blurRadius);
    const float kawaseRadius = passes > 0 ? dualKawaseDamageRadius(liquidBlurSizeForDamage(blurRadius), passes) : 0.F;
    return kawaseRadius + liquidSampleRadius(strength, thickness, dispersion);
}

uint64_t Render::GL::liquidMaskBuildCount() {
    return g_liquidMaskBuilds;
}

bool Render::GL::shouldReleaseLiquidScratch(uint32_t idleFrames, bool liquidEnabled) {
    return !liquidEnabled || idleFrames >= LIQUID_SCRATCH_IDLE_RELEASE_FRAMES;
}

void Render::GL::releaseLiquidScratchFBs(CHyprOpenGLImpl& impl) {
    impl.m_liquidScratchFBs = {};
    impl.m_liquidFinalFBPool.clear();
    impl.m_liquidScratchIdleFrames = 0;
}

void Render::GL::tickLiquidScratchIdle(CHyprOpenGLImpl& impl) {
    const bool hasScratch = std::ranges::any_of(impl.m_liquidScratchFBs, [](const auto& fb) { return fb && fb->isAllocated(); }) || !impl.m_liquidFinalFBPool.empty();
    if (!hasScratch) {
        impl.m_liquidScratchIdleFrames = 0;
        return;
    }

    static auto PLIQUIDENABLED = CConfigValue<Config::INTEGER>("decoration:lerp_liquid:enabled");
    if (shouldReleaseLiquidScratch(++impl.m_liquidScratchIdleFrames, *PLIQUIDENABLED != 0))
        releaseLiquidScratchFBs(impl);
}

int Render::GL::uploadBlurShapes(WP<CShader> shader, std::span<const SBlurShape> shapes, CBox* outBounds, Vector2D shapeBlend) {
    const int shapeCount = sc<int>(std::min(shapes.size(), MAX_BLUR_SHAPES));
    shader->setUniformInt(SHADER_BLUR_SHAPE_COUNT, shapeCount);
    shader->setUniformFloat2(SHADER_BLUR_SHAPE_BLEND, shapeCount >= 2 ? sc<float>(std::max(0.0, shapeBlend.x)) : 0.F,
                             shapeCount >= 2 ? sc<float>(std::max(0.0, shapeBlend.y)) : 0.F);
    if (shapeCount <= 0)
        return 0;

    std::array<float, MAX_BLUR_SHAPES * 4> extents{};
    std::array<float, MAX_BLUR_SHAPES * 2> params{};
    double                                 minX = shapes[0].box.x;
    double                                 minY = shapes[0].box.y;
    double                                 maxX = shapes[0].box.x + shapes[0].box.width;
    double                                 maxY = shapes[0].box.y + shapes[0].box.height;
    for (int i = 0; i < shapeCount; ++i) {
        const auto& sh     = shapes[i];
        extents[i * 4 + 0] = sc<float>(sh.box.x);
        extents[i * 4 + 1] = sc<float>(sh.box.y);
        extents[i * 4 + 2] = sc<float>(sh.box.width);
        extents[i * 4 + 3] = sc<float>(sh.box.height);
        params[i * 2 + 0]  = std::max(sh.radius.max(), 0.F);
        params[i * 2 + 1]  = std::clamp(sh.alpha, 0.F, 1.F);
        if (outBounds) {
            minX = std::min(minX, sh.box.x);
            minY = std::min(minY, sh.box.y);
            maxX = std::max(maxX, sh.box.x + sh.box.width);
            maxY = std::max(maxY, sh.box.y + sh.box.height);
        }
    }

    shader->setUniform4fv(SHADER_BLUR_SHAPE_EXTENTS, shapeCount, std::span<const float>{extents.data(), sc<size_t>(shapeCount) * 4});
    shader->setUniform2fv(SHADER_BLUR_SHAPE_PARAMS, shapeCount, std::span<const float>{params.data(), sc<size_t>(shapeCount) * 2});
    if (outBounds)
        *outBounds = CBox{minX, minY, maxX - minX, maxY - minY};
    return shapeCount;
}

static bool matches(const SLiquidMaskCache& cache, const CBox& box, const SLiquidSdfGeometry& geom, float maxDistance, float alphaThreshold, float coverageAlpha,
                    uint64_t commitRev, const std::array<float, 4>& liquidKey, bool matchOrigin, bool matchCommit = true) {
    if (!cache.valid || !cache.finalFB || !cache.finalFB->isAllocated() || (matchCommit && cache.commitRevision != commitRev))
        return false;
    if (cache.finalFB->m_size.x + 0.5 < geom.maskSize.x || cache.finalFB->m_size.y + 0.5 < geom.maskSize.y)
        return false;
    if (std::abs(cache.sdfStep - geom.texelPx) >= 1e-4F)
        return false;
    if (std::abs((cache.sdfRect.x - cache.renderBox.x) - (geom.sdfRect.x - box.x)) >= 0.01 || std::abs((cache.sdfRect.y - cache.renderBox.y) - (geom.sdfRect.y - box.y)) >= 0.01)
        return false;
    if (matchOrigin && (std::abs(cache.renderBox.x - box.x) >= 0.01 || std::abs(cache.renderBox.y - box.y) >= 0.01))
        return false;
    if (std::abs(cache.renderBox.width - box.width) >= 0.01 || std::abs(cache.renderBox.height - box.height) >= 0.01 || std::abs(cache.maxDistance - maxDistance) >= 1e-4F ||
        std::abs(cache.alphaThreshold - alphaThreshold) >= 1e-5F || std::abs(cache.coverageAlpha - coverageAlpha) >= 1e-5F)
        return false;
    for (size_t i = 0; i < liquidKey.size(); ++i) {
        if (std::abs(cache.liquidKey[i] - liquidKey[i]) >= 1e-5F)
            return false;
    }
    return true;
}

static bool ensureScratchFB(SP<CGLFramebuffer>& fb, const char* name, int minW, int minH) {
    if (!fb)
        fb = makeShared<CGLFramebuffer>(name);
    if (fb->isAllocated() && sc<int>(fb->m_size.x) >= minW && sc<int>(fb->m_size.y) >= minH && fb->m_drmFormat == DRM_FORMAT_ABGR16161616F)
        return true;
    const auto allocSize = liquidScratchAllocSize(fb->isAllocated() ? fb->m_size : Vector2D{}, {sc<double>(minW), sc<double>(minH)});
    return fb->alloc(sc<int>(allocSize.x), sc<int>(allocSize.y), DRM_FORMAT_ABGR16161616F);
}

static GLuint ensureLinearSampler(CHyprOpenGLImpl& impl) {
    if (!impl.m_liquidLinearSampler) {
        glGenSamplers(1, &impl.m_liquidLinearSampler);
        glSamplerParameteri(impl.m_liquidLinearSampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glSamplerParameteri(impl.m_liquidLinearSampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glSamplerParameteri(impl.m_liquidLinearSampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glSamplerParameteri(impl.m_liquidLinearSampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    return impl.m_liquidLinearSampler;
}

bool Render::GL::buildLiquidSdfMask(CHyprOpenGLImpl& impl, SLiquidMaskCache& cache, SP<ITexture> surfaceTex, const CBox& box, float maxDistance, float alphaThreshold,
                                    float coverageAlpha, uint64_t commitRev, const std::array<float, 4>& liquidKey, float minStep, const CBox& surfaceBox,
                                    const CRegion* visibleRegion) {
    if (!impl.m_exts.EXT_color_buffer_half_float || !surfaceTex || !surfaceTex->ok() || surfaceTex->m_type == TEXTURE_EXTERNAL || box.width < 1.0 || box.height < 1.0) {
        cache.valid = false;
        return false;
    }

    const CBox& texBox = (surfaceBox.width >= 1.0 && surfaceBox.height >= 1.0) ? surfaceBox : box;
    const bool  isSubRect =
        std::abs(texBox.x - box.x) >= 0.01 || std::abs(texBox.y - box.y) >= 0.01 || std::abs(texBox.width - box.width) >= 0.01 || std::abs(texBox.height - box.height) >= 0.01;

    const auto geom  = computeLiquidSdfGeometry(box, minStep);
    const int  maskW = sc<int>(geom.maskSize.x);
    const int  maskH = sc<int>(geom.maskSize.y);
    if (maskW <= 0 || maskH <= 0) {
        cache.valid = false;
        return false;
    }

    const auto scaledSdfRect  = [&geom](const Vector2D& fbSize) { return CBox{geom.sdfRect.x, geom.sdfRect.y, fbSize.x * geom.texelPx, fbSize.y * geom.texelPx}; };
    const CBox maskBounds     = {0.0, 0.0, sc<double>(maskW), sc<double>(maskH)};
    const bool hasVisibleClip = visibleRegion && !visibleRegion->empty();
    CRegion    requestedMask;
    if (hasVisibleClip) {
        requestedMask = visibleRegion->copy();
        requestedMask.translate(-geom.sdfRect.pos());
        requestedMask.scale(1.0 / geom.texelPx);
        requestedMask.expand(2.0);
        requestedMask.intersect(maskBounds);
    } else {
        requestedMask = CRegion{maskBounds};
    }

    const bool baseMatches = matches(cache, box, geom, maxDistance, alphaThreshold, coverageAlpha, commitRev, liquidKey, isSubRect, true);
    if (baseMatches) {
        const bool regionCovered = cache.fullMaskValid || requestedMask.empty() || requestedMask.copy().subtract(cache.validRegion).empty();
        if (regionCovered) {
            cache.renderBox = box;
            cache.sdfRect   = scaledSdfRect(cache.finalFB->m_size);
            return true;
        }
    }

    const int    initStep     = liquidJfaInitialStep(maxDistance, geom.texelPx);
    const int    jfaReach     = initStep * 2;
    const int    smoothPad    = 4;
    const double fullMaskArea = sc<double>(maskW) * sc<double>(maskH);
    const auto   regionArea   = [](const CRegion& reg) {
        double area = 0.0;
        reg.forEachRect([&](const auto& r) { area += sc<double>(r.x2 - r.x1) * sc<double>(r.y2 - r.y1); });
        return area;
    };

    bool    useClipped            = false;
    bool    preserveExistingFinal = false;
    CRegion seedRegion, sdfRegion, finalRegion;

    if (baseMatches && !cache.fullMaskValid) {
        CRegion uncovered = requestedMask.copy().subtract(cache.validRegion);
        if (!uncovered.empty()) {
            finalRegion           = std::move(uncovered);
            sdfRegion             = finalRegion.copy().expand(smoothPad).intersect(maskBounds);
            seedRegion            = sdfRegion.copy().expand(jfaReach).intersect(maskBounds);
            const double seedArea = regionArea(seedRegion);
            if (seedArea > 0.0 && seedArea < 0.70 * fullMaskArea) {
                useClipped            = true;
                preserveExistingFinal = true;
            }
        }
    } else if (!cache.fullDamage && !cache.pendingDamage.empty() && cache.pendingSurfaceSize.x > 0 && cache.pendingSurfaceSize.y > 0 &&
               matches(cache, box, geom, maxDistance, alphaThreshold, coverageAlpha, commitRev, liquidKey, true, false)) {
        CRegion dirtyMask = cache.pendingDamage.copy();
        dirtyMask.scale({texBox.width / cache.pendingSurfaceSize.x, texBox.height / cache.pendingSurfaceSize.y});
        dirtyMask.translate(texBox.pos() - geom.sdfRect.pos());
        dirtyMask.scale(1.0 / geom.texelPx);
        dirtyMask.expand(2.0);
        dirtyMask.intersect(maskBounds);

        CRegion uncovered = cache.fullMaskValid ? CRegion{} : requestedMask.copy().subtract(cache.validRegion);
        if (dirtyMask.empty() && uncovered.empty()) {
            cache.commitRevision = commitRev;
            cache.pendingDamage.clear();
            return true;
        }

        finalRegion = dirtyMask.copy().expand(jfaReach + smoothPad).intersect(maskBounds);
        if (!uncovered.empty())
            finalRegion.add(uncovered);
        sdfRegion             = finalRegion.copy().expand(smoothPad).intersect(maskBounds);
        seedRegion            = sdfRegion.copy().expand(jfaReach).intersect(maskBounds);
        const double seedArea = regionArea(seedRegion);
        if (seedArea > 0.0 && seedArea < 0.70 * fullMaskArea) {
            useClipped            = true;
            preserveExistingFinal = true;
        }
    }

    if (!useClipped && hasVisibleClip && !requestedMask.empty()) {
        CRegion      visFinal = requestedMask.copy();
        CRegion      visSdf   = visFinal.copy().expand(smoothPad).intersect(maskBounds);
        CRegion      visSeed  = visSdf.copy().expand(jfaReach).intersect(maskBounds);
        const double seedArea = regionArea(visSeed);
        if (seedArea > 0.0 && seedArea < 0.70 * fullMaskArea) {
            finalRegion           = std::move(visFinal);
            sdfRegion             = std::move(visSdf);
            seedRegion            = std::move(visSeed);
            useClipped            = true;
            preserveExistingFinal = false;
        }
    }

    if (!cache.finalFB) {
        for (auto& pooled : impl.m_liquidFinalFBPool) {
            if (pooled && pooled.strongRef() == 1 && pooled->isAllocated() && sc<int>(pooled->m_size.x) >= maskW && sc<int>(pooled->m_size.y) >= maskH &&
                pooled->m_drmFormat == DRM_FORMAT_ABGR16161616F) {
                cache.finalFB   = pooled;
                cache.lastMaskW = 0;
                cache.lastMaskH = 0;
                break;
            }
        }
        if (!cache.finalFB)
            cache.finalFB = Render::renderer()->createFB("liquid-sdf");
    }
    if (!cache.finalFB) {
        cache.valid = false;
        return false;
    }
    if (!cache.finalFB->isAllocated() || sc<int>(cache.finalFB->m_size.x) < maskW || sc<int>(cache.finalFB->m_size.y) < maskH ||
        cache.finalFB->m_drmFormat != DRM_FORMAT_ABGR16161616F) {
        const auto allocSize = liquidScratchAllocSize(cache.finalFB->isAllocated() ? cache.finalFB->m_size : Vector2D{}, {sc<double>(maskW), sc<double>(maskH)});
        if (!cache.finalFB->alloc(sc<int>(allocSize.x), sc<int>(allocSize.y), DRM_FORMAT_ABGR16161616F)) {
            cache.valid = false;
            return false;
        }
        cache.lastMaskW = 0;
        cache.lastMaskH = 0;
    }
    if (impl.m_liquidFinalFBPool.size() < 4 && std::ranges::find(impl.m_liquidFinalFBPool, cache.finalFB) == impl.m_liquidFinalFBPool.end())
        impl.m_liquidFinalFBPool.push_back(cache.finalFB);

    auto finalGLFB = dynamicPointerCast<CGLFramebuffer>(cache.finalFB);
    if (!finalGLFB) {
        cache.valid = false;
        return false;
    }

    static constexpr std::array<const char*, 3> SCRATCH_NAMES = {"liquid-jfa-0", "liquid-jfa-1", "liquid-smooth"};
    for (size_t i = 0; i < SCRATCH_NAMES.size(); ++i) {
        if (!ensureScratchFB(impl.m_liquidScratchFBs[i], SCRATCH_NAMES[i], maskW, maskH)) {
            cache.valid = false;
            return false;
        }
    }
    impl.m_liquidScratchIdleFrames = 0;
    impl.m_liquidScratchLastUsed   = std::chrono::steady_clock::now();
    impl.scheduleIdleVramTrim();
    const auto&              seedFBs  = impl.m_liquidScratchFBs;
    const auto&              smoothFB = impl.m_liquidScratchFBs[2];

    CFramebufferBindingGuard bindings{Render::GL::gl()};
    const bool               blendBefore = impl.blendEnabled();
    const CScopeGuard        restoreState([&] {
        glBindSampler(0, 0);
        impl.blend(blendBefore);
        impl.setActiveTexture(GL_TEXTURE0);
    });

    impl.blend(false);
    impl.setCapStatus(GL_STENCIL_TEST, false);
    impl.disableScissor();

    const auto proj = Mat3x3::outputProjection(geom.maskSize, HYPRUTILS_TRANSFORM_NORMAL).projectBox({0.0, 0.0, geom.maskSize.x, geom.maskSize.y}, HYPRUTILS_TRANSFORM_NORMAL, 0.0);

    auto       bindMaskTarget = [&](const SP<CGLFramebuffer>& fb) {
        fb->bind();
        impl.setViewport(0, 0, maskW, maskH);
        impl.disableScissor();
    };

    auto drawQuad = [&](WP<CShader> shader, const CRegion* clip) {
        impl.bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
        if (clip) {
            clip->forEachRect([&](const auto& r) {
                impl.setRawScissor(r.x1, r.y1, r.x2 - r.x1, r.y2 - r.y1);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            });
        } else {
            impl.disableScissor();
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
    };

    const CRegion* seedClip  = useClipped ? &seedRegion : nullptr;
    const CRegion* sdfClip   = useClipped ? &sdfRegion : nullptr;
    const CRegion* finalClip = useClipped ? &finalRegion : nullptr;

    // seed outside texels and record sub-texel coverage (sampler object avoids mutating surfaceTex)
    bindMaskTarget(seedFBs[0]);
    impl.setActiveTexture(GL_TEXTURE0);
    surfaceTex->bind();
    glBindSampler(0, ensureLinearSampler(impl));

    auto maskShader = impl.useShader(impl.getShaderVariant(SH_FRAG_LIQUIDMASK));
    maskShader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, proj.getMatrix());
    maskShader->setUniformInt(SHADER_TEX, 0);
    maskShader->setUniformFloat2(SHADER_LIQUID_UV_ORIGIN, sc<float>((box.x - texBox.x) / texBox.width), sc<float>((box.y - texBox.y) / texBox.height));
    maskShader->setUniformFloat2(SHADER_LIQUID_UV_PER_TEXEL, geom.texelPx / sc<float>(texBox.width), geom.texelPx / sc<float>(texBox.height));
    maskShader->setUniformFloat(SHADER_LIQUID_MASK_PADDING, sc<float>(LIQUID_SDF_PADDING));
    maskShader->setUniformFloat(SHADER_LIQUID_ALPHA_THRESHOLD, std::clamp(alphaThreshold, 0.0F, 1.0F));
    maskShader->setUniformFloat(SHADER_LIQUID_COVERAGE_ALPHA, coverageAlpha);
    maskShader->setUniformFloat4(SHADER_LIQUID_KEY, liquidKey[0], liquidKey[1], liquidKey[2], liquidKey[3]);
    drawQuad(maskShader, seedClip);
    glBindSampler(0, 0);

    // jump flooding (seed offsets stay within maxDistance, well inside fp16 sub-pixel range)
    int  srcIdx    = 0;
    auto jfaShader = impl.useShader(impl.getShaderVariant(SH_FRAG_LIQUIDJFA));
    jfaShader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, proj.getMatrix());
    jfaShader->setUniformInt(SHADER_LIQUID_SEED_TEX, 0);
    jfaShader->setUniformInt2(SHADER_LIQUID_MASK_SIZE, maskW, maskH);

    for (int jumpStep = initStep; jumpStep >= 1; jumpStep /= 2) {
        const int dstIdx = 1 - srcIdx;
        bindMaskTarget(seedFBs[dstIdx]);
        impl.setActiveTexture(GL_TEXTURE0);
        auto srcTex = seedFBs[srcIdx]->getTexture();
        srcTex->bind();
        jfaShader->setUniformInt(SHADER_LIQUID_JUMP_STEP, jumpStep);
        drawQuad(jfaShader, seedClip);
        srcIdx = dstIdx;
    }

    // Write raw SDF to the spare JFA scratch buffer so partial updates never disturb untouched pixels in finalGLFB.
    const auto& sdfFB = seedFBs[1 - srcIdx];
    bindMaskTarget(sdfFB);
    impl.setActiveTexture(GL_TEXTURE0);
    auto finalSeedTex = seedFBs[srcIdx]->getTexture();
    finalSeedTex->bind();

    auto sdfShader = impl.useShader(impl.getShaderVariant(SH_FRAG_LIQUIDSDF));
    sdfShader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, proj.getMatrix());
    sdfShader->setUniformInt(SHADER_LIQUID_SEED_TEX, 0);
    sdfShader->setUniformFloat(SHADER_LIQUID_TEXEL_SCALE, geom.texelPx);
    sdfShader->setUniformFloat(SHADER_LIQUID_MAX_DISTANCE, maxDistance);
    drawQuad(sdfShader, sdfClip);

    // separable gaussian on .r and .ba, .g stays sharp (5-tap hardware bilinear)
    auto smoothShader = impl.useShader(impl.getShaderVariant(SH_FRAG_LIQUIDSMOOTH));
    smoothShader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, proj.getMatrix());
    smoothShader->setUniformInt(SHADER_LIQUID_DIST_TEX, 0);
    smoothShader->setUniformInt2(SHADER_LIQUID_MASK_SIZE, maskW, maskH);

    glBindSampler(0, ensureLinearSampler(impl));

    bindMaskTarget(smoothFB);
    impl.setActiveTexture(GL_TEXTURE0);
    auto distTex = sdfFB->getTexture();
    distTex->bind();
    smoothShader->setUniformInt2(SHADER_LIQUID_DIRECTION, 1, 0);
    drawQuad(smoothShader, sdfClip);

    const int finalW = sc<int>(finalGLFB->m_size.x);
    const int finalH = sc<int>(finalGLFB->m_size.y);
    if (!preserveExistingFinal && (finalW > maskW || finalH > maskH) && (cache.lastMaskW == 0 || maskW < cache.lastMaskW || maskH < cache.lastMaskH)) {
        finalGLFB->bind();
        impl.setViewport(0, 0, finalW, finalH);
        impl.disableScissor();
        glClearColor(0.0F, 0.0F, 0.0F, 0.0F);
        glClear(GL_COLOR_BUFFER_BIT);
    }

    bindMaskTarget(finalGLFB);
    impl.setActiveTexture(GL_TEXTURE0);
    auto horizTex = smoothFB->getTexture();
    horizTex->bind();
    smoothShader->setUniformInt2(SHADER_LIQUID_DIRECTION, 0, 1);
    drawQuad(smoothShader, finalClip);
    glBindSampler(0, 0);
    impl.disableScissor();

    // Discard transient JFA/smooth scratch attachments after building the mask.
    for (const auto& scratchFB : impl.m_liquidScratchFBs) {
        if (scratchFB && scratchFB->isAllocated())
            scratchFB->invalidate({GL_COLOR_ATTACHMENT0});
    }

    cache.renderBox      = box;
    cache.sdfRect        = scaledSdfRect(finalGLFB->m_size);
    cache.liquidKey      = liquidKey;
    cache.maxDistance    = maxDistance;
    cache.alphaThreshold = alphaThreshold;
    cache.coverageAlpha  = coverageAlpha;
    cache.sdfStep        = geom.texelPx;
    cache.commitRevision = commitRev;
    cache.lastMaskW      = maskW;
    cache.lastMaskH      = maskH;
    if (useClipped) {
        if (preserveExistingFinal) {
            if (!cache.fullMaskValid) {
                cache.validRegion.add(finalRegion);
                cache.fullMaskValid = CRegion{maskBounds}.subtract(cache.validRegion).empty();
            }
        } else {
            cache.validRegion   = finalRegion;
            cache.fullMaskValid = CRegion{maskBounds}.subtract(cache.validRegion).empty();
        }
    } else {
        cache.validRegion   = CRegion{maskBounds};
        cache.fullMaskValid = true;
    }
    cache.pendingDamage.clear();
    cache.fullDamage = false;
    cache.valid      = true;

    g_liquidMaskBuilds++;
    return true;
}

namespace {
    std::vector<CLiquidBlurMaterial*> g_liquidMaterials;

    bool                              boxesMatch(const CBox& a, const CBox& b) {
        return std::abs(a.x - b.x) < 0.5 && std::abs(a.y - b.y) < 0.5 && std::abs(a.width - b.width) < 0.5 && std::abs(a.height - b.height) < 0.5;
    }
}

CLiquidBlurMaterial::CLiquidBlurMaterial(CHyprOpenGLImpl& impl, eLiquidStyle style) : m_impl(impl), m_style(style) {
    g_liquidMaterials.push_back(this);

    if (!Event::bus())
        return;

    m_listeners.mouseMove = Event::bus()->m_events.input.mouse.move.listen([this](Vector2D pos, Event::SCallbackInfo&) {
        std::erase_if(m_recentBoxes, [](const auto& entry) { return entry.monitor.expired(); });
        if (m_recentBoxes.empty())
            return;
        static auto PLIQUIDENABLED = CConfigValue<Config::INTEGER>("decoration:lerp_liquid:enabled");
        if (!*PLIQUIDENABLED)
            return;
        static auto PSTRENGTH = CConfigValue<Config::FLOAT>("decoration:lerp_liquid:strength");
        static auto PRIM      = CConfigValue<Config::FLOAT>("decoration:lerp_liquid:rim");
        if (*PSTRENGTH <= 0.0F || *PRIM <= 0.0F)
            return;

        if (m_hasLastPointerDamage && (pos - m_lastPointerDamagePos).size() < 18.0)
            return;

        bool damagedAny = false;
        for (const auto& entry : m_recentBoxes) {
            const auto mon = entry.monitor.lock();
            if (!mon || entry.boxPx.width <= 0.0 || entry.boxPx.height <= 0.0)
                continue;
            const float    pxScale = liquidPixelScale(mon->m_scale);
            const double   halo    = 120.0 * pxScale;
            const Vector2D curPx   = (pos - mon->m_position) * mon->m_scale;
            const Vector2D prevPx  = (m_lastPointerDamagePos - mon->m_position) * mon->m_scale;
            const CBox     curBox  = CBox{curPx.x - halo, curPx.y - halo, halo * 2.0, halo * 2.0}.intersection(entry.boxPx);
            const CBox     prevBox = m_hasLastPointerDamage ? CBox{prevPx.x - halo, prevPx.y - halo, halo * 2.0, halo * 2.0}.intersection(entry.boxPx) : CBox{};
            CRegion        dmg;
            if (!curBox.empty())
                dmg.add(curBox.copy().expand(2.0).round());
            if (!prevBox.empty())
                dmg.add(prevBox.copy().expand(2.0).round());
            // liquidEffect.glsl skips pointer/directional rim in the flat interior (tS >= bezel),
            // so subtracting the flat interior avoids redundant redraws on interior hover moves.
            if (!dmg.empty() && entry.rimInsetPx > 0.F && entry.boxPx.width > entry.rimInsetPx * 2.0 + 4.0 && entry.boxPx.height > entry.rimInsetPx * 2.0 + 4.0) {
                const CBox interior = {
                    entry.boxPx.x + entry.rimInsetPx,
                    entry.boxPx.y + entry.rimInsetPx,
                    entry.boxPx.width - entry.rimInsetPx * 2.0,
                    entry.boxPx.height - entry.rimInsetPx * 2.0,
                };
                dmg.subtract(interior.copy().round());
            }
            if (!dmg.empty()) {
                mon->addDamage(dmg);
                damagedAny = true;
            }
        }

        if (damagedAny || !m_hasLastPointerDamage) {
            m_lastPointerDamagePos = pos;
            m_hasLastPointerDamage = true;
        }
    });
}

CLiquidBlurMaterial::~CLiquidBlurMaterial() {
    std::erase(g_liquidMaterials, this);
}

void CLiquidBlurMaterial::recordRecentBox(const PHLMONITORREF& mon, const CBox& boxPx, float rimInsetPx) const {
    const auto locked = mon.lock();
    if (!locked)
        return;
    for (auto& existing : m_recentBoxes) {
        if (existing.monitor.lock() == locked && boxesMatch(existing.boxPx, boxPx)) {
            existing.rimInsetPx = std::min(existing.rimInsetPx, rimInsetPx);
            return;
        }
    }
    if (m_recentBoxes.size() < 96)
        m_recentBoxes.push_back({.monitor = mon, .boxPx = boxPx, .rimInsetPx = rimInsetPx});
}

void CLiquidBlurMaterial::pruneRecentBoxesFor(const PHLMONITOR& mon, const CRegion& frameDamage) {
    static auto PLIQUIDENABLED = CConfigValue<Config::INTEGER>("decoration:lerp_liquid:enabled");
    if (!*PLIQUIDENABLED) {
        m_recentBoxes.clear();
        return;
    }
    std::erase_if(m_recentBoxes, [&mon, &frameDamage](const auto& entry) {
        if (entry.monitor.expired())
            return true;
        if (!mon || entry.monitor.lock() != mon)
            return false;
        // Only expire entries whose full footprint is redrawn in this frame; if still
        // visible they will re-register during bindLiquidFinish.
        return CRegion{entry.boxPx.copy().round()}.subtract(frameDamage).empty();
    });
}

void Render::GL::pruneLiquidRecentBoxes(PHLMONITOR monitor, const CRegion& frameDamage) {
    for (auto* mat : g_liquidMaterials)
        mat->pruneRecentBoxesFor(monitor, frameDamage);
}

eBlurType CLiquidBlurMaterial::type() const noexcept {
    switch (m_style) {
        case eLiquidStyle::CLEAR: return eBlurType::BLUR_LIQUID_CLEAR;
        case eLiquidStyle::CONTROL: return eBlurType::BLUR_LIQUID_CONTROL;
        case eLiquidStyle::REGULAR:
        default: return eBlurType::BLUR_LIQUID;
    }
}

SBlurMaterialRequirements CLiquidBlurMaterial::requirements() const noexcept {
    return {
        .finishFragment = SH_FRAG_LIQUIDFINISH,
        .preparedInput  = false,
        .rawSharpInput  = false,
        .liveBlur       = true,
        .rawBackdrop    = true,
    };
}

namespace {
    struct SLiquidScales {
        float monitor    = 1.0F;
        float dispersion = 1.0F;
        float pixel      = 1.0F;
    };

    struct SLiquidConfig {
        float      blur = 0.0F;
        float      tint = 0.0F;
        CHyprColor tintColor;
        CHyprColor shapeColor;
        float      saturation = 1.0F;
        float      strength   = 0.0F;
        float      bezelWidth = 1.0F;
        float      thickness  = 0.0F;
        float      dispersion = 0.0F;
        float      dark       = 0.0F;
        float      rim        = 0.0F;
        float      splay      = 0.0F;
        float      grain      = 0.0F;
        float      sdfStep    = 0.0F;
    };

    SLiquidConfig readLiquidConfig() {
        static auto PBLUR       = CConfigValue<Config::FLOAT>("decoration:lerp_liquid:blur");
        static auto PTINT       = CConfigValue<Config::FLOAT>("decoration:lerp_liquid:tint");
        static auto PTINTCOLOR  = CConfigValue<Config::INTEGER>("decoration:lerp_liquid:tint_color");
        static auto PSHAPECOLOR = CConfigValue<Config::INTEGER>("decoration:lerp_liquid:shape_color");
        static auto PSATURATION = CConfigValue<Config::FLOAT>("decoration:lerp_liquid:saturation");
        static auto PSTRENGTH   = CConfigValue<Config::FLOAT>("decoration:lerp_liquid:strength");
        static auto PBEZEL      = CConfigValue<Config::FLOAT>("decoration:lerp_liquid:bezel_width");
        static auto PTHICKNESS  = CConfigValue<Config::FLOAT>("decoration:lerp_liquid:thickness");
        static auto PDISPERSION = CConfigValue<Config::FLOAT>("decoration:lerp_liquid:dispersion");
        static auto PDARK       = CConfigValue<Config::INTEGER>("decoration:lerp_liquid:dark");
        static auto PRIM        = CConfigValue<Config::FLOAT>("decoration:lerp_liquid:rim");
        static auto PSPLAY      = CConfigValue<Config::FLOAT>("decoration:lerp_liquid:splay");
        static auto PGRAIN      = CConfigValue<Config::FLOAT>("decoration:lerp_liquid:grain");
        static auto PSDFSTEP    = CConfigValue<Config::INTEGER>("decoration:lerp_liquid:sdf_step");

        return {
            .blur       = std::max(*PBLUR, 0.0F),
            .tint       = std::clamp(*PTINT, 0.0F, 1.0F),
            .tintColor  = CHyprColor(*PTINTCOLOR),
            .shapeColor = CHyprColor(*PSHAPECOLOR),
            .saturation = std::clamp(*PSATURATION, 0.0F, 2.0F),
            .strength   = std::clamp(*PSTRENGTH, 0.0F, 1.0F),
            .bezelWidth = std::max(*PBEZEL, 0.0F),
            .thickness  = std::max(*PTHICKNESS, 0.0F),
            .dispersion = std::clamp(*PDISPERSION, 0.0F, 0.5F),
            .dark       = *PDARK ? 1.0F : 0.0F,
            .rim        = std::clamp(*PRIM, 0.0F, 2.0F),
            .splay      = std::clamp(*PSPLAY, 0.0F, 1.0F),
            .grain      = std::clamp(*PGRAIN, 0.0F, 0.5F),
            .sdfStep    = sc<float>(std::clamp<int64_t>(*PSDFSTEP, 0, 4)),
        };
    }

    SLiquidScales liquidScalesFor(const CRenderContext& ctx) {
        const auto& mon = ctx.m_data.pMonitor;
        if (!mon)
            return {};
        return {
            .monitor    = liquidMonitorScale(mon->m_transformedSize, mon->m_scale),
            .dispersion = liquidDispersionScale(mon->m_transformedSize),
            .pixel      = liquidPixelScale(mon->m_scale),
        };
    }

    SLiquidScales maxActiveLiquidScales() {
        const auto& monState = State::monitorState();
        if (!monState || monState->monitors().empty())
            return {};
        SLiquidScales out{0.0F, 0.0F, 0.0F};
        for (const auto& mon : monState->monitors()) {
            if (!mon)
                continue;
            out.monitor    = std::max(out.monitor, liquidMonitorScale(mon->m_transformedSize, mon->m_scale));
            out.dispersion = std::max(out.dispersion, liquidDispersionScale(mon->m_transformedSize));
            out.pixel      = std::max(out.pixel, liquidPixelScale(mon->m_scale));
        }
        return {out.monitor > 0.0F ? out.monitor : 1.0F, out.dispersion > 0.0F ? out.dispersion : 1.0F, out.pixel > 0.0F ? out.pixel : 1.0F};
    }

    // Refraction/bleed sampling reach in physical pixels matching liquidEffect.glsl.
    // Must cover inward lens reach for all styles (80 dp for CONTROL, 64 dp * (1 + effDisp) for REGULAR/CLEAR)
    // so partial-rim damage never samples outside freshly blurred bgTex or rawSharpInput.
    float liquidOpticalSampleRadius(eLiquidStyle style, float strength, float dispersion, float pxScale) noexcept {
        const float effStrength = std::clamp(strength, 0.0F, 1.0F);
        if (effStrength <= 0.0F)
            return 0.0F;
        const float dpScale = std::max(pxScale * 1.5F, 0.5F);
        const float effDisp = (style == eLiquidStyle::CONTROL) ? 0.0F : std::clamp(dispersion, 0.0F, 0.5F);
        const float maxDp   = (style == eLiquidStyle::CONTROL) ? 80.0F : (64.0F * (1.0F + effDisp));
        return std::ceil(maxDp * effStrength * dpScale) + 2.0F;
    }
}

int64_t CLiquidBlurMaterial::blurPasses(int64_t /*passes*/) const {
    return liquidBlurPasses(liquidStyleBlurRadius(readLiquidConfig().blur, m_style) * maxActiveLiquidScales().monitor);
}

int64_t CLiquidBlurMaterial::blurPasses(const CRenderContext& ctx, int64_t /*passes*/) const {
    return liquidBlurPasses(liquidStyleBlurRadius(readLiquidConfig().blur, m_style) * liquidScalesFor(ctx).monitor);
}

float CLiquidBlurMaterial::blurSize(int64_t /*size*/, float strength) const {
    const float radius = liquidStyleBlurRadius(readLiquidConfig().blur, m_style) * maxActiveLiquidScales().monitor;
    // Keep the Kawase pyramid radius stable across fade animations so backdrop cache stays hot;
    // optical strength and backdrop alpha already cross-fade smoothly in liquidEffect/surface.frag.
    return liquidBlurSize(radius, liquidBlurPasses(radius), strength > 0.0F ? 1.0F : 0.0F);
}

float CLiquidBlurMaterial::blurSize(const CRenderContext& ctx, int64_t /*size*/, float strength) const {
    const float radius = liquidStyleBlurRadius(readLiquidConfig().blur, m_style) * liquidScalesFor(ctx).monitor;
    return liquidBlurSize(radius, liquidBlurPasses(radius), strength > 0.0F ? 1.0F : 0.0F);
}

int64_t CLiquidBlurMaterial::blurSizeForDamage(int64_t /*size*/) const {
    return liquidBlurSizeForDamage(liquidStyleBlurRadius(readLiquidConfig().blur, m_style) * maxActiveLiquidScales().monitor);
}

int64_t CLiquidBlurMaterial::blurSizeForDamage(const CRenderContext& ctx, int64_t /*size*/) const {
    return liquidBlurSizeForDamage(liquidStyleBlurRadius(readLiquidConfig().blur, m_style) * liquidScalesFor(ctx).monitor);
}

float CLiquidBlurMaterial::sampleRadius() const {
    const auto  cfg    = readLiquidConfig();
    const auto  scales = maxActiveLiquidScales();
    const float disp   = cfg.dispersion * scales.dispersion;
    return std::max(liquidSampleRadius(cfg.strength, cfg.thickness * scales.monitor, disp), liquidOpticalSampleRadius(m_style, cfg.strength, disp, scales.pixel));
}

float CLiquidBlurMaterial::sampleRadius(const CRenderContext& ctx) const {
    const auto  cfg    = readLiquidConfig();
    const auto  scales = liquidScalesFor(ctx);
    const float disp   = cfg.dispersion * scales.dispersion;
    return std::max(liquidSampleRadius(cfg.strength, cfg.thickness * scales.monitor, disp), liquidOpticalSampleRadius(m_style, cfg.strength, disp, scales.pixel));
}

void CLiquidBlurMaterial::prepare(CRenderContext& ctx, const SBlurMaterialContext& context) {
    if (!context.blurContext.liquid || !context.blurContext.liquidMaskCache)
        return;

    const auto cfg = readLiquidConfig();
    if (cfg.strength <= 0.0F || context.strength <= 0.0F)
        return;

    const float                alphaThreshold = std::clamp(context.blurContext.liquidIgnoreAlpha, 0.0F, 1.0F);
    const auto&                shapeColor     = cfg.shapeColor;
    const float                coverageAlpha  = shapeColor.a > 0.0F ? sc<float>(shapeColor.a) : std::clamp(alphaThreshold * 2.0F, 0.01F, 1.0F);
    const std::array<float, 4> liquidKey      = {sc<float>(shapeColor.r * shapeColor.a), sc<float>(shapeColor.g * shapeColor.a), sc<float>(shapeColor.b * shapeColor.a),
                                                 sc<float>(shapeColor.a)};
    const auto                 scales         = liquidScalesFor(ctx);
    const float                sizeScale      = liquidSizeScale(context.blurContext.liquidBox, scales.pixel);
    const float                effBezel       = std::max(cfg.bezelWidth * sizeScale * scales.monitor, 1.0F);
    const float                maxDistance    = liquidMaxDistance(effBezel);

    float                      sdfStep = cfg.sdfStep;
    if (sdfStep < 1.0F) {
        const auto  autoGeom = computeLiquidSdfGeometry(context.blurContext.liquidBox, 0.0F);
        const float scaleMin = (ctx.m_data.pMonitor && ctx.m_data.pMonitor->m_scale >= 1.75F) ? std::floor(sc<float>(ctx.m_data.pMonitor->m_scale)) : 2.0F;
        // Detect active compositor motion OR consecutive client-side animation commits (e.g. Spotlight metaball morph)
        // so JFA uses 3 px texels (2.25x fewer texels + 1 fewer JFA pass) with 9-tap Gaussian smoothing.
        const auto& cache          = *context.blurContext.liquidMaskCache;
        const bool  clientAnimComm = cache.valid && cache.commitRevision > 0 && context.blurContext.liquidCommitRev > cache.commitRevision &&
            (context.blurContext.liquidCommitRev - cache.commitRevision) <= 2;
        const float minAuto = (ctx.m_blurAdaptiveMotion || clientAnimComm) ? std::max(scaleMin, 3.0F) : scaleMin;
        sdfStep             = std::max(autoGeom.texelPx, minAuto);
    }

    const CRegion* visReg = context.blurContext.liquidVisibleRegion ? context.blurContext.liquidVisibleRegion : &context.outputDamage;

    buildLiquidSdfMask(m_impl, *context.blurContext.liquidMaskCache, context.blurContext.liquidSurfaceTex, context.blurContext.liquidBox, maxDistance, alphaThreshold,
                       coverageAlpha, context.blurContext.liquidCommitRev, liquidKey, sdfStep, context.blurContext.liquidSurfaceBox, visReg);
}

void CLiquidBlurMaterial::bindFinish(CRenderContext& ctx, WP<CShader> shader, const SBlurMaterialContext& context) const {
    // Unit 0 = Kawase blurred backdrop (tex), Unit 1 = full-res crisp backdrop (sharpTex), Unit 2 = liquidSdf.
    bindFinishToUnit(ctx, shader, context, 2);
}

void CLiquidBlurMaterial::bindFinishToUnit(CRenderContext& ctx, WP<CShader> shader, const SBlurMaterialContext& context, int sdfTexUnit) const {
    Render::GL::bindLiquidFinish(m_impl, ctx, shader, context, sdfTexUnit);
}

void Render::GL::bindLiquidFinish(CHyprOpenGLImpl& impl, CRenderContext& ctx, WP<CShader> shader, const SBlurMaterialContext& context, int sdfTexUnit) {
    const auto         cfg   = readLiquidConfig();
    const eLiquidStyle style = liquidStyleForVariant(context.blurContext.blurVariant);

    float              effTint    = cfg.tint;
    float              effTintR   = sc<float>(cfg.tintColor.r);
    float              effTintG   = sc<float>(cfg.tintColor.g);
    float              effTintB   = sc<float>(cfg.tintColor.b);
    float              effSat     = std::clamp(cfg.saturation, 1.0F, 1.24F);
    float              effDark    = cfg.dark;
    float              bezelScale = 0.85F;
    float              thickScale = 0.72F;
    float              dispScale  = 0.75F;
    float              rimScale   = 1.00F;

    if (style == eLiquidStyle::CLEAR) {
        // Mode-invariant Clear Glass (Dock, tooltips): minimal opaque veil,
        // natural crystal saturation, and crisp edge lensing.
        effTint    = std::clamp(cfg.tint * 0.24F, 0.04F, 0.14F);
        effSat     = std::clamp(std::max(cfg.saturation, 1.20F), 1.0F, 1.26F);
        effDark    = 0.0F;
        bezelScale = 0.92F;
        thickScale = 0.98F;
        dispScale  = 0.85F;
        rimScale   = 1.00F;
    } else if (style == eLiquidStyle::CONTROL) {
        // Mode-invariant Control Glass (Control Center tiles): deep smooth interior
        // lensing, outer rim pull, silky backdrop blur, and dual-lobe key/fill rim.
        effTint    = std::clamp(0.06F + cfg.tint * 0.16F, 0.06F, 0.16F);
        effTintR   = 0.080F;
        effTintG   = 0.086F;
        effTintB   = 0.094F;
        effSat     = std::clamp(std::max(cfg.saturation, 1.26F), 1.0F, 1.32F);
        effDark    = 0.0F;
        bezelScale = 1.00F;
        thickScale = 1.20F;
        dispScale  = 0.36F;
        rimScale   = 1.20F;
    } else {
        // Regular Glass (Spotlight, Applications, context menus, popovers): Dark/Light adaptive.
        const float tintLuma       = (0.2126F * effTintR) + (0.7152F * effTintG) + (0.0722F * effTintB);
        const bool  isDefaultTint  = (cfg.tintColor.getAsHex() == 0xFF17171AU);
        if (effDark > 0.5F) {
            effTint = std::clamp(0.38F + cfg.tint * 0.42F, 0.36F, 0.68F);
            if (isDefaultTint || tintLuma > 0.50F) {
                effTintR = 0.105F;
                effTintG = 0.112F;
                effTintB = 0.122F;
            }
            effSat = std::clamp(std::max(cfg.saturation, 1.16F), 1.0F, 1.22F);
        } else {
            effTint = std::clamp(0.24F + cfg.tint * 0.38F, 0.24F, 0.56F);
            if (isDefaultTint || tintLuma < 0.50F) {
                effTintR = 0.968F;
                effTintG = 0.973F;
                effTintB = 0.982F;
            }
            effSat = std::clamp(std::max(cfg.saturation, 1.22F), 1.0F, 1.28F);
        }
        bezelScale = 0.96F;
        thickScale = 0.94F;
        dispScale  = 0.78F;
        rimScale   = 1.18F;
    }

    shader->setUniformFloat(SHADER_LIQUID_STYLE, sc<float>(sc<uint8_t>(style)));
    shader->setUniformFloat(SHADER_LIQUID_TINT, effTint);
    shader->setUniformFloat3(SHADER_LIQUID_TINT_COLOR, effTintR, effTintG, effTintB);
    shader->setUniformFloat(SHADER_LIQUID_SATURATION, effSat);
    shader->setUniformFloat(SHADER_LIQUID_DARK, effDark);

    const float effStrength = cfg.strength * std::clamp(context.strength, 0.0F, 1.0F);
    const auto& cache       = context.blurContext.liquidMaskCache;
    const auto  sdfTex =
        (context.blurContext.liquid && effStrength > 0.0F && cache && cache->valid && cache->finalFB && cache->finalFB->isAllocated()) ? cache->finalFB->getTexture() : nullptr;

    const bool hasSdf    = sdfTex && sdfTex->ok();
    const bool hasShapes = !hasSdf && !context.blurContext.blurShapes.empty();
    const bool hasShape =
        !hasSdf && !hasShapes && effStrength > 0.0F && context.blurContext.shape && context.blurContext.shape->box.width > 0 && context.blurContext.shape->box.height > 0;

    if (!hasSdf && !hasShapes && !hasShape) {
        shader->setUniformInt(SHADER_BLUR_SHAPE_COUNT, 0);
        shader->setUniformFloat2(SHADER_BLUR_SHAPE_BLEND, 0.0F, 0.0F);
        shader->setUniformFloat4(SHADER_LIQUID_SDF_RECT, 0.0F, 0.0F, 0.0F, 0.0F);
        shader->setUniformFloat4(SHADER_LIQUID_SHAPE_EXTENT, 0.0F, 0.0F, 0.0F, 0.0F);
        shader->setUniformFloat4(SHADER_LIQUID_SHAPE_RADIUS, 0.0F, 0.0F, 0.0F, 0.0F);
        shader->setUniformFloat2(SHADER_LIQUID_LIGHT_DIR, sc<float>(LIQUID_AMBIENT_LIGHT_X), sc<float>(LIQUID_AMBIENT_LIGHT_Y));
        shader->setUniformFloat3(SHADER_LIQUID_POINTER, 0.0F, 0.0F, 0.0F);
        return;
    }

    CBox shapeRect;
    if (hasSdf) {
        shader->setUniformInt(SHADER_BLUR_SHAPE_COUNT, 0);
        shader->setUniformFloat2(SHADER_BLUR_SHAPE_BLEND, 0.0F, 0.0F);
        shader->setUniformFloat4(SHADER_LIQUID_SDF_RECT, sc<float>(cache->sdfRect.x), sc<float>(cache->sdfRect.y), sc<float>(cache->sdfRect.w), sc<float>(cache->sdfRect.h));
        shader->setUniformFloat4(SHADER_LIQUID_SHAPE_EXTENT, 0.0F, 0.0F, 0.0F, 0.0F);
        shader->setUniformFloat4(SHADER_LIQUID_SHAPE_RADIUS, 0.0F, 0.0F, 0.0F, 0.0F);

        impl.setActiveTexture(GL_TEXTURE0 + sdfTexUnit);
        sdfTex->bind();
        impl.setActiveTexture(GL_TEXTURE0);
        shader->setUniformInt(SHADER_LIQUID_SDF, sdfTexUnit);

        shapeRect = cache->renderBox;
    } else if (hasShapes) {
        uploadBlurShapes(shader, context.blurContext.blurShapes, &shapeRect, context.blurContext.blurShapeBlend);
        shader->setUniformFloat4(SHADER_LIQUID_SDF_RECT, 0.0F, 0.0F, 0.0F, 0.0F);
        shader->setUniformFloat4(SHADER_LIQUID_SHAPE_EXTENT, 0.0F, 0.0F, 0.0F, 0.0F);
        shader->setUniformFloat4(SHADER_LIQUID_SHAPE_RADIUS, 0.0F, 0.0F, 0.0F, 0.0F);
    } else {
        const auto& sh    = *context.blurContext.shape;
        const auto  radii = sh.radius.clamped(sh.box.size());
        shader->setUniformInt(SHADER_BLUR_SHAPE_COUNT, 0);
        shader->setUniformFloat2(SHADER_BLUR_SHAPE_BLEND, 0.0F, 0.0F);
        shader->setUniformFloat4(SHADER_LIQUID_SDF_RECT, 0.0F, 0.0F, 0.0F, 0.0F);
        shader->setUniformFloat4(SHADER_LIQUID_SHAPE_EXTENT, sc<float>(sh.box.x), sc<float>(sh.box.y), sc<float>(sh.box.width), sc<float>(sh.box.height));
        shader->setUniformFloat4(SHADER_LIQUID_SHAPE_RADIUS, radii.topLeft, radii.topRight, radii.bottomRight, radii.bottomLeft);
        shapeRect = sh.box;
    }

    const auto scales = liquidScalesFor(ctx);
    // Multi-shape mode scales bezel/thickness per winning shape in liquidEffect.glsl.
    const float sizeScale = hasShapes ? 1.0F : liquidSizeScale(shapeRect, scales.pixel);
    const float bezelPx   = std::max(cfg.bezelWidth * bezelScale * sizeScale * scales.monitor, 1.0F);

    if (effStrength > 0.0F && cfg.rim > 0.0F && ctx.m_data.pMonitor && ctx.m_mode == RENDER_MODE_NORMAL && !ctx.readOnlyEffects() && shapeRect.width > 0.0 &&
        shapeRect.height > 0.0 && !g_liquidMaterials.empty()) {
        // Record once into the primary material listener (avoids 3x duplicate mouse-move damage across REGULAR/CLEAR/CONTROL).
        // Pointer rim + directional highlight shoulder decay to 0 beyond 12 dp from the outer edge.
        const float dpScale    = std::max(scales.pixel * 1.5F, 0.5F);
        const float rimInsetPx = std::ceil(12.0F * dpScale);
        auto*       primaryMat = g_liquidMaterials.front();
        if (hasShapes) {
            const size_t shapeCount = std::min(context.blurContext.blurShapes.size(), MAX_BLUR_SHAPES);
            for (size_t i = 0; i < shapeCount; ++i) {
                const auto& sh = context.blurContext.blurShapes[i];
                if (sh.box.width <= 0.0 || sh.box.height <= 0.0 || sh.alpha <= 1e-4F)
                    continue;
                primaryMat->recordRecentBox(ctx.m_data.pMonitor, sh.box, rimInsetPx);
            }
        } else {
            // Analytical single rounded rect has a flat interior; arbitrary key-color SDF masks do not.
            primaryMat->recordRecentBox(ctx.m_data.pMonitor, shapeRect, hasShape ? rimInsetPx : 0.F);
        }
    }

    shader->setUniformFloat(SHADER_LIQUID_BEZEL, bezelPx);
    shader->setUniformFloat(SHADER_LIQUID_THICKNESS, std::max(cfg.thickness * thickScale * sizeScale * scales.monitor, 0.0F));
    shader->setUniformFloat(SHADER_LIQUID_DISPERSION, std::clamp(cfg.dispersion * dispScale * scales.dispersion, 0.0F, 0.5F));
    shader->setUniformFloat(SHADER_LIQUID_PX_SCALE, scales.pixel);
    shader->setUniformFloat(SHADER_LIQUID_RIM, std::clamp(cfg.rim * rimScale, 0.0F, 2.0F));
    shader->setUniformFloat(SHADER_LIQUID_SPLAY, cfg.splay);
    shader->setUniformFloat(SHADER_LIQUID_GRAIN, cfg.grain);
    shader->setUniformFloat(SHADER_LIQUID_STRENGTH, effStrength);

    Vector2D pointerPx  = {};
    bool     hasPointer = false;
    if (Input::mgr() && ctx.m_data.pMonitor) {
        const auto& mon   = ctx.m_data.pMonitor;
        const auto  local = (Input::mgr()->getMouseCoordsInternal() - mon->m_position) * mon->m_scale;
        if (local.x >= -200.0 && local.y >= -200.0 && local.x <= mon->m_transformedSize.x + 200.0 && local.y <= mon->m_transformedSize.y + 200.0) {
            pointerPx  = local;
            hasPointer = true;
        }
    }
    const auto lightDir = liquidLightDirection(shapeRect, pointerPx, hasPointer, scales.pixel);
    shader->setUniformFloat2(SHADER_LIQUID_LIGHT_DIR, sc<float>(lightDir.x), sc<float>(lightDir.y));
    shader->setUniformFloat3(SHADER_LIQUID_POINTER, sc<float>(pointerPx.x), sc<float>(pointerPx.y), hasPointer ? 1.0F : 0.0F);
}

CLiquidBlurProvider::CLiquidBlurProvider(CHyprOpenGLImpl& impl, eLiquidStyle style) : CDualKawaseBlurProvider(impl, makeUnique<CLiquidBlurMaterial>(impl, style)) {
    ;
}
