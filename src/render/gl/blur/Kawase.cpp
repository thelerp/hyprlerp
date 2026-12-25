#include "Kawase.hpp"

#include "../../BackdropHash.hpp"
#include "../../OpenGL.hpp"
#include "../../Renderer.hpp"
#include "../../SceneResources.hpp"
#include "../../../config/ConfigValue.hpp"
#include "../../../output/MonitorResources.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <format>
#include <utility>

using namespace Render;
using namespace Render::GL;
using namespace NColorManagement;

namespace {
    namespace BH = Render::BackdropHash;

    std::atomic<uint64_t> g_nextBlurProviderId{1};
    uint64_t              g_kawaseCacheHits   = 0;
    uint64_t              g_kawaseCacheMisses = 0;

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

    float cacheEvictMargin(int baseShift) {
        return std::max(4.F, 4.F * sc<float>(1 << baseShift) + 2.F);
    }

    uint64_t combineCacheKey(uint64_t backdropHash, uint64_t paramsHash) {
        if (backdropHash == 0)
            return 0;
        uint64_t key = backdropHash;
        BH::mix(key, paramsHash);
        return key ? key : 1ULL;
    }

    SKawaseCacheEntry* findSlotEntry(SKawaseSlotMeta& meta, uint64_t hash) {
        for (auto& e : meta.entries) {
            if (e.belowHash == hash)
                return &e;
        }
        return nullptr;
    }

    const SKawaseCacheEntry* findSlotEntry(const SKawaseSlotMeta& meta, uint64_t hash) {
        for (const auto& e : meta.entries) {
            if (e.belowHash == hash)
                return &e;
        }
        return nullptr;
    }

    void evictSlotRegion(SKawaseSlotMeta& meta, const CRegion& written, uint64_t keepHash) {
        for (auto& e : meta.entries) {
            if (e.belowHash != keepHash)
                e.validRegion.subtract(written);
        }
        std::erase_if(meta.entries, [](const auto& e) { return e.validRegion.empty(); });
    }

    void recordSlotRegion(SKawaseSlotMeta& meta, int baseShift, uint64_t hash, const CRegion& targetDamage, const CBox& monitorBox) {
        const float evictMargin = cacheEvictMargin(baseShift);
        evictSlotRegion(meta, targetDamage.copy().expand(evictMargin).intersect(monitorBox), hash);
        auto* entry = findSlotEntry(meta, hash);
        if (!entry) {
            if (meta.entries.size() >= 16)
                meta.entries.erase(meta.entries.begin());
            meta.entries.push_back({.belowHash = hash});
            entry = &meta.entries.back();
        }
        entry->validRegion.add(targetDamage);
    }

    bool slotOverlapsRegion(const SKawaseSlotMeta& meta, const CRegion& paddedTarget) {
        if (paddedTarget.empty())
            return false;
        for (const auto& e : meta.entries) {
            if (!e.validRegion.copy().intersect(paddedTarget).empty())
                return true;
        }
        return false;
    }

    Mat3x3 projForBlurFB(const Mat3x3& glMatrix, bool halfRes, int w, int h) {
        if (!halfRes)
            return glMatrix;
        const Vector2D sz{sc<double>(w), sc<double>(h)};
        return Mat3x3::outputProjection(sz, HYPRUTILS_TRANSFORM_NORMAL).projectBox({0.0, 0.0, sz.x, sz.y}, HYPRUTILS_TRANSFORM_NORMAL, 0.0);
    }

    CRegion damageForBlurFB(const CRegion& src, const CBox& monitorBox, bool halfRes, int w, int h) {
        CRegion out = src;
        if (halfRes && !out.empty()) {
            out.scale({sc<double>(w) / monitorBox.width, sc<double>(h) / monitorBox.height});
            out.expand(2.0);
            out.intersect(CBox{0.0, 0.0, sc<double>(w), sc<double>(h)});
        }
        return out;
    }
}

int Render::GL::blurPyramidBaseShift(int monW, int monH) {
    return pyramidBaseShift(monW, monH);
}

void Render::GL::adjustAdaptiveMotionBlur(int64_t rawPasses, float rawRadius, bool adaptiveMotion, int64_t& outPasses, float& outRadius) {
    outPasses = rawPasses;
    outRadius = rawRadius;
    if (adaptiveMotion && rawPasses >= 2) {
        outPasses = rawPasses - 1;
        outRadius = rawRadius * 1.45F;
    }
}

SKawaseCacheStats Render::GL::kawaseCacheStats() {
    return {.hits = g_kawaseCacheHits, .misses = g_kawaseCacheMisses};
}

size_t Render::GL::selectKawaseCacheSlot(const std::vector<SKawaseSlotMeta>& slots, uint64_t belowHash, const CRegion& paddedTarget, size_t maxSlots) {
    if (belowHash != 0) {
        for (size_t i = 0; i < slots.size(); ++i) {
            if (findSlotEntry(slots[i], belowHash))
                return i;
        }
    }

    for (size_t i = 0; i < slots.size(); ++i) {
        if (!slotOverlapsRegion(slots[i], paddedTarget))
            return i;
    }

    if (slots.size() < std::max<size_t>(1, maxSlots))
        return slots.size();

    size_t lruIdx = 0;
    for (size_t i = 1; i < slots.size(); ++i) {
        if (slots[i].lastUsedSeq < slots[lruIdx].lastUsedSeq)
            lruIdx = i;
    }
    return lruIdx;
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

CDualKawaseBlurProvider::CDualKawaseBlurProvider(CHyprOpenGLImpl& impl, UP<IGLBlurMaterial> material) :
    m_impl(impl), m_material(std::move(material)), m_providerId(g_nextBlurProviderId.fetch_add(1, std::memory_order_relaxed)) {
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

    int64_t     passes = m_material->blurPasses(ctx, *PBLURPASSES);
    float       size   = sc<float>(m_material->blurSizeForDamage(ctx, *PBLURSIZE));
    adjustAdaptiveMotionBlur(passes, size, ctx.m_blurAdaptiveMotion, passes, size);
    return passes > 0 ? dualKawaseDamageRadius(sc<int64_t>(std::ceil(size)), passes) : 0.F;
}

float CDualKawaseBlurProvider::damageRadius(const CRenderContext& ctx) const {
    return kawaseRadius(ctx) + m_material->sampleRadius(ctx);
}

CDualKawaseBlurProvider::SBlurParams CDualKawaseBlurProvider::resolveBlurParams(const CRenderContext& ctx, float strength, bool allowAdaptive) const {
    static auto PBLURSIZE   = CConfigValue<Config::INTEGER>("decoration:blur:size");
    static auto PBLURPASSES = CConfigValue<Config::INTEGER>("decoration:blur:passes");

    SBlurParams params;
    const auto  pMonitor = ctx.m_data.pMonitor;
    if (!pMonitor)
        return params;

    params.monSize = pMonitor->m_transformedSize;
    params.monW    = std::max(1, sc<int>(params.monSize.x));
    params.monH    = std::max(1, sc<int>(params.monSize.y));

    params.baseShift   = pyramidBaseShift(params.monW, params.monH);
    int64_t rawPasses  = std::clamp<int64_t>(m_material->blurPasses(ctx, *PBLURPASSES), 0, 8);
    float   rawRadius  = m_material->blurSize(ctx, *PBLURSIZE, strength);
    adjustAdaptiveMotionBlur(rawPasses, rawRadius, allowAdaptive && ctx.m_blurAdaptiveMotion, rawPasses, rawRadius);
    params.blurPasses = rawPasses > 0 ? std::clamp<int64_t>(rawPasses, 1, std::max(1, 8 - params.baseShift)) : 0;
    params.blurRadius = params.baseShift > 0 ? std::max(0.5F, rawRadius / sc<float>(1 << params.baseShift)) : rawRadius;

    const float rawSample = m_material->sampleRadius(ctx);
    params.samplePad      = rawSample > 0.F ? (std::ceil(rawSample) + 2.F) : 0.F;

    static auto PBLURCONTRAST   = CConfigValue<Config::FLOAT>("decoration:blur:contrast");
    static auto PBLURBRIGHTNESS = CConfigValue<Config::FLOAT>("decoration:blur:brightness");
    static auto PBLURNOISE      = CConfigValue<Config::FLOAT>("decoration:blur:noise");

    const auto  req              = m_material->requirements();
    params.requiresPreparedInput = req.preparedInput;
    params.requiresRawSharpInput = req.rawSharpInput;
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
    // Keep BLUR_DEFAULT and BLUR_LIQUID in separate half-res cache pools so overlapping Z-layers
    // and different blur variants never overwrite each other via shared scratch.levels[1].
    params.ownsHalfCache = params.cacheableMaterial && halfResFinish;
    return params;
}

CDualKawaseBlurProvider::SMonitorBlurCache* CDualKawaseBlurProvider::findCache(const PHLMONITOR& pMonitor) {
    for (auto& c : m_caches) {
        if (c.monitor == pMonitor)
            return &c;
    }
    return nullptr;
}

const CDualKawaseBlurProvider::SMonitorBlurCache* CDualKawaseBlurProvider::findCache(const PHLMONITOR& pMonitor) const {
    for (const auto& c : m_caches) {
        if (c.monitor == pMonitor)
            return &c;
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

uint64_t CDualKawaseBlurProvider::staticFallbackCacheKey(const CRenderContext& ctx, const SBlurParams& params, float strength, uint64_t backdropHash) const {
    if (!ctx.m_blurAdaptiveMotion || backdropHash == 0)
        return 0;

    const SBlurParams staticParams = resolveBlurParams(ctx, strength, false);
    if (!staticParams.ownsHalfCache || staticParams.baseShift != params.baseShift || staticParams.cachesFinished != params.cachesFinished)
        return 0;

    return combineCacheKey(backdropHash, computeCacheParamsHash(ctx, staticParams));
}

bool CDualKawaseBlurProvider::hasCachedBackdrop(const CRenderContext& ctx, uint64_t backdropHash, float strength, const CRegion& region) const {
    const auto pMonitor = ctx.m_data.pMonitor;
    if (backdropHash == 0 || region.empty() || !pMonitor || ctx.readOnlyEffects() || ctx.m_mode != RENDER_MODE_NORMAL)
        return false;

    const SBlurParams PARAMS = resolveBlurParams(ctx, strength);
    if (PARAMS.blurPasses <= 0 || !PARAMS.cacheableMaterial || !PARAMS.ownsHalfCache || PARAMS.requiresRawSharpInput)
        return false;

    const auto* cache = findCache(pMonitor.lock());
    if (!cache || cache->monitorSize != PARAMS.monSize || cache->baseShift != PARAMS.baseShift)
        return false;

    const CRegion needed   = paddedSampleRegion(region, PARAMS.samplePad, {{}, PARAMS.monSize});
    const auto    hasEntry = [&](uint64_t cacheKey) {
        if (cacheKey == 0)
            return false;
        for (const auto& slot : cache->slots) {
            if (!slot.fb || !slot.fb->isAllocated())
                continue;
            const auto* entry = findSlotEntry(slot.meta, cacheKey);
            if (entry && needed.copy().subtract(entry->validRegion).empty())
                return true;
        }
        return false;
    };

    if (const uint64_t staticKey = staticFallbackCacheKey(ctx, PARAMS, strength, backdropHash); hasEntry(staticKey))
        return true;

    return hasEntry(combineCacheKey(backdropHash, computeCacheParamsHash(ctx, PARAMS)));
}

bool CDualKawaseBlurProvider::trimIdle(const PHLMONITOR& monitor, std::chrono::steady_clock::time_point now, std::chrono::seconds maxIdle, bool aggressive) {
    bool anySharedRemaining = false;
    if (monitor) {
        if (const auto resources = monitor->resources())
            anySharedRemaining |= resources->blurScratch().trimIdle(now, maxIdle, aggressive);
    }

    std::erase_if(m_caches, [&](SMonitorBlurCache& c) {
        if (c.monitor.expired()) {
            for (auto& slot : c.slots)
                releaseBlurFB(slot.fb);
            return true;
        }
        if (monitor && c.monitor != monitor)
            return false;

        if (!monitor) {
            if (const auto mon = c.monitor.lock()) {
                if (const auto resources = mon->resources())
                    anySharedRemaining |= resources->blurScratch().trimIdle(now, maxIdle, aggressive);
            }
        }

        if (aggressive) {
            for (auto& slot : c.slots)
                releaseBlurFB(slot.fb);
            c.slots.clear();
            return true;
        }

        std::erase_if(c.slots, [&](SCacheSlot& slot) {
            if ((now - slot.lastUsed) < maxIdle)
                return false;
            releaseBlurFB(slot.fb);
            return true;
        });

        return c.slots.empty() && (now - c.lastUsed) >= maxIdle;
    });
    return !m_caches.empty() || anySharedRemaining;
}

CDualKawaseBlurProvider::SMonitorBlurCache* CDualKawaseBlurProvider::acquireCache(CRenderContext& ctx, DRMFormat format, int baseShift, bool needHalfFinish) {
    const auto pMonitor = ctx.m_data.pMonitor;
    if (!pMonitor)
        return nullptr;

    std::erase_if(m_caches, [](const auto& c) { return c.monitor.expired(); });

    SMonitorBlurCache* found = findCache(pMonitor.lock());
    if (!found) {
        m_caches.emplace_back(SMonitorBlurCache{.monitor = pMonitor});
        found = &m_caches.back();
    }

    const Vector2D monSize = pMonitor->m_transformedSize;
    if (found->monitorSize != monSize || found->format != format || found->baseShift != baseShift) {
        for (auto& slot : found->slots)
            releaseBlurFB(slot.fb);
        found->slots.clear();
        found->monitorSize = monSize;
        found->format      = format;
        found->baseShift   = baseShift;
    }

    if (!needHalfFinish) {
        for (auto& slot : found->slots)
            releaseBlurFB(slot.fb);
        found->slots.clear();
    }

    found->lastUsed = std::chrono::steady_clock::now();
    m_impl.scheduleIdleVramTrim();
    return found;
}

SP<CGLFramebuffer> CDualKawaseBlurProvider::ensureSlotFB(SMonitorBlurCache& cache, size_t slotIndex, DRMFormat format) {
    if (slotIndex >= cache.slots.size())
        cache.slots.resize(slotIndex + 1);

    auto&     slot    = cache.slots[slotIndex];
    const int monW    = std::max(1, sc<int>(cache.monitorSize.x));
    const int monH    = std::max(1, sc<int>(cache.monitorSize.y));
    const int baseDiv = 1 << (1 + cache.baseShift);
    const int halfW   = std::max(1, (monW + baseDiv - 1) >> (1 + cache.baseShift));
    const int halfH   = std::max(1, (monH + baseDiv - 1) >> (1 + cache.baseShift));

    if (!slot.fb)
        slot.fb = makeShared<CGLFramebuffer>(std::format("kawase-half-slot-{}", slotIndex));
    if (!slot.fb->isAllocated() || sc<int>(slot.fb->m_size.x) != halfW || sc<int>(slot.fb->m_size.y) != halfH || slot.fb->m_drmFormat != format) {
        if (!slot.fb->alloc(halfW, halfH, format))
            return nullptr;
        configureMipTexture(slot.fb->getTexture());
        slot.meta.entries.clear();
    }

    slot.lastUsed         = std::chrono::steady_clock::now();
    slot.meta.lastUsedSeq = ++cache.nextUseSeq;
    return slot.fb;
}

CDualKawaseBlurProvider::SKawaseCacheLookup CDualKawaseBlurProvider::lookupBlurCache(CRenderContext& ctx, const SBlurParams& params, float strength,
                                                                                     const CBox& monitorBox, const CRegion& outputDamage, SMonitorBlurCache* cache,
                                                                                     bool canUseCache) const {
    SKawaseCacheLookup result;
    const CRegion      cacheCheck = paddedSampleRegion(outputDamage, params.samplePad, monitorBox);
    result.targetDamage           = cacheCheck;
    if (!canUseCache || !cache || !params.ownsHalfCache)
        return result;

    // Reuse an already-cached full-quality static backdrop during adaptive motion when valid.
    if (const uint64_t staticKey = staticFallbackCacheKey(ctx, params, strength, ctx.m_backdropHash); staticKey != 0) {
        for (size_t i = 0; i < cache->slots.size(); ++i) {
            auto& slot  = cache->slots[i];
            auto* entry = findSlotEntry(slot.meta, staticKey);
            if (!entry || !slot.fb || !slot.fb->isAllocated())
                continue;
            if (cacheCheck.copy().subtract(entry->validRegion).empty()) {
                result.hit            = true;
                result.slotIndex      = i;
                result.cacheKey       = staticKey;
                result.cacheFB        = slot.fb;
                slot.lastUsed         = std::chrono::steady_clock::now();
                slot.meta.lastUsedSeq = ++cache->nextUseSeq;
                g_kawaseCacheHits++;
                return result;
            }
        }
    }

    const uint64_t cacheKey   = combineCacheKey(ctx.m_backdropHash, computeCacheParamsHash(ctx, params));
    const float    overfillPx = (ctx.m_allowKawaseOverfill && params.ownsHalfCache && ctx.m_backdropCaptures.empty())
        ? (ctx.m_blurAdaptiveMotion ? (KAWASE_LIQUID_OVERFILL_PX * 1.5F) : KAWASE_LIQUID_OVERFILL_PX)
        : 2.F;
    result.cacheKey           = cacheKey;

    for (size_t i = 0; i < cache->slots.size(); ++i) {
        auto& slot  = cache->slots[i];
        auto* entry = findSlotEntry(slot.meta, cacheKey);
        if (!entry)
            continue;

        result.slotIndex = i;
        CRegion missing  = cacheCheck.copy().subtract(entry->validRegion);
        if (missing.empty() && slot.fb && slot.fb->isAllocated()) {
            result.hit            = true;
            result.cacheFB        = slot.fb;
            slot.lastUsed         = std::chrono::steady_clock::now();
            slot.meta.lastUsedSeq = ++cache->nextUseSeq;
            g_kawaseCacheHits++;
            return result;
        }

        g_kawaseCacheMisses++;
        CRegion fillTarget = cacheCheck.copy().expand(overfillPx).intersect(monitorBox);
        fillTarget.subtract(entry->validRegion);
        result.targetDamage = fillTarget.empty() ? std::move(missing) : std::move(fillTarget);
        return result;
    }

    g_kawaseCacheMisses++;
    CRegion fillTarget = cacheCheck.copy().expand(overfillPx).intersect(monitorBox);
    if (fillTarget.empty())
        fillTarget = cacheCheck.copy();

    std::vector<SKawaseSlotMeta> metas;
    metas.reserve(cache->slots.size());
    for (const auto& slot : cache->slots)
        metas.push_back(slot.meta);

    const CRegion paddedForSelect = fillTarget.copy().expand(cacheEvictMargin(cache->baseShift)).intersect(monitorBox);
    result.slotIndex              = selectKawaseCacheSlot(metas, cacheKey, paddedForSelect, MAX_CACHE_SLOTS);
    result.targetDamage           = std::move(fillTarget);
    return result;
}

SP<CGLFramebuffer> CDualKawaseBlurProvider::runPreparePass(CRenderContext& ctx, const SBlurParams& params, const SP<CGLFramebuffer>& source, const CRegion& workingDamage,
                                                           const Mat3x3& glMatrix) {
    static auto PBLURCONTRAST   = CConfigValue<Config::FLOAT>("decoration:blur:contrast");
    static auto PBLURBRIGHTNESS = CConfigValue<Config::FLOAT>("decoration:blur:brightness");

    auto        preparedFB = dynamicPointerCast<CGLFramebuffer>(Render::renderer()->getWorkBuffer(ctx));
    if (!preparedFB)
        return nullptr;

    const int prepW = std::max(1, sc<int>(preparedFB->m_size.x));
    const int prepH = std::max(1, sc<int>(preparedFB->m_size.y));

    preparedFB->bind();

    m_impl.setActiveTexture(GL_TEXTURE0);
    auto currentTex = source->getTexture();
    currentTex->bind();
    currentTex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    currentTex->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    WP<CShader> shader;
    if (!params.skipCM) {
        const auto settings = blurIntermediateCMSettings(ctx, /* toIntermediate */ true);
        shader              = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLURPREPARE, SH_FEAT_CM, settings.sourceTF, settings.targetTF));
        m_impl.passCMUniforms(shader, Render::renderer()->workBufferImageDescription(ctx), getDefaultImageDescription(), false, -1.F, -1, settings);
    } else
        shader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLURPREPARE));

    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, projForBlurFB(glMatrix, false, prepW, prepH).getMatrix());
    shader->setUniformFloat(SHADER_CONTRAST, params.rawBackdrop ? 1.0F : *PBLURCONTRAST);
    shader->setUniformFloat(SHADER_BRIGHTNESS, params.rawBackdrop ? 1.0F : *PBLURBRIGHTNESS);
    shader->setUniformInt(SHADER_TEX, 0);

    const CBox    monitorBox = {{}, params.monSize};
    const CRegion prepDamage = damageForBlurFB(workingDamage, monitorBox, false, prepW, prepH);

    m_impl.bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
    if (!prepDamage.empty())
        m_impl.drawArraysWithDamage(ctx, prepDamage, false, GL_TRIANGLE_STRIP, 4);
    return preparedFB;
}

SP<CGLFramebuffer> CDualKawaseBlurProvider::runFinishPass(CRenderContext& ctx, const SBlurParams& params, const SBlurMaterialContext& materialContext,
                                                          const SP<CGLFramebuffer>& source, const SP<CGLFramebuffer>& currentRenderToFB, const SP<CGLFramebuffer>& preparedFB,
                                                          const SP<CGLFramebuffer>& outputFB, const CRegion& outputDamage, const CRegion& kawaseTargetDamage,
                                                          const CBox& monitorBox, const Mat3x3& glMatrix, bool halfResOutput, bool cacheFinished, SMonitorBlurCache* cache,
                                                          size_t slotIndex, uint64_t cacheKey) {
    static auto PBLURCONTRAST   = CConfigValue<Config::FLOAT>("decoration:blur:contrast");
    static auto PBLURBRIGHTNESS = CConfigValue<Config::FLOAT>("decoration:blur:brightness");
    static auto PBLURNOISE      = CConfigValue<Config::FLOAT>("decoration:blur:noise");

    const auto  materialReq = m_material->requirements();
    const int   outW        = std::max(1, sc<int>(outputFB->m_size.x));
    const int   outH        = std::max(1, sc<int>(outputFB->m_size.y));

    outputFB->bind();

    m_impl.setActiveTexture(GL_TEXTURE0);
    configureMipTexture(currentRenderToFB->getTexture());

    const SP<CGLFramebuffer> sharpFB =
        (params.requiresPreparedInput && preparedFB)
            ? preparedFB
            : ((params.requiresRawSharpInput || (params.rawBackdrop && materialReq.finishFragment == SH_FRAG_LIQUIDFINISH)) && source && source != outputFB ? source : nullptr);
    const bool bindSharpTex = sharpFB && sharpFB->getTexture();
    if (bindSharpTex) {
        m_impl.setActiveTexture(GL_TEXTURE1);
        auto sharpTex = sharpFB->getTexture();
        sharpTex->bind();
        sharpTex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        m_impl.setActiveTexture(GL_TEXTURE0);
    }

    WP<CShader> shader;
    if (!params.skipCM) {
        const auto settings = blurIntermediateCMSettings(ctx, /* toIntermediate */ false);
        shader              = m_impl.useShader(m_impl.getShaderVariant(materialReq.finishFragment, SH_FEAT_CM, settings.sourceTF, settings.targetTF));
        m_impl.passCMUniforms(shader, getDefaultImageDescription(), Render::renderer()->workBufferImageDescription(ctx), false, -1.F, -1, settings);
    } else
        shader = m_impl.useShader(m_impl.getShaderVariant(materialReq.finishFragment));

    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, projForBlurFB(glMatrix, halfResOutput, outW, outH).getMatrix());
    shader->setUniformFloat(SHADER_NOISE, params.rawBackdrop ? 0.0F : *PBLURNOISE);
    const float finishBrightness = params.fusedPrepareInFinish ? *PBLURBRIGHTNESS : std::min(1.0F, *PBLURBRIGHTNESS);
    shader->setUniformFloat(SHADER_BRIGHTNESS, params.rawBackdrop ? 1.0F : finishBrightness);
    if (materialReq.finishFragment == SH_FRAG_BLURFINISH)
        shader->setUniformFloat(SHADER_CONTRAST, params.fusedPrepareInFinish ? *PBLURCONTRAST : 1.0F);
    shader->setUniformInt(SHADER_TEX, 0);
    if (bindSharpTex)
        shader->setUniformInt(SHADER_SHARP_TEX, 1);
    else if (params.requiresPreparedInput || params.requiresRawSharpInput || materialReq.finishFragment == SH_FRAG_LIQUIDFINISH)
        shader->setUniformInt(SHADER_SHARP_TEX, 0);
    if (params.rawBackdrop)
        shader->setUniformFloat(SHADER_LIQUID_UV_SCALE, 1.0F);
    m_material->bindFinish(ctx, shader, materialContext);

    const CRegion& finishSrc    = cacheFinished ? kawaseTargetDamage : outputDamage;
    const CRegion  finishDamage = damageForBlurFB(finishSrc, monitorBox, halfResOutput, outW, outH);

    m_impl.bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
    if (!finishDamage.empty())
        m_impl.drawArraysWithDamage(ctx, finishDamage, false /* this region is already transformed */, GL_TRIANGLE_STRIP, 4);

    if (cacheFinished && cache && slotIndex < cache->slots.size() && cacheKey != 0) {
        if (currentRenderToFB && currentRenderToFB != outputFB && currentRenderToFB->isAllocated())
            currentRenderToFB->invalidate({GL_COLOR_ATTACHMENT0});
        recordSlotRegion(cache->slots[slotIndex].meta, cache->baseShift, cacheKey, kawaseTargetDamage, monitorBox);
    }

    if (outputFB && outputFB->getTexture()) {
        m_impl.setActiveTexture(GL_TEXTURE0);
        configureMipTexture(outputFB->getTexture());
    }
    return outputFB;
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

    const SBlurParams PARAMS               = resolveBlurParams(ctx, strength);
    const auto        BLUR_PASSES          = PARAMS.blurPasses;
    const float       BLUR_RADIUS          = PARAMS.blurRadius;
    const bool        RAW_BACKDROP         = PARAMS.rawBackdrop;
    const bool        skipCM               = PARAMS.skipCM;
    const bool        skipPrepare          = PARAMS.skipPrepare;
    const bool        halfResFinish        = PARAMS.cacheableMaterial && BLUR_PASSES >= 1;
    const bool        singlePassLiquidDown = halfResFinish && BLUR_PASSES == 1 && RAW_BACKDROP;
    const bool        singlePassHalfUp     = PARAMS.singlePassHalfUp;
    bool              liquidDirectFinish   = context.skipFinish && RAW_BACKDROP && skipCM && halfResFinish && !outputDamage.empty() &&
        (!PARAMS.requiresRawSharpInput || context.sharpBGOut != nullptr);
    const bool        identityFinish       = PARAMS.identityFinish && !outputDamage.empty();
    bool              directFinish         = liquidDirectFinish || identityFinish;
    const bool        halfResOutput        = !directFinish && PARAMS.cachesFinished && !outputDamage.empty();
    const bool        fusedFinishInUp      = PARAMS.fusedFinishInUp && halfResOutput;
    const bool        needHalfFinish       = halfResOutput || PARAMS.ownsHalfCache;
    const bool        needHalfUp           = singlePassHalfUp && !fusedFinishInUp && !PARAMS.ownsHalfCache;

    SP<CGLFramebuffer> POUTPUTFB;
    if (!directFinish && !halfResOutput) {
        POUTPUTFB = dynamicPointerCast<CGLFramebuffer>(Render::renderer()->getWorkBuffer(ctx));
        if (!POUTPUTFB)
            return nullptr;
    }

    const auto resources = m_renderData.pMonitor ? m_renderData.pMonitor->resources() : WP<Monitor::CMonitorResources>{};
    if (!resources)
        return nullptr;
    auto&           scratch = resources->blurScratch();

    const DRMFormat pyramidFormat          = POUTPUTFB ? POUTPUTFB->m_drmFormat : source->m_drmFormat;
    const bool      isMainOrScopedBackdrop = source == ctx.m_data.currentFB ||
        (!ctx.m_backdropCaptures.empty() && source == ctx.m_backdropCaptures.back().framebuffer);
    const bool      wantCache =
        ctx.m_backdropHash != 0 && halfResFinish && !ctx.readOnlyEffects() && ctx.m_mode == RENDER_MODE_NORMAL && isMainOrScopedBackdrop && !outputDamage.empty();

    SMonitorBlurCache* cache = BLUR_PASSES > 0 ? acquireCache(ctx, pyramidFormat, PARAMS.baseShift, needHalfFinish) : nullptr;
    if (BLUR_PASSES == 0 && ctx.m_data.pMonitor) {
        if (auto* c = findCache(ctx.m_data.pMonitor.lock())) {
            for (auto& slot : c->slots)
                releaseBlurFB(slot.fb);
            c->slots.clear();
        }
    }
    if (BLUR_PASSES > 0 && !cache)
        return nullptr;

    const bool         canUseCache        = cache && wantCache;
    const bool         cacheFinished      = canUseCache && PARAMS.cachesFinished;
    const auto         cacheLookup        = lookupBlurCache(ctx, PARAMS, strength, MONITORBOX, outputDamage, cache, canUseCache);
    const CRegion&     kawaseTargetDamage = cacheLookup.targetDamage;
    const size_t       slotIndex          = cacheLookup.slotIndex;
    const uint64_t     cacheKey           = cacheLookup.cacheKey;
    const bool         cacheHit           = cacheLookup.hit;

    SP<CGLFramebuffer> targetSlotFB;
    if (needHalfFinish && cache && !cacheHit) {
        targetSlotFB = ensureSlotFB(*cache, slotIndex, pyramidFormat);
        if (!targetSlotFB)
            return nullptr;
    } else if (cacheHit) {
        targetSlotFB = cacheLookup.cacheFB;
    }

    if (halfResOutput)
        POUTPUTFB = targetSlotFB;

    SP<CGLFramebuffer> currentRenderToFB = source;
    SP<CGLFramebuffer> PPREPAREDFB;

    if (!cacheHit) {
        const int  baseShift = PARAMS.baseShift;
        const auto upStep    = [&](int64_t srcLevel) -> float { return std::ceil((0.5F * BLUR_RADIUS + 0.5F) * sc<float>(1 << (srcLevel + baseShift))); };
        const auto downStep  = [&](int64_t dstLevel) -> float { return std::ceil((BLUR_RADIUS + 0.5F) * sc<float>(1 << (dstLevel - 1 + baseShift))); };

        std::array<float, 9> upRad{};
        std::array<float, 9> downRad{};
        const int64_t        minUpPass = halfResFinish ? 1 : 0;

        if (BLUR_PASSES > 0) {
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
        }

        CRegion     workingDamage{kawaseTargetDamage};
        const float kRad          = kawaseRadius(ctx);
        const float pyramidRad    = BLUR_PASSES > 0 ? (downRad[1] + 4.F) : 0.F;
        const float maxWorkingRad = std::max({kRad > 0.F ? (kRad + 4.F) : 0.F, PARAMS.samplePad, pyramidRad});
        if (maxWorkingRad > 0.F)
            workingDamage.expand(maxWorkingRad);
        workingDamage.intersect(MONITORBOX);

        if (!skipPrepare) {
            PPREPAREDFB = runPreparePass(ctx, PARAMS, source, workingDamage, glMatrix);
            if (!PPREPAREDFB)
                return nullptr;
            currentRenderToFB = PPREPAREDFB;
        }

        if (BLUR_PASSES > 0 && !workingDamage.empty()) {
            auto createGLFB = [](const std::string& name) -> SP<IFramebuffer> { return makeShared<CGLFramebuffer>(name); };
            auto onAllocFB  = [](const SP<IFramebuffer>& fb) {
                if (fb)
                    configureMipTexture(fb->getTexture());
            };
            const bool writeToOwnHalf = PARAMS.ownsHalfCache && targetSlotFB && targetSlotFB->isAllocated();
            const bool needScratch    = !(singlePassLiquidDown && writeToOwnHalf);
            if (needScratch && !scratch.acquire(PARAMS.monSize, pyramidFormat, PARAMS.baseShift, sc<int>(BLUR_PASSES), needHalfUp, createGLFB, onAllocFB))
                return nullptr;
            m_impl.scheduleIdleVramTrim();

            auto levelFB  = [&](int64_t idx) -> SP<CGLFramebuffer> { return dynamicPointerCast<CGLFramebuffer>(scratch.levels[sc<size_t>(idx)]); };
            auto halfUpFB = [&]() -> SP<CGLFramebuffer> { return dynamicPointerCast<CGLFramebuffer>(scratch.halfUp); };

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
                configureMipTexture(srcFB->getTexture());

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

                const CRegion levelDamage = damageForBlurFB(monDamage, MONITORBOX, true, dstW, dstH);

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
                auto upShader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR2));
                auto dstFB    = writeToOwnHalf ? targetSlotFB : levelFB(1);
                runMipPass(upShader, SH_FRAG_BLUR2, currentRenderToFB, dstFB, kawaseTargetDamage, 1.0F, false, 0.7906F);
                currentRenderToFB = dstFB;
            } else {
                const bool  useVibrancy = !RAW_BACKDROP && *PBLURVIBRANCY != 0.0F;
                WP<CShader> downShader;
                for (int64_t i = 1; i <= BLUR_PASSES; ++i) {
                    const auto srcFB         = (i == 1) ? currentRenderToFB : levelFB(i - 1);
                    const bool applyVibrancy = useVibrancy && (i == BLUR_PASSES);
                    if (applyVibrancy)
                        downShader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR1, SH_FEAT_VIBRANCY));
                    else if (!downShader)
                        downShader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR1));
                    runMipPass(downShader, SH_FRAG_BLUR1, srcFB, levelFB(i), damageAtRadius(downRad[i]), 1.0F, applyVibrancy);
                }

                if (BLUR_PASSES == 1 && (singlePassHalfUp || fusedFinishInUp)) {
                    const auto dstFB    = (fusedFinishInUp || writeToOwnHalf) ? targetSlotFB : halfUpFB();
                    auto       upShader = fusedFinishInUp ? bindFusedFinishUpShader() : m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR2));
                    auto       lvl1     = levelFB(1);
                    runMipPass(upShader, SH_FRAG_BLUR2, lvl1, dstFB, damageAtRadius(upRad[1]));
                    lvl1->invalidate({GL_COLOR_ATTACHMENT0});
                    if (fusedFinishInUp)
                        dstFB->setImageDescription(Render::renderer()->workBufferImageDescription(ctx));
                    currentRenderToFB = dstFB;
                } else {
                    if (BLUR_PASSES - 1 >= minUpPass) {
                        WP<CShader> upShader;
                        for (int64_t i = BLUR_PASSES - 1; i >= minUpPass; --i) {
                            const bool    finalFused   = fusedFinishInUp && (i == minUpPass);
                            const bool    finalOwnHalf = !finalFused && writeToOwnHalf && (i == minUpPass);
                            const CRegion passDamage   = damageAtRadius(upRad[i]);
                            auto          srcUpFB      = levelFB(i + 1);
                            if (finalFused) {
                                auto fusedShader = bindFusedFinishUpShader();
                                runMipPass(fusedShader, SH_FRAG_BLUR2, srcUpFB, targetSlotFB, passDamage);
                                targetSlotFB->setImageDescription(Render::renderer()->workBufferImageDescription(ctx));
                                currentRenderToFB = targetSlotFB;
                            } else if (finalOwnHalf) {
                                if (!upShader)
                                    upShader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR2));
                                runMipPass(upShader, SH_FRAG_BLUR2, srcUpFB, targetSlotFB, passDamage);
                                currentRenderToFB = targetSlotFB;
                            } else {
                                if (!upShader)
                                    upShader = m_impl.useShader(m_impl.getShaderVariant(SH_FRAG_BLUR2));
                                if (i == 0) {
                                    auto fullUpFB = dynamicPointerCast<CGLFramebuffer>(Render::renderer()->getWorkBuffer(ctx));
                                    if (!fullUpFB)
                                        return nullptr;
                                    runMipPass(upShader, SH_FRAG_BLUR2, srcUpFB, fullUpFB, passDamage);
                                    currentRenderToFB = fullUpFB;
                                } else {
                                    runMipPass(upShader, SH_FRAG_BLUR2, srcUpFB, levelFB(i), passDamage);
                                }
                            }
                            if (i + 1 >= 2 && srcUpFB && srcUpFB->isAllocated())
                                srcUpFB->invalidate({GL_COLOR_ATTACHMENT0});
                        }
                        if (fusedFinishInUp || writeToOwnHalf) {
                            if (auto lvl1 = levelFB(1); lvl1 && lvl1->isAllocated())
                                lvl1->invalidate({GL_COLOR_ATTACHMENT0});
                        }
                    }

                    if (halfResFinish && !fusedFinishInUp && !writeToOwnHalf)
                        currentRenderToFB = levelFB(1);
                }
            }

            if (needScratch) {
                scratch.markLevels1Write(m_providerId, false);
                if (BLUR_PASSES == 1 && needHalfUp)
                    scratch.markHalfUpWrite(m_providerId, false);
            }

            if (canUseCache && cache && slotIndex < cache->slots.size() && cacheKey != 0 && (!cacheFinished || fusedFinishInUp)) {
                recordSlotRegion(cache->slots[slotIndex].meta, cache->baseShift, cacheKey, kawaseTargetDamage, MONITORBOX);
            } else if (!canUseCache && cache && PARAMS.ownsHalfCache && slotIndex < cache->slots.size()) {
                evictSlotRegion(cache->slots[slotIndex].meta, workingDamage.copy().expand(2.F).intersect(MONITORBOX), 0);
            }
        }
    } else {
        currentRenderToFB = cacheLookup.cacheFB;
    }

    if (liquidDirectFinish && PARAMS.requiresRawSharpInput) {
        auto         sharpFB = dynamicPointerCast<CGLFramebuffer>(Render::renderer()->getWorkBuffer(ctx));
        const GLuint srcId   = (source && source->isAllocated()) ? source->getFBID() : 0;
        const GLuint dstId   = (sharpFB && sharpFB->isAllocated()) ? sharpFB->getFBID() : 0;
        if (srcId != 0 && dstId != 0 && dstId != srcId && sharpFB->m_size == source->m_size) {
            const CRegion sharpRegion = paddedSampleRegion(outputDamage, PARAMS.samplePad, MONITORBOX);
            m_impl.disableScissor();
            m_impl.bindFramebuffer(GL_READ_FRAMEBUFFER, srcId);
            m_impl.bindFramebuffer(GL_DRAW_FRAMEBUFFER, dstId);
            sharpRegion.forEachRect([](const auto& r) {
                if (r.x2 > r.x1 && r.y2 > r.y1)
                    glBlitFramebuffer(r.x1, r.y1, r.x2, r.y2, r.x1, r.y1, r.x2, r.y2, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            });
            m_impl.bindFramebuffer(GL_FRAMEBUFFER, srcId);
            if (const auto sharpTex = sharpFB->getTexture()) {
                m_impl.setActiveTexture(GL_TEXTURE0);
                configureMipTexture(sharpTex);
            }
            *context.sharpBGOut = sharpFB;
        } else {
            sharpFB.reset();
            liquidDirectFinish = false;
            directFinish       = identityFinish;
            if (!directFinish && !halfResOutput && !POUTPUTFB) {
                POUTPUTFB = dynamicPointerCast<CGLFramebuffer>(Render::renderer()->getWorkBuffer(ctx));
                if (!POUTPUTFB)
                    return nullptr;
            }
        }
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

    if (!POUTPUTFB || POUTPUTFB == source)
        return nullptr;

    return runFinishPass(ctx, PARAMS, materialContext, source, currentRenderToFB, PPREPAREDFB, POUTPUTFB, outputDamage, kawaseTargetDamage, MONITORBOX, glMatrix, halfResOutput,
                         cacheFinished, cache, slotIndex, cacheKey);
}
