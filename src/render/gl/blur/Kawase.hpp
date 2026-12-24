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

    class CDualKawaseBlurProvider : public IGLBlurProvider {
      public:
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
        struct SKawaseCacheEntry {
            uint64_t belowHash = 0;
            CRegion  validRegion;
        };

        struct SMonitorBlurCache {
            PHLMONITORREF                         monitor;
            Vector2D                              monitorSize;
            DRMFormat                             format           = DRM_FORMAT_INVALID;
            int                                   baseShift        = 0;
            SP<CGLFramebuffer>                    halfFinish;
            uint64_t                              paramsHash       = 0;
            uint64_t                              cachedScratchGen = 0;
            std::vector<SKawaseCacheEntry>        entries;
            std::chrono::steady_clock::time_point lastUsed         = {};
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
            bool               hit = false;
        };

        SBlurParams              resolveBlurParams(const CRenderContext& ctx, float strength) const;
        SMonitorBlurCache*       findCache(const PHLMONITOR& pMonitor);
        const SMonitorBlurCache* findCache(const PHLMONITOR& pMonitor) const;
        SMonitorBlurCache*       acquireCache(CRenderContext& ctx, DRMFormat format, int baseShift, bool needHalfFinish);
        SKawaseCacheLookup       lookupBlurCache(CRenderContext& ctx, const SBlurParams& params, DRMFormat pyramidFormat, const CBox& monitorBox, const CRegion& outputDamage,
                                                 SMonitorBlurCache* cache, Monitor::SBlurScratchPyramid& scratch, bool canUseCache) const;
        SP<CGLFramebuffer>       runPreparePass(CRenderContext& ctx, const SBlurParams& params, const SP<CGLFramebuffer>& source, const CRegion& workingDamage,
                                                const Mat3x3& glMatrix);
        SP<CGLFramebuffer>       runFinishPass(CRenderContext& ctx, const SBlurParams& params, const SBlurMaterialContext& materialContext,
                                               const SP<CGLFramebuffer>& currentRenderToFB, const SP<CGLFramebuffer>& preparedFB, const SP<CGLFramebuffer>& outputFB,
                                               const CRegion& outputDamage, const CRegion& kawaseTargetDamage, const CBox& monitorBox, const Mat3x3& glMatrix,
                                               bool halfResOutput, bool cacheFinished, SMonitorBlurCache* cache);
        float                    kawaseRadius(const CRenderContext& ctx) const;
        float                    damageRadius() const;
        float                    damageRadius(const CRenderContext& ctx) const;
        uint64_t                       computeCacheParamsHash(const CRenderContext& ctx, const SBlurParams& params) const;

        CHyprOpenGLImpl&               m_impl;
        UP<IGLBlurMaterial>            m_material;
        const uint64_t                 m_providerId;
        std::vector<SMonitorBlurCache> m_caches;
    };

    float dualKawaseDamageRadius(int64_t size, int64_t passes);
    int   blurPyramidBaseShift(int monW, int monH);
}
