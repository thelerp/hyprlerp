#include <render/ShaderLoader.hpp>
#include <render/ShaderManifest.hpp>

#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>

#include <gtest/gtest.h>

#include <format>
#include <map>
#include <string>

namespace {
    std::map<std::string, std::string> defines(bool cm, bool blur = false, bool blurAlphaMask = false, bool blurMatte = false, bool discard = true, bool mirror = false,
                                               bool blurMask = false, bool liquidFinish = false, bool external = false, bool downscaleAA = false, bool genieBlur = false,
                                               bool vibrancy = false, bool blurFinish = false) {
        return {
            {"USE_RGBA", "1"},
            {"USE_DISCARD", discard ? "1" : "0"},
            {"USE_TINT", "1"},
            {"USE_ROUNDING", "1"},
            {"USE_CM", cm ? "1" : "0"},
            {"USE_TONEMAP", "0"},
            {"USE_ALT_TONEMAP", "0"},
            {"USE_SDR_MOD", "0"},
            {"USE_BLUR", blur ? "1" : "0"},
            {"USE_ICC", "0"},
            {"USE_MIRROR", mirror ? "1" : "0"},
            {"USE_BLUR_MATTE", blurMatte ? "1" : "0"},
            {"USE_MOTION_BLUR", "0"},
            {"USE_BLUR_ALPHA_MASK", blurAlphaMask ? "1" : "0"},
            {"USE_BLUR_PROPORTIONAL", "0"},
            {"USE_EXTERNAL", external ? "1" : "0"},
            {"USE_BLUR_MASK", blurMask ? "1" : "0"},
            {"USE_LIQUID_FINISH", liquidFinish ? "1" : "0"},
            {"USE_DOWNSCALE_AA", downscaleAA ? "1" : "0"},
            {"USE_GENIE_BLUR", genieBlur ? "1" : "0"},
            {"USE_VIBRANCY", vibrancy ? "1" : "0"},
            {"USE_BLUR_FINISH", blurFinish ? "1" : "0"},
            {"SOURCE_TF", "9"},
            {"TARGET_TF", "9"},
        };
    }

    void parseFragment(const std::string& source, const std::string& name) {
        const glslang_input_t input = {
            .language                          = GLSLANG_SOURCE_GLSL,
            .stage                             = GLSLANG_STAGE_FRAGMENT,
            .client                            = GLSLANG_CLIENT_NONE,
            .target_language                   = GLSLANG_TARGET_NONE,
            .code                              = source.c_str(),
            .default_version                   = 100,
            .default_profile                   = GLSLANG_NO_PROFILE,
            .force_default_version_and_profile = false,
            .forward_compatible                = false,
            .messages                          = GLSLANG_MSG_DEFAULT_BIT,
            .resource                          = glslang_default_resource(),
            .callbacks                         = nullptr,
            .callbacks_ctx                     = nullptr,
        };

        glslang_shader_t* shader = glslang_shader_create(&input);
        ASSERT_NE(shader, nullptr);
        ASSERT_TRUE(glslang_shader_preprocess(shader, &input)) << name << ": " << glslang_shader_get_info_log(shader);
        ASSERT_TRUE(glslang_shader_parse(shader, &input)) << name << ": " << glslang_shader_get_info_log(shader);
        glslang_shader_delete(shader);
    }
}

TEST(LiquidGlass, ShadersCompileWithAndWithoutColorManagement) {
    glslang_initialize_process();

    for (const auto FRAG : {Render::SH_FRAG_LIQUIDFINISH, Render::SH_FRAG_LIQUIDMASK, Render::SH_FRAG_LIQUIDJFA, Render::SH_FRAG_LIQUIDSDF, Render::SH_FRAG_LIQUIDSMOOTH}) {
        for (const bool CM : {false, true}) {
            Render::CShaderLoader loader(Render::SHADER_INCLUDES, Render::FRAG_SHADERS);
            const auto            name   = std::string{Render::FRAG_SHADERS[FRAG]};
            const auto            source = loader.process(name, defines(CM));
            parseFragment(source, std::format("{} CM={}", name, CM ? 1 : 0));
        }
    }

    for (const bool CM : {false, true}) {
        for (const bool BLUR_ALPHA_MASK : {false, true}) {
            for (const bool BLUR_MATTE : {false, true}) {
                for (const bool DISCARD : {false, true}) {
                    Render::CShaderLoader loader(Render::SHADER_INCLUDES, Render::FRAG_SHADERS);
                    const auto            name   = std::string{Render::FRAG_SHADERS[Render::SH_FRAG_SURFACE]};
                    const auto            source = loader.process(name, defines(CM, true, BLUR_ALPHA_MASK, BLUR_MATTE, DISCARD));
                    parseFragment(source,
                                  std::format("{} CM={} BLUR=1 ALPHA_MASK={} MATTE={} DISCARD={}", name, CM ? 1 : 0, BLUR_ALPHA_MASK ? 1 : 0, BLUR_MATTE ? 1 : 0, DISCARD ? 1 : 0));
                }
            }
        }
    }

    for (const bool CM : {false, true}) {
        for (const bool MIRROR : {false, true}) {
            Render::CShaderLoader loader(Render::SHADER_INCLUDES, Render::FRAG_SHADERS);
            const auto            name   = std::string{Render::FRAG_SHADERS[Render::SH_FRAG_SURFACE]};
            const auto            source = loader.process(name, defines(CM, true, true, false, false, MIRROR, true));
            parseFragment(source, std::format("{} CM={} BLUR=1 BLUR_MASK=1 MIRROR={}", name, CM ? 1 : 0, MIRROR ? 1 : 0));
        }
    }

    for (const bool CM : {false, true}) {
        for (const bool MIRROR : {false, true}) {
            for (const bool DISCARD : {false, true}) {
                Render::CShaderLoader loader(Render::SHADER_INCLUDES, Render::FRAG_SHADERS);
                const auto            name   = std::string{Render::FRAG_SHADERS[Render::SH_FRAG_SURFACE]};
                const auto            source = loader.process(name, defines(CM, true, true, false, DISCARD, MIRROR, false, true));
                parseFragment(source, std::format("{} CM={} BLUR=1 LIQUID_FINISH=1 DISCARD={} MIRROR={}", name, CM ? 1 : 0, DISCARD ? 1 : 0, MIRROR ? 1 : 0));
            }
        }
    }

    for (const bool CM : {false, true}) {
        for (const bool EXTERNAL : {false, true}) {
            for (const bool DOWNSCALE_AA : {false, true}) {
                Render::CShaderLoader loader(Render::SHADER_INCLUDES, Render::FRAG_SHADERS);
                const auto            name   = std::string{Render::FRAG_SHADERS[Render::SH_FRAG_SURFACE]};
                const auto            source = loader.process(name, defines(CM, false, false, false, true, false, false, false, EXTERNAL, DOWNSCALE_AA));
                parseFragment(source, std::format("{} CM={} EXTERNAL={} DOWNSCALE_AA={}", name, CM ? 1 : 0, EXTERNAL ? 1 : 0, DOWNSCALE_AA ? 1 : 0));
            }
        }
    }

    for (const bool CM : {false, true}) {
        Render::CShaderLoader loader(Render::SHADER_INCLUDES, Render::FRAG_SHADERS);
        const auto            name   = std::string{Render::FRAG_SHADERS[Render::SH_FRAG_SURFACE]};
        const auto            source = loader.process(name, defines(CM, false, false, false, false, false, false, false, false, false, true));
        parseFragment(source, std::format("{} CM={} GENIE_BLUR=1", name, CM ? 1 : 0));
    }

    for (const bool VIBRANCY : {false, true}) {
        Render::CShaderLoader loader(Render::SHADER_INCLUDES, Render::FRAG_SHADERS);
        const auto            name   = std::string{Render::FRAG_SHADERS[Render::SH_FRAG_BLUR1]};
        const auto            source = loader.process(name, defines(false, false, false, false, false, false, false, false, false, false, false, VIBRANCY, false));
        parseFragment(source, std::format("{} VIBRANCY={}", name, VIBRANCY ? 1 : 0));
    }

    for (const bool CM : {false, true}) {
        for (const bool BLUR_FINISH : {false, true}) {
            Render::CShaderLoader loader(Render::SHADER_INCLUDES, Render::FRAG_SHADERS);
            const auto            name   = std::string{Render::FRAG_SHADERS[Render::SH_FRAG_BLUR2]};
            const auto            source = loader.process(name, defines(CM, false, false, false, false, false, false, false, false, false, false, false, BLUR_FINISH));
            parseFragment(source, std::format("{} CM={} BLUR_FINISH={}", name, CM ? 1 : 0, BLUR_FINISH ? 1 : 0));
        }
    }

    for (const bool CM : {false, true}) {
        Render::CShaderLoader loader(Render::SHADER_INCLUDES, Render::FRAG_SHADERS);
        const auto            name   = std::string{Render::FRAG_SHADERS[Render::SH_FRAG_BLURFINISH]};
        const auto            source = loader.process(name, defines(CM));
        parseFragment(source, std::format("{} CM={}", name, CM ? 1 : 0));
    }

    glslang_finalize_process();
}
