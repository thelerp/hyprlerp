#include "GLElementRenderer.hpp"
#include "../Renderer.hpp"
#include "../decorations/CHyprDropShadowDecoration.hpp"
#include "../OpenGL.hpp"
#include "../decorations/CHyprInnerGlowDecoration.hpp"
#include "../../config/ConfigValue.hpp"
#include <cstdint>

using namespace Render::GL;

void CGLElementRenderer::draw(CRenderContext& ctx, WP<CBorderPassElement> element, const CRegion& damage) {
    const auto& m_data = element->m_data;
    if (m_data.hasGrad2)
        Render::GL::gl()->renderBorder(
            ctx, m_data.box, m_data.grad1, m_data.grad2, m_data.lerp,
            {.round = m_data.round, .roundingPower = m_data.roundingPower, .borderSize = m_data.borderSize, .a = m_data.a, .outerRound = m_data.outerRound});
    else
        Render::GL::gl()->renderBorder(
            ctx, m_data.box, m_data.grad1,
            {.round = m_data.round, .roundingPower = m_data.roundingPower, .borderSize = m_data.borderSize, .a = m_data.a, .outerRound = m_data.outerRound});
};

void CGLElementRenderer::draw(CRenderContext& ctx, WP<CClearPassElement> element, const CRegion& damage) {
    const auto& color = element->m_data.color;
    RASSERT(ctx.m_data.pMonitor, "Tried to render without begin()!");

    TRACY_GPU_ZONE("RenderClear");
    const std::array<GLfloat, 4> c = {sc<GLfloat>(color.r), sc<GLfloat>(color.g), sc<GLfloat>(color.b), sc<GLfloat>(color.a)};

    if (!ctx.m_data.damage.empty()) {
        ctx.m_data.damage.forEachRect([&ctx, &c](const auto& RECT) {
            Render::GL::gl()->scissor(ctx, &RECT, ctx.m_data.transformDamage);
            glClearBufferfv(GL_COLOR, 0, c.data());
        });

        Render::GL::gl()->disableScissor();
    } else
        glClearBufferfv(GL_COLOR, 0, c.data());
};

void CGLElementRenderer::draw(CRenderContext& ctx, WP<CFramebufferElement> element, const CRegion& damage) {
    LOG(Log::ERR, "Deprecated CFramebufferElement. Use ctx.m_data and CTexPassElement instead");
};

void CGLElementRenderer::draw(CRenderContext& ctx, WP<CPreBlurElement> element, const CRegion& damage) {
    auto dmg = damage;
    Render::renderer()->preBlurForCurrentMonitor(ctx, dmg);
};

void CGLElementRenderer::draw(CRenderContext& ctx, WP<CRectPassElement> element, const CRegion& damage) {
    const auto& m_data = element->m_data;

    if (m_data.color.a == 1.F || !m_data.blur)
        Render::GL::gl()->renderRect(ctx, m_data.box, m_data.color,
                                     {.damage = &damage, .round = m_data.round, .roundingPower = m_data.roundingPower, .workspacePresentation = m_data.workspacePresentation});
    else
        Render::GL::gl()->renderRect(ctx, m_data.box, m_data.color,
                                     {.round                 = m_data.round,
                                      .roundingPower         = m_data.roundingPower,
                                      .blur                  = true,
                                      .blurA                 = m_data.blurA,
                                      .xray                  = m_data.xray,
                                      .blurPatternBox        = m_data.blurPatternBox,
                                      .blurOwner             = m_data.blurOwner,
                                      .workspacePresentation = m_data.workspacePresentation});
};

void CGLElementRenderer::draw(CRenderContext& ctx, WP<CShadowPassElement> element, const CRegion& damage) {
    const auto& m_data = element->m_data;
    const auto  DECO   = m_data.deco.lock();
    if (!DECO)
        return;
    DECO->render(ctx, ctx.m_data.pMonitor.lock(), m_data.a, m_data.presentation);
};

void CGLElementRenderer::draw(CRenderContext& ctx, WP<CInnerGlowPassElement> element, const CRegion& damage) {
    const auto& m_data = element->m_data;
    const auto  DECO   = m_data.deco.lock();
    if (!DECO)
        return;
    DECO->render(ctx, ctx.m_data.pMonitor.lock(), m_data.a, m_data.presentation);
};

void CGLElementRenderer::draw(CRenderContext& ctx, WP<CTexPassElement> element, const CRegion& damage) {
    const auto& m_data = element->m_data;

    static auto PPROPORTIONAL         = CConfigValue<Config::INTEGER>("decoration:blur:proportional");
    const bool  BLUR_SHAPES_ACTIVE    = m_data.useBlurShapes && !m_data.blurShapesRender.empty() && m_data.blur && m_data.blurredBG;
    const bool  LIQUID_ACTIVE         = m_data.liquid && m_data.blur && m_data.blurredBG;
    const bool  BLUR_MASK_ACTIVE      = !LIQUID_ACTIVE && !BLUR_SHAPES_ACTIVE && m_data.blurMask > 0.F && m_data.blur && m_data.blurredBG;
    const bool  FORCE_BLUR_BLEND      = m_data.forceBlurBlend || LIQUID_ACTIVE || BLUR_MASK_ACTIVE || BLUR_SHAPES_ACTIVE;
    const bool  BYPASSES_BLUR_WRAPPER = m_data.blur && FORCE_BLUR_BLEND;

    const bool  prevBlend  = Render::GL::gl()->blendEnabled();
    const bool  opaqueDraw = m_data.tex && (m_data.tex->m_type == TEXTURE_RGBX || m_data.tex->m_opaque) && m_data.a >= 1.F && m_data.overallA >= 1.F && m_data.round.max() == 0.F &&
        !m_data.blur && !m_data.discardActive && !m_data.motionBlur.enabled && std::abs(m_data.box.rot) < 0.0001F && !ctx.m_gl.applyFinalShader;
    if (opaqueDraw && prevBlend)
        Render::GL::gl()->blend(false);

    Render::GL::gl()->renderTexture(
        ctx, //
        m_data.tex, m_data.box,
        {
            // blur settings for m_data.blur == true
            .blur                  = m_data.blur,
            .forceBlurBlend        = FORCE_BLUR_BLEND,
            .blurA                 = m_data.blurA,
            .overallA              = m_data.overallA,
            .blockBlurOptimization = m_data.blockBlurOptimization.value_or(false),
            .blurredBG             = m_data.blurredBG,
            .blurAlphaMatte        = m_data.blurAlphaMatte,

            // common settings
            .damage           = m_data.damage.empty() ? &damage : &m_data.damage,
            .surface          = m_data.surface,
            .a                = BYPASSES_BLUR_WRAPPER ? (m_data.a * m_data.overallA) : m_data.a,
            .round            = m_data.round,
            .roundingPower    = m_data.roundingPower,
            .roundingBox      = m_data.roundingBox,
            .blurProportional = BYPASSES_BLUR_WRAPPER && !BLUR_SHAPES_ACTIVE && (*PPROPORTIONAL != 0),
            .liquidUnblend    = LIQUID_ACTIVE && !BLUR_SHAPES_ACTIVE,
            .blurMask         = BLUR_MASK_ACTIVE,
            .discardActive    = BLUR_SHAPES_ACTIVE ? false : (m_data.discardActive || (LIQUID_ACTIVE && ((m_data.discardMode & DISCARD_ALPHA) || m_data.ignoreAlpha.has_value()))),
            .allowCustomUV    = m_data.allowCustomUV,
            .wrapX            = m_data.wrapX,
            .wrapY            = m_data.wrapY,
            .cmBackToSRGB     = m_data.cmBackToSRGB,
            .discardMode      = m_data.ignoreAlpha.has_value() ? sc<uint32_t>(DISCARD_ALPHA) : m_data.discardMode,
            .discardOpacity   = m_data.ignoreAlpha.has_value() ? *m_data.ignoreAlpha : m_data.discardOpacity,
            .clipRegion       = m_data.clipRegion,
            .currentLS        = m_data.currentLS,

            .primarySurfaceUVTopLeft     = ctx.m_data.primarySurfaceUVTopLeft,
            .primarySurfaceUVBottomRight = ctx.m_data.primarySurfaceUVBottomRight,
            .motionBlur                  = m_data.motionBlur,
            .liquidDirect                = m_data.liquidDirect,
            .liquidDirectStrength        = m_data.liquidDirectStrength,
            .blurVariant                 = m_data.blurVariant,
            .liquidMaskCache             = m_data.liquidMaskCache,
            .liquidDirectShape           = m_data.liquidDirectShape,
            .liquidSharpBG               = m_data.liquidSharpBG,
            .blurShapes                  = BLUR_SHAPES_ACTIVE ? std::span<const SBlurShape>{m_data.blurShapesRender} : std::span<const SBlurShape>{},
            .blurShapeBlend              = BLUR_SHAPES_ACTIVE ? m_data.blurShapeBlendRender : Vector2D{},
        });

    if (opaqueDraw && prevBlend)
        Render::GL::gl()->blend(true);
};

void CGLElementRenderer::draw(CRenderContext& ctx, WP<CTextureMatteElement> element, const CRegion& damage) {
    const auto& m_data = element->m_data;

    Render::GL::gl()->renderTextureMatte(ctx, m_data.tex, m_data.box, m_data.fb);
};
