#include "Kawase.hpp"

#include "../../BackdropHash.hpp"
#include "../../OpenGL.hpp"
#include "../../Renderer.hpp"
#include "../../SceneResources.hpp"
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

    void     configureMipTexture(const SP<ITexture>& tex) {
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

    // Keep pyramid base <= 1280px on the long edge so 4K/5K outputs don't waste fill-rate.
    int pyramidBaseShift(int monW, int monH) {
        int       shift   = 0;
        const int maxSide = std::max(monW, monH);
        while ((maxSide >> (shift + 1)) > 1280 && shift < 3)
            ++shift;
        return shift;
    }

    CRegion paddedSampleRegion(const CRegion& region, float samplePad, const CBox& bounds) {
        CRegion out = region.copy();
        if (samplePad > 0.F)
            out.expand(samplePad);
        out.intersect(bounds);
        return out;
    }

    template <typename TPyramid>
    auto* findCacheEntry(TPyramid& pyramid, uint64_t hash) {
        for (auto& e : pyramid.entries) {
            if (e.belowHash == hash)
                return &e;
        }
        return static_cast<decltype(&pyramid.entries[0])>(nullptr);
    }

    template <typename TPyramid, typename TEvict>
    void recordCacheRegion(TPyramid& pyramid, uint64_t hash, const CRegion& targetDamage, const CBox& monitorBox, TEvict&& evict) {
        const float evictMargin = std::max(4.F, 4.F * sc<float>(1 << pyramid.baseShift) + 2.F);
        evict(pyramid, targetDamage.copy().expand(evictMargin).intersect(monitorBox), hash);
        auto* entry = findCacheEntry(pyramid, hash);
        if (!entry) {
            if (pyramid.entries.size() >= 16)
                pyramid.entries.erase(pyramid.entries.begin());
            pyramid.entries.push_back({.belowHash = hash});
            entry = &pyramid.entries.back();
        }
        entry->validRegion.add(targetDamage);
    }

    template <typename TParams, typename TPyramid>
    const SP<CGLFramebuffer>& selectCacheFB(const TParams& params, const TPyramid& pyramid) {
        if (params.cachesFinished)
            return pyramid.halfFinish;
        return params.singlePassHalfUp ? pyramid.halfUp : pyramid.levels[1];
    }
}

SKawaseCacheStats Render::GL::kawaseCacheStats() {
    return {.hits = g_kawaseCacheHits, .misses = g_kawaseCacheMisses};
}

static SCMSettings blurIntermediateCMSettings(CRenderContext& ctx, bool toIntermediate) {
    const auto WORKBUFFER   = Render::renderer()->workBufferImageDescription(ctx);
    const auto INTERMEDIATE = getDefaultImageDescription();

    const auto SOURCE = toIntermediate ? WORKBUFFER : INTERMEDIATE;

    auto       settings = toIntermediate ? Render::renderer()->getCMSettings(ctx, WORKBUFFER, INTERMEDIATE) : Render::renderer()->getCMSettings(ctx, INTERMEDIATE, WORKBUFFER);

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

float CDualKawaseBlurProvider::kawaseRadius(const CRenderContext& ctx) const {
    static auto PBLURSIZE   = CConfigValue<Config::INTEGER>("decoration:blur:size");
    static auto PBLURPASSES = CConfigValue<Config::INTEGER>("decoration:blur:passes");

    const auto  passes = m_material->blurPasses(ctx, *PBLURPASSES);
    return passes > 0 ? dualKawaseDamageRadius(m_material->blurSizeForDamage(ctx, *PBLURSIZE), passes) : 0.F;
}

float CDualKawaseBlurProvider::damageRadius(const CRenderContext& ctx) const {
    return kawaseRadius(ctx) + m_material->sampleRadius(ctx);
}

CDualKawaseBlurProvider::SBlurParams CDualKawaseBlurProvider::resolveBlurParams(const CRenderContext& ctx, float strength) const {
    static auto PBLURSIZE   = CConfigValue<Config::INTEGER>("decoration:blur:size");
    static auto PBLURPASSES = CConfigValue<Config::INTEGER>("decoration:blur:passes");

    SBlurParams params;
    const auto  pMonitor = ctx.m_data.pMonitor;
    if (!pMonitor)
        return params;

    params.monSize = pMonitor->m_transformedSize;
    params.monW    = std::max(1, sc<int>(params.monSize.x));
    params.monH    = std::max(1, sc<int>(params.monSize.y));

    params.baseShift        = pyramidBaseShift(params.monW, params.monH);
    const int64_t rawPasses = std::clamp<int64_t>(m_material->blurPasses(ctx, *PBLURPASSES), 0, 8);
    params.blurPasses       = rawPasses > 0 ? std::clamp<int64_t>(rawPasses, 1, std::max(1, 8 - params.baseShift)) : 0;

    const float rawRadius = m_material->blurSize(ctx, *PBLURSIZE, strength);
    params.blurRadius     = params.baseShift > 0 ? std::max(0.5F, rawRadius / sc<float>(1 << params.baseShift)) : rawRadius;

    const float rawSample = m_material->sampleRadius(ctx);
    params.samplePad      = rawSample > 0.F ? (std::ceil(rawSample) + 2.F) : 0.F;

    static auto PBLURCONTRAST   = CConfigValue<Config::FLOAT>("decoration:blur:contrast");
    static auto PBLURBRIGHTNESS = CConfigValue<Config::FLOAT>("decoration:blur:brightness");
    static auto PBLURNOISE      = CConfigValue<Config::FLOAT>("decoration:blur:noise");

    const auto  req              = m_material->requirements();
    params.requiresPreparedInput = req.preparedInput;
    params.rawBackdrop           = req.rawBackdrop;
    params.skipCM                = !m_impl.m_cmSupported || !Render::renderer()->workBufferImageDescription(ctx)->needsCM(getDefaultImageDescription());
    const bool identityPrepare   = params.rawBackdrop || (*PBLURCONTRAST == 1.0F && *PBLURBRIGHTNESS <= 1.0F);
    params.fusedPrepareInFinish  = !params.rawBackdrop && params.skipCM && !params.requiresPreparedInput && req.finishFragment == SH_FRAG_BLURFINISH;
    params.skipPrepare           = (identityPrepare || params.fusedPrepareInFinish) && params.skipCM && !params.requiresPreparedInput;
    params.cacheableMaterial     = (params.rawBackdrop || req.finishFragment == SH_FRAG_BLURFINISH) && !params.requiresPreparedInput;
    const bool halfResFinish     = params.cacheableMaterial && params.blurPasses >= 1;
    params.identityFinish        = !params.rawBackdrop && params.skipCM && halfResFinish && req.finishFragment == SH_FRAG_BLURFINISH && *PBLURNOISE <= 0.0F &&
        *PBLURBRIGHTNESS == 1.0F && *PBLURCONTRAST == 1.0F;
    params.fusedFinishInUp  = !params.rawBackdrop && halfResFinish && req.finishFragment == SH_FRAG_BLURFINISH && !params.identityFinish;
    params.singlePassHalfUp = halfResFinish && params.blurPasses == 1 && !params.rawBackdrop && !params.fusedFinishInUp;
    params.cachesFinished   = params.fusedFinishInUp;
    return params;
}

CDualKawaseBlurProvider::SMonitorBlurPyramid* CDualKawaseBlurProvider::findPyramid(const PHLMONITOR& pMonitor) {
    for (auto& p : m_pyramids) {
        if (p.monitor == pMonitor)
            return &p;
    }
    return nullptr;
}

const CDualKawaseBlurProvider::SMonitorBlurPyramid* CDualKawaseBlurProvider::findPyramid(const PHLMONITOR& pMonitor) const {
    for (const auto& p : m_pyramids) {
        if (p.monitor == pMonitor)
            return &p;
    }
    return nullptr;
}

uint64_t CDualKawaseBlurProvider::computeCacheParamsHash(const CRenderContext& ctx, const SBlurParams& params) const {
    static auto PBLURVIBRANCY         = CConfigValue<Config::FLOAT>("decoration:blur:vibrancy");
    static auto PBLURVIBRANCYDARKNESS = CConfigValue<Config::FLOAT>("decoration:blur:vibrancy_darkness");
    static auto PBLURCONTRAST         = CConfigValue<Config::FLOAT>("decoration:blur:contrast");
    static auto PBLURBRIGHTNESS       = CConfigValue<Config::FLOAT>("decoration:blur:brightness");
    static auto PBLURNOISE            = CConfigValue<Config::FLOAT>("decoration:blur:noise");

    uint64_t    paramsHash = BH::SEED;
    BH::mix(paramsHash, sc<uint64_t>(params.blurPasses));
    BH::mix(paramsHash, sc<uint64_t>(params.baseShift));
    BH::mixFloat(paramsHash, params.blurRadius);
    BH::mix(paramsHash,
            (params.skipPrepare ? 1ULL : 0ULL) | (params.rawBackdrop ? 2ULL : 0ULL) | (params.skipCM ? 4ULL : 0ULL) | (params.fusedPrepareInFinish ? 8ULL : 0ULL) |
                (params.fusedFinishInUp ? 16ULL : 0ULL));
    if (!params.skipCM)
        BH::mix(paramsHash, Render::renderer()->workBufferImageDescription(ctx)->id());
    if (!params.rawBackdrop) {
        BH::mixFloat(paramsHash, *PBLURVIBRANCY);
        BH::mixFloat(paramsHash, *PBLURVIBRANCYDARKNESS);
        BH::mixFloat(paramsHash, *PBLURCONTRAST);
        BH::mixFloat(paramsHash, *PBLURBRIGHTNESS);
        BH::mixFloat(paramsHash, *PBLURNOISE);
    }
    return paramsHash;
}

bool CDualKawaseBlurProvider::hasCachedBackdrop(const CRenderContext& ctx, uint64_t backdropHash, float strength, const CRegion& region) const {
    const auto pMonitor = ctx.m_data.pMonitor;
    if (backdropHash == 0 || region.empty() || !pMonitor || ctx.readOnlyEffects() || ctx.m_mode != RENDER_MODE_NORMAL)
        return false;

    const SBlurParams PARAMS = resolveBlurParams(ctx, strength);
    if (PARAMS.blurPasses <= 0 || !PARAMS.cacheableMaterial)
        return false;

    const auto* pyramid = findPyramid(pMonitor.lock());
    if (!pyramid || pyramid->monitorSize != PARAMS.monSize || pyramid->baseShift != PARAMS.baseShift || pyramid->paramsHash != computeCacheParamsHash(ctx, PARAMS))
        return false;

    const auto& cacheFB = selectCacheFB(PARAMS, *pyramid);
    if (!cacheFB || !cacheFB->isAllocated())
        return false;

    const auto* entry = findCacheEntry(*pyramid, backdropHash);
    if (!entry)
        return false;

    const CRegion needed = paddedSampleRegion(region, PARAMS.samplePad, {{}, PARAMS.monSize});
    return needed.copy().subtract(entry->validRegion).empty();
}

bool CDualKawaseBlurProvider::trimIdle(const PHLMONITOR& monitor, std::chrono::steady_clock::time_point now, std::chrono::seconds maxIdle, bool aggressive) {
    std::erase_if(m_pyramids, [&](SMonitorBlurPyramid& p) {
        if (p.monitor.expired())
            return true;
        if (monitor && p.monitor != monitor)
            return false;
        if (!aggressive && (now - p.lastUsed) < maxIdle)
            return false;

        for (auto& lvl : p.levels)
            releaseBlurFB(lvl);
        releaseBlurFB(p.halfUp);
        releaseBlurFB(p.halfFinish);
        p.entries.clear();
        return true;
    });
    return !m_pyramids.empty();
}

CDualKawaseBlurProvider::SMonitorBlurPyramid* CDualKawaseBlurProvider::acquirePyramid(CRenderContext& ctx, DRMFormat format, int64_t maxLevel, bool needHalfUp,
                                                                                      bool needHalfFinish) {
    const auto pMonitor = ctx.m_data.pMonitor;
    if (!pMonitor)
        return nullptr;

    std::erase_if(m_pyramids, [](const auto& p) { return p.monitor.expired(); });

    SMonitorBlurPyramid* found = findPyramid(pMonitor.lock());
    if (!found) {
        m_pyramids.emplace_back(SMonitorBlurPyramid{.monitor = pMonitor});
        found = &m_pyramids.back();
    }

    const Vector2D monSize   = pMonitor->m_transformedSize;
    const int      monW      = std::max(1, sc<int>(monSize.x));
    const int      monH      = std::max(1, sc<int>(monSize.y));
    const int      baseShift = pyramidBaseShift(monW, monH);
    if (found->monitorSize != monSize || found->format != format || found->baseShift != baseShift) {
        for (auto& lvl : found->levels)
            lvl.reset();
        found->halfUp.reset();
        found->halfFinish.reset();
        found->entries.clear();
        found->paramsHash  = 0;
        found->monitorSize = monSize;
        found->format      = format;
        found->baseShift   = baseShift;
    }

    const int clamped  = std::clamp<int>(sc<int>(maxLevel), 0, 8);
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
        const int shift = i + baseShift;
        const int lvlW  = std::max(1, (monW + (1 << shift) - 1) >> shift);
        const int lvlH  = std::max(1, (monH + (1 << shift) - 1) >> shift);
        if (!ensureFB(found->levels[i], "kawase-mip-" + std::to_string(i), lvlW, lvlH))
            return nullptr;
    }
    for (int i = clamped + 1; i < sc<int>(found->levels.size()); ++i)
        releaseBlurFB(found->levels[i]);

    const int baseDiv = 1 << (1 + baseShift);
    const int halfW   = std::max(1, (monW + baseDiv - 1) >> (1 + baseShift));
    const int halfH   = std::max(1, (monH + baseDiv - 1) >> (1 + baseShift));
    if (needHalfUp) {
        if (!ensureFB(found->halfUp, "kawase-half-up", halfW, halfH))
            return nullptr;
    } else
        releaseBlurFB(found->halfUp);

    if (needHalfFinish) {
        if (!ensureFB(found->halfFinish, "kawase-half-finish", halfW, halfH))
            return nullptr;
    } else
        releaseBlurFB(found->halfFinish);

    found->lastUsed = std::chrono::steady_clock::now();
    m_impl.scheduleIdleVramTrim();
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

    CBox        MONITORBOX = {0, 0, m_renderData.pMonitor->m_transformedSize.x, m_renderData.pMonitor->m_transformedSize.y};
    const auto& glMatrix   = Render::renderer()->projectBoxToTarget(ctx, MONITORBOX);

    static auto PBLURVIBRANCY         = CConfigValue<Config::FLOAT>("decoration:blur:vibrancy");
    static auto PBLURVIBRANCYDARKNESS = CConfigValue<Config::FLOAT>("decoration:blur:vibrancy_darkness");
    static auto PBLURCONTRAST         = CConfigValue<Config::FLOAT>("decoration:blur:contrast");
    static auto PBLURBRIGHTNESS       = CConfigValue<Config::FLOAT>("decoration:blur:brightness");
    static auto PBLURNOISE            = CConfigValue<Config::FLOAT>("decoration:blur:noise");

    CRegion     outputDamage{originalDamage};
    outputDamage.intersect(MONITORBOX);

    const SBlurMaterialContext materialContext{
        .blurContext  = context,
        .outputDamage = outputDamage,
        .strength     = strength,
    };
    m_material->prepareForFrame(ctx, materialContext);

    const SBlurParams  PARAMS                  = resolveBlurParams(ctx, strength);
    const auto         BLUR_PASSES             = PARAMS.blurPasses;
    const float        BLUR_RADIUS             = PARAMS.blurRadius;
    const auto         MATERIAL_REQUIREMENTS   = m_material->requirements();
    const bool         REQUIRES_PREPARED_INPUT = PARAMS.requiresPreparedInput;
    const bool         RAW_BACKDROP            = PARAMS.rawBackdrop;
    const bool         skipCM                  = PARAMS.skipCM;
    const bool         skipPrepare             = PARAMS.skipPrepare;
    const bool         halfResFinish           = PARAMS.cacheableMaterial && BLUR_PASSES >= 1;
    const bool         singlePassLiquidDown    = halfResFinish && BLUR_PASSES == 1 && RAW_BACKDROP;
    const bool         singlePassHalfUp        = PARAMS.singlePassHalfUp;
    const bool         liquidDirectFinish      = context.skipFinish && RAW_BACKDROP && skipCM && halfResFinish && !outputDamage.empty();
    const bool         identityFinish          = PARAMS.identityFinish && !outputDamage.empty();
    const bool         directFinish            = liquidDirectFinish || identityFinish;
    const bool         halfResOutput           = !directFinish && PARAMS.cachesFinished && !outputDamage.empty();
    const bool         fusedFinishInUp         = PARAMS.fusedFinishInUp && halfResOutput;
    const bool         needHalfFinish          = halfResOutput;
    const bool         needHalfUp              = singlePassHalfUp && !fusedFinishInUp;

    SP<CGLFramebuffer> POUTPUTFB;
    if (!directFinish && !halfResOutput) {
        POUTPUTFB = dynamicPointerCast<CGLFramebuffer>(Render::renderer()->getWorkBuffer(ctx));
        if (!POUTPUTFB)
            return nullptr;
    }

    const DRMFormat pyramidFormat = POUTPUTFB ? POUTPUTFB->m_drmFormat : source->m_drmFormat;
    const bool      wantCache =
        ctx.m_backdropHash != 0 && halfResFinish && !ctx.readOnlyEffects() && ctx.m_mode == RENDER_MODE_NORMAL && source == ctx.m_data.currentFB && !outputDamage.empty();

    SMonitorBlurPyramid* pyramid = BLUR_PASSES > 0 ? acquirePyramid(ctx, pyramidFormat, BLUR_PASSES, needHalfUp, needHalfFinish) : nullptr;
    if (BLUR_PASSES == 0 && ctx.m_data.pMonitor) {
        if (auto* p = findPyramid(ctx.m_data.pMonitor.lock())) {
            for (auto& lvl : p->levels)
                releaseBlurFB(lvl);
            releaseBlurFB(p->halfUp);
            releaseBlurFB(p->halfFinish);
            p->entries.clear();
        }
    }
    if (BLUR_PASSES > 0 && !pyramid)
        return nullptr;

    if (halfResOutput)
        POUTPUTFB = pyramid->halfFinish;

    const bool canUseCache   = pyramid && wantCache;
    const bool cacheFinished = canUseCache && PARAMS.cachesFinished;
    const auto cacheFB       = pyramid ? selectCacheFB(PARAMS, *pyramid) : SP<CGLFramebuffer>{};

    auto       evictCacheRegion = [](SMonitorBlurPyramid& p, const CRegion& written, uint64_t keepHash) {
        for (auto& e : p.entries) {
            if (e.belowHash != keepHash)
                e.validRegion.subtract(written);
        }
        std::erase_if(p.entries, [](const auto& e) { return e.validRegion.empty(); });
    };

    const CRegion cacheCheck         = paddedSampleRegion(outputDamage, PARAMS.samplePad, MONITORBOX);
    CRegion       kawaseTargetDamage = cacheCheck;
    bool          cacheHit           = false;
    if (canUseCache) {
        const uint64_t paramsHash = computeCacheParamsHash(ctx, PARAMS);
        if (pyramid->paramsHash != paramsHash) {
            pyramid->entries.clear();
            pyramid->paramsHash = paramsHash;
        }

        SKawaseCacheEntry* entry   = findCacheEntry(*pyramid, ctx.m_backdropHash);
        CRegion            missing = entry ? cacheCheck.copy().subtract(entry->validRegion) : cacheCheck.copy();

        if (missing.empty()) {
            cacheHit = true;
            g_kawaseCacheHits++;
        } else {
            g_kawaseCacheMisses++;
            // Pad by 2px so 1px rounding differences between pass and element regions still hit cache.
            CRegion fillTarget = cacheCheck.copy().expand(2.F).intersect(MONITORBOX);
            if (entry)
                fillTarget.subtract(entry->validRegion);
            kawaseTargetDamage = fillTarget.empty() ? std::move(missing) : std::move(fillTarget);
        }
    }

    const auto projForFB = [&](bool halfRes, int w, int h) -> Mat3x3 {
        if (!halfRes)
            return glMatrix;
        const Vector2D sz{sc<double>(w), sc<double>(h)};
        return Mat3x3::outputProjection(sz, HYPRUTILS_TRANSFORM_NORMAL).projectBox({0.0, 0.0, sz.x, sz.y}, HYPRUTILS_TRANSFORM_NORMAL, 0.0);
    };
    const auto damageForFB = [&](const CRegion& src, bool halfRes, int w, int h) -> CRegion {
        CRegion out = src;
        if (halfRes && !out.empty()) {
            out.scale({sc<double>(w) / MONITORBOX.width, sc<double>(h) / MONITORBOX.height});
            out.expand(2.0);
            out.intersect(CBox{0.0, 0.0, sc<double>(w), sc<double>(h)});
        }
        return out;
    };

    SP<CGLFramebuffer> currentRenderToFB = source;
    SP<CGLFramebuffer> PPREPAREDFB;

    if (!cacheHit) {
        CRegion     workingDamage{kawaseTargetDamage};
        const float kRad          = kawaseRadius(ctx);
        const float maxWorkingRad = kRad > 0.F ? (kRad + 4.F) : 0.F;
        if (maxWorkingRad > 0.F)
            workingDamage.expand(maxWorkingRad);
        workingDamage.intersect(MONITORBOX);

        if (!skipPrepare) {
            PPREPAREDFB = dynamicPointerCast<CGLFramebuffer>(Render::renderer()->getWorkBuffer(ctx));
            if (!PPREPAREDFB)
                return nullptr;

            const int prepW = std::max(1, sc<int>(PPREPAREDFB->m_size.x));
            const int prepH = std::max(1, sc<int>(PPREPAREDFB->m_size.y));

            PPREPAREDFB->bind();

            m_impl.setActiveTexture(GL_TEXTURE0);
            auto currentTex = source->getTexture();
            currentTex->bind();
            currentTex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            currentTex->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_LINEAR);

            WP<CShader> shader;
            if (!skipCM) {
                const auto settings = blurIntermediateCMSettings(ctx, /* toIntermediate */ true);
                shader              = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLURPREPARE, SH_FEAT_CM, settings.sourceTF, settings.targetTF));

                m_impl.passCMUniforms(shader, Render::renderer()->workBufferImageDescription(ctx), getDefaultImageDescription(), false, -1.F, -1, settings);
            } else
                shader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLURPREPARE));

            shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, projForFB(false, prepW, prepH).getMatrix());
            shader->setUniformFloat(SHADER_CONTRAST, RAW_BACKDROP ? 1.0F : *PBLURCONTRAST);
            shader->setUniformFloat(SHADER_BRIGHTNESS, RAW_BACKDROP ? 1.0F : *PBLURBRIGHTNESS);
            shader->setUniformInt(SHADER_TEX, 0);

            const CRegion prepDamage = damageForFB(workingDamage, false, prepW, prepH);

            m_impl.bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
            if (!prepDamage.empty())
                m_impl.drawArraysWithDamage(ctx, prepDamage, false, GL_TRIANGLE_STRIP, 4);
            currentRenderToFB = PPREPAREDFB;
        }

        if (BLUR_PASSES > 0 && !workingDamage.empty()) {
            const int  baseShift = PARAMS.baseShift;
            const auto upStep    = [&](int64_t srcLevel) -> float { return std::ceil((0.5F * BLUR_RADIUS + 0.5F) * sc<float>(1 << (srcLevel + baseShift))); };
            const auto downStep  = [&](int64_t dstLevel) -> float { return std::ceil((BLUR_RADIUS + 0.5F) * sc<float>(1 << (dstLevel - 1 + baseShift))); };

            std::array<float, 9> upRad{};
            std::array<float, 9> downRad{};
            const int64_t        minUpPass = halfResFinish ? 1 : 0;

            if (singlePassLiquidDown) {
                downRad[1] = 0.0F;
            } else if (BLUR_PASSES == 1 && (singlePassHalfUp || fusedFinishInUp)) {
                upRad[1]   = 0.0F;
                downRad[1] = upStep(1);
            } else {
                upRad[minUpPass] = 0.0F;
                for (int64_t i = minUpPass + 1; i < BLUR_PASSES; ++i)
                    upRad[i] = upRad[i - 1] + upStep(i);
                downRad[BLUR_PASSES] = upRad[BLUR_PASSES - 1] + upStep(BLUR_PASSES);
                for (int64_t i = BLUR_PASSES - 1; i >= 1; --i)
                    downRad[i] = downRad[i + 1] + downStep(i + 1);
            }

            const auto damageAtRadius = [&](float rad) -> CRegion {
                const float clampedRad = maxWorkingRad > 0.F ? std::min(rad, maxWorkingRad) : rad;
                CRegion     out{kawaseTargetDamage};
                if (clampedRad > 0.F)
                    out.expand(clampedRad);
                out.intersect(MONITORBOX);
                return out;
            };

            auto runMipPass = [&](WP<CShader> shader, ePreparedFragmentShader frag, const SP<CGLFramebuffer>& srcFB, const SP<CGLFramebuffer>& dstFB, const CRegion& monDamage,
                                  float radiusScale = 1.0F, bool applyVibrancy = false, float blur2HalfPixelScale = 0.25F) {
                const int   dstW = std::max(1, sc<int>(dstFB->m_size.x));
                const int   dstH = std::max(1, sc<int>(dstFB->m_size.y));
                const float srcW = std::max(1.F, sc<float>(srcFB->m_size.x));
                const float srcH = std::max(1.F, sc<float>(srcFB->m_size.y));

                dstFB->bind();

                m_impl.setActiveTexture(GL_TEXTURE0);
                auto srcTex = srcFB->getTexture();
                configureMipTexture(srcTex);

                const auto levelProj = Mat3x3::outputProjection({sc<double>(dstW), sc<double>(dstH)}, HYPRUTILS_TRANSFORM_NORMAL)
                                           .projectBox({0.0, 0.0, sc<double>(dstW), sc<double>(dstH)}, HYPRUTILS_TRANSFORM_NORMAL, 0.0);

                shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, levelProj.getMatrix());
                shader->setUniformFloat(SHADER_RADIUS, BLUR_RADIUS * radiusScale);
                if (frag == SH_FRAG_BLUR1) {
                    if (srcW > sc<float>(dstW) * 2.5F)
                        shader->setUniformFloat2(SHADER_HALFPIXEL, 0.5f / sc<float>(dstW), 0.5f / sc<float>(dstH));
                    else
                        shader->setUniformFloat2(SHADER_HALFPIXEL, 1.0f / srcW, 1.0f / srcH);
                    if (applyVibrancy) {
                        shader->setUniformInt(SHADER_PASSES, 1);
                        shader->setUniformFloat(SHADER_VIBRANCY, *PBLURVIBRANCY);
                        shader->setUniformFloat(SHADER_VIBRANCY_DARKNESS, *PBLURVIBRANCYDARKNESS);
                    }
                } else
                    shader->setUniformFloat2(SHADER_HALFPIXEL, blur2HalfPixelScale / srcW, blur2HalfPixelScale / srcH);
                shader->setUniformInt(SHADER_TEX, 0);

                CRegion levelDamage = monDamage.copy();
                levelDamage.scale({sc<double>(dstW) / MONITORBOX.width, sc<double>(dstH) / MONITORBOX.height});
                levelDamage.expand(2.0);
                levelDamage.intersect(CBox{0.0, 0.0, sc<double>(dstW), sc<double>(dstH)});

                m_impl.bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
                if (!levelDamage.empty())
                    m_impl.drawArraysWithDamage(ctx, levelDamage, false, GL_TRIANGLE_STRIP, 4);
            };

            auto bindFusedFinishUpShader = [&]() -> WP<CShader> {
                WP<CShader> shader;
                if (!skipCM) {
                    const auto settings = blurIntermediateCMSettings(ctx, /* toIntermediate */ false);
                    shader              = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR2, SH_FEAT_BLUR_FINISH | SH_FEAT_CM, settings.sourceTF, settings.targetTF));
                    m_impl.passCMUniforms(shader, getDefaultImageDescription(), Render::renderer()->workBufferImageDescription(ctx), false, -1.F, -1, settings);
                } else
                    shader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR2, SH_FEAT_BLUR_FINISH));

                shader->setUniformFloat(SHADER_NOISE, *PBLURNOISE);
                const float finishBrightness = PARAMS.fusedPrepareInFinish ? *PBLURBRIGHTNESS : std::min(1.0F, *PBLURBRIGHTNESS);
                shader->setUniformFloat(SHADER_BRIGHTNESS, finishBrightness);
                shader->setUniformFloat(SHADER_CONTRAST, PARAMS.fusedPrepareInFinish ? *PBLURCONTRAST : 1.0F);
                return shader;
            };

            if (singlePassLiquidDown) {
                // Single-pass 8-tap bilinear downsample directly into half-res levels[1].
                // Variance-matched to BLUR1 (0.5 r^2) + BLUR2 (0.333 r^2) = 0.833 r^2 -> sqrt(0.833 / 1.333) = 0.7906.
                auto upShader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR2));
                runMipPass(upShader, SH_FRAG_BLUR2, currentRenderToFB, pyramid->levels[1], kawaseTargetDamage, 1.0F, false, 0.7906F);
                currentRenderToFB = pyramid->levels[1];
            } else {
                const bool  useVibrancy = !RAW_BACKDROP && *PBLURVIBRANCY != 0.0F;
                WP<CShader> downShader;
                for (int64_t i = 1; i <= BLUR_PASSES; ++i) {
                    const auto& srcFB         = (i == 1) ? currentRenderToFB : pyramid->levels[i - 1];
                    const bool  applyVibrancy = useVibrancy && (i == BLUR_PASSES);
                    if (applyVibrancy)
                        downShader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR1, SH_FEAT_VIBRANCY));
                    else if (!downShader)
                        downShader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR1));
                    runMipPass(downShader, SH_FRAG_BLUR1, srcFB, pyramid->levels[i], damageAtRadius(downRad[i]), 1.0F, applyVibrancy);
                }

                if (BLUR_PASSES == 1 && (singlePassHalfUp || fusedFinishInUp)) {
                    const auto& dstFB    = fusedFinishInUp ? pyramid->halfFinish : pyramid->halfUp;
                    auto        upShader = fusedFinishInUp ? bindFusedFinishUpShader() : m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR2));
                    runMipPass(upShader, SH_FRAG_BLUR2, pyramid->levels[1], dstFB, damageAtRadius(upRad[1]));
                    pyramid->levels[1]->invalidate({GL_COLOR_ATTACHMENT0});
                    if (fusedFinishInUp)
                        dstFB->setImageDescription(Render::renderer()->workBufferImageDescription(ctx));
                    currentRenderToFB = dstFB;
                } else {
                    if (BLUR_PASSES - 1 >= minUpPass) {
                        WP<CShader> upShader;
                        for (int64_t i = BLUR_PASSES - 1; i >= minUpPass; --i) {
                            const bool    finalFused = fusedFinishInUp && (i == minUpPass);
                            const CRegion passDamage = damageAtRadius(upRad[i]);
                            if (finalFused) {
                                auto fusedShader = bindFusedFinishUpShader();
                                runMipPass(fusedShader, SH_FRAG_BLUR2, pyramid->levels[i + 1], pyramid->halfFinish, passDamage);
                                pyramid->halfFinish->setImageDescription(Render::renderer()->workBufferImageDescription(ctx));
                                currentRenderToFB = pyramid->halfFinish;
                            } else {
                                if (!upShader)
                                    upShader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR2));
                                if (i == 0) {
                                    auto fullUpFB = dynamicPointerCast<CGLFramebuffer>(Render::renderer()->getWorkBuffer(ctx));
                                    if (!fullUpFB)
                                        return nullptr;
                                    runMipPass(upShader, SH_FRAG_BLUR2, pyramid->levels[1], fullUpFB, passDamage);
                                    currentRenderToFB = fullUpFB;
                                } else {
                                    runMipPass(upShader, SH_FRAG_BLUR2, pyramid->levels[i + 1], pyramid->levels[i], passDamage);
                                }
                            }
                            if (i + 1 >= 2 && pyramid->levels[i + 1] && pyramid->levels[i + 1]->isAllocated())
                                pyramid->levels[i + 1]->invalidate({GL_COLOR_ATTACHMENT0});
                        }
                        if (fusedFinishInUp && pyramid->levels[1] && pyramid->levels[1]->isAllocated())
                            pyramid->levels[1]->invalidate({GL_COLOR_ATTACHMENT0});
                    }

                    if (halfResFinish && !fusedFinishInUp)
                        currentRenderToFB = pyramid->levels[1];
                }
            }

            if (canUseCache && (!cacheFinished || fusedFinishInUp)) {
                recordCacheRegion(*pyramid, ctx.m_backdropHash, kawaseTargetDamage, MONITORBOX, evictCacheRegion);
            } else if (!canUseCache) {
                evictCacheRegion(*pyramid, workingDamage.copy().expand(2.F).intersect(MONITORBOX), 0);
            }
        }
    } else {
        currentRenderToFB = cacheFB;
    }

    if (directFinish || fusedFinishInUp || (cacheHit && cacheFinished)) {
        if (liquidDirectFinish && context.skippedFinishOut)
            *context.skippedFinishOut = true;
        if (currentRenderToFB && currentRenderToFB->getTexture()) {
            m_impl.setActiveTexture(GL_TEXTURE0);
            configureMipTexture(currentRenderToFB->getTexture());
        }
        return currentRenderToFB;
    }

    {
        const int outW = std::max(1, sc<int>(POUTPUTFB->m_size.x));
        const int outH = std::max(1, sc<int>(POUTPUTFB->m_size.y));

        POUTPUTFB->bind();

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

            m_impl.passCMUniforms(shader, getDefaultImageDescription(), Render::renderer()->workBufferImageDescription(ctx), false, -1.F, -1, settings);
        } else
            shader = m_impl.useShader(m_impl.getShaderVariant(MATERIAL_REQUIREMENTS.finishFragment));

        shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, projForFB(halfResOutput, outW, outH).getMatrix());
        shader->setUniformFloat(SHADER_NOISE, RAW_BACKDROP ? 0.0F : *PBLURNOISE);
        const float finishBrightness = PARAMS.fusedPrepareInFinish ? *PBLURBRIGHTNESS : std::min(1.0F, *PBLURBRIGHTNESS);
        shader->setUniformFloat(SHADER_BRIGHTNESS, RAW_BACKDROP ? 1.0F : finishBrightness);
        if (MATERIAL_REQUIREMENTS.finishFragment == SH_FRAG_BLURFINISH)
            shader->setUniformFloat(SHADER_CONTRAST, PARAMS.fusedPrepareInFinish ? *PBLURCONTRAST : 1.0F);
        shader->setUniformInt(SHADER_TEX, 0);
        if (REQUIRES_PREPARED_INPUT)
            shader->setUniformInt(SHADER_SHARP_TEX, 1);
        if (RAW_BACKDROP)
            shader->setUniformFloat(SHADER_LIQUID_UV_SCALE, 1.0F);
        m_material->bindFinish(ctx, shader, materialContext);

        const CRegion& finishSrc    = cacheFinished ? kawaseTargetDamage : outputDamage;
        const CRegion  finishDamage = damageForFB(finishSrc, halfResOutput, outW, outH);

        m_impl.bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
        if (!finishDamage.empty())
            m_impl.drawArraysWithDamage(ctx, finishDamage, false /* this region is already transformed */, GL_TRIANGLE_STRIP, 4);

        if (cacheFinished) {
            if (currentRenderToFB && currentRenderToFB != POUTPUTFB && currentRenderToFB->isAllocated())
                currentRenderToFB->invalidate({GL_COLOR_ATTACHMENT0});
            recordCacheRegion(*pyramid, ctx.m_backdropHash, kawaseTargetDamage, MONITORBOX, evictCacheRegion);
        }
    }

    if (POUTPUTFB && POUTPUTFB->getTexture()) {
        m_impl.setActiveTexture(GL_TEXTURE0);
        configureMipTexture(POUTPUTFB->getTexture());
    }
    return POUTPUTFB;
}
