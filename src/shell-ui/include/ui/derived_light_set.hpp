#pragma once
// BAKE_LIGHTS_AUTHORING §4.6, §5.10 and §12.9, frozen by LS0; packet DS builds derived_light_set.cpp. The derived
// light set as the .lightset file holds it, and the tags beside the Document (D5) as the project's lighting
// record holds them. Neither ever reaches BakeInputs, the bake key or the Document (T-A4).
#include <array>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <echo/bakes/bake_types.hpp>
#include <echo/bakes/light_set_fit.hpp>
#include <echo_contracts.hpp>

namespace echo::ui {

struct DerivedLightTag {
    u64                engine_id{};       // the light's row +0x118
    std::string        set_key;           // light_set_key of the set it came from
    std::string        fitted_sha256;     // light_row_sha256 of its row as applied
    f32                region_ev_before{}, region_ev_after{};
    std::string        region_label;
    std::optional<u64> pair_engine_id;    // its mirror partner (§5.13)
};
struct DerivedRejection { Vec3 centroid{}; std::string reason; std::string detail; f32 ev{}; };
struct DerivedLightTags {
    std::vector<DerivedLightTag>  tags;
    std::vector<DerivedRejection> rejected;
};

// The lights that came with the level's light values and only help finish the lighting: neither the level's own nor the
// user's, so lists and counts keep them apart and the map draws none that isn't selected. One given another use, or a
// copy of one, is a light like any other. light_views.cpp.
class BakeHelpers {
public:
    explicit BakeHelpers(const DerivedLightTags&);
    bool contains(const model::SceneLight&) const;
    u32  count(const model::Document&) const;

private:
    std::unordered_set<u64> engine_ids_;
};

// The tags' lines in the project's lighting record: "light_tag=..." and "light_reject=...", one per entry.
// parse reads only those lines out of a whole record (the others are the derived row's) and refuses a malformed
// one; parse(text(t)) == t up to the EVs' printed precision.
void                     write_derived_light_tags(std::ostream& out, const DerivedLightTags&);
Result<DerivedLightTags> parse_derived_light_tags(std::string_view record);

// F10: a tag is shown only while a light with its engine id is in the Document; undo never deletes a tag.
bool        tag_visible(const DerivedLightTag&, const model::Document&);
// Auto-apply runs only when the project holds no tags at all, hidden ones included, so undo never re-triggers it.
bool        should_auto_apply(const DerivedLightTags&) noexcept;
std::string light_row_sha256(const std::array<u8, model::kSceneLightRowBytes>&);
// "Edited": the light's current row sha differs from the fitted one.
bool        derived_light_edited(const DerivedLightTag&, const model::SceneLight&);
// "Derived light <n>": the smallest n >= 1 that no light in the Document is named.
std::string next_derived_light_name(const model::Document&);

// One fitted light (D1: Baked only point or spot, attenuation 2 unless refined otherwise).
struct DerivedLight {
    LightKind            kind{LightKind::Point};
    Vec3                 position{};
    Vec3                 direction{};        // spot: unit, where the light travels
    Rgb                  colour_linear{};
    f32                  intensity{}, range{}, fade_range{}, cone_outer_deg{};
    u32                  atten_exponent{2};
    bakes::LsFoldNumbers fold_a, fold_b;     // held out on fold A (fitted on B), and on fold B (fitted on A)
    std::string          region_label;
    std::optional<u32>   pair;               // index in DerivedLightSet::lights
};
struct DerivedLightSet {
    std::string                   stock_sha256;    // the level's stock CGLightMap resource bytes
    std::string                   law_sha256;      // the law row it was fitted under
    u32                           method_version{bakes::kLightSetMethodVersion};
    std::vector<DerivedLight>     lights;
    std::vector<DerivedRejection> rejected;        // every rejection, LS.RUNAWAY and SYMMETRY_UNPAIRED included
    std::string                   row_refit;       // F12's keep/drop decision line
};
// "<stock sha 32 hex>-s<kLightSetMethodVersion>-<law sha 16 hex>"; with ".lightset" it is the file name.
std::string             light_set_key(const std::string& stock_sha256, const bakes::LightAssignment& law);
std::string             light_set_text(const DerivedLightSet&);
// Refuses any key but the header's, light= and reject=, so no texel data can ride in the file.
Result<DerivedLightSet> parse_light_set(std::string_view);
bool                    light_set_is_current(const DerivedLightSet&, const std::string& stock_sha256,
                                             const bakes::LightAssignment& law);
// The shipped set (shipped_lighting_dir) first, then this machine's cache (lighting_cache_dir).
std::optional<DerivedLightSet> find_light_set(const std::string& stock_sha256, const bakes::LightAssignment& law);
bool                    store_cached_light_set(const DerivedLightSet&);

}  // namespace echo::ui
