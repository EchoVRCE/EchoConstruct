#pragma once
// QUEST-QG: the graphics policy for families F9, F10 and the F7 override table, derived from RAD's own lowspec twins.
// For each feature, every PC level X with a Quest X_lowspec twin is one piece of evidence; the step follows from
// the fixed rule in derive_feature_step and is never chosen by hand. Nothing here is committed game data: the
// census runs on the two extracts at export time, like the QS2 budget.

#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/quest/quest_source.hpp>
#include <echo/quest/rules.hpp>

namespace echo::model {
struct Document;
}

namespace echo::quest {

class RowSource;

enum class GraphicsFeature : u8 {
    LightShafts,          // CGSceneResource +56, SGVolumetricLightParams rows
    RuntimeLights,        // CGSceneResource +0, SGLightParams rows the runtime adds (usage bit 0 set)
    BakedLights,          // CGSceneResource +0, rows whose light the lightmaps hold (usage bit 0 clear)
    IrradianceVolumes,    // CGSceneResource +280, CGIrradianceVolumesData volumes
    Fog,                  // the level's CGFSEffectsResource
    FogVolumes,           // CGFSEffectsVolumeResource entries in the level's load list
    Lens,                 // CLensResource entries in the load list
    LensConfig,           // CLensConfigResource entries in the load list
    ParticleComponents,   // the level's CParticleEffectCR rows
    ParticleEffects,      // CGParticleEffectResource entries in the load list
    ParticleGraphs,       // CGParticleGraphResource entries in the load list
    Decals,               // the level's CDecalCR rows
    TextureOverrides,     // the level's CTextureOverrideCR rows
};
inline constexpr std::size_t kGraphicsFeatureCount = 13;

enum class FeatureSource : u8 { SceneTable, LevelFile, ComponentTable, LoadList };

struct GraphicsFeatureInfo {
    GraphicsFeature  feature;
    std::string_view name;          // report wording: "volumetric light shafts"
    Family           family;
    std::string_view type;          // type name without the platform suffix
    FeatureSource    source;
    bool             engine_only;   // E1 or LAYOUT_UNPROVEN on Quest: an (a) carry is reported unverified
};
std::span<const GraphicsFeatureInfo> graphics_features() noexcept;   // one row per GraphicsFeature, in enum order
const GraphicsFeatureInfo&           graphics_feature_info(GraphicsFeature) noexcept;

struct FeatureMeasure {
    u64    count{};       // rows, entries, or 1 for a present level file
    double intensity{};   // summed row intensity where rows have one (lights, shafts), else 0
    u64    digest{};      // content hash, so the census can show equal twins
};

struct TwinEvidence {
    std::string    level;   // the PC level; its twin is level + "_lowspec"
    FeatureMeasure pc, lowspec;
};

struct FeatureStep {
    Step        step{Step::Same};
    bool        unverified{};
    double      keep_ratio{1.0};        // (b): fraction of rows kept
    double      intensity_ratio{1.0};   // (b): factor on every kept row's intensity
    std::string reason;
};

// The fixed rule (QUEST_PLAN §4.4). Pairs where PC lacks the feature are not evidence. With no evidence the step is
// (a) unverified (R22). When no twin keeps the feature it is (c). Otherwise the reduction is measured over the twins
// that keep it: Σ lowspec rows / Σ PC rows and the ratio of mean intensities; either below 1 gives (b), else (a).
FeatureStep derive_feature_step(const GraphicsFeatureInfo&, std::span<const TwinEvidence>);

struct FeatureCensus {
    GraphicsFeature           feature;
    std::vector<TwinEvidence> pairs;
    FeatureStep               step;
};

struct GraphicsPolicy {
    std::vector<FeatureCensus> features;   // one per graphics_features() row, in enum order
    const FeatureCensus&       of(GraphicsFeature f) const { return features[static_cast<std::size_t>(f)]; }
};

// Measures every feature on one level's files in an extract. `level` is the file stem ("mpl_arena_a_lowspec").
Result<std::array<FeatureMeasure, kGraphicsFeatureCount>> measure_level_graphics(const std::filesystem::path& extract,
                                                                                  platform::Platform, std::string_view level);

// Builds the policy from evidence (derive_feature_step per feature); the census and the test fixtures both use it.
GraphicsPolicy graphics_policy_from(std::vector<FeatureCensus> features);

// The twins are the Quest extract's *_lowspec load lists whose base name is a PC load list.
// QUEST.CORPUS.MISSING when either extract has no such pair.
Result<GraphicsPolicy> census_graphics(const std::filesystem::path& pc_extract, const std::filesystem::path& quest_extract);
// The same over stock rows. Rows have no file stems, so a load list's level name comes from `level_names`
// (production: roster_level_names()); the measure reads (rad_hash(<type folder>), rad_hash(<level>)).
Result<std::array<FeatureMeasure, kGraphicsFeatureCount>> measure_level_graphics(const RowSource&, std::string_view level);
Result<GraphicsPolicy> census_graphics(const RowSource& pc, const RowSource& quest, const NameOf& level_names);

// One line per (feature, pair) plus the feature's derived step, sorted; the tool writes it to the cache.
std::string graphics_census_tsv(const GraphicsPolicy&);

// Runs every graphics feature's rule over one level's emit group, in feature order: (a) keeps the rows, (b) applies
// the measured reduction, (c) removes the feature's rows. `subject` names the level in the report. Rows of other
// types pass through untouched. (a) carries of engine-only features get an unverified entry.
struct SceneLightOrigin {
    bool        own = false;   // added by the author (no stored row with its engine id)
    std::string name;          // the shown name; "" when the light has none
    bool        scripted = false;   // a script graph names it in a level_light literal (script_light_ids)
};
struct GraphicsStepOptions {
    bool keep_all_runtime_lights = false;   // QuestExportPlan::keep_all_lights: RuntimeLights takes step (a)
    // The level scene's lights, one per row in row order; empty when unknown. A reduction keeps the own lights first,
    // then the scripted ones, then the brightest stock ones; it names every cut light, and each cut scripted runtime
    // light gets an entry of its own saying it won't blink.
    std::vector<SceneLightOrigin> scene_lights;
    // The level's own scene row: the assembler names every self-named artifact after the level (the CGameLevelResource
    // row's name). Other CGSceneResource rows of the level are carried stock scenes.
    u64 scene_name = 0;
};
// One origin per Document light (Document order == scene row order). Own: added, i.e. no stored row has its engine id;
// an edited stock light ranks as stock. Name: the light's own, else name_of(engine id). Scripted: its engine id is in
// `script_lights` (sorted, as script_light_ids returns it).
std::vector<SceneLightOrigin> scene_light_origins(const model::Document&, const std::function<std::string(u64)>& name_of,
                                                  std::span<const u64> script_lights = {});
Status run_graphics_steps(EmitGroup&, const EmitContext&, ConversionReport&, const GraphicsPolicy&, std::string_view subject,
                          const GraphicsStepOptions& = {});

// The StepRule of one feature, for callers that drive run_steps themselves.
std::unique_ptr<StepRule> make_graphics_rule(const FeatureCensus&, std::string subject);

u64 graphics_type_hash(const GraphicsFeatureInfo&, platform::Platform);   // rad_hash(type + suffix)

}  // namespace echo::quest
