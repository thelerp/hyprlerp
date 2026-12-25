#pragma once

#include "Material.hpp"
#include "Provider.hpp"
#include "../../gl/GLFramebuffer.hpp"
#include <array>
#include <vector>

namespace Monitor {
    struct SBlurScratchPyramid;
}

namespace Render::GL {
    class CHyprOpenGLImpl;

    constexpr float KAWASE_LIQUID_OVERFILL_PX = 64.F;

    struct SKawaseCacheStats {
        uint64_t hits   = 0;
        uint64_t misses = 0;
    };

    SKawaseCacheStats kawaseCacheStats();

    struct SKawaseCacheEntry {
        uint64_t belowHash = 0;
        CRegion  validRegion;
    };

    struct SKawaseSlotMeta {
        std::vector<SKawaseCacheEntry> entries;
        uint64_t                       lastUsedSeq = 0;
    };

    // Slot-selection policy: reuse existing hash slot, else pack into a non-overlapping slot,
    // else grow up to maxSlots before falling back to LRU.
    size_t selectKawaseCacheSlot(const std::vector<SKawaseSlotMeta>& slots, uint64_t belowHash, const CRegion& paddedTarget, size_t maxSlots);

    class CDualKawaseBlurProvider : public IGLBlurProvider {
      public:
        static constexpr size_t MAX_CACHE_SLOTS = 4;

        explicit CDualKawaseBlurProvider(CHyprOpenGLImpl& impl);
        CDualKawaseBlurProvider(CHyprOpenGLImpl& impl, UP<IGLBlurMaterial> material);

        eBlurType type() const noexcept override;
        bool      isAnimated(CRenderContext& ctx) const noexcept override;
        bool      requiresLiveBlur() const noexcept override;
        void      expandDamage(CRegion& damage, float multiplier = 1.F) const override;
        void      expandDamage(const CRenderContext& ctx, CRegion& damage, float multiplier = 1.F) const override;
        bool      hasCachedBackdrop(const CRenderContext& ctx, uint64_t backdropHash, float strength, const CRegion& region) const override;
        bool      trimIdle(const PHLMONITOR& monitor, std::chrono::steady_clock::time_point now, std::chrono::seconds maxIdle, bool aggressive) override;

      protected:
        SP<CGLFramebuffer> blurGL(CRenderContext& ctx, SP<CGLFramebuffer> source, float strength, const CRegion& originalDamage, const SBlurContext& context) override;

      private:
        struct SCacheSlot {
            SP<CGLFramebuffer>                    fb;
            SKawaseSlotMeta                       meta;
            std::chrono::steady_clock::time_point lastUsed = {};
        };

        struct SMonitorBlurCache {
            PHLMONITORREF                         monitor;
            Vector2D                              monitorSize;
            DRMFormat                             format     = DRM_FORMAT_INVALID;
            int                                   baseShift  = 0;
            std::vector<SCacheSlot>               slots;
            uint64_t                              nextUseSeq = 1;
            std::chrono::steady_clock::time_point lastUsed   = {};
        };

        struct SBlurParams {
            Vector2D monSize;
            int      monW                  = 1;
            int      monH                  = 1;
            int      baseShift             = 0;
            int64_t  blurPasses            = 0;
            float    blurRadius            = 0.F;
            float    samplePad             = 0.F;
            bool     rawBackdrop           = false;
            bool     requiresPreparedInput = false;
            bool     requiresRawSharpInput = false;
            bool     skipCM                = true;
            bool     skipPrepare           = false;
            bool     fusedPrepareInFinish  = false;
            bool     fusedFinishInUp       = false;
            bool     identityFinish        = false;
            bool     cachesFinished        = false;
            bool     ownsHalfCache         = false;
            bool     singlePassHalfUp      = false;
            bool     cacheableMaterial     = false;
        };

        struct SKawaseCacheLookup {
            SP<CGLFramebuffer> cacheFB;
            CRegion            targetDamage;
            size_t             slotIndex = 0;
            uint64_t           cacheKey  = 0;
            bool               hit       = false;
        };

        SBlurParams              resolveBlurParams(const CRenderContext& ctx, float strength, bool allowAdaptive = true) const;
        SMonitorBlurCache*       findCache(const PHLMONITOR& pMonitor);
        const SMonitorBlurCache* findCache(const PHLMONITOR& pMonitor) const;
        SMonitorBlurCache*       acquireCache(CRenderContext& ctx, DRMFormat format, int baseShift, bool needHalfFinish);
        SP<CGLFramebuffer>       ensureSlotFB(SMonitorBlurCache& cache, size_t slotIndex, DRMFormat format);
        SKawaseCacheLookup       lookupBlurCache(CRenderContext& ctx, const SBlurParams& params, float strength, const CBox& monitorBox, const CRegion& outputDamage,
                                                 SMonitorBlurCache* cache, bool canUseCache) const;
        SP<CGLFramebuffer>       runPreparePass(CRenderContext& ctx, const SBlurParams& params, const SP<CGLFramebuffer>& source, const CRegion& workingDamage,
                                                const Mat3x3& glMatrix);
        SP<CGLFramebuffer>       runFinishPass(CRenderContext& ctx, const SBlurParams& params, const SBlurMaterialContext& materialContext,
                                               const SP<CGLFramebuffer>& source, const SP<CGLFramebuffer>& currentRenderToFB, const SP<CGLFramebuffer>& preparedFB,
                                               const SP<CGLFramebuffer>& outputFB, const CRegion& outputDamage, const CRegion& kawaseTargetDamage, const CBox& monitorBox,
                                               const Mat3x3& glMatrix, bool halfResOutput, bool cacheFinished, SMonitorBlurCache* cache, size_t slotIndex, uint64_t cacheKey);
        float                    kawaseRadius(const CRenderContext& ctx) const;
        float                    damageRadius() const;
        float                    damageRadius(const CRenderContext& ctx) const;
        uint64_t                 computeCacheParamsHash(const CRenderContext& ctx, const SBlurParams& params) const;
        uint64_t                 staticFallbackCacheKey(const CRenderContext& ctx, const SBlurParams& params, float strength, uint64_t backdropHash) const;

        CHyprOpenGLImpl&               m_impl;
        UP<IGLBlurMaterial>            m_material;
        const uint64_t                 m_providerId;
        std::vector<SMonitorBlurCache> m_caches;
    };

    float dualKawaseDamageRadius(int64_t size, int64_t passes);
    int   blurPyramidBaseShift(int monW, int monH);
    void  adjustAdaptiveMotionBlur(int64_t rawPasses, float rawRadius, bool adaptiveMotion, int64_t& outPasses, float& outRadius);
}
