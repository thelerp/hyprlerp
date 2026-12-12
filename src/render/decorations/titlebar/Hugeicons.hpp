#pragma once

// Hugeicons Stroke Rounded (MIT, Copyright (c) 2025 Hugeicons; see LICENSES/MIT-Hugeicons.txt).
#include <array>
#include <string_view>

namespace TitleBarDecor::Hugeicons {
    inline constexpr std::array<std::string_view, 3> windowGlyphs = {
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none"> <path d="M18.9991 19L5 5.00098" stroke="white" stroke-linecap="round" stroke-linejoin="round" stroke-width="1.5" /> <path d="M19 5L5.00092 18.999" stroke="white" stroke-linecap="round" stroke-linejoin="round" stroke-width="1.5" /> </svg>)svg", // Cancel01
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none"> <path d="M20 12L4 12" stroke="white" stroke-linecap="round" stroke-linejoin="round" stroke-width="1.5" /> </svg>)svg", // MinusSign
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none"> <path d="M12.001 4.00101V20.001" stroke="white" stroke-linecap="round" stroke-linejoin="round" stroke-width="1.5" /> <path d="M20.001 12.001L4.00098 12.001" stroke="white" stroke-linecap="round" stroke-linejoin="round" stroke-width="1.5" /> </svg>)svg", // Add01
    };
}
