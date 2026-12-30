// --make-quest-smoke-map <out dir> --quest-data <quest> --corpus <pc> --level <stock level> [--smoke-mutant
// drop-trigger|drop-custom-3d]: the one Quest smoke map (QUEST-PARITY §3.2, R5). A map from the stock level
// gets one generated item per family (an imported model with its material and colour, normal and data textures, a
// live light, a trigger, a land zone, a mover door, a script, a stock ambient sound, four project sounds, a particle,
// a decal and the mode's rules graph), all made through the controller and the agent's own ops, then a PC + Quest
// export. Each row passes only on a report entry with its code naming its qsm_ item, or, for a carried part, on its
// record in the written Quest map. Writes
// <out dir>\quest_smoke_checklist.md for the headset run. Never launches the game.
//
// --export-stock-level <out dir> --quest-data <quest> --corpus <pc> --level <stock level>: an unchanged copy of the
// level exported for PC and Quest, with the time, the sizes and the report. Never launches the game. With
// --project <map.emk2> it exports that map instead.
//
// --selftest-custom-sound-quest <out dir> --quest-data <quest> --corpus <pc> --level <stock level>: a map with two
// project sounds exported for Quest; the Quest map's project bank must be a CWWiseSoundBankResourceAndroid record and
// the report must hold one QS.AUDIO.PROJECT_SOUND entry per sound. Never launches the game.
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include <echo/bakes/probe_set.hpp>
#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/codecs/wwise_bank_write.hpp>
#include <echo/distribution/play.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/mcp/json.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/export_verify.hpp>
#include <echo/quest/keys.hpp>
#include <echo/quest/quest_content_pack.hpp>
#include <echo/quest/quest_map_writer.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/rules.hpp>
#include <echo/quest/steps_carry.hpp>
#include <echo/quest/steps_smalldiff.hpp>
#include <echo/scripting/build.hpp>
#include <ui/audio_parts.hpp>
#include <ui/custom_sounds.hpp>
#include <ui/bake_job.hpp>
#include <ui/map_builder.hpp>
#include <ui/particle_parts.hpp>
#include <ui/play_job.hpp>
#include <ui/project_assets.hpp>
#include <ui/quest_script_promote.hpp>

#include "agent/bridge.hpp"
#include "agent/content.hpp"
#include "agent/op_registry.hpp"
#include "agent/row_source.hpp"
#include "component_suggestions.hpp"
#include "graph_panel.hpp"
#include "object_templates.hpp"
#include "viewport_tools.hpp"
#include "agent/tools.hpp"
#include "commands.hpp"
#include "play_panel.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"

namespace echo::shell {
namespace fs = std::filesystem;
namespace {

using quest::Family;

// ── Rows (§3.2) ─────────────────────────────────────────────────────────────────────────────────

struct SmokeRow {
    int                                     number;
    std::string_view                        item;
    std::optional<Family>                   family;   // none: an optional row with no rule code of its own
    std::array<std::string_view, 2>         codes;    // the entry codes that cover it; the second may be empty
    std::vector<std::string_view>           tokens;   // every one needs its own entry
    std::string_view                        headset;
    bool                                    optional{};
    bool                                    ledger_match{};   // row 10: a stock bank with a Quest twin is a ledger row
    bool                                    own_probe_set{};  // row 4: the entry is the map's own probe set, by its name
    // A carried component type (the Win10 name) has a Quest swap row and no report entry: the token's actor needs a
    // record in the Quest map's table of that type, read back from the written file.
    std::vector<std::string_view>           carried;
    // Lights, particles and decals are reported per table, not per object: token i is covered by an entry whose
    // original names categories[i] ("3 runtime lights") while the token's object is in the document.
    std::vector<std::string_view>           categories;
    // Row 1: a project mesh whose type has a Quest twin is written natively, with a ledger row and no entry.
    bool                                    written_resource{};
};

// qsm_prop, not §3.2's qsm_model: a token must not be part of another (qsm_mode). Row 4: a level holds one probe
// set, so §3.2's two sets are one set with a shaded probe and a bright one, compressed as in stock Quest levels.
// Rows 6-8: triggers and land zones are CEventCR, the door a stock copy, all with Quest swap rows (QUEST-Q9), so
// they are carried with no entry; the gate reads their records back from the Quest map.
const std::vector<SmokeRow>& smoke_rows() {
    static const bool scripts = ui::quest_ships_map_scripts();   // Google's Android tools are there
    static const std::vector<SmokeRow> rows{
        {1, "Imported model", Family::F5, {"QS.F5.RETYPE", ""}, {"qsm_prop"}, "Visible, right shape and place", false, false, false, {}, {},
         true},
        {2, "Custom material on it", Family::F6, {"QS.F6.MATERIAL", "QS.MAT.NEAREST"}, {"qsm_mat"}, "Colour close to PC"},
        {3, "Colour, normal and data textures", Family::F7, {"QS.F7.ASTC", ""}, {"qsm_tex_color", "qsm_tex_normal", "qsm_tex_data"},
         "No blockiness at arm's length"},
        {4, "Baked reflection probes: one in shade, one beside a bright light (radiance above 1)", Family::F8,
         {"QS.F8.PROBE_TRANSCODED", "QS.F8.PROBE_CLIPPED"}, {},
         "Loads. The Quest game draws no reflections, so metal looks matt, as in its own levels", false, false, true},
        {5, "Live light", Family::F9, {"QS.F9.KEPT", "QS.FX.LIGHTS_REDUCED"}, {"qsm_light"}, "Light present", false, false, false, {}, {"runtime lights"}},
        {6, "Trigger volume (carried: CEventCR has a Quest swap row)", Family::F1, {"", ""}, {"qsm_trigger"},
         scripts ? "Chime plays on entering it" : "Nothing on entering it (expected: scripts need Google's Android tools)",
         false, false, false, {"CEventCR"}},
        {7, "Land zone (carried: CEventCR has a Quest swap row)", Family::F1, {"", ""}, {"qsm_landzone"}, "Landing works", false, false,
         false, {"CEventCR"}},
        {8, "Mover door (carried)", Family::F1, {"", ""}, {"qsm_door"},
         scripts ? "Door rises when the round starts and drops back on a round restart" : "Door is there and stays closed (scripts need Google's Android tools)",
         false, false, false, {"CTransformCR"}},
        scripts ? SmokeRow{9, "Script: start tone and DebugPrint \"qsm start\"; chime and DebugPrint \"qsm trigger\" on the trigger", Family::F4,
                           {"QS.F4.SCRIPT_MODULE", ""}, {"qsm_script"},
                           "Start tone = module loaded; chime = trigger fired; the adb logcat line = the DebugPrint sink (record its tag)"}
                : SmokeRow{9, "Own script (left out: no Android tools on this PC)", Family::F4, {"QS.F4.SCRIPT_DROPPED", ""}, {"qsm_script"},
                           "No start tone, no chime on the trigger (expected); both still play in the PC level", false, false, false, {},
                           {"The script 'Qsm script'"}},
        {10, "Stock ambient sound", Family::F13, {"QS.AUDIO.NEAREST_BANK", ""}, {"qsm_amb"}, "Audible", false, true},
        {11, "Custom 2D loop, custom 3D loop, start tone, chime", Family::F13, {"QS.AUDIO.PROJECT_SOUND", ""},
         {"qsm_loop2d", "qsm_loop3d", "qsm_start", "qsm_chime"}, "Audible; the 3D loop falls off with distance"},
        {12, "Particle effect (PC only: Quest ships no particle effects)", Family::F10, {"QS.TYPE.PC_ONLY", ""}, {"qsm_fx"},
         "Absent on the headset (expected); still there in the PC level", false, false, false, {}, {"CGParticleEffectResource"}},
        {13, "Decal (PC only: the Quest game turns decals off)", Family::F10, {"QS.TYPE.PC_ONLY", ""}, {"qsm_decal"},
         "Absent on the headset (expected); still there in the PC level", false, false, false, {}, {"CDecalCR"}},
        scripts ? SmokeRow{14, "Game mode rules graph", Family::F4, {"QS.F4.SCRIPT_MODULE", ""}, {"qsm_mode"},
                           "Mode starts (score, timer); check the QS.F4.PORT_UNWITNESSED lines below"}
                : SmokeRow{14, "Game mode rules (left out: no Android tools on this PC; the Quest match ends on a lead of 3)", Family::F4,
                           {"QS.F4.SCRIPT_DROPPED", ""}, {"qsm_mode"},
                           "The match ends when a team leads by 3, if the map loads in place of a stock arena", false, false, false, {},
                           {"The rules 'First to 3'"}},
        {15, "Combat level from a combat template", Family::F3, {"QS.F3.COMBAT_CARRY", ""}, {"qsm_combat"},
         "Weapons fire with nevr combat installed", true},
        {16, "Family copy that streams sub-levels", std::nullopt, {"", ""}, {}, "Sub-level loads on Quest", true},
        {17, "CDN publish to a test channel, then join <id>_lowspec", std::nullopt, {"", ""}, {}, "Level loads from the CDN, sounds play",
         true},
        // Ruling X-1: the Quest game registers the F2 types with the PC data layout, so they are carried under their
        // derived Quest type. The moving platform is the one a user places; the entry is per table, like row 13.
        {18, "Moving platform, networked (CR15PlatformCR, carried; not yet verified on the headset)", Family::F2, {"QS.F2.ENGINE_CARRY", ""},
         {"qsm_platform"}, "The platform moves along its path as on PC (carried; not yet verified on the headset: check it works)", false, false,
         false, {}, {"CR15PlatformCR"}},
    };
    return rows;
}

// The rows' own defects: a code missing from the rules table or outside the row's family, a duplicate token, or a
// token inside another (an entry for one would cover both).
// A carried type is named as the Quest family table names it ("CEventCR"); 0 when the table lacks it.
u64 family_win10(std::string_view name) {
    for (const quest::FamilyType& t : quest::quest_family_types())
        if (!t.sidecar && t.name == name) return t.win10;
    return 0;
}

std::vector<std::string> lint_smoke_rows(std::span<const SmokeRow> rows) {
    std::vector<std::string>      out;
    std::vector<std::string_view> tokens;
    for (const SmokeRow& row : rows) {
        for (std::string_view code : row.codes) {
            if (code.empty()) continue;
            if (quest::find_rule_code(code) == nullptr) out.push_back(std::format("row {}: {} is not in the rules table", row.number, code));
            else if (!row.family || !quest::family_has_code(*row.family, code))
                out.push_back(std::format("row {}: {} is not a code of family {}", row.number, code,
                                          row.family ? quest::family_name(*row.family) : std::string_view("(none)")));
        }
        if (!row.optional && row.codes[0].empty() && row.carried.empty())
            out.push_back(std::format("row {}: a required row names no code and no carried type", row.number));
        if (row.own_probe_set && row.codes[0].empty()) out.push_back(std::format("row {}: a probe-set row names no code", row.number));
        for (std::string_view type : row.carried) {
            const u64 win10 = family_win10(type);
            if (win10 == 0) out.push_back(std::format("row {}: carried {} is not in the Quest family table", row.number, type));
            else if (codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(win10)) == nullptr)
                out.push_back(std::format("row {}: carried {} is not a component table type", row.number, type));
            else if (!quest::to_android(quest::Win10Key{win10, 0}))
                out.push_back(std::format("row {}: carried {} has no Quest swap row", row.number, type));
        }
        tokens.insert(tokens.end(), row.tokens.begin(), row.tokens.end());
    }
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        for (std::size_t j = 0; j < tokens.size(); ++j) {
            if (i == j) continue;
            if (tokens[i] == tokens[j] && i < j) out.push_back(std::format("token {} is used twice", tokens[i]));
            else if (tokens[i] != tokens[j] && tokens[j].find(tokens[i]) != std::string_view::npos)
                out.push_back(std::format("token {} is part of {}", tokens[i], tokens[j]));
        }
    }
    return out;
}

// ── Generated content ───────────────────────────────────────────────────────────────────────────

std::vector<fs::path> args_after(std::wstring_view flag) {
    int                   argc = 0;
    LPWSTR*               argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<fs::path> out;
    for (int i = 0; argv != nullptr && i < argc; ++i) {
        if (flag != argv[i]) continue;
        for (int j = i + 1; j < argc && std::wstring_view(argv[j]).substr(0, 2) != L"--"; ++j) out.emplace_back(argv[j]);
        break;
    }
    LocalFree(argv);
    return out;
}

void put_le(std::vector<u8>& out, u64 value, int bytes) {
    for (int i = 0; i < bytes; ++i) out.push_back(static_cast<u8>((value >> (8 * i)) & 0xFFu));
}
void put_be(std::vector<u8>& out, u32 value) {
    for (int i = 3; i >= 0; --i) out.push_back(static_cast<u8>((value >> (8 * i)) & 0xFFu));
}

bool write_file(const fs::path& path, std::span<const u8> bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

// A sine at -18 dBFS, 48 kHz mono 16-bit, with 10 ms fades so a loop does not click (custom_sound_selftest's tone).
bool write_tone(const fs::path& path, double hz, double seconds) {
    constexpr u32   kRate = 48000;
    constexpr double kPeak = 0.125893;
    const u32       frames = static_cast<u32>(seconds * kRate);
    const u32       fade = kRate / 100;
    std::vector<u8> wav;
    wav.insert(wav.end(), {'R', 'I', 'F', 'F'});
    put_le(wav, 36 + frames * 2, 4);
    wav.insert(wav.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    put_le(wav, 16, 4);
    put_le(wav, 1, 2);
    put_le(wav, 1, 2);
    put_le(wav, kRate, 4);
    put_le(wav, kRate * 2, 4);
    put_le(wav, 2, 2);
    put_le(wav, 16, 2);
    wav.insert(wav.end(), {'d', 'a', 't', 'a'});
    put_le(wav, frames * 2, 4);
    for (u32 i = 0; i < frames; ++i) {
        const double ramp = std::min({1.0, static_cast<double>(i) / fade, static_cast<double>(frames - 1 - i) / fade});
        const double v = kPeak * ramp * std::sin(2.0 * std::numbers::pi * hz * i / kRate);
        put_le(wav, static_cast<u16>(static_cast<i16>(std::lround(v * 32767.0))), 2);
    }
    return write_file(path, wav);
}

u32 crc32(std::span<const u8> bytes, u32 crc = 0) {
    crc = ~crc;
    for (u8 b : bytes) {
        crc ^= b;
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

// An RGBA8 PNG with stored (uncompressed) deflate blocks: no codec needed for a 64x64 test image.
std::vector<u8> png_rgba(u32 width, u32 height, std::span<const u8> rgba) {
    std::vector<u8> raw;
    raw.reserve((width * 4 + 1) * height);
    for (u32 y = 0; y < height; ++y) {
        raw.push_back(0);
        const u8* row = rgba.data() + static_cast<std::size_t>(y) * width * 4;
        raw.insert(raw.end(), row, row + width * 4);
    }
    std::vector<u8> zlib{0x78, 0x01};
    for (std::size_t at = 0; at < raw.size();) {
        const std::size_t n = std::min<std::size_t>(65535, raw.size() - at);
        zlib.push_back(at + n == raw.size() ? 1 : 0);
        put_le(zlib, n, 2);
        put_le(zlib, ~n & 0xFFFFu, 2);
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(at), raw.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
    }
    u32 a = 1, b = 0;
    for (u8 v : raw) {
        a = (a + v) % 65521;
        b = (b + a) % 65521;
    }
    put_be(zlib, (b << 16) | a);

    std::vector<u8> png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    const auto chunk = [&png](const char (&tag)[5], std::span<const u8> data) {
        put_be(png, static_cast<u32>(data.size()));
        const std::size_t from = png.size();
        png.insert(png.end(), tag, tag + 4);
        png.insert(png.end(), data.begin(), data.end());
        put_be(png, crc32(std::span<const u8>(png).subspan(from)));
    };
    std::vector<u8> header;
    put_be(header, width);
    put_be(header, height);
    header.insert(header.end(), {8, 6, 0, 0, 0});
    chunk("IHDR", header);
    chunk("IDAT", zlib);
    chunk("IEND", {});
    return png;
}

// The three gate roles: a colour checker (sRGB colour), a bumpy normal map, and a data map (occlusion, roughness,
// metalness channels) with gradients, so a too-coarse block size shows.
bool write_textures(const fs::path& dir) {
    constexpr u32 kSize = 64;
    std::vector<u8> colour(kSize * kSize * 4), normal(colour.size()), data(colour.size());
    for (u32 y = 0; y < kSize; ++y) {
        for (u32 x = 0; x < kSize; ++x) {
            const std::size_t at = (static_cast<std::size_t>(y) * kSize + x) * 4;
            const bool        cell = ((x / 8) + (y / 8)) % 2 == 0;
            colour[at] = cell ? 200 : 40;
            colour[at + 1] = static_cast<u8>(x * 4);
            colour[at + 2] = cell ? 60 : 220;
            const double nx = 0.4 * std::sin(x * 0.5), ny = 0.4 * std::cos(y * 0.5);
            const double nz = std::sqrt(std::max(0.0, 1.0 - nx * nx - ny * ny));
            normal[at] = static_cast<u8>(std::lround((nx * 0.5 + 0.5) * 255));
            normal[at + 1] = static_cast<u8>(std::lround((ny * 0.5 + 0.5) * 255));
            normal[at + 2] = static_cast<u8>(std::lround((nz * 0.5 + 0.5) * 255));
            data[at] = 255;
            data[at + 1] = static_cast<u8>(y * 4);
            data[at + 2] = static_cast<u8>(255 - x * 4);
            colour[at + 3] = normal[at + 3] = data[at + 3] = 255;
        }
    }
    return write_file(dir / "qsm_tex_color.png", png_rgba(kSize, kSize, colour)) &&
           write_file(dir / "qsm_tex_normal.png", png_rgba(kSize, kSize, normal)) &&
           write_file(dir / "qsm_tex_data.png", png_rgba(kSize, kSize, data));
}

// A 1.5 m box as glTF 2.0 with an external buffer and the three PNGs, material qsm_mat sampling all of them.
bool write_model(const fs::path& dir) {
    constexpr f32 h = 0.75f;
    struct Face {
        Vec3 n, u, v;
    };
    const Face faces[] = {{{1, 0, 0}, {0, 0, -1}, {0, 1, 0}},  {{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}}, {{0, 1, 0}, {1, 0, 0}, {0, 0, -1}},
                          {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}}, {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}},  {{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}}};
    std::vector<u8> bin;
    std::vector<u8> normals, uvs, indices;
    for (const Face& f : faces) {
        for (int corner = 0; corner < 4; ++corner) {
            const f32 su = (corner == 1 || corner == 2) ? 1.f : -1.f, sv = corner >= 2 ? 1.f : -1.f;
            const f32 p[3] = {h * (f.n.x + su * f.u.x + sv * f.v.x), h * (f.n.y + su * f.u.y + sv * f.v.y), h * (f.n.z + su * f.u.z + sv * f.v.z)};
            const f32 n[3] = {f.n.x, f.n.y, f.n.z};
            const f32 t[2] = {su * 0.5f + 0.5f, 0.5f - sv * 0.5f};
            bin.insert(bin.end(), reinterpret_cast<const u8*>(p), reinterpret_cast<const u8*>(p) + sizeof p);
            normals.insert(normals.end(), reinterpret_cast<const u8*>(n), reinterpret_cast<const u8*>(n) + sizeof n);
            uvs.insert(uvs.end(), reinterpret_cast<const u8*>(t), reinterpret_cast<const u8*>(t) + sizeof t);
        }
    }
    for (u32 face = 0; face < 6; ++face) {
        for (u32 i : {0u, 1u, 2u, 0u, 2u, 3u}) put_le(indices, face * 4 + i, 4);
    }
    const std::size_t normals_at = bin.size();
    bin.insert(bin.end(), normals.begin(), normals.end());
    const std::size_t uvs_at = bin.size();
    bin.insert(bin.end(), uvs.begin(), uvs.end());
    const std::size_t indices_at = bin.size();
    bin.insert(bin.end(), indices.begin(), indices.end());
    if (!write_file(dir / "qsm_prop.bin", bin)) return false;

    const std::string gltf = std::format(
        R"({{"asset":{{"version":"2.0"}},"scene":0,"scenes":[{{"nodes":[0]}}],"nodes":[{{"name":"qsm_prop","mesh":0}}],)"
        R"("meshes":[{{"name":"qsm_prop","primitives":[{{"attributes":{{"POSITION":0,"NORMAL":1,"TEXCOORD_0":2}},"indices":3,"material":0}}]}}],)"
        R"("materials":[{{"name":"qsm_mat","pbrMetallicRoughness":{{"baseColorTexture":{{"index":0}},"metallicRoughnessTexture":{{"index":2}}}},)"
        R"("normalTexture":{{"index":1}}}}],)"
        R"("textures":[{{"source":0}},{{"source":1}},{{"source":2}}],)"
        R"("images":[{{"name":"qsm_tex_color","uri":"qsm_tex_color.png"}},{{"name":"qsm_tex_normal","uri":"qsm_tex_normal.png"}},)"
        R"({{"name":"qsm_tex_data","uri":"qsm_tex_data.png"}}],)"
        R"("buffers":[{{"uri":"qsm_prop.bin","byteLength":{}}}],)"
        R"("bufferViews":[{{"buffer":0,"byteOffset":0,"byteLength":{}}},{{"buffer":0,"byteOffset":{},"byteLength":{}}},)"
        R"({{"buffer":0,"byteOffset":{},"byteLength":{}}},{{"buffer":0,"byteOffset":{},"byteLength":{}}}],)"
        R"("accessors":[{{"bufferView":0,"componentType":5126,"count":24,"type":"VEC3","min":[{},{},{}],"max":[{},{},{}]}},)"
        R"({{"bufferView":1,"componentType":5126,"count":24,"type":"VEC3"}},{{"bufferView":2,"componentType":5126,"count":24,"type":"VEC2"}},)"
        R"({{"bufferView":3,"componentType":5125,"count":36,"type":"SCALAR"}}]}})",
        bin.size(), normals_at, normals_at, normals.size(), uvs_at, uvs.size(), indices_at, indices.size(), -h, -h, -h, h, h, h);
    std::ofstream out(dir / "qsm_prop.gltf", std::ios::binary);
    out << gltf;
    return static_cast<bool>(out);
}

// ── Export and its evidence ─────────────────────────────────────────────────────────────────────

struct QuestRun {
    bool                                           started{};
    ui::TargetResult                               pc, quest;
    std::shared_ptr<const quest::ConversionReport> report;
    std::vector<std::string>                       lines;   // every issue and job line, for the log
};

// The Export button's job with the PC and Quest targets on, run to the end. Bakes through the shell's BakeController
// when there is one (a blank map's lighting, the smoke map's probes); copy_into_game is off.
QuestRun export_for_quest(Shell& s, const std::string& map, const fs::path& out_dir, const fs::path& quest_data) {
    ui::JobRequest request;
    request.kind = ui::JobKind::Export;
    request.export_options.map_name = map;
    request.export_options.output = out_dir / (map + ".kfclvl");
    request.export_options.install_root = game_folder();
    request.install_root = request.export_options.install_root;
    request.author = "quest_smoke_selftest";
    request.copy_into_game = false;
    QuestRun run;
    Status   refused = ui::apply_project_export_settings(request, s.session().settings(), map, quest_data);
    request.targets.pc = true;
    request.targets.quest = true;
    request.quest_data = quest_data;
    std::unique_ptr<ui::PlayJob> job;
    if (refused.ok()) {
        job = s.bake ? ui::start_play_job(s.controller, std::move(request), std::make_shared<ui::PlayMonitor>(), refused, *s.bake)
                     : ui::start_play_job(s.controller, std::move(request), std::make_shared<ui::PlayMonitor>(), refused);
    }
    for (const Diagnostic& d : refused.diagnostics()) run.lines.push_back("[" + d.code + "] " + d.message);
    if (!job) return run;
    run.started = true;
    const auto started = std::chrono::steady_clock::now();
    const auto drain = [&] {
        ui::JobUpdate update = job->poll();
        if (update.pc.status != ui::TargetStatus::NotAsked) run.pc = update.pc;
        if (update.quest.status != ui::TargetStatus::NotAsked) run.quest = update.quest;
        if (update.quest_report) run.report = update.quest_report;
        for (const ui::Issue& issue : update.issues) run.lines.push_back("[" + issue.code + "] " + issue.message);
        for (ui::JobLine& line : update.lines)
            run.lines.push_back(std::format("{:.1f} s: {}", std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(), line.text));
    };
    while (!job->done()) {
        drain();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    drain();
    return run;
}

std::string messages(std::span<const Diagnostic> diagnostics) {
    std::string out;
    for (const Diagnostic& d : diagnostics) out += " [" + d.code + "] " + d.message;
    return out;
}

// Waits for the game's sound list app_main started reading; project sounds need it.
bool sound_catalog_ready() {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(3);
    while (ui::sound_events()->empty() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    return !ui::sound_events()->empty();
}

struct ProjectSound {
    std::string token;
    double      hz;
    bool        positional_3d, loop;
};

std::vector<Diagnostic> smoke_failure(std::string code, std::string message) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, std::nullopt}};
}

// Imports each tone as its token; returns the Wwise event ids by token, or the failure.
Result<std::unordered_map<std::string, u32>> import_sounds(Shell& s, const fs::path& dir, std::span<const ProjectSound> sounds) {
    std::unordered_map<std::string, u32> events;
    for (const ProjectSound& p : sounds) {
        const fs::path wav = dir / (p.token + ".wav");
        if (!write_tone(wav, p.hz, p.loop ? 3.0 : 1.0)) return smoke_failure("QUEST.SMOKE.TONE", "could not write " + path_utf8(wav));
        const Result<const ui::CustomSound*> imported = s.controller.import_custom_sound(wav, p.token);
        if (!imported.has_value()) return std::vector<Diagnostic>(imported.diagnostics().begin(), imported.diagnostics().end());
        const std::string name = imported.value()->name;
        const Result<bool> set = s.controller.set_custom_sound(name, 0.0f, p.positional_3d, p.positional_3d ? std::optional<f32>(60.0f) : std::optional<f32>(), p.loop);
        if (!set.has_value()) return std::vector<Diagnostic>(set.diagnostics().begin(), set.diagnostics().end());
        const ui::CustomSound* sound = s.session().custom_sounds().find(name);
        if (sound == nullptr) return smoke_failure("QUEST.SMOKE.SOUND", name + " is not in the project's sounds after import");
        events.emplace(p.token, sound->ids.event);
    }
    return events;
}

std::string hex_event(u32 id) { return std::format("0x{:08x}", id); }

// A stock looping sound stock levels place, from a named bank (the ledger row is looked up by the bank's name).
const ui::SoundEvent* stock_ambient_event() {
    for (const ui::SoundEvent& e : ui::sound_events()->events()) {
        const bool named_bank = !e.bank.empty() && !std::ranges::all_of(e.bank, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
        if (e.stock_ambient_tables > 0 && named_bank) return &e;
    }
    return nullptr;
}

// One ec_edit call through the agent's batch engine (starter_ops does the same); prints each refused step by its words.
// Returns the number of steps that failed. `replies`, when given, gets each applied step's reply row by its words, as
// an agent reads added handles and minted events from the reply to name them in its next call.
int run_edit_steps(Shell& s, const std::string& label, std::span<const std::pair<std::string, std::string>> steps, std::string_view key,
                   std::unordered_map<std::string, mcp::Json>* replies = nullptr) {
    std::string ops;
    for (const auto& [say, op] : steps) ops += (ops.empty() ? "" : ",") + op;
    const std::string args = std::format(R"({{"label":"{}","atomic":false,"return":"full","{}":[{}]}})", label, key, ops);
    mcp::MainQueue        queue;
    agent::Bridge         bridge(s.controller, queue);
    const mcp::ToolResult result = agent::run_edit(bridge, args);
    const mcp::Json       reply = mcp::Json::parse(result.json).value_or(mcp::Json::object());
    if (result.is_error) {
        std::printf("FAIL  %s: the batch was refused: %s\n", label.c_str(), result.json.c_str());
        return static_cast<int>(steps.size());
    }
    int failed = 0;
    for (const mcp::Json& row : reply[key == "ops" ? "ops" : "graphs"].items()) {
        const std::size_t i = static_cast<std::size_t>(row["i"].as_number(-1));
        if (row["ok"].as_bool(true)) {
            if (replies != nullptr && i < steps.size()) replies->insert_or_assign(steps[i].first, row);
            continue;
        }
        std::printf("FAIL  %s step \"%s\": %s\n", label.c_str(), i < steps.size() ? steps[i].first.c_str() : "?", row["error"].dump().c_str());
        ++failed;
    }
    return failed;
}

struct RowVerdict {
    bool                     covered{};
    std::vector<std::string> missing;   // tokens with no entry
};

struct SmokeEvidence {
    std::span<const quest::ConversionEntry>          entries;
    std::unordered_map<u64, std::string>             actor_names;      // nodeid -> name or label, the qsm_ actors
    std::unordered_map<u64, std::string>             resource_names;   // the project's own resources by name hash
    std::unordered_map<u64, std::unordered_set<u64>> quest_owners;     // carried Win10 type -> its record owners in the Quest map
    std::unordered_set<std::string>                  present;   // category tokens whose object is in the document
    std::unordered_map<std::string, std::string>     light_names;   // a light token -> the light's shown name
    // Row 4: the level's probe tables the Quest map serves that hold exactly the map's own two probes, as bright as the
    // PC bake. The bake writes the document's set as the level's own CGReflectionProbeResource, so the entry names the
    // level, not the set.
    std::unordered_set<u64>                          own_probe_tables;
    bool                                             ledger_covers{};
    bool                                             quest_bank_has_event{};   // row 10: the bank the headset serves defines it
    std::vector<std::pair<Family, std::string>>      written_resources;   // project resources the ledger writes to the Quest map
};

bool row_code_fits(const SmokeRow& row, const std::string& rule) {
    return (!row.codes[0].empty() && rule == row.codes[0]) || (!row.codes[1].empty() && rule == row.codes[1]);
}

std::string_view name_or_empty(const std::unordered_map<u64, std::string>& names, u64 key) {
    const auto it = key != 0 ? names.find(key) : names.end();
    return it != names.end() ? std::string_view(it->second) : std::string_view();
}

bool entry_names_token(const quest::ConversionEntry& e, std::string_view token, const SmokeEvidence& ev) {
    return e.subject.find(token) != std::string::npos || e.original.find(token) != std::string::npos ||
           name_or_empty(ev.actor_names, e.actor).find(token) != std::string_view::npos ||
           name_or_empty(ev.resource_names, e.name).find(token) != std::string_view::npos;
}

bool written_by_ledger(const SmokeRow& row, std::string_view token, const SmokeEvidence& ev) {
    return row.written_resource && std::ranges::any_of(ev.written_resources, [&](const auto& written) {
               return written.first == row.family && written.second.find(token) != std::string::npos;
           });
}

bool carried_into_quest(const SmokeRow& row, std::string_view token, const SmokeEvidence& ev) {
    for (const auto& [nodeid, name] : ev.actor_names) {
        if (name.find(token) == std::string::npos) continue;
        for (std::string_view type : row.carried) {
            const auto of_type = ev.quest_owners.find(family_win10(type));
            if (of_type != ev.quest_owners.end() && of_type->second.contains(nodeid)) return true;
        }
    }
    return false;
}

// Row 5 under a light cap: the reduction must list the token's light among "the map's own (...)" lights it kept.
bool reduction_keeps_light(const quest::ConversionEntry& e, std::string_view token, const SmokeEvidence& ev) {
    if (e.step != quest::Step::Converted) return true;
    const auto light = ev.light_names.find(std::string(token));
    constexpr std::string_view kOwn = "the map's own (";
    const std::size_t open = e.replacement.find(kOwn);
    if (light == ev.light_names.end() || light->second.empty() || open == std::string::npos) return false;
    std::string_view kept = std::string_view(e.replacement).substr(open + kOwn.size());
    kept = kept.substr(0, kept.find(')'));
    for (std::size_t start = 0; start <= kept.size();) {
        const std::size_t comma = std::min(kept.find(", ", start), kept.size());
        if (kept.substr(start, comma - start) == light->second) return true;
        start = comma + 2;
    }
    return false;
}

RowVerdict judge_row(const SmokeRow& row, const SmokeEvidence& ev) {
    RowVerdict verdict;
    if (row.own_probe_set) {
        verdict.covered = std::ranges::any_of(ev.entries, [&](const quest::ConversionEntry& e) { return row_code_fits(row, e.rule) && ev.own_probe_tables.contains(e.name); });
        if (!verdict.covered) verdict.missing.emplace_back("the map's own probe set");
        return verdict;
    }
    for (std::size_t i = 0; i < row.categories.size() && i < row.tokens.size(); ++i) {
        const std::string_view token = row.tokens[i], category = row.categories[i];
        const bool reported = std::ranges::any_of(ev.entries, [&](const quest::ConversionEntry& e) {
            return row_code_fits(row, e.rule) && e.original.find(category) != std::string::npos &&
                   (row.family != Family::F9 || reduction_keeps_light(e, token, ev));
        });
        if (!reported || !ev.present.contains(std::string(token))) verdict.missing.emplace_back(token);
    }
    for (std::string_view token : row.categories.empty() ? std::span(row.tokens) : std::span<const std::string_view>()) {
        const bool named = std::ranges::any_of(ev.entries, [&](const quest::ConversionEntry& e) { return row_code_fits(row, e.rule) && entry_names_token(e, token, ev); });
        if (!named && !(row.ledger_match && (ev.ledger_covers || ev.quest_bank_has_event)) && !carried_into_quest(row, token, ev) && !written_by_ledger(row, token, ev))
            verdict.missing.emplace_back(token);
    }
    verdict.covered = !row.tokens.empty() && verdict.missing.empty();
    return verdict;
}

// Real names for the project's own resources, from its records: an import's meshes take the model's name, its
// materials the file's material names, and a texture the image its body was imported from.
std::unordered_map<u64, std::string> project_resource_names(Shell& s, std::span<const importers::ImportedTexture> textures) {
    std::unordered_map<u64, std::string> names;
    for (const ui::ImportSource& record : s.controller.import_sources()) {
        for (const u64 mesh : record.meshes) names.emplace(mesh, record.name);
        for (const auto& [material, name] : record.materials) names.emplace(material, name);
    }
    std::unordered_map<u64, std::string> image_of_body;
    for (const importers::ImportedTexture& t : textures) image_of_body.emplace(ui::texture_body_hash(t.body), t.name.substr(0, t.name.find('/')));
    for (const model::Resource& r : s.controller.document().resources) {
        const auto* body = std::get_if<model::TextureBody>(&r.body);
        if (const auto image = body ? image_of_body.find(ui::texture_body_hash(*body)) : image_of_body.end(); image != image_of_body.end())
            names.emplace(static_cast<u64>(r.name), image->second);
    }
    return names;
}

// Row 4: how far the Quest map's cubes are from the PC bake's in the largest mip, as a share of the mean PC brightness.
// Nothing when the cubes are not the stock Quest format or do not open.
constexpr double kMostProbeError = 0.15;

std::optional<double> probe_brightness_error(std::span<const u8> pc_cubes, std::span<const u8> quest_tables, std::span<const u8> quest_cubes) {
    const Result<quest::PcProbeSet> back = quest::pc_probe_set(quest_tables, quest_cubes);
    if (!back.has_value() || pc_cubes.empty() || back.value().sidecar.size() != pc_cubes.size()) return std::nullopt;
    double error = 0, brightness = 0;
    for (std::size_t face = 0; face < pc_cubes.size(); face += codecs::kProbeFaceBytes) {
        const std::vector<u16> want = codecs::decode_bc6h_uf16(pc_cubes.subspan(face, 65536), 256, 256);
        const std::vector<u16> got  = codecs::decode_bc6h_uf16(std::span(back.value().sidecar).subspan(face, 65536), 256, 256);
        for (std::size_t i = 0; i < want.size(); ++i) {
            if (i % 4 == 3) continue;
            const double pc = std::min(codecs::half_to_float(want[i]), quest::kQuestProbeRange);
            error += std::abs(codecs::half_to_float(got[i]) - pc);
            brightness += pc;
        }
    }
    return brightness > 0 ? std::optional(error / brightness) : std::nullopt;
}

// The owners of every record in the Quest map's rows of each carried type, read back from the written file.
std::unordered_map<u64, std::unordered_set<u64>> quest_map_owners(const fs::path& quest_data, const fs::path& map, std::vector<std::string>& problems) {
    std::unordered_map<u64, std::unordered_set<u64>> owners;
    const Result<quest::QuestMapContents>           contents = quest::read_quest_map_file(map);
    const Result<std::unique_ptr<quest::RowSource>> source = quest::open_map_file_source(quest_data, map);
    if (!contents.has_value() || !source.has_value()) {
        problems.push_back("the Quest map does not open" + messages(contents.diagnostics()) + messages(source.diagnostics()));
        return owners;
    }
    const auto keys = quest::written_map_index(contents.value());
    for (const SmokeRow& row : smoke_rows()) {
        for (std::string_view type : row.carried) {
            const u64 win10 = family_win10(type);
            if (owners.contains(win10)) continue;
            std::unordered_set<u64>&  of_type = owners[win10];
            const auto                android = quest::to_android(quest::Win10Key{win10, 0});
            const codecs::CrEmitter* emitter = codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(win10));
            if (!android || emitter == nullptr) continue;   // the lint names it
            for (const auto& key : keys) {
                if (key.first != android->type) continue;
                const Result<std::vector<u8>> bytes = source.value()->read(key.first, key.second);
                const Result<codecs::CrTable> table = bytes.has_value() ? codecs::decode_cr_table(*emitter, bytes.value())
                                                                        : Result<codecs::CrTable>(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
                if (!table.has_value()) {
                    problems.push_back(std::format("the Quest map's {} table {:016x} does not decode{}", type, key.second, messages(table.diagnostics())));
                    continue;
                }
                for (const codecs::ComponentRecord& r : table.value().records) of_type.insert(static_cast<u64>(r.owner));
            }
        }
    }
    return owners;
}

// The export refuses while the level's layers load (LAYERS.LOADING) and before the bake controller has read the
// level's original lighting (BAKE.NO_STOCK); the frame loop drives both.
bool layers_settled(Shell& s, const SelftestArgs& args) {
    const auto stock_read = [&s] {
        if (!s.bake) return s.renderer == nullptr;   // the first frame makes it
        ui::ExportSnapshot snapshot;
        s.bake->fill_snapshot(snapshot);
        return snapshot.stock_fingerprints.has_value() && !s.bake->prewarming();
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    while ((s.session().layer_load_in_flight() || !stock_read()) && std::chrono::steady_clock::now() < deadline)
        if (!args.frame()) return false;
    return !s.session().layer_load_in_flight() && stock_read();
}

// ── --make-quest-smoke-map ──────────────────────────────────────────────────────────────────────

// qsm_glare (intensity 400, baked and live) sits a metre above the bright probe so its capture goes above 1.
constexpr Vec3 kShadedProbe{-6.0f, 1.5f, -12.0f};
constexpr Vec3 kBrightProbe{12.0f, 1.5f, 12.0f};

constexpr const char* kSmokeMap = "qsm";
constexpr u64         kRoundStartEvent = 0xe88e2ed95f05728aull;

int run_quest_smoke_selftest(Shell& s, const SelftestArgs& args) {
    int        failures = 0;
    const auto started = std::chrono::steady_clock::now();
    const auto check = [&failures, started](bool ok, const std::string& what) {
        std::printf("%s  %5.1f s  %s\n", ok ? "PASS" : "FAIL", std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(), what.c_str());
        std::fflush(stdout);
        if (!ok) ++failures;
        return ok;
    };
    const std::vector<std::string> lint = lint_smoke_rows(smoke_rows());
    for (const std::string& line : lint) std::printf("FAIL  lint: %s\n", line.c_str());
    if (!check(lint.empty(), "kSmokeChecks lint: every code is in the rules table and in its row's family, every token unique")) return 1;

    const std::vector<fs::path> positional = args_after(L"--make-quest-smoke-map");
    const std::vector<fs::path> quest_arg = args_after(L"--quest-data");
    if (positional.empty() || quest_arg.empty()) {
        std::printf("usage: --make-quest-smoke-map <out dir> --quest-data <quest> --corpus <pc> --level <stock level> [--smoke-mutant drop-trigger|drop-custom-3d]\n");
        return 2;
    }
    const fs::path         out_dir = fs::absolute(positional[0]);
    const fs::path         quest_data = fs::absolute(quest_arg[0]);
    const std::string_view mutant = args.mutant("smoke");
    const bool             drop_trigger = mutant == "drop-trigger", drop_custom_3d = mutant == "drop-custom-3d";
    if (mutant == "quest-lights-ignore-own") perf::set_mutants(mutant);   // row 5's must-fail: the light cap cuts qsm_light
    if (!mutant.empty()) std::printf("smoke mutant: %.*s\n", static_cast<int>(mutant.size()), mutant.data());
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    if (!check(write_textures(out_dir) && write_model(out_dir), "the model, its material and its three textures are written")) return 1;

    ProjectPrompts&      prompts = project_prompts();
    const ProjectPrompts kept = prompts;
    prompts.ask_unsaved = [](const std::string&) { return UnsavedChoice::DontSave; };
    // The edit ops read the Content panel through the services agent_server.cpp installs when the agent server
    // starts; a self-test has no server, so it wires the ones the batch uses the same way.
    const agent::ContentServices kept_services = agent::content_services();
    agent::ContentServices       services = kept_services;
    services.starters = [] { return graph_starter_library(); };
    services.graphs   = [&s] { return static_cast<const script::GraphStore*>(s.session().graphs().get()); };
    services.kinds    = [&s]() -> std::optional<std::vector<agent::KindRow>> {
        refresh_stock_census(s);
        if (stock_census_state() != CensusState::Ready) return std::nullopt;
        std::vector<agent::KindRow> rows;
        for (const ObjectKind& kind : object_kinds()) {
            agent::KindRow& row = rows.emplace_back(agent::KindRow{kind.name, kind.description, {}});
            for (const ComponentNeed& need : kind.required) row.required.push_back(need.name);
        }
        return rows;
    };
    services.props = [&s] {
        agent::PropPalette palette;
        if (!content_index_ready(s)) return palette;
        palette.why   = content_index_problem();
        palette.state = palette.why.empty() ? agent::PropPalette::State::Ready : agent::PropPalette::State::Failed;
        if (palette.why.empty()) palette.entries = &content_entries();
        return palette;
    };
    services.quest_data  = [&s] { return s.settings.quest_packages; };
    services.corpus_root = [&s] { return s.settings.corpus; };
    agent::set_content_services(services);
    // The kind source (the decal) creates from the census through the template services, also installed by the server.
    const agent::TemplateServices kept_templates = agent::template_services();
    agent::TemplateServices       templates;
    templates.find_kind = [&s](std::string_view name) -> std::optional<CsNameHash> {
        refresh_stock_census(s);
        const ObjectKind* kind = kind_named(name);
        return kind ? std::optional<CsNameHash>(kind->system) : std::nullopt;
    };
    templates.create           = [&s](CsNameHash kind, const Trs& at) { return create_from_loaded_template(s, kind, at); };
    templates.missing_required = [&s](const model::Actor& actor, CsNameHash kind) {
        refresh_stock_census(s);
        return missing_required(actor, kind);
    };
    templates.kind_refusals = [&s](const model::Actor& actor, CsNameHash kind) {
        refresh_stock_census(s);
        return kind_refusals(actor, kind);
    };
    templates.requirements = [&s](const model::Actor& actor) {
        refresh_stock_census(s);
        return requirements_text(actor);
    };
    agent::set_template_services(std::move(templates));
    const auto finish = [&] {
        agent::set_content_services(kept_services);
        agent::set_template_services(kept_templates);
        prompts = kept;
        s.controller.close();
        std::printf("quest smoke map: %d failure(s)\n", failures);
        return failures == 0 ? 0 : 1;
    };

    if (!check(new_from_template(s, args.level, kSmokeMap).ok() && s.session().is_open(), "a new map from " + args.level)) return finish();
    const fs::path project = out_dir / (std::string(kSmokeMap) + ".emk2");
    if (const Status saved = s.controller.save_project(project); !check(saved.ok(), "saved as " + path_utf8(project) + messages(saved.diagnostics())))
        return finish();

    importers::ModelImportOptions model_options;
    model_options.file = out_dir / "qsm_prop.gltf";
    model_options.up = importers::UpAxis::Y;
    const Result<importers::ImportedModel> model = importers::import_model(model_options);
    if (!check(model.has_value(), "qsm_prop.gltf imports" + messages(model.diagnostics()))) return finish();
    {
        const importers::ImportedModel& m = model.value();
        ui::Transform where;
        where.pos = {-6.0f, -m.drop_bounds.lo.y, 6.0f};
        const Status placed = s.controller.place_imported_model(
            "qsm_prop", m.parts, m.part_bounds, where, {m.textures, m.materials, m.part_submesh_materials},
            ui::ImportOrigin{model_options.file, model_options.scale, model_options.up, ui::stamp_source(model_options.file).value_or(ui::SourceStamp{})},
            m.lights, false, codecs::CollisionShape::Simplified);
        if (!check(placed.ok(), "qsm_prop is placed with material qsm_mat" + messages(placed.diagnostics()))) return finish();
    }
    {
        const Result<bakes::ProbeSet> shaded = bakes::with_probe_at(bakes::ProbeSet{}, kShadedProbe);
        const Result<bakes::ProbeSet> both = shaded.has_value() ? bakes::with_probe_at(shaded.value(), kBrightProbe) : shaded;
        const Status set = both.has_value() ? s.controller.set_reflection_probes(both.value(), "Quest smoke probes")
                                            : Status(std::vector<Diagnostic>(both.diagnostics().begin(), both.diagnostics().end()));
        if (!check(set.ok(), "the map's own probe set: one probe in shade, one beside qsm_glare" + messages(set.diagnostics()))) return finish();
    }

    if (!check(sound_catalog_ready(), "the game's sound list is read" + (ui::sound_events()->empty() ? ": " + ui::sound_events_unavailable() : std::string())))
        return finish();
    std::vector<ProjectSound> sounds{{"qsm_loop2d", 660.0, false, true}, {"qsm_loop3d", 440.0, true, true},
                                     {"qsm_start", 880.0, false, false}, {"qsm_chime", 1320.0, false, false}};
    if (drop_custom_3d) std::erase_if(sounds, [](const ProjectSound& p) { return p.token == "qsm_loop3d"; });
    const Result<std::unordered_map<std::string, u32>> events = import_sounds(s, out_dir, sounds);
    if (!check(events.has_value(), std::format("{} project sounds imported", sounds.size()) + messages(events.diagnostics()))) return finish();
    const ui::SoundEvent* ambient = stock_ambient_event();
    if (!check(ambient != nullptr, "a stock ambient sound from a named bank")) return finish();
    std::printf("  stock ambient: %s (bank %s)\n", ambient->label.c_str(), ambient->bank.c_str());

    // The fx and the decal are made, not found: the template level need not hold either. The effect is the one
    // stock levels place most; the decal is the stock census's kind that carries a decal component.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(3);
    std::shared_ptr<const importers::EffectCatalog> effects = ui::effect_catalog();
    for (; (effects == nullptr || effects->all().empty()) && std::chrono::steady_clock::now() < deadline; effects = ui::effect_catalog()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    if (!check(effects != nullptr && !effects->all().empty(), "the game's particle effects are read" + (effects == nullptr ? ": " + ui::effect_catalog_unavailable() : std::string())))
        return finish();
    const importers::StockEffect& fx_effect = effects->all().front();
    std::printf("  particle effect: %s\n", fx_effect.label.c_str());
    while (refresh_stock_census(s), stock_census_state() != CensusState::Ready && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    const auto mentions_decal = [](std::string_view text) {
        std::string lower(text);
        std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower.find("decal") != std::string::npos;
    };
    const ObjectKind* decal_kind = nullptr;
    for (const ObjectKind& kind : stock_census_state() == CensusState::Ready ? object_kinds() : std::span<const ObjectKind>()) {
        if (mentions_decal(kind.name) || std::ranges::any_of(kind.required, [&](const ComponentNeed& n) { return mentions_decal(n.name); })) {
            decal_kind = &kind;
            break;
        }
    }
    if (!check(decal_kind != nullptr, "the stock census has a decal kind" +
                                          std::string(stock_census_state() == CensusState::Ready ? "" : " (the census was not read in 3 minutes)")))
        return finish();
    std::printf("  decal kind: %s\n", decal_kind->name.c_str());

    // Each step: its words, then the ec_edit op. Every object but a light is renamed to its token, which the gate
    // matches; light names are fixed, so a light is known by being added.
    std::vector<std::pair<std::string, std::string>> steps;
    const auto object = [&steps](const std::string& token, const std::string& from, std::array<int, 3> at, bool rename = true) {
        steps.emplace_back(token, std::format(R"({{"op":"create","from":{},"at":[{},{},{}],"as":"${}"}})", from, at[0], at[1], at[2], token));
        if (rename) steps.emplace_back(token + " name", std::format(R"({{"op":"find.rename","ids":["${}"],"name":"{}"}})", token, token));
    };
    const std::size_t lights_before = s.controller.document().lights.size();
    object("qsm_light", R"({"light":{"kind":"point","use":"live","intensity":2}})", {0, 4, 6}, false);
    object("qsm_glare", R"({"light":{"kind":"point","use":"both","intensity":400}})",
           {static_cast<int>(kBrightProbe.x), static_cast<int>(kBrightProbe.y) + 1, static_cast<int>(kBrightProbe.z)}, false);
    if (!drop_trigger) object("qsm_trigger", R"({"trigger":{"enter":"qsm_trigger_enter"}})", {6, 0, 6});
    object("qsm_landzone", R"({"land_zone":{"zone":"arena"}})", {12, 0, 6});
    // Placed objects are named on the map being made (keys::map_scoped), so the import's object is "<map>/qsm_prop".
    object("qsm_door", std::format(R"({{"copy_of":{{"where":{{"name":"{}/qsm_prop"}},"max":1}}}})", kSmokeMap), {0, 0, 12});
    object("qsm_amb", std::format(R"({{"ambient_sound":{{"event":"{}"}}}})", hex_event(ambient->id)), {-12, 2, 0});
    object("qsm_loop2d", std::format(R"({{"ambient_sound":{{"event":"{}"}}}})", hex_event(events.value().at("qsm_loop2d"))), {-6, 2, 0});
    if (!drop_custom_3d) object("qsm_loop3d", std::format(R"({{"ambient_sound":{{"event":"{}"}}}})", hex_event(events.value().at("qsm_loop3d"))), {6, 2, 0});
    object("qsm_fx", std::format(R"({{"particle_effect":{{"effect":"0x{:016x}"}}}})", fx_effect.name), {-6, 1, -6});
    object("qsm_decal", std::format(R"({{"kind":"{}"}})", decal_kind->name), {6, 0, -6});
    // A user's moving platform: an object given the networked platform component through Add Component.
    object("qsm_platform", std::format(R"({{"copy_of":{{"where":{{"name":"{}/qsm_prop"}},"max":1}}}})", kSmokeMap), {-12, 0, -6});
    steps.emplace_back("qsm_platform component", R"({"op":"add_component","id":"$qsm_platform","system":"CR15PlatformCR"})");
    steps.emplace_back("qsm_mode rules", R"({"op":"mode.template","key":"first_to_n","family":"arena"})");
    steps.emplace_back("qsm_mode name", R"({"op":"mode.basics","name":"qsm_mode"})");
    steps.emplace_back("qsm_mode graph", R"({"op":"mode.build"})");
    // The door starter relays its moves through one event pair per door, minted here as doors.md's recipe does.
    steps.emplace_back("qsm_door open event", R"({"op":"event.mint","name":"qsm_door_open"})");
    steps.emplace_back("qsm_door close event", R"({"op":"event.mint","name":"qsm_door_close"})");
    steps.emplace_back("Quest targets and headset pack", R"({"op":"quest.targets.set","targets":["pc","quest"],"headset_test_pack":true,"headset_level":null})");
    // The decal's template is read from its example stock level here, so the create step does not meet it loading.
    Status template_read;
    if (template_for(s, decal_kind->system, template_read) == nullptr) std::printf("  decal template:%s\n", messages(template_read.diagnostics()).c_str());
    std::unordered_map<std::string, mcp::Json> replies;
    int failed_steps = run_edit_steps(s, "Quest smoke map", steps, "ops", &replies);
    // A starter's object parameter takes an object handle, not a batch $ref (a ref lives only inside its own call), and
    // its relays take the minted events' hashes: the door script names what the earlier replies returned, as an agent's
    // next call would.
    const auto replied = [&replies](const std::string& step, auto&& pick) {
        const auto it = replies.find(step);
        return it != replies.end() ? pick(it->second) : std::string();
    };
    const std::string door_handle = replied("qsm_door", [](const mcp::Json& r) { return r["added"].size() > 0 ? r["added"].items().front().as_string() : std::string(); });
    const std::string open_relay  = replied("qsm_door open event", [](const mcp::Json& r) { return r["value"]["event"].as_string(); });
    const std::string close_relay = replied("qsm_door close event", [](const mcp::Json& r) { return r["value"]["event"].as_string(); });
    // Opens on round start, closes on round restart (the shipped events doors.md names).
    const std::pair<std::string, std::string> door_steps[] = {
        {"qsm_door script",
         std::format(R"({{"op":"graph.from_starter","graph":"qsm_door_open","starter":"door","params":{{"object":"{}","open_on":"0x8fea3716c99b8122",)"
                     R"("close_on":"0x6f884020dc2e8d0c","open_relay":"{}","close_relay":"{}","x":0,"y":0,"z":12,"open_x":0,"open_y":8,"open_z":0,"duration":2,"ease":1}}}})",
                     door_handle, open_relay, close_relay)},
        {"qsm_door script on the level", R"({"op":"graph.attach","graph":"qsm_door_open","actor":"level_host"})"}};
    if (check(!door_handle.empty() && !open_relay.empty() && !close_relay.empty(), "the door copy's and event mints' replies name the object and both relays"))
        failed_steps += run_edit_steps(s, "Quest smoke door", door_steps, "ops");
    else failed_steps += static_cast<int>(std::size(door_steps));
    const std::size_t step_count = steps.size() + std::size(door_steps);
    check(failed_steps == 0, std::format("the smoke map's {} edit steps applied ({} refused)", step_count, failed_steps));
    const bool lights_added = s.controller.document().lights.size() >= lights_before + 2;

    // qsm_script: round start -> DebugPrint "qsm start" -> qsm_start; trigger enter -> DebugPrint "qsm trigger" -> qsm_chime.
    const std::string script = std::format(
        R"({{"graph":"qsm_script","create":true,"attach":"level_host","ops":[)"
        R"({{"op":"add_node","type":"OnEvent","lit":{{"event":"0x{:016x}"}},"as":"$on_start"}},)"
        R"({{"op":"add_node","type":"DebugPrintNode","lit":{{"message":"qsm start"}},"as":"$print_start"}},)"
        R"({{"op":"add_node","type":"PlaySoundNode","lit":{{"event":"{}"}},"as":"$play_start"}},)"
        R"({{"op":"add_node","type":"OnEvent","lit":{{"event":"qsm_trigger_enter"}},"as":"$on_trigger"}},)"
        R"({{"op":"add_node","type":"DebugPrintNode","lit":{{"message":"qsm trigger"}},"as":"$print_trigger"}},)"
        R"({{"op":"add_node","type":"PlaySoundNode","lit":{{"event":"{}"}},"as":"$play_chime"}},)"
        R"({{"op":"connect_exec","from":"$on_start","exit":0,"to":"$print_start"}},{{"op":"connect_exec","from":"$print_start","exit":0,"to":"$play_start"}},)"
        R"({{"op":"connect_exec","from":"$on_trigger","exit":0,"to":"$print_trigger"}},{{"op":"connect_exec","from":"$print_trigger","exit":0,"to":"$play_chime"}}]}})",
        kRoundStartEvent, hex_event(events.value().at("qsm_start")), hex_event(events.value().at("qsm_chime")));
    const std::pair<std::string, std::string> script_step{"qsm_script", script};
    const bool script_built = check(run_edit_steps(s, "Quest smoke script", std::span(&script_step, 1), "graphs") == 0, "qsm_script is built and attached to the level");

    if (const Status saved = s.controller.save_project(project); !check(saved.ok(), "the smoke map is saved" + messages(saved.diagnostics())))
        return finish();

    if (!check(layers_settled(s, args), "the level's layers and original lighting are read")) return finish();
    const QuestRun run = export_for_quest(s, kSmokeMap, out_dir, quest_data);
    for (const std::string& line : run.lines) std::printf("  export: %s\n", line.c_str());
    std::printf("  quest target: status %d, %u converted, %u dropped\n", static_cast<int>(run.quest.status), run.quest.converted, run.quest.dropped);
    if (!check(run.quest.status == ui::TargetStatus::Written && run.report != nullptr, "the Quest export is written with its report")) return finish();
    const fs::path export_dir = run.quest.path.parent_path();
    const fs::path pack_file = export_dir / quest::content_pack_file_name(kSmokeMap);
    check(fs::exists(pack_file), "the headset test pack is written: " + path_utf8(pack_file));

    SmokeEvidence ev;
    ev.entries = run.report->entries();
    for (const model::Actor& a : s.controller.document().actors) {
        if (a.name.find("qsm_") != std::string::npos) ev.actor_names.emplace(static_cast<u64>(a.nodeid), a.name);
    }
    for (const auto& [nodeid, label] : s.controller.editor_labels()) {
        if (label.find("qsm_") != std::string::npos) ev.actor_names.insert_or_assign(nodeid, label);
    }
    if (lights_added) {
        ev.present.insert("qsm_light");
        ev.light_names.emplace("qsm_light", s.controller.document().lights[lights_before].name);   // the first light added
    }
    if (script_built) ev.present.insert("qsm_script");
    if (failed_steps == 0) ev.present.insert("qsm_mode");
    for (const auto& [nodeid, name] : ev.actor_names) {
        for (std::string_view token : {"qsm_fx", "qsm_decal"}) {
            if (name.find(token) != std::string::npos) ev.present.insert(std::string(token));
        }
    }
    // Row 18's object counts only while it carries the networked platform component.
    const codecs::CrEmitter* platform = codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(rad_hash("CR15PlatformCRWin10")));
    for (const model::Actor& a : s.controller.document().actors) {
        const std::string_view name = name_or_empty(ev.actor_names, static_cast<u64>(a.nodeid));
        if (platform != nullptr && name.find("qsm_platform") != std::string_view::npos &&
            std::ranges::any_of(a.components, [&](const auto& c) { return c.system == platform->system; }))
            ev.present.insert("qsm_platform");
    }
    ev.resource_names = project_resource_names(s, model.value().textures);
    const Result<std::unique_ptr<quest::RowSource>> served = quest::open_map_file_source(quest_data, run.quest.path);
    if (!served.has_value()) std::printf("  quest map: does not open as the headset serves it%s\n", messages(served.diagnostics()).c_str());
    Result<dist::MapRows> pc_file = dist::read_map_rows(run.pc.path);
    if (!pc_file.has_value()) std::printf("  PC file: does not read back%s\n", messages(pc_file.diagnostics()).c_str());
    const dist::MapRows pc_rows = pc_file.has_value() ? std::move(pc_file.value()) : dist::MapRows{};
    const auto same_spot = [](Vec3 a, Vec3 b) { return std::abs(a.x - b.x) + std::abs(a.y - b.y) + std::abs(a.z - b.z) < 0.01f; };
    const auto map_probes = [&](const bakes::ProbeSet& set) {
        const auto holds = [&](Vec3 spot) { return std::ranges::any_of(set.probes, [&](const bakes::ProbeSpec& p) { return same_spot(p.position, spot); }); };
        return set.probes.size() == 2 && holds(kShadedProbe) && holds(kBrightProbe);
    };
    const auto pc_tables_row = pc_rows.find({static_cast<u64>(rad_hash("CGReflectionProbeResourceWin10")), static_cast<u64>(rad_hash(kSmokeMap))});
    if (check(pc_tables_row != pc_rows.end(), "the PC file has the map's probe tables")) {
        const Result<codecs::ReflectionProbeResource> tables = codecs::decode_probe_resource(pc_tables_row->second);
        const bakes::ProbeSet set = tables.has_value() ? bakes::stock_probe_set(tables.value()) : bakes::ProbeSet{};
        check(map_probes(set), std::format("the PC file holds the map's own two probes ({} in it)", set.probes.size()));
    }
    for (const quest::ConversionEntry& e : served.has_value() ? ev.entries : std::span<const quest::ConversionEntry>()) {
        const bool probe_entry = e.rule == "QS.F8.PROBE_TRANSCODED" || e.rule == "QS.F8.PROBE_CLIPPED";
        const auto android = probe_entry ? quest::to_android(quest::Win10Key{e.type, e.name}) : std::nullopt;
        if (!android) continue;
        // The report names the level's own tables by their PC name; the Quest map holds them under the name the headset loads.
        const bool own_tables = e.name == static_cast<u64>(rad_hash(kSmokeMap));
        const u64 served_name = own_tables ? quest::quest_load_hash(e.name, quest::QuestApk::Standard) : e.name;
        const Result<std::vector<u8>> bytes = served.value()->read(android->type, served_name);
        const Result<codecs::ReflectionProbeResource> tables = bytes.has_value() ? codecs::decode_probe_resource(bytes.value())
                                                                                 : Result<codecs::ReflectionProbeResource>(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
        const bakes::ProbeSet set = tables.has_value() ? bakes::stock_probe_set(tables.value()) : bakes::ProbeSet{};
        const bool own = map_probes(set);
        std::printf("  probe tables %016llx in the Quest map: %zu probes%s\n", static_cast<unsigned long long>(e.name), set.probes.size(),
                    own ? ", the map's shaded and bright probes" : tables.has_value() ? ", not the map's two" : messages(tables.diagnostics()).c_str());
        if (!own) continue;
        const quest::Win10Key         pc_key{0x5004F0B9F6645271ull, e.name};
        const Result<std::vector<u8>> cubes = served.value()->read(quest::to_android(pc_key)->type, served_name);
        // The export's own bake is not bound in the editor, so the PC side comes from the PC file.
        const auto                pc_row = pc_rows.find({pc_key.type, pc_key.name});
        const std::span<const u8> pc_cubes = pc_row != pc_rows.end() ? std::span<const u8>(pc_row->second) : std::span<const u8>();
        const std::optional<double> error = cubes.has_value() ? probe_brightness_error(pc_cubes, bytes.value(), cubes.value()) : std::nullopt;
        if (error) std::printf("  probe cubes: ASTC 8x8, %zu bytes, brightness %.1f %% from the PC bake (at most %.0f)\n", cubes.value().size(), *error * 100, kMostProbeError * 100);
        else std::printf("  probe cubes: not readable as Quest cubes of the PC bake's size (%zu PC bytes)\n", pc_cubes.size());
        if (error && *error <= kMostProbeError) ev.own_probe_tables.insert(e.name);
    }
    std::vector<std::string> map_problems;
    ev.quest_owners = quest_map_owners(quest_data, run.quest.path, map_problems);
    for (const std::string& line : map_problems) std::printf("  quest map: %s\n", line.c_str());
    std::ifstream                 ledger_in(export_dir / "quest_ledger.tsv", std::ios::binary);
    const std::string             ledger_text{std::istreambuf_iterator<char>(ledger_in), std::istreambuf_iterator<char>()};
    const Result<std::vector<quest::LedgerRow>> ledger = quest::parse_ledger_tsv(ledger_text);
    const u64  ambient_bank = static_cast<u64>(rad_hash(ambient->bank));
    ev.ledger_covers = ledger.has_value() && std::ranges::any_of(ledger.value(), [&](const quest::LedgerRow& r) { return r.name == ambient_bank; });
    std::printf("  ledger: %s bank %s row\n", ev.ledger_covers ? "has the" : "has no", ambient->bank.c_str());
    // A stock bank the Quest game already ships needs no ledger row: the event plays if that bank defines it.
    if (served.has_value()) {
        if (const Result<std::vector<u8>> bank = served.value()->read(static_cast<u64>(rad_hash("CWWiseSoundBankResourceAndroid")), ambient_bank); bank.has_value())
            ev.quest_bank_has_event = std::ranges::binary_search(quest::wwise_bank_events(bank.value()), ambient->id);
    }
    std::printf("  quest bank: %s %s event %s\n", ambient->bank.c_str(), ev.quest_bank_has_event ? "defines" : "is not served or lacks", hex_event(ambient->id).c_str());
    for (const quest::LedgerRow& r : ledger.has_value() ? std::span(ledger.value()) : std::span<const quest::LedgerRow>()) {
        const std::string_view name = name_or_empty(ev.resource_names, r.name);
        if (!name.empty() && r.outcome != quest::LedgerOutcome::Dropped && !r.outputs.empty()) ev.written_resources.emplace_back(r.family, name);
    }

    int         required_covered = 0, required_total = 0;
    const std::string load_name = quest::quest_load_name(kSmokeMap, quest::QuestApk::Standard);
    std::string checklist = "# Quest smoke checklist\n\nQuest map: " + path_utf8(run.quest.path) + "\nHeadset pack: " + path_utf8(pack_file) +
                            "\nReport: " + path_utf8(export_dir / "quest_report.md") + "\nPC level (for comparison): " +
                            path_utf8(out_dir / (std::string(kSmokeMap) + ".kfclvl")) + "\n\n## Put it on the headset\n\n"
                            "1. Check the pack: `quest_export_verify \"" + path_utf8(pack_file) + "\" --quest-data <your Quest data folder> --pc-source \"" +
                            path_utf8(out_dir / (std::string(kSmokeMap) + ".kfclvl")) + "\"`. It must end with no FAIL line.\n"
                            "2. Connect the headset over USB (developer mode on, `adb devices` lists it).\n"
                            "3. In EchoConstruct open the Quest headset window and install the pack from there.\n"
                            "4. The pack adds the level under its own name, " + load_name + " (no stock level is replaced). Start it on the headset"
                            " the way you load any custom level on it. If you have no way to pick a custom level, try it in place of a stock arena:"
                            " pick the arena under Load on headset as, and install from there.\n"
                            "5. Before you start the level, run `adb logcat > qsm_logcat.txt` on the PC and leave it running.\n"
                            "6. Walk the list below. Afterwards, take the map off in the Quest headset window.\n\n"
                            "## What to look and listen for\n\nOne line per check. Tick it on the headset, or write what you saw after it.\n\n";
    for (const SmokeRow& listed : smoke_rows()) {
        SmokeRow row = listed;
        std::string codes(row.codes[0]);
        if (!row.codes[1].empty()) codes += " or " + std::string(row.codes[1]);
        if (row.ledger_match) codes = "quest_ledger.tsv bank row, or the event in the Quest game's own copy of its bank, else " + codes;
        if (row.own_probe_set) codes += " for the level's probe tables, which hold the map's two probes in the Quest map";
        if (row.written_resource) codes += ", or a quest_ledger.tsv row writing it to the Quest map";
        for (std::string_view type : row.carried) codes += (codes.empty() ? "carried: a " : " or a ") + std::string(type) + " record in the Quest map";
        std::string tokens;
        for (std::string_view t : row.tokens) tokens += (tokens.empty() ? "" : ", ") + std::string(t);
        if (row.own_probe_set) tokens = "the map's own probe set";
        for (std::string_view c : row.categories) codes += std::format(" naming {}", c);
        checklist += std::format("- [ ] {}. {}{} - {} - evidence: {} ({})\n", row.number, row.item, row.optional ? " (optional)" : "", row.headset,
                                 codes.empty() ? "none" : codes, tokens.empty() ? "no token" : tokens);
        if (row.optional) {
            const char* why = row.number == 15 ? "the smoke map is an arena level; a combat template is a second map"
                              : row.number == 16 ? "no family project was asked for"
                                                 : "no CDN channel given";
            std::printf("SKIP  row %d (%.*s): not built: %s\n", row.number, static_cast<int>(row.item.size()), row.item.data(), why);
            continue;
        }
        ++required_total;
        const RowVerdict verdict = judge_row(row, ev);
        if (verdict.covered) ++required_covered;
        std::string missing;
        for (const std::string& t : verdict.missing) missing += (missing.empty() ? "" : ", ") + t;
        check(verdict.covered, std::format("row {} ({}): {}", row.number, row.item, verdict.covered ? "covered" : "no " + codes + " for " + missing));
        if (verdict.covered) continue;
        int shown = 0;
        for (const quest::ConversionEntry& e : ev.entries) {
            if (!row_code_fits(row, e.rule) || ++shown > 6) continue;
            const std::string_view name = name_or_empty(ev.resource_names, e.name);
            std::printf("  row %d has: [%s] %s (name %s)\n", row.number, e.rule.c_str(), e.subject.c_str(),
                        name.empty() ? "not a project resource" : std::string(name).c_str());
        }
        if (shown == 0 && !row.codes[0].empty()) std::printf("  row %d: the report has no %s entry\n", row.number, codes.c_str());
    }
    checklist += "\nRules to check on the headset:\n\n"
                 "- [ ] Combat on nevr (Q9b): F3 combat types are carried as derived Android types, unverified (QS.F3.COMBAT_CARRY), and"
                 " the stock runtime leaves the 10 with no Quest type out (QS.F3.NEEDS_NEVR). With Quest runtime nevr, export a combat"
                 " map (row 15) and check on the headset: weapons fire, hits register, the kill ticker counts.\n";
    checklist += "\nQS.F4.PORT_UNWITNESSED lines (row 14: check each port works on the headset):\n\n";
    bool any_unwitnessed = false;
    for (const quest::ConversionEntry& e : ev.entries) {
        if (e.rule != "QS.F4.PORT_UNWITNESSED") continue;
        checklist += "- [ ] " + quest::render_entry(e) + "\n";
        any_unwitnessed = true;
    }
    if (!any_unwitnessed) checklist += "None in this report.\n";
    checklist += "\nSend back: " + path_utf8(export_dir / "quest_report.json") + ", " + path_utf8(export_dir / "quest_ledger.tsv") +
                 ", the adb logcat excerpt around \"qsm start\" and \"qsm trigger\" (with its tag), and your notes per line.\n";
    const fs::path checklist_path = out_dir / "quest_smoke_checklist.md";
    std::ofstream(checklist_path, std::ios::binary) << checklist;
    std::printf("%d/%d required, 0/3 optional rows covered\n", required_covered, required_total);
    check(fs::exists(checklist_path), "the checklist is written: " + path_utf8(checklist_path));
    return finish();
}

// ── --selftest-custom-sound-quest ───────────────────────────────────────────────────────────────

constexpr const char* kSoundMap = "qsnd";

u64 read_le64(std::span<const u8> bytes) {
    u64 v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | bytes[static_cast<std::size_t>(i)];
    return v;
}

int run_custom_sound_quest_selftest(Shell& s, const SelftestArgs& args) {
    int        failures = 0;
    const auto check = [&failures](bool ok, const std::string& what) {
        std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
        std::fflush(stdout);
        if (!ok) ++failures;
        return ok;
    };
    const std::vector<fs::path> positional = args_after(L"--selftest-custom-sound-quest");
    const std::vector<fs::path> quest_arg = args_after(L"--quest-data");
    if (positional.empty() || quest_arg.empty()) {
        std::printf("usage: --selftest-custom-sound-quest <out dir> --quest-data <quest> --corpus <pc> --level <stock level>\n");
        return 2;
    }
    const fs::path out_dir = fs::absolute(positional[0]);
    const fs::path quest_data = fs::absolute(quest_arg[0]);
    std::error_code ec;
    fs::create_directories(out_dir, ec);

    ProjectPrompts&      prompts = project_prompts();
    const ProjectPrompts kept = prompts;
    prompts.ask_unsaved = [](const std::string&) { return UnsavedChoice::DontSave; };
    // --sound-quest-mutant d10-erase: the export job's planted arm that keeps the project bank from Quest.
    if (const std::string_view mutant = args.mutant("sound-quest"); !mutant.empty()) perf::set_mutants(mutant);
    const auto finish = [&] {
        perf::set_mutants("");
        prompts = kept;
        s.controller.close();
        std::printf("custom sound Quest selftest: %d failure(s)\n", failures);
        return failures == 0 ? 0 : 1;
    };
    if (!check(new_from_template(s, args.level, kSoundMap).ok() && s.session().is_open(), "a new map from " + args.level)) return finish();
    const fs::path project = out_dir / (std::string(kSoundMap) + ".emk2");
    if (const Status saved = s.controller.save_project(project); !check(saved.ok(), "saved as " + path_utf8(project) + messages(saved.diagnostics())))
        return finish();
    if (!check(sound_catalog_ready(), "the game's sound list is read")) return finish();

    const ProjectSound sounds[] = {{"qsnd_tone_2d", 880.0, false, true}, {"qsnd_tone_3d", 440.0, true, true}};
    const Result<std::unordered_map<std::string, u32>> events = import_sounds(s, out_dir, sounds);
    if (!check(events.has_value(), "two project sounds imported" + messages(events.diagnostics()))) return finish();
    for (const ProjectSound& p : sounds) {
        const Status placed = s.controller.add_ambient_sound(events.value().at(p.token), Trs{});
        if (!check(placed.ok(), p.token + " plays from an ambient sound" + messages(placed.diagnostics()))) return finish();
    }
    if (const Status saved = s.controller.save_project(project); !check(saved.ok(), "saved with its sounds" + messages(saved.diagnostics())))
        return finish();

    if (!check(layers_settled(s, args), "the level's layers and original lighting are read")) return finish();
    const QuestRun run = export_for_quest(s, kSoundMap, out_dir, quest_data);
    for (const std::string& line : run.lines) std::printf("  export: %s\n", line.c_str());
    if (!check(run.quest.status == ui::TargetStatus::Written && run.report != nullptr, "the Quest export is written with its report")) return finish();
    std::printf("  project sounds: %zu in bank %016llx\n", s.session().custom_sounds().sounds.size(),
                static_cast<unsigned long long>(s.session().custom_sounds().bank_name));
    for (const quest::ConversionEntry& e : run.report->entries()) {
        if (e.rule.starts_with("QS.AUDIO.")) std::printf("  audio entry: [%s] %s: %s (name %016llx)\n", e.rule.c_str(), e.subject.c_str(), e.original.c_str(), static_cast<unsigned long long>(e.name));
    }

    for (const ProjectSound& p : sounds) {
        const auto named = std::ranges::count_if(run.report->entries(), [&](const quest::ConversionEntry& e) {
            return e.rule == "QS.AUDIO.PROJECT_SOUND" && e.subject.find(p.token) != std::string::npos;
        });
        check(named == 1, std::format("one QS.AUDIO.PROJECT_SOUND entry names {} ({} found)", p.token, named));
    }

    const u64 bank_name = s.session().custom_sounds().bank_name;
    Result<std::unique_ptr<quest::RowSource>> source = quest::open_map_file_source(quest_data, run.quest.path);
    if (!check(source.has_value(), "the Quest map opens as a row source" + messages(source.diagnostics()))) return finish();
    const u64 android_bank = static_cast<u64>(rad_hash("CWWiseSoundBankResourceAndroid"));
    const u64 win10_bank = static_cast<u64>(rad_hash("CWWiseSoundBankResourceWin10"));
    const Result<std::vector<u8>> record = source.value()->read(android_bank, bank_name);
    if (!check(record.has_value(), std::format("the project bank {:016x} is a CWWiseSoundBankResourceAndroid row", bank_name))) return finish();
    const std::span<const u8> bytes = record.value();
    const bool head_zero = bytes.size() >= 256 && std::all_of(bytes.begin() + 8, bytes.begin() + 256, [](u8 b) { return b == 0; });
    const u64  bank_bytes = bytes.size() >= 8 ? read_le64(bytes) : 0;
    const bool bkhd = bytes.size() >= 260 && std::memcmp(bytes.data() + 256, "BKHD", 4) == 0;
    check(head_zero && bkhd && bank_bytes + 256 + 8 == bytes.size(),
          std::format("the row is the Android wrapper: length {} + 248 zero bytes, the bank at +256, the 8-byte trailer ({} bytes)", bank_bytes, bytes.size()));
    check(codecs::wwise::bank_in_any_resource(bytes).size() == bank_bytes, "bank_in_any_resource reads the same bank back");
    check(!source.value()->has(win10_bank, bank_name), "the Quest map holds no Win10 copy of the project bank");
    return finish();
}

int run_export_stock_level(Shell& s, const SelftestArgs& args) {
    const std::vector<fs::path> positional = args_after(L"--export-stock-level");
    const std::vector<fs::path> quest_arg = args_after(L"--quest-data");
    if (positional.empty() || quest_arg.empty()) {
        std::printf("usage: --export-stock-level <out dir> --quest-data <quest> --corpus <pc> --level <stock level>\n");
        return 2;
    }
    constexpr const char* kName = "stock_copy";
    const fs::path        out_dir = fs::absolute(positional[0]);
    std::error_code       ec;
    fs::create_directories(out_dir, ec);
    ProjectPrompts&      prompts = project_prompts();
    const ProjectPrompts kept = prompts;
    prompts.ask_unsaved = [](const std::string&) { return UnsavedChoice::DontSave; };
    const auto finish = [&](bool ok, const std::string& what) {
        std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
        prompts = kept;
        s.controller.close();
        return ok ? 0 : 1;
    };
    if (!s.session().is_open()) {   // --project opened a map of one's own: that one is exported
        if (const Status made = new_from_template(s, args.level, kName); !made.ok())
            return finish(false, "a new map from " + args.level + messages(made.diagnostics()));
        if (const Status saved = s.controller.save_project(out_dir / (std::string(kName) + ".emk2")); !saved.ok())
            return finish(false, "saved" + messages(saved.diagnostics()));
    }
    if (!layers_settled(s, args)) return finish(false, "the level's layers and original lighting are read");

    const auto     start = std::chrono::steady_clock::now();
    const QuestRun run = export_for_quest(s, kName, out_dir, fs::absolute(quest_arg[0]));
    const double   seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    for (const std::string& line : run.lines) std::printf("  export: %s\n", line.c_str());
    if (run.report)
        for (const quest::ConversionEntry& e : run.report->entries())
            std::printf("  report: [%s] %s: %s -> %s (%s)\n", e.rule.c_str(), e.subject.c_str(), e.original.c_str(), e.replacement.c_str(), e.reason.c_str());
    const auto megabytes = [](const fs::path& file) {
        std::error_code missing;
        const auto      size = fs::file_size(file, missing);
        return missing ? 0.0 : static_cast<double>(size) / 1e6;
    };
    const bool written = run.pc.status == ui::TargetStatus::Written && run.quest.status == ui::TargetStatus::Written;
    return finish(written, std::format("{} exported in {:.0f} s: PC {:.1f} MB, Quest {:.1f} MB, {} report lines", args.level, seconds,
                                       megabytes(run.pc.path), megabytes(run.quest.path), run.report ? run.report->entries().size() : 0));
}

const SelftestRegistration kExportStockLevel{"--export-stock-level", run_export_stock_level};
const SelftestRegistration kQuestSmokeSelftest{"--make-quest-smoke-map", run_quest_smoke_selftest};
const SelftestRegistration kCustomSoundQuestSelftest{"--selftest-custom-sound-quest", run_custom_sound_quest_selftest};

}  // namespace
}  // namespace echo::shell
