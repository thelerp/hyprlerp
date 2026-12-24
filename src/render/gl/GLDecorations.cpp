#include <GLES3/gl32.h>
#include <cstdint>
#include <hyprgraphics/color/Color.hpp>
#include <hyprutils/memory/SharedPtr.hpp>
#include <hyprutils/memory/UniquePtr.hpp>
#include <hyprutils/string/String.hpp>
#include <hyprutils/path/Path.hpp>
#include <numbers>
#include "../OpenGL.hpp"
#include "GLInternal.hpp"
#include "../OcclusionCull.hpp"
#include "../decorations/BorderGeometry.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../desktop/view/window/WindowPresentation.hpp"
#include "../Renderer.hpp"
#include "../SceneResources.hpp"
#include "../decorations/titlebar/TitleBar.hpp"
#include "../../Compositor.hpp"
#include "../../helpers/MiscFunctions.hpp"
#include "../../helpers/Format.hpp"
#include "../../helpers/TransferFunction.hpp"
#include "../../config/ConfigValue.hpp"
#include "../../config/ConfigManager.hpp"
#include "../../protocols/LayerShell.hpp"
#include "../../protocols/core/Compositor.hpp"
#include "../../protocols/ColorManagement.hpp"
#include "../../helpers/cm/ColorManagement.hpp"
#include "../../eventLoop/EventLoopManager.hpp"
#include "../../helpers/fs/FsUtils.hpp"
#include "../../helpers/env/Env.hpp"
#include "../../helpers/Color.hpp"
#include "../../macros.hpp"
#include "../GLRenderer.hpp"
#include "../Shader.hpp"
#include <ranges>
#include <algorithm>
#include <string>
#include <cstring>
#include "../shaders/Shaders.hpp"
#include "../Texture.hpp"
#include "GLFramebuffer.hpp"
#include "GLTexture.hpp"

using namespace Hyprutils::OS;
using namespace NColorManagement;
using namespace Desktop::View;
using namespace Render;
using namespace Render::GL;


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
        const auto globalFeat = Render::GL::Detail::globalFeatures(ctx);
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

    ShaderFeatureFlags features = SH_FEAT_ROUNDING | SH_FEAT_CM | Render::GL::Detail::globalFeatures(ctx);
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
        shader = useShader(getShaderVariant(SH_FRAG_BORDER1, SH_FEAT_ROUNDING | gradFeat | Render::GL::Detail::globalFeatures(ctx)));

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
        shader = useShader(getShaderVariant(SH_FRAG_BORDER1, SH_FEAT_ROUNDING | SH_FEAT_GRADIENT | Render::GL::Detail::globalFeatures(ctx)));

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
    const auto  globalFeat  = Render::GL::Detail::globalFeatures(ctx);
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
        shader = useShader(getShaderVariant(SH_FRAG_INNER_GLOW, gradFeat | Render::GL::Detail::globalFeatures(ctx)));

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
