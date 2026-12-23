#pragma once

#include "../../defines.hpp"
#include "../Texture.hpp"
#include "../Framebuffer.hpp"
#include <drm_fourcc.h>
#include <span>

class CGLFramebufferInvalidateTest;

namespace Render::GL {
    class CGLFramebuffer : public IFramebuffer {
      public:
        CGLFramebuffer();
        CGLFramebuffer(const std::string& name);
        ~CGLFramebuffer();

        void   addStencil(SP<ITexture> tex) override;
        bool   ensureStencilAttached() override;
        void   detachStencil() override;
        void   release() override;
        bool   readPixels(CHLBufferReference buffer, uint32_t offsetX = 0, uint32_t offsetY = 0, uint32_t width = 0, uint32_t height = 0) override;

        void   bind() override;
        void   unbind();
        GLuint getFBID();
        void   invalidate(const std::vector<GLenum>& attachments);
        void   invalidate(std::span<const GLenum> attachments);
        bool   isInvalidated() const {
            return m_invalidated;
        }

        // clear freshly allocated FBO at most once to avoid undefined FP16 values
        void clearAfterInvalidation();
        void setMipmapped(bool mipmapped);

      protected:
        bool internalAlloc(int w, int h, DRMFormat format = DRM_FORMAT_ARGB8888) override;

      private:
        GLuint m_fb          = -1;
        bool   m_tempBuf     = false;
        bool   m_cleared     = false;
        bool   m_everCleared = true;
        bool   m_invalidated = false;
        bool   m_mipmapped   = false;

        // hyprlerp: lazy stencil attachment state
        bool m_stencilAttached = false;

        friend class CGLRenderbuffer;
        friend class ::CGLFramebufferInvalidateTest;
    };
}
