#include "Shader.hpp"
#include "../errorOverlay/Overlay.hpp"
#include "../config/ConfigValue.hpp"
#include "OpenGL.hpp"
#include "gl/ShaderBinaryCache.hpp"
#include <bit>
#include <cmath>
#include <string_view>
#include <unordered_map>

#ifndef GL_COMPLETION_STATUS_KHR
#define GL_COMPLETION_STATUS_KHR 0x91B1
#endif

using namespace Render::GL;

static bool floatEqual(GLfloat a, GLfloat b) {
    return !std::isnan(a) && !std::isnan(b) && std::bit_cast<uint32_t>(a) == std::bit_cast<uint32_t>(b);
}

static bool compareFloat(const auto& a, const auto& b) {
    if (a.size() != b.size())
        return false;

    for (size_t i = 0; i < a.size(); ++i)
        if (!floatEqual(a[i], b[i]))
            return false;

    return true;
}

CShader::CShader() {
    m_uniformLocations.fill(-1);
}

CShader::~CShader() {
    destroy();
}

void CShader::logShaderError(const GLuint& shader, bool program, bool silent) {
    GLint maxLength = 0;
    if (program)
        glGetProgramiv(shader, GL_INFO_LOG_LENGTH, &maxLength);
    else
        glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &maxLength);

    std::vector<GLchar> errorLog(maxLength);
    if (program)
        glGetProgramInfoLog(shader, maxLength, &maxLength, errorLog.data());
    else
        glGetShaderInfoLog(shader, maxLength, &maxLength, errorLog.data());
    std::string errorStr(errorLog.begin(), errorLog.end());

    const auto  FULLERROR = (program ? "Screen shader parser: Error linking program:" : "Screen shader parser: Error compiling shader: ") + errorStr;

    LOG(Log::ERR, "Failed to link shader: {}", FULLERROR);

    if (!silent)
        ErrorOverlay::overlay()->queueError(FULLERROR);
}

GLuint CShader::compileShader(const GLuint& type, std::string src, bool dynamic, bool silent) {
    auto shader = glCreateShader(type);

    auto shaderSource = src.c_str();

    glShaderSource(shader, 1, &shaderSource, nullptr);
    glCompileShader(shader);

    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);

    if (dynamic) {
        if (ok == GL_FALSE) {
            logShaderError(shader, false, silent);
            return 0;
        }
    } else {
        if (ok != GL_TRUE)
            logShaderError(shader, false);
        RASSERT(ok != GL_FALSE, "compileShader() failed! GL_COMPILE_STATUS not OK!");
    }

    return shader;
}

bool CShader::createProgram(const std::string& vert, const std::string& frag, bool dynamic, bool silent) {
    m_loadedFromCache          = false;
    const bool        useCache = ShaderBinaryCache::isEnabled();
    const std::string cacheKey = useCache ? ShaderBinaryCache::computeKey(vert, frag) : std::string{};

    if (useCache) {
        auto cachedProg = glCreateProgram();
        if (ShaderBinaryCache::tryLoad(cachedProg, cacheKey)) {
            m_program         = cachedProg;
            m_loadedFromCache = true;
            getUniformLocations();
            createVao();
            return true;
        }
        glDeleteProgram(cachedProg);
    }

    auto vertCompiled = compileShader(GL_VERTEX_SHADER, vert, dynamic, silent);
    if (dynamic) {
        if (vertCompiled == 0)
            return false;
    } else
        RASSERT(vertCompiled, "Compiling shader failed. VERTEX nullptr! Shader source:\n\n{}", vert);

    auto fragCompiled = compileShader(GL_FRAGMENT_SHADER, frag, dynamic, silent);
    if (dynamic) {
        if (fragCompiled == 0) {
            glDeleteShader(vertCompiled);
            return false;
        }
    } else
        RASSERT(fragCompiled, "Compiling shader failed. FRAGMENT nullptr! Shader source:\n\n{}", frag);

    auto prog = glCreateProgram();
    glAttachShader(prog, vertCompiled);
    glAttachShader(prog, fragCompiled);
    if (useCache)
        glProgramParameteri(prog, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    glLinkProgram(prog);

    glDetachShader(prog, vertCompiled);
    glDetachShader(prog, fragCompiled);
    glDeleteShader(vertCompiled);
    glDeleteShader(fragCompiled);

    GLint ok;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (dynamic) {
        if (ok == GL_FALSE) {
            logShaderError(prog, true, silent);
            glDeleteProgram(prog);
            return false;
        }
    } else {
        if (ok != GL_TRUE)
            logShaderError(prog, true);
        RASSERT(ok != GL_FALSE, "createProgram() failed! GL_LINK_STATUS not OK!");
    }

    if (useCache)
        ShaderBinaryCache::save(prog, cacheKey);

    m_program = prog;

    getUniformLocations();
    createVao();
    return true;
}

bool CShader::beginProgramAsync(const std::string& vert, const std::string& frag) {
    m_loadedFromCache          = false;
    const bool        useCache = ShaderBinaryCache::isEnabled();
    const std::string cacheKey = useCache ? ShaderBinaryCache::computeKey(vert, frag) : std::string{};

    if (useCache) {
        auto cachedProg = glCreateProgram();
        if (ShaderBinaryCache::tryLoad(cachedProg, cacheKey)) {
            m_program         = cachedProg;
            m_loadedFromCache = true;
            getUniformLocations();
            createVao();
            return true;
        }
        glDeleteProgram(cachedProg);
    }

    auto vertShader = glCreateShader(GL_VERTEX_SHADER);
    auto vertPtr    = vert.c_str();
    glShaderSource(vertShader, 1, &vertPtr, nullptr);
    glCompileShader(vertShader);

    auto fragShader = glCreateShader(GL_FRAGMENT_SHADER);
    auto fragPtr    = frag.c_str();
    glShaderSource(fragShader, 1, &fragPtr, nullptr);
    glCompileShader(fragShader);

    auto prog = glCreateProgram();
    glAttachShader(prog, vertShader);
    glAttachShader(prog, fragShader);
    if (useCache)
        glProgramParameteri(prog, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    glLinkProgram(prog);

    m_pendingProg     = prog;
    m_pendingVert     = vertShader;
    m_pendingFrag     = fragShader;
    m_pendingCacheKey = cacheKey;
    return true;
}

bool CShader::isPendingAsync() const {
    return m_pendingProg != 0;
}

bool CShader::isPendingComplete() const {
    if (m_pendingProg == 0)
        return true;

    GLint completed = GL_FALSE;
    glGetProgramiv(m_pendingProg, GL_COMPLETION_STATUS_KHR, &completed);
    return completed == GL_TRUE;
}

bool CShader::finishProgramAsync(bool silent) {
    if (m_pendingProg == 0)
        return m_program != 0;

    const GLuint prog       = std::exchange(m_pendingProg, 0);
    const GLuint vertShader = std::exchange(m_pendingVert, 0);
    const GLuint fragShader = std::exchange(m_pendingFrag, 0);
    const auto   cacheKey   = std::exchange(m_pendingCacheKey, {});

    if (vertShader) {
        glDetachShader(prog, vertShader);
        glDeleteShader(vertShader);
    }
    if (fragShader) {
        glDetachShader(prog, fragShader);
        glDeleteShader(fragShader);
    }

    GLint ok = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (ok == GL_FALSE) {
        logShaderError(prog, true, silent);
        glDeleteProgram(prog);
        return false;
    }

    if (!cacheKey.empty())
        ShaderBinaryCache::save(prog, cacheKey);

    m_program = prog;
    getUniformLocations();
    createVao();
    return true;
}

bool CShader::loadedFromBinaryCache() const {
    return m_loadedFromCache;
}

void CShader::getUniformLocations() {
    static const std::unordered_map<std::string_view, eShaderUniform> UNIFORM_MAP = {
        {"proj", SHADER_PROJ},
        {"color", SHADER_COLOR},
        {"colorSRGB", SHADER_COLOR_SRGB},
        {"texMatte", SHADER_ALPHA_MATTE},
        {"texType", SHADER_TEX_TYPE},
        {"srcTFRange", SHADER_SRC_TF_RANGE},
        {"dstTFRange", SHADER_DST_TF_RANGE},
        {"bt1886Black", SHADER_BT1886_BLACK},
        {"targetPrimariesXYZ", SHADER_TARGET_PRIMARIES_XYZ},
        {"maxLuminance", SHADER_MAX_LUMINANCE},
        {"dstMaxLuminance", SHADER_DST_MAX_LUMINANCE},
        {"dstRefLuminance", SHADER_DST_REF_LUMINANCE},
        {"mirrorSdrWhite", SHADER_MIRROR_SDR_WHITE},
        {"mirrorSdrBlack", SHADER_MIRROR_SDR_BLACK},
        {"mirrorTF", SHADER_MIRROR_TF},
        {"sdrSaturation", SHADER_SDR_SATURATION},
        {"sdrBrightnessMultiplier", SHADER_SDR_BRIGHTNESS},
        {"convertMatrix", SHADER_CONVERT_MATRIX},
        {"iccLut3D", SHADER_LUT_3D},
        {"iccLutSize", SHADER_LUT_SIZE},
        {"tonemapMode", SHADER_TONEMAP_MODE},
        {"tex", SHADER_TEX},
        {"blurredBG", SHADER_BLURRED_BG},
        {"uvSize", SHADER_UV_SIZE},
        {"uvOffset", SHADER_UV_OFFSET},
        {"texUVRect", SHADER_TEX_UV_RECT},
        {"motionPrevBox", SHADER_MOTION_PREV_BOX},
        {"motionCurrBox", SHADER_MOTION_CURR_BOX},
        {"motionSourceBox", SHADER_MOTION_SOURCE_BOX},
        {"motionSourceTexOrigin", SHADER_MOTION_SOURCE_TEX_ORIGIN},
        {"motionSourceTexSize", SHADER_MOTION_SOURCE_TEX_SIZE},
        {"motionSamples", SHADER_MOTION_SAMPLES},
        {"genieUVRect", SHADER_GENIE_UV_RECT},
        {"genieVel", SHADER_GENIE_VEL},
        {"genieWarpFunnel", SHADER_GENIE_WARP_FUNNEL},
        {"genieWarpEdges", SHADER_GENIE_WARP_EDGES},
        {"genieWarpBounds", SHADER_GENIE_WARP_BOUNDS},
        {"blurAlphaMatte", SHADER_BLUR_ALPHA_MATTE},
        {"blurAlpha", SHADER_BLUR_ALPHA},
        {"alpha", SHADER_ALPHA},
        {"discardOpaque", SHADER_DISCARD_OPAQUE},
        {"discardAlpha", SHADER_DISCARD_ALPHA},
        {"discardAlphaValue", SHADER_DISCARD_ALPHA_VALUE},
        {"topLeft", SHADER_TOP_LEFT},
        {"bottomRight", SHADER_BOTTOM_RIGHT},
        {"windowTopLeft", SHADER_WINDOW_TOP_LEFT},
        {"windowBottomRight", SHADER_WINDOW_BOTTOM_RIGHT},
        {"fullSizeUntransformed", SHADER_FULL_SIZE_UNTRANSFORMED},
        {"radius", SHADER_RADIUS},
        {"radiusOuter", SHADER_RADIUS_OUTER},
        {"roundingPower", SHADER_ROUNDING_POWER},
        {"thick", SHADER_THICK},
        {"halfpixel", SHADER_HALFPIXEL},
        {"range", SHADER_RANGE},
        {"shadowPower", SHADER_SHADOW_POWER},
        {"useAlphaMatte", SHADER_USE_ALPHA_MATTE},
        {"tint", SHADER_TINT},
        {"gradient", SHADER_GRADIENT},
        {"gradientLength", SHADER_GRADIENT_LENGTH},
        {"gradient2", SHADER_GRADIENT2},
        {"gradient2Length", SHADER_GRADIENT2_LENGTH},
        {"angle", SHADER_ANGLE},
        {"angle2", SHADER_ANGLE2},
        {"gradientLerp", SHADER_GRADIENT_LERP},
        {"gradientUV", SHADER_GRADIENT_UV},
        {"gradient2UV", SHADER_GRADIENT2_UV},
        {"time", SHADER_TIME},
        {"distort", SHADER_DISTORT},
        {"wl_output", SHADER_WL_OUTPUT},
        {"contrast", SHADER_CONTRAST},
        {"passes", SHADER_PASSES},
        {"vibrancy", SHADER_VIBRANCY},
        {"vibrancy_darkness", SHADER_VIBRANCY_DARKNESS},
        {"brightness", SHADER_BRIGHTNESS},
        {"noise", SHADER_NOISE},
        {"glassRefraction", SHADER_GLASS_REFRACTION},
        {"glassSize", SHADER_GLASS_SIZE},
        {"glassRoughness", SHADER_GLASS_ROUGHNESS},
        {"glassPosition", SHADER_GLASS_POSITION},
        {"dropsPosition", SHADER_DROPS_POSITION},
        {"sharpTex", SHADER_SHARP_TEX},
        {"rippleCount", SHADER_RIPPLE_COUNT},
        {"rippleImpulses", SHADER_RIPPLE_IMPULSES},
        {"rippleParams", SHADER_RIPPLE_PARAMS},
        {"waterEnabled", SHADER_WATER_ENABLED},
        {"waterStateTex", SHADER_WATER_STATE_TEX},
        {"waterTexelSize", SHADER_WATER_TEXEL_SIZE},
        {"waterExtent", SHADER_WATER_EXTENT},
        {"waterRefraction", SHADER_WATER_REFRACTION},
        {"waterParams", SHADER_WATER_PARAMS},
        {"waterImpulseCount", SHADER_WATER_IMPULSE_COUNT},
        {"waterImpulses", SHADER_WATER_IMPULSES},
        {"fluidJarParticleTex", SHADER_FLUIDJAR_PARTICLE_TEX},
        {"fluidJarGraphTex", SHADER_FLUIDJAR_GRAPH_TEX},
        {"fluidJarTrackingTex", SHADER_FLUIDJAR_TRACKING_TEX},
        {"fluidJarVisualTex", SHADER_FLUIDJAR_VISUAL_TEX},
        {"fluidJarResolution", SHADER_FLUIDJAR_RESOLUTION},
        {"fluidJarGridSize", SHADER_FLUIDJAR_GRID_SIZE},
        {"fluidJarParticleCount", SHADER_FLUIDJAR_PARTICLE_COUNT},
        {"fluidJarFrame", SHADER_FLUIDJAR_FRAME},
        {"fluidJarDt", SHADER_FLUIDJAR_DT},
        {"fluidJarMass", SHADER_FLUIDJAR_MASS},
        {"fluidJarOldResolution", SHADER_FLUIDJAR_OLD_RESOLUTION},
        {"fluidJarOldGridSize", SHADER_FLUIDJAR_OLD_GRID_SIZE},
        {"fluidJarOldParticleCount", SHADER_FLUIDJAR_OLD_PARTICLE_COUNT},
        {"fluidJarTransform", SHADER_FLUIDJAR_TRANSFORM},
        {"fluidJarVelocityScale", SHADER_FLUIDJAR_VELOCITY_SCALE},
        {"fluidJarWallVelocities", SHADER_FLUIDJAR_WALL_VELOCITIES},
        {"fluidJarHistoryTex", SHADER_FLUIDJAR_HISTORY_TEX},
        {"fluidJarHistoryTransform", SHADER_FLUIDJAR_HISTORY_TRANSFORM},
        {"fluidJarHistoryFallback", SHADER_FLUIDJAR_HISTORY_FALLBACK},
        {"fluidJarExtent", SHADER_FLUIDJAR_EXTENT},
        {"fluidJarOutputTransform", SHADER_FLUIDJAR_OUTPUT_TRANSFORM},
        {"fluidJarOutputOffset", SHADER_FLUIDJAR_OUTPUT_OFFSET},
        {"fluidJarLogicalSize", SHADER_FLUIDJAR_LOGICAL_SIZE},
        {"fluidJarColor", SHADER_FLUIDJAR_COLOR},
        {"fluidJarRefraction", SHADER_FLUIDJAR_REFRACTION},
        {"fluidJarTransferFunction", SHADER_FLUIDJAR_TRANSFER_FUNCTION},
        {"fluidJarVisualResponse", SHADER_FLUIDJAR_VISUAL_RESPONSE},
        {"fluidJarStrength", SHADER_FLUIDJAR_STRENGTH},
        {"fluidJarTurbulence", SHADER_FLUIDJAR_TURBULENCE},
        {"fluidJarDistortion", SHADER_FLUIDJAR_DISTORTION},
        {"fluidJarEnabled", SHADER_FLUIDJAR_ENABLED},
        {"acrylicEnabled", SHADER_ACRYLIC_ENABLED},
        {"acrylicExtent", SHADER_ACRYLIC_EXTENT},
        {"acrylicRadius", SHADER_ACRYLIC_RADIUS},
        {"acrylicRoundingPower", SHADER_ACRYLIC_ROUNDING_POWER},
        {"acrylicRefraction", SHADER_ACRYLIC_REFRACTION},
        {"acrylicBulb", SHADER_ACRYLIC_BULB},
        {"acrylicClarity", SHADER_ACRYLIC_CLARITY},
        {"acrylicAberration", SHADER_ACRYLIC_ABERRATION},
        {"acrylicTint", SHADER_ACRYLIC_TINT},
        {"acrylicStrength", SHADER_ACRYLIC_STRENGTH},
        {"acrylicTransferFunction", SHADER_ACRYLIC_TRANSFER_FUNCTION},
        {"acrylicLuminanceScale", SHADER_ACRYLIC_LUMINANCE_SCALE},
        {"auroraIntensity", SHADER_AURORA_INTENSITY},
        {"auroraColor1", SHADER_AURORA_COLOR1},
        {"auroraColor2", SHADER_AURORA_COLOR2},
        {"auroraTransferFunction", SHADER_AURORA_TRANSFER_FUNCTION},
        {"hazeIntensity", SHADER_HAZE_INTENSITY},
        {"hazeIridescence", SHADER_HAZE_IRIDESCENCE},
        {"hazeTransferFunction", SHADER_HAZE_TRANSFER_FUNCTION},
        {"liquidKey", SHADER_LIQUID_KEY},
        {"liquidSdf", SHADER_LIQUID_SDF},
        {"liquidSdfRect", SHADER_LIQUID_SDF_RECT},
        {"liquidShapeExtent", SHADER_LIQUID_SHAPE_EXTENT},
        {"liquidShapeRadius", SHADER_LIQUID_SHAPE_RADIUS},
        {"blurShapeCount", SHADER_BLUR_SHAPE_COUNT},
        {"blurShapeExtents", SHADER_BLUR_SHAPE_EXTENTS},
        {"blurShapeParams", SHADER_BLUR_SHAPE_PARAMS},
        {"blurShapeBlend", SHADER_BLUR_SHAPE_BLEND},
        {"liquidSharpTex", SHADER_LIQUID_SHARP_TEX},
        {"liquidBezel", SHADER_LIQUID_BEZEL},
        {"liquidThickness", SHADER_LIQUID_THICKNESS},
        {"liquidDispersion", SHADER_LIQUID_DISPERSION},
        {"liquidTint", SHADER_LIQUID_TINT},
        {"liquidTintColor", SHADER_LIQUID_TINT_COLOR},
        {"liquidSaturation", SHADER_LIQUID_SATURATION},
        {"liquidDark", SHADER_LIQUID_DARK},
        {"liquidRim", SHADER_LIQUID_RIM},
        {"liquidSplay", SHADER_LIQUID_SPLAY},
        {"liquidUvScale", SHADER_LIQUID_UV_SCALE},
        {"liquidPxScale", SHADER_LIQUID_PX_SCALE},
        {"liquidGrain", SHADER_LIQUID_GRAIN},
        {"liquidStrength", SHADER_LIQUID_STRENGTH},
        {"liquidStyle", SHADER_LIQUID_STYLE},
        {"liquidLightDir", SHADER_LIQUID_LIGHT_DIR},
        {"liquidPointer", SHADER_LIQUID_POINTER},
        {"uvOrigin", SHADER_LIQUID_UV_ORIGIN},
        {"uvPerTexel", SHADER_LIQUID_UV_PER_TEXEL},
        {"maskPadding", SHADER_LIQUID_MASK_PADDING},
        {"alphaThreshold", SHADER_LIQUID_ALPHA_THRESHOLD},
        {"coverageAlpha", SHADER_LIQUID_COVERAGE_ALPHA},
        {"seedTex", SHADER_LIQUID_SEED_TEX},
        {"maskSize", SHADER_LIQUID_MASK_SIZE},
        {"jumpStep", SHADER_LIQUID_JUMP_STEP},
        {"texelScale", SHADER_LIQUID_TEXEL_SCALE},
        {"maxDistance", SHADER_LIQUID_MAX_DISTANCE},
        {"distTex", SHADER_LIQUID_DIST_TEX},
        {"direction", SHADER_LIQUID_DIRECTION},
        {"pointer_position", SHADER_POINTER},
        {"pointer_shape", SHADER_POINTER_SHAPE},
        {"pointer_switch_time", SHADER_POINTER_SWITCH_TIME},
        {"pointer_shape_previous", SHADER_POINTER_SHAPE_PREVIOUS},
        {"pointer_pressed_positions", SHADER_POINTER_PRESSED_POSITIONS},
        {"pointer_hidden", SHADER_POINTER_HIDDEN},
        {"pointer_killing", SHADER_POINTER_KILLING},
        {"pointer_pressed_times", SHADER_POINTER_PRESSED_TIMES},
        {"pointer_pressed_killed", SHADER_POINTER_PRESSED_KILLED},
        {"pointer_pressed_touched", SHADER_POINTER_PRESSED_TOUCHED},
        {"pointer_inactive_timeout", SHADER_POINTER_INACTIVE_TIMEOUT},
        {"pointer_last_active", SHADER_POINTER_LAST_ACTIVE},
        {"pointer_size", SHADER_POINTER_SIZE},
    };

    m_uniformLocations.fill(-1);

    m_uniformLocations[SHADER_POS_ATTRIB]       = glGetAttribLocation(m_program, "pos");
    m_uniformLocations[SHADER_TEX_ATTRIB]       = glGetAttribLocation(m_program, "texcoord");
    m_uniformLocations[SHADER_MATTE_TEX_ATTRIB] = glGetAttribLocation(m_program, "texcoordMatte");

    GLint activeCount = 0;
    glGetProgramiv(m_program, GL_ACTIVE_UNIFORMS, &activeCount);
    if (activeCount <= 0)
        return;

    GLint maxNameLen = 0;
    glGetProgramiv(m_program, GL_ACTIVE_UNIFORM_MAX_LENGTH, &maxNameLen);
    if (maxNameLen <= 0)
        return;

    std::array<GLchar, 128> stackBuf{};
    std::vector<GLchar>     heapBuf;
    GLchar*                 nameBuf = stackBuf.data();
    GLsizei                 bufSize = sc<GLsizei>(stackBuf.size());
    if (maxNameLen > bufSize) {
        heapBuf.resize(sc<size_t>(maxNameLen));
        nameBuf = heapBuf.data();
        bufSize = maxNameLen;
    }

    int fullSizePriority = 0;
    for (GLint i = 0; i < activeCount; ++i) {
        GLsizei length = 0;
        GLint   size   = 0;
        GLenum  type   = 0;
        glGetActiveUniform(m_program, sc<GLuint>(i), bufSize, &length, &size, &type, nameBuf);
        if (length <= 0)
            continue;

        std::string_view key{nameBuf, sc<size_t>(length)};
        if (key.ends_with("[0]"))
            key.remove_suffix(3);

        // compat for screenshaders: fullSize > screen_size > screenSize
        int compatPrio = 0;
        if (key == "fullSize")
            compatPrio = 3;
        else if (key == "screen_size")
            compatPrio = 2;
        else if (key == "screenSize")
            compatPrio = 1;

        if (compatPrio > 0) {
            if (compatPrio > fullSizePriority) {
                const GLint loc = glGetUniformLocation(m_program, nameBuf);
                if (loc != -1) {
                    m_uniformLocations[SHADER_FULL_SIZE] = loc;
                    fullSizePriority                     = compatPrio;
                }
            }
            continue;
        }

        if (const auto it = UNIFORM_MAP.find(key); it != UNIFORM_MAP.end())
            m_uniformLocations[it->second] = glGetUniformLocation(m_program, nameBuf);
    }
}

void CShader::createVao() {
    auto* gl = Render::GL::gl().get();
    if (gl && m_uniformLocations[SHADER_POS_ATTRIB] == 0 && (m_uniformLocations[SHADER_TEX_ATTRIB] == 1 || m_uniformLocations[SHADER_TEX_ATTRIB] == -1)) {
        m_usesSharedVao                          = true;
        m_uniformLocations[SHADER_SHADER_VAO]    = sc<GLint>(gl->sharedQuadVao());
        m_uniformLocations[SHADER_SHADER_VBO]    = sc<GLint>(gl->sharedQuadVbo());
        m_uniformLocations[SHADER_SHADER_UV_VAO] = 0;
        m_uniformLocations[SHADER_SHADER_UV_VBO] = 0;
        return;
    }

    m_usesSharedVao  = false;
    GLuint shaderVao = 0, shaderVbo = 0, shaderUvVao = 0, shaderUvVbo = 0;

    auto   bindVao = [gl](GLuint vao) {
        if (gl)
            gl->bindVertexArray(vao);
        else
            glBindVertexArray(vao);
    };
    auto bindVbo = [gl](GLuint vbo) {
        if (gl)
            gl->bindArrayBuffer(vbo);
        else
            glBindBuffer(GL_ARRAY_BUFFER, vbo);
    };

    glGenVertexArrays(1, &shaderVao);
    bindVao(shaderVao);

    if (m_uniformLocations[SHADER_POS_ATTRIB] != -1) {
        glGenBuffers(1, &shaderVbo);
        bindVbo(shaderVbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(fullVerts), fullVerts.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(m_uniformLocations[SHADER_POS_ATTRIB]);
        glVertexAttribPointer(m_uniformLocations[SHADER_POS_ATTRIB], 2, GL_FLOAT, GL_FALSE, sizeof(SVertex), (void*)offsetof(SVertex, x));
    }

    // UV VBO (static, default UVs never change)
    if (m_uniformLocations[SHADER_TEX_ATTRIB] != -1 && shaderVbo != 0) {
        bindVbo(shaderVbo);
        glEnableVertexAttribArray(m_uniformLocations[SHADER_TEX_ATTRIB]);
        glVertexAttribPointer(m_uniformLocations[SHADER_TEX_ATTRIB], 2, GL_FLOAT, GL_FALSE, sizeof(SVertex), (void*)offsetof(SVertex, u));
    }

    // second, streamed pair, only bound by draws that override the UVs
    if (m_uniformLocations[SHADER_TEX_ATTRIB] != -1 && shaderVbo != 0) {
        glGenVertexArrays(1, &shaderUvVao);
        bindVao(shaderUvVao);

        glGenBuffers(1, &shaderUvVbo);
        bindVbo(shaderUvVbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(fullVerts), fullVerts.data(), GL_DYNAMIC_DRAW);
        glEnableVertexAttribArray(m_uniformLocations[SHADER_POS_ATTRIB]);
        glVertexAttribPointer(m_uniformLocations[SHADER_POS_ATTRIB], 2, GL_FLOAT, GL_FALSE, sizeof(SVertex), (void*)offsetof(SVertex, x));
        glEnableVertexAttribArray(m_uniformLocations[SHADER_TEX_ATTRIB]);
        glVertexAttribPointer(m_uniformLocations[SHADER_TEX_ATTRIB], 2, GL_FLOAT, GL_FALSE, sizeof(SVertex), (void*)offsetof(SVertex, u));
    }

    bindVao(0);
    bindVbo(0);

    m_uniformLocations[SHADER_SHADER_VAO]    = shaderVao;
    m_uniformLocations[SHADER_SHADER_VBO]    = shaderVbo;
    m_uniformLocations[SHADER_SHADER_UV_VAO] = shaderUvVao;
    m_uniformLocations[SHADER_SHADER_UV_VBO] = shaderUvVbo;

    RASSERT(m_uniformLocations[SHADER_SHADER_VAO] >= 0, "SHADER_SHADER_VAO could not be created");
    RASSERT(m_uniformLocations[SHADER_SHADER_VBO] >= 0, "SHADER_SHADER_VBO could not be created");
    RASSERT(m_uniformLocations[SHADER_SHADER_UV_VAO] >= 0, "SHADER_SHADER_UV_VAO could not be created");
    RASSERT(m_uniformLocations[SHADER_SHADER_UV_VBO] >= 0, "SHADER_SHADER_UV_VBO could not be created");
}

void CShader::setUniformInt(eShaderUniform location, GLint v0) {
    if (m_uniformLocations.at(location) == -1)
        return;

    auto& cached = uniformStatus.at(location);

    if (cached.index() != 0 && std::get<GLint>(cached) == v0)
        return;

    cached = v0;

    GLCALL(glUniform1i(m_uniformLocations[location], v0));
}

void CShader::setUniformInt2(eShaderUniform location, GLint v0, GLint v1) {
    if (m_uniformLocations.at(location) == -1)
        return;

    auto& cached = uniformStatus.at(location);

    if (cached.index() != 0) {
        const auto& val = std::get<std::array<GLint, 2>>(cached);
        if (val[0] == v0 && val[1] == v1)
            return;
    }

    cached = std::array<GLint, 2>{v0, v1};

    GLCALL(glUniform2i(m_uniformLocations[location], v0, v1));
}

void CShader::setUniformFloat(eShaderUniform location, GLfloat v0) {
    if (m_uniformLocations.at(location) == -1)
        return;

    auto& cached = uniformStatus.at(location);

    if (cached.index() != 0) {
        auto val = std::get<GLfloat>(cached);
        if (floatEqual(val, v0))
            return;
    }

    cached = v0;
    GLCALL(glUniform1f(m_uniformLocations[location], v0));
}

void CShader::setUniformFloat2(eShaderUniform location, GLfloat v0, GLfloat v1) {
    if (m_uniformLocations.at(location) == -1)
        return;

    auto& cached = uniformStatus.at(location);

    if (cached.index() != 0) {
        const auto& val = std::get<std::array<GLfloat, 2>>(cached);
        if (floatEqual(val[0], v0) && floatEqual(val[1], v1))
            return;
    }

    cached = std::array<GLfloat, 2>{v0, v1};
    GLCALL(glUniform2f(m_uniformLocations[location], v0, v1));
}

void CShader::setUniformFloat3(eShaderUniform location, GLfloat v0, GLfloat v1, GLfloat v2) {
    if (m_uniformLocations.at(location) == -1)
        return;

    auto& cached = uniformStatus.at(location);

    if (cached.index() != 0) {
        const auto& val = std::get<std::array<GLfloat, 3>>(cached);
        if (floatEqual(val[0], v0) && floatEqual(val[1], v1) && floatEqual(val[2], v2))
            return;
    }

    cached = std::array<GLfloat, 3>{v0, v1, v2};
    GLCALL(glUniform3f(m_uniformLocations[location], v0, v1, v2));
}

void CShader::setUniformFloat4(eShaderUniform location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) {
    if (m_uniformLocations.at(location) == -1)
        return;

    auto& cached = uniformStatus.at(location);

    if (cached.index() != 0) {
        const auto& val = std::get<std::array<GLfloat, 4>>(cached);
        if (floatEqual(val[0], v0) && floatEqual(val[1], v1) && floatEqual(val[2], v2) && floatEqual(val[3], v3))
            return;
    }

    cached = std::array<GLfloat, 4>{v0, v1, v2, v3};
    GLCALL(glUniform4f(m_uniformLocations[location], v0, v1, v2, v3));
}

void CShader::setUniformMatrix3fv(eShaderUniform location, GLsizei count, GLboolean transpose, const std::array<GLfloat, 9>& value) {
    if (m_uniformLocations.at(location) == -1)
        return;

    auto& cached = uniformStatus.at(location);

    if (cached.index() != 0) {
        const auto& val = std::get<SUniformMatrix3Data>(cached);
        if (val.count == count && val.transpose == transpose && compareFloat(val.value, value))
            return;
    }

    cached = SUniformMatrix3Data{.count = count, .transpose = transpose, .value = value};
    GLCALL(glUniformMatrix3fv(m_uniformLocations[location], count, transpose, value.data()));
}

void CShader::setUniformMatrix4x2fv(eShaderUniform location, GLsizei count, GLboolean transpose, const std::array<GLfloat, 8>& value) {
    if (m_uniformLocations.at(location) == -1)
        return;

    auto& cached = uniformStatus.at(location);

    if (cached.index() != 0) {
        const auto& val = std::get<SUniformMatrix4Data>(cached);
        if (val.count == count && val.transpose == transpose && compareFloat(val.value, value))
            return;
    }

    cached = SUniformMatrix4Data{.count = count, .transpose = transpose, .value = value};
    GLCALL(glUniformMatrix4x2fv(m_uniformLocations[location], count, transpose, value.data()));
}

void CShader::setUniformfv(eShaderUniform location, GLsizei count, std::span<const float> value, GLsizei vec_size) {
    if (m_uniformLocations.at(location) == -1)
        return;

    auto& cached = uniformStatus.at(location);

    if (cached.index() != 0) {
        auto& val = std::get<SUniformVData>(cached);
        if (val.count == count && compareFloat(val.value, value))
            return;
        val.count = count;
        val.value.assign(value.begin(), value.end());
    } else
        cached = SUniformVData{.count = count, .value = std::vector<float>(value.begin(), value.end())};

    switch (vec_size) {
        case 1: GLCALL(glUniform1fv(m_uniformLocations[location], count, value.data())); break;
        case 2: GLCALL(glUniform2fv(m_uniformLocations[location], count, value.data())); break;
        case 4: GLCALL(glUniform4fv(m_uniformLocations[location], count, value.data())); break;
        default: UNREACHABLE();
    }
}

void CShader::setUniform1fv(eShaderUniform location, GLsizei count, std::span<const float> value) {
    setUniformfv(location, count, value, 1);
}

void CShader::setUniform2fv(eShaderUniform location, GLsizei count, std::span<const float> value) {
    setUniformfv(location, count, value, 2);
}

void CShader::setUniform4fv(eShaderUniform location, GLsizei count, std::span<const float> value) {
    setUniformfv(location, count, value, 4);
}

void CShader::destroy() {
    uniformStatus.fill(std::monostate());

    if (m_pendingProg != 0) {
        if (m_pendingVert != 0) {
            glDetachShader(m_pendingProg, m_pendingVert);
            glDeleteShader(m_pendingVert);
            m_pendingVert = 0;
        }
        if (m_pendingFrag != 0) {
            glDetachShader(m_pendingProg, m_pendingFrag);
            glDeleteShader(m_pendingFrag);
            m_pendingFrag = 0;
        }
        glDeleteProgram(m_pendingProg);
        m_pendingProg = 0;
        m_pendingCacheKey.clear();
    }

    if (m_program == 0)
        return;

    if (!m_usesSharedVao) {
        GLuint shaderVao, shaderVbo, shaderUvVao, shaderUvVbo;

        shaderVao   = m_uniformLocations[SHADER_SHADER_VAO] == -1 ? 0 : m_uniformLocations[SHADER_SHADER_VAO];
        shaderVbo   = m_uniformLocations[SHADER_SHADER_VBO] == -1 ? 0 : m_uniformLocations[SHADER_SHADER_VBO];
        shaderUvVao = m_uniformLocations[SHADER_SHADER_UV_VAO] == -1 ? 0 : m_uniformLocations[SHADER_SHADER_UV_VAO];
        shaderUvVbo = m_uniformLocations[SHADER_SHADER_UV_VBO] == -1 ? 0 : m_uniformLocations[SHADER_SHADER_UV_VBO];

        if (auto* gl = Render::GL::gl().get()) {
            gl->bindArrayBuffer(0);
            if (shaderVao)
                gl->onVertexArrayDeleted(shaderVao);
            if (shaderUvVao)
                gl->onVertexArrayDeleted(shaderUvVao);
        }

        if (shaderVao)
            glDeleteVertexArrays(1, &shaderVao);

        if (shaderVbo)
            glDeleteBuffers(1, &shaderVbo);

        if (shaderUvVao)
            glDeleteVertexArrays(1, &shaderUvVao);

        if (shaderUvVbo)
            glDeleteBuffers(1, &shaderUvVbo);
    }
    m_usesSharedVao = false;

    glDeleteProgram(m_program);
    m_program = 0;
}

GLint CShader::getUniformLocation(eShaderUniform location) const {
    return m_uniformLocations[location];
}

GLuint CShader::program() const {
    return m_program;
}

int CShader::getInitialTime() const {
    return m_initialTime;
}

void CShader::setInitialTime(int time) {
    m_initialTime = time;
}
