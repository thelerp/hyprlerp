#pragma once

#include "../../ShaderLoader.hpp"
#include "../../blur/Provider.hpp"

class CShader;

namespace Render::GL {
    class CHyprOpenGLImpl;

    struct SBlurMaterialRequirements {
        ePreparedFragmentShader finishFragment = SH_FRAG_BLURFINISH;
        bool                    preparedInput  = false;
        bool                    rawSharpInput  = false;
        bool                    liveBlur       = false;
        bool                    rawBackdrop    = false;
    };

    struct SBlurMaterialContext {
        const SBlurContext& blurContext;
        const CRegion&      outputDamage;
        float               strength = 1.F;
    };

    SP<ITexture> materialTexture(const SP<IFramebuffer>& framebuffer);

    class IGLBlurMaterial {
      public:
        virtual ~IGLBlurMaterial() = default;

        virtual eBlurType                 type() const noexcept         = 0;
        virtual SBlurMaterialRequirements requirements() const noexcept = 0;
        virtual bool                      isAnimated(CRenderContext& ctx) const noexcept;
        virtual int64_t                   blurPasses(int64_t passes) const;
        virtual int64_t                   blurPasses(const CRenderContext& ctx, int64_t passes) const;
        virtual float                     blurSize(int64_t size, float strength) const;
        virtual float                     blurSize(const CRenderContext& ctx, int64_t size, float strength) const;
        virtual int64_t                   blurSizeForDamage(int64_t size) const;
        virtual int64_t                   blurSizeForDamage(const CRenderContext& ctx, int64_t size) const;
        virtual float                     sampleRadius() const;
        virtual float                     sampleRadius(const CRenderContext& ctx) const;
        void                              prepareForFrame(CRenderContext& ctx, const SBlurMaterialContext& context);
        virtual void                      prepare(CRenderContext& ctx, const SBlurMaterialContext& context);
        virtual void                      bindFinish(CRenderContext& ctx, WP<CShader> shader, const SBlurMaterialContext& context) const;

      protected:
        IGLBlurMaterial() = default;
    };

    class CDefaultBlurMaterial final : public IGLBlurMaterial {
      public:
        eBlurType                 type() const noexcept override;
        SBlurMaterialRequirements requirements() const noexcept override;
        int64_t                   blurSizeForDamage(int64_t size) const override;
    };
}
