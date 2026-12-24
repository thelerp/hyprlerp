#include "Factory.hpp"

#include "Acrylic.hpp"
#include "Aurora.hpp"
#include "Drops.hpp"
#include "FluidJar.hpp"
#include "Glass.hpp"
#include "Haze.hpp"
#include "HeatShimmer.hpp"
#include "Kawase.hpp"
#include "Liquid.hpp"
#include "Prism.hpp"
#include "Ripple.hpp"
#include "Water.hpp"
#include "../../ShaderLoader.hpp"
#include "../../../debug/log/Logger.hpp"

using namespace Render;
using namespace Render::GL;

UP<IGLBlurProvider> Render::GL::createBlurProvider(eBlurType type, CHyprOpenGLImpl& impl) {
    switch (type) {
        case eBlurType::BLUR_DUAL_KAWASE: return makeUnique<CDualKawaseBlurProvider>(impl);
        case eBlurType::BLUR_FROST: return makeUnique<CGlassBlurProvider>(impl, type, SH_FRAG_FROSTFINISH);
        case eBlurType::BLUR_RIPPLE: return makeUnique<CRippleBlurProvider>(impl);
        case eBlurType::BLUR_DROPS: return makeUnique<CDropsBlurProvider>(impl);
        case eBlurType::BLUR_WATER: return makeUnique<CWaterBlurProvider>(impl);
        case eBlurType::BLUR_FLUID_JAR: return makeUnique<CFluidJarBlurProvider>(impl);
        case eBlurType::BLUR_PRISM: return makeUnique<CPrismBlurProvider>(impl);
        case eBlurType::BLUR_HEAT_SHIMMER: return makeUnique<CHeatShimmerBlurProvider>(impl);
        case eBlurType::BLUR_ACRYLIC: return makeUnique<CAcrylicBlurProvider>(impl);
        case eBlurType::BLUR_AURORA: return makeUnique<CAuroraBlurProvider>(impl);
        case eBlurType::BLUR_HAZE: return makeUnique<CHazeBlurProvider>(impl);
        case eBlurType::BLUR_LIQUID: return makeUnique<CLiquidBlurProvider>(impl, eLiquidStyle::REGULAR);
        case eBlurType::BLUR_LIQUID_CLEAR: return makeUnique<CLiquidBlurProvider>(impl, eLiquidStyle::CLEAR);
        case eBlurType::BLUR_LIQUID_CONTROL: return makeUnique<CLiquidBlurProvider>(impl, eLiquidStyle::CONTROL);
        case eBlurType::BLUR_TYPE_COUNT: break;
    }

    LOG(Log::ERR, "Unknown blur provider {}, falling back to dual Kawase", sc<uint8_t>(type));
    return makeUnique<CDualKawaseBlurProvider>(impl);
}
