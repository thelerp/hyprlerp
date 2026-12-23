#pragma once

#include "../OpenGL.hpp"

#include <drm_fourcc.h>
#include <GLES3/gl32.h>

#include <cstddef>
#include <cstdint>

namespace Render::GL {

    inline bool isWideFormat(uint32_t fmt) {
        switch (fmt) {
            case DRM_FORMAT_XRGB2101010:
            case DRM_FORMAT_XBGR2101010:
            case DRM_FORMAT_RGBX1010102:
            case DRM_FORMAT_BGRX1010102:
            case DRM_FORMAT_ARGB2101010:
            case DRM_FORMAT_ABGR2101010:
            case DRM_FORMAT_RGBA1010102:
            case DRM_FORMAT_BGRA1010102:
            case DRM_FORMAT_XRGB16161616F:
            case DRM_FORMAT_XBGR16161616F:
            case DRM_FORMAT_ARGB16161616F:
            case DRM_FORMAT_ABGR16161616F:
            case DRM_FORMAT_XRGB16161616:
            case DRM_FORMAT_XBGR16161616:
            case DRM_FORMAT_ARGB16161616:
            case DRM_FORMAT_ABGR16161616: return true;
            default: return false;
        }
    }

    // Non-blocking GPU->CPU PBO readback with a GLsync completion fence.
    struct SAsyncReadbackJob {
        enum class ePollStatus : uint8_t {
            PENDING,
            READY,
            FAILED,
        };

        GLuint pbo   = 0;
        GLsync fence = nullptr;
        size_t bytes = 0;

        bool   active() const {
            return pbo != 0;
        }

        void release() {
            if (fence) {
                glDeleteSync(fence);
                fence = nullptr;
            }
            if (pbo != 0) {
                glDeleteBuffers(1, &pbo);
                pbo = 0;
            }
            bytes = 0;
        }

        ePollStatus poll() {
            if (fence) {
                const GLenum wait = glClientWaitSync(fence, 0, 0);
                if (wait == GL_TIMEOUT_EXPIRED)
                    return ePollStatus::PENDING;

                glDeleteSync(fence);
                fence = nullptr;

                if (wait == GL_WAIT_FAILED) {
                    release();
                    return ePollStatus::FAILED;
                }
            }

            if (pbo == 0 || bytes == 0) {
                release();
                return ePollStatus::FAILED;
            }

            return ePollStatus::READY;
        }

        bool beginRead(size_t totalBytes, GLint packAlignment = 1) {
            release();
            if (totalBytes == 0)
                return false;

            glGenBuffers(1, &pbo);
            if (pbo == 0)
                return false;

            bytes = totalBytes;
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
            glBufferData(GL_PIXEL_PACK_BUFFER, sc<GLsizeiptr>(totalBytes), nullptr, GL_STREAM_READ);
            glPixelStorei(GL_PACK_ALIGNMENT, packAlignment);
            return true;
        }

        bool finishRead() {
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            if (!fence) {
                release();
                return false;
            }
            return true;
        }

        bool enqueueRect(int w, int h, GLint packAlignment = 1) {
            if (w <= 0 || h <= 0)
                return false;
            const size_t totalBytes = sc<size_t>(w) * sc<size_t>(h) * 4;
            if (!beginRead(totalBytes, packAlignment))
                return false;
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            return finishRead();
        }

        template <typename Fn>
        bool mapAndRead(Fn&& fn) {
            if (pbo == 0 || bytes == 0)
                return false;
            bool mappedOk = false;
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
            const auto* mapped = rc<const uint8_t*>(glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, sc<GLsizeiptr>(bytes), GL_MAP_READ_BIT));
            if (mapped) {
                mappedOk = true;
                fn(mapped);
                glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
            }
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            return mappedOk;
        }
    };

    // Reusable RGBA8 offscreen target for multi-pass probe reductions.
    struct SScratchRT {
        GLuint tex = 0;
        GLuint fb  = 0;
        int    w   = 0;
        int    h   = 0;

        void   release() {
            auto* glBackend = Render::GL::gl().get();
            if (fb != 0) {
                if (glBackend)
                    glBackend->onFramebufferDeleted(fb);
                glDeleteFramebuffers(1, &fb);
                fb = 0;
            }
            if (tex != 0) {
                if (glBackend)
                    glBackend->onTextureDeleted(tex);
                glDeleteTextures(1, &tex);
                tex = 0;
            }
            w = 0;
            h = 0;
        }

        bool ensure(int reqW, int reqH, GLint filter) {
            if (tex != 0 && fb != 0 && w == reqW && h == reqH)
                return true;

            auto& glBackend = Render::GL::gl();
            if (!glBackend)
                return false;

            if (tex == 0) {
                glGenTextures(1, &tex);
                glBackend->setActiveTexture(GL_TEXTURE0);
                glBackend->bindTexture(GL_TEXTURE_2D, tex);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            } else {
                glBackend->setActiveTexture(GL_TEXTURE0);
                glBackend->bindTexture(GL_TEXTURE_2D, tex);
            }

            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, reqW, reqH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

            if (fb == 0) {
                glGenFramebuffers(1, &fb);
                glBackend->bindFramebuffer(GL_FRAMEBUFFER, fb);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
                if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                    release();
                    return false;
                }
            }

            w = reqW;
            h = reqH;
            return true;
        }
    };

    // Saves and restores GL pipeline state mutated by offscreen probe passes.
    class CProbeGLStateGuard {
      public:
        explicit CProbeGLStateGuard(UP<CHyprOpenGLImpl>& glBackend) :
            m_gl(glBackend), m_fbGuard(glBackend), m_savedBlend(glBackend->blendEnabled()), m_savedScissor(glBackend->getCapStatus(GL_SCISSOR_TEST)),
            m_savedStencil(glBackend->getCapStatus(GL_STENCIL_TEST)) {
            glGetIntegerv(GL_PACK_ALIGNMENT, &m_savedPackAlignment);
        }

        ~CProbeGLStateGuard() {
            glBindSampler(0, 0);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            glPixelStorei(GL_PACK_ALIGNMENT, m_savedPackAlignment);
            m_gl->useRawProgram(0);
            m_gl->setActiveTexture(GL_TEXTURE0);
            m_gl->blend(m_savedBlend);
            m_gl->setCapStatus(GL_SCISSOR_TEST, m_savedScissor);
            m_gl->setCapStatus(GL_STENCIL_TEST, m_savedStencil);
        }

        CProbeGLStateGuard(const CProbeGLStateGuard&)            = delete;
        CProbeGLStateGuard& operator=(const CProbeGLStateGuard&) = delete;

      private:
        UP<CHyprOpenGLImpl>&     m_gl;
        CFramebufferBindingGuard m_fbGuard;
        GLint                    m_savedPackAlignment = 4;
        bool                     m_savedBlend         = false;
        bool                     m_savedScissor       = false;
        bool                     m_savedStencil       = false;
    };

    inline GLuint compileProbeShaderStage(GLenum type, const char* src) {
        const GLuint sh = glCreateShader(type);
        if (!sh)
            return 0;
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            glDeleteShader(sh);
            return 0;
        }
        return sh;
    }

    inline GLuint linkProbeProgram(const char* vertSrc, const char* fragSrc) {
        const GLuint vs = compileProbeShaderStage(GL_VERTEX_SHADER, vertSrc);
        const GLuint fs = compileProbeShaderStage(GL_FRAGMENT_SHADER, fragSrc);
        if (!vs || !fs) {
            if (vs)
                glDeleteShader(vs);
            if (fs)
                glDeleteShader(fs);
            return 0;
        }

        const GLuint prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        glDeleteShader(vs);
        glDeleteShader(fs);

        GLint linked = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &linked);
        if (!linked) {
            glDeleteProgram(prog);
            return 0;
        }
        return prog;
    }

    inline GLuint ensureProbeSampler(GLuint& sampler, GLint filter) {
        if (!sampler) {
            glGenSamplers(1, &sampler);
            glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, filter);
            glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, filter);
            glSamplerParameteri(sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glSamplerParameteri(sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        return sampler;
    }

    struct SPoolGridDims {
        int  srcW  = 0;
        int  srcH  = 0;
        int  midW  = 0;
        int  midH  = 0;
        int  gridW = 0;
        int  gridH = 0;

        bool valid() const {
            return midW > 0 && midH > 0 && gridW > 0 && gridH > 0;
        }
    };

    inline SPoolGridDims compute2PassPoolDims(int srcW, int srcH, int step) {
        if (srcW <= 0 || srcH <= 0 || step <= 0)
            return {};
        const int midW = (srcW + step - 1) / step;
        const int midH = (srcH + step - 1) / step;
        return {
            .srcW  = srcW,
            .srcH  = srcH,
            .midW  = midW,
            .midH  = midH,
            .gridW = (midW + step - 1) / step,
            .gridH = (midH + step - 1) / step,
        };
    }

    inline SScratchRT& sharedProbeMidRT() {
        static SScratchRT rt;
        return rt;
    }

    inline SScratchRT& sharedProbeGridRT() {
        static SScratchRT rt;
        return rt;
    }

    inline void releaseSharedProbeRTs() {
        sharedProbeMidRT().release();
        sharedProbeGridRT().release();
    }

    template <typename TMap, typename TRelease>
    inline void eraseProbeEntry(TMap& map, uintptr_t key, TRelease&& release) {
        if (const auto it = map.find(key); it != map.end()) {
            release(it->second);
            map.erase(it);
        }
    }

    template <typename TMap, typename TIsExpired, typename TRelease>
    inline void pruneExpiredProbeEntries(TMap& map, TIsExpired&& isExpired, TRelease&& release) {
        std::erase_if(map, [&](auto& kv) {
            if (!isExpired(kv.second))
                return false;
            release(kv.second);
            return true;
        });
    }

}
