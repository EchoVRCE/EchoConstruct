#pragma once
// The arena goals' laser-filler sheets (dynamic mesh 0x4E8F40C809BC2B31, shaderset 0xF2B5CCD4F6CE994E):
// two emissive PSs used by no other shaderset. Every factor comes from the material except the scroll
// directions, which are compiled into each PS. Formulas and line citations: our notes,
// Round 11.
#include <array>
#include <cstdint>

namespace echo::render {

struct FxShader {
    std::uint64_t shaderset;
    std::uint32_t variant;
    bool flow;                        // variant 1: layer1's flow-mapped emissive, weighted by BLEND.x
    std::array<float, 2> emissive_scroll;   // (u, v) per unit of scrollspeed x k_time0_x
    std::array<float, 2> base_scroll;       // layer0 basecolor, variant 1 only
};

inline constexpr std::array<FxShader, 2> kFxShaders{{
    {0xF2B5CCD4F6CE994Eull, 0, false, {-0.0871557f, 0.9961947f}, {0.f, 0.f}},
    {0xF2B5CCD4F6CE994Eull, 1, true, {0.1391731f, 0.9902681f}, {-0.258819f, 0.9659258f}},
}};

inline const FxShader* fx_shader(std::uint64_t shaderset, std::uint32_t variant) {
    for (const FxShader& s : kFxShaders) {
        if (s.shaderset == shaderset && s.variant == variant) return &s;
    }
    return nullptr;
}

}  // namespace echo::render
