// The layer alpha -> seed -> jump flood -> distance -> smoothing pipeline of
// buildLiquidSdfMask, run with the real shader files in the same order and
// with the same uniforms, on synthetic alpha shapes. Offscreen surfaceless EGL
// only: no compositor, output or protocol involved.
#include <render/ShaderLoader.hpp>
#include <render/ShaderManifest.hpp>
#include <render/gl/blur/Liquid.hpp>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace {
    constexpr int   LAYER_W        = 400;
    constexpr int   LAYER_H        = 250;
    constexpr float MAX_DIST       = 48.F;
    constexpr float THRESH         = 0.2F;
    constexpr float COVERAGE_ALPHA = 108.F / 255.F;

    struct SGL {
        EGLDisplay display = EGL_NO_DISPLAY;
        EGLSurface surface = EGL_NO_SURFACE;
        EGLContext context = EGL_NO_CONTEXT;
        GLuint     vao = 0, vbo = 0;
        GLuint     programs[4] = {0, 0, 0, 0};
        GLuint     alphaTex    = 0;
        GLuint     fbos[4]     = {0, 0, 0, 0};
        GLuint     texs[4]     = {0, 0, 0, 0};

        ~SGL() {
            for (auto& p : programs)
                if (p)
                    glDeleteProgram(p);
            for (auto& f : fbos)
                if (f)
                    glDeleteFramebuffers(1, &f);
            for (auto& t : texs)
                if (t)
                    glDeleteTextures(1, &t);
            if (alphaTex)
                glDeleteTextures(1, &alphaTex);
            if (vao)
                glDeleteVertexArrays(1, &vao);
            if (vbo)
                glDeleteBuffers(1, &vbo);
            if (display != EGL_NO_DISPLAY) {
                eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                if (context != EGL_NO_CONTEXT)
                    eglDestroyContext(display, context);
                if (surface != EGL_NO_SURFACE)
                    eglDestroySurface(display, surface);
                eglTerminate(display);
            }
        }
    };

    bool initGL(SGL& gl) {
        auto getPlatformDisplay = rc<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
        if (getPlatformDisplay)
            gl.display = getPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
        if (gl.display == EGL_NO_DISPLAY)
            gl.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (gl.display == EGL_NO_DISPLAY)
            return false;
        if (!eglInitialize(gl.display, nullptr, nullptr) || !eglBindAPI(EGL_OPENGL_ES_API))
            return false;

        const EGLint CONFIG_ATTRS[] = {
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
        };
        EGLConfig config = nullptr;
        EGLint    count  = 0;
        if (!eglChooseConfig(gl.display, CONFIG_ATTRS, &config, 1, &count) || count == 0)
            return false;

        const EGLint SURFACE_ATTRS[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
        gl.surface                   = eglCreatePbufferSurface(gl.display, config, SURFACE_ATTRS);
        if (gl.surface == EGL_NO_SURFACE)
            return false;

        const EGLint CONTEXT_ATTRS[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        gl.context                   = eglCreateContext(gl.display, config, EGL_NO_CONTEXT, CONTEXT_ATTRS);
        if (gl.context == EGL_NO_CONTEXT)
            return false;

        return eglMakeCurrent(gl.display, gl.surface, gl.surface, gl.context) == EGL_TRUE;
    }

    GLuint compile(GLenum type, const std::string& source) {
        const GLuint shader = glCreateShader(type);
        const char*  text   = source.c_str();
        glShaderSource(shader, 1, &text, nullptr);
        glCompileShader(shader);
        GLint ok = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            GLint length = 0;
            glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &length);
            std::string log(sc<size_t>(std::max(length, 1)), '\0');
            glGetShaderInfoLog(shader, length, nullptr, log.data());
            ADD_FAILURE() << "shader compile failed: " << log;
            glDeleteShader(shader);
            return 0;
        }
        return shader;
    }

    // seed ping-pong = targets 0/1, distance = target 2, smooth scratch = target 3
    void makeTargets(SGL& gl, int maskW, int maskH, int scratchW = 0, int scratchH = 0) {
        const int sw = scratchW > 0 ? scratchW : maskW;
        const int sh = scratchH > 0 ? scratchH : maskH;
        glGenTextures(4, gl.texs);
        glGenFramebuffers(4, gl.fbos);
        for (int i = 0; i < 4; ++i) {
            const int tw = (i == 2) ? maskW : sw;
            const int th = (i == 2) ? maskH : sh;
            glBindTexture(GL_TEXTURE_2D, gl.texs[i]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, tw, th, 0, GL_RGBA, GL_FLOAT, nullptr);
            glBindFramebuffer(GL_FRAMEBUFFER, gl.fbos[i]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gl.texs[i], 0);
            EXPECT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }

    void uploadRgba(SGL& gl, const std::vector<uint8_t>& rgba) {
        glGenTextures(1, &gl.alphaTex);
        glBindTexture(GL_TEXTURE_2D, gl.alphaTex);
        // buildLiquidSdfMask sets these explicitly on the surface texture.
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, LAYER_W, LAYER_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    }

    bool initPipeline(SGL& gl, int maskW, int maskH, int scratchW = 0, int scratchH = 0) {
        if (!initGL(gl))
            return false;
        makeTargets(gl, maskW, maskH, scratchW, scratchH);

        const GLuint vs = compile(GL_VERTEX_SHADER, R"(#version 300 es
layout(location = 0) in vec2 pos;
void main() {
    gl_Position = vec4(pos, 0.0, 1.0);
}
)");
        EXPECT_NE(vs, 0u);
        if (!vs)
            return false;

        Render::CShaderLoader loader(Render::SHADER_INCLUDES, Render::FRAG_SHADERS);
        const auto            frags = std::array{Render::SH_FRAG_LIQUIDMASK, Render::SH_FRAG_LIQUIDJFA, Render::SH_FRAG_LIQUIDSDF, Render::SH_FRAG_LIQUIDSMOOTH};
        for (size_t i = 0; i < frags.size(); ++i) {
            const auto name = std::string{Render::FRAG_SHADERS[frags[i]]};
            const auto fs   = compile(GL_FRAGMENT_SHADER, loader.process(name, {}));
            EXPECT_NE(fs, 0u) << name;
            const GLuint program = glCreateProgram();
            glAttachShader(program, vs);
            glAttachShader(program, fs);
            glLinkProgram(program);
            GLint linked = 0;
            glGetProgramiv(program, GL_LINK_STATUS, &linked);
            EXPECT_TRUE(linked) << name;
            glDeleteShader(fs);
            gl.programs[i] = program;
        }
        glDeleteShader(vs);

        const float vertices[] = {-1.F, -1.F, 1.F, -1.F, -1.F, 1.F, 1.F, 1.F};
        glGenVertexArrays(1, &gl.vao);
        glBindVertexArray(gl.vao);
        glGenBuffers(1, &gl.vbo);
        glBindBuffer(GL_ARRAY_BUFFER, gl.vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
        return true;
    }

    struct SSoftwareGLGuard {
        std::optional<std::string> prevSoftware, prevGallium;

        SSoftwareGLGuard() {
            auto save = [](const char* k) -> std::optional<std::string> {
                const char* v = std::getenv(k);
                return v ? std::optional<std::string>{v} : std::nullopt;
            };
            prevSoftware = save("LIBGL_ALWAYS_SOFTWARE");
            prevGallium  = save("GALLIUM_DRIVER");
            setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
            setenv("GALLIUM_DRIVER", "llvmpipe", 1);
        }

        ~SSoftwareGLGuard() {
            if (prevSoftware)
                setenv("LIBGL_ALWAYS_SOFTWARE", prevSoftware->c_str(), 1);
            else
                unsetenv("LIBGL_ALWAYS_SOFTWARE");
            if (prevGallium)
                setenv("GALLIUM_DRIVER", prevGallium->c_str(), 1);
            else
                unsetenv("GALLIUM_DRIVER");
        }
    };

    void pass(SGL& gl, GLuint target, int maskW, int maskH) {
        glBindFramebuffer(GL_FRAMEBUFFER, target);
        glViewport(0, 0, maskW, maskH);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        glBindVertexArray(gl.vao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glFinish();
    }

    GLint loc(GLuint program, const char* name) {
        const GLint l = glGetUniformLocation(program, name);
        EXPECT_GE(l, 0) << "uniform " << name << " not found";
        return l;
    }

    // The same order and uniforms as buildLiquidSdfMask; returns the final
    // distance texture (r = smoothed distance, g = sharp distance), maskW x maskH.
    std::vector<float> runPipelineRgba(SGL& gl, const Render::GL::SLiquidSdfGeometry& geom, const std::vector<uint8_t>& rgba, float alphaThreshold, float coverageAlpha,
                                       const std::array<float, 4>& liquidKey) {
        const int maskW = sc<int>(geom.maskSize.x);
        const int maskH = sc<int>(geom.maskSize.y);

        uploadRgba(gl, rgba);
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);

        // 1. seeds
        GLuint p = gl.programs[0];
        glUseProgram(p);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, gl.alphaTex);
        glUniform1i(loc(p, "tex"), 0);
        glUniform2f(loc(p, "uvOrigin"), 0.F, 0.F);
        glUniform2f(loc(p, "uvPerTexel"), geom.texelPx / LAYER_W, geom.texelPx / LAYER_H);
        glUniform1f(loc(p, "maskPadding"), sc<float>(Render::GL::LIQUID_SDF_PADDING));
        glUniform1f(loc(p, "alphaThreshold"), alphaThreshold);
        glUniform1f(loc(p, "coverageAlpha"), coverageAlpha);
        glUniform4f(loc(p, "liquidKey"), liquidKey[0], liquidKey[1], liquidKey[2], liquidKey[3]);
        pass(gl, gl.fbos[0], maskW, maskH);

        // 2. jump flood, halving the step down to 1
        int step = Render::GL::liquidJfaInitialStep(MAX_DIST, geom.texelPx);
        int cur  = 0;
        p        = gl.programs[1];
        glUseProgram(p);
        glUniform1i(loc(p, "seedTex"), 0);
        glUniform2i(loc(p, "maskSize"), maskW, maskH);
        for (; step >= 1; step /= 2) {
            glBindTexture(GL_TEXTURE_2D, gl.texs[cur]);
            glUniform1i(loc(p, "jumpStep"), step);
            pass(gl, gl.fbos[1 - cur], maskW, maskH);
            cur = 1 - cur;
        }

        // 3. distance, clamped at MAX_DIST
        p = gl.programs[2];
        glUseProgram(p);
        glBindTexture(GL_TEXTURE_2D, gl.texs[cur]);
        glUniform1i(loc(p, "seedTex"), 0);
        glUniform1f(loc(p, "texelScale"), geom.texelPx);
        glUniform1f(loc(p, "maxDistance"), MAX_DIST);
        pass(gl, gl.fbos[2], maskW, maskH);

        // 4. smooth across x, then y (5-tap hardware bilinear)
        p = gl.programs[3];
        glUseProgram(p);
        glUniform1i(loc(p, "distTex"), 0);
        glUniform2i(loc(p, "maskSize"), maskW, maskH);
        glBindTexture(GL_TEXTURE_2D, gl.texs[2]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glUniform2i(loc(p, "direction"), 1, 0);
        pass(gl, gl.fbos[3], maskW, maskH);
        glBindTexture(GL_TEXTURE_2D, gl.texs[3]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glUniform2i(loc(p, "direction"), 0, 1);
        pass(gl, gl.fbos[2], maskW, maskH);

        std::vector<float> pixels(sc<size_t>(maskW) * maskH * 4);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, gl.fbos[2]);
        glReadPixels(0, 0, maskW, maskH, GL_RGBA, GL_FLOAT, pixels.data());
        return pixels;
    }

    std::vector<float> runPipeline(SGL& gl, const Render::GL::SLiquidSdfGeometry& geom, const std::vector<uint8_t>& alpha) {
        std::vector<uint8_t> rgba(sc<size_t>(LAYER_W) * LAYER_H * 4, 0);
        for (size_t i = 0; i < sc<size_t>(LAYER_W) * LAYER_H; ++i)
            for (int c = 0; c < 4; ++c)
                rgba[i * 4 + c] = alpha[i];
        return runPipelineRgba(gl, geom, rgba, THRESH, COVERAGE_ALPHA, {0.F, 0.F, 0.F, 0.F});
    }

    // layer pixel -> mask texel, and the layer pixel at a texel's centre
    int texelOf(float layerPx, float texelPx) {
        return sc<int>(std::floor(layerPx / texelPx)) + Render::GL::LIQUID_SDF_PADDING;
    }
    float centreOf(int texel, float texelPx) {
        return (texel + 0.5F - Render::GL::LIQUID_SDF_PADDING) * texelPx;
    }

    const float* at(const std::vector<float>& px, int maskW, int tx, int ty) {
        return px.data() + (sc<size_t>(ty) * maskW + tx) * 4;
    }

    struct SShapes {
        std::vector<uint8_t> alpha = std::vector<uint8_t>(sc<size_t>(LAYER_W) * LAYER_H, 0);

        // rounded rect, edges in layer px; pixel centres decide coverage
        void roundRect(float x0, float y0, float x1, float y1, float r, uint8_t value) {
            for (int y = 0; y < LAYER_H; ++y)
                for (int x = 0; x < LAYER_W; ++x) {
                    const float px = x + 0.5F, py = y + 0.5F;
                    const float qx = std::max(std::max(x0 + r - px, px - (x1 - r)), 0.F);
                    const float qy = std::max(std::max(y0 + r - py, py - (y1 - r)), 0.F);
                    if (px >= x0 && px <= x1 && py >= y0 && py <= y1 && qx * qx + qy * qy <= r * r)
                        alpha[sc<size_t>(y) * LAYER_W + x] = value;
                }
        }
        void circle(float cx, float cy, float r, uint8_t value) {
            for (int y = 0; y < LAYER_H; ++y)
                for (int x = 0; x < LAYER_W; ++x)
                    if ((x + 0.5F - cx) * (x + 0.5F - cx) + (y + 0.5F - cy) * (y + 0.5F - cy) <= r * r)
                        alpha[sc<size_t>(y) * LAYER_W + x] = value;
        }
        void fill(int x0, int y0, int x1, int y1, uint8_t value) {
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x)
                    alpha[sc<size_t>(y) * LAYER_W + x] = value;
        }
    };
}

TEST(LiquidMaskSDF, PanesGapsContentAndCorners) {
    SSoftwareGLGuard envGuard;

    const auto       geom  = Render::GL::computeLiquidSdfGeometry({0.0, 0.0, LAYER_W, LAYER_H});
    const int        maskW = sc<int>(geom.maskSize.x);
    const int        maskH = sc<int>(geom.maskSize.y);
    ASSERT_FLOAT_EQ(geom.texelPx, 1.F);

    SGL gl;
    if (!initPipeline(gl, maskW, maskH))
        GTEST_SKIP() << "no headless EGL/OpenGL ES 3 context";

    // A: rounded pane with opaque content inside; B: a pane below it past a
    // 20 px transparent gap; C: a circle; D: a rect further right.
    SShapes shapes;
    shapes.roundRect(20, 20, 220, 140, 28, 108);
    shapes.fill(110, 70, 130, 90, 255);
    shapes.roundRect(20, 160, 140, 230, 8, 108);
    shapes.circle(320, 70, 50, 108);
    shapes.roundRect(240, 150, 380, 240, 0, 108);

    const auto px = runPipeline(gl, geom, shapes.alpha);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);

    // Transparent gaps are exactly 0 in the sharp distance (g).
    for (const auto& [x, y] : std::vector<std::pair<float, float>>{{80, 150}, {60, 148}, {80, 152}, {235, 70}, {230, 100}, {200, 30 - 15}, {390, 5}}) {
        const auto* t = at(px, maskW, texelOf(x, geom.texelPx), texelOf(y, geom.texelPx));
        EXPECT_EQ(t[1], 0.F) << "gap at " << x << "," << y;
    }

    // k px inside a straight edge, g == k within 1.5 px while k < MAX_DIST.
    struct SProbe {
        const char* name;
        float       x, y, dx, dy; // a point on the edge and the inward direction
        float       maxK;         // keep the probe nearer this edge than any other
    };
    for (const auto& probe :
         {SProbe{"A top", 150, 20, 0, 1, 40}, SProbe{"A left", 20, 80, 1, 0, 40}, SProbe{"A bottom", 150, 140, 0, -1, 40}, SProbe{"B bottom", 70, 230, 0, -1, 30},
          SProbe{"B left", 20, 195, 1, 0, 30}, SProbe{"C right", 370, 70, -1, 0, 40}, SProbe{"D top", 310, 150, 0, 1, 40}}) {
        for (const float k : {6.F, 10.F, 20.F, 30.F, 40.F}) {
            if (k > probe.maxK)
                continue;
            const float x = probe.x + probe.dx * k, y = probe.y + probe.dy * k;
            const int   tx = texelOf(x, geom.texelPx), ty = texelOf(y, geom.texelPx);
            const float cx = centreOf(tx, geom.texelPx), cy = centreOf(ty, geom.texelPx);
            const float kk = std::abs(cx - probe.x) * std::abs(probe.dx) + std::abs(cy - probe.y) * std::abs(probe.dy);
            const auto* t  = at(px, maskW, tx, ty);
            EXPECT_NEAR(t[1], kk, 1.5F) << probe.name << " k=" << k;
        }
    }

    // Deep interior is exactly the clamp: pane A's middle, the content inside
    // it, beside the content, and the circle's centre.
    for (const auto& [x, y] : std::vector<std::pair<float, float>>{{100, 80}, {120, 80}, {140, 80}, {120, 82}, {105, 78}, {320, 70}}) {
        const auto* t = at(px, maskW, texelOf(x, geom.texelPx), texelOf(y, geom.texelPx));
        EXPECT_EQ(t[1], MAX_DIST) << "deep at " << x << "," << y;
        if (x < 200) {
            EXPECT_NEAR(t[0], MAX_DIST, 0.3F) << "smoothed deep at " << x << "," << y;
        }
    }

    // Opaque content makes no edge: the sharp distance around it is the clamp
    // and just inside the content's own boundary it is not zero either.
    for (const auto& [x, y] : std::vector<std::pair<float, float>>{{110.5F, 70.5F}, {129.5F, 89.5F}, {110.5F, 89.5F}, {129.5F, 70.5F}}) {
        EXPECT_GT(at(px, maskW, texelOf(x, geom.texelPx), texelOf(y, geom.texelPx))[1], 40.F) << "content boundary at " << x << "," << y;
    }

    // Rounded corner of A (corner (20,20), arc centre (48,48)): sharp distance
    // has a diagonal crease; smoothed r removes it.
    float worstR = 0.F, worstG = 0.F;
    for (const float t : {2.F, 5.F, 8.F}) {
        const float base = 48.F + t;
        const int   tx0 = texelOf(base, geom.texelPx), ty0 = texelOf(base, geom.texelPx);
        float       r[5], g[5];
        for (int i = -2; i <= 2; ++i) {
            const auto* c = at(px, maskW, tx0 + i, ty0 - i);
            r[i + 2]      = c[0];
            g[i + 2]      = c[1];
        }
        for (int i = 1; i < 4; ++i) {
            worstR = std::max(worstR, std::abs(r[i - 1] - 2 * r[i] + r[i + 1]));
            worstG = std::max(worstG, std::abs(g[i - 1] - 2 * g[i] + g[i + 1]));
        }
    }
    EXPECT_GT(worstG, 1.0F) << "test is not looking at a crease";
    EXPECT_LT(worstR, worstG * 0.5F) << "smoothed distance still creases across the rounded corner";
}

TEST(LiquidMaskSDF, WhiteRimOverShapeColorStaysSmooth) {
    SSoftwareGLGuard envGuard;

    const auto       geom  = Render::GL::computeLiquidSdfGeometry({0.0, 0.0, LAYER_W, LAYER_H}, 1.F);
    const int        maskW = sc<int>(geom.maskSize.x);
    const int        maskH = sc<int>(geom.maskSize.y);

    SGL              gl;
    if (!initPipeline(gl, maskW, maskH))
        GTEST_SKIP() << "no headless EGL/OpenGL ES 3 context";

    // Anti-aliased shape_color (#3D808080) circle with a top/bottom white rim.
    constexpr float      kA   = 61.F / 255.F;
    constexpr float      kCol = 128.F / 255.F;
    constexpr float      kRGB = kA * kCol;
    constexpr float      cx = 200.F, cy = 125.F, R = 42.F;
    std::vector<uint8_t> rgba(sc<size_t>(LAYER_W) * LAYER_H * 4, 0);
    for (int y = 0; y < LAYER_H; ++y) {
        for (int x = 0; x < LAYER_W; ++x) {
            const float dx   = (x + 0.5F) - cx;
            const float dy   = (y + 0.5F) - cy;
            const float dist = std::hypot(dx, dy);
            const float cov  = std::clamp(R + 0.5F - dist, 0.F, 1.F);
            if (cov <= 0.F)
                continue;
            const float  ny      = dist > 1e-4F ? std::abs(dy / dist) : 0.F;
            const float  rimBand = std::clamp(1.5F - std::abs(dist - (R - 0.5F)), 0.F, 1.F);
            const float  fgA     = cov * rimBand * 0.42F * ny * ny * ny;
            const float  outA    = fgA + (cov * kA) * (1.F - fgA);
            const float  outC    = fgA + (cov * kRGB) * (1.F - fgA);
            const auto   u8      = [](float v) { return sc<uint8_t>(std::clamp(std::lround(v * 255.F), 0L, 255L)); };
            const size_t idx     = (sc<size_t>(y) * LAYER_W + x) * 4;
            rgba[idx + 0]        = u8(outC);
            rgba[idx + 1]        = u8(outC);
            rgba[idx + 2]        = u8(outC);
            rgba[idx + 3]        = u8(outA);
        }
    }

    const auto px = runPipelineRgba(gl, geom, rgba, 0.06F, kA, {kRGB, kRGB, kRGB, kA});
    ASSERT_EQ(glGetError(), GL_NO_ERROR);

    float minR = 1e9F, maxR = -1e9F;
    float minG = 1e9F, maxG = -1e9F;
    for (int deg = 0; deg < 360; deg += 5) {
        const float rad  = sc<float>(deg) * 3.14159265F / 180.F;
        const int   tx   = texelOf(cx + (R - 6.F) * std::cos(rad), geom.texelPx);
        const int   ty   = texelOf(cy + (R - 6.F) * std::sin(rad), geom.texelPx);
        const float expD = R - std::hypot(centreOf(tx, geom.texelPx) - cx, centreOf(ty, geom.texelPx) - cy);
        const auto* t    = at(px, maskW, tx, ty);
        EXPECT_NEAR(t[1], expD, 0.45F) << "sharp SDF bulge at deg=" << deg;
        EXPECT_NEAR(t[0], expD, 0.55F) << "smoothed SDF bulge at deg=" << deg;
        minR = std::min(minR, t[0] - expD);
        maxR = std::max(maxR, t[0] - expD);
        minG = std::min(minG, t[1] - expD);
        maxG = std::max(maxG, t[1] - expD);
    }
    EXPECT_LT(maxG - minG, 0.55F) << "sharp SDF varies across white rim vs pure shape_color";
    EXPECT_LT(maxR - minR, 0.45F) << "smoothed SDF varies across white rim vs pure shape_color";
}

TEST(LiquidMaskSDF, OversizedScratchBuffersMatchExactSize) {
    SSoftwareGLGuard envGuard;

    const auto       geom  = Render::GL::computeLiquidSdfGeometry({0.0, 0.0, LAYER_W, LAYER_H}, 1.F);
    const int        maskW = sc<int>(geom.maskSize.x);
    const int        maskH = sc<int>(geom.maskSize.y);

    SShapes          shapes;
    shapes.roundRect(20, 20, 220, 140, 28, 108);
    shapes.circle(320, 70, 50, 108);

    std::vector<float> exactPx, oversizedPx;
    {
        SGL gl;
        if (!initPipeline(gl, maskW, maskH))
            GTEST_SKIP() << "no headless EGL/OpenGL ES 3 context";
        exactPx = runPipeline(gl, geom, shapes.alpha);
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
    }
    {
        SGL gl;
        ASSERT_TRUE(initPipeline(gl, maskW, maskH, maskW + 128, maskH + 96));
        oversizedPx = runPipeline(gl, geom, shapes.alpha);
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
    }

    ASSERT_EQ(exactPx.size(), oversizedPx.size());
    for (size_t i = 0; i < exactPx.size(); ++i) {
        if ((i % 4) == 1)
            EXPECT_FLOAT_EQ(exactPx[i], oversizedPx[i]) << "sharp distance mismatch at float index " << i;
        else
            EXPECT_NEAR(exactPx[i], oversizedPx[i], std::max(2e-3F, std::abs(exactPx[i]) * 2e-3F)) << "bilinear smooth mismatch at float index " << i;
    }
}
