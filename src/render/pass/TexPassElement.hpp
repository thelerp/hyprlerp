#pragma once
#include "PassElement.hpp"
#include "../WindowRenderPresentation.hpp"
#include "../blur/Provider.hpp"
#include "../../helpers/math/CornerRadii.hpp"
#include <optional>

class CWLSurfaceResource;
namespace Render {
    class ITexture;
    struct SLiquidMaskCache;
}
class CSyncTimeline;

enum eDiscardMode : uint8_t {
    DISCARD_OPAQUE = 1,
    DISCARD_ALPHA  = 1 << 1
};

enum eWrapMode : uint8_t {
    WRAP_CLAMP_TO_EDGE,
    WRAP_REPEAT,
};

struct SMotionBlurData {
    bool     enabled         = false;
    CBox     previous        = {};
    CBox     current         = {};
    CBox     source          = {};
    Vector2D sourceTexOrigin = {};
    Vector2D sourceTexSize;
    int      samples = 1;

    CBox     extents() const;
};

class CTexPassElement : public IPassElement {
  public:
    struct SRenderData {
        SP<Render::ITexture>              tex;
        CBox                              box;
        float                             a        = 1.F;
        float                             blurA    = 1.F;
        float                             overallA = 1.F;
        CRegion                           damage;
        bool                              useProvidedDamage = false;
        Math::SCornerRadii                round;
        float                             roundingPower = 2.0f;
        std::optional<CBox>               roundingBox;
        CBox                              clipBox;
        bool                              blur           = false;
        bool                              forceBlurBlend = false;
        std::optional<CBox>               blurPatternBox;
        std::optional<float>              ignoreAlpha;
        std::optional<bool>               blockBlurOptimization;
        std::optional<bool>               liveBlurOverride;
        bool                              cmBackToSRGB = false;

        bool                              discardActive = false;
        bool                              allowCustomUV = false;
        SP<CWLSurfaceResource>            surface       = nullptr;

        uint8_t                           wrapX = WRAP_CLAMP_TO_EDGE;
        uint8_t                           wrapY = WRAP_CLAMP_TO_EDGE;

        uint8_t                           discardMode    = DISCARD_OPAQUE;
        float                             discardOpacity = 0.f;

        CRegion                           clipRegion;
        PHLLSREF                          currentLS;
        PHLWINDOWREF                      blurOwner;

        SP<Render::ITexture>              blurredBG;
        SP<Render::ITexture>              liquidSharpBG;
        SP<Render::ITexture>              blurAlphaMatte;
        SMotionBlurData                   motionBlur;
        bool                              blurShapeInvalid = false;
        bool                              liquid           = false;
        float                             blurMask         = 0.F;
        float                             blurStrength     = 1.F;
        std::optional<Render::eBlurType>  blurVariant;
        SP<Render::SLiquidMaskCache>      liquidMaskCache;
        float                             liquidIgnoreAlpha    = 0.06F;
        uint64_t                          liquidCommitRev      = 0;
        bool                              liquidDirect         = false;
        float                             liquidDirectStrength = 1.F;
        std::optional<Render::SBlurShape> liquidDirectShape;
        bool                              useBlurShapes = false;
        std::vector<Render::SBlurShape>   blurShapes;
        std::vector<Render::SBlurShape>   blurShapesRender;
        Vector2D                          blurShapeBlend       = {};
        Vector2D                          blurShapeBlendRender = {};
        Render::SWindowRenderPresentation workspacePresentation;
    };

    CTexPassElement(const SRenderData& data);
    CTexPassElement(SRenderData&& data);
    virtual ~CTexPassElement() = default;

    virtual bool                needsLiveBlur(Render::CRenderContext& ctx);
    virtual bool                needsPrecomputeBlur(Render::CRenderContext& ctx);
    virtual std::optional<CBox> boundingBox(Render::CRenderContext& ctx);
    virtual CRegion             opaqueRegion(Render::CRenderContext& ctx);
    virtual void                discard(Render::CRenderContext& ctx);

    bool                        usesLiveBlur(Render::CRenderContext& ctx);

    virtual const char*         passName() {
        return "CTexPassElement";
    }

    virtual ePassElementType type() {
        return EK_TEXTURE;
    };

    SRenderData m_data;
};
