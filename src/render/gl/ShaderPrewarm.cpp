#include "ShaderPrewarm.hpp"

#include "../OpenGL.hpp"
#include "../../config/ConfigValue.hpp"
#include "../../debug/log/Logger.hpp"
#include "../../eventLoop/EventLoopManager.hpp"
#include "../../eventLoop/EventLoopTimer.hpp"

#include <EGL/egl.h>
#include <GLES3/gl32.h>
#include <chrono>

using namespace Render;
using namespace Render::GL;

namespace {
    using PFNGLMAXSHADERCOMPILERTHREADSKHRPROC = void (*)(GLuint);

    constexpr auto   INITIAL_DELAY      = std::chrono::milliseconds(150);
    constexpr auto   POLL_INTERVAL      = std::chrono::milliseconds(16);
    constexpr auto   SYNC_STEP_INTERVAL = std::chrono::milliseconds(60);
    constexpr size_t MAX_IN_FLIGHT      = 3;
}

CShaderPrewarmer::~CShaderPrewarmer() {
    shutdown();
}

void CShaderPrewarmer::init(std::string_view extensions) {
    if (extensions.find("GL_KHR_parallel_shader_compile") == std::string_view::npos)
        return;

    auto fn = rc<PFNGLMAXSHADERCOMPILERTHREADSKHRPROC>(eglGetProcAddress("glMaxShaderCompilerThreadsKHR"));
    if (!fn)
        return;

    // 0xFFFFFFFF asks the driver (e.g. Mesa iris) to use its default background worker pool.
    fn(0xFFFFFFFFu);
    m_parallel = true;
    LOG(Log::DEBUG, "GL_KHR_parallel_shader_compile enabled");
}

void CShaderPrewarmer::buildQueue() {
    m_queue.clear();
    m_inFlight.clear();
    m_nextIndex   = 0;
    m_cachedHits  = 0;
    m_compiledCnt = 0;
    m_startTime   = std::chrono::steady_clock::now();

    static auto PLIQUID = CConfigValue<Config::INTEGER>("decoration:lerp_liquid:enabled");
    const bool  liquid  = *PLIQUID != 0;

    const auto  push = [&](ePreparedFragmentShader frag, ShaderFeatureFlags features = 0) { m_queue.push_back({.frag = frag, .variant = SShaderVariant{.features = features}}); };

    push(SH_FRAG_BLUR1);
    push(SH_FRAG_BLUR2);
    push(SH_FRAG_BLURFINISH);
    push(SH_FRAG_BORDER1, SH_FEAT_ROUNDING);
    push(SH_FRAG_SHADOW);
    push(SH_FRAG_INNER_GLOW);
    push(SH_FRAG_QUAD);

    if (liquid) {
        push(SH_FRAG_LIQUIDMASK);
        push(SH_FRAG_LIQUIDJFA);
        push(SH_FRAG_LIQUIDSDF);
        push(SH_FRAG_LIQUIDSMOOTH);
        push(SH_FRAG_SURFACE, SH_FEAT_RGBA | SH_FEAT_BLUR | SH_FEAT_LIQUID_FINISH);
        push(SH_FRAG_SURFACE, SH_FEAT_RGBA | SH_FEAT_BLUR | SH_FEAT_BLUR_SHAPE_SINGLE | SH_FEAT_LIQUID_FINISH);
        push(SH_FRAG_SURFACE, SH_FEAT_RGBA | SH_FEAT_BLUR | SH_FEAT_BLUR_SHAPE_SINGLE | SH_FEAT_LIQUID_FINISH | SH_FEAT_LIQUID_SHARP);
        push(SH_FRAG_SURFACE, SH_FEAT_RGBA | SH_FEAT_BLUR | SH_FEAT_LIQUID_FINISH | SH_FEAT_DISCARD);
    }

    push(SH_FRAG_SURFACE, SH_FEAT_RGBA | SH_FEAT_GENIE_WARP);
    push(SH_FRAG_SURFACE, SH_FEAT_RGBA | SH_FEAT_GENIE_WARP | SH_FEAT_GENIE_BLUR);
    push(SH_FRAG_SURFACE, SH_FEAT_RGBA | SH_FEAT_ROUNDING);
    push(SH_FRAG_SURFACE, SH_FEAT_ROUNDING);
    push(SH_FRAG_SURFACE, SH_FEAT_RGBA | SH_FEAT_ROUNDING | SH_FEAT_DOWNSCALE_AA);
}

void CShaderPrewarmer::schedule(CHyprOpenGLImpl& impl) {
    if (!EventLoop::mgr())
        return;

    buildQueue();
    if (m_queue.empty())
        return;

    if (!m_timer) {
        m_timer = makeShared<EventLoop::CEventLoopTimer>(std::nullopt, [this, &impl](SP<EventLoop::CEventLoopTimer>, void*) { step(impl); }, nullptr);
        EventLoop::mgr()->addTimer(m_timer);
    }

    m_timer->updateTimeout(INITIAL_DELAY);
}

SP<CShader> CShaderPrewarmer::takeInFlight(ePreparedFragmentShader frag, const SShaderVariant& variant) {
    for (auto it = m_inFlight.begin(); it != m_inFlight.end(); ++it) {
        if (it->frag == frag && it->variant == variant) {
            auto shader = std::move(it->shader);
            m_inFlight.erase(it);
            return shader;
        }
    }
    return nullptr;
}

void CShaderPrewarmer::step(CHyprOpenGLImpl& impl) {
    if (!impl.m_shadersInitialized || !impl.m_shaders) {
        m_inFlight.clear();
        m_nextIndex = m_queue.size();
        return;
    }

    bool madeCurrent   = false;
    auto ensureCurrent = [&] {
        if (!madeCurrent) {
            impl.makeEGLCurrent();
            madeCurrent = true;
        }
    };

    // 1. Poll and finalize any in-flight parallel shader links without stalling.
    for (auto it = m_inFlight.begin(); it != m_inFlight.end();) {
        ensureCurrent();
        if (!it->shader->isPendingComplete()) {
            ++it;
            continue;
        }

        if (it->shader->finishProgramAsync(true)) {
            auto& variants = impl.m_shaders->fragVariants[it->frag];
            if (!variants.contains(it->variant))
                variants.emplace(it->variant, std::move(it->shader));
            ++m_compiledCnt;
        }
        it = m_inFlight.erase(it);
    }

    // 2. Kick new variants from the queue: disk-cache hits finish immediately;
    //    uncached variants run asynchronously under GL_KHR_parallel_shader_compile.
    if (m_parallel) {
        size_t kickedSyncCache = 0;
        while (m_nextIndex < m_queue.size() && m_inFlight.size() < MAX_IN_FLIGHT && kickedSyncCache < 4) {
            const auto& entry = m_queue[m_nextIndex++];
            if (impl.hasShaderVariant(entry.frag, entry.variant))
                continue;

            ensureCurrent();
            auto       shader  = makeShared<CShader>();
            const auto fragSrc = Render::shaderLoader()->getVariantSource(entry.frag, entry.variant);
            shader->beginProgramAsync(impl.m_shaders->TEXVERTSRC, fragSrc);

            if (!shader->isPendingAsync()) {
                if (shader->program() != 0) {
                    impl.m_shaders->fragVariants[entry.frag].emplace(entry.variant, std::move(shader));
                    ++m_cachedHits;
                }
                ++kickedSyncCache;
            } else {
                impl.scheduleShaderCompilerRelease();
                m_inFlight.push_back(SInFlight{.frag = entry.frag, .variant = entry.variant, .shader = std::move(shader)});
            }
        }
    } else {
        while (m_nextIndex < m_queue.size()) {
            const auto& entry = m_queue[m_nextIndex++];
            if (impl.hasShaderVariant(entry.frag, entry.variant))
                continue;

            ensureCurrent();
            auto shader = impl.getShaderVariant(entry.frag, entry.variant);
            if (shader && shader->loadedFromBinaryCache())
                ++m_cachedHits;
            else
                ++m_compiledCnt;
            break;
        }
    }

    if (m_timer && (m_nextIndex < m_queue.size() || !m_inFlight.empty())) {
        m_timer->updateTimeout(m_parallel ? POLL_INTERVAL : SYNC_STEP_INTERVAL);
    } else if (m_cachedHits + m_compiledCnt > 0) {
        const auto elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_startTime).count();
        LOG(Log::INFO, "ShaderPrewarmer finished: {} cached, {} compiled in {:.1f}ms", m_cachedHits, m_compiledCnt, elapsedMs);
    }
}

void CShaderPrewarmer::shutdown() {
    if (m_timer && EventLoop::mgr())
        EventLoop::mgr()->removeTimer(m_timer);
    m_timer.reset();
    m_inFlight.clear();
    m_queue.clear();
    m_nextIndex = 0;
}
