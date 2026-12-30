#include <ui/material_schema.hpp>
#include <ui/finding_text.hpp>

#include <ui/material_capability.hpp>
#include <ui/session.hpp>

#include <echo/foundation/primitives.hpp>
#include <echo/renderer/shader_programs.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <optional>
#include <string_view>
#include <tuple>

namespace echo::ui {
namespace {

constexpr std::string_view kSectionNames[] = {"Base", "Surface", "Bumps", "Glow", "Rim", "Layers", "Flow", "SeeThrough", "Team", "Tiling", "Paint", "Advanced"};
constexpr std::string_view kSectionLabels[] = {"Colour", "Surface", "Bumps", "Glow", "Rim light", "Layers", "Flow", "See-through", "Team colours", "Tiling", "Paint", "Advanced"};
constexpr std::string_view kKindNames[] = {"Colour", "HdrColour", "Slider", "Angle", "Switch", "Map", "UvSet", "Info"};
constexpr std::size_t kSectionCount = std::size(kSectionNames);
static_assert(kSectionCount == static_cast<std::size_t>(SectionId::Advanced) + 1);
static_assert(std::size(kKindNames) == static_cast<std::size_t>(ControlKind::Info) + 1);

constexpr std::string_view kLayerToken = "{N}";

// The uvtransform groups a stock blob carries (echo_symbols.tsv, checked against every stock material), base map first.
struct UvGroupName {
    std::string_view prefix;   // "{N}" is the layer digit
    std::string_view label;
};
constexpr UvGroupName kUvGroups[] = {
    {"layer{N}.uvtransform", "Colour, bump and surface maps"}, {"layer{N}.basecolor.uvtransform", "Colour map"},
    {"layer{N}.normalmap.uvtransform", "Bump map"},             {"layer{N}.normalmap.detailuvtransform", "Fine bump map"},
    {"layer{N}.emissive.uvtransform", "Glow map"},              {"layer{N}.emissive.uvtransform2", "Glow map 2"},
    {"layer{N}.opacity.uvtransform", "Opacity map"},            {"layer{N}.rimlighting.uvtransform", "Rim map"},
    {"layer{N}.rimlighting.uvtransform2", "Rim map 2"},         {"layer{N}.flowmap.uvtransform", "Flow map"},
    {"layer{N}.flowmap.maskuvtransform", "Flow mask"},          {"layer{N}.layerblend.maskuvtransform", "Layer mask"},
};
constexpr std::string_view kUvFields[] = {".uscale", ".vscale", ".uoffset", ".voffset", ".scrollspeed"};

Diagnostic bad_table(const std::filesystem::path& tsv, std::size_t line, std::string what) {
    return {Severity::Blocking, "MAT.LABELS.BAD_ROW", path_utf8(tsv) + " line " + std::to_string(line) + ": " + std::move(what) + ". Fix the row.",
            path_utf8(tsv), {}};
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> out;
    for (std::size_t start = 0;;) {
        const std::size_t tab = line.find('\t', start);
        out.push_back(line.substr(start, tab == std::string_view::npos ? std::string_view::npos : tab - start));
        if (tab == std::string_view::npos) return out;
        start = tab + 1;
    }
}

template <std::size_t N>
std::optional<u8> enum_named(const std::string_view (&names)[N], std::string_view text) {
    const auto hit = std::ranges::find(names, text);
    return hit == std::end(names) ? std::nullopt : std::optional<u8>(static_cast<u8>(hit - std::begin(names)));
}

std::optional<f32> parse_f32(std::string_view text) {
    f32 v{};
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
    return ec == std::errc{} && end == text.data() + text.size() ? std::optional<f32>(v) : std::nullopt;
}

std::optional<bool> parse_flag(std::string_view text) {
    if (text == "0") return false;
    if (text == "1") return true;
    return std::nullopt;
}

std::string with_layer(std::string_view pattern, u8 layer) {
    std::string out(pattern);
    for (std::size_t at = out.find(kLayerToken); at != std::string::npos; at = out.find(kLayerToken, at + 1)) {
        out.replace(at, kLayerToken.size(), 1, static_cast<char>('0' + layer));
    }
    return out;
}

// "{N}Glow colour": layer 0 gives "Glow colour", layer 1 gives "Layer 2 glow colour".
std::string label_for(std::string_view label, u8 layer) {
    const std::size_t at = label.find(kLayerToken);
    if (at == std::string_view::npos) return std::string(label);
    std::string rest(label.substr(at + kLayerToken.size()));
    std::string lead(label.substr(0, at));
    if (layer == 0) {
        if (lead.empty() && !rest.empty()) rest[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(rest[0])));
        return lead + rest;
    }
    if (!rest.empty() && !(rest.size() > 1 && std::isupper(static_cast<unsigned char>(rest[1])))) {
        rest[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(rest[0])));
    }
    return lead + "Layer " + std::to_string(layer + 1) + " " + rest;
}

std::size_t literal_length(std::string_view pattern) {
    std::size_t tokens = 0;
    for (std::size_t at = pattern.find(kLayerToken); at != std::string_view::npos; at = pattern.find(kLayerToken, at + 1)) ++tokens;
    return pattern.size() - tokens * kLayerToken.size();
}

std::optional<u64> parse_hex(std::string_view text) {
    if (text.starts_with("0x") || text.starts_with("0X")) text.remove_prefix(2);
    u64 v{};
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v, 16);
    return !text.empty() && ec == std::errc{} && end == text.data() + text.size() ? std::optional<u64>(v) : std::nullopt;
}

// The handle or input a socket stands for. Curated sockets ("colour", "roughness", ...) carry it in `backing`
// ("handle <hex16>"); a curated socket the base lacks has none and is placed by its id.
std::optional<u64> socket_hash(const Socket& s) {
    if (const std::optional<u64> handle = key_value(s.id, SocketKeyKind::Param)) return handle;
    if (const std::optional<u64> input = key_value(s.id, SocketKeyKind::Tex)) return input;
    constexpr std::string_view kHandle = "handle ";
    if (!s.backing.starts_with(kHandle)) return std::nullopt;
    const std::string_view name = std::string_view(s.backing).substr(kHandle.size());
    if (const std::optional<u64> hex = parse_hex(name); hex && (name.size() == 16 || name.starts_with("0x"))) return hex;
    return static_cast<u64>(rad_hash(name));
}

struct Placement {
    SectionId   section;
    ControlKind kind;
};
std::optional<Placement> placement_of_id(std::string_view id) {
    if (id == "colour") return Placement{SectionId::Base, ControlKind::Colour};
    if (id == "glow_colour") return Placement{SectionId::Glow, ControlKind::Colour};
    if (id == "glow_strength") return Placement{SectionId::Glow, ControlKind::Slider};
    if (id == "roughness" || id == "metal") return Placement{SectionId::Surface, ControlKind::Slider};
    if (id == "bump") return Placement{SectionId::Bumps, ControlKind::Slider};
    if (id == "see_through" || id == "cutoff") return Placement{SectionId::SeeThrough, ControlKind::Slider};
    if (id == "pass") return Placement{SectionId::SeeThrough, ControlKind::Info};
    if (id == "double_sided") return Placement{SectionId::Advanced, ControlKind::Info};
    return std::nullopt;
}

SectionId section_of_role(codecs::InputRole role) {
    switch (role) {
        case codecs::InputRole::Albedo: return SectionId::Base;
        case codecs::InputRole::Normal: return SectionId::Bumps;
        case codecs::InputRole::Surface: return SectionId::Surface;
        case codecs::InputRole::Emissive: return SectionId::Glow;
        case codecs::InputRole::Opacity: return SectionId::SeeThrough;
        case codecs::InputRole::Unknown: break;
    }
    return SectionId::Advanced;
}

// A stock switch is the word 1; "2+ is on" (design 6). A float 1.0 written by a tool is on too.
bool word_on(const Socket& s) { return std::bit_cast<u32>(s.value[0]) != 0u; }

std::string switch_why(bool on) {
    return on ? "On in this base. It picks the base's compiled shader, so it is set by the base."
              : "Off in this base. It picks the base's compiled shader, so it is set by the base; switch to a base that has it on.";
}

// Every uvtransform group of every layer is a slot; a slot holds its field sockets, the .enabled one last.
constexpr std::size_t kGroupSlots = std::size(kUvGroups) * 4;
constexpr std::size_t kEnabledField = std::size(kUvFields);
using SlotSockets = std::array<std::size_t, kEnabledField + 1>;
using GroupSockets = std::array<SlotSockets, kGroupSlots>;

struct FieldKey {
    u64 hash;
    u16 slot;
    u8  field;
};
const std::vector<FieldKey>& field_keys() {
    static const std::vector<FieldKey> keys = [] {
        std::vector<FieldKey> out;
        for (std::size_t group = 0; group < std::size(kUvGroups); ++group) {
            for (u8 layer = 0; layer < 4; ++layer) {
                const std::string prefix = with_layer(kUvGroups[group].prefix, layer);
                const u16 slot = static_cast<u16>(group * 4 + layer);
                for (u8 f = 0; f < kEnabledField; ++f) out.push_back({static_cast<u64>(rad_hash(prefix + std::string(kUvFields[f]))), slot, f});
                out.push_back({static_cast<u64>(rad_hash(prefix + ".enabled")), slot, static_cast<u8>(kEnabledField)});
            }
        }
        std::ranges::sort(out, {}, &FieldKey::hash);
        return out;
    }();
    return keys;
}

// One pass over the sockets with no allocation: caps_of_graph and caps_in_use run on UI polls.
void scan_groups(const MaterialGraph& g, GroupSockets& out) {
    for (SlotSockets& s : out) s.fill(kNoSocket);
    const std::vector<FieldKey>& keys = field_keys();
    for (std::size_t i = 0; i < g.sockets.size(); ++i) {
        if (g.sockets[i].kind == SocketKind::Texture) continue;
        const std::optional<u64> h = socket_hash(g.sockets[i]);
        if (!h) continue;
        const auto hit = std::ranges::lower_bound(keys, *h, {}, &FieldKey::hash);
        if (hit != keys.end() && hit->hash == *h) out[hit->slot][hit->field] = i;
    }
}

bool slot_tiles(const MaterialGraph& g, const SlotSockets& s) {
    const bool on = s[kEnabledField] != kNoSocket && word_on(g.sockets[s[kEnabledField]]);
    return (on || g_mutant_tiling_ignores_enabled) && std::none_of(s.begin(), s.begin() + 4, [](std::size_t k) { return k == kNoSocket; });
}

bool program_reads(const render::ShaderProgram& p, std::string_view prefix) {
    for (std::uint32_t i = 0; i < p.param_count && i < p.params.size(); ++i) {
        const char* property = p.params[i].property;
        if (property == nullptr) continue;
        const std::string_view name(property);
        if (name.size() > prefix.size() && name.starts_with(prefix) && name[prefix.size()] == '.') return true;
    }
    return false;
}

}  // namespace

Result<ParamLabels> load_param_labels(const std::filesystem::path& tsv) {
    std::ifstream in(tsv, std::ios::binary);
    if (!in) {
        return Result<ParamLabels>(std::vector<Diagnostic>{{Severity::Blocking, "MAT.LABELS.MISSING",
                                                            "The material label table " + path_utf8(tsv) + " can't be read. Reinstall the editor.",
                                                            path_utf8(tsv), {}}});
    }
    ParamLabels out;
    struct Candidate {
        u64         hash;
        std::size_t literal;
        u32         row;
        u8          layer;
    };
    std::vector<Candidate> candidates;
    std::vector<Diagnostic> errors;
    std::string line;
    bool header = true;
    for (std::size_t number = 1; std::getline(in, line); ++number) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (header) {
            header = false;
            if (!line.starts_with("pattern\t")) errors.push_back(bad_table(tsv, number, "the header row must start with \"pattern\""));
            continue;
        }
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string_view> f = split_tabs(line);
        if (f.size() < 9 || f.size() > 10) {
            errors.push_back(bad_table(tsv, number, "a row has 9 or 10 tab-separated columns, this one has " + std::to_string(f.size())));
            continue;
        }
        const std::optional<u8> section = enum_named(kSectionNames, f[2]);
        const std::optional<u8> kind = enum_named(kKindNames, f[3]);
        const std::optional<f32> lo = parse_f32(f[4]), hi = parse_f32(f[5]);
        const std::optional<bool> soft = parse_flag(f[6]), log = parse_flag(f[7]);
        if (f[0].empty() || f[1].empty() || !section || !kind || !lo || !hi || !soft || !log || *hi < *lo) {
            errors.push_back(bad_table(tsv, number, "pattern, label, section, widget, min <= max, soft and log must all be valid"));
            continue;
        }
        ParamLabel row;
        row.pattern = std::string(f[0]);
        row.label = std::string(f[1]);
        row.section = static_cast<SectionId>(*section);
        row.kind = static_cast<ControlKind>(*kind);
        row.min = *lo;
        row.max = *hi;
        row.soft_max = *soft;
        row.log_scale = *log;
        row.unit = std::string(f[8]);
        if (f.size() == 10) row.help = std::string(f[9]);
        const u32 index = static_cast<u32>(out.rows.size());
        const std::size_t literal = literal_length(row.pattern);
        const bool layered = row.pattern.find(kLayerToken) != std::string::npos;
        for (u8 n = 0; n < (layered ? 4 : 1); ++n) {
            u8 layer = n;
            if (!layered) layer = row.pattern.starts_with("layer") && row.pattern.size() > 5 && std::isdigit(static_cast<unsigned char>(row.pattern[5]))
                                      ? static_cast<u8>(row.pattern[5] - '0') : u8{0};
            candidates.push_back({static_cast<u64>(rad_hash(with_layer(row.pattern, n))), literal, index, layer});
        }
        out.rows.push_back(std::move(row));
    }
    if (!errors.empty()) return Result<ParamLabels>(std::move(errors));
    // Overlapping patterns: the longest literal wins, then the earlier row.
    std::ranges::sort(candidates, [](const Candidate& a, const Candidate& b) {
        return std::tuple(a.hash, b.literal, a.row) < std::tuple(b.hash, a.literal, b.row);
    });
    for (const Candidate& c : candidates) {
        if (out.by_hash.empty() || out.by_hash.back().first != c.hash) out.by_hash.push_back({c.hash, {c.row, c.layer}});
    }
    return out;
}

const ParamLabels& param_labels() {
    static const ParamLabels labels = [] {
        const std::filesystem::path tsv = executable_dir() / "data" / "materials" / "param_labels.tsv";
        Result<ParamLabels> loaded = load_param_labels(tsv);
        if (loaded.has_value()) return std::move(loaded.value());
        for (const Diagnostic& d : loaded.diagnostics()) std::fprintf(stderr, "%s: %s\n", d.code.c_str(), d.message.c_str());
        return ParamLabels{};
    }();
    return labels;
}

TilingFacts tiling_facts(const MaterialGraph& g) {
    TilingFacts out;
    GroupSockets slots;
    scan_groups(g, slots);
    const std::optional<importers::ShadersetRow>& row = g.summary.display_row;
    const render::ShaderProgram* program = row ? render::shader_program(row->shaderset, static_cast<u32>(row->element & 0xFFFFFFFFu)) : nullptr;
    for (std::size_t slot = 0; slot < kGroupSlots; ++slot) {
        if (!slot_tiles(g, slots[slot])) continue;
        const UvGroupName& name = kUvGroups[slot / 4];
        const u8 layer = static_cast<u8>(slot % 4);
        UvGroup group;
        std::copy_n(slots[slot].begin(), group.sockets.size(), group.sockets.begin());
        group.prefix = with_layer(name.prefix, layer);
        group.label = label_for("{N}" + std::string(name.label), layer);
        group.previewed = program != nullptr ? program_reads(*program, group.prefix) : group.prefix == "layer0.uvtransform";
        out.groups.push_back(std::move(group));
    }
    return out;
}

u32 tiling_cap(const MaterialGraph& g, bool edited_only) {
    GroupSockets slots;
    scan_groups(g, slots);
    for (const SlotSockets& s : slots) {
        if (!slot_tiles(g, s)) continue;
        if (!edited_only || std::any_of(s.begin(), s.begin() + kEnabledField, [&](std::size_t k) { return k != kNoSocket && g.sockets[k].edited; })) {
            return kCapTiling;
        }
    }
    return 0;
}

MaterialSchema material_schema(const MaterialGraph& g, const ParamLabels& labels) {
    MaterialSchema schema;
    schema.tiling = tiling_facts(g);

    struct Placed {
        Control     control;
        std::size_t order;   // the label row, or past every row for an unmatched socket
    };
    std::vector<Placed> placed;
    placed.reserve(g.sockets.size() + schema.tiling.groups.size() + 2);
    const std::size_t unmatched_order = labels.rows.size();
    for (std::size_t i = 0; i < g.sockets.size(); ++i) {
        const Socket& s = g.sockets[i];
        Control c;
        c.socket = i;
        c.enabled = s.enabled;
        c.why = s.why;
        c.min = s.min;
        c.max = s.max;
        c.log_scale = s.log_scale;
        std::size_t order = unmatched_order;
        const std::optional<u64> hash = socket_hash(s);
        const auto hit = hash ? std::ranges::lower_bound(labels.by_hash, *hash, {}, [](const auto& e) { return e.first; }) : labels.by_hash.end();
        if (hash && hit != labels.by_hash.end() && hit->first == *hash) {
            const auto [row_index, layer] = hit->second;
            const ParamLabel& row = labels.rows[row_index];
            order = row_index;
            c.known = true;
            c.label = label_for(row.label, layer);
            c.help = row.help;
            c.unit = row.unit;
            c.section = row.section;
            c.kind = row.kind;
            c.layer = layer;
            c.min = row.min;
            c.max = row.max;
            c.soft_max = row.soft_max;
            c.log_scale = row.log_scale;
            if (s.kind == SocketKind::Texture) c.kind = ControlKind::Map;
            else if (c.kind == ControlKind::Map) c.kind = ControlKind::Slider;
            if ((c.kind == ControlKind::Colour || c.kind == ControlKind::HdrColour) && s.count < 3) c.kind = ControlKind::Slider;
        } else if (const std::optional<Placement> by_id = placement_of_id(s.id.name())) {
            c.known = true;
            c.label = s.label;
            c.section = by_id->section;
            c.kind = by_id->kind;
        } else if (s.kind == SocketKind::Texture && s.role != codecs::InputRole::Unknown) {
            c.known = true;
            c.label = s.label;
            c.section = section_of_role(s.role);
            c.kind = ControlKind::Map;
        } else {
            if (g_mutant_schema_drops_unlabelled) continue;
            c.label = "Unknown setting " + (hash ? shown_symbol(*hash) : s.id.name());
            c.help = s.label;
            c.section = SectionId::Advanced;
            c.kind = s.kind == SocketKind::Texture ? ControlKind::Map
                     : s.kind == SocketKind::Colour && s.count >= 3 ? ControlKind::Colour
                                                                    : ControlKind::Slider;
            if (c.max <= c.min) {
                c.min = 0.f;
                c.max = 1.f;
                c.soft_max = true;
            }
        }
        if (c.kind == ControlKind::Switch) {
            c.enabled = g_mutant_schema_switch_editable;
            c.why = switch_why(word_on(s));
        } else if (c.kind == ControlKind::Info && c.known && order != unmatched_order) {
            c.enabled = false;
            if (c.why.empty()) c.why = c.help.empty() ? "Set by the base." : c.help;
        }
        placed.push_back({std::move(c), order});
    }

    if (g.sockets.empty()) {
        Control c;
        c.label = "No settings could be read";
        c.why = c.help = "This material's game material and shader give no settings to show.";
        c.section = SectionId::Advanced;
        c.kind = ControlKind::Info;
        c.known = true;
        placed.push_back({std::move(c), unmatched_order});
    }
    if (labels.rows.empty()) {
        Control c;
        c.label = "Setting names are missing";
        c.why = c.help = "The editor's material label table could not be read, so every setting shows under Advanced by its raw name.";
        c.section = SectionId::Advanced;
        c.kind = ControlKind::Info;
        c.known = true;
        placed.push_back({std::move(c), 0});
    }

    std::ranges::stable_sort(placed, [](const Placed& a, const Placed& b) {
        return std::tuple(static_cast<u8>(a.control.section), a.order, a.control.layer) <
               std::tuple(static_cast<u8>(b.control.section), b.order, b.control.layer);
    });
    schema.controls.reserve(placed.size());
    for (Placed& p : placed) schema.controls.push_back(std::move(p.control));

    for (std::size_t id = 0; id < kSectionCount; ++id) {
        const SectionId sid = static_cast<SectionId>(id);
        Section sec;
        sec.id = sid;
        sec.label = std::string(kSectionLabels[id]);
        const Control* first_off_switch = nullptr;
        const Control* first_disabled = nullptr;
        for (std::size_t i = 0; i < schema.controls.size(); ++i) {
            const Control& c = schema.controls[i];
            if (c.section != sid) continue;
            sec.controls.push_back(i);
            const bool writable = c.enabled && c.kind != ControlKind::Switch && c.kind != ControlKind::Info;
            sec.drawable = sec.drawable || writable;
            if (c.socket != kNoSocket && g.sockets[c.socket].edited) sec.in_use = true;
            if (c.kind == ControlKind::Switch && first_off_switch == nullptr && c.socket != kNoSocket && !word_on(g.sockets[c.socket])) first_off_switch = &c;
            if (!writable && first_disabled == nullptr && !c.why.empty()) first_disabled = &c;
        }
        if (sid == SectionId::Paint) {
            sec.drawable = std::ranges::any_of(schema.controls, [](const Control& c) { return c.kind == ControlKind::Map && c.enabled; });
            sec.in_use = std::ranges::any_of(schema.controls, [&](const Control& c) {
                return c.kind == ControlKind::Map && c.socket != kNoSocket && g.sockets[c.socket].edited;
            });
            if (!sec.drawable) sec.why = "This base takes no maps of its own, so there is nothing to paint.";
        } else if (sid == SectionId::Tiling) {
            sec.drawable = schema.tiling.material_side();
            if (!sec.drawable) sec.why = "This base does not tile its maps in the shader, so tiling goes through the model's UVs.";
        } else if (sec.controls.empty()) {
            continue;
        } else if (!sec.drawable) {
            sec.why = first_off_switch != nullptr ? first_off_switch->label + " is off in this base. Switch to a base that has it."
                      : first_disabled != nullptr ? first_disabled->why
                                                  : std::string();
        }
        schema.sections.push_back(std::move(sec));
    }
    return schema;
}

}  // namespace echo::ui
