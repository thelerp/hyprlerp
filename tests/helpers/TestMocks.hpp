#pragma once

#include "../../src/desktop/view/window/WindowBackend.hpp"
#include "../../src/render/ElementRenderer.hpp"
#include "../../src/render/Renderer.hpp"

namespace TestMocks {

    class CStubWindowBackend : public Desktop::View::IWindowBackend {
      public:
        bool valid() const override {
            return true;
        }
        bool isMapped() const override {
            return true;
        }
        Desktop::View::eBackendType type() const override {
            return Desktop::View::eBackendType::WINDOW_BACKEND_WAYLAND;
        }
        pid_t pid() const override {
            return 1000;
        }
        SP<CWLSurfaceResource> surface() const override {
            return nullptr;
        }
        PHLWINDOW parent() const override {
            return nullptr;
        }
        Desktop::View::SBackendClientID clientID() const override {
            return {};
        }
        bool initialCommit() const override {
            return false;
        }
        bool clientDecorated() const override {
            return false;
        }
        bool hasPendingResize() const override {
            return false;
        }
        Desktop::View::SClientGeometry geometry() const override {
            return {};
        }
        Desktop::View::SGeometryHints geometryHints(Desktop::View::eBackendState) const override {
            return {};
        }
        Desktop::View::SBackendMetadata metadata() const override {
            return {};
        }
        Desktop::View::SBackendTraits traits() const override {
            return {};
        }
        double surfaceScale() const override {
            return 1.0;
        }
        Vector2D reportedSize() const override {
            return {400, 300};
        }
        CBox clientToLogical(const CBox& box, PHLMONITOR) const override {
            return box;
        }
        Vector2D globalToBuffer(const Vector2D& pos, const Vector2D& origin) const override {
            return pos - origin;
        }
        CBox logicalToClient(const CBox& box, PHLMONITOR) const override {
            return box;
        }
        Vector2D surfaceLocalToBuffer(const Vector2D& local) const override {
            return local;
        }
        Vector2D bufferToSurfaceLocal(const Vector2D& buffer) const override {
            return buffer;
        }
        void configure(const CBox&, PHLMONITOR, bool) override {}
        void acknowledgeConfigure(const CBox&) override {}
        void setActive(bool) override {}
        void setFullscreen(bool) override {}
        void setMaximized(bool) override {}
        void setTiled(bool) override {}
        void setResizing(bool) override {}
        bool setSuspended(bool) override {
            return false;
        }
        void setMinimized(bool) override {}
        void restackToTop() override {}
        void close() override {}
        void ping() override {}
        void attach(PHLWINDOWREF) override {}
    };

    class CNullElementRenderer : public Render::IElementRenderer {
      protected:
        void draw(Render::CRenderContext&, WP<CBorderPassElement>, const CRegion&) override {}
        void draw(Render::CRenderContext&, WP<CClearPassElement>, const CRegion&) override {}
        void draw(Render::CRenderContext&, WP<CFramebufferElement>, const CRegion&) override {}
        void draw(Render::CRenderContext&, WP<CPreBlurElement>, const CRegion&) override {}
        void draw(Render::CRenderContext&, WP<CRectPassElement>, const CRegion&) override {}
        void draw(Render::CRenderContext&, WP<CShadowPassElement>, const CRegion&) override {}
        void draw(Render::CRenderContext&, WP<CInnerGlowPassElement>, const CRegion&) override {}
        void draw(Render::CRenderContext&, WP<CTexPassElement>, const CRegion&) override {}
        void draw(Render::CRenderContext&, WP<CTextureMatteElement>, const CRegion&) override {}
    };

    class CNullRenderer : public Render::IHyprRenderer {
      public:
        explicit CNullRenderer(UP<Render::IElementRenderer> elements = makeUnique<CNullElementRenderer>()) : m_elements(std::move(elements)) {}

        eType type() override {
            return RT_GL;
        }
        Render::SRenderResult endRender(const std::function<void()>&) override {
            return {};
        }
        void submitImplicitSync() override {}
        SP<Render::ITexture> renderText(const std::string&, CHyprColor, int, bool, const std::string&, int, int) override {
            return nullptr;
        }
        UP<Render::ISyncFDManager> createSyncFDManager() override {
            return nullptr;
        }
        WP<Render::IElementRenderer> elementRenderer() override {
            return m_elements;
        }
        SP<Render::ITexture> createStencilTexture(int, int) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(bool) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(uint32_t, uint8_t*, uint32_t, const Vector2D&, bool, bool) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(const Aquamarine::SDMABUFAttrs&, bool, const NColorManagement::SColorRepresentation&) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(int, int, unsigned char*) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(cairo_surface_t*) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(std::span<const float>, size_t) override {
            return nullptr;
        }
        bool explicitSyncSupported() override {
            return false;
        }
        bool fp16Supported() override {
            return false;
        }
        std::vector<SDRMFormat> getDRMFormats() override {
            return {};
        }
        std::vector<uint64_t> getDRMFormatModifiers(DRMFormat) override {
            return {};
        }
        SP<Render::IFramebuffer> createFB(const std::string&) override {
            return nullptr;
        }
        void                     disableScissor() override {}
        void                     blend(bool) override {}
        void                     drawShadow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, float,
                                            const Render::SWindowRenderPresentation&) override {}
        void                     drawShadow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, const Config::CGradientValueData&,
                                            float, float, const Render::SWindowRenderPresentation&) override {}
        void                     drawGlow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, float) override {}
        void                     drawGlow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, const Config::CGradientValueData&,
                                          float, float) override {}
        void                     setViewport(int, int, int, int) override {}
        SP<Render::IFramebuffer> blurFramebuffer(Render::CRenderContext&, SP<Render::IFramebuffer>, float, const CRegion&, const Render::SBlurContext&) override {
            return nullptr;
        }
        void refreshBlurProvider() override {}
        void expandBlurDamage(CRegion&, float) const override {}
        bool blurProviderIsAnimated(Render::CRenderContext&) const override {
            return false;
        }
        bool blurProviderRequiresLiveBlur() const override {
            return false;
        }
        bool reloadShaders(const std::string&) override {
            return false;
        }
        void                      renderOffToMain(Render::CRenderContext&, SP<Render::IFramebuffer>) override {}
        SP<Render::IRenderbuffer> getOrCreateRenderbufferInternal(SP<Aquamarine::IBuffer>, uint32_t) override {
            return nullptr;
        }
        bool initRenderBuffer(Render::CRenderContext&, SP<Aquamarine::IBuffer>, uint32_t) override {
            return false;
        }
        bool beginRenderInternal(Render::CRenderContext&, PHLMONITOR, CRegion&, bool) override {
            return false;
        }
        bool beginFullFakeRenderInternal(Render::CRenderContext&, PHLMONITOR, CRegion&, SP<Render::IFramebuffer>, bool) override {
            return false;
        }

        UP<Render::IElementRenderer> m_elements;
    };

}
