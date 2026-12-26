#include <Compositor.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <event/EventBus.hpp>
#include <render/Shader.hpp>
#include <render/Texture.hpp>
#include <render/gl/GLFramebuffer.hpp>
#include <render/pass/ClearPassElement.hpp>
#include <render/pass/Pass.hpp>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <gtest/gtest.h>

#include <cmath>
#include <cstdlib>

namespace {
    struct SHeadlessEGL {
        EGLDisplay display = EGL_NO_DISPLAY;
        EGLSurface surface = EGL_NO_SURFACE;
        EGLContext context = EGL_NO_CONTEXT;

        ~SHeadlessEGL() {
            if (display != EGL_NO_DISPLAY) {
                eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                if (context != EGL_NO_CONTEXT)
                    eglDestroyContext(display, context);
                if (surface != EGL_NO_SURFACE)
                    eglDestroySurface(display, surface);
                eglTerminate(display);
            }
        }

        bool init() {
            auto getPlatformDisplay = rc<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
            if (getPlatformDisplay)
                display = getPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
            if (display == EGL_NO_DISPLAY)
                display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
            if (display == EGL_NO_DISPLAY)
                return false;
            if (!eglInitialize(display, nullptr, nullptr) || !eglBindAPI(EGL_OPENGL_ES_API))
                return false;

            const EGLint CONFIG_ATTRS[] = {
                EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
            };
            EGLConfig config = nullptr;
            EGLint    count  = 0;
            if (!eglChooseConfig(display, CONFIG_ATTRS, &config, 1, &count) || count == 0)
                return false;

            const EGLint SURFACE_ATTRS[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
            surface                      = eglCreatePbufferSurface(display, config, SURFACE_ATTRS);
            if (surface == EGL_NO_SURFACE)
                return false;

            const EGLint CONTEXT_ATTRS[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
            context                      = eglCreateContext(display, config, EGL_NO_CONTEXT, CONTEXT_ATTRS);
            if (context == EGL_NO_CONTEXT)
                return false;

            return eglMakeCurrent(display, surface, surface, context) == EGL_TRUE;
        }
    };
}

class CGLFramebufferInvalidateTest : public ::testing::Test {
  protected:
    void SetUp() override {
        m_previousBus        = std::move(Event::bus());
        m_previousCompositor = std::move(Core::compositor());
        m_previousWatcher    = std::move(Config::watcher());
        m_previousConfig     = std::move(Config::mgr());

        Event::bus()       = makeUnique<Event::CEventBus>();
        Core::compositor() = makeUnique<Core::CCompositor>(true);
        Config::watcher()  = makeUnique<Config::CConfigWatcher>();
        Config::mgr()      = makeUnique<Config::Lua::CConfigManager>();
        CConfigValueBase::flushCaches();
        *CConfigValue<Config::INTEGER>("debug:invalidate_buffers").ptr() = 1;
    }

    void TearDown() override {
        Config::mgr()      = std::move(m_previousConfig);
        Config::watcher()  = std::move(m_previousWatcher);
        Core::compositor() = std::move(m_previousCompositor);
        if (Config::mgr())
            CConfigValueBase::flushCaches();
        Event::bus() = std::move(m_previousBus);
    }

    class CDummyTexture final : public Render::ITexture {
      public:
        void setTexParameter(GLenum, GLint) override {}
        void allocate(const Vector2D&, uint32_t) override {}
        void update(uint32_t, uint8_t*, uint32_t, const Hyprutils::Math::CRegion&) override {}
    };

    static void attachRawFB(Render::GL::CGLFramebuffer& fb, GLuint id) {
        fb.m_fb          = id;
        fb.m_fbAllocated = true;
        fb.m_tex         = makeShared<CDummyTexture>();
    }

    static void detachRawFB(Render::GL::CGLFramebuffer& fb) {
        fb.m_tex.reset();
        fb.m_fb          = 0;
        fb.m_fbAllocated = false;
    }

  private:
    UP<Event::CEventBus>       m_previousBus;
    UP<Core::CCompositor>      m_previousCompositor;
    UP<Config::CConfigWatcher> m_previousWatcher;
    UP<Config::IConfigManager> m_previousConfig;
};

TEST_F(CGLFramebufferInvalidateTest, ExactFloatUpdatesAreNotDroppedByEpsilon) {
    SHeadlessEGL gl;
    if (!gl.init())
        GTEST_SKIP() << "Headless surfaceless EGL unavailable";

    static const std::string VERT = R"(#version 300 es
        in vec2 pos;
        void main() {
            gl_Position = vec4(pos, 0.0, 1.0);
        }
    )";
    static const std::string FRAG = R"(#version 300 es
        precision highp float;
        uniform vec2  halfpixel;
        uniform float alpha;
        out vec4      fragColor;
        void main() {
            fragColor = vec4(halfpixel, alpha, 1.0);
        }
    )";

    CShader                  shader;
    ASSERT_TRUE(shader.createProgram(VERT, FRAG, true, true));
    glUseProgram(shader.program());

    const GLint halfLoc  = shader.getUniformLocation(SHADER_HALFPIXEL);
    const GLint alphaLoc = shader.getUniformLocation(SHADER_ALPHA);
    ASSERT_GE(halfLoc, 0);
    ASSERT_GE(alphaLoc, 0);

    // 4K halfpixel step smaller than the former 1e-5f epsilon must still upload.
    const float hx1 = 0.5f / 3840.f;
    const float hy1 = 0.5f / 2160.f;
    const float hx2 = hx1 + 5e-6f;
    const float hy2 = hy1 - 5e-6f;

    shader.setUniformFloat2(SHADER_HALFPIXEL, hx1, hy1);
    float readBack[2] = {};
    glGetUniformfv(shader.program(), halfLoc, readBack);
    EXPECT_FLOAT_EQ(readBack[0], hx1);
    EXPECT_FLOAT_EQ(readBack[1], hy1);

    shader.setUniformFloat2(SHADER_HALFPIXEL, hx2, hy2);
    glGetUniformfv(shader.program(), halfLoc, readBack);
    EXPECT_FLOAT_EQ(readBack[0], hx2);
    EXPECT_FLOAT_EQ(readBack[1], hy2);

    // Preserve -0.0f vs +0.0f sign bits cleanly.
    shader.setUniformFloat(SHADER_ALPHA, 0.0f);
    shader.setUniformFloat(SHADER_ALPHA, -0.0f);
    float alphaRead = 1.0f;
    glGetUniformfv(shader.program(), alphaLoc, &alphaRead);
    EXPECT_TRUE(std::signbit(alphaRead));

    glUseProgram(0);
    shader.destroy();
}

TEST_F(CGLFramebufferInvalidateTest, InvalidateBindsAndRestoresDrawFBWithoutChangingViewport) {
    SHeadlessEGL gl;
    if (!gl.init())
        GTEST_SKIP() << "Headless surfaceless EGL unavailable";

    GLuint fbs[2]  = {0, 0};
    GLuint texs[2] = {0, 0};
    glGenFramebuffers(2, fbs);
    glGenTextures(2, texs);
    for (int i = 0; i < 2; ++i) {
        glBindTexture(GL_TEXTURE_2D, texs[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindFramebuffer(GL_FRAMEBUFFER, fbs[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texs[i], 0);
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    }

    // Bind an unrelated draw framebuffer and set a custom viewport.
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbs[1]);
    glViewport(3, 5, 11, 13);
    while (glGetError() != GL_NO_ERROR)
        ;

    Render::GL::CGLFramebuffer targetFB{"invalidate-test"};
    attachRawFB(targetFB, fbs[0]);
    targetFB.invalidate(std::vector<GLenum>{GL_COLOR_ATTACHMENT0});

    GLint boundDrawFB = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &boundDrawFB);
    EXPECT_EQ(sc<GLuint>(boundDrawFB), fbs[1]);

    GLint viewport[4] = {};
    glGetIntegerv(GL_VIEWPORT, viewport);
    EXPECT_EQ(viewport[0], 3);
    EXPECT_EQ(viewport[1], 5);
    EXPECT_EQ(viewport[2], 11);
    EXPECT_EQ(viewport[3], 13);
    EXPECT_TRUE(targetFB.isInvalidated());
    EXPECT_EQ(glGetError(), sc<GLenum>(GL_NO_ERROR));

    detachRawFB(targetFB);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(2, fbs);
    glDeleteTextures(2, texs);
}

TEST(RenderPass, EmptyReflectsPassElements) {
    Render::CRenderPass pass;
    EXPECT_TRUE(pass.empty());

    pass.add(makeUnique<CClearPassElement>(CClearPassElement::SClearData{}));
    EXPECT_FALSE(pass.empty());

    pass.clear();
    EXPECT_TRUE(pass.empty());
}
