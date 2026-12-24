#pragma once

#include "../../defines.hpp"
#include "PassElement.hpp"

class CGradientValueData;

namespace Render {
    class ITexture;
    struct SRenderModifData;

    class CRenderPass {
      public:
        bool    empty() const;
        bool    single() const;
        bool    needsLiveBlur(CRenderContext& ctx);
        bool    needsPrecomputeBlur(CRenderContext& ctx);
        CRegion combinedOpaqueRegion(CRenderContext& ctx) const;

        void    add(UP<IPassElement>&& elem);
        void    clear();
        void    removeAllOfType(const std::string& type);

        CRegion render(CRenderContext& ctx, const CRegion& damage_);
        bool    elementOccluded(size_t idx) const {
            return idx < m_passElements.size() && m_passElements[idx].occluded;
        }
        bool elementDiscarded(size_t idx) const {
            return idx < m_passElements.size() && m_passElements[idx].discard;
        }

      private:
        CRegion              m_damage;
        std::vector<CRegion> m_occludedRegions;
        CRegion              m_totalLiveBlurRegion;

        struct SPassElementData {
            CRegion          elementDamage;
            CRegion          opaquePhys;
            UP<IPassElement> element;
            bool             discard         = false;
            bool             occluded        = false;
            bool             opaquePhysReady = false;
        };

        std::vector<SPassElementData>  m_passElements;
        std::vector<CRegion>           m_elBlurRegions;
        std::vector<uint64_t>          m_backdropHashes;
        std::vector<bool>              m_cachedBlurEl;
        std::vector<SRenderModifData*> m_elemModif;

        struct SPassScanResult {
            CRegion blurRegion;
            bool    willBlur                  = false;
            bool    willDisableSimplification = false;
            bool    willPrecomputeBlur        = false;
            bool    requiresFullDamage        = false;
            bool    preBlurActive             = false;
        };

        const CRegion&        getOpaquePhys(SPassElementData& el, CRenderContext& ctx, double scale);
        SPassScanResult       scanPassElements(CRenderContext& ctx, const CBox& monBounds);
        std::vector<uint64_t> computeBackdropHashes(CRenderContext& ctx, const CBox& monBounds, bool willBlur);
        void                  planBlurDamage(CRenderContext& ctx, const CBox& monBounds, const SPassScanResult& scan, std::vector<bool>& expandedBlurEl);
        void expandUncachedBlurHalo(size_t idx, IPassElement* el, CRenderContext& ctx, const std::vector<bool>& cachedBlurEl, const CBox& monBounds, const CRegion& initialDamage,
                                    CRegion& activeDamage, SRenderModifData* modif = nullptr);
        void simplify(CRenderContext& ctx, bool willBlur, const std::vector<bool>& cachedBlurEl, bool trackModifs = false, bool preBlurActive = false);
        void planBackdropScopes(CRenderContext& ctx);
        void renderDebugData(CRenderContext& ctx);

        struct {
            bool         present = false;
            SP<ITexture> keyboardFocusText, pointerFocusText, lastWindowText;
        } m_debugData;
    };
}
