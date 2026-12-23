#include <GLES3/gl32.h>
#include <cstdint>
#include <hyprgraphics/color/Color.hpp>
#include <hyprutils/memory/SharedPtr.hpp>
#include <hyprutils/memory/UniquePtr.hpp>
#include <hyprutils/string/String.hpp>
#include <hyprutils/path/Path.hpp>
#include <numbers>
#include <random>
#include <pango/pangocairo.h>
#include "OpenGL.hpp"
#include "OcclusionCull.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "Renderer.hpp"
#include "SceneResources.hpp"
#include "decorations/BorderGeometry.hpp"
#include "decorations/titlebar/TitleBar.hpp"
#include "../Compositor.hpp"
#include "../helpers/MiscFunctions.hpp"
#include "../helpers/Format.hpp"
#include "../helpers/CursorShapes.hpp"
#include "../helpers/TransferFunction.hpp"
#include "../config/ConfigValue.hpp"
#include "../config/ConfigManager.hpp"
#include "../pointer/PointerManager.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../protocols/LayerShell.hpp"
#include "../protocols/core/Compositor.hpp"
#include "../protocols/ColorManagement.hpp"
#include "../helpers/cm/ColorManagement.hpp"
#include "../input/InputManager.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../pointer/cursor/CursorManager.hpp"
#include "../helpers/fs/FsUtils.hpp"
#include "../helpers/env/Env.hpp"
#include "../helpers/MainLoopExecutor.hpp"
#include "../i18n/Engine.hpp"
#include "../event/EventBus.hpp"
#include "../screenshare/ScreenshareManager.hpp"
#include "../notification/NotificationOverlay.hpp"
#include "../state/MonitorState.hpp"
#include "errorOverlay/Overlay.hpp"
#include "helpers/Color.hpp"
#include "macros.hpp"
#include "pass/TexPassElement.hpp"
#include "pass/RectPassElement.hpp"
#include "pass/PreBlurElement.hpp"
#include "pass/ClearPassElement.hpp"
#include "GLRenderer.hpp"
#include "Shader.hpp"
#include "AsyncResourceGatherer.hpp"
#include <ranges>
#include <algorithm>
#include <fstream>
#include <string>
#include <xf86drm.h>
#include <fcntl.h>
#include <poll.h>
#include <gbm.h>
#include <filesystem>
#include <cstring>
#include "./shaders/Shaders.hpp"
#include "ShaderLoader.hpp"
#include "ShaderManifest.hpp"
#include "Texture.hpp"
#include "gl/GLFramebuffer.hpp"
#include "gl/GLTexture.hpp"
#include "gl/SelfFramedProbe.hpp"
#include "gl/LayerAlphaMask.hpp"
#include "gl/WindowOpaqueProbe.hpp"
#include "gl/blur/Liquid.hpp"

using namespace Hyprutils::OS;
using namespace NColorManagement;
using namespace Desktop::View;
using namespace Render;
using namespace Render::GL;

UP<CHyprOpenGLImpl>& Render::GL::gl() {
    static UP<CHyprOpenGLImpl> p;
    return p;
}

CBox Render::GL::resolveBlurUV(const CBox& destinationBox, const Vector2D& textureSize) {
    if (textureSize.x <= 0.0 || textureSize.y <= 0.0)
        return {};

    return {destinationBox.x / textureSize.x, destinationBox.y / textureSize.y, destinationBox.w / textureSize.x, destinationBox.h / textureSize.y};
}

CBox Render::GL::resolveBorderGradientUV(const CBox& borderBox, const Vector2D& monitorSize, bool wholeMonitor, const Vector2D& monitorOffset) {
    if (!wholeMonitor || monitorSize.x <= 0.0 || monitorSize.y <= 0.0)
        return {0, 0, 1, 1};

    return {(borderBox.x + monitorOffset.x) / monitorSize.x, (borderBox.y + monitorOffset.y) / monitorSize.y, borderBox.w / monitorSize.x, borderBox.h / monitorSize.y};
}

void Render::GL::compressBands(std::span<const pixman_box32_t> rects, std::vector<pixman_box32_t>& out) {
    out.clear();
    if (rects.empty())
        return;

    out.reserve(rects.size());
    if (rects.size() == 1) {
        const auto& r = rects[0];
        if (r.x2 > r.x1 && r.y2 > r.y1)
            out.push_back(r);
        return;
    }

    static constexpr size_t STACK_CAP = 64;
    std::array<size_t, STACK_CAP> activeStack{};
    std::array<size_t, STACK_CAP> nextStack{};
    std::vector<size_t>           activeHeap;
    std::vector<size_t>           nextHeap;
    size_t                        activeCount = 0;
    bool                          activeOnHeap = false;
    int32_t                       prevY2       = std::numeric_limits<int32_t>::min();

    size_t                        i = 0;
    const size_t                  n = rects.size();
    while (i < n) {
        const int32_t bandY1  = rects[i].y1;
        const int32_t bandY2  = rects[i].y2;
        size_t        bandEnd = i + 1;
        while (bandEnd < n && rects[bandEnd].y1 == bandY1 && rects[bandEnd].y2 == bandY2)
            ++bandEnd;

        if (bandY2 <= bandY1) {
            i = bandEnd;
            continue;
        }

        if (bandY1 != prevY2) {
            activeCount  = 0;
            activeOnHeap = false;
        }

        const size_t* activePtr  = activeOnHeap ? activeHeap.data() : activeStack.data();
        const size_t  bandLen    = bandEnd - i;
        const bool    nextOnHeap = bandLen > STACK_CAP;
        if (nextOnHeap) {
            nextHeap.clear();
            nextHeap.reserve(bandLen);
        }
        size_t nextCount = 0;
        size_t a         = 0;

        for (size_t j = i; j < bandEnd; ++j) {
            const auto& cur = rects[j];
            if (cur.x2 <= cur.x1)
                continue;

            while (a < activeCount && out[activePtr[a]].x1 < cur.x1)
                ++a;

            size_t outIdx = 0;
            if (a < activeCount && out[activePtr[a]].x1 == cur.x1 && out[activePtr[a]].x2 == cur.x2) {
                outIdx        = activePtr[a];
                out[outIdx].y2 = cur.y2;
                ++a;
            } else {
                outIdx = out.size();
                out.push_back(cur);
            }

            if (nextOnHeap)
                nextHeap.push_back(outIdx);
            else
                nextStack[nextCount++] = outIdx;
        }

        if (nextOnHeap) {
            activeHeap.swap(nextHeap);
            activeCount  = activeHeap.size();
            activeOnHeap = true;
        } else {
            activeStack  = nextStack;
            activeCount  = nextCount;
            activeOnHeap = false;
        }

        prevY2 = bandY2;
        i      = bandEnd;
    }
}

void Render::GL::compressBands(const CRegion& region, std::vector<pixman_box32_t>& out) {
    int                   rectsNum = 0;
    const pixman_box32_t* rects    = pixman_region32_rectangles(region.pixman(), &rectsNum);
    if (rectsNum <= 0) {
        out.clear();
        return;
    }
    compressBands(std::span<const pixman_box32_t>{rects, sc<size_t>(rectsNum)}, out);
}

static inline void loadGLProc(void* pProc, const char* name) {
    void* proc = rc<void*>(eglGetProcAddress(name));
    if (proc == nullptr) {
        LOG(Log::CRIT, "[Tracy GPU Profiling] eglGetProcAddress({}) failed", name);
        abort();
    }
    *sc<void**>(pProc) = proc;
}

static enum Hyprutils::CLI::eLogLevel eglLogToLevel(EGLint type) {
    switch (type) {
        case EGL_DEBUG_MSG_CRITICAL_KHR: return Log::CRIT;
        case EGL_DEBUG_MSG_ERROR_KHR: return Log::ERR;
        case EGL_DEBUG_MSG_WARN_KHR: return Log::WARN;
        case EGL_DEBUG_MSG_INFO_KHR: return Log::DEBUG;
        default: return Log::DEBUG;
    }
}

static const char* eglErrorToString(EGLint error) {
    switch (error) {
        case EGL_SUCCESS: return "EGL_SUCCESS";
        case EGL_NOT_INITIALIZED: return "EGL_NOT_INITIALIZED";
        case EGL_BAD_ACCESS: return "EGL_BAD_ACCESS";
        case EGL_BAD_ALLOC: return "EGL_BAD_ALLOC";
        case EGL_BAD_ATTRIBUTE: return "EGL_BAD_ATTRIBUTE";
        case EGL_BAD_CONTEXT: return "EGL_BAD_CONTEXT";
        case EGL_BAD_CONFIG: return "EGL_BAD_CONFIG";
        case EGL_BAD_CURRENT_SURFACE: return "EGL_BAD_CURRENT_SURFACE";
        case EGL_BAD_DISPLAY: return "EGL_BAD_DISPLAY";
        case EGL_BAD_DEVICE_EXT: return "EGL_BAD_DEVICE_EXT";
        case EGL_BAD_SURFACE: return "EGL_BAD_SURFACE";
        case EGL_BAD_MATCH: return "EGL_BAD_MATCH";
        case EGL_BAD_PARAMETER: return "EGL_BAD_PARAMETER";
        case EGL_BAD_NATIVE_PIXMAP: return "EGL_BAD_NATIVE_PIXMAP";
        case EGL_BAD_NATIVE_WINDOW: return "EGL_BAD_NATIVE_WINDOW";
        case EGL_CONTEXT_LOST: return "EGL_CONTEXT_LOST";
    }
    return "Unknown";
}

static void eglLog(EGLenum error, const char* command, EGLint type, EGLLabelKHR thread, EGLLabelKHR obj, const char* msg) {
    LOG(eglLogToLevel(type), "[EGL] Command {} errored out with {} (0x{}): {}", command, eglErrorToString(error), error, msg);
}

static int openRenderNode(int drmFd) {
    auto renderName = drmGetRenderDeviceNameFromFd(drmFd);
    if (!renderName) {
        // This can happen on split render/display platforms, fallback to
        // primary node
        renderName = drmGetPrimaryDeviceNameFromFd(drmFd);
        if (!renderName) {
            LOG(Log::ERR, "drmGetPrimaryDeviceNameFromFd failed");
            return -1;
        }
        LOG(Log::DEBUG, "DRM dev {} has no render node, falling back to primary", renderName);

        drmVersion* render_version = drmGetVersion(drmFd);
        if (render_version && render_version->name) {
            LOG(Log::DEBUG, "DRM dev versionName {}", render_version->name);
            if (strcmp(render_version->name, "evdi") == 0) {
                free(renderName); // NOLINT(cppcoreguidelines-no-malloc)
                renderName = strdup("/dev/dri/card0");
            }
            drmFreeVersion(render_version);
        }
    }

    LOG(Log::DEBUG, "openRenderNode got drm device {}", renderName);

    int renderFD = open(renderName, O_RDWR | O_CLOEXEC);
    if (renderFD < 0)
        LOG(Log::ERR, "openRenderNode failed to open drm device {}", renderName);

    free(renderName); // NOLINT(cppcoreguidelines-no-malloc)
    return renderFD;
}

static ShaderFeatureFlags globalFeatures(CRenderContext& ctx) {
    return ctx.m_data.pMonitor && ctx.m_data.pMonitor->needsUnmodifiedCopy() && ctx.m_data.currentFB->getMirrorTexture() ? SH_FEAT_MIRROR : SH_FEAT_UNKNOWN;
}

void CHyprOpenGLImpl::initEGL(bool gbm) {
    std::vector<EGLint> attrs;
    if (m_exts.KHR_display_reference) {
        attrs.push_back(EGL_TRACK_REFERENCES_KHR);
        attrs.push_back(EGL_TRUE);
    }

    attrs.push_back(EGL_NONE);

    m_eglDisplay = m_proc.eglGetPlatformDisplayEXT(gbm ? EGL_PLATFORM_GBM_KHR : EGL_PLATFORM_DEVICE_EXT, gbm ? m_gbmDevice : m_eglDevice, attrs.data());
    if (m_eglDisplay == EGL_NO_DISPLAY)
        RASSERT(false, "EGL: failed to create a platform display");

    attrs.clear();

    EGLint major, minor;
    if (eglInitialize(m_eglDisplay, &major, &minor) == EGL_FALSE)
        RASSERT(false, "EGL: failed to initialize a platform display");

    const std::string EGLEXTENSIONS = eglQueryString(m_eglDisplay, EGL_EXTENSIONS);

    m_exts.IMG_context_priority               = EGLEXTENSIONS.contains("IMG_context_priority");
    m_exts.EXT_create_context_robustness      = EGLEXTENSIONS.contains("EXT_create_context_robustness");
    m_exts.EXT_image_dma_buf_import           = EGLEXTENSIONS.contains("EXT_image_dma_buf_import");
    m_exts.EXT_image_dma_buf_import_modifiers = EGLEXTENSIONS.contains("EXT_image_dma_buf_import_modifiers");
    m_exts.KHR_context_flush_control          = EGLEXTENSIONS.contains("EGL_KHR_context_flush_control");

    if (m_exts.IMG_context_priority) {
        LOG(Log::DEBUG, "EGL: IMG_context_priority supported, requesting high");
        attrs.push_back(EGL_CONTEXT_PRIORITY_LEVEL_IMG);
        attrs.push_back(EGL_CONTEXT_PRIORITY_HIGH_IMG);
    }

    if (m_exts.EXT_create_context_robustness) {
        LOG(Log::DEBUG, "EGL: EXT_create_context_robustness supported, requesting lose on reset");
        attrs.push_back(EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT);
        attrs.push_back(EGL_LOSE_CONTEXT_ON_RESET_EXT);
    }

    if (m_exts.KHR_context_flush_control) {
        LOG(Log::DEBUG, "EGL: Using KHR_context_flush_control");
        attrs.push_back(EGL_CONTEXT_RELEASE_BEHAVIOR_KHR);
        attrs.push_back(EGL_CONTEXT_RELEASE_BEHAVIOR_NONE_KHR); // or _FLUSH_KHR
    }

    auto attrsNoVer = attrs;

    attrs.push_back(EGL_CONTEXT_MAJOR_VERSION);
    attrs.push_back(3);
    attrs.push_back(EGL_CONTEXT_MINOR_VERSION);
    attrs.push_back(2);
    attrs.push_back(EGL_NONE);

    m_eglContext = eglCreateContext(m_eglDisplay, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs.data());
    if (m_eglContext == EGL_NO_CONTEXT) {
        LOG(Log::WARN, "EGL: Failed to create a context with GLES3.2, retrying 3.0");

        attrs = attrsNoVer;
        attrs.push_back(EGL_CONTEXT_MAJOR_VERSION);
        attrs.push_back(3);
        attrs.push_back(EGL_CONTEXT_MINOR_VERSION);
        attrs.push_back(0);
        attrs.push_back(EGL_NONE);

        m_eglContext        = eglCreateContext(m_eglDisplay, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs.data());
        m_eglContextVersion = EGL_CONTEXT_GLES_3_0;

        if (m_eglContext == EGL_NO_CONTEXT)
            RASSERT(false, "EGL: failed to create a context with either GLES3.2 or 3.0");
    }

    if (m_exts.IMG_context_priority) {
        EGLint priority = EGL_CONTEXT_PRIORITY_MEDIUM_IMG;
        eglQueryContext(m_eglDisplay, m_eglContext, EGL_CONTEXT_PRIORITY_LEVEL_IMG, &priority);
        if (priority != EGL_CONTEXT_PRIORITY_HIGH_IMG)
            LOG(Log::ERR, "EGL: Failed to obtain a high priority context");
        else
            LOG(Log::DEBUG, "EGL: Got a high priority context");
    }

    eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, m_eglContext);
    m_lastScissorBox  = {};
    m_scissorBoxValid = false;
}

static bool drmDeviceHasName(const drmDevice* device, const std::string& name) {
    for (size_t i = 0; i < DRM_NODE_MAX; i++) {
        if (!(device->available_nodes & (1 << i)))
            continue;

        if (device->nodes[i] == name)
            return true;
    }
    return false;
}

EGLDeviceEXT CHyprOpenGLImpl::eglDeviceFromDRMFD(int drmFD) {
    EGLint nDevices = 0;
    if (!m_proc.eglQueryDevicesEXT(0, nullptr, &nDevices)) {
        LOG(Log::ERR, "eglDeviceFromDRMFD: eglQueryDevicesEXT failed");
        return EGL_NO_DEVICE_EXT;
    }

    if (nDevices <= 0) {
        LOG(Log::ERR, "eglDeviceFromDRMFD: no devices");
        return EGL_NO_DEVICE_EXT;
    }

    std::vector<EGLDeviceEXT> devices;
    devices.resize(nDevices);

    if (!m_proc.eglQueryDevicesEXT(nDevices, devices.data(), &nDevices)) {
        LOG(Log::ERR, "eglDeviceFromDRMFD: eglQueryDevicesEXT failed (2)");
        return EGL_NO_DEVICE_EXT;
    }

    drmDevice* drmDev = nullptr;
    if (int ret = drmGetDevice(drmFD, &drmDev); ret < 0) {
        LOG(Log::ERR, "eglDeviceFromDRMFD: drmGetDevice failed");
        return EGL_NO_DEVICE_EXT;
    }

    for (auto const& d : devices) {
        auto devName = m_proc.eglQueryDeviceStringEXT(d, EGL_DRM_DEVICE_FILE_EXT);
        if (!devName)
            continue;

        if (drmDeviceHasName(drmDev, devName)) {
            LOG(Log::DEBUG, "eglDeviceFromDRMFD: Using device {}", devName);
            drmFreeDevice(&drmDev);
            return d;
        }
    }

    drmFreeDevice(&drmDev);
    LOG(Log::DEBUG, "eglDeviceFromDRMFD: No drm devices found");
    return EGL_NO_DEVICE_EXT;
}

void CHyprOpenGLImpl::addLastPressToHistory(const Vector2D& pos, bool killing, bool touch) {
    // shift the new pos and time in
    std::ranges::rotate(m_pressedHistoryPositions, m_pressedHistoryPositions.end() - 1);
    m_pressedHistoryPositions[0] = pos;

    std::ranges::rotate(m_pressedHistoryTimers, m_pressedHistoryTimers.end() - 1);
    m_pressedHistoryTimers[0].reset();

    // shift killed flag in
    m_pressedHistoryKilled <<= 1;
    m_pressedHistoryKilled |= killing ? 1 : 0;
#if POINTER_PRESSED_HISTORY_LENGTH < 32
    m_pressedHistoryKilled &= (1U << POINTER_PRESSED_HISTORY_LENGTH) - 1;
#endif

    // shift touch flag in
    m_pressedHistoryTouched <<= 1;
    m_pressedHistoryTouched |= touch ? 1 : 0;
#if POINTER_PRESSED_HISTORY_LENGTH < 32
    m_pressedHistoryTouched &= (1U << POINTER_PRESSED_HISTORY_LENGTH) - 1;
#endif
}

CHyprOpenGLImpl::CHyprOpenGLImpl() : m_drmFD(Core::compositor()->m_drmRenderNode.fd >= 0 ? Core::compositor()->m_drmRenderNode.fd : Core::compositor()->m_drm.fd) {
    const std::string EGLEXTENSIONS = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);

    LOG(Log::DEBUG, "Supported EGL global extensions: ({}) {}", std::ranges::count(EGLEXTENSIONS, ' '), EGLEXTENSIONS);

    m_exts.KHR_display_reference = EGLEXTENSIONS.contains("KHR_display_reference");

    loadGLProc(&m_proc.glEGLImageTargetRenderbufferStorageOES, "glEGLImageTargetRenderbufferStorageOES");
    loadGLProc(&m_proc.eglCreateImageKHR, "eglCreateImageKHR");
    loadGLProc(&m_proc.eglDestroyImageKHR, "eglDestroyImageKHR");
    loadGLProc(&m_proc.eglQueryDmaBufFormatsEXT, "eglQueryDmaBufFormatsEXT");
    loadGLProc(&m_proc.eglQueryDmaBufModifiersEXT, "eglQueryDmaBufModifiersEXT");
    loadGLProc(&m_proc.glEGLImageTargetTexture2DOES, "glEGLImageTargetTexture2DOES");
    loadGLProc(&m_proc.eglDebugMessageControlKHR, "eglDebugMessageControlKHR");
    loadGLProc(&m_proc.eglGetPlatformDisplayEXT, "eglGetPlatformDisplayEXT");
    loadGLProc(&m_proc.eglCreateSyncKHR, "eglCreateSyncKHR");
    loadGLProc(&m_proc.eglDestroySyncKHR, "eglDestroySyncKHR");
    loadGLProc(&m_proc.eglDupNativeFenceFDANDROID, "eglDupNativeFenceFDANDROID");
    loadGLProc(&m_proc.eglWaitSyncKHR, "eglWaitSyncKHR");

    RASSERT(m_proc.eglCreateSyncKHR, "Display driver doesn't support eglCreateSyncKHR");
    RASSERT(m_proc.eglDupNativeFenceFDANDROID, "Display driver doesn't support eglDupNativeFenceFDANDROID");
    RASSERT(m_proc.eglWaitSyncKHR, "Display driver doesn't support eglWaitSyncKHR");

    if (EGLEXTENSIONS.contains("EGL_EXT_device_base") || EGLEXTENSIONS.contains("EGL_EXT_device_enumeration"))
        loadGLProc(&m_proc.eglQueryDevicesEXT, "eglQueryDevicesEXT");

    if (EGLEXTENSIONS.contains("EGL_EXT_device_base") || EGLEXTENSIONS.contains("EGL_EXT_device_query")) {
        loadGLProc(&m_proc.eglQueryDeviceStringEXT, "eglQueryDeviceStringEXT");
        loadGLProc(&m_proc.eglQueryDisplayAttribEXT, "eglQueryDisplayAttribEXT");
    }

    static const auto GLDEBUG = CConfigValue<Config::BOOL>("debug:gl_debugging");
    if (EGLEXTENSIONS.contains("EGL_KHR_debug") && *GLDEBUG) {
        loadGLProc(&m_proc.eglDebugMessageControlKHR, "eglDebugMessageControlKHR");
        static const EGLAttrib debugAttrs[] = {
            EGL_DEBUG_MSG_CRITICAL_KHR, EGL_TRUE, EGL_DEBUG_MSG_ERROR_KHR, EGL_TRUE, EGL_DEBUG_MSG_WARN_KHR, EGL_TRUE, EGL_DEBUG_MSG_INFO_KHR, EGL_TRUE, EGL_NONE,
        };
        m_proc.eglDebugMessageControlKHR(::eglLog, debugAttrs);
    }

    RASSERT(eglBindAPI(EGL_OPENGL_ES_API) != EGL_FALSE, "Couldn't bind to EGL's opengl ES API. This means your gpu driver f'd up. This is not a hyprland issue.");

    bool success = false;
    if (EGLEXTENSIONS.contains("EXT_platform_device") || !m_proc.eglQueryDevicesEXT || !m_proc.eglQueryDeviceStringEXT) {
        m_eglDevice = eglDeviceFromDRMFD(m_drmFD);

        if (m_eglDevice != EGL_NO_DEVICE_EXT) {
            success = true;
            initEGL(false);
        }
    }

    if (!success) {
        LOG(Log::WARN, "EGL: EXT_platform_device or EGL_EXT_device_query not supported, using gbm");
        if (EGLEXTENSIONS.contains("KHR_platform_gbm")) {
            success = true;
            m_gbmFD = CFileDescriptor{openRenderNode(m_drmFD)};
            if (!m_gbmFD.isValid())
                RASSERT(false, "Couldn't open a gbm fd");

            m_gbmDevice = gbm_create_device(m_gbmFD.get());
            if (!m_gbmDevice)
                RASSERT(false, "Couldn't open a gbm device");

            initEGL(true);
        }
    }

    RASSERT(success, "EGL does not support KHR_platform_gbm or EXT_platform_device, this is an issue with your gpu driver.");

    auto* const EXTENSIONS = rc<const char*>(glGetString(GL_EXTENSIONS));
    RASSERT(EXTENSIONS, "Couldn't retrieve openGL extensions!");

    m_extensions = EXTENSIONS;

    LOG(Log::DEBUG, "Creating the Hypr OpenGL Renderer!");
    LOG(Log::DEBUG, "Using: {}", rc<const char*>(glGetString(GL_VERSION)));
    LOG(Log::DEBUG, "Vendor: {}", rc<const char*>(glGetString(GL_VENDOR)));
    LOG(Log::DEBUG, "Renderer: {}", rc<const char*>(glGetString(GL_RENDERER)));
    LOG(Log::DEBUG, "Supported extensions: ({}) {}", std::ranges::count(m_extensions, ' '), m_extensions);

    m_exts.EXT_read_format_bgra         = m_extensions.contains("GL_EXT_read_format_bgra");
    m_exts.EXT_color_buffer_half_float  = m_extensions.contains("GL_EXT_color_buffer_half_float") || m_extensions.contains("GL_EXT_color_buffer_float");
    m_exts.OES_EGL_image_external_essl3 = m_extensions.contains("GL_OES_EGL_image_external_essl3");
    if (m_extensions.contains("GL_EXT_window_rectangles")) {
        loadGLProc(&m_proc.glWindowRectanglesEXT, "glWindowRectanglesEXT");
        if (m_proc.glWindowRectanglesEXT) {
            GLint maxRects = 0;
            glGetIntegerv(GL_MAX_WINDOW_RECTANGLES_EXT, &maxRects);
            if (maxRects >= 2) {
                m_exts.EXT_window_rectangles = true;
                m_maxWindowRectangles        = std::min<int>(maxRects, 32);
                m_windowRects.resize(sc<size_t>(m_maxWindowRectangles) * 4);
                LOG(Log::DEBUG, "GL_EXT_window_rectangles enabled (max {} rects per draw)", m_maxWindowRectangles);
            }
        }
    }

    m_gpuTimer.init(m_extensions);
    m_shaderPrewarmer.init(m_extensions);

    RASSERT(m_extensions.contains("GL_EXT_texture_format_BGRA8888"), "GL_EXT_texture_format_BGRA8888 support by the GPU driver is required");

    if (!m_exts.EXT_read_format_bgra)
        LOG(Log::WARN, "Your GPU does not support GL_EXT_read_format_bgra, this may cause issues with texture importing");
    if (!m_exts.EXT_image_dma_buf_import || !m_exts.EXT_image_dma_buf_import_modifiers)
        LOG(Log::WARN, "Your GPU does not support DMABUFs, this will possibly cause issues and will take a hit on the performance.");

    const std::string EGLEXTENSIONS_DISPLAY = eglQueryString(m_eglDisplay, EGL_EXTENSIONS);

    LOG(Log::DEBUG, "Supported EGL display extensions: ({}) {}", std::ranges::count(EGLEXTENSIONS_DISPLAY, ' '), EGLEXTENSIONS_DISPLAY);

#if defined(__linux__)
    m_exts.EGL_ANDROID_native_fence_sync_ext = EGLEXTENSIONS_DISPLAY.contains("EGL_ANDROID_native_fence_sync");

    if (!m_exts.EGL_ANDROID_native_fence_sync_ext)
        LOG(Log::WARN, "Your GPU does not support explicit sync via the EGL_ANDROID_native_fence_sync extension.");
#else
    m_exts.EGL_ANDROID_native_fence_sync_ext = false;
    LOG(Log::WARN, "Forcefully disabling explicit sync: BSD is missing support for proper timeline export");
#endif

#ifdef USE_TRACY_GPU

    loadGLProc(&glQueryCounter, "glQueryCounterEXT");
    loadGLProc(&glGetQueryObjectiv, "glGetQueryObjectivEXT");
    loadGLProc(&glGetQueryObjectui64v, "glGetQueryObjectui64vEXT");

#endif

    TRACY_GPU_CONTEXT;

    initDRMFormats();

    RASSERT(eglMakeCurrent(m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT), "Couldn't unset current EGL!");

    m_listeners.mouseButton = Event::bus()->m_events.input.mouse.button.listen([this](IPointer::SButtonEvent e, Event::SCallbackInfo&) {
        if (e.state != WL_POINTER_BUTTON_STATE_PRESSED)
            return;

        addLastPressToHistory(Pointer::mgr()->untransformedPosition(), Input::mgr()->getClickMode() == CLICKMODE_KILL, false);
    });

    m_listeners.touchDown = Event::bus()->m_events.input.touch.down.listen([this](ITouch::SDownEvent e, Event::SCallbackInfo&) {
        auto PMONITOR = State::monitorState()->query().name(!e.device->m_boundOutput.empty() ? e.device->m_boundOutput : "").run();

        PMONITOR = PMONITOR ? PMONITOR : Desktop::focusState()->monitor();

        const auto TOUCH_COORDS = PMONITOR->m_position + (e.pos * PMONITOR->m_size);

        addLastPressToHistory(TOUCH_COORDS, Input::mgr()->getClickMode() == CLICKMODE_KILL, true);
    });

    m_finalScreenShader = makeShared<CShader>();

    m_shaderCompilerReleaseTimer = makeShared<EventLoop::CEventLoopTimer>(
        std::nullopt,
        [this](SP<EventLoop::CEventLoopTimer> self, void* data) {
            // lets the driver free its compiler state (e.g. mesa's GLSL builtins), it's rebuilt on the next compile
            makeEGLCurrent();
            glReleaseShaderCompiler();
        },
        nullptr);
    EventLoop::mgr()->addTimer(m_shaderCompilerReleaseTimer);

    m_idleVramTrimTimer = makeShared<EventLoop::CEventLoopTimer>(
        std::nullopt,
        [](SP<EventLoop::CEventLoopTimer>, void*) {
            if (Render::renderer())
                Render::renderer()->trimIdleVram(nullptr, false);
        },
        nullptr);
    EventLoop::mgr()->addTimer(m_idleVramTrimTimer);
}

CHyprOpenGLImpl::~CHyprOpenGLImpl() {
    m_shaderPrewarmer.shutdown();
    if (m_shaderCompilerReleaseTimer && EventLoop::mgr())
        EventLoop::mgr()->removeTimer(m_shaderCompilerReleaseTimer);
    if (m_idleVramTrimTimer && EventLoop::mgr())
        EventLoop::mgr()->removeTimer(m_idleVramTrimTimer);

    // created by initShaders()
    Render::shaderLoader().reset();

    m_monitorBGFBs.clear();
    releaseLiquidScratchFBs(*this);
    SelfFramedProbe::cleanup();
    LayerAlphaMask::cleanup();
    WindowOpaqueProbe::cleanup();
    if (m_eglDisplay && m_eglContext != EGL_NO_CONTEXT) {
        makeEGLCurrent();
        m_shadowNinePatchCache.clear(this);
        if (m_liquidLinearSampler) {
            glDeleteSamplers(1, &m_liquidLinearSampler);
            m_liquidLinearSampler = 0;
        }
        if (m_sharedQuadVao) {
            glDeleteVertexArrays(1, &m_sharedQuadVao);
            m_sharedQuadVao = 0;
        }
        if (m_sharedQuadVbo) {
            glDeleteBuffers(1, &m_sharedQuadVbo);
            m_sharedQuadVbo = 0;
        }
        if (m_sharedUvVao) {
            glDeleteVertexArrays(1, &m_sharedUvVao);
            m_sharedUvVao = 0;
        }
        if (m_sharedUvVbo) {
            glDeleteBuffers(1, &m_sharedUvVbo);
            m_sharedUvVbo = 0;
        }
        m_boundVao = 0;
    }

    if (m_eglDisplay && m_eglContext != EGL_NO_CONTEXT)
        eglDestroyContext(m_eglDisplay, m_eglContext);
    m_lastScissorBox  = {};
    m_scissorBoxValid = false;

    if (m_eglDisplay)
        eglTerminate(m_eglDisplay);

    eglReleaseThread();

    if (m_gbmDevice)
        gbm_device_destroy(m_gbmDevice);
}

std::optional<std::vector<uint64_t>> CHyprOpenGLImpl::getModsForFormat(EGLint format) {
    // TODO: return std::expected when clang supports it

    if (!m_exts.EXT_image_dma_buf_import_modifiers)
        return std::nullopt;

    EGLint len = 0;
    if (!m_proc.eglQueryDmaBufModifiersEXT(m_eglDisplay, format, 0, nullptr, nullptr, &len)) {
        LOG(Log::ERR, "EGL: Failed to query mods");
        return std::nullopt;
    }

    if (len <= 0)
        return std::vector<uint64_t>{};

    std::vector<uint64_t>   mods;
    std::vector<EGLBoolean> external;

    mods.resize(len);
    external.resize(len);

    if (!m_proc.eglQueryDmaBufModifiersEXT(m_eglDisplay, format, len, mods.data(), external.data(), &len)) {
        const auto err = eglGetError();
        LOG(Log::ERR, "EGL: Failed to query mods (2) for format 0x{:x}, eglGetError: 0x{:x}", format, err);
        return std::nullopt;
    }

    std::vector<uint64_t> result;
    // reserve number of elements to avoid reallocations
    result.reserve(mods.size());

    // yuv is always sampled externally, so external-only modifiers are fine for it
    const bool ALLOW_EXTERNAL = NFormatUtils::isFormatYUV(format);

    bool       linearIsExternal = false;
    for (size_t i = 0; i < std::min(mods.size(), external.size()); ++i) {
        if (external[i] && !ALLOW_EXTERNAL) {
            if (mods[i] == DRM_FORMAT_MOD_LINEAR)
                linearIsExternal = true;
            continue;
        }

        result.push_back(mods[i]);
    }

    // if the driver doesn't mark linear as external, add it. It's allowed unless the driver says otherwise. (e.g. nvidia)
    if (!linearIsExternal && std::ranges::find(mods, DRM_FORMAT_MOD_LINEAR) == mods.end())
        result.push_back(DRM_FORMAT_MOD_LINEAR);

    return result;
}

void CHyprOpenGLImpl::initDRMFormats() {
    const auto DISABLE_MODS = Env::envEnabled("HYPRLAND_EGL_NO_MODIFIERS");
    if (DISABLE_MODS)
        LOG(Log::WARN, "HYPRLAND_EGL_NO_MODIFIERS set, disabling modifiers");

    if (!m_exts.EXT_image_dma_buf_import) {
        LOG(Log::ERR, "EGL: No dmabuf import, DMABufs will not work.");
        return;
    }

    std::vector<EGLint> formats;

    if (!m_exts.EXT_image_dma_buf_import_modifiers || !m_proc.eglQueryDmaBufFormatsEXT) {
        formats.push_back(DRM_FORMAT_ARGB8888);
        formats.push_back(DRM_FORMAT_XRGB8888);
        LOG(Log::WARN, "EGL: No mod support");
    } else {
        EGLint len = 0;
        if (!m_proc.eglQueryDmaBufFormatsEXT(m_eglDisplay, 0, nullptr, &len)) {
            const auto err = eglGetError();
            LOG(Log::ERR, "EGL: Failed to query formats, eglGetError: 0x{:x}", err);
            return;
        }
        formats.resize(len);
        if (!m_proc.eglQueryDmaBufFormatsEXT(m_eglDisplay, len, formats.data(), &len)) {
            const auto err = eglGetError();
            LOG(Log::ERR, "EGL: Failed to query formats (2), eglGetError: 0x{:x}", err);
            return;
        }
    }

    if (formats.empty()) {
        LOG(Log::ERR, "EGL: Failed to get formats, DMABufs will not work.");
        return;
    }

    LOG(Log::DEBUG, "Supported DMA-BUF formats:");

    std::vector<SDRMFormat> dmaFormats;
    // reserve number of elements to avoid reallocations
    dmaFormats.reserve(formats.size());

    for (auto const& fmt : formats) {
        // YUV can only be sampled externally
        if (NFormatUtils::isFormatYUV(fmt) && !m_exts.OES_EGL_image_external_essl3)
            continue;

        std::vector<uint64_t> mods;
        if (!DISABLE_MODS) {
            auto ret = getModsForFormat(fmt);
            if (!ret.has_value())
                continue;

            mods = *ret;
        } else
            mods = {DRM_FORMAT_MOD_LINEAR};

        m_hasModifiers = m_hasModifiers || !mods.empty();

        // EGL can always do implicit modifiers.
        mods.push_back(DRM_FORMAT_MOD_INVALID);

        std::vector<std::pair<uint64_t, std::string>> modifierData;
        // reserve number of elements to avoid reallocations
        modifierData.reserve(mods.size());

        auto fmtName = drmGetFormatName(fmt);
        LOG(Log::DEBUG, "EGL: GPU Supports Format {} (0x{:x})", fmtName ? fmtName : "?unknown?", fmt);
        for (auto const& mod : mods) {
            auto modName = drmGetFormatModifierName(mod);
            modifierData.emplace_back(mod, modName ? modName : "?unknown?");
            free(modName); // NOLINT(cppcoreguidelines-no-malloc)
        }
        free(fmtName); // NOLINT(cppcoreguidelines-no-malloc)

        auto modRank = [](const std::pair<uint64_t, std::string>& m) -> int {
            if (m.first == DRM_FORMAT_MOD_INVALID)
                return 3;
            if (m.first == DRM_FORMAT_MOD_LINEAR)
                return 2;
            if (m.second.contains("DCC"))
                return 1;
            return 0;
        };
        std::ranges::stable_sort(modifierData, [&](const auto& a, const auto& b) { return modRank(a) < modRank(b); });

        mods.clear();
        for (auto const& [m, name] : modifierData) {
            LOG(Log::DEBUG, "EGL: | with modifier {} (0x{:x})", name, m);
            mods.emplace_back(m);
        }

        dmaFormats.push_back(SDRMFormat{
            .drmFormat = fmt,
            .modifiers = std::move(mods),
        });
    }

    LOG(Log::DEBUG, "EGL: {} formats found in total. Some modifiers may be omitted as they are external-only.", dmaFormats.size());

    if (dmaFormats.empty())
        LOG(Log::WARN, "EGL: WARNING: No dmabuf formats were found, dmabuf will be disabled. This will degrade performance, but is most likely a driver issue or a very old GPU.");

    m_drmFormats = dmaFormats;

    // FP16 needs both a half float renderable color buffer and the drm format
    m_fp16Supported = m_exts.EXT_color_buffer_half_float && std::ranges::any_of(m_drmFormats, [](const auto& fmt) { return fmt.drmFormat == DRM_FORMAT_ABGR16161616F; });

    if (!m_fp16Supported)
        LOG(Log::WARN, "Your GPU does not support rendering to FP16 buffers, some effects and CM settings might be unavailable.");
}

static std::vector<std::pair<EGLint, EGLint>> yuvHints(const SColorRepresentation& representation) {
    std::vector<std::pair<EGLint, EGLint>> hints;

    switch (representation.coefficients) {
        case CM_YCBCR_COEFFICIENTS_BT601: hints.emplace_back(EGL_YUV_COLOR_SPACE_HINT_EXT, EGL_ITU_REC601_EXT); break;
        case CM_YCBCR_COEFFICIENTS_BT709: hints.emplace_back(EGL_YUV_COLOR_SPACE_HINT_EXT, EGL_ITU_REC709_EXT); break;
        case CM_YCBCR_COEFFICIENTS_BT2020: hints.emplace_back(EGL_YUV_COLOR_SPACE_HINT_EXT, EGL_ITU_REC2020_EXT); break;
        case CM_YCBCR_COEFFICIENTS_UNSET: break;
    }

    switch (representation.range) {
        case CM_YCBCR_RANGE_FULL: hints.emplace_back(EGL_SAMPLE_RANGE_HINT_EXT, EGL_YUV_FULL_RANGE_EXT); break;
        case CM_YCBCR_RANGE_LIMITED: hints.emplace_back(EGL_SAMPLE_RANGE_HINT_EXT, EGL_YUV_NARROW_RANGE_EXT); break;
        case CM_YCBCR_RANGE_UNSET: break;
    }

    if (representation.chromaLocation == CM_CHROMA_LOCATION_UNSET)
        return hints;

    // horizontally, types 0, 2 and 4 are cosited, 1, 3 and 5 are at the midpoint.
    // vertically, types 0 and 1 are at the midpoint, 2 and 3 are cosited, 4 and 5 sit at 1.0, which EGL can't express.
    const int TYPE = representation.chromaLocation - CM_CHROMA_LOCATION_TYPE_0;
    hints.emplace_back(EGL_YUV_CHROMA_HORIZONTAL_SITING_HINT_EXT, TYPE % 2 == 0 ? EGL_YUV_CHROMA_SITING_0_EXT : EGL_YUV_CHROMA_SITING_0_5_EXT);

    if (TYPE < 4)
        hints.emplace_back(EGL_YUV_CHROMA_VERTICAL_SITING_HINT_EXT, TYPE < 2 ? EGL_YUV_CHROMA_SITING_0_5_EXT : EGL_YUV_CHROMA_SITING_0_EXT);

    return hints;
}

EGLImageKHR CHyprOpenGLImpl::createEGLImage(const Aquamarine::SDMABUFAttrs& attrs, const SColorRepresentation& representation) {
    std::array<EGLint, 64> attribs;
    size_t                 idx = 0;

    attribs[idx++] = EGL_WIDTH;
    attribs[idx++] = attrs.size.x;
    attribs[idx++] = EGL_HEIGHT;
    attribs[idx++] = attrs.size.y;
    attribs[idx++] = EGL_LINUX_DRM_FOURCC_EXT;
    attribs[idx++] = attrs.format;

    struct {
        EGLint fd;
        EGLint offset;
        EGLint pitch;
        EGLint modlo;
        EGLint modhi;
    } attrNames[4] = {
        {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
        {EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
        {EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
        {EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT}};

    for (int i = 0; i < attrs.planes; ++i) {
        attribs[idx++] = attrNames[i].fd;
        attribs[idx++] = attrs.fds[i];
        attribs[idx++] = attrNames[i].offset;
        attribs[idx++] = attrs.offsets[i];
        attribs[idx++] = attrNames[i].pitch;
        attribs[idx++] = attrs.strides[i];

        if (m_hasModifiers && attrs.modifier != DRM_FORMAT_MOD_INVALID) {
            attribs[idx++] = attrNames[i].modlo;
            attribs[idx++] = sc<uint32_t>(attrs.modifier & 0xFFFFFFFF);
            attribs[idx++] = attrNames[i].modhi;
            attribs[idx++] = sc<uint32_t>(attrs.modifier >> 32);
        }
    }

    if (NFormatUtils::isFormatYUV(attrs.format)) {
        for (const auto& [name, value] : yuvHints(representation)) {
            attribs[idx++] = name;
            attribs[idx++] = value;
        }
    }

    attribs[idx++] = EGL_IMAGE_PRESERVED_KHR;
    attribs[idx++] = EGL_TRUE;
    attribs[idx++] = EGL_NONE;

    RASSERT(idx <= attribs.size(), "createEglImage: attribs array out of bounds.");

    EGLImageKHR image = m_proc.eglCreateImageKHR(m_eglDisplay, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs.data());
    if (image == EGL_NO_IMAGE_KHR) {
        LOG(Log::ERR, "EGL: EGLCreateImageKHR failed: {}", eglGetError());
        return EGL_NO_IMAGE_KHR;
    }

    return image;
}

// glGetGraphicsResetStatus drains the GL command queues on some drivers (e.g. mesa's glthread + threaded context),
// so callers throttle it to error paths and periodic checks instead of every frame.
void CHyprOpenGLImpl::checkResetStatus() {
    if (m_eglContext == EGL_NO_CONTEXT)
        return;

    const GLenum RESETSTATUS = glGetGraphicsResetStatus();
    if (RESETSTATUS == GL_NO_ERROR)
        return;

    std::string errStr = "";
    switch (RESETSTATUS) {
        case GL_GUILTY_CONTEXT_RESET: errStr = "GL_GUILTY_CONTEXT_RESET"; break;
        case GL_INNOCENT_CONTEXT_RESET: errStr = "GL_INNOCENT_CONTEXT_RESET"; break;
        case GL_UNKNOWN_CONTEXT_RESET: errStr = "GL_UNKNOWN_CONTEXT_RESET"; break;
        default: errStr = "UNKNOWN??"; break;
    }

    RASSERT(false, "Aborting, glGetGraphicsResetStatus returned {}. Cannot continue until proper GPU reset handling is implemented.", errStr);
}

void CHyprOpenGLImpl::beginSimple(CRenderContext& ctx, PHLMONITOR pMonitor, const CRegion& damage, SP<IRenderbuffer> rb, SP<IFramebuffer> fb) {
    ctx.m_data.pMonitor = pMonitor;

    TRACY_GPU_ZONE("RenderBeginSimple");

    const auto FBO = rb ? rb->getFB() : fb;

    setViewport(0, 0, FBO->m_size.x, FBO->m_size.y);

    if (!m_shadersInitialized)
        initShaders();

    ctx.m_data.transformDamage = false;
    ctx.m_data.damage.set(damage);
    ctx.m_data.finalDamage.set(damage);

    ctx.m_gl.fakeFrame = true;

    Render::renderer()->bindFB(ctx, FBO);
    ctx.m_gl.offloadedFramebuffer = false;

    ctx.m_data.mainFB = ctx.m_data.currentFB;
    ctx.m_data.outFB  = FBO;
}

void CHyprOpenGLImpl::makeEGLCurrent() {
    if (!Core::compositor() || !Render::GL::gl())
        return;

    if (eglGetCurrentContext() != Render::GL::gl()->m_eglContext)
        eglMakeCurrent(Render::GL::gl()->m_eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, Render::GL::gl()->m_eglContext);
}

bool CHyprOpenGLImpl::begin(CRenderContext& ctx, PHLMONITOR pMonitor, const CRegion& damage_, SP<IFramebuffer> fb, std::optional<CRegion> finalDamage) {
    ctx.m_data.pMonitor = pMonitor;

    TRACY_GPU_ZONE("RenderBegin");

    setViewport(0, 0, pMonitor->m_transformedSize.x, pMonitor->m_transformedSize.y);

    if (!m_shadersInitialized)
        initShaders();

    ctx.m_data.transformDamage = false;
    ctx.m_data.damage.set(damage_);
    ctx.m_data.finalDamage.set(finalDamage.value_or(damage_));

    ctx.m_gl.fakeFrame = !!fb;

    if (!ctx.readOnlyEffects() && Render::renderer()->m_reloadScreenShader) {
        Render::renderer()->m_reloadScreenShader = false;
        static auto PSHADER                      = CConfigValue<std::string>("decoration:screen_shader");
        applyScreenShader(*PSHADER);
    }

    ctx.m_data.outFB = fb ? fb : (ctx.m_currentRenderbuffer ? ctx.m_currentRenderbuffer->getFB() : nullptr);

    const bool WANTS_FINAL_SHADER = !ctx.m_data.blockScreenShader && (m_finalScreenShader->program() >= 1 || Render::renderer()->m_crashingInProgress);
    const bool NEEDS_CM           = !pMonitor->m_desktopNoShaderCTM && (pMonitor->m_imageDescription->value() != pMonitor->workBufferImageDescription()->value());
    const bool canDirectComposite = ctx.m_mode == RENDER_MODE_NORMAL && !fb && ctx.m_data.outFB && ctx.m_data.outFB->getTexture() && ctx.m_data.outFB->getTexture()->ok() &&
        pMonitor->m_transform == WL_OUTPUT_TRANSFORM_NORMAL && ctx.m_data.outFB->m_size == pMonitor->m_transformedSize && ctx.m_data.mouseZoomFactor == 1.0F &&
        !ctx.readOnlyEffects() && !WANTS_FINAL_SHADER && !NEEDS_CM && !pMonitor->needsUnmodifiedCopy() && !pMonitor->needsACopyFB();

    if (canDirectComposite) {
        ctx.m_data.outFB->setImageDescription(pMonitor->workBufferImageDescription());
        Render::renderer()->bindFB(ctx, ctx.m_data.outFB);
        ctx.m_gl.offloadedFramebuffer = false;
        ctx.m_data.mainFB             = ctx.m_data.outFB;
    } else {
        const auto workBuffer = Render::renderer()->getWorkBuffer(ctx);
        if (!workBuffer)
            return false;
        Render::renderer()->bindFB(ctx, workBuffer);
        ctx.m_gl.offloadedFramebuffer = true;
        if (!ctx.m_data.damage.empty())
            GLFB(ctx.m_data.currentFB)->clearAfterInvalidation();

        ctx.m_data.mainFB = ctx.m_data.currentFB;
    }

    if (ctx.readOnlyEffects()) {
        // Borrowed scratch must not write through an output's MRT attachment.
        ctx.m_data.mainFB->disableMirror();
    } else if UNLIKELY (ctx.m_data.pMonitor->needsUnmodifiedCopy() && !ctx.m_gl.fakeFrame) {
        if (!ctx.m_data.pMonitor->resources()->m_mirrorTex)
            ctx.m_data.pMonitor->resources()->enableMirror();
        ctx.m_data.mainFB->enableMirror(ctx.m_data.pMonitor->resources()->m_mirrorTex);
    } else {
        if (ctx.m_data.pMonitor->resources()->m_mirrorTex)
            ctx.m_data.pMonitor->resources()->disableMirror();
        ctx.m_data.mainFB->disableMirror();
    }

    if (!ctx.readOnlyEffects() && ctx.m_mode == RENDER_MODE_NORMAL && !ctx.m_gl.fakeFrame)
        m_gpuTimer.beginFrame(pMonitor);

    return true;
}

void CHyprOpenGLImpl::end(CRenderContext& ctx) {
    static auto PZOOMDISABLEAA = CConfigValue<Config::BOOL>("cursor:zoom_disable_aa");
    auto&       m_renderData   = ctx.m_data;
    const auto  PMONITOR       = m_renderData.pMonitor;
    TRACY_GPU_ZONE("RenderEnd");

    ctx.m_data.currentWindow.reset();
    ctx.m_data.surface.reset();
    ctx.m_data.clipBox = {};

    ctx.m_data.damage = ctx.m_data.finalDamage;

    // end the render, copy the data to the main framebuffer
    if (ctx.m_gl.offloadedFramebuffer) {
        if UNLIKELY (ctx.m_mode != RENDER_MODE_NORMAL) {
            const auto TARGET_SIZE = ctx.m_data.outFB->m_size;
            const auto TEXTURE     = ctx.m_data.currentFB->getTexture();

            Render::renderer()->bindFB(ctx, ctx.m_data.outFB);
            ctx.m_data.fbSize = TARGET_SIZE;
            Render::renderer()->setProjectionType(ctx, RPT_EXPORT);
            ctx.m_data.transformDamage = false;
            ctx.m_data.damage          = CRegion{0, 0, TARGET_SIZE.x, TARGET_SIZE.y};
            setViewport(0, 0, TARGET_SIZE.x, TARGET_SIZE.y);

            blend(false);
            renderTexturePrimitive(ctx, TEXTURE, CBox{{}, TARGET_SIZE});
            blend(true);
        } else {
            CBox monbox = {0, 0, m_renderData.pMonitor->m_transformedSize.x, m_renderData.pMonitor->m_transformedSize.y};

            if LIKELY (ctx.m_data.mouseZoomFactor == 1.0f)
                m_renderData.pMonitor->m_zoomController.m_resetCameraState = true;
            m_renderData.pMonitor->m_zoomController.applyZoomTransform(ctx, monbox);

            if UNLIKELY (ctx.m_data.mouseZoomFactor != 1.F && ctx.m_data.mouseZoomUseMouse && *PZOOMDISABLEAA)
                ctx.m_data.useNearestNeighbor = true;

            // copy the damaged areas into the mirror buffer
            // we can't use the offloadFB for mirroring / ss, as it contains artifacts from blurring
            if UNLIKELY (ctx.m_data.pMonitor->needsACopyFB() && !ctx.m_gl.fakeFrame) {
                if (saveBufferForMirror(ctx, monbox))
                    ctx.m_data.pMonitor->resources()->markMirrorFBUpdated();
                else
                    ctx.m_data.pMonitor->resources()->invalidateMirrorFB();
            }

            blend(false);

            const bool                      NEEDS_CM           = ctx.m_data.pMonitor->m_imageDescription->value() != ctx.m_data.mainFB->imageDescription()->value();
            const bool                      WANTS_FINAL_SHADER = !ctx.m_data.blockScreenShader && (m_finalScreenShader->program() >= 1 || Render::renderer()->m_crashingInProgress);

            auto                            finalTexture = ctx.m_data.currentFB->getTexture();
            CBox                            finalBox     = monbox;
            std::array<SP<IFramebuffer>, 2> postProcessFBs;
            std::array<NColorManagement::PImageDescription, 2> savedDescriptions;
            size_t                                             postProcessCount = 0;
            bool                                               finalCMComplete  = false;

            if (WANTS_FINAL_SHADER) {
                if (NEEDS_CM) {
                    postProcessFBs[postProcessCount] = Render::renderer()->getWorkBuffer(ctx);
                    if (postProcessFBs[postProcessCount]) {
                        savedDescriptions[postProcessCount] = postProcessFBs[postProcessCount]->imageDescription();
                        postProcessFBs[postProcessCount]->setImageDescription(ctx.m_data.pMonitor->m_imageDescription);

                        {
                            auto guard = Render::renderer()->bindTempFB(ctx, postProcessFBs[postProcessCount]);
                            GLFB(postProcessFBs[postProcessCount])->clearAfterInvalidation();
                            Render::renderer()->setProjectionType(ctx, RPT_MONITOR);
                            ctx.m_data.transformDamage = false;
                            renderTexture(ctx, finalTexture, finalBox, {.finalMonitorCM = true});
                        }

                        finalTexture    = postProcessFBs[postProcessCount++]->getTexture();
                        finalBox        = CBox{{}, m_renderData.pMonitor->m_transformedSize};
                        finalCMComplete = true;
                    } else {
                        LOG(Log::ERR, "Failed to acquire a work buffer for final color management");
                        postProcessFBs[postProcessCount].reset();
                    }
                }

                if (!NEEDS_CM || finalCMComplete) {
                    postProcessFBs[postProcessCount] = Render::renderer()->getWorkBuffer(ctx);
                    if (postProcessFBs[postProcessCount]) {
                        savedDescriptions[postProcessCount] = postProcessFBs[postProcessCount]->imageDescription();
                        postProcessFBs[postProcessCount]->setImageDescription(ctx.m_data.pMonitor->m_imageDescription);

                        {
                            auto guard = Render::renderer()->bindTempFB(ctx, postProcessFBs[postProcessCount]);
                            GLFB(postProcessFBs[postProcessCount])->clearAfterInvalidation();
                            Render::renderer()->setProjectionType(ctx, RPT_MONITOR);
                            ctx.m_data.transformDamage = false;
                            ctx.m_gl.applyFinalShader  = true;
                            renderTexture(ctx, finalTexture, finalBox, {.finalMonitorCM = true});
                            ctx.m_gl.applyFinalShader = false;
                        }

                        finalTexture = postProcessFBs[postProcessCount++]->getTexture();
                        finalBox     = CBox{{}, m_renderData.pMonitor->m_transformedSize};
                    } else {
                        LOG(Log::ERR, "Failed to acquire a work buffer for the final screen shader");
                        postProcessFBs[postProcessCount].reset();
                    }
                }
            }

            Render::renderer()->bindFB(ctx, ctx.m_data.outFB);
            setViewport(0, 0, PMONITOR->m_pixelSize.x, PMONITOR->m_pixelSize.y);
            Render::renderer()->setProjectionType(ctx, RPT_OUTPUT);
            ctx.m_data.transformDamage = true;

            if (NEEDS_CM && !finalCMComplete)
                renderTexture(ctx, finalTexture, finalBox, {.finalMonitorCM = true});
            else
                renderTexturePrimitive(ctx, finalTexture, finalBox);

            for (size_t i = 0; i < postProcessCount; ++i)
                postProcessFBs[i]->setImageDescription(savedDescriptions[i]);

            blend(true);

            Render::renderer()->setProjectionType(ctx, RPT_MONITOR);
            ctx.m_data.transformDamage = false;
        }

        ctx.m_data.useNearestNeighbor = false;
        ctx.m_gl.applyFinalShader     = false;
    } else if (ctx.m_mode == RENDER_MODE_NORMAL && ctx.m_data.mouseZoomFactor == 1.0F) {
        m_renderData.pMonitor->m_zoomController.m_resetCameraState = true;
    }

    // Release the targets before finding unused work buffers to invalidate.
    ctx.m_data.currentFB.reset();
    ctx.m_data.mainFB.reset();
    ctx.m_data.outFB.reset();
    // invalidate our render FBs to signal to the driver we don't need them anymore
    static constexpr std::array<GLenum, 2> UNUSED_FB_ATTACHMENTS = {GL_DEPTH_STENCIL_ATTACHMENT, GL_COLOR_ATTACHMENT0};
    ctx.m_data.pMonitor->resources()->forEachUnusedFB(
        [](const auto& fb) {
            auto* glfb = GLFB(fb);
            if (glfb->isInvalidated())
                return;
            glfb->invalidate(UNUSED_FB_ATTACHMENTS);
        },
        false);

    if (!ctx.readOnlyEffects() && ctx.m_mode == RENDER_MODE_NORMAL && !ctx.m_gl.fakeFrame) {
        m_gpuTimer.endFrame(PMONITOR.lock());
        tickLiquidScratchIdle(*this);
        m_halfMipCache.tickFrame();
        if (PMONITOR)
            PMONITOR->resources()->tickBlurScratchFrame();
    }

    static const auto GLDEBUG = CConfigValue<Config::BOOL>("debug:gl_debugging");

    if (*GLDEBUG) {
        // check for gl errors
        const GLenum ERR = glGetError();

        if UNLIKELY (ERR == GL_CONTEXT_LOST) /* We don't have infra to recover from this */
            RASSERT(false, "glGetError at Opengl::end() returned GL_CONTEXT_LOST. Cannot continue until proper GPU reset handling is implemented.");
    }
}

bool CHyprOpenGLImpl::initShaders(const std::string& path) {
    auto              shaders = makeShared<SPreparedShaders>();
    static const auto PCM     = CConfigValue<Config::BOOL>("render:cm_enabled");

    try {
        auto shaderLoader = makeUnique<CShaderLoader>(SHADER_INCLUDES, FRAG_SHADERS, path);

        shaders->TEXVERTSRC    = shaderLoader->process("tex300.vert");
        shaders->TEXVERTSRC320 = shaderLoader->process("tex320.vert");

        m_cmSupported = *PCM;

        Render::shaderLoader() = std::move(shaderLoader);

    } catch (const std::exception& e) {
        if (!m_shadersInitialized)
            throw e;

        LOG(Log::ERR, "Shaders update failed: {}", e.what());
        return false;
    }

    m_shaders            = shaders;
    m_shadersInitialized = true;
    m_shaderPrewarmer.schedule(*this);

    LOG(Log::DEBUG, "Shaders initialized successfully.");
    return true;
}

void CHyprOpenGLImpl::applyScreenShader(const std::string& path) {

    static auto PDT = CConfigValue<Config::INTEGER>("debug:damage_tracking");

    m_finalScreenShader->destroy();

    if (path.empty() || path == STRVAL_EMPTY)
        return;

    std::string     absPath = absolutePath(path, Config::mgr()->getMainConfigPath());

    std::error_code ec;
    if (!std::filesystem::is_regular_file(absPath, ec)) {
        if (ec)
            ErrorOverlay::overlay()->queueError(std::format("Screen shader parser: Failed to check screen shader path: {}", ec.message()));
        else
            ErrorOverlay::overlay()->queueError("Screen shader parser: Screen shader path is not a regular file");
        return;
    }

    std::ifstream infile(absPath);

    if (!infile.good()) {
        ErrorOverlay::overlay()->queueError("Screen shader parser: Failed to open screen shader");
        return;
    }

    std::string fragmentShader((std::istreambuf_iterator<char>(infile)), (std::istreambuf_iterator<char>()));

    scheduleShaderCompilerRelease();

    if (!m_finalScreenShader->createProgram(              //
            fragmentShader.starts_with("#version 320 es") // do not break existing custom shaders
                ?
                m_shaders->TEXVERTSRC320 :
                m_shaders->TEXVERTSRC,
            fragmentShader, true)) {
        // Error will have been sent by now by the underlying cause
        return;
    }

    if (m_finalScreenShader->getUniformLocation(SHADER_TIME) != -1)
        m_finalScreenShader->setInitialTime(Render::renderer()->m_globalTimer.getSeconds());

    auto uniformRequireNoDamage = [this](eShaderUniform uniform, const std::string& name) {
        if (*PDT == 0)
            return;
        if (m_finalScreenShader->getUniformLocation(uniform) == -1)
            return;

        // The screen shader uses the uniform
        // Since the screen shader could change every frame, damage tracking *needs* to be disabled
        ErrorOverlay::overlay()->queueError(std::format("Screen shader: Screen shader uses uniform '{}', which requires debug:damage_tracking to be switched off.\n"
                                                        "WARNING:(Disabling damage tracking will *massively* increase GPU utilization!",
                                                        name));
    };

    // Allow glitch shader to use time uniform whighout damage tracking
    if (!Render::renderer()->m_crashingInProgress)
        uniformRequireNoDamage(SHADER_TIME, "time");

    uniformRequireNoDamage(SHADER_POINTER, "pointer_position");
    uniformRequireNoDamage(SHADER_POINTER_PRESSED_POSITIONS, "pointer_pressed_positions");
    uniformRequireNoDamage(SHADER_POINTER_PRESSED_TIMES, "pointer_pressed_times");
    uniformRequireNoDamage(SHADER_POINTER_PRESSED_KILLED, "pointer_pressed_killed");
    uniformRequireNoDamage(SHADER_POINTER_PRESSED_TOUCHED, "pointer_pressed_touched");
    uniformRequireNoDamage(SHADER_POINTER_LAST_ACTIVE, "pointer_last_active");
    uniformRequireNoDamage(SHADER_POINTER_HIDDEN, "pointer_hidden");
    uniformRequireNoDamage(SHADER_POINTER_KILLING, "pointer_killing");
    uniformRequireNoDamage(SHADER_POINTER_SHAPE, "pointer_shape");
    uniformRequireNoDamage(SHADER_POINTER_SHAPE_PREVIOUS, "pointer_shape_previous");
}

void CHyprOpenGLImpl::blend(bool enabled) {
    if (enabled) {
        setCapStatus(GL_BLEND, true);
        blendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); // everything is premultiplied
    } else
        setCapStatus(GL_BLEND, false);

    m_blend = enabled;
}

bool CHyprOpenGLImpl::blendEnabled() const {
    return m_blend;
}

void CHyprOpenGLImpl::disableScissor() {
    setCapStatus(GL_SCISSOR_TEST, false);
}

void CHyprOpenGLImpl::setRawScissor(int x, int y, int w, int h) {
    const CBox box = {sc<double>(x), sc<double>(y), sc<double>(w), sc<double>(h)};
    if (!m_scissorBoxValid || box != m_lastScissorBox) {
        GLCALL(glScissor(x, y, w, h));
        m_lastScissorBox  = box;
        m_scissorBoxValid = true;
    }
    setCapStatus(GL_SCISSOR_TEST, true);
}

void CHyprOpenGLImpl::scissor(CRenderContext& ctx, const CBox& originalBox, bool transform) {
    auto& m_renderData = ctx.m_data;
    RASSERT(m_renderData.pMonitor, "Tried to scissor without begin()!");

    if (transform) {
        CBox       box = originalBox;
        const auto TR  = Math::wlTransformToHyprutils(Math::invertTransform(m_renderData.pMonitor->m_transform));
        box.transform(TR, m_renderData.pMonitor->m_transformedSize.x, m_renderData.pMonitor->m_transformedSize.y);

        if (!m_scissorBoxValid || box != m_lastScissorBox) {
            GLCALL(glScissor(box.x, box.y, box.width, box.height));
            m_lastScissorBox  = box;
            m_scissorBoxValid = true;
        }

        setCapStatus(GL_SCISSOR_TEST, true);
        return;
    }

    if (!m_scissorBoxValid || originalBox != m_lastScissorBox) {
        GLCALL(glScissor(originalBox.x, originalBox.y, originalBox.width, originalBox.height));
        m_lastScissorBox  = originalBox;
        m_scissorBoxValid = true;
    }

    setCapStatus(GL_SCISSOR_TEST, true);
}

void CHyprOpenGLImpl::scissor(CRenderContext& ctx, const pixman_box32* pBox, bool transform) {
    RASSERT(ctx.m_data.pMonitor, "Tried to scissor without begin()!");

    if (!pBox) {
        setCapStatus(GL_SCISSOR_TEST, false);
        return;
    }

    CBox newBox = {pBox->x1, pBox->y1, pBox->x2 - pBox->x1, pBox->y2 - pBox->y1};

    scissor(ctx, newBox, transform);
}

void CHyprOpenGLImpl::scissor(CRenderContext& ctx, const int x, const int y, const int w, const int h, bool transform) {
    CBox box = {x, y, w, h};
    scissor(ctx, box, transform);
}

void CHyprOpenGLImpl::drawArraysWithDamage(CRenderContext& ctx, const CRegion& damage, bool transformDamage, GLenum mode, GLsizei count) {
    int                   rectsNum = 0;
    const pixman_box32_t* rects    = pixman_region32_rectangles(damage.pixman(), &rectsNum);
    if (rectsNum <= 0)
        return;

    if (rectsNum > 1) {
        compressBands(std::span<const pixman_box32_t>{rects, sc<size_t>(rectsNum)}, m_compressedRects);
        rects    = m_compressedRects.data();
        rectsNum = sc<int>(m_compressedRects.size());
        if (rectsNum <= 0)
            return;
    }

    if (rectsNum == 1 || !m_exts.EXT_window_rectangles || m_maxWindowRectangles < 2) {
        for (int i = 0; i < rectsNum; ++i) {
            scissor(ctx, &rects[i], transformDamage);
            glDrawArrays(mode, 0, count);
        }
        return;
    }

    const auto& monitor = ctx.m_data.pMonitor;
    RASSERT(monitor, "Tried to drawArraysWithDamage without begin()!");
    const auto tr = transformDamage ? Math::wlTransformToHyprutils(Math::invertTransform(monitor->m_transform)) : HYPRUTILS_TRANSFORM_NORMAL;

    int        idx = 0;
    while (idx < rectsNum) {
        int chunkCount = 0;
        int minX       = std::numeric_limits<int>::max();
        int minY       = std::numeric_limits<int>::max();
        int maxX       = std::numeric_limits<int>::min();
        int maxY       = std::numeric_limits<int>::min();

        for (; chunkCount < m_maxWindowRectangles && idx < rectsNum; ++idx) {
            CBox box = {sc<double>(rects[idx].x1), sc<double>(rects[idx].y1), sc<double>(rects[idx].x2 - rects[idx].x1), sc<double>(rects[idx].y2 - rects[idx].y1)};
            if (transformDamage)
                box.transform(tr, monitor->m_transformedSize.x, monitor->m_transformedSize.y);

            const int x = sc<int>(box.x);
            const int y = sc<int>(box.y);
            const int w = sc<int>(box.width);
            const int h = sc<int>(box.height);
            if (w <= 0 || h <= 0)
                continue;

            m_windowRects[chunkCount * 4 + 0] = x;
            m_windowRects[chunkCount * 4 + 1] = y;
            m_windowRects[chunkCount * 4 + 2] = w;
            m_windowRects[chunkCount * 4 + 3] = h;
            minX                              = std::min(minX, x);
            minY                              = std::min(minY, y);
            maxX                              = std::max(maxX, x + w);
            maxY                              = std::max(maxY, y + h);
            ++chunkCount;
        }

        if (chunkCount == 0)
            continue;

        setRawScissor(minX, minY, maxX - minX, maxY - minY);
        if (chunkCount == 1) {
            glDrawArrays(mode, 0, count);
        } else {
            m_proc.glWindowRectanglesEXT(GL_INCLUSIVE_EXT, chunkCount, m_windowRects.data());
            glDrawArrays(mode, 0, count);
            m_proc.glWindowRectanglesEXT(GL_EXCLUSIVE_EXT, 0, m_windowRects.data());
        }
    }
}

void CHyprOpenGLImpl::renderRect(CRenderContext& ctx, const CBox& box, const CHyprColor& col, SRectRenderData data) {
    if (!data.damage)
        data.damage = &ctx.m_data.damage;

    if (data.blur)
        renderRectWithBlurInternal(ctx, box, col, data);
    else
        renderRectWithDamageInternal(ctx, box, col, data);
}

void CHyprOpenGLImpl::renderRectWithBlurInternal(CRenderContext& ctx, const CBox& box, const CHyprColor& col, const SRectRenderData& data) {
    if (data.damage->empty())
        return;

    CRegion damage{ctx.m_data.damage};
    damage.intersect(box);

    auto patternBox = data.blurPatternBox.value_or(box);
    ctx.m_data.renderModif.applyToBox(patternBox);
    auto shapeBox = box;
    ctx.m_data.renderModif.applyToBox(shapeBox);
    std::optional<SBlurShape> shape;
    if (std::abs(shapeBox.rot) < 0.0001F)
        shape = SBlurShape{
            .box           = shapeBox,
            .radius        = data.round.clamped(shapeBox.size()),
            .roundingPower = data.roundingPower,
        };
    const bool usePrecomputedBlur = data.xray && !Render::renderer()->blurProviderRequiresLiveBlur();
    const auto blurredFB          = usePrecomputedBlur ?
        nullptr :
        Render::renderer()->blurMainFramebuffer(ctx, data.blurA, damage,
                                                {.patternBox = patternBox, .owner = data.blurOwner, .shape = shape, .workspacePresentation = data.workspacePresentation});
    const auto blurredBG          = usePrecomputedBlur ? Render::renderer()->getBlurTexture(ctx) : blurredFB ? blurredFB->getTexture() : nullptr;
    if (!blurredBG) {
        renderRectWithDamageInternal(ctx, box, col, data);
        return;
    }

    const auto SAVEDRENDERMODIF = ctx.m_data.renderModif;
    ctx.m_data.renderModif      = {}; // fix shit

    const auto blurUV = resolveBlurUV(box, ctx.m_data.pMonitor ? ctx.m_data.pMonitor->m_transformedSize : blurredBG->m_size);

    renderTexture(ctx, blurredBG, box,
                  STextureRenderData{
                      .damage                      = &damage,
                      .a                           = data.blurA,
                      .round                       = data.round,
                      .roundingPower               = data.roundingPower,
                      .allowCustomUV               = true,
                      .allowDim                    = false,
                      .noAA                        = false,
                      .primarySurfaceUVTopLeft     = blurUV.pos(),
                      .primarySurfaceUVBottomRight = blurUV.pos() + blurUV.size(),
                  });
    ctx.m_data.renderModif = SAVEDRENDERMODIF;

    renderRectWithDamageInternal(ctx, box, col, data);
}

void CHyprOpenGLImpl::renderRectWithDamageInternal(CRenderContext& ctx, const CBox& box, const CHyprColor& col, const SRectRenderData& data) {
    auto& m_renderData = ctx.m_data;
    RASSERT((box.width > 0 && box.height > 0), "Tried to render rect with width/height < 0!");
    RASSERT(m_renderData.pMonitor, "Tried to render rect without begin()!");

    TRACY_GPU_ZONE("RenderRectWithDamage");

    CBox newBox = box;
    ctx.m_data.renderModif.applyToBox(newBox);

    const auto  ROUND        = (data.round * ctx.m_data.renderModif.combinedScale()).clamped(newBox.size());
    const bool  BLEND_BEFORE = m_blend;
    const auto& glMatrix     = Render::renderer()->projectBoxToTarget(ctx, newBox);

    // premultiply the color as well as we don't work with straight alpha
    const auto premultiplied = CHyprColor(col.r * col.a, col.g * col.a, col.b * col.a, col.a);
    const auto converted     = Render::renderer()->getConvertedColor(ctx, premultiplied);
    const auto TOPLEFT       = newBox.pos();
    const auto FULLSIZE      = newBox.size();

    auto       drawQuadPass = [&](bool rounded, const CRegion& passDamage) {
        if (passDamage.empty())
            return;
        const auto globalFeat = globalFeatures(ctx);
        auto       shader     = useShader(getShaderVariant(SH_FRAG_QUAD, (rounded ? SH_FEAT_ROUNDING : SH_FEAT_UNKNOWN) | globalFeat));
        shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, glMatrix.getMatrix());
        shader->setUniformFloat4(SHADER_COLOR, converted.r, converted.g, converted.b, converted.a);
        if (globalFeat & SH_FEAT_MIRROR)
            shader->setUniformFloat4(SHADER_COLOR_SRGB, premultiplied.r, premultiplied.g, premultiplied.b, premultiplied.a);
        if (rounded) {
            shader->setUniformFloat2(SHADER_TOP_LEFT, sc<float>(TOPLEFT.x), sc<float>(TOPLEFT.y));
            shader->setUniformFloat2(SHADER_FULL_SIZE, sc<float>(FULLSIZE.x), sc<float>(FULLSIZE.y));
            shader->setUniformFloat4(SHADER_RADIUS, ROUND.topLeft, ROUND.topRight, ROUND.bottomRight, ROUND.bottomLeft);
            shader->setUniformFloat(SHADER_ROUNDING_POWER, data.roundingPower);
        }
        bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));
        drawArraysWithDamage(ctx, passDamage, ctx.m_data.transformDamage, GL_TRIANGLE_STRIP, 4);
    };

    CRegion effectiveDamage = *data.damage;
    if (ctx.m_data.clipBox.width != 0 && ctx.m_data.clipBox.height != 0)
        effectiveDamage.intersect(CBox{ctx.m_data.clipBox.x, ctx.m_data.clipBox.y, ctx.m_data.clipBox.width, ctx.m_data.clipBox.height});

    if (col.a >= 1.F && ROUND.isRounded() && std::abs(newBox.rot) < 1e-5 && !ctx.m_data.transformDamage && newBox.width * newBox.height >= 32768.0 && !effectiveDamage.empty()) {
        CRegion clipped  = effectiveDamage.copy().intersect(newBox);
        CRegion interior = clipped;
        Render::subtractRoundedCorners(interior, newBox, ROUND, 1.0, 1.0);
        CRegion corners = clipped.copy().subtract(interior);
        if (!interior.empty()) {
            blend(false);
            drawQuadPass(false, interior);
        }
        if (!corners.empty()) {
            blend(true);
            drawQuadPass(true, corners);
        }
    } else {
        if (col.a >= 1.F && !ROUND.isRounded())
            blend(false);
        drawQuadPass(ROUND.isRounded(), effectiveDamage);
    }

    disableScissor();
    blend(BLEND_BEFORE);
}

void CHyprOpenGLImpl::waitSurfaceScanoutFence(const SP<CWLSurfaceResource>& surface) {
    if LIKELY (!surface || !surface->m_current.scanoutInFence.isValid())
        return;

    if (!surface->m_current.scanoutInFence.isReadable())
        waitSyncFD(surface->m_current.scanoutInFence.get());

    surface->m_current.scanoutInFence.reset();
}

bool CHyprOpenGLImpl::waitSyncFD(int fd) {
    if (fd < 0)
        return true;

    if (CFileDescriptor::isReadable(fd))
        return true;

    if (m_exts.EGL_ANDROID_native_fence_sync_ext && m_proc.eglCreateSyncKHR && m_proc.eglWaitSyncKHR && m_proc.eglDestroySyncKHR && m_eglDisplay != EGL_NO_DISPLAY) {
        CFileDescriptor dupFd{fcntl(fd, F_DUPFD_CLOEXEC, 0)};
        if (dupFd.isValid()) {
            const EGLint attribs[] = {
                EGL_SYNC_NATIVE_FENCE_FD_ANDROID,
                dupFd.get(),
                EGL_NONE,
            };
            EGLSyncKHR sync = m_proc.eglCreateSyncKHR(m_eglDisplay, EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
            if LIKELY (sync != EGL_NO_SYNC_KHR) {
                // EGL takes ownership of the native fence FD on successful sync creation.
                (void)dupFd.take();
                const EGLint waitRes = m_proc.eglWaitSyncKHR(m_eglDisplay, sync, 0);
                if (m_proc.eglDestroySyncKHR(m_eglDisplay, sync) != EGL_TRUE)
                    LOG(Log::ERR, "waitSyncFD: eglDestroySyncKHR failed");
                if LIKELY (waitRes == EGL_TRUE)
                    return true;
                LOG(Log::ERR, "waitSyncFD: eglWaitSyncKHR failed: 0x{:x}", sc<int>(eglGetError()));
            } else {
                LOG(Log::ERR, "waitSyncFD: eglCreateSyncKHR failed: 0x{:x}", sc<int>(eglGetError()));
            }
        }
    }

    // Fallback when EGL_ANDROID_native_fence_sync is unavailable or sync import failed.
    pollfd pfd = {
        .fd      = fd,
        .events  = POLLIN,
        .revents = 0,
    };
    constexpr int MAX_WAIT_MS = 1000;
    int           ret         = 0;
    do {
        ret = poll(&pfd, 1, MAX_WAIT_MS);
    } while (ret < 0 && errno == EINTR);

    if (ret <= 0)
        LOG(Log::WARN, "waitSyncFD: fallback poll {} (fd={})", ret == 0 ? "timed out" : strerror(errno), fd);

    return ret > 0;
}

void CHyprOpenGLImpl::renderTexture(CRenderContext& ctx, SP<ITexture> tex, const CBox& box, STextureRenderData data) {
    RASSERT(ctx.m_data.pMonitor, "Tried to render texture without begin()!");

    if (!data.damage) {
        if (ctx.m_data.damage.empty())
            return;

        data.damage = &ctx.m_data.damage;
    }

    if (const auto surf = data.surface ? data.surface : ctx.m_data.surface.lock())
        waitSurfaceScanoutFence(surf);

    if (data.blur && !data.forceBlurBlend)
        renderTextureWithBlurInternal(ctx, tex, box, data);
    else
        renderTextureInternal(ctx, tex, box, data);

    disableScissor();
}

void CHyprOpenGLImpl::passCMUniforms(WP<CShader> shader, const NColorManagement::PImageDescription imageDescription,
                                     const NColorManagement::PImageDescription targetImageDescription, bool modifySDR, float sdrMinLuminance, int sdrMaxLuminance,
                                     const SCMSettings& settings) {
    shader->setUniformFloat2(SHADER_SRC_TF_RANGE, settings.srcTFRange.min, settings.srcTFRange.max);
    shader->setUniformFloat2(SHADER_DST_TF_RANGE, settings.dstTFRange.min, settings.dstTFRange.max);
    shader->setUniformFloat(SHADER_BT1886_BLACK, settings.bt1886Black);
    shader->setUniformFloat(SHADER_DST_REF_LUMINANCE, settings.dstRefLuminance);
    shader->setUniformFloat(SHADER_MIRROR_SDR_WHITE, sc<float>(std::max(1, sdrMaxLuminance)));
    shader->setUniformFloat(SHADER_MIRROR_SDR_BLACK, std::max(0.F, sdrMinLuminance));
    shader->setUniformInt(SHADER_MIRROR_TF, settings.mirrorTF);
    shader->setUniformFloat(SHADER_MAX_LUMINANCE, settings.maxLuminance);
    shader->setUniformFloat(SHADER_DST_MAX_LUMINANCE, settings.dstMaxLuminance);
    shader->setUniformInt(SHADER_TONEMAP_MODE, settings.tonemapMode);
    shader->setUniformFloat(SHADER_SDR_SATURATION, settings.sdrSaturation);
    shader->setUniformFloat(SHADER_SDR_BRIGHTNESS, settings.sdrBrightnessMultiplier);

    if (!targetImageDescription->value().icc.present) {
        const uint32_t srcId = imageDescription->getPrimaries()->id();
        const uint32_t dstId = targetImageDescription->getPrimaries()->id();
        auto           it    = std::ranges::find_if(m_primariesConversionCache, [&](const auto& e) { return e.srcId == srcId && e.dstId == dstId; });
        if (it == m_primariesConversionCache.end()) {
            const auto& mat = settings.convertMatrix;
            // clang-format off
            const std::array<GLfloat, 9> glConvertMatrix = {
                mat[0][0], mat[1][0], mat[2][0], //
                mat[0][1], mat[1][1], mat[2][1], //
                mat[0][2], mat[1][2], mat[2][2], //
            };
            // clang-format on
            if (m_primariesConversionCache.size() >= MAX_PRIMARIES_CACHE_ENTRIES)
                m_primariesConversionCache.pop_back();
            m_primariesConversionCache.insert(m_primariesConversionCache.begin(), SPrimariesCacheEntry{.srcId = srcId, .dstId = dstId, .matrix = glConvertMatrix});
        } else if (it != m_primariesConversionCache.begin()) {
            std::rotate(m_primariesConversionCache.begin(), it, std::next(it));
        }
        shader->setUniformMatrix3fv(SHADER_CONVERT_MATRIX, 1, false, m_primariesConversionCache.front().matrix);

        const auto mat = settings.dstPrimaries2XYZ;
        // clang-format off
        const std::array<GLfloat, 9> glTargetPrimariesXYZ = {
            mat[0][0], mat[1][0], mat[2][0], //
            mat[0][1], mat[1][1], mat[2][1], //
            mat[0][2], mat[1][2], mat[2][2], //
        };
        // clang-format on
        shader->setUniformMatrix3fv(SHADER_TARGET_PRIMARIES_XYZ, 1, false, glTargetPrimariesXYZ);
    } else {
        // TODO: this sucks
        setActiveTexture(GL_TEXTURE8);
        targetImageDescription->value().icc.lutTexture->bind();

        shader->setUniformInt(SHADER_LUT_3D, 8);
        shader->setUniformFloat(SHADER_LUT_SIZE, targetImageDescription->value().icc.lutSize);

        setActiveTexture(GL_TEXTURE0);
    }
}

void CHyprOpenGLImpl::passCMUniforms(CRenderContext& ctx, WP<CShader> shader, const NColorManagement::PImageDescription imageDescription,
                                     const NColorManagement::PImageDescription targetImageDescription, bool modifySDR, float sdrMinLuminance, int sdrMaxLuminance) {
    const auto settings = Render::renderer()->getCMSettings(ctx, imageDescription, targetImageDescription, ctx.m_data.surface.valid() ? ctx.m_data.surface.lock() : nullptr,
                                                            modifySDR, sdrMinLuminance, sdrMaxLuminance);
    passCMUniforms(shader, imageDescription, targetImageDescription, modifySDR, sdrMinLuminance, sdrMaxLuminance, settings);
}

void CHyprOpenGLImpl::passCMUniforms(CRenderContext& ctx, WP<CShader> shader, const PImageDescription imageDescription) {
    passCMUniforms(ctx, shader, imageDescription, Render::renderer()->workBufferImageDescription(ctx), true, ctx.m_data.pMonitor->m_sdrMinLuminance,
                   ctx.m_data.pMonitor->m_sdrMaxLuminance);
}

void CHyprOpenGLImpl::passCMUniforms(CRenderContext& ctx, WP<CShader> shader, const PImageDescription imageDescription, const SCMSettings& settings) {
    passCMUniforms(shader, imageDescription, Render::renderer()->workBufferImageDescription(ctx), true, ctx.m_data.pMonitor->m_sdrMinLuminance,
                   ctx.m_data.pMonitor->m_sdrMaxLuminance, settings);
}

WP<CShader> CHyprOpenGLImpl::renderScreenShaderInternal(CRenderContext& ctx) {
    static const auto PDT            = CConfigValue<Config::INTEGER>("debug:damage_tracking");
    static const auto PCURSORTIMEOUT = CConfigValue<Config::FLOAT>("cursor:inactive_timeout");

    auto&             m_renderData = ctx.m_data;

    WP<CShader>       shader = Render::renderer()->m_crashingInProgress ? getShaderVariant(SH_FRAG_GLITCH) :
                                                                          (m_finalScreenShader->program() ? m_finalScreenShader : getShaderVariant(SH_FRAG_PASSTHRURGBA));

    shader = useShader(shader);

    if (*PDT == 0 || Render::renderer()->m_crashingInProgress)
        shader->setUniformFloat(SHADER_TIME, Render::renderer()->m_globalTimer.getSeconds() - shader->getInitialTime());
    else
        shader->setUniformFloat(SHADER_TIME, 0.f);

    shader->setUniformInt(SHADER_WL_OUTPUT, m_renderData.pMonitor->m_id);
    shader->setUniformFloat2(SHADER_FULL_SIZE, m_renderData.pMonitor->m_transformedSize.x, m_renderData.pMonitor->m_transformedSize.y);
    shader->setUniformFloat(SHADER_POINTER_INACTIVE_TIMEOUT, *PCURSORTIMEOUT);
    shader->setUniformInt(SHADER_POINTER_HIDDEN, Render::renderer()->m_cursorHiddenByCondition);
    shader->setUniformInt(SHADER_POINTER_KILLING, Input::mgr()->getClickMode() == CLICKMODE_KILL);
    shader->setUniformInt(SHADER_POINTER_SHAPE, Render::renderer()->m_lastCursorData.shape);
    shader->setUniformInt(SHADER_POINTER_SHAPE_PREVIOUS, Render::renderer()->m_lastCursorData.shapePrevious);
    shader->setUniformFloat(SHADER_POINTER_SIZE, Pointer::Cursor::mgr()->getScaledSize());

    if (*PDT == 0) {
        PHLMONITORREF pMonitor = m_renderData.pMonitor;
        Vector2D      p        = ((Pointer::mgr()->untransformedPosition() - pMonitor->m_position) * pMonitor->m_scale);
        shader->setUniformFloat2(SHADER_POINTER, p.x / pMonitor->m_transformedSize.x, p.y / pMonitor->m_transformedSize.y);

        std::vector<float> pressedPos = m_pressedHistoryPositions | std::views::transform([&](const Vector2D& vec) {
                                            Vector2D pPressed = ((vec - pMonitor->m_position) * pMonitor->m_scale);
                                            return std::array<float, 2>{pPressed.x / pMonitor->m_transformedSize.x, pPressed.y / pMonitor->m_transformedSize.y};
                                        }) |
            std::views::join | std::ranges::to<std::vector<float>>();

        shader->setUniform2fv(SHADER_POINTER_PRESSED_POSITIONS, pressedPos.size(), pressedPos);

        std::vector<float> pressedTime =
            m_pressedHistoryTimers | std::views::transform([](const CTimer& timer) { return timer.getSeconds(); }) | std::ranges::to<std::vector<float>>();

        shader->setUniform1fv(SHADER_POINTER_PRESSED_TIMES, pressedTime.size(), pressedTime);

        shader->setUniformInt(SHADER_POINTER_PRESSED_KILLED, m_pressedHistoryKilled);
        shader->setUniformInt(SHADER_POINTER_PRESSED_TOUCHED, m_pressedHistoryTouched);

        shader->setUniformFloat(SHADER_POINTER_LAST_ACTIVE, Input::mgr()->m_lastCursorMovement.getSeconds());
        shader->setUniformFloat(SHADER_POINTER_SWITCH_TIME, Render::renderer()->m_lastCursorData.switchedTimer.getSeconds());

    } else {
        shader->setUniformFloat2(SHADER_POINTER, 0.f, 0.f);

        static const std::vector<float> pressedPosDefault(POINTER_PRESSED_HISTORY_LENGTH * 2uz, 0.f);
        static const std::vector<float> pressedTimeDefault(POINTER_PRESSED_HISTORY_LENGTH, 0.f);

        shader->setUniform2fv(SHADER_POINTER_PRESSED_POSITIONS, pressedPosDefault.size(), pressedPosDefault);
        shader->setUniform1fv(SHADER_POINTER_PRESSED_TIMES, pressedTimeDefault.size(), pressedTimeDefault);
        shader->setUniformInt(SHADER_POINTER_PRESSED_KILLED, 0);

        shader->setUniformFloat(SHADER_POINTER_LAST_ACTIVE, 0.f);
        shader->setUniformFloat(SHADER_POINTER_SWITCH_TIME, 0.f);
    }

    if (Render::renderer()->m_crashingInProgress) {
        shader->setUniformFloat(SHADER_DISTORT, Render::renderer()->m_crashingDistort);
        shader->setUniformFloat2(SHADER_FULL_SIZE, m_renderData.pMonitor->m_transformedSize.x, m_renderData.pMonitor->m_transformedSize.y);
    }

    return shader;
}

WP<CShader> CHyprOpenGLImpl::renderToFBInternal(CRenderContext& ctx, SP<ITexture> tex, const STextureRenderData& data, eTextureType texType, const CBox& newBox) {
    static const auto  PENABLECM = CConfigValue<Config::BOOL>("render:cm_enabled");
    static auto        PBLEND    = CConfigValue<Config::BOOL>("render:use_shader_blur_blend");

    auto&              m_renderData = ctx.m_data;

    float              alpha    = std::clamp(data.a, 0.f, 1.f);
    const auto         ROUNDING = data.round.clamped(newBox.size());

    WP<CShader>        shader;
    ShaderFeatureFlags shaderFeatures = 0;

    switch (texType) {
        case TEXTURE_RGBA: shaderFeatures |= SH_FEAT_RGBA; break;
        case TEXTURE_RGBX: shaderFeatures &= ~SH_FEAT_RGBA; break;
        case TEXTURE_EXTERNAL: shaderFeatures |= SH_FEAT_EXTERNAL | (tex->m_opaque ? SH_FEAT_UNKNOWN : SH_FEAT_RGBA); break;
        default: RASSERT(false, "tex->m_iTarget unsupported!");
    }

    const auto surface             = ctx.m_data.surface;
    const bool isMainWindowSurface = ctx.m_data.currentWindow && ctx.m_data.currentWindow->wlSurface() && surface && ctx.m_data.currentWindow->wlSurface()->resource() == surface;
    if (data.finalMonitorCM || (isMainWindowSurface && ctx.m_data.currentWindow->m_ruleApplicator->RGBX().valueOrDefault()))
        shaderFeatures &= ~SH_FEAT_RGBA;

    const auto WORK_BUFFER_IMAGE_DESCRIPTION = Render::renderer()->workBufferImageDescription(ctx);

    // chosenSdrEotf contains the valid eotf for this display

    const auto SOURCE_IMAGE_DESCRIPTION = [&] {
        if (tex->m_imageDescription)
            return tex->m_imageDescription;

        // if valid CM surface, use that as a source
        if (surface.valid() && surface->m_colorManagement.valid())
            return surface->m_colorManagement->imageDescriptionPtr();

        if (data.cmBackToSRGB)
            return tex->m_imageDescription ? tex->m_imageDescription : WORK_BUFFER_IMAGE_DESCRIPTION;

        // otherwise, if we are CM'ing back into source, use chosen, because that's what our work buffer is in
        // the same applies to the final monitor CM
        if (data.finalMonitorCM) // NOLINTNEXTLINE
            return WORK_BUFFER_IMAGE_DESCRIPTION;

        // otherwise, default
        return getDefaultImageDescription();
    }();

    const auto TARGET_IMAGE_DESCRIPTION = [&] {
        if (ctx.m_data.currentFB->imageDescription())
            return ctx.m_data.currentFB->imageDescription();

        // if we are CM'ing back, use default sRGB
        if (data.cmBackToSRGB)
            return getDefaultImageDescription();

        // for final CM, use the target description
        if (data.finalMonitorCM)
            return ctx.m_data.pMonitor->m_imageDescription;
        // otherwise, use chosen, we're drawing into the work buffer
        // NOLINTNEXTLINE
        return WORK_BUFFER_IMAGE_DESCRIPTION;
    }();

    if (data.blur && data.blurredBG && (*PBLEND || data.forceBlurBlend))
        shaderFeatures |= SH_FEAT_BLUR;

    if (data.blur && data.blurredBG && data.blurAlphaMatte && (*PBLEND || data.forceBlurBlend))
        shaderFeatures |= SH_FEAT_BLUR_MATTE;

    if (data.blurProportional)
        shaderFeatures |= SH_FEAT_BLUR_PROPORTIONAL;

    if (data.forceBlurBlend)
        shaderFeatures |= SH_FEAT_BLUR_ALPHA_MASK;

    if (data.blurMask && data.blur && data.blurredBG)
        shaderFeatures |= SH_FEAT_BLUR_MASK;

    if (data.motionBlur.enabled)
        shaderFeatures |= SH_FEAT_MOTION_BLUR;
    else if (data.genieBlur.enabled)
        shaderFeatures |= SH_FEAT_GENIE_BLUR;

    if (data.genieWarp.enabled)
        shaderFeatures |= SH_FEAT_GENIE_WARP;

    if (data.discardActive)
        shaderFeatures |= SH_FEAT_DISCARD;

    if (data.liquidDirect && (shaderFeatures & SH_FEAT_BLUR) && !(shaderFeatures & (SH_FEAT_BLUR_MATTE | SH_FEAT_BLUR_MASK | SH_FEAT_MOTION_BLUR)))
        shaderFeatures |= SH_FEAT_LIQUID_FINISH;

    const bool EXPLICIT_SCENE = ctx.sceneResources() && ctx.sceneResources()->bufferDescription().has_value();
    bool       skipCM         = !*PENABLECM || !m_cmSupported           /* CM unsupported or disabled */
        || (!EXPLICIT_SCENE && ctx.m_data.pMonitor->doesNoShaderCM())   /* monitor-only optimization */
        || !SOURCE_IMAGE_DESCRIPTION->needsCM(TARGET_IMAGE_DESCRIPTION) /* Source and target have matching image descriptions */
        ;

    SCMSettings settings          = {};
    bool        mirrorOnlyTonemap = false;
    if (!skipCM) {
        settings = Render::renderer()->getCMSettings(ctx, SOURCE_IMAGE_DESCRIPTION, TARGET_IMAGE_DESCRIPTION, surface.valid() ? surface.lock() : nullptr, true,
                                                     ctx.m_data.pMonitor->m_sdrMinLuminance, ctx.m_data.pMonitor->m_sdrMaxLuminance, true);

        // the unmodified SDR copy of HDR content always needs an HDR -> SDR tonemap, even if the main target doesn't
        const bool SRC_IS_HDR =
            settings.sourceTF == CM_TRANSFER_FUNCTION_ST2084_PQ || settings.sourceTF == CM_TRANSFER_FUNCTION_HLG || settings.sourceTF == CM_TRANSFER_FUNCTION_EXT_LINEAR;
        mirrorOnlyTonemap = !TARGET_IMAGE_DESCRIPTION->value().icc.present && !settings.needsTonemap && SRC_IS_HDR && (globalFeatures(ctx) & SH_FEAT_MIRROR);

        skipCM = !mirrorOnlyTonemap && isNoOpConversion(SOURCE_IMAGE_DESCRIPTION, TARGET_IMAGE_DESCRIPTION, settings);
    }

    if (ctx.m_data.pMonitor->needsACopyFB())
        LOG(Log::TRACE, "CM: render to FB skip={} {} -> {}", skipCM, SOURCE_IMAGE_DESCRIPTION->value(), TARGET_IMAGE_DESCRIPTION->value());

    if (data.allowDim && ctx.m_data.currentWindow &&
        (ctx.m_data.currentWindow->presentation().notRespondingTint() > 0 || ctx.m_data.currentWindow->presentation().dimPercent() > 0))
        shaderFeatures |= SH_FEAT_TINT;

    if (ROUNDING.isRounded()) {
        shaderFeatures |= SH_FEAT_ROUNDING;
        if (tex && tex->minFilter != GL_LINEAR_MIPMAP_LINEAR && newBox.w > 0.0 && newBox.h > 0.0) {
            double srcW = tex->m_size.x;
            double srcH = tex->m_size.y;
            if (data.allowCustomUV && data.primarySurfaceUVTopLeft != Vector2D(-1, -1)) {
                srcW *= std::abs(data.primarySurfaceUVBottomRight.x - data.primarySurfaceUVTopLeft.x);
                srcH *= std::abs(data.primarySurfaceUVBottomRight.y - data.primarySurfaceUVTopLeft.y);
            }
            if (tex->m_transform % 2 == 1)
                std::swap(srcW, srcH);
            if (srcW > newBox.w * 1.75 || srcH > newBox.h * 1.75)
                shaderFeatures |= SH_FEAT_DOWNSCALE_AA;
        }
    }

    static auto PLIQUIDENABLED    = CConfigValue<Config::INTEGER>("decoration:lerp_liquid:enabled");
    static auto PLIQUIDSHAPECOLOR = CConfigValue<Config::INTEGER>("decoration:lerp_liquid:shape_color");
    CHyprColor  liquidKeyColor;
    if (data.liquidUnblend && *PLIQUIDENABLED) {
        liquidKeyColor = CHyprColor(*PLIQUIDSHAPECOLOR);
        if (liquidKeyColor.a > 0.F)
            shaderFeatures |= SH_FEAT_LIQUID_KEY;
    }

    if (!skipCM) {
        shaderFeatures |= SH_FEAT_CM;

        // tonemap = off only applies to the main target, the mirror always needs the tonemap shader to clip
        const int MIRROR_TONEMAP_MODE = settings.tonemapMode == 0 ? 1 : settings.tonemapMode;

        if (TARGET_IMAGE_DESCRIPTION->value().icc.present)
            shaderFeatures |= SH_FEAT_ICC;
        else {
            if (settings.needsTonemap || mirrorOnlyTonemap)
                shaderFeatures |= SH_FEAT_TONEMAP;

            if (!data.finalMonitorCM && settings.needsSDRmod)
                shaderFeatures |= SH_FEAT_SDR_MOD;
        }

        if (!shader)
            shader = getShaderVariant(SH_FRAG_SURFACE, shaderFeatures | globalFeatures(ctx), settings.sourceTF, settings.targetTF);
        shader = useShader(shader);

        passCMUniforms(shader, SOURCE_IMAGE_DESCRIPTION, TARGET_IMAGE_DESCRIPTION, true, ctx.m_data.pMonitor->m_sdrMinLuminance, ctx.m_data.pMonitor->m_sdrMaxLuminance, settings);

        // negative mode tells the shader to skip the main tonemap and only tonemap the mirror
        if (mirrorOnlyTonemap)
            shader->setUniformInt(SHADER_TONEMAP_MODE, -MIRROR_TONEMAP_MODE);
    } else {
        if (!shader)
            shader = getShaderVariant(SH_FRAG_SURFACE, shaderFeatures | globalFeatures(ctx));
        shader = useShader(shader);
    }

    shader->setUniformFloat(SHADER_ALPHA, alpha);

    if (shaderFeatures & SH_FEAT_LIQUID_KEY)
        shader->setUniformFloat4(SHADER_LIQUID_KEY, sc<float>(liquidKeyColor.r * liquidKeyColor.a), sc<float>(liquidKeyColor.g * liquidKeyColor.a),
                                 sc<float>(liquidKeyColor.b * liquidKeyColor.a), sc<float>(liquidKeyColor.a));

    if (shaderFeatures & SH_FEAT_BLUR) {
        const auto BLUR_UV_REF = ctx.m_data.pMonitor ? ctx.m_data.pMonitor->m_transformedSize : data.blurredBG->m_size;
        const auto BLURUV      = resolveBlurUV(newBox, BLUR_UV_REF);
        Vector2D   uvOffset    = BLURUV.pos();
        Vector2D   uvSize      = BLURUV.size();
        if (data.allowCustomUV && data.primarySurfaceUVTopLeft != Vector2D(-1, -1)) {
            const Vector2D surfSpan = data.primarySurfaceUVBottomRight - data.primarySurfaceUVTopLeft;
            if (std::abs(surfSpan.x) > 1e-6 && std::abs(surfSpan.y) > 1e-6) {
                uvSize   = {BLURUV.w / surfSpan.x, BLURUV.h / surfSpan.y};
                uvOffset = {BLURUV.x - data.primarySurfaceUVTopLeft.x * uvSize.x, BLURUV.y - data.primarySurfaceUVTopLeft.y * uvSize.y};
            }
        }

        shader->setUniformInt(SHADER_BLURRED_BG, 1);
        shader->setUniformFloat(SHADER_BLUR_ALPHA, data.blurA);
        shader->setUniformFloat2(SHADER_UV_OFFSET, uvOffset.x, uvOffset.y);
        shader->setUniformFloat2(SHADER_UV_SIZE, uvSize.x, uvSize.y);

        if (!(shaderFeatures & SH_FEAT_LIQUID_FINISH))
            uploadBlurShapes(shader, data.blurShapes);

        setActiveTexture(GL_TEXTURE0 + 1);
        data.blurredBG->bind();
    }

    if (shaderFeatures & SH_FEAT_LIQUID_FINISH) {
        shader->setUniformFloat(SHADER_LIQUID_UV_SCALE, 1.0F);
        SBlurContext bctx;
        bctx.liquid          = true;
        bctx.liquidMaskCache = data.liquidMaskCache;
        bctx.shape           = data.liquidDirectShape;
        bctx.blurShapes      = data.blurShapes;
        const SBlurMaterialContext mctx{.blurContext = bctx, .outputDamage = ctx.m_data.damage, .strength = data.liquidDirectStrength};
        Render::GL::bindLiquidFinish(*this, ctx, shader, mctx, 2);
    }

    if (shaderFeatures & SH_FEAT_BLUR_MATTE) {
        shader->setUniformInt(SHADER_BLUR_ALPHA_MATTE, 2);

        setActiveTexture(GL_TEXTURE0 + 2);
        data.blurAlphaMatte->bind();
    }

    if (shaderFeatures & SH_FEAT_DISCARD) {
        shader->setUniformInt(SHADER_DISCARD_OPAQUE, !!(data.discardMode & DISCARD_OPAQUE));
        shader->setUniformInt(SHADER_DISCARD_ALPHA, !!(data.discardMode & DISCARD_ALPHA));
        shader->setUniformFloat(SHADER_DISCARD_ALPHA_VALUE, data.discardOpacity);
    }

    if (shaderFeatures & SH_FEAT_ROUNDING) {
        CBox roundingBounds = newBox;
        if (data.roundingBox.has_value()) {
            roundingBounds = *data.roundingBox;
            ctx.m_data.renderModif.applyToBox(roundingBounds);
        }
        const auto TOPLEFT  = roundingBounds.pos();
        const auto FULLSIZE = roundingBounds.size();
        // Rounded corners (scale radius proportionally with renderModif so downscaled windows keep crisp proportions)
        const float modifScale = ctx.m_data.renderModif.combinedScale();
        shader->setUniformFloat2(SHADER_TOP_LEFT, TOPLEFT.x, TOPLEFT.y);
        shader->setUniformFloat2(SHADER_FULL_SIZE, FULLSIZE.x, FULLSIZE.y);
        const auto ROUND = (data.round * modifScale).clamped(FULLSIZE);
        shader->setUniformFloat4(SHADER_RADIUS, ROUND.topLeft, ROUND.topRight, ROUND.bottomRight, ROUND.bottomLeft);
        shader->setUniformFloat(SHADER_ROUNDING_POWER, data.roundingPower);
    }

    if (data.motionBlur.enabled) {
        CBox motionPrev   = data.motionBlur.previous;
        CBox motionCurr   = data.motionBlur.current;
        CBox motionSource = data.motionBlur.source;
        m_renderData.renderModif.applyToBox(motionPrev);
        m_renderData.renderModif.applyToBox(motionCurr);

        shader->setUniformFloat4(SHADER_MOTION_PREV_BOX, motionPrev.x, motionPrev.y, motionPrev.w, motionPrev.h);
        shader->setUniformFloat4(SHADER_MOTION_CURR_BOX, motionCurr.x, motionCurr.y, motionCurr.w, motionCurr.h);
        shader->setUniformFloat4(SHADER_MOTION_SOURCE_BOX, motionSource.x, motionSource.y, motionSource.w, motionSource.h);
        shader->setUniformFloat2(SHADER_MOTION_SOURCE_TEX_ORIGIN, data.motionBlur.sourceTexOrigin.x, data.motionBlur.sourceTexOrigin.y);
        shader->setUniformFloat2(SHADER_MOTION_SOURCE_TEX_SIZE, data.motionBlur.sourceTexSize.x, data.motionBlur.sourceTexSize.y);
        shader->setUniformInt(SHADER_MOTION_SAMPLES, data.motionBlur.samples);
    } else if (shaderFeatures & SH_FEAT_GENIE_BLUR) {
        shader->setUniformFloat4(SHADER_GENIE_UV_RECT, sc<float>(data.genieBlur.uvRect.x), sc<float>(data.genieBlur.uvRect.y),
                                 sc<float>(data.genieBlur.uvRect.x + data.genieBlur.uvRect.w), sc<float>(data.genieBlur.uvRect.y + data.genieBlur.uvRect.h));
        shader->setUniformFloat3(SHADER_GENIE_VEL, data.genieBlur.velY, data.genieBlur.velX, data.genieBlur.velXPinch);
    }

    if (shaderFeatures & SH_FEAT_GENIE_WARP) {
        shader->setUniformFloat3(SHADER_GENIE_WARP_FUNNEL, data.genieWarp.sSlope, data.genieWarp.sOffset, data.genieWarp.bend);
        shader->setUniformFloat4(SHADER_GENIE_WARP_EDGES, data.genieWarp.frameX0, data.genieWarp.frameX1, data.genieWarp.targetX0, data.genieWarp.targetX1);
        shader->setUniformFloat4(SHADER_GENIE_WARP_BOUNDS, data.genieWarp.boundU0, data.genieWarp.boundU1, data.genieWarp.snapU0, data.genieWarp.snapUInvW);
    }

    if (data.allowDim && ctx.m_data.currentWindow) {
        if (ctx.m_data.currentWindow->presentation().notRespondingTint() > 0) {
            const auto DIM = ctx.m_data.currentWindow->presentation().notRespondingTint();
            shader->setUniformFloat3(SHADER_TINT, 1.f - DIM, 1.f - DIM, 1.f - DIM);
        } else if (ctx.m_data.currentWindow->presentation().dimPercent() > 0) {
            const auto DIM = ctx.m_data.currentWindow->presentation().dimPercent();
            shader->setUniformFloat3(SHADER_TINT, 1.f - DIM, 1.f - DIM, 1.f - DIM);
        }
    }

    return shader;
}

static GLenum wrapModeToGl(const uint8_t wrapMode) {
    if (wrapMode == WRAP_CLAMP_TO_EDGE)
        return GL_CLAMP_TO_EDGE;
    else if (wrapMode == WRAP_REPEAT)
        return GL_REPEAT;
    else {
        RASSERT(false, "Invalid wrap mode")
        return 0;
    }
}

void CHyprOpenGLImpl::renderTextureInternal(CRenderContext& ctx, SP<ITexture> tex, const CBox& box, const STextureRenderData& data) {
    RASSERT(ctx.m_data.pMonitor, "Tried to render texture without begin()!");
    RASSERT(tex, "Attempted to draw nullptr texture!");
    RASSERT(tex->ok(), "Attempted to draw invalid texture!");

    TRACY_GPU_ZONE("RenderTextureInternalWithDamage");

    if (data.damage->empty())
        return;

    CBox newBox = box;
    ctx.m_data.renderModif.applyToBox(newBox);

    // get the needed transform for this texture
    // wl_surface::set_buffer_transform: "The compositor applies the inverse of this transformation whenever it uses the buffer contents."
    Hyprutils::Math::eTransform TRANSFORM = Math::invertTransform(tex->m_transform);

    const auto&                 glMatrix = Render::renderer()->projectBoxToTarget(ctx, newBox, TRANSFORM);

    const bool                  useScreenShader = ctx.m_gl.applyFinalShader;

    SP<ITexture>                drawTex = tex;
    if (!useScreenShader && !ctx.m_data.useNearestNeighbor && !ctx.readOnlyEffects() && (tex->m_type == TEXTURE_RGBA || tex->m_type == TEXTURE_RGBX) &&
        tex->m_transform == HYPRUTILS_TRANSFORM_NORMAL && tex->m_size.x >= 128.0 && tex->m_size.y >= 128.0 && !data.discardActive && !data.motionBlur.enabled &&
        !data.genieBlur.enabled && newBox.w > 0.0 && newBox.h > 0.0) {
        double srcW = tex->m_size.x;
        double srcH = tex->m_size.y;
        if (data.allowCustomUV && data.primarySurfaceUVTopLeft != Vector2D(-1, -1)) {
            srcW *= std::abs(data.primarySurfaceUVBottomRight.x - data.primarySurfaceUVTopLeft.x);
            srcH *= std::abs(data.primarySurfaceUVBottomRight.y - data.primarySurfaceUVTopLeft.y);
        }
        if (srcW >= newBox.w * 1.9 || srcH >= newBox.h * 1.9) {
            if (auto mipTex = m_halfMipCache.get(*this, ctx, tex))
                drawTex = mipTex;
        }
    }

    setActiveTexture(GL_TEXTURE0);
    drawTex->bind();

    drawTex->setTexParameter(GL_TEXTURE_WRAP_S, wrapModeToGl(data.wrapX));
    drawTex->setTexParameter(GL_TEXTURE_WRAP_T, wrapModeToGl(data.wrapY));

    if (ctx.m_data.useNearestNeighbor) {
        drawTex->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        drawTex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    } else {
        drawTex->setTexParameter(GL_TEXTURE_MAG_FILTER, drawTex->magFilter);
        drawTex->setTexParameter(GL_TEXTURE_MIN_FILTER, drawTex->minFilter);
    }

    auto shader = useScreenShader ? renderScreenShaderInternal(ctx) : renderToFBInternal(ctx, drawTex, data, drawTex->m_type, newBox);

    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, glMatrix.getMatrix());
    shader->setUniformInt(SHADER_TEX, 0);
    const bool CUSTOMUV = data.allowCustomUV && data.primarySurfaceUVTopLeft != Vector2D(-1, -1);

    if (CUSTOMUV) {
        const float u0 = data.primarySurfaceUVTopLeft.x;
        const float v0 = data.primarySurfaceUVTopLeft.y;
        const float u1 = data.primarySurfaceUVBottomRight.x;
        const float v1 = data.primarySurfaceUVBottomRight.y;
        shader->setUniformFloat4(SHADER_TEX_UV_RECT, u0, v0, (u1 - u0) - 1.0F, (v1 - v0) - 1.0F);
    } else
        shader->setUniformFloat4(SHADER_TEX_UV_RECT, 0.0F, 0.0F, 0.0F, 0.0F);

    bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));

    if (!ctx.m_data.clipBox.empty() || !data.clipRegion.empty()) {
        CRegion damageClip = ctx.m_data.clipBox;

        if (!data.clipRegion.empty()) {
            if (ctx.m_data.clipBox.empty())
                damageClip = data.clipRegion;
            else
                damageClip.intersect(data.clipRegion);
        }

        damageClip.intersect(*data.damage);

        if (!damageClip.empty())
            drawArraysWithDamage(ctx, damageClip, ctx.m_data.transformDamage, GL_TRIANGLE_STRIP, 4);
    } else {
        drawArraysWithDamage(ctx, *data.damage, ctx.m_data.transformDamage, GL_TRIANGLE_STRIP, 4);
    }
}

void CHyprOpenGLImpl::renderTextureMesh(CRenderContext& ctx, SP<ITexture> tex, const CBox& box, const std::vector<SMeshRenderVertex>& vertices, STextureRenderData data) {
    RASSERT(ctx.m_data.pMonitor, "Tried to render texture mesh without begin()!");
    RASSERT(tex, "Attempted to draw nullptr texture mesh!");
    RASSERT(tex->ok(), "Attempted to draw invalid texture mesh!");

    if (!data.damage || data.damage->empty() || vertices.empty())
        return;

    if (const auto surf = data.surface ? data.surface : ctx.m_data.surface.lock())
        waitSurfaceScanoutFence(surf);

    CBox newBox = box;
    ctx.m_data.renderModif.applyToBox(newBox);

    Hyprutils::Math::eTransform TRANSFORM = tex->m_transform;

    const auto&                 glMatrix = Render::renderer()->projectBoxToTarget(ctx, newBox, TRANSFORM);

    setActiveTexture(GL_TEXTURE0);
    tex->bind();

    tex->setTexParameter(GL_TEXTURE_WRAP_S, wrapModeToGl(data.wrapX));
    tex->setTexParameter(GL_TEXTURE_WRAP_T, wrapModeToGl(data.wrapY));

    if (ctx.m_data.useNearestNeighbor) {
        tex->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        tex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    } else {
        tex->setTexParameter(GL_TEXTURE_MAG_FILTER, tex->magFilter);
        tex->setTexParameter(GL_TEXTURE_MIN_FILTER, tex->minFilter);
    }

    auto shader = renderToFBInternal(ctx, tex, data, tex->m_type, newBox);

    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, glMatrix.getMatrix());
    shader->setUniformInt(SHADER_TEX, 0);
    shader->setUniformFloat4(SHADER_TEX_UV_RECT, 0.0F, 0.0F, 0.0F, 0.0F);
    const GLint uvVao = shader->getUniformLocation(SHADER_SHADER_UV_VAO);
    const GLint uvVbo = shader->getUniformLocation(SHADER_SHADER_UV_VBO);
    bindVertexArray(uvVao != 0 ? sc<GLuint>(uvVao) : sharedUvVao());
    bindArrayBuffer(uvVbo != 0 ? sc<GLuint>(uvVbo) : sharedUvVbo());
    glBufferData(GL_ARRAY_BUFFER, sizeof(SMeshRenderVertex) * vertices.size(), vertices.data(), GL_STREAM_DRAW);

    auto drawMeshRegion = [&](const CRegion& reg) {
        if (reg.empty())
            return;
        if (!ctx.m_data.clipBox.empty() || !data.clipRegion.empty()) {
            CRegion damageClip = ctx.m_data.clipBox;

            if (!data.clipRegion.empty()) {
                if (ctx.m_data.clipBox.empty())
                    damageClip = data.clipRegion;
                else
                    damageClip.intersect(data.clipRegion);
            }

            damageClip.intersect(reg);

            if (!damageClip.empty())
                drawArraysWithDamage(ctx, damageClip, ctx.m_data.transformDamage, GL_TRIANGLES, sc<GLsizei>(vertices.size()));
        } else {
            drawArraysWithDamage(ctx, reg, ctx.m_data.transformDamage, GL_TRIANGLES, sc<GLsizei>(vertices.size()));
        }
    };

    if (data.opaqueDamage && !data.opaqueDamage->empty()) {
        CRegion blendDmg = data.damage->copy().subtract(*data.opaqueDamage);
        blend(false);
        drawMeshRegion(*data.opaqueDamage);
        blend(true);
        if (!blendDmg.empty())
            drawMeshRegion(blendDmg);
    } else {
        drawMeshRegion(*data.damage);
    }
}

void CHyprOpenGLImpl::renderTexturePrimitive(CRenderContext& ctx, SP<ITexture> tex, const CBox& box) {
    RASSERT(ctx.m_data.pMonitor, "Tried to render texture without begin()!");
    RASSERT((tex->ok()), "Attempted to draw nullptr texture!");

    TRACY_GPU_ZONE("RenderTexturePrimitive");

    if (ctx.m_data.damage.empty())
        return;

    if (const auto surf = ctx.m_data.surface.lock())
        waitSurfaceScanoutFence(surf);

    CBox newBox = box;
    ctx.m_data.renderModif.applyToBox(newBox);

    // get transform
    const auto& glMatrix = Render::renderer()->projectBoxToTarget(ctx, newBox);

    setActiveTexture(GL_TEXTURE0);
    tex->bind();

    // ensure the final blit uses the desired sampling filter
    // when cursor zoom is active we want nearest-neighbor (no anti-aliasing)
    if (ctx.m_data.useNearestNeighbor) {
        tex->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        tex->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    } else {
        tex->setTexParameter(GL_TEXTURE_MAG_FILTER, tex->magFilter);
        tex->setTexParameter(GL_TEXTURE_MIN_FILTER, tex->minFilter);
    }

    auto shader = useShader(getShaderVariant(SH_FRAG_PASSTHRURGBA));
    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, glMatrix.getMatrix());
    shader->setUniformInt(SHADER_TEX, 0);
    bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));

    drawArraysWithDamage(ctx, ctx.m_data.damage, ctx.m_data.transformDamage, GL_TRIANGLE_STRIP, 4);

    disableScissor();
}

void CHyprOpenGLImpl::renderTextureMatte(CRenderContext& ctx, SP<ITexture> tex, const CBox& box, SP<IFramebuffer> matte) {
    RASSERT(ctx.m_data.pMonitor, "Tried to render texture without begin()!");
    RASSERT((tex->ok()), "Attempted to draw nullptr texture!");

    TRACY_GPU_ZONE("RenderTextureMatte");

    CBox newBox = box;
    ctx.m_data.renderModif.applyToBox(newBox);

    if (const auto surf = ctx.m_data.surface.lock())
        waitSurfaceScanoutFence(surf);

    // get transform
    const auto& glMatrix = Render::renderer()->projectBoxToTarget(ctx, newBox);

    auto        shader = useShader(getShaderVariant(SH_FRAG_MATTE, globalFeatures(ctx)));
    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, glMatrix.getMatrix());
    shader->setUniformInt(SHADER_TEX, 0);
    shader->setUniformInt(SHADER_ALPHA_MATTE, 1);

    setActiveTexture(GL_TEXTURE0);
    tex->bind();

    setActiveTexture(GL_TEXTURE0 + 1);
    auto matteTex = matte->getTexture();
    matteTex->bind();

    bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));

    drawArraysWithDamage(ctx, ctx.m_data.damage, ctx.m_data.transformDamage, GL_TRIANGLE_STRIP, 4);

    disableScissor();
}

void CHyprOpenGLImpl::renderTextureWithBlurInternal(CRenderContext& ctx, SP<ITexture> tex, const CBox& box, const STextureRenderData& data) {
    auto& m_renderData = ctx.m_data;
    RASSERT(m_renderData.pMonitor, "Tried to render texture with blur without begin()!");

    TRACY_GPU_ZONE("RenderTextureWithBlur");

    static auto PPROPORTIONAL      = CConfigValue<Config::BOOL>("decoration:blur:proportional");
    static auto PBLURIGNOREOPACITY = CConfigValue<Config::BOOL>("decoration:blur:ignore_opacity");
    static auto PBLEND             = CConfigValue<Config::BOOL>("render:use_shader_blur_blend");
    auto        PSURFACE           = Desktop::View::CWLSurface::fromResource(data.surface);
    const bool  HAS_PROTO_BLUR_REG = PSURFACE && PSURFACE->m_hasBackgroundEffect && !PSURFACE->m_blurRegion.empty();
    const auto  NEEDS_STENCIL      = data.discardMode != 0 && (!data.blockBlurOptimization || (data.discardMode & DISCARD_ALPHA));
    // Use single-pass shader blur blending (with zero-alpha masking) unless ext-background-effect-v1 clips blur separately.
    const bool CAN_SHADER_BLEND =
        !HAS_PROTO_BLUR_REG && tex->m_transform == HYPRUTILS_TRANSFORM_NORMAL && data.wrapX == WRAP_CLAMP_TO_EDGE && data.wrapY == WRAP_CLAMP_TO_EDGE && box.rot == 0;
    const bool  SHADERBLEND    = CAN_SHADER_BLEND && (*PBLEND || data.forceBlurBlend || !data.blockBlurOptimization || data.currentLS.expired());
    const float EFF_BLUR_ALPHA = (*PBLURIGNOREOPACITY ? data.blurA : data.a * data.blurA) * data.overallA;
    bool        wroteStencil   = false;
    if (!SHADERBLEND && data.blurredBG) {

        if (NEEDS_STENCIL && m_renderData.currentFB && m_renderData.currentFB->ensureStencilAttached()) {
            CBox stencilBox = box;
            ctx.m_data.renderModif.applyToBox(stencilBox);
            stencilBox.expand(2.0).round();
            if (data.damage && !data.damage->empty())
                stencilBox = stencilBox.intersection(data.damage->copy().getExtents());
            scissor(ctx, stencilBox, ctx.m_data.transformDamage);
            glStencilMask(0xFF);
            glClearStencil(0);
            glClear(GL_STENCIL_BUFFER_BIT);
            wroteStencil = true;

            setCapStatus(GL_STENCIL_TEST, true);

            glStencilFunc(GL_ALWAYS, 1, 0xFF);
            glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);

            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);

            renderTexture(ctx, tex, box,
                          STextureRenderData{
                              .damage                      = &ctx.m_data.damage,
                              .a                           = data.a,
                              .round                       = data.round,
                              .roundingPower               = data.roundingPower,
                              .roundingBox                 = data.roundingBox,
                              .discardActive               = true,
                              .allowCustomUV               = true,
                              .wrapX                       = data.wrapX,
                              .wrapY                       = data.wrapY,
                              .discardMode                 = data.discardMode,
                              .discardOpacity              = data.discardOpacity,
                              .clipRegion                  = data.clipRegion,
                              .currentLS                   = data.currentLS,
                              .primarySurfaceUVTopLeft     = ctx.m_data.primarySurfaceUVTopLeft,
                              .primarySurfaceUVBottomRight = ctx.m_data.primarySurfaceUVBottomRight,
                          }); // discard opaque and alpha < discardOpacity

            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

            glStencilFunc(GL_EQUAL, 1, 0xFF);
            glStencilMask(0x00);
            glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        }

        // stencil done. Render everything.
        const CBox monitorSpaceBox = box;

        // handle ext-background-effect-v1 blur region if specified
        CRegion blurClipRegion = data.clipRegion;
        bool    skipBlurPass   = false;
        if (HAS_PROTO_BLUR_REG) {
            CRegion        protocolBlur = PSURFACE->m_blurRegion.copy();
            const Vector2D SURF_SIZE    = PSURFACE->resource() ? PSURFACE->resource()->m_current.size : Vector2D{};
            if (SURF_SIZE.x > 0 && SURF_SIZE.y > 0) {
                protocolBlur.intersect(CBox{0, 0, SURF_SIZE.x, SURF_SIZE.y});
                protocolBlur.scale(Vector2D{box.width / SURF_SIZE.x, box.height / SURF_SIZE.y});
            } else {
                protocolBlur.scale(m_renderData.pMonitor->m_scale);
                protocolBlur.intersect(CBox{0, 0, box.width, box.height});
            }
            protocolBlur.translate(box.pos());
            m_renderData.renderModif.applyToRegion(protocolBlur);
            if (blurClipRegion.empty())
                blurClipRegion = protocolBlur;
            else
                blurClipRegion.intersect(protocolBlur);
            skipBlurPass = blurClipRegion.empty();
        }

        if (!skipBlurPass) {
            bool renderModif = ctx.m_data.renderModif.enabled;
            if (!data.blockBlurOptimization)
                ctx.m_data.renderModif.enabled = false;

            renderTextureInternal(ctx, data.blurredBG, box,
                                  STextureRenderData{
                                      .damage         = data.damage,
                                      .a              = EFF_BLUR_ALPHA,
                                      .round          = data.round,
                                      .roundingPower  = data.roundingPower,
                                      .roundingBox    = data.roundingBox,
                                      .discardActive  = false,
                                      .allowCustomUV  = true,
                                      .noAA           = false,
                                      .wrapX          = data.wrapX,
                                      .wrapY          = data.wrapY,
                                      .discardMode    = data.discardMode,
                                      .discardOpacity = data.discardOpacity,
                                      .clipRegion     = blurClipRegion,
                                      .currentLS      = data.currentLS,

                                      .primarySurfaceUVTopLeft     = monitorSpaceBox.pos() / m_renderData.pMonitor->m_transformedSize,
                                      .primarySurfaceUVBottomRight = (monitorSpaceBox.pos() + monitorSpaceBox.size()) / m_renderData.pMonitor->m_transformedSize,
                                  });

            ctx.m_data.renderModif.enabled = renderModif;
        }

        if (wroteStencil)
            setCapStatus(GL_STENCIL_TEST, false);
    }

    // draw window
    renderTextureInternal(ctx, tex, box,
                          STextureRenderData{
                              .blur             = SHADERBLEND,
                              .forceBlurBlend   = SHADERBLEND,
                              .blurA            = EFF_BLUR_ALPHA,
                              .blurredBG        = data.blurredBG,
                              .blurAlphaMatte   = data.blurAlphaMatte,
                              .damage           = data.damage,
                              .a                = data.a * data.overallA,
                              .round            = data.round,
                              .roundingPower    = data.roundingPower,
                              .roundingBox      = data.roundingBox,
                              .blurProportional = *PPROPORTIONAL,
                              .liquidUnblend    = data.liquidUnblend,
                              .blurMask         = data.blurMask,
                              .discardActive    = SHADERBLEND && NEEDS_STENCIL,
                              .allowCustomUV    = true,
                              .allowDim         = true,
                              .noAA             = false,
                              .wrapX            = data.wrapX,
                              .wrapY            = data.wrapY,
                              .discardMode      = data.discardMode,
                              .discardOpacity   = data.discardOpacity,
                              .clipRegion       = data.clipRegion,
                              .currentLS        = data.currentLS,

                              .primarySurfaceUVTopLeft     = ctx.m_data.primarySurfaceUVTopLeft,
                              .primarySurfaceUVBottomRight = ctx.m_data.primarySurfaceUVBottomRight,
                          });

    if (wroteStencil)
        GLFB(ctx.m_data.currentFB)->invalidate({GL_DEPTH_STENCIL_ATTACHMENT});
    disableScissor();
}

static CRegion clippedDamage(const CRenderContext& ctx, const CBox& box) {
    CRegion reg = ctx.m_data.damage.copy().intersect(box);
    if (ctx.m_data.clipBox.width != 0 && ctx.m_data.clipBox.height != 0)
        reg.intersect(ctx.m_data.clipBox);
    return reg;
}

static SShaderVariant getDecoVariant(CRenderContext& ctx) {
    const bool         IS_ICC   = Render::renderer()->workBufferImageDescription(ctx)->value().icc.present;
    const auto         settings = Render::renderer()->getCMSettings(ctx, getDefaultImageDescription(), Render::renderer()->workBufferImageDescription(ctx), nullptr, true,
                                                                    ctx.m_data.pMonitor->m_sdrMinLuminance, ctx.m_data.pMonitor->m_sdrMaxLuminance);

    ShaderFeatureFlags features = SH_FEAT_ROUNDING | SH_FEAT_CM | globalFeatures(ctx);
    if (IS_ICC)
        features |= SH_FEAT_ICC;
    else {
        if (settings.needsTonemap)
            features |= SH_FEAT_TONEMAP;
        if (settings.needsSDRmod)
            features |= SH_FEAT_SDR_MOD;
    }
    return {.features = features, .sourceTF = settings.sourceTF, .targetTF = settings.targetTF};
}

namespace {
    void subtractRoundedInterior(CRegion& region, const CBox& box, double edgeInset, double cornerInset) {
        if (std::abs(box.rot) >= 1e-5)
            return;
        if (box.width > 2.0 * cornerInset && box.height > 2.0 * edgeInset)
            region.subtract(CBox{box.x + cornerInset, box.y + edgeInset, box.width - 2.0 * cornerInset, box.height - 2.0 * edgeInset});
        if (box.width > 2.0 * edgeInset && box.height > 2.0 * cornerInset)
            region.subtract(CBox{box.x + edgeInset, box.y + cornerInset, box.width - 2.0 * edgeInset, box.height - 2.0 * cornerInset});
    }
}

void CHyprOpenGLImpl::renderBorder(CRenderContext& ctx, const CBox& box, const Config::CGradientValueData& grad, SBorderRenderData data) {
    auto& m_renderData = ctx.m_data;
    RASSERT((box.width > 0 && box.height > 0), "Tried to render rect with width/height < 0!");
    RASSERT(m_renderData.pMonitor, "Tried to render rect without begin()!");

    TRACY_GPU_ZONE("RenderBorder");

    if (ctx.m_data.damage.empty())
        return;

    CBox innerBox = box;
    ctx.m_data.renderModif.applyToBox(innerBox);

    if (data.borderSize < 1)
        return;

    const float modifScale       = ctx.m_data.renderModif.combinedScale();
    int         scaledBorderSize = borderSizeInPixels(data.borderSize, m_renderData.pMonitor->m_scale);
    scaledBorderSize             = std::round(scaledBorderSize * modifScale);

    // adjust box
    CBox newBox = innerBox;
    newBox.x -= scaledBorderSize;
    newBox.y -= scaledBorderSize;
    newBox.width += 2 * scaledBorderSize;
    newBox.height += 2 * scaledBorderSize;

    const auto round      = (data.round * modifScale).expanded(scaledBorderSize).clamped(newBox.size());
    const auto outerRound = data.outerRound == Math::SCornerRadii{-1.F} ? round : (data.outerRound * modifScale).clamped(newBox.size());

    CRegion    borderRegion = clippedDamage(ctx, newBox);
    const auto maxCornerR   = std::ceil(std::max(round.max(), outerRound.max()));
    const auto edgePad      = sc<double>(scaledBorderSize) + 2.0;
    subtractRoundedInterior(borderRegion, innerBox, edgePad, edgePad + maxCornerR);
    if (borderRegion.empty())
        return;

    const auto& glMatrix = Render::renderer()->projectBoxToTarget(ctx, newBox);

    const auto  BLEND = m_blend;
    blend(true);

    WP<CShader> shader;
    const bool  isSolidBorder = grad.m_colors.size() == 1;
    const auto  gradFeat      = isSolidBorder ? SH_FEAT_UNKNOWN : SH_FEAT_GRADIENT;

    const bool  skipCM = !m_cmSupported || !Render::renderer()->workBufferImageDescription(ctx)->needsCM(getDefaultImageDescription());
    if (!skipCM) {
        auto v = getDecoVariant(ctx);
        v.features |= gradFeat;
        shader = useShader(getShaderVariant(SH_FRAG_BORDER1, v));
        passCMUniforms(ctx, shader, getDefaultImageDescription());
    } else
        shader = useShader(getShaderVariant(SH_FRAG_BORDER1, SH_FEAT_ROUNDING | gradFeat | globalFeatures(ctx)));

    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, glMatrix.getMatrix());
    if (isSolidBorder) {
        shader->setUniformFloat4(SHADER_COLOR, sc<float>(grad.m_colors[0].r), sc<float>(grad.m_colors[0].g), sc<float>(grad.m_colors[0].b), sc<float>(grad.m_colors[0].a));
    } else {
        shader->setUniform4fv(SHADER_GRADIENT, grad.m_colorsOkLabA.size() / 4, grad.m_colorsOkLabA);
        shader->setUniformInt(SHADER_GRADIENT_LENGTH, grad.m_colorsOkLabA.size() / 4);
        shader->setUniformFloat(SHADER_ANGLE, sc<int>(grad.m_angle / (std::numbers::pi / 180.0)) % 360 * (std::numbers::pi / 180.0));
        shader->setUniformInt(SHADER_GRADIENT2_LENGTH, 0);

        // Transformed sources are drawn into a cropped canvas, but the gradient stays monitor-relative.
        const auto MONITOR_OFFSET = m_renderData.renderingTransformedSource ? box.pos() - innerBox.pos() : Vector2D{};
        const auto GRADIENT_UV    = resolveBorderGradientUV(newBox, m_renderData.pMonitor->m_transformedSize, grad.m_wholeMonitor, MONITOR_OFFSET);
        shader->setUniformFloat4(SHADER_GRADIENT_UV, GRADIENT_UV.x, GRADIENT_UV.y, GRADIENT_UV.w, GRADIENT_UV.h);
        shader->setUniformFloat4(SHADER_GRADIENT2_UV, 0.F, 0.F, 1.F, 1.F);
    }
    shader->setUniformFloat(SHADER_ALPHA, data.a);

    const auto TOPLEFT  = newBox.pos();
    const auto FULLSIZE = newBox.size();

    shader->setUniformFloat2(SHADER_TOP_LEFT, sc<float>(TOPLEFT.x), sc<float>(TOPLEFT.y));
    shader->setUniformFloat2(SHADER_FULL_SIZE, sc<float>(FULLSIZE.x), sc<float>(FULLSIZE.y));
    shader->setUniformFloat2(SHADER_FULL_SIZE_UNTRANSFORMED, sc<float>(newBox.width), sc<float>(newBox.height));
    shader->setUniformFloat4(SHADER_RADIUS, round.topLeft, round.topRight, round.bottomRight, round.bottomLeft);
    shader->setUniformFloat4(SHADER_RADIUS_OUTER, outerRound.topLeft, outerRound.topRight, outerRound.bottomRight, outerRound.bottomLeft);
    shader->setUniformFloat(SHADER_ROUNDING_POWER, data.roundingPower);
    shader->setUniformFloat(SHADER_THICK, scaledBorderSize);

    bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));

    drawArraysWithDamage(ctx, borderRegion, ctx.m_data.transformDamage, GL_TRIANGLE_STRIP, 4);

    disableScissor();
    blend(BLEND);
}

void CHyprOpenGLImpl::renderBorder(CRenderContext& ctx, const CBox& box, const Config::CGradientValueData& grad1, const Config::CGradientValueData& grad2, float lerp,
                                   SBorderRenderData data) {
    auto& m_renderData = ctx.m_data;
    RASSERT((box.width > 0 && box.height > 0), "Tried to render rect with width/height < 0!");
    RASSERT(m_renderData.pMonitor, "Tried to render rect without begin()!");

    TRACY_GPU_ZONE("RenderBorder2");

    if (ctx.m_data.damage.empty())
        return;

    CBox innerBox = box;
    ctx.m_data.renderModif.applyToBox(innerBox);

    if (data.borderSize < 1)
        return;

    const float modifScale       = ctx.m_data.renderModif.combinedScale();
    int         scaledBorderSize = borderSizeInPixels(data.borderSize, m_renderData.pMonitor->m_scale);
    scaledBorderSize             = std::round(scaledBorderSize * modifScale);

    // adjust box
    CBox newBox = innerBox;
    newBox.x -= scaledBorderSize;
    newBox.y -= scaledBorderSize;
    newBox.width += 2 * scaledBorderSize;
    newBox.height += 2 * scaledBorderSize;

    const auto round      = (data.round * modifScale).expanded(scaledBorderSize).clamped(newBox.size());
    const auto outerRound = data.outerRound == Math::SCornerRadii{-1.F} ? round : (data.outerRound * modifScale).clamped(newBox.size());

    CRegion    borderRegion = clippedDamage(ctx, newBox);
    const auto maxCornerR   = std::ceil(std::max(round.max(), outerRound.max()));
    const auto edgePad      = sc<double>(scaledBorderSize) + 2.0;
    subtractRoundedInterior(borderRegion, innerBox, edgePad, edgePad + maxCornerR);
    if (borderRegion.empty())
        return;

    const auto& glMatrix = Render::renderer()->projectBoxToTarget(ctx, newBox);

    const auto  BLEND = m_blend;
    blend(true);

    WP<CShader> shader;
    const bool  skipCM = !m_cmSupported || !Render::renderer()->workBufferImageDescription(ctx)->needsCM(getDefaultImageDescription());
    if (!skipCM) {
        auto v = getDecoVariant(ctx);
        v.features |= SH_FEAT_GRADIENT;
        shader = useShader(getShaderVariant(SH_FRAG_BORDER1, v));
        passCMUniforms(ctx, shader, getDefaultImageDescription());
    } else
        shader = useShader(getShaderVariant(SH_FRAG_BORDER1, SH_FEAT_ROUNDING | SH_FEAT_GRADIENT | globalFeatures(ctx)));

    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, glMatrix.getMatrix());
    shader->setUniform4fv(SHADER_GRADIENT, grad1.m_colorsOkLabA.size() / 4, grad1.m_colorsOkLabA);
    shader->setUniformInt(SHADER_GRADIENT_LENGTH, grad1.m_colorsOkLabA.size() / 4);
    shader->setUniformFloat(SHADER_ANGLE, sc<int>(grad1.m_angle / (std::numbers::pi / 180.0)) % 360 * (std::numbers::pi / 180.0));
    if (!grad2.m_colorsOkLabA.empty())
        shader->setUniform4fv(SHADER_GRADIENT2, grad2.m_colorsOkLabA.size() / 4, grad2.m_colorsOkLabA);
    shader->setUniformInt(SHADER_GRADIENT2_LENGTH, grad2.m_colorsOkLabA.size() / 4);
    shader->setUniformFloat(SHADER_ANGLE2, sc<int>(grad2.m_angle / (std::numbers::pi / 180.0)) % 360 * (std::numbers::pi / 180.0));
    shader->setUniformFloat(SHADER_ALPHA, data.a);
    shader->setUniformFloat(SHADER_GRADIENT_LERP, lerp);

    const auto MONITOR_OFFSET = m_renderData.renderingTransformedSource ? box.pos() - innerBox.pos() : Vector2D{};
    const auto GRADIENT_UV    = resolveBorderGradientUV(newBox, m_renderData.pMonitor->m_transformedSize, grad1.m_wholeMonitor, MONITOR_OFFSET);
    const auto GRADIENT2_UV   = resolveBorderGradientUV(newBox, m_renderData.pMonitor->m_transformedSize, grad2.m_wholeMonitor, MONITOR_OFFSET);
    shader->setUniformFloat4(SHADER_GRADIENT_UV, GRADIENT_UV.x, GRADIENT_UV.y, GRADIENT_UV.w, GRADIENT_UV.h);
    shader->setUniformFloat4(SHADER_GRADIENT2_UV, GRADIENT2_UV.x, GRADIENT2_UV.y, GRADIENT2_UV.w, GRADIENT2_UV.h);

    const auto TOPLEFT  = newBox.pos();
    const auto FULLSIZE = newBox.size();

    shader->setUniformFloat2(SHADER_TOP_LEFT, sc<float>(TOPLEFT.x), sc<float>(TOPLEFT.y));
    shader->setUniformFloat2(SHADER_FULL_SIZE, sc<float>(FULLSIZE.x), sc<float>(FULLSIZE.y));
    shader->setUniformFloat2(SHADER_FULL_SIZE_UNTRANSFORMED, sc<float>(newBox.width), sc<float>(newBox.height));
    shader->setUniformFloat4(SHADER_RADIUS, round.topLeft, round.topRight, round.bottomRight, round.bottomLeft);
    shader->setUniformFloat4(SHADER_RADIUS_OUTER, outerRound.topLeft, outerRound.topRight, outerRound.bottomRight, outerRound.bottomLeft);
    shader->setUniformFloat(SHADER_ROUNDING_POWER, data.roundingPower);
    shader->setUniformFloat(SHADER_THICK, scaledBorderSize);

    bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));

    drawArraysWithDamage(ctx, borderRegion, ctx.m_data.transformDamage, GL_TRIANGLE_STRIP, 4);

    disableScissor();
    blend(BLEND);
}

void CHyprOpenGLImpl::renderRoundedShadow(CRenderContext& ctx, const CBox& box, Math::SCornerRadii round, float roundingPower, int range, const Config::CGradientValueData& grad,
                                          float a, const Render::SWindowRenderPresentation& presentation) {
    renderRoundedShadow(ctx, box, round, roundingPower, range, grad, Config::CGradientValueData{}, 0.f, a, presentation);
}

void CHyprOpenGLImpl::renderRoundedShadow(CRenderContext& ctx, const CBox& box, Math::SCornerRadii round, float roundingPower, int range, const Config::CGradientValueData& grad1,
                                          const Config::CGradientValueData& grad2, float lerp, float a, const Render::SWindowRenderPresentation& presentation) {
    auto& m_renderData = ctx.m_data;
    RASSERT(m_renderData.pMonitor, "Tried to render shadow without begin()!");
    RASSERT((box.width > 0 && box.height > 0), "Tried to render shadow with width/height < 0!");

    if (ctx.m_data.damage.empty())
        return;

    TRACY_GPU_ZONE("RenderShadow");

    CBox newBox = box;
    ctx.m_data.renderModif.applyToBox(newBox);

    CRegion            drawRegion = clippedDamage(ctx, newBox);

    bool               hasCutout = false;
    Vector2D           cutoutTopLeft, cutoutBottomRight;
    Math::SCornerRadii cutoutRadius;
    if (ctx.m_data.currentWindow) {
        if (const auto PWINDOW = ctx.m_data.currentWindow.lock()) {
            if (const auto WINDOWBOX = PWINDOW->surfaceLogicalBox(); WINDOWBOX.has_value()) {
                CBox               cutoutLogical = WINDOWBOX.value();
                Math::SCornerRadii logicalRadii  = PWINDOW->presentation().surfaceRounding();
                TitleBarDecor::CTitleBar::expandOpaqueCutout(PWINDOW, a, cutoutLogical, logicalRadii);

                CBox scaledWindowBox = cutoutLogical;
                scaledWindowBox.translate(presentation.workspaceOffset + presentation.floatingOffset);
                scaledWindowBox.translate(-m_renderData.pMonitor->m_position);
                scaledWindowBox.scale(m_renderData.pMonitor->m_scale).round();
                m_renderData.renderModif.applyToBox(scaledWindowBox);

                cutoutTopLeft     = scaledWindowBox.pos() - newBox.pos();
                cutoutBottomRight = cutoutTopLeft + scaledWindowBox.size();
                cutoutRadius      = logicalRadii * m_renderData.pMonitor->m_scale * m_renderData.renderModif.combinedScale();
                cutoutRadius      = Math::SCornerRadii{std::round(cutoutRadius.topLeft), std::round(cutoutRadius.topRight), std::round(cutoutRadius.bottomRight),
                                                       std::round(cutoutRadius.bottomLeft)}
                                        .clamped(scaledWindowBox.size());
                hasCutout         = true;

                subtractRoundedInterior(drawRegion, scaledWindowBox, 2.0, std::ceil(cutoutRadius.max()) + 1.0);
            }
        }
    }
    if (drawRegion.empty())
        return;

    static auto PSHADOWPOWER = CConfigValue<Config::INTEGER>("decoration:shadow:render_power");

    const auto  SHADOWPOWER = std::clamp(sc<int>(*PSHADOWPOWER), 1, 4);

    const auto& glMatrix = Render::renderer()->projectBoxToTarget(ctx, newBox);

    const auto  BLEND_BEFORE = m_blend;
    blend(true);

    CHyprColor color;
    if (!grad1.m_colors.empty())
        color = grad1.m_colors[0];

    const auto converted     = Render::renderer()->getConvertedColor(ctx, color.stripA());
    const bool isSolidShadow = grad1.m_colorsOkLabA.size() <= 4 && grad2.m_colorsOkLabA.empty();
    const bool isPureBlack   = isSolidShadow && converted.r == 0.F && converted.g == 0.F && converted.b == 0.F;

    const auto  TF          = m_renderData.currentFB->imageDescription()->value().transferFunction;
    const bool  needsCM     = m_cmSupported && TF != CM_TRANSFER_FUNCTION_EXT_LINEAR && !isPureBlack;
    const auto  globalFeat  = globalFeatures(ctx);
    const float modifScale  = ctx.m_data.renderModif.combinedScale();
    const float scaledRange = range * modifScale;

    const auto  TOPLEFT     = Vector2D(scaledRange, scaledRange);
    const auto  BOTTOMRIGHT = Vector2D(newBox.width - scaledRange, newBox.height - scaledRange);
    const auto  FULLSIZE    = Vector2D(newBox.width, newBox.height);
    const auto  scaledRound = (round * modifScale).clamped(BOTTOMRIGHT - TOPLEFT);

    auto        isUniformRadii = [](const Math::SCornerRadii& r) {
        return std::abs(r.topRight - r.topLeft) < 1e-3F && std::abs(r.bottomRight - r.topLeft) < 1e-3F && std::abs(r.bottomLeft - r.topLeft) < 1e-3F;
    };

    const bool canUseNinePatch = isSolidShadow && !(globalFeat & SH_FEAT_MIRROR) && std::abs(newBox.rot) < 1e-5 && scaledRange >= 1.0F && isUniformRadii(scaledRound) &&
        (!needsCM || TF == CM_TRANSFER_FUNCTION_SRGB || TF == CM_TRANSFER_FUNCTION_EXT_SRGB);

    if (canUseNinePatch) {
        const bool symmetricUniformCutout = hasCutout && cutoutTopLeft.x >= 0.0 && cutoutTopLeft.y >= 0.0 && std::abs(cutoutTopLeft.x - cutoutTopLeft.y) < 0.5 &&
            std::abs((newBox.width - cutoutBottomRight.x) - cutoutTopLeft.x) < 0.5 && std::abs((newBox.height - cutoutBottomRight.y) - cutoutTopLeft.y) < 0.5 &&
            isUniformRadii(cutoutRadius);

        bool drewNinePatch = false;
        if (!hasCutout || symmetricUniformCutout) {
            const float cutoutInset = hasCutout ? sc<float>(cutoutTopLeft.x) : 0.0F;
            const float cutoutR     = hasCutout ? cutoutRadius.topLeft : 0.0F;
            const int   tileSize    = computeShadowNinePatchTileSize(scaledRange, scaledRound.topLeft, hasCutout, cutoutInset, cutoutR);
            if (tileSize <= CShadowNinePatchCache::MAX_TILE_SIZE && newBox.width >= sc<double>(2 * tileSize) && newBox.height >= sc<double>(2 * tileSize)) {
                const SShadowNinePatchKey npKey{
                    .rangeQ         = sc<int32_t>(std::lround(scaledRange * 16.0F)),
                    .radiusQ        = sc<int32_t>(std::lround(scaledRound.topLeft * 16.0F)),
                    .roundingPowerQ = sc<int32_t>(std::lround(roundingPower * 100.0F)),
                    .shadowPower    = SHADOWPOWER,
                    .hasCutout      = hasCutout,
                    .cutoutInsetQ   = hasCutout ? sc<int32_t>(std::lround(cutoutInset * 16.0F)) : 0,
                    .cutoutRadiusQ  = hasCutout ? sc<int32_t>(std::lround(cutoutR * 16.0F)) : 0,
                };
                drewNinePatch = m_shadowNinePatchCache.draw(*this, ctx, newBox, glMatrix.getMatrix(), drawRegion, npKey, converted, sc<float>(color.a) * a, needsCM);
            }
        }

        if (!drewNinePatch && hasCutout) {
            const int baseTileSize = computeShadowNinePatchTileSize(scaledRange, scaledRound.topLeft, false, 0.0F, 0.0F);
            if (baseTileSize <= CShadowNinePatchCache::MAX_TILE_SIZE && newBox.width >= sc<double>(2 * baseTileSize) && newBox.height >= sc<double>(2 * baseTileSize)) {
                const SShadowNinePatchKey baseKey{
                    .rangeQ         = sc<int32_t>(std::lround(scaledRange * 16.0F)),
                    .radiusQ        = sc<int32_t>(std::lround(scaledRound.topLeft * 16.0F)),
                    .roundingPowerQ = sc<int32_t>(std::lround(roundingPower * 100.0F)),
                    .shadowPower    = SHADOWPOWER,
                    .hasCutout      = false,
                    .cutoutInsetQ   = 0,
                    .cutoutRadiusQ  = 0,
                };
                const SShadowNinePatchCutout cutoutData{
                    .enabled       = true,
                    .topLeft       = cutoutTopLeft,
                    .bottomRight   = cutoutBottomRight,
                    .radii         = cutoutRadius,
                    .roundingPower = roundingPower,
                };
                drewNinePatch =
                    m_shadowNinePatchCache.draw(*this, ctx, newBox, glMatrix.getMatrix(), drawRegion, baseKey, converted, sc<float>(color.a) * a, needsCM, cutoutData);
            }
        }

        if (drewNinePatch) {
            disableScissor();
            blend(BLEND_BEFORE);
            return;
        }
    }

    const auto features = (needsCM ? SH_FEAT_CM : SH_FEAT_UNKNOWN) | (isSolidShadow ? SH_FEAT_UNKNOWN : SH_FEAT_GRADIENT) | globalFeat;
    auto       shader   = useShader(getShaderVariant(SH_FRAG_SHADOW, features, TF));

    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, glMatrix.getMatrix());

    shader->setUniformFloat4(SHADER_COLOR, converted.r, converted.g, converted.b, color.a);
    if (features & SH_FEAT_MIRROR)
        shader->setUniformFloat4(SHADER_COLOR_SRGB, color.r, color.g, color.b, color.a);

    if (!isSolidShadow) {
        shader->setUniform4fv(SHADER_GRADIENT, grad1.m_colorsOkLabA.size() / 4, grad1.m_colorsOkLabA);
        shader->setUniformInt(SHADER_GRADIENT_LENGTH, grad1.m_colorsOkLabA.size() / 4);
        shader->setUniformFloat(SHADER_ANGLE, sc<int>(grad1.m_angle / (std::numbers::pi / 180.0)) % 360 * (std::numbers::pi / 180.0));
        if (!grad2.m_colorsOkLabA.empty())
            shader->setUniform4fv(SHADER_GRADIENT2, grad2.m_colorsOkLabA.size() / 4, grad2.m_colorsOkLabA);
        shader->setUniformInt(SHADER_GRADIENT2_LENGTH, grad2.m_colorsOkLabA.size() / 4);
        shader->setUniformFloat(SHADER_ANGLE2, sc<int>(grad2.m_angle / (std::numbers::pi / 180.0)) % 360 * (std::numbers::pi / 180.0));
        shader->setUniformFloat(SHADER_GRADIENT_LERP, lerp);
    }
    shader->setUniformFloat(SHADER_ALPHA, a);

    // Rounded corners
    shader->setUniformFloat2(SHADER_TOP_LEFT, sc<float>(TOPLEFT.x), sc<float>(TOPLEFT.y));
    shader->setUniformFloat2(SHADER_BOTTOM_RIGHT, sc<float>(BOTTOMRIGHT.x), sc<float>(BOTTOMRIGHT.y));
    shader->setUniformFloat2(SHADER_FULL_SIZE, sc<float>(FULLSIZE.x), sc<float>(FULLSIZE.y));
    shader->setUniformFloat4(SHADER_RADIUS, scaledRound.topLeft, scaledRound.topRight, scaledRound.bottomRight, scaledRound.bottomLeft);
    shader->setUniformFloat(SHADER_ROUNDING_POWER, roundingPower);
    shader->setUniformFloat(SHADER_RANGE, scaledRange);
    shader->setUniformFloat(SHADER_SHADOW_POWER, SHADOWPOWER);
    shader->setUniformFloat2(SHADER_WINDOW_TOP_LEFT, hasCutout ? sc<float>(cutoutTopLeft.x) : -1.F, hasCutout ? sc<float>(cutoutTopLeft.y) : -1.F);
    shader->setUniformFloat2(SHADER_WINDOW_BOTTOM_RIGHT, hasCutout ? sc<float>(cutoutBottomRight.x) : -1.F, hasCutout ? sc<float>(cutoutBottomRight.y) : -1.F);
    shader->setUniformFloat4(SHADER_THICK, hasCutout ? cutoutRadius.topLeft : 0.F, hasCutout ? cutoutRadius.topRight : 0.F, hasCutout ? cutoutRadius.bottomRight : 0.F,
                             hasCutout ? cutoutRadius.bottomLeft : 0.F);

    bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));

    drawArraysWithDamage(ctx, drawRegion, ctx.m_data.transformDamage, GL_TRIANGLE_STRIP, 4);

    disableScissor();
    blend(BLEND_BEFORE);
}

void CHyprOpenGLImpl::renderInnerGlow(CRenderContext& ctx, const CBox& box, Math::SCornerRadii round, float roundingPower, int range, const Config::CGradientValueData& grad,
                                      int glowPower, float a) {
    renderInnerGlow(ctx, box, round, roundingPower, range, grad, Config::CGradientValueData{}, 0.f, glowPower, a);
}
void CHyprOpenGLImpl::renderInnerGlow(CRenderContext& ctx, const CBox& box, Math::SCornerRadii round, float roundingPower, int range, const Config::CGradientValueData& grad1,
                                      const Config::CGradientValueData& grad2, float lerp, int glowPower, float a) {
    auto& m_renderData = ctx.m_data;
    RASSERT(m_renderData.pMonitor, "Tried to render inner glow without begin()!");
    RASSERT((box.width > 0 && box.height > 0), "Tried to render inner glow with width/height < 0!");

    if (ctx.m_data.damage.empty())
        return;

    TRACY_GPU_ZONE("RenderInnerGlow");

    CBox newBox = box;
    ctx.m_data.renderModif.applyToBox(newBox);

    CRegion drawRegion = clippedDamage(ctx, newBox);
    if (drawRegion.empty())
        return;

    round                  = round.clamped(Vector2D{newBox.width, newBox.height});
    const double edgeInset = std::ceil(sc<double>(range) + 2.0);
    subtractRoundedInterior(drawRegion, newBox, edgeInset, std::ceil(sc<double>(range) + std::max(sc<double>(round.max()), sc<double>(range) / 6.0) + 2.0));
    if (drawRegion.empty())
        return;

    const auto  GLOWPOWER = std::clamp(glowPower, 1, 4);

    const auto& glMatrix = Render::renderer()->projectBoxToTarget(ctx, newBox);

    const auto  BLEND_BEFORE = m_blend;
    blend(true);

    CHyprColor color;
    if (!grad1.m_colors.empty())
        color = grad1.m_colors[0];

    const bool  isSolidGlow = grad1.m_colorsOkLabA.size() <= 4 && grad2.m_colorsOkLabA.empty();
    const auto  gradFeat    = isSolidGlow ? SH_FEAT_UNKNOWN : SH_FEAT_GRADIENT;

    WP<CShader> shader;
    const bool  skipCM = !m_cmSupported || !Render::renderer()->workBufferImageDescription(ctx)->needsCM(getDefaultImageDescription());
    if (!skipCM) {
        auto v = getDecoVariant(ctx);
        v.features |= gradFeat;
        shader = useShader(getShaderVariant(SH_FRAG_INNER_GLOW, v));
        passCMUniforms(ctx, shader, getDefaultImageDescription());
    } else
        shader = useShader(getShaderVariant(SH_FRAG_INNER_GLOW, gradFeat | globalFeatures(ctx)));

    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, glMatrix.getMatrix());
    shader->setUniformFloat4(SHADER_COLOR, color.r, color.g, color.b, color.a);

    if (!isSolidGlow) {
        shader->setUniform4fv(SHADER_GRADIENT, grad1.m_colorsOkLabA.size() / 4, grad1.m_colorsOkLabA);
        shader->setUniformInt(SHADER_GRADIENT_LENGTH, grad1.m_colorsOkLabA.size() / 4);
        shader->setUniformFloat(SHADER_ANGLE, sc<int>(grad1.m_angle / (std::numbers::pi / 180.0)) % 360 * (std::numbers::pi / 180.0));
        if (!grad2.m_colorsOkLabA.empty())
            shader->setUniform4fv(SHADER_GRADIENT2, grad2.m_colorsOkLabA.size() / 4, grad2.m_colorsOkLabA);
        shader->setUniformInt(SHADER_GRADIENT2_LENGTH, grad2.m_colorsOkLabA.size() / 4);
        shader->setUniformFloat(SHADER_ANGLE2, sc<int>(grad2.m_angle / (std::numbers::pi / 180.0)) % 360 * (std::numbers::pi / 180.0));
        shader->setUniformFloat(SHADER_GRADIENT_LERP, lerp);
    }
    shader->setUniformFloat(SHADER_ALPHA, a);

    const auto TOPLEFT     = Vector2D(0, 0);
    const auto BOTTOMRIGHT = Vector2D(newBox.width, newBox.height);
    const auto FULLSIZE    = Vector2D(newBox.width, newBox.height);

    shader->setUniformFloat2(SHADER_TOP_LEFT, sc<float>(TOPLEFT.x), sc<float>(TOPLEFT.y));
    shader->setUniformFloat2(SHADER_BOTTOM_RIGHT, sc<float>(BOTTOMRIGHT.x), sc<float>(BOTTOMRIGHT.y));
    shader->setUniformFloat2(SHADER_FULL_SIZE, sc<float>(FULLSIZE.x), sc<float>(FULLSIZE.y));
    shader->setUniformFloat4(SHADER_RADIUS, round.topLeft, round.topRight, round.bottomRight, round.bottomLeft);
    shader->setUniformFloat(SHADER_ROUNDING_POWER, roundingPower);
    shader->setUniformFloat(SHADER_RANGE, range);
    shader->setUniformFloat(SHADER_SHADOW_POWER, GLOWPOWER);

    bindVertexArray(shader->getUniformLocation(SHADER_SHADER_VAO));

    drawArraysWithDamage(ctx, drawRegion, ctx.m_data.transformDamage, GL_TRIANGLE_STRIP, 4);

    disableScissor();
    blend(BLEND_BEFORE);
}

bool CHyprOpenGLImpl::saveBufferForMirror(CRenderContext& ctx, const CBox& box) {
    const auto TEX = ctx.m_data.pMonitor->resources()->m_mirrorTex ? ctx.m_data.pMonitor->resources()->m_mirrorTex : ctx.m_data.currentFB->getTexture();
    if (!TEX) {
        LOG(Log::ERR, "Invalid source texture for mirror");
        return false;
    }
    auto              fb    = ctx.m_data.pMonitor->resources()->mirrorFB();
    auto              guard = Render::renderer()->bindTempFB(ctx, fb);

    const bool        OLD_CAPTURE_TONEMAP = ctx.m_captureTonemap;
    const CScopeGuard restoreCaptureTonemap([&] { ctx.m_captureTonemap = OLD_CAPTURE_TONEMAP; });
    ctx.m_captureTonemap = true;

    LOG(Log::TRACE, "CM: saveBufferForMirror {} -> {}", TEX->m_imageDescription->value(), ctx.m_data.currentFB->imageDescription()->value());

    blend(false);

    renderTexture(ctx, TEX, box,
                  STextureRenderData{
                      .damage        = &ctx.m_data.finalDamage,
                      .a             = 1.F,
                      .round         = 0,
                      .discardActive = false,
                      .allowCustomUV = false,
                  });

    blend(true);

    return true;
}

WP<CShader> CHyprOpenGLImpl::useShader(WP<CShader> prog) {
    if (m_currentProgram == prog->program())
        return prog;

    glUseProgram(prog->program());
    m_currentProgram = prog->program();

    return prog;
}

void CHyprOpenGLImpl::useRawProgram(GLuint prog) {
    if (m_currentProgram == prog)
        return;

    glUseProgram(prog);
    m_currentProgram = prog;
}

void CHyprOpenGLImpl::destroyMonitorResources(PHLMONITORREF pMonitor) {
    makeEGLCurrent();

    if (!Render::GL::gl())
        return;

    Render::GL::gl()->m_gpuTimer.destroyMonitor(pMonitor);

    auto TEXIT = Render::GL::gl()->m_monitorBGFBs.find(pMonitor);
    if (TEXIT != Render::GL::gl()->m_monitorBGFBs.end()) {
        TEXIT->second.reset();
        Render::GL::gl()->m_monitorBGFBs.erase(TEXIT);
    }

    releaseLiquidScratchFBs(*Render::GL::gl());

    if (pMonitor)
        LOG(Log::DEBUG, "Monitor {} -> destroyed all render data", pMonitor->m_name);
}

void CHyprOpenGLImpl::renderOffToMain(CRenderContext& ctx, SP<IFramebuffer> off) {
    CBox monbox = {0, 0, ctx.m_data.pMonitor->m_transformedSize.x, ctx.m_data.pMonitor->m_transformedSize.y};
    renderTexturePrimitive(ctx, off->getTexture(), monbox);
}

void CHyprOpenGLImpl::setViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    if (m_lastViewport.x == x && m_lastViewport.y == y && m_lastViewport.width == width && m_lastViewport.height == height)
        return;

    glViewport(x, y, width, height);
    m_lastViewport = {.x = x, .y = y, .width = width, .height = height};
}

void CHyprOpenGLImpl::setActiveTexture(GLenum texture) {
    if (m_activeTexture == texture)
        return;

    GLCALL(glActiveTexture(texture));
    m_activeTexture = texture;
}

void CHyprOpenGLImpl::bindTexture(GLenum target, GLuint texID) {
    if (m_activeTexture >= GL_TEXTURE0 && m_activeTexture < GL_TEXTURE0 + MAX_SHADOWED_TEX_UNITS) {
        const size_t unit = sc<size_t>(m_activeTexture - GL_TEXTURE0);
        if (target == GL_TEXTURE_2D) {
            if (m_boundTex2D[unit] == texID)
                return;
            m_boundTex2D[unit] = texID;
        } else if (target == GL_TEXTURE_EXTERNAL_OES) {
            if (m_boundTexExt[unit] == texID)
                return;
            m_boundTexExt[unit] = texID;
        }
    }

    GLCALL(glBindTexture(target, texID));
}

void CHyprOpenGLImpl::onTextureDeleted(GLuint texID) {
    if (texID == 0)
        return;

    for (size_t i = 0; i < MAX_SHADOWED_TEX_UNITS; ++i) {
        if (m_boundTex2D[i] == texID)
            m_boundTex2D[i] = 0;
        if (m_boundTexExt[i] == texID)
            m_boundTexExt[i] = 0;
    }
}

void CHyprOpenGLImpl::blendFunc(GLenum sfactor, GLenum dfactor) {
    if (m_blendSFactor == sfactor && m_blendDFactor == dfactor)
        return;

    GLCALL(glBlendFunc(sfactor, dfactor));
    m_blendSFactor = sfactor;
    m_blendDFactor = dfactor;
}

void CHyprOpenGLImpl::bindArrayBuffer(GLuint buffer) {
    if (m_boundArrayBuffer == buffer)
        return;

    GLCALL(glBindBuffer(GL_ARRAY_BUFFER, buffer));
    m_boundArrayBuffer = buffer;
}

void CHyprOpenGLImpl::bindVertexArray(GLuint vao) {
    if (m_boundVao == vao)
        return;

    GLCALL(glBindVertexArray(vao));
    m_boundVao = vao;
}

void CHyprOpenGLImpl::onVertexArrayDeleted(GLuint vao) {
    if (m_boundVao == vao)
        m_boundVao = 0;
}

void CHyprOpenGLImpl::bindFramebuffer(GLenum target, GLuint fb) {
    const bool DRAW = target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER;
    const bool READ = target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER;

    if ((DRAW || READ) && (!DRAW || m_boundDrawFB == fb) && (!READ || m_boundReadFB == fb))
        return;

    GLCALL(glBindFramebuffer(target, fb));

    if (DRAW)
        m_boundDrawFB = fb;
    if (READ)
        m_boundReadFB = fb;
}

void CHyprOpenGLImpl::onFramebufferDeleted(GLuint fb) {
    if (m_boundDrawFB == fb)
        m_boundDrawFB = 0;
    if (m_boundReadFB == fb)
        m_boundReadFB = 0;

    // Normalize every saved binding now, before GL can reuse the deleted name.
    for (auto guard = m_bindingGuard; guard; guard = guard->m_previous) {
        if (guard->m_drawFB == fb)
            guard->m_drawFB = 0;
        if (guard->m_readFB == fb)
            guard->m_readFB = 0;
    }
}

CFramebufferBindingGuard::CFramebufferBindingGuard(WP<CHyprOpenGLImpl> backend) : m_backend(std::move(backend)) {
    if (!m_backend)
        return;

    m_previous                = m_backend->m_bindingGuard;
    m_drawFB                  = m_backend->m_boundDrawFB;
    m_readFB                  = m_backend->m_boundReadFB;
    const auto& viewport      = m_backend->m_lastViewport;
    m_viewport                = {viewport.x, viewport.y, viewport.width, viewport.height};
    m_backend->m_bindingGuard = this;
}

CFramebufferBindingGuard::~CFramebufferBindingGuard() {
    if (!m_backend)
        return;

    RASSERT(m_backend->m_bindingGuard == this, "Framebuffer binding guards must unwind in order");
    m_backend->m_bindingGuard = m_previous;
    m_backend->bindFramebuffer(GL_DRAW_FRAMEBUFFER, m_drawFB);
    m_backend->bindFramebuffer(GL_READ_FRAMEBUFFER, m_readFB);
    m_backend->setViewport(m_viewport[0], m_viewport[1], m_viewport[2], m_viewport[3]);
}

void CHyprOpenGLImpl::setCapStatus(int cap, bool status) {
    const auto getCapIndex = [cap]() {
        switch (cap) {
            case GL_BLEND: return CAP_STATUS_BLEND;
            case GL_SCISSOR_TEST: return CAP_STATUS_SCISSOR_TEST;
            case GL_STENCIL_TEST: return CAP_STATUS_STENCIL_TEST;
            default: return CAP_STATUS_END;
        }
    };

    auto idx = getCapIndex();

    if (idx == CAP_STATUS_END) {
        if (status)
            GLCALL(glEnable(cap))
        else
            GLCALL(glDisable(cap));

        return;
    }

    if (m_capStatus[idx] == status)
        return;

    if (status) {
        m_capStatus[idx] = status;
        GLCALL(glEnable(cap));
    } else {
        m_capStatus[idx] = status;
        GLCALL(glDisable(cap));
    }
}

bool CHyprOpenGLImpl::getCapStatus(int cap) const {
    switch (cap) {
        case GL_BLEND: return m_capStatus[CAP_STATUS_BLEND];
        case GL_SCISSOR_TEST: return m_capStatus[CAP_STATUS_SCISSOR_TEST];
        case GL_STENCIL_TEST: return m_capStatus[CAP_STATUS_STENCIL_TEST];
        default: return false;
    }
}

std::vector<uint64_t> CHyprOpenGLImpl::getDRMFormatModifiers(DRMFormat drmFormat) {
    SDRMFormat format;

    for (const auto& fmt : m_drmFormats) {
        if (fmt.drmFormat == drmFormat) {
            format = fmt;
            break;
        }
    }

    return format.modifiers;
}

bool CHyprOpenGLImpl::explicitSyncSupported() {
    return m_exts.EGL_ANDROID_native_fence_sync_ext;
}

bool CHyprOpenGLImpl::fp16Supported() {
    return m_fp16Supported;
}

WP<CShader> CHyprOpenGLImpl::getShaderVariant(ePreparedFragmentShader frag, ShaderFeatureFlags features, eTransferFunction sourceTF, eTransferFunction targetTF) {
    return getShaderVariant(frag, SShaderVariant{.features = features, .sourceTF = sourceTF, .targetTF = targetTF});
}

bool CHyprOpenGLImpl::hasShaderVariant(ePreparedFragmentShader frag, const SShaderVariant& variant) const {
    return m_shaders && m_shaders->fragVariants[frag].contains(variant);
}

WP<CShader> CHyprOpenGLImpl::getShaderVariant(ePreparedFragmentShader frag, const SShaderVariant& variant) {
    auto& variants = m_shaders->fragVariants[frag];
    auto  it       = variants.find(variant);

    if (it == variants.end()) {
        if (auto inFlight = m_shaderPrewarmer.takeInFlight(frag, variant)) {
            if (inFlight->finishProgramAsync(true)) {
                it = variants.emplace(variant, std::move(inFlight)).first;
                return it->second;
            }
        }

        auto shader = makeShared<CShader>();

        LOG(Log::INFO, "compiling feature set {} (TFs {} -> {}) for {}", variant.features, sc<int>(variant.sourceTF), sc<int>(variant.targetTF), FRAG_SHADERS[frag]);

        const auto fragSrc = Render::shaderLoader()->getVariantSource(frag, variant);

        if (!shader->createProgram(m_shaders->TEXVERTSRC, fragSrc, true, true))
            LOG(Log::ERR, "shader features {} failed for {}", variant.features, FRAG_SHADERS[frag]);

        if (!shader->loadedFromBinaryCache())
            scheduleShaderCompilerRelease();

        it = variants.emplace(variant, std::move(shader)).first;
        return it->second;
    }

    ASSERT(it->second);
    return it->second;
}

static constexpr auto SHADER_COMPILER_RELEASE_DELAY = std::chrono::seconds(10);

// compiles tend to come in bursts, release once they've settled
void CHyprOpenGLImpl::scheduleShaderCompilerRelease() {
    m_shaderCompilerReleaseTimer->updateTimeout(SHADER_COMPILER_RELEASE_DELAY);
}

static constexpr auto IDLE_VRAM_TRIM_DELAY = std::chrono::seconds(120);

void                  CHyprOpenGLImpl::scheduleIdleVramTrim() {
    if (m_idleVramTrimTimer && !m_idleVramTrimTimer->armed())
        m_idleVramTrimTimer->updateTimeout(IDLE_VRAM_TRIM_DELAY);
}

void CHyprOpenGLImpl::trimIdleCaches(const PHLMONITOR& /*monitor*/, bool aggressive) {
    const auto now = std::chrono::steady_clock::now();

    makeEGLCurrent();

    bool       anyRemaining = m_halfMipCache.trimIdle(now, IDLE_VRAM_TRIM_DELAY, aggressive);

    if (aggressive)
        m_shadowNinePatchCache.clear(this);

    const bool hasLiquidScratch = std::ranges::any_of(m_liquidScratchFBs, [](const auto& fb) { return fb && fb->isAllocated(); }) || !m_liquidFinalFBPool.empty();
    if (hasLiquidScratch) {
        if (aggressive || (now - m_liquidScratchLastUsed) >= IDLE_VRAM_TRIM_DELAY)
            releaseLiquidScratchFBs(*this);
        else
            anyRemaining = true;
    }

    if (anyRemaining && !aggressive)
        scheduleIdleVramTrim();
}

std::vector<SDRMFormat> CHyprOpenGLImpl::getDRMFormats() {
    return m_drmFormats;
}

void SRenderModifData::applyToBox(CBox& box) {
    if (!enabled)
        return;

    for (auto const& [type, val] : modifs) {
        try {
            switch (type) {
                case RMOD_TYPE_SCALE: box.scale(std::any_cast<float>(val)); break;
                case RMOD_TYPE_SCALECENTER: box.scaleFromCenter(std::any_cast<float>(val)); break;
                case RMOD_TYPE_TRANSLATE: box.translate(std::any_cast<Vector2D>(val)); break;
                case RMOD_TYPE_ROTATE: box.rot += std::any_cast<float>(val); break;
                case RMOD_TYPE_ROTATECENTER: {
                    const auto   THETA = std::any_cast<float>(val);
                    const double COS   = std::cos(THETA);
                    const double SIN   = std::sin(THETA);
                    box.rot += THETA;
                    const auto OLDPOS = box.pos();
                    box.x             = OLDPOS.x * COS - OLDPOS.y * SIN;
                    box.y             = OLDPOS.y * COS + OLDPOS.x * SIN;
                }
            }
        } catch (std::bad_any_cast& e) { LOG(Log::ERR, "BUG THIS OR PLUGIN ERROR: caught a bad_any_cast in SRenderModifData::applyToBox!"); }
    }
}

void SRenderModifData::applyToRegion(CRegion& rg) {
    if (!enabled)
        return;

    for (auto const& [type, val] : modifs) {
        try {
            switch (type) {
                case RMOD_TYPE_SCALE: rg.scale(std::any_cast<float>(val)); break;
                case RMOD_TYPE_SCALECENTER: rg.scale(std::any_cast<float>(val)); break;
                case RMOD_TYPE_TRANSLATE: rg.translate(std::any_cast<Vector2D>(val)); break;
                case RMOD_TYPE_ROTATE: /* TODO */
                case RMOD_TYPE_ROTATECENTER: break;
            }
        } catch (std::bad_any_cast& e) { LOG(Log::ERR, "BUG THIS OR PLUGIN ERROR: caught a bad_any_cast in SRenderModifData::applyToRegion!"); }
    }
}

float SRenderModifData::combinedScale() {
    if (!enabled)
        return 1;

    float scale = 1.f;
    for (auto const& [type, val] : modifs) {
        try {
            switch (type) {
                case RMOD_TYPE_SCALE: scale *= std::any_cast<float>(val); break;
                case RMOD_TYPE_SCALECENTER:
                case RMOD_TYPE_TRANSLATE:
                case RMOD_TYPE_ROTATE:
                case RMOD_TYPE_ROTATECENTER: break;
            }
        } catch (std::bad_any_cast& e) { LOG(Log::ERR, "BUG THIS OR PLUGIN ERROR: caught a bad_any_cast in SRenderModifData::combinedScale!"); }
    }
    return scale;
}

UP<CEGLSync> CEGLSync::create() {
    RASSERT(Render::GL::gl()->m_exts.EGL_ANDROID_native_fence_sync_ext, "Tried to create an EGL sync when syncs are not supported on the gpu");

    EGLSyncKHR sync = Render::GL::gl()->m_proc.eglCreateSyncKHR(Render::GL::gl()->m_eglDisplay, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);

    if UNLIKELY (sync == EGL_NO_SYNC_KHR) {
        LOG(Log::ERR, "eglCreateSyncKHR failed");
        return nullptr;
    }

    // we need to flush otherwise we might not get a valid fd
    glFlush();

    int fd = Render::GL::gl()->m_proc.eglDupNativeFenceFDANDROID(Render::GL::gl()->m_eglDisplay, sync);
    if UNLIKELY (fd == EGL_NO_NATIVE_FENCE_FD_ANDROID) {
        const auto ERR = eglGetError();
        LOG(Log::ERR, "eglDupNativeFenceFDANDROID failed: 0x{:x}", sc<int>(ERR));

        if (Render::GL::gl()->m_proc.eglDestroySyncKHR(Render::GL::gl()->m_eglDisplay, sync) != EGL_TRUE)
            LOG(Log::ERR, "eglDestroySyncKHR failed after eglDupNativeFenceFDANDROID failure");

        return nullptr;
    }

    UP<CEGLSync> eglSync(new CEGLSync);
    eglSync->m_fd    = CFileDescriptor(fd);
    eglSync->m_sync  = sync;
    eglSync->m_valid = true;

    return eglSync;
}

CEGLSync::~CEGLSync() {
    if UNLIKELY (m_sync == EGL_NO_SYNC_KHR)
        return;

    if UNLIKELY (Render::GL::gl() && Render::GL::gl()->m_proc.eglDestroySyncKHR(Render::GL::gl()->m_eglDisplay, m_sync) != EGL_TRUE)
        LOG(Log::ERR, "eglDestroySyncKHR failed");
}

bool CEGLSync::isValid() {
    return m_valid && m_sync != EGL_NO_SYNC_KHR && m_fd.isValid();
}
