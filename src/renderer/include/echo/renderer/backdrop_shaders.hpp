#pragma once
// The class -1 backdrop PSs (the arena's horizon rings and far grid, scene rows 2-6, and dyson's horizon
// ring): one unlit
// flipbook shader whose every constant is compiled into the PS, so the preview keys them by the
// shaderset symbol. Constants and line citations: our notes, Round 10.
#include <algorithm>
#include <array>
#include <cstdint>

namespace echo::render {

// A shaderset whose every PS is byte-identical to a ported one's (recon/scene_backdrop/programs_alias.tsv,
// verified by find_aliases.py): it draws with the port of `target`.
struct BackdropAlias {
    std::uint64_t shaderset;
    std::uint64_t target;
};

#include "backdrop_aliases.inc"

// kBackdropAliases is sorted by shaderset.
inline std::uint64_t backdrop_port_key(std::uint64_t shaderset) {
    const auto it = std::lower_bound(kBackdropAliases.begin(), kBackdropAliases.end(), shaderset,
                                     [](const BackdropAlias& a, std::uint64_t s) { return a.shaderset < s; });
    return it != kBackdropAliases.end() && it->shaderset == shaderset ? it->target : shaderset;
}

struct BackdropShader {
    std::uint64_t shaderset;
    float rate, phase;          // flipbook time t = k_time0_x * rate + phase (+ the material's offset)
    float frames;               // 126: ping-pong over 64 cells; 78: linear
    bool  pingpong;
    float columns, rows;        // atlas grid
    float scroll_u, scroll_v;   // u += scroll_u * time, v -= scroll_v * time
    std::uint32_t weights;      // 0: none; 1: w1 = sat(BLEND.x); 2: and w2 = sat(BLEND.y) x noise mask
    float noise_uv, noise_scale, noise_offset;
    std::array<float, 3> colour;
    bool  clamp_rgb;            // rows 2-5 clamp rgb to [0, 11000]
    bool  offset_is_flipbook;   // the material's one property: layer0_flipbook_offset, else _uoffset
};

inline constexpr std::array<BackdropShader, 5> kBackdropShaders{{
    {0x98452AB7FFA679CAull, 3.f, 0.f, 126.f, true, 8.f, 8.f, 0.01f, 4.3711e-10f, 2, 0.25f, 100.f, 0.368f,
     {0.000248924f, 0.07634889f, 0.11f}, true, false},
    {0xAC97821C799FBCF0ull, 4.f, 8.f, 126.f, true, 8.f, 8.f, 0.f, 0.f, 1, 0.f, 0.f, 0.f,
     {6.788837e-05f, 0.02082242f, 0.03f}, true, false},
    {0xE5CD92787D6492D4ull, 6.f, 0.f, 126.f, true, 8.f, 8.f, 0.f, 0.f, 1, 0.f, 0.f, 0.f,
     {0.000535104f, 0.0902305f, 0.13f}, true, false},
    {0x50AC29A05A4C35FEull, 15.f, 0.f, 78.f, false, 6.f, 13.f, 0.f, 0.f, 0, 0.f, 0.f, 0.f,
     {0.35f, 0.05179935f, 0.1041786f}, false, true},
    // dyson's ring (ps 2ef8984fd06a): 0x98452AB7FFA679CA's flipbook, weights and bindings, but it writes
    // the clamped weight product to rgb unscaled, so its colour is white.
    {0xF01236A3F571D715ull, 3.f, 0.f, 126.f, true, 8.f, 8.f, 0.01f, 4.3711e-10f, 2, 0.25f, 100.f, 0.368f,
     {1.f, 1.f, 1.f}, true, false},
}};

inline const BackdropShader* backdrop_shader(std::uint64_t shaderset) {
    shaderset = backdrop_port_key(shaderset);
    for (const BackdropShader& s : kBackdropShaders) {
        if (s.shaderset == shaderset) return &s;
    }
    return nullptr;
}

// The class -1 backdrop PSs drawn by scene.hlsl's lit_backdrop_ps: dyson's shell surface (ps be09bd0b9f57)
// followed by the engine's lit-translucent lighting (translucent_lighting.hlsli). Its maps are the element's
// layer0_albedo_map, layer1_flowmap_map and layer1_blend_mask.
inline constexpr std::array<std::uint64_t, 1> kLitBackdropShaders{0x0C219725472F852Bull};

inline bool lit_backdrop_shader(std::uint64_t shaderset) {
    shaderset = backdrop_port_key(shaderset);
    for (const std::uint64_t s : kLitBackdropShaders) {
        if (s == shaderset) return true;
    }
    return false;
}

// The rest of dyson's backdrop: each PS ported as its own function in backdrop_programs*.hlsli, which
// scene.hlsl's bp_program switch picks by `id`. `slots` are the element inputs the PS samples (its
// SGShaderInputs byte offset / 4), in the order the function's bp_tex index k reads them.
// A matparamcb dword the program reads (bp_matparam), filled from one component of a material property.
struct BackdropProgramParam {
    std::uint16_t dword;   // < 16384: a constant buffer's 4096 registers
    std::uint8_t  component;
    const char*  property;
};

struct BackdropProgram {
    std::uint64_t shaderset;
    std::uint32_t id;
    std::uint32_t slot_count;
    std::array<std::uint8_t, 12> slots;
    // false: ported, but its whole output is lighting the preview does not bind for a scene mesh-list draw
    // (programs_held.tsv), so the batch is drawn with the generic law as an unported one is.
    bool drawn;
    std::uint32_t param_count;
    std::array<BackdropProgramParam, 8> params;
};

#include "backdrop_programs_table.inc"

inline const BackdropProgram* backdrop_program(std::uint64_t shaderset) {
    shaderset = backdrop_port_key(shaderset);
    for (const BackdropProgram& p : kBackdropPrograms) {
        if (p.shaderset == shaderset) return &p;
    }
    return nullptr;
}

}  // namespace echo::render
