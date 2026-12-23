#pragma once

#include "PassElement.hpp"
#include "../blur/Provider.hpp"
#include <cstdint>
#include <optional>

struct SBackdropScope {
    bool     required               = false;
    CRegion  damage;
    uint32_t blurVariantMask        = 0;
    bool     usesDefaultBlurVariant = false;

    void     addBlurVariant(std::optional<Render::eBlurType> variant) {
        if (variant.has_value())
            blurVariantMask |= (1U << sc<uint32_t>(*variant));
        else
            usesDefaultBlurVariant = true;
    }
};

class CBackdropScopePlanner {
  public:
    void begin(SP<SBackdropScope> scope);
    void addLiveBlur(const CRegion& damage, std::optional<Render::eBlurType> variant = std::nullopt);
    void addLiveBlur(const CRegion& damage, uint32_t variantMask, bool usesDefaultVariant);
    void end(SP<SBackdropScope> scope, const CBox& bounds);
    bool empty() const;

  private:
    std::vector<SP<SBackdropScope>> m_scopes;
};

class CBackdropScopePassElement : public IPassElement {
  public:
    enum class eAction : uint8_t {
        BEGIN = 0,
        END,
    };

    CBackdropScopePassElement(eAction action, SP<SBackdropScope> scope);
    virtual ~CBackdropScopePassElement() = default;

    virtual std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx);
    virtual bool                          needsLiveBlur(Render::CRenderContext& ctx);
    virtual bool                          needsPrecomputeBlur(Render::CRenderContext& ctx);
    virtual bool                          undiscardable(Render::CRenderContext& ctx);

    virtual const char*                   passName();
    virtual ePassElementType              type();

    eAction                               action() const;
    SP<SBackdropScope>                    scope() const;

  private:
    eAction            m_action = eAction::BEGIN;
    SP<SBackdropScope> m_scope;
};
