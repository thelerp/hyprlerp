#include "DecorStyle.hpp"

#include "../../../animation/AnimationManager.hpp"
#include "../../../config/ConfigValue.hpp"
#include "../../../config/shared/animation/AnimationTree.hpp"

#include <algorithm>
#include <cmath>
#include <sstream>

namespace {
    using namespace TitleBarDecor;

    struct SCurve {
        const char*                   name;
        CConfigValue<Config::STRING>  value;
        std::string                   added;
    };

    struct SStyleValues {
        CConfigValue<Config::BOOL>    bars{"decoration:lerp_titlebars:enabled"};
        CConfigValue<Config::BOOL>    always{"decoration:lerp_titlebars:always"};
        CConfigValue<Config::INTEGER> buttons{"decoration:lerp_titlebars:buttons_style"};
        CConfigValue<Config::INTEGER> height{"decoration:lerp_titlebars:height"};
        CConfigValue<Config::INTEGER> button{"decoration:lerp_titlebars:button_size"};
        CConfigValue<Config::FLOAT>   glyphScale{"decoration:lerp_titlebars:glyph_scale"};
        CConfigValue<Config::INTEGER> gap{"decoration:lerp_titlebars:button_gap"};
        CConfigValue<Config::INTEGER> inset{"decoration:lerp_titlebars:button_inset"};
        CConfigValue<Config::BOOL>    buttonsRight{"decoration:lerp_titlebars:buttons_right"};
        CConfigValue<Config::INTEGER> edge{"decoration:lerp_titlebars:reveal_edge"};
        CConfigValue<Config::INTEGER> fontPoints{"decoration:lerp_titlebars:font_size"};
        CConfigValue<Config::INTEGER> fontWeight{"decoration:lerp_titlebars:font_weight"};
        CConfigValue<Config::STRING>  fontFamily{"decoration:lerp_titlebars:font_family"};

        CConfigValue<Config::INTEGER> minimize{"decoration:lerp_titlebars:minimize_duration"};
        CConfigValue<Config::INTEGER> exposure{"decoration:lerp_titlebars:minimize_exposure"};

        CConfigValue<Config::INTEGER> barColor{"decoration:lerp_titlebars:bar_color"};
        CConfigValue<Config::INTEGER> lightText{"decoration:lerp_titlebars:light_text"};
        CConfigValue<Config::INTEGER> lightClose{"decoration:lerp_titlebars:light_close"};
        CConfigValue<Config::INTEGER> lightMinimize{"decoration:lerp_titlebars:light_minimize"};
        CConfigValue<Config::INTEGER> lightZoom{"decoration:lerp_titlebars:light_zoom"};
        CConfigValue<Config::INTEGER> darkText{"decoration:lerp_titlebars:dark_text"};
        CConfigValue<Config::INTEGER> darkClose{"decoration:lerp_titlebars:dark_close"};
        CConfigValue<Config::INTEGER> darkMinimize{"decoration:lerp_titlebars:dark_minimize"};
        CConfigValue<Config::INTEGER> darkZoom{"decoration:lerp_titlebars:dark_zoom"};

        CConfigValue<Config::INTEGER> hover{"decoration:lerp_titlebars:hover_duration"};
        CConfigValue<Config::INTEGER> fade{"decoration:lerp_titlebars:fade_duration"};
        CConfigValue<Config::INTEGER> rollOut{"decoration:lerp_titlebars:roll_out_duration"};
        CConfigValue<Config::INTEGER> rollIn{"decoration:lerp_titlebars:roll_in_duration"};
        CConfigValue<Config::INTEGER> dwell{"decoration:lerp_titlebars:dwell"};
        CConfigValue<Config::INTEGER> linger{"decoration:lerp_titlebars:linger"};

        CConfigValue<Config::BOOL>    animationsEnabled{"animations:enabled"};

        SCurve                        standard{"lerpDecorStandard", CConfigValue<Config::STRING>{"decoration:lerp_titlebars:curve"}, {}};
        SCurve                        emphasized{"lerpDecorEmphasized", CConfigValue<Config::STRING>{"decoration:lerp_titlebars:roll_curve"}, {}};
        SCurve                        motion{"lerpDecorMotion", CConfigValue<Config::STRING>{"decoration:lerp_titlebars:move_curve"}, {}};

        SP<Style::Config>             hoverConfig, fadeConfig, rollOutConfig, rollInConfig, minimizeConfig;
    };

    UP<SStyleValues> g_values;

    SStyleValues& vals() {
        if (!g_values)
            g_values = makeUnique<SStyleValues>();
        return *g_values;
    }

    CHyprColor colorFrom(const CConfigValue<Config::INTEGER>& value) {
        return CHyprColor{sc<uint64_t>(*value)};
    }

    void addCurve(SCurve& curve) {
        const std::string value = *curve.value;
        if (value == curve.added && Animation::mgr()->bezierExists(curve.name))
            return;
        std::istringstream in(value);
        double             x1 = 0, y1 = 0, x2 = 1, y2 = 1;
        const bool         ok = static_cast<bool>(in >> x1 >> y1 >> x2 >> y2);
        Animation::mgr()->addBezierWithName(curve.name, ok ? Vector2D{x1, y1} : Vector2D{0, 0}, ok ? Vector2D{x2, y2} : Vector2D{1, 1});
        curve.added = value;
    }

    SP<Style::Config> animConfig(SP<Style::Config>& cfg, int64_t ms, SCurve& curve, const char* leaf = "fade") {
        addCurve(curve);
        if (!cfg) {
            cfg             = makeShared<Style::Config>();
            cfg->overridden = true;
            cfg->pValues    = cfg;
        }
        const auto node      = ::Config::animationTree()->getAnimationPropertyConfig(leaf);
        const auto values    = node ? node->pValues.lock() : nullptr;
        cfg->internalBezier  = curve.name;
        cfg->internalEnabled = values ? values->internalEnabled : 1;
        // Hyprland counts animation speed in tenths of a second.
        cfg->internalSpeed = std::max(0.1F, sc<float>(ms) / 100.F);
        return cfg;
    }
}

void Style::init() {
    g_values = makeUnique<SStyleValues>();
    reloaded();
}

void Style::exit() {
    g_values.reset();
}

void Style::reloaded() {
    auto& v = vals();
    for (auto* curve : {&v.standard, &v.emphasized, &v.motion}) {
        curve->added.clear();
        addCurve(*curve);
    }
}

void Style::restyle() {
    // Only refresh our private bezier curves; never mutate the user's global animationTree nodes.
    auto& v = vals();
    addCurve(v.standard);
    addCurve(v.emphasized);
    addCurve(v.motion);
}

bool Style::motionEnabled() {
    auto& v = vals();
    return *v.animationsEnabled && *v.minimize > 0 && minimize()->internalEnabled;
}

bool Style::isLight(const CHyprColor& color) {
    const auto lin = [](double c) { return c <= 0.03928 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); };
    return (0.2126 * lin(color.r) + 0.7152 * lin(color.g) + 0.0722 * lin(color.b)) > 0.179;
}

Style::SInk Style::inkOn(const CHyprColor& bar) {
    auto& v = vals();
    if (isLight(bar))
        return {.text = colorFrom(v.lightText), .buttons = {colorFrom(v.lightClose), colorFrom(v.lightMinimize), colorFrom(v.lightZoom)}};
    return {.text = colorFrom(v.darkText), .buttons = {colorFrom(v.darkClose), colorFrom(v.darkMinimize), colorFrom(v.darkZoom)}};
}

Style::Buttons Style::buttons() {
    return *vals().buttons == 1 ? Buttons::FLAT : Buttons::LIQUID;
}

SP<Style::Config> Style::minimize() {
    auto& v = vals();
    return animConfig(v.minimizeConfig, *v.minimize, v.standard, "windowsMove");
}

SP<Style::Config> Style::hover() {
    auto& v = vals();
    return animConfig(v.hoverConfig, *v.hover, v.standard);
}

SP<Style::Config> Style::fade() {
    auto& v = vals();
    return animConfig(v.fadeConfig, *v.fade, v.standard);
}

SP<Style::Config> Style::rollOut() {
    auto& v = vals();
    return animConfig(v.rollOutConfig, *v.rollOut, v.emphasized);
}

SP<Style::Config> Style::rollIn() {
    auto& v = vals();
    return animConfig(v.rollInConfig, *v.rollIn, v.standard);
}

CHyprColor Style::system() {
    return colorFrom(vals().barColor);
}

int Style::minimizeExposure() {
    return sc<int>(*vals().exposure);
}

int Style::dwell() {
    return sc<int>(*vals().dwell);
}

int Style::linger() {
    return sc<int>(*vals().linger);
}

double Style::height() {
    return sc<double>(*vals().height);
}

bool Style::bars() {
    return *vals().bars;
}

bool Style::always() {
    return *vals().always;
}

double Style::button() {
    return sc<double>(*vals().button);
}

double Style::glyphScale() {
    return sc<double>(*vals().glyphScale);
}

double Style::gap() {
    return sc<double>(*vals().gap);
}

double Style::inset() {
    return sc<double>(*vals().inset);
}

bool Style::buttonsRight() {
    return *vals().buttonsRight;
}

double Style::edge() {
    return sc<double>(*vals().edge);
}

Style::SFont Style::font() {
    auto& v = vals();
    return {*v.fontFamily, sc<int>(*v.fontPoints), sc<int>(*v.fontWeight)};
}
