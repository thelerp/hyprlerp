#pragma once

#include "../../desktop/DesktopTypes.hpp"
#include "../../helpers/math/Math.hpp"
#include "../../helpers/math/CornerRadii.hpp"
#include "../Framebuffer.hpp"
#include "../WindowRenderPresentation.hpp"

#include <array>
#include <chrono>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace Render {
    class CRenderContext;
    struct SBlurShape {
        CBox               box;
        Math::SCornerRadii radius;
        float              roundingPower = 2.F;
        float              alpha         = 1.F;

        bool               operator==(const SBlurShape& o) const {
            return box == o.box && radius == o.radius && roundingPower == o.roundingPower && alpha == o.alpha;
        }
    };

    inline constexpr size_t MAX_BLUR_SHAPES = 24;

    enum class eBlurType : uint8_t {
        BLUR_DUAL_KAWASE    = 0,
        BLUR_FROST          = 1,
        BLUR_RIPPLE         = 2,
        BLUR_DROPS          = 3,
        BLUR_WATER          = 4,
        BLUR_FLUID_JAR      = 5,
        BLUR_PRISM          = 6,
        BLUR_HEAT_SHIMMER   = 7,
        BLUR_ACRYLIC        = 8,
        BLUR_AURORA         = 9,
        BLUR_HAZE           = 10,
        BLUR_LIQUID         = 11,
        BLUR_LIQUID_CLEAR   = 12,
        BLUR_LIQUID_CONTROL = 13,
        BLUR_TYPE_COUNT     = 14,
    };

    [[nodiscard]] constexpr bool isLiquidBlur(eBlurType type) noexcept {
        return type == eBlurType::BLUR_LIQUID || type == eBlurType::BLUR_LIQUID_CLEAR || type == eBlurType::BLUR_LIQUID_CONTROL;
    }

    [[nodiscard]] constexpr bool isLiquidBlur(std::optional<eBlurType> type) noexcept {
        return type.has_value() && isLiquidBlur(*type);
    }

    enum class eBlurMode : uint8_t {
        BLUR_MODE_NORMAL     = 0,
        BLUR_MODE_MASK       = 1,
        BLUR_MODE_LIQUID_KEY = 2,
        BLUR_MODE_SHAPES     = 3,
    };

    inline std::optional<eBlurType> parseBlurVariant(std::string_view name) {
        static constexpr std::array<std::pair<std::string_view, eBlurType>, 16> TABLE{{
            {"kawase", eBlurType::BLUR_DUAL_KAWASE},
            {"dual_kawase", eBlurType::BLUR_DUAL_KAWASE},
            {"frost", eBlurType::BLUR_FROST},
            {"ripple", eBlurType::BLUR_RIPPLE},
            {"drops", eBlurType::BLUR_DROPS},
            {"water", eBlurType::BLUR_WATER},
            {"fluid_jar", eBlurType::BLUR_FLUID_JAR},
            {"prism", eBlurType::BLUR_PRISM},
            {"heat_shimmer", eBlurType::BLUR_HEAT_SHIMMER},
            {"acrylic", eBlurType::BLUR_ACRYLIC},
            {"aurora", eBlurType::BLUR_AURORA},
            {"haze", eBlurType::BLUR_HAZE},
            {"liquid", eBlurType::BLUR_LIQUID},
            {"liquid_regular", eBlurType::BLUR_LIQUID},
            {"liquid_clear", eBlurType::BLUR_LIQUID_CLEAR},
            {"liquid_control", eBlurType::BLUR_LIQUID_CONTROL},
        }};
        for (const auto& [key, type] : TABLE) {
            if (key == name)
                return type;
        }
        return std::nullopt;
    }

    struct SLiquidMaskCache {
        SP<IFramebuffer>     finalFB;
        CBox                 renderBox;
        CBox                 sdfRect;
        std::array<float, 4> liquidKey      = {0.F, 0.F, 0.F, 0.F};
        float                maxDistance    = 0.F;
        float                alphaThreshold = 0.06F;
        float                coverageAlpha  = 1.F;
        float                sdfStep        = 0.F;
        uint64_t             commitRevision = 0;
        int                  lastMaskW      = 0;
        int                  lastMaskH      = 0;
        bool                 valid          = false;
        bool                 fullMaskValid  = false;
        CRegion              validRegion;
        CRegion              pendingDamage;
        Vector2D             pendingSurfaceSize;
        bool                 fullDamage = true;
    };

    struct SBlurContext {
        std::optional<CBox>               patternBox;
        PHLWINDOWREF                      owner;
        std::optional<SBlurShape>         shape;
        std::span<const SBlurShape>       blurShapes;
        Vector2D                          blurShapeBlend = {};
        Render::SWindowRenderPresentation workspacePresentation;
        std::optional<eBlurType>          blurVariant;
        bool                              liquid = false;
        SP<SLiquidMaskCache>              liquidMaskCache;
        SP<ITexture>                      liquidSurfaceTex;
        CBox                              liquidBox;
        CBox                              liquidSurfaceBox;
        const CRegion*                    liquidVisibleRegion = nullptr;
        float                             liquidIgnoreAlpha   = 0.06F;
        uint64_t                          liquidCommitRev     = 0;
        bool                              skipFinish          = false;
        bool*                             skippedFinishOut    = nullptr;
        SP<IFramebuffer>*                 sharpBGOut          = nullptr;
    };

    // "Jaki kurwa provident????"
    class IBlurProvider {
      public:
        virtual ~IBlurProvider() = default;

        virtual eBlurType type() const noexcept                          = 0;
        virtual bool      isAnimated(CRenderContext& ctx) const noexcept = 0;
        virtual bool      requiresLiveBlur() const noexcept              = 0;

        virtual void      expandDamage(CRegion& damage, float multiplier = 1.F) const = 0;
        virtual void      expandDamage(const CRenderContext& ctx, CRegion& damage, float multiplier = 1.F) const {
            expandDamage(damage, multiplier);
        }
        virtual bool hasCachedBackdrop(const CRenderContext& /*ctx*/, uint64_t /*backdropHash*/, float /*strength*/, const CRegion& /*region*/) const {
            return false;
        }
        virtual bool trimIdle(const PHLMONITOR& /*monitor*/, std::chrono::steady_clock::time_point /*now*/, std::chrono::seconds /*maxIdle*/, bool /*aggressive*/) {
            return false;
        }
        virtual SP<IFramebuffer> blur(CRenderContext& ctx, SP<IFramebuffer> source, float strength, const CRegion& originalDamage, const SBlurContext& context = {}) = 0;

      protected:
        IBlurProvider() = default;
    };
};
