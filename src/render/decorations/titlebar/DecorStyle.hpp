#pragma once

#include "../../../helpers/Color.hpp"
#include "../../../helpers/memory/Memory.hpp"
#include <hyprutils/animation/AnimationConfig.hpp>

#include <array>
#include <string>

namespace TitleBarDecor::Style {
    // Close, minimize, zoom.
    inline constexpr int BUTTONS = 3;

    struct SInk {
        CHyprColor                      text;
        std::array<CHyprColor, BUTTONS> buttons;
    };

    using Config = Hyprutils::Animation::SAnimationPropertyConfig;

    struct SFont {
        std::string family;
        int         points, weight;
    };

    enum class Buttons : int {
        LIQUID = 0,
        FLAT   = 1,
    };

    void       init();
    void       exit();
    void       reloaded();
    void       restyle();

    double     height();
    Buttons    buttons();
    bool       bars();
    bool       always();
    double     button();
    double     glyphScale();
    double     gap();
    double     inset();
    bool       buttonsRight();
    double     edge();
    SFont      font();

    SP<Config> minimize();
    int        minimizeExposure();
    bool       motionEnabled();

    CHyprColor system();
    bool       isLight(const CHyprColor& color);
    SInk       inkOn(const CHyprColor& bar);

    SP<Config> hover();
    SP<Config> fade();
    SP<Config> rollOut();
    SP<Config> rollIn();
    int        dwell();
    int        linger();
}
