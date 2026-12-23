#pragma once

#include "Fadeout.hpp"

namespace Desktop {
    class CWindowFadeout final : public IFadeout {
      public:
        static SP<CWindowFadeout>     create(PHLWINDOW window, SP<Render::IFramebuffer> snapshot, float sourceAlpha, SP<Render::IFramebuffer> workspaceSnapshot = nullptr);
        static SP<CWindowFadeout>     createForMinimize(PHLWINDOW window, SP<Render::IFramebuffer> snapshot, float sourceAlpha, const CBox& sourceBox, const CBox& targetBox);
        static SP<CWindowFadeout>     createForSizeChange(PHLWINDOW window, SP<Render::IFramebuffer> snapshot, const CBox& sourceBox);

        void                          startSizeChange();
        void                          cancel();
        void                          damageFadeoutBox();

        void                          startAnimation();
        void                          discard();

        virtual PHLMONITORREF         monitor() const override;
        virtual eFadeoutPlane         plane() const override;
        virtual int                   zIndex() const override;
        virtual CBox                  renderBox() const override;
        virtual CBox                  renderBox(Render::eSceneMode mode) const override;
        virtual float                 alpha() const override;
        virtual bool                  done() const override;
        virtual SFadeoutRenderEffects effects() const override;
        virtual PHLWINDOW             followedWindow() const override;

      private:
        CWindowFadeout() = default;

        PHLMONITORREF             m_monitor;
        eFadeoutPlane             m_plane  = FADEOUT_PLANE_WINDOW_TILED;
        int                       m_zIndex = 0;
        Vector2D                  m_sourcePos;
        Vector2D                  m_sourceSize;
        PHLANIMVAR<float>         m_alpha;
        std::optional<CBox>       m_animationGoal;
        bool                      m_noAnim         = false;
        bool                      m_noGeometryAnim = false;

        bool                      m_blur     = false;
        bool                      m_blurXray = false;
        Math::SCornerRadii        m_rounding;
        float                     m_roundingPower = 2.F;

        static SP<CWindowFadeout> createBase(PHLWINDOW window, SP<Render::IFramebuffer> snapshot, SP<Render::IFramebuffer> workspaceSnapshot,
                                             std::optional<CBox> sourceBox = std::nullopt);
        CBox                      currentBox() const;
        CBox                      renderBoxForFB(const SP<Render::IFramebuffer>& fb) const;

        PHLWINDOWREF              m_window;
        bool                      m_cancelled = false;
        SBoxExtents               m_damageExtents;
        std::optional<CBox>       m_lastDamageBox;
    };
}
