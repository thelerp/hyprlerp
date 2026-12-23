#pragma once

#include "Material.hpp"
#include "Provider.hpp"
#include "../../gl/GLFramebuffer.hpp"
#include <array>
#include <vector>

namespace Render::GL {
    class CHyprOpenGLImpl;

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

        struct SMonitorBlurPyramid {
            PHLMONITORREF                         monitor;
            Vector2D                              monitorSize;
            DRMFormat                             format    = DRM_FORMAT_INVALID;
            int                                   baseShift = 0;
            std::array<SP<CGLFramebuffer>, 9>     levels;
            SP<CGLFramebuffer>                    halfUp;
            SP<CGLFramebuffer>                    halfFinish;
            uint64_t                              paramsHash = 0;
            std::vector<SKawaseCacheEntry>        entries;
            std::chrono::steady_clock::time_point lastUsed = {};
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
            bool     singlePassHalfUp      = false;
            bool     cacheableMaterial     = false;
        };

        SBlurParams                      resolveBlurParams(const CRenderContext& ctx, float strength) const;
        SMonitorBlurPyramid*             findPyramid(const PHLMONITOR& pMonitor);
        const SMonitorBlurPyramid*       findPyramid(const PHLMONITOR& pMonitor) const;
        SMonitorBlurPyramid*             acquirePyramid(CRenderContext& ctx, DRMFormat format, int64_t maxLevel, bool needHalfUp, bool needHalfFinish);
        float                            kawaseRadius(const CRenderContext& ctx) const;
        float                            damageRadius() const;
        float                            damageRadius(const CRenderContext& ctx) const;
        uint64_t                         computeCacheParamsHash(const CRenderContext& ctx, const SBlurParams& params) const;

        CHyprOpenGLImpl&                 m_impl;
        UP<IGLBlurMaterial>              m_material;
        std::vector<SMonitorBlurPyramid> m_pyramids;
    };

    float dualKawaseDamageRadius(int64_t size, int64_t passes);
}
