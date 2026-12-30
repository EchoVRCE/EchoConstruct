#include <echo/importers/carry.hpp>

#include <echo/foundation/primitives.hpp>
#include <echo/persistence/blob_ref.hpp>

#include <charconv>
#include <cstring>

namespace echo::importers {
namespace {

u8 lower(u8 c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<u8>(c - 'A' + 'a') : c; }

bool ends_with(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

// The corpus names a type directory by its engine name, or "0x<hash>" when the name is unknown.
ResourceTypeHash type_hash_of(std::string_view type_name) {
    u64 value = 0;
    if (type_name.starts_with("0x")) {
        const std::string_view hex = type_name.substr(2);
        const auto [end, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), value, 16);
        if (ec == std::errc{} && end == hex.data() + hex.size()) return ResourceTypeHash{value};
    }
    return ResourceTypeHash{static_cast<u64>(rad_hash(type_name))};
}

struct StaleRule {
    std::string_view   type_name;
    model::CarriedRole role;
    u8                 triggers;
    std::string_view   why;
};

constexpr u8 kLayout = model::kStaleOnMove | model::kStaleOnAdd | model::kStaleOnDelete;
constexpr u8 kRows = model::kStaleOnAdd | model::kStaleOnDelete;
constexpr u8 kBaked = kLayout | model::kStaleOnLighting;

// The carried types an edit makes wrong. On a stock import the collision, visibility, scene and
// static-instance types are decoded and derived by the export's stages; their rules matter only when a
// level's import falls back to carrying them. The load list (carchive) is derived by extend_load_list.
using enum model::CarriedRole;
constexpr StaleRule kStaleRules[] = {
    {"CGSceneResourceWin10", Placement, kLayout, "scene nodes follow placements: move/add/delete (X1, X4)"},
    {"CGStaticInstanceResourceWin10", Placement, kLayout, "static instances follow placements: move/add/delete (X1, X4)"},
    {"CBVHResourceWin10", Collision, kLayout, "collision follows placements: move/add/delete (X2)"},
    // Keyed by (geometry, primitive), which a move keeps.
    {"CMaterialTypesBVHResourceWin10", Collision, kRows, "collision materials follow added and deleted objects (X2)"},
    {"CPhysicsResourceWin10", Collision, kLayout, "physics bodies follow placements (X2)"},
    {"CGVisibilityResourceWin10", Visibility, kLayout, "visibility lists placements: move/add/delete (X6)"},
    // The occluder meshes are actor-local and named by (resource, row) from COccluderMeshCR, so no
    // placement edit changes them; the table that attaches them to actors is what a delete stales.
    {"COccluderMeshCRWin10", Visibility, kRows, "a deleted actor keeps its occluder row (X6)"},
    // A deleted wall's shadow stays baked on the floor, so a delete stales it too.
    {"CGLightMapResourceWin10", Lighting, kBaked, "a moved, added or deleted prop keeps the old baked lighting (lightmap bake)"},
    {"CGReflectionProbeResourceWin10", Reflections, kBaked | model::kStaleOnLook,
     "reflections show the original layout and look (reflection bake)"},
    {"0x5004F0B9F6645271", Reflections, kBaked | model::kStaleOnLook,
     "reflection cubes show the original layout and look (reflection bake)"},
    {"0xDD3FF9850E4EED35", Lighting, model::kStaleOnAdd,
     "lightmap UVs: carried only when it did not model, and then a prop from another level or an "
     "imported model gets no UVs and renders black (L1c)"},
    {"CSVOResourceWin10", Navigation, kLayout, "bot navigation voxels describe the original layout (no packet yet)"},
};

const StaleRule* rule_for(std::string_view type_name) {
    for (const StaleRule& rule : kStaleRules) {
        if (rule.type_name == type_name) return &rule;
    }
    return nullptr;
}

}  // namespace

std::vector<u32> find_level_hash(std::span<const u8> bytes, u64 level_hash) {
    std::vector<u32> offsets;
    if (bytes.size() < sizeof level_hash) return offsets;
    u8 pattern[sizeof level_hash];
    std::memcpy(pattern, &level_hash, sizeof level_hash);
    const u8* const begin = bytes.data();
    const u8* const last = begin + bytes.size() - sizeof level_hash;
    for (const u8* p = begin; p <= last; ++p) {
        p = static_cast<const u8*>(std::memchr(p, pattern[0], static_cast<std::size_t>(last - p) + 1));
        if (p == nullptr) break;
        if (std::memcmp(p, pattern, sizeof pattern) == 0) {
            offsets.push_back(static_cast<u32>(p - begin));
        }
    }
    return offsets;
}

std::vector<u32> find_level_name(std::span<const u8> bytes, std::string_view level_name) {
    std::vector<u32> offsets;
    if (level_name.empty() || bytes.size() < level_name.size()) return offsets;
    const std::size_t last = bytes.size() - level_name.size();
    const u8 first = lower(static_cast<u8>(level_name[0]));
    for (std::size_t i = 0; i <= last; ++i) {
        if (lower(bytes[i]) != first) continue;
        std::size_t k = 1;
        while (k < level_name.size() && lower(bytes[i + k]) == lower(static_cast<u8>(level_name[k]))) ++k;
        if (k == level_name.size()) offsets.push_back(static_cast<u32>(i));
    }
    return offsets;
}

model::CarriedRule carried_rule(std::string_view type_name) {
    if (const StaleRule* rule = rule_for(type_name)) return {rule->role, rule->triggers};
    if (ends_with(type_name, "CRWin10")) return {model::CarriedRole::ObjectSettings, static_cast<u8>(model::kStaleOnAdd)};
    return {};
}

std::string stale_on_edit(std::string_view type_name) {
    if (const StaleRule* rule = rule_for(type_name)) return std::string(rule->why);
    if (ends_with(type_name, "CRWin10")) {
        return "component records name actors: a duplicate lacks them (export prunes a deleted "
               "actor's records)";
    }
    return {};
}

// Up to five letters turn up by chance in the megabytes of a map's lighting, so finding them says nothing. Only names of the
// user's own maps are that short, and an export never spells one in a file it carries.
constexpr std::size_t kShortestTelltaleName = 6;

Result<model::CarriedFile> carry_file(const std::filesystem::path& corpus_root,
                                      const std::filesystem::path& locator,
                                      std::string_view type_name, std::string_view level_name,
                                      std::string_view parent_name) {
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(corpus_root / locator);
    if (!bytes.has_value()) {
        Result<model::CarriedFile> refused(
            std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
        refused.add({Severity::Blocking, "IMP.CARRY.READ",
                     "a level file could not be read to carry it: " + echo::path_utf8(corpus_root / locator),
                     std::string(type_name), {}});
        return refused;
    }
    const std::vector<u8>& data = bytes.value();

    if (level_name.size() >= kShortestTelltaleName && !find_level_name(data, level_name).empty()) {
        return Result<model::CarriedFile>({{Severity::Blocking, "IMP.CARRY.NAME_EMBEDDED",
                                            "this level file spells the level's own name, which "
                                            "cannot be re-keyed in place; the type must be decoded "
                                            "before the level can be exported under a new name ("
                                                + echo::generic_path_utf8(locator) + ")",
                                            std::string(type_name), {}}});
    }
    Result<model::Sha256> digest = persist::sha256(data);
    if (!digest.has_value()) {
        return Result<model::CarriedFile>(
            std::vector<Diagnostic>(digest.diagnostics().begin(), digest.diagnostics().end()));
    }

    model::CarriedFile file;
    file.type_name = std::string(type_name);
    file.type = type_hash_of(type_name);
    file.sha256 = digest.value();
    file.size = data.size();
    file.locator = echo::generic_path_utf8(locator);
    file.identity_offsets = find_level_hash(data, static_cast<u64>(rad_hash(level_name)));
    if (!parent_name.empty()) {
        file.parent_offsets = find_level_hash(data, static_cast<u64>(rad_hash(parent_name)));
    }
    file.stale_on_edit = stale_on_edit(type_name);
    return file;
}

std::vector<std::string> not_yet_editable(const model::CarriedSet& set) {
    std::vector<std::string> lines;
    lines.reserve(set.files.size());
    for (const model::CarriedFile& f : set.files) {
        std::string line = f.type_name + " (" + std::to_string(f.size) + " bytes): carried unchanged";
        // The rule as this build knows it: a saved project holds the text of the build that imported it.
        if (const std::string why = stale_on_edit(f.type_name); !why.empty()) line += "; goes stale when edited: " + why;
        lines.push_back(std::move(line));
    }
    return lines;
}

}  // namespace echo::importers
