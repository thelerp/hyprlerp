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

      protected:
        SP<CGLFramebuffer> blurGL(CRenderContext& ctx, SP<CGLFramebuffer> source, float strength, const CRegion& originalDamage, const SBlurContext& context) override;

      private:
        struct SKawaseCacheEntry {
            uint64_t belowHash = 0;
            CRegion  validRegion;
        };

        struct SMonitorBlurPyramid {
            PHLMONITORREF                     monitor;
            Vector2D                          monitorSize;
            DRMFormat                         format = DRM_FORMAT_INVALID;
            std::array<SP<CGLFramebuffer>, 9> levels;
            SP<CGLFramebuffer>                halfUp;
            uint64_t                          paramsHash = 0;
            std::vector<SKawaseCacheEntry>    entries;
        };

        SMonitorBlurPyramid* acquirePyramid(CRenderContext& ctx, DRMFormat format, int64_t maxLevel, bool needHalfUp);
        float                damageRadius() const;
        float                damageRadius(const CRenderContext& ctx) const;

        CHyprOpenGLImpl&                 m_impl;
        UP<IGLBlurMaterial>              m_material;
        std::vector<SMonitorBlurPyramid> m_pyramids;
    };

    float dualKawaseDamageRadius(int64_t size, int64_t passes);
}
