#include "Shader.hpp"
#include "../errorOverlay/Overlay.hpp"
#include "../config/ConfigValue.hpp"
#include "OpenGL.hpp"
#include "gl/ShaderBinaryCache.hpp"
#include <bit>
#include <cmath>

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

// its fine to call glGet on shaders that dont have the uniform
// this however hardcodes the name now. #TODO maybe dont
void CShader::getUniformLocations() {
    auto getUniform = [this](const GLchar* name) { return glGetUniformLocation(m_program, name); };
    auto getAttrib  = [this](const GLchar* name) { return glGetAttribLocation(m_program, name); };

    m_uniformLocations[SHADER_PROJ]        = getUniform("proj");
    m_uniformLocations[SHADER_COLOR]       = getUniform("color");
    m_uniformLocations[SHADER_COLOR_SRGB]  = getUniform("colorSRGB");
    m_uniformLocations[SHADER_ALPHA_MATTE] = getUniform("texMatte");
    m_uniformLocations[SHADER_TEX_TYPE]    = getUniform("texType");

    // shader has #include "CM.glsl"
    m_uniformLocations[SHADER_SRC_TF_RANGE]         = getUniform("srcTFRange");
    m_uniformLocations[SHADER_DST_TF_RANGE]         = getUniform("dstTFRange");
    m_uniformLocations[SHADER_BT1886_BLACK]         = getUniform("bt1886Black");
    m_uniformLocations[SHADER_TARGET_PRIMARIES_XYZ] = getUniform("targetPrimariesXYZ");
    m_uniformLocations[SHADER_MAX_LUMINANCE]        = getUniform("maxLuminance");
    m_uniformLocations[SHADER_DST_MAX_LUMINANCE]    = getUniform("dstMaxLuminance");
    m_uniformLocations[SHADER_DST_REF_LUMINANCE]    = getUniform("dstRefLuminance");
    m_uniformLocations[SHADER_MIRROR_SDR_WHITE]     = getUniform("mirrorSdrWhite");
    m_uniformLocations[SHADER_MIRROR_SDR_BLACK]     = getUniform("mirrorSdrBlack");
    m_uniformLocations[SHADER_MIRROR_TF]            = getUniform("mirrorTF");
    m_uniformLocations[SHADER_SDR_SATURATION]       = getUniform("sdrSaturation");
    m_uniformLocations[SHADER_SDR_BRIGHTNESS]       = getUniform("sdrBrightnessMultiplier");
    m_uniformLocations[SHADER_CONVERT_MATRIX]       = getUniform("convertMatrix");
    m_uniformLocations[SHADER_LUT_3D]               = getUniform("iccLut3D");
    m_uniformLocations[SHADER_LUT_SIZE]             = getUniform("iccLutSize");
    m_uniformLocations[SHADER_TONEMAP_MODE]         = getUniform("tonemapMode");
    //
    m_uniformLocations[SHADER_TEX]                      = getUniform("tex");
    m_uniformLocations[SHADER_BLURRED_BG]               = getUniform("blurredBG");
    m_uniformLocations[SHADER_UV_SIZE]                  = getUniform("uvSize");
    m_uniformLocations[SHADER_UV_OFFSET]                = getUniform("uvOffset");
    m_uniformLocations[SHADER_TEX_UV_RECT]              = getUniform("texUVRect");
    m_uniformLocations[SHADER_MOTION_PREV_BOX]          = getUniform("motionPrevBox");
    m_uniformLocations[SHADER_MOTION_CURR_BOX]          = getUniform("motionCurrBox");
    m_uniformLocations[SHADER_MOTION_SOURCE_BOX]        = getUniform("motionSourceBox");
    m_uniformLocations[SHADER_MOTION_SOURCE_TEX_ORIGIN] = getUniform("motionSourceTexOrigin");
    m_uniformLocations[SHADER_MOTION_SOURCE_TEX_SIZE]   = getUniform("motionSourceTexSize");
    m_uniformLocations[SHADER_MOTION_SAMPLES]           = getUniform("motionSamples");
    m_uniformLocations[SHADER_GENIE_UV_RECT]            = getUniform("genieUVRect");
    m_uniformLocations[SHADER_GENIE_VEL]                = getUniform("genieVel");
    m_uniformLocations[SHADER_GENIE_WARP_FUNNEL]        = getUniform("genieWarpFunnel");
    m_uniformLocations[SHADER_GENIE_WARP_EDGES]         = getUniform("genieWarpEdges");
    m_uniformLocations[SHADER_GENIE_WARP_BOUNDS]        = getUniform("genieWarpBounds");
    m_uniformLocations[SHADER_BLUR_ALPHA_MATTE]         = getUniform("blurAlphaMatte");
    m_uniformLocations[SHADER_BLUR_ALPHA]               = getUniform("blurAlpha");
    m_uniformLocations[SHADER_ALPHA]                    = getUniform("alpha");
    m_uniformLocations[SHADER_POS_ATTRIB]               = getAttrib("pos");
    m_uniformLocations[SHADER_TEX_ATTRIB]               = getAttrib("texcoord");
    m_uniformLocations[SHADER_MATTE_TEX_ATTRIB]         = getAttrib("texcoordMatte");
    m_uniformLocations[SHADER_DISCARD_OPAQUE]           = getUniform("discardOpaque");
    m_uniformLocations[SHADER_DISCARD_ALPHA]            = getUniform("discardAlpha");
    m_uniformLocations[SHADER_DISCARD_ALPHA_VALUE]      = getUniform("discardAlphaValue");
    /* set in createVao
        m_uniformLocations[SHADER_SHADER_VAO]
        m_uniformLocations[SHADER_SHADER_VBO]
        m_uniformLocations[SHADER_SHADER_UV_VAO]
        m_uniformLocations[SHADER_SHADER_UV_VBO]
        */
    m_uniformLocations[SHADER_TOP_LEFT]            = getUniform("topLeft");
    m_uniformLocations[SHADER_BOTTOM_RIGHT]        = getUniform("bottomRight");
    m_uniformLocations[SHADER_WINDOW_TOP_LEFT]     = getUniform("windowTopLeft");
    m_uniformLocations[SHADER_WINDOW_BOTTOM_RIGHT] = getUniform("windowBottomRight");

    // compat for screenshaders
    auto fullSize = getUniform("fullSize");
    if (fullSize == -1)
        fullSize = getUniform("screen_size");
    if (fullSize == -1)
        fullSize = getUniform("screenSize");
    m_uniformLocations[SHADER_FULL_SIZE] = fullSize;

    m_uniformLocations[SHADER_FULL_SIZE_UNTRANSFORMED]     = getUniform("fullSizeUntransformed");
    m_uniformLocations[SHADER_RADIUS]                      = getUniform("radius");
    m_uniformLocations[SHADER_RADIUS_OUTER]                = getUniform("radiusOuter");
    m_uniformLocations[SHADER_ROUNDING_POWER]              = getUniform("roundingPower");
    m_uniformLocations[SHADER_THICK]                       = getUniform("thick");
    m_uniformLocations[SHADER_HALFPIXEL]                   = getUniform("halfpixel");
    m_uniformLocations[SHADER_RANGE]                       = getUniform("range");
    m_uniformLocations[SHADER_SHADOW_POWER]                = getUniform("shadowPower");
    m_uniformLocations[SHADER_USE_ALPHA_MATTE]             = getUniform("useAlphaMatte");
    m_uniformLocations[SHADER_TINT]                        = getUniform("tint");
    m_uniformLocations[SHADER_GRADIENT]                    = getUniform("gradient");
    m_uniformLocations[SHADER_GRADIENT_LENGTH]             = getUniform("gradientLength");
    m_uniformLocations[SHADER_GRADIENT2]                   = getUniform("gradient2");
    m_uniformLocations[SHADER_GRADIENT2_LENGTH]            = getUniform("gradient2Length");
    m_uniformLocations[SHADER_ANGLE]                       = getUniform("angle");
    m_uniformLocations[SHADER_ANGLE2]                      = getUniform("angle2");
    m_uniformLocations[SHADER_GRADIENT_LERP]               = getUniform("gradientLerp");
    m_uniformLocations[SHADER_GRADIENT_UV]                 = getUniform("gradientUV");
    m_uniformLocations[SHADER_GRADIENT2_UV]                = getUniform("gradient2UV");
    m_uniformLocations[SHADER_TIME]                        = getUniform("time");
    m_uniformLocations[SHADER_DISTORT]                     = getUniform("distort");
    m_uniformLocations[SHADER_WL_OUTPUT]                   = getUniform("wl_output");
    m_uniformLocations[SHADER_CONTRAST]                    = getUniform("contrast");
    m_uniformLocations[SHADER_PASSES]                      = getUniform("passes");
    m_uniformLocations[SHADER_VIBRANCY]                    = getUniform("vibrancy");
    m_uniformLocations[SHADER_VIBRANCY_DARKNESS]           = getUniform("vibrancy_darkness");
    m_uniformLocations[SHADER_BRIGHTNESS]                  = getUniform("brightness");
    m_uniformLocations[SHADER_NOISE]                       = getUniform("noise");
    m_uniformLocations[SHADER_GLASS_REFRACTION]            = getUniform("glassRefraction");
    m_uniformLocations[SHADER_GLASS_SIZE]                  = getUniform("glassSize");
    m_uniformLocations[SHADER_GLASS_ROUGHNESS]             = getUniform("glassRoughness");
    m_uniformLocations[SHADER_GLASS_POSITION]              = getUniform("glassPosition");
    m_uniformLocations[SHADER_DROPS_POSITION]              = getUniform("dropsPosition");
    m_uniformLocations[SHADER_SHARP_TEX]                   = getUniform("sharpTex");
    m_uniformLocations[SHADER_RIPPLE_COUNT]                = getUniform("rippleCount");
    m_uniformLocations[SHADER_RIPPLE_IMPULSES]             = getUniform("rippleImpulses[0]");
    m_uniformLocations[SHADER_RIPPLE_PARAMS]               = getUniform("rippleParams");
    m_uniformLocations[SHADER_WATER_ENABLED]               = getUniform("waterEnabled");
    m_uniformLocations[SHADER_WATER_STATE_TEX]             = getUniform("waterStateTex");
    m_uniformLocations[SHADER_WATER_TEXEL_SIZE]            = getUniform("waterTexelSize");
    m_uniformLocations[SHADER_WATER_EXTENT]                = getUniform("waterExtent");
    m_uniformLocations[SHADER_WATER_REFRACTION]            = getUniform("waterRefraction");
    m_uniformLocations[SHADER_WATER_PARAMS]                = getUniform("waterParams");
    m_uniformLocations[SHADER_WATER_IMPULSE_COUNT]         = getUniform("waterImpulseCount");
    m_uniformLocations[SHADER_WATER_IMPULSES]              = getUniform("waterImpulses[0]");
    m_uniformLocations[SHADER_FLUIDJAR_PARTICLE_TEX]       = getUniform("fluidJarParticleTex");
    m_uniformLocations[SHADER_FLUIDJAR_GRAPH_TEX]          = getUniform("fluidJarGraphTex");
    m_uniformLocations[SHADER_FLUIDJAR_TRACKING_TEX]       = getUniform("fluidJarTrackingTex");
    m_uniformLocations[SHADER_FLUIDJAR_VISUAL_TEX]         = getUniform("fluidJarVisualTex");
    m_uniformLocations[SHADER_FLUIDJAR_RESOLUTION]         = getUniform("fluidJarResolution");
    m_uniformLocations[SHADER_FLUIDJAR_GRID_SIZE]          = getUniform("fluidJarGridSize");
    m_uniformLocations[SHADER_FLUIDJAR_PARTICLE_COUNT]     = getUniform("fluidJarParticleCount");
    m_uniformLocations[SHADER_FLUIDJAR_FRAME]              = getUniform("fluidJarFrame");
    m_uniformLocations[SHADER_FLUIDJAR_DT]                 = getUniform("fluidJarDt");
    m_uniformLocations[SHADER_FLUIDJAR_MASS]               = getUniform("fluidJarMass");
    m_uniformLocations[SHADER_FLUIDJAR_OLD_RESOLUTION]     = getUniform("fluidJarOldResolution");
    m_uniformLocations[SHADER_FLUIDJAR_OLD_GRID_SIZE]      = getUniform("fluidJarOldGridSize");
    m_uniformLocations[SHADER_FLUIDJAR_OLD_PARTICLE_COUNT] = getUniform("fluidJarOldParticleCount");
    m_uniformLocations[SHADER_FLUIDJAR_TRANSFORM]          = getUniform("fluidJarTransform");
    m_uniformLocations[SHADER_FLUIDJAR_VELOCITY_SCALE]     = getUniform("fluidJarVelocityScale");
    m_uniformLocations[SHADER_FLUIDJAR_WALL_VELOCITIES]    = getUniform("fluidJarWallVelocities");
    m_uniformLocations[SHADER_FLUIDJAR_HISTORY_TEX]        = getUniform("fluidJarHistoryTex");
    m_uniformLocations[SHADER_FLUIDJAR_HISTORY_TRANSFORM]  = getUniform("fluidJarHistoryTransform");
    m_uniformLocations[SHADER_FLUIDJAR_HISTORY_FALLBACK]   = getUniform("fluidJarHistoryFallback");
    m_uniformLocations[SHADER_FLUIDJAR_EXTENT]             = getUniform("fluidJarExtent");
    m_uniformLocations[SHADER_FLUIDJAR_OUTPUT_TRANSFORM]   = getUniform("fluidJarOutputTransform");
    m_uniformLocations[SHADER_FLUIDJAR_OUTPUT_OFFSET]      = getUniform("fluidJarOutputOffset");
    m_uniformLocations[SHADER_FLUIDJAR_LOGICAL_SIZE]       = getUniform("fluidJarLogicalSize");
    m_uniformLocations[SHADER_FLUIDJAR_COLOR]              = getUniform("fluidJarColor");
    m_uniformLocations[SHADER_FLUIDJAR_REFRACTION]         = getUniform("fluidJarRefraction");
    m_uniformLocations[SHADER_FLUIDJAR_TRANSFER_FUNCTION]  = getUniform("fluidJarTransferFunction");
    m_uniformLocations[SHADER_FLUIDJAR_VISUAL_RESPONSE]    = getUniform("fluidJarVisualResponse");
    m_uniformLocations[SHADER_FLUIDJAR_STRENGTH]           = getUniform("fluidJarStrength");
    m_uniformLocations[SHADER_FLUIDJAR_TURBULENCE]         = getUniform("fluidJarTurbulence");
    m_uniformLocations[SHADER_FLUIDJAR_DISTORTION]         = getUniform("fluidJarDistortion");
    m_uniformLocations[SHADER_FLUIDJAR_ENABLED]            = getUniform("fluidJarEnabled");
    m_uniformLocations[SHADER_ACRYLIC_ENABLED]             = getUniform("acrylicEnabled");
    m_uniformLocations[SHADER_ACRYLIC_EXTENT]              = getUniform("acrylicExtent");
    m_uniformLocations[SHADER_ACRYLIC_RADIUS]              = getUniform("acrylicRadius");
    m_uniformLocations[SHADER_ACRYLIC_ROUNDING_POWER]      = getUniform("acrylicRoundingPower");
    m_uniformLocations[SHADER_ACRYLIC_REFRACTION]          = getUniform("acrylicRefraction");
    m_uniformLocations[SHADER_ACRYLIC_BULB]                = getUniform("acrylicBulb");
    m_uniformLocations[SHADER_ACRYLIC_CLARITY]             = getUniform("acrylicClarity");
    m_uniformLocations[SHADER_ACRYLIC_ABERRATION]          = getUniform("acrylicAberration");
    m_uniformLocations[SHADER_ACRYLIC_TINT]                = getUniform("acrylicTint");
    m_uniformLocations[SHADER_ACRYLIC_STRENGTH]            = getUniform("acrylicStrength");
    m_uniformLocations[SHADER_ACRYLIC_TRANSFER_FUNCTION]   = getUniform("acrylicTransferFunction");
    m_uniformLocations[SHADER_ACRYLIC_LUMINANCE_SCALE]     = getUniform("acrylicLuminanceScale");
    m_uniformLocations[SHADER_AURORA_INTENSITY]            = getUniform("auroraIntensity");
    m_uniformLocations[SHADER_AURORA_COLOR1]               = getUniform("auroraColor1");
    m_uniformLocations[SHADER_AURORA_COLOR2]               = getUniform("auroraColor2");
    m_uniformLocations[SHADER_AURORA_TRANSFER_FUNCTION]    = getUniform("auroraTransferFunction");
    m_uniformLocations[SHADER_HAZE_INTENSITY]              = getUniform("hazeIntensity");
    m_uniformLocations[SHADER_HAZE_IRIDESCENCE]            = getUniform("hazeIridescence");
    m_uniformLocations[SHADER_HAZE_TRANSFER_FUNCTION]      = getUniform("hazeTransferFunction");
    m_uniformLocations[SHADER_LIQUID_KEY]                  = getUniform("liquidKey");
    m_uniformLocations[SHADER_LIQUID_SDF]                  = getUniform("liquidSdf");
    m_uniformLocations[SHADER_LIQUID_SDF_RECT]             = getUniform("liquidSdfRect");
    m_uniformLocations[SHADER_LIQUID_SHAPE_EXTENT]         = getUniform("liquidShapeExtent");
    m_uniformLocations[SHADER_LIQUID_SHAPE_RADIUS]         = getUniform("liquidShapeRadius");
    m_uniformLocations[SHADER_BLUR_SHAPE_COUNT]            = getUniform("blurShapeCount");
    m_uniformLocations[SHADER_BLUR_SHAPE_EXTENTS]          = getUniform("blurShapeExtents");
    m_uniformLocations[SHADER_BLUR_SHAPE_PARAMS]           = getUniform("blurShapeParams");
    m_uniformLocations[SHADER_LIQUID_BEZEL]                = getUniform("liquidBezel");
    m_uniformLocations[SHADER_LIQUID_THICKNESS]            = getUniform("liquidThickness");
    m_uniformLocations[SHADER_LIQUID_DISPERSION]           = getUniform("liquidDispersion");
    m_uniformLocations[SHADER_LIQUID_TINT]                 = getUniform("liquidTint");
    m_uniformLocations[SHADER_LIQUID_TINT_COLOR]           = getUniform("liquidTintColor");
    m_uniformLocations[SHADER_LIQUID_SATURATION]           = getUniform("liquidSaturation");
    m_uniformLocations[SHADER_LIQUID_DARK]                 = getUniform("liquidDark");
    m_uniformLocations[SHADER_LIQUID_RIM]                  = getUniform("liquidRim");
    m_uniformLocations[SHADER_LIQUID_SPLAY]                = getUniform("liquidSplay");
    m_uniformLocations[SHADER_LIQUID_UV_SCALE]             = getUniform("liquidUvScale");
    m_uniformLocations[SHADER_LIQUID_PX_SCALE]             = getUniform("liquidPxScale");
    m_uniformLocations[SHADER_LIQUID_GRAIN]                = getUniform("liquidGrain");
    m_uniformLocations[SHADER_LIQUID_STRENGTH]             = getUniform("liquidStrength");
    m_uniformLocations[SHADER_LIQUID_LIGHT_DIR]            = getUniform("liquidLightDir");
    m_uniformLocations[SHADER_LIQUID_POINTER]              = getUniform("liquidPointer");
    m_uniformLocations[SHADER_LIQUID_UV_ORIGIN]            = getUniform("uvOrigin");
    m_uniformLocations[SHADER_LIQUID_UV_PER_TEXEL]         = getUniform("uvPerTexel");
    m_uniformLocations[SHADER_LIQUID_MASK_PADDING]         = getUniform("maskPadding");
    m_uniformLocations[SHADER_LIQUID_ALPHA_THRESHOLD]      = getUniform("alphaThreshold");
    m_uniformLocations[SHADER_LIQUID_COVERAGE_ALPHA]       = getUniform("coverageAlpha");
    m_uniformLocations[SHADER_LIQUID_SEED_TEX]             = getUniform("seedTex");
    m_uniformLocations[SHADER_LIQUID_MASK_SIZE]            = getUniform("maskSize");
    m_uniformLocations[SHADER_LIQUID_JUMP_STEP]            = getUniform("jumpStep");
    m_uniformLocations[SHADER_LIQUID_TEXEL_SCALE]          = getUniform("texelScale");
    m_uniformLocations[SHADER_LIQUID_MAX_DISTANCE]         = getUniform("maxDistance");
    m_uniformLocations[SHADER_LIQUID_DIST_TEX]             = getUniform("distTex");
    m_uniformLocations[SHADER_LIQUID_DIRECTION]            = getUniform("direction");
    m_uniformLocations[SHADER_POINTER]                     = getUniform("pointer_position");
    m_uniformLocations[SHADER_POINTER_SHAPE]               = getUniform("pointer_shape");
    m_uniformLocations[SHADER_POINTER_SWITCH_TIME]         = getUniform("pointer_switch_time");
    m_uniformLocations[SHADER_POINTER_SHAPE_PREVIOUS]      = getUniform("pointer_shape_previous");
    m_uniformLocations[SHADER_POINTER_PRESSED_POSITIONS]   = getUniform("pointer_pressed_positions");
    m_uniformLocations[SHADER_POINTER_HIDDEN]              = getUniform("pointer_hidden");
    m_uniformLocations[SHADER_POINTER_KILLING]             = getUniform("pointer_killing");
    m_uniformLocations[SHADER_POINTER_PRESSED_TIMES]       = getUniform("pointer_pressed_times");
    m_uniformLocations[SHADER_POINTER_PRESSED_KILLED]      = getUniform("pointer_pressed_killed");
    m_uniformLocations[SHADER_POINTER_PRESSED_TOUCHED]     = getUniform("pointer_pressed_touched");
    m_uniformLocations[SHADER_POINTER_INACTIVE_TIMEOUT]    = getUniform("pointer_inactive_timeout");
    m_uniformLocations[SHADER_POINTER_LAST_ACTIVE]         = getUniform("pointer_last_active");
    m_uniformLocations[SHADER_POINTER_SIZE]                = getUniform("pointer_size");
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
