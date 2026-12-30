#pragma once
// A stock level's light-solver values shipped as data (data/solved_lighting/<level>.tsv): the lights the solver
// changed, keyed by engine id (and the order among lights sharing one), the fitted law row (its routing and the
// materials' emissive scales) and the sky. A fresh stock import applies the file, so it bakes as the fitted project.
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/foundation/primitives.hpp>
#include <ui/derived_light_set.hpp>

namespace echo::ui {

struct SolvedLight {
    u64 engine_id{};
    u32 ordinal{};                // among the level's lights with this engine id, in document order
    model::LightUse use{model::LightUse::Both};
    model::LightFields fields;
};

// A derived light: a Baked-only point or spot the import adds, named, at `position`.
struct SolvedDerivedLight {
    std::string name;
    Vec3 position{};
    Quat rotation{0.f, 0.f, 0.f, 1.f};   // a spot shines along its +z
    model::LightFields fields;
    f32 ev_before{}, ev_after{};  // its held-out footprint's mean log2(model / stock), without and with it
    std::optional<u32> pair;      // index into SolvedLighting::derived of its mirror
};

// The baker version whose light page the shipped values are fitted for: the last one that changed that page (22 changed
// only shadows and AO; 23 weighs lamps more evenly and makes the arena's goals 5 % brighter, looked at and accepted).
// Fitted values are only right on the baker they were fitted on, because they also make up for its
// errors. When kBakerVersion rises, solved_lighting_tests goes red until somebody has looked: raise kFitBakerReviewed,
// and if the light page changed, raise kFitBaker too and fit every file in data/solved_lighting again.
inline constexpr u32 kFitBaker = 21;
inline constexpr u32 kFitBakerReviewed = 27;

struct SolvedLighting {
    std::string level;
    u32 baker{};                  // the kFitBaker the values were fitted for; 0 = the file doesn't say
    std::string law;              // bakes::serialise of the fitted row
    std::optional<model::SkySettings> sky;
    u32 light_count{};            // the level's lights; a level with another count refuses the file
    std::vector<SolvedLight> lights;
    std::vector<SolvedDerivedLight> derived;
};

// bake/solved_lighting beside the executable, else data/solved_lighting above it.
std::filesystem::path shipped_solved_lighting_dir();

// The values of `fitted` that differ from `stock`, the same level as imported. Empty on success, else why not.
// Lights the fitted project holds past the stock ones are derived lights; `tags` (may be null) gives their EVs and pairs.
std::string solved_lighting_from(const model::Document& stock, const model::Document& fitted, std::string_view level,
                                 SolvedLighting& out, const DerivedLightTags* tags = nullptr);
void serialise_solved_lighting(std::ostream& out, const SolvedLighting&);
Result<SolvedLighting> parse_solved_lighting(std::string_view text);

// Why these values don't fit this build's baker (another baker version or glow strength); empty when they do.
std::string stale_solved_lighting(const SolvedLighting&);

// Writes the values through the editor facade with no undo entry, then adds the derived lights (one whose name a
// light already holds is skipped); a second apply writes nothing. Returns the number of writes. `derived` (may be
// null) gets a tag per derived light added.
Result<std::size_t> apply_solved_lighting(model::DocumentEditor&, const model::Document&, const SolvedLighting&,
                                          std::vector<DerivedLightTag>* derived = nullptr);

// The level's file and, from older/ beside it, the values 0.2.1 and before shipped: a project saved with those still
// holds them, and its export must put the game's own live lights back all the same.
std::vector<SolvedLighting> solved_lighting_ever_shipped(const std::filesystem::path& file);

// The lights of `current` still holding the value an import wrote from `s`, each paired with its light in `stock`
// (the same level imported without the file) whose row differs: (index in current, index in stock).
std::vector<std::pair<u32, u32>> lights_holding_solved_values(const model::Document& current, const model::Document& stock,
                                                              const SolvedLighting& s);

// The lights of `current` that are derived lights of `s` exactly as the import added them, ascending. The game never
// runs them, so an export leaves them out.
std::vector<u32> untouched_derived_lights(const model::Document& current, const SolvedLighting& s);

// `dir`, or its older/ when the level's file in `dir` adds lights: those stand in for fixtures of the level itself,
// which a map from the New map window doesn't have.
std::filesystem::path solved_lighting_dir_for_template(const std::filesystem::path& dir, const std::string& level);

// The folder that gives `level` as `doc` was imported from it: older/ for a map made before the level's file added lights.
std::filesystem::path solved_lighting_dir_of(const std::filesystem::path& dir, const std::string& level, const model::Document& doc);

}  // namespace echo::ui
