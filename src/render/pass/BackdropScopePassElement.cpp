#include "BackdropScopePassElement.hpp"
#include "../Renderer.hpp"

void CBackdropScopePlanner::begin(SP<SBackdropScope> scope) {
    RASSERT(scope, "Cannot plan a null backdrop scope");
    scope->required               = false;
    scope->damage.clear();
    scope->blurVariantMask        = 0;
    scope->usesDefaultBlurVariant = false;
    m_scopes.emplace_back(std::move(scope));
}

void CBackdropScopePlanner::addLiveBlur(const CRegion& damage, std::optional<Render::eBlurType> variant) {
    addLiveBlur(damage, variant.has_value() ? (1U << sc<uint32_t>(*variant)) : 0U, !variant.has_value());
}

void CBackdropScopePlanner::addLiveBlur(const CRegion& damage, uint32_t variantMask, bool usesDefaultVariant) {
    if (m_scopes.empty())
        return;

    auto& top = m_scopes.back();
    top->required = true;
    top->damage.add(damage);
    top->blurVariantMask |= variantMask;
    top->usesDefaultBlurVariant = top->usesDefaultBlurVariant || usesDefaultVariant;
}

void CBackdropScopePlanner::end(SP<SBackdropScope> scope, const CBox& bounds) {
    RASSERT(!m_scopes.empty() && m_scopes.back() == scope, "Unbalanced backdrop scope markers");
    if (scope->required)
        scope->damage.intersect(bounds);
    m_scopes.pop_back();
}

bool CBackdropScopePlanner::empty() const {
    return m_scopes.empty();
}

CBackdropScopePassElement::CBackdropScopePassElement(eAction action, SP<SBackdropScope> scope) : m_action(action), m_scope(std::move(scope)) {
    ;
}

std::vector<UP<IPassElement>> CBackdropScopePassElement::draw(Render::CRenderContext& ctx) {
    if (!m_scope->required)
        return {};

    if (m_action == eAction::BEGIN)
        Render::renderer()->beginBackdropScope(ctx, m_scope);
    else
        Render::renderer()->endBackdropScope(ctx, m_scope);

    return {};
}

bool CBackdropScopePassElement::needsLiveBlur(Render::CRenderContext& ctx) {
    return false;
}

bool CBackdropScopePassElement::needsPrecomputeBlur(Render::CRenderContext& ctx) {
    return false;
}

bool CBackdropScopePassElement::undiscardable(Render::CRenderContext& ctx) {
    return true;
}

const char* CBackdropScopePassElement::passName() {
    return "CBackdropScopePassElement";
}

ePassElementType CBackdropScopePassElement::type() {
    return EK_BACKDROP_SCOPE;
}

CBackdropScopePassElement::eAction CBackdropScopePassElement::action() const {
    return m_action;
}

SP<SBackdropScope> CBackdropScopePassElement::scope() const {
    return m_scope;
}
