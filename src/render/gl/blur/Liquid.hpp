#pragma once

#include "Kawase.hpp"

#include "../../../helpers/signal/Signal.hpp"
#include "../../../output/MonitorTypes.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace Render::GL {
    constexpr int      LIQUID_SDF_PADDING                 = 6;
    constexpr int      LIQUID_SDF_MAX_TEXELS              = 4096;
    constexpr float    LIQUID_SDF_AUTO_TARGET_DIM         = 640.F;
    constexpr uint32_t LIQUID_SCRATCH_IDLE_RELEASE_FRAMES = 300;

    struct SLiquidSdfGeometry {
        Vector2D maskSize;
        CBox     sdfRect;
        float    texelPx = 1.F;
    };

    enum class eLiquidStyle : uint8_t {
        REGULAR = 0, // Spotlight, Applications, popovers, sidebars (Dark/Light adaptive, heavy creamy blur)
        CLEAR   = 1, // Dock, tooltips, media overlays (mode-invariant crystal adaptive, vivid edge lensing)
        CONTROL = 2, // Control Center tiles (mode-invariant dark smoked, medium velvety blur)
    };

    eLiquidStyle       liquidStyleForVariant(std::optional<eBlurType> variant) noexcept;
    float              liquidStyleBlurRadius(float baseBlur, eLiquidStyle style) noexcept;

    SLiquidSdfGeometry computeLiquidSdfGeometry(const CBox& box, float minStep = 0.F);
    Vector2D           liquidScratchAllocSize(const Vector2D& currentSize, const Vector2D& neededSize);
    int                liquidJfaInitialStep(float maxDistance, float texelPx);
    float              liquidMaxDistance(float bezelWidth);
    float              liquidSizeScale(const CBox& box, float pxScale = 1.F);
    float              liquidMonitorScale(const Vector2D& monitorSize, float scale);
    float              liquidDispersionScale(const Vector2D& monitorSize);
    float              liquidPixelScale(float scale);
    Vector2D           liquidLightDirection(const CBox& sdfRect, const Vector2D& pointerPx, bool hasPointer, float pxScale = 1.F);
    int64_t            liquidBlurPasses(float blurRadius);
    float              liquidBlurSize(float blurRadius, int64_t passes, float strength = 1.F);
    int64_t            liquidBlurSizeForDamage(float blurRadius);
    float              liquidSampleRadius(float strength, float thickness, float dispersion);
    float              liquidDamageRadius(float blurRadius, float strength, float thickness, float dispersion);
    uint64_t           liquidMaskBuildCount();
    bool               shouldReleaseLiquidScratch(uint32_t idleFrames, bool liquidEnabled);
    void               releaseLiquidScratchFBs(CHyprOpenGLImpl& impl);
    void               tickLiquidScratchIdle(CHyprOpenGLImpl& impl);
    int                uploadBlurShapes(WP<CShader> shader, std::span<const SBlurShape> shapes, CBox* outBounds = nullptr, Vector2D shapeBlend = {});

    bool buildLiquidSdfMask(CHyprOpenGLImpl& impl, SLiquidMaskCache& cache, SP<ITexture> surfaceTex, const CBox& box, float maxDistance, float alphaThreshold, float coverageAlpha,
                            uint64_t commitRev, const std::array<float, 4>& liquidKey = {0.F, 0.F, 0.F, 0.F}, float minStep = 0.F, const CBox& surfaceBox = {},
                            const CRegion* visibleRegion = nullptr);

    void pruneLiquidRecentBoxes(PHLMONITOR monitor, const CRegion& frameDamage);
    void bindLiquidFinish(CHyprOpenGLImpl& impl, CRenderContext& ctx, WP<CShader> shader, const SBlurMaterialContext& context, int sdfTexUnit);

    class CLiquidBlurMaterial final : public IGLBlurMaterial {
      public:
        explicit CLiquidBlurMaterial(CHyprOpenGLImpl& impl, eLiquidStyle style = eLiquidStyle::REGULAR);
        ~CLiquidBlurMaterial() override;

        eBlurType                 type() const noexcept override;
        SBlurMaterialRequirements requirements() const noexcept override;
        int64_t                   blurPasses(int64_t passes) const override;
        int64_t                   blurPasses(const CRenderContext& ctx, int64_t passes) const override;
        float                     blurSize(int64_t size, float strength) const override;
        float                     blurSize(const CRenderContext& ctx, int64_t size, float strength) const override;
        int64_t                   blurSizeForDamage(int64_t size) const override;
        int64_t                   blurSizeForDamage(const CRenderContext& ctx, int64_t size) const override;
        float                     sampleRadius() const override;
        float                     sampleRadius(const CRenderContext& ctx) const override;
        void                      prepare(CRenderContext& ctx, const SBlurMaterialContext& context) override;
        void                      bindFinish(CRenderContext& ctx, WP<CShader> shader, const SBlurMaterialContext& context) const override;
        void                      bindFinishToUnit(CRenderContext& ctx, WP<CShader> shader, const SBlurMaterialContext& context, int sdfTexUnit) const;

      private:
        struct SRecentLiquidBox {
            PHLMONITORREF monitor;
            CBox          boxPx;
            float         rimInsetPx = 0.F;
        };

        void                                  recordRecentBox(const PHLMONITORREF& mon, const CBox& boxPx, float rimInsetPx = 0.F) const;
        void                                  pruneRecentBoxesFor(const PHLMONITOR& mon, const CRegion& frameDamage);

        CHyprOpenGLImpl&                      m_impl;
        eLiquidStyle                          m_style = eLiquidStyle::REGULAR;
        mutable std::vector<SRecentLiquidBox> m_recentBoxes;
        Vector2D                                            m_lastPointerDamagePos;
        bool                                                m_hasLastPointerDamage = false;
        struct {
            CHyprSignalListener mouseMove;
        } m_listeners;

        friend void pruneLiquidRecentBoxes(PHLMONITOR monitor, const CRegion& frameDamage);
        friend void bindLiquidFinish(CHyprOpenGLImpl& impl, CRenderContext& ctx, WP<CShader> shader, const SBlurMaterialContext& context, int sdfTexUnit);
    };

    class CLiquidBlurProvider final : public CDualKawaseBlurProvider {
      public:
        explicit CLiquidBlurProvider(CHyprOpenGLImpl& impl, eLiquidStyle style = eLiquidStyle::REGULAR);
    };
}
