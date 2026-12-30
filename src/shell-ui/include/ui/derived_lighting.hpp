#pragma once

// The lighting row a stock level's import derived (ui/lighting_derivation.hpp, GI_PARITY F3), as the
// project file stores it (its lighting section) and the derivation cache keeps it.

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <echo/bakes/bake.hpp>
#include <echo/bakes/light_fit.hpp>

namespace echo::ui {

struct DerivedLighting {
    bakes::LightAssignment assignment;       // Calibrated or Approximate (stamp_fit_quality), source "derived|<stock sha256>"
    std::string level;                       // the stock level it was fitted to; empty in a record from before it was kept
    u32 method_version{bakes::kLightFitMethodVersion};
    std::string stock_sha256;                // the level's stock CGLightMap resource bytes
    std::string law_sha256;                  // the '*' row the law values came from
    u64 samples{};                           // fit samples, both halves
    std::string gather_digest;               // gather_digest() of the inputs it was fitted on; empty before it was kept
    std::map<u32, double> even_ev, odd_ev;   // per set, the fitted model's log2(ours / stock)
};
// One `key=value` line per field; parse(text(d)) == d up to the EVs' printed precision. A record of any
// fit method parses: lighting_is_current says whether it still applies.
std::string lighting_sidecar_text(const DerivedLighting&);
Result<DerivedLighting> parse_lighting_sidecar(std::string_view);

// Calibrated when every held-out (odd-chart) set of the fit is within the parity gate's 0.5 EV, else
// Approximate; the worst set's |EV| goes in assignment.fit_error_ev either way.
void stamp_fit_quality(DerivedLighting&);
// Fitted by this editor's method to these stock lightmap bytes under this law.
bool lighting_is_current(const DerivedLighting&, const std::string& stock_sha256, const bakes::LightAssignment& law);

// The '*' row of data/bake_calibration.tsv: the law every level shares. A level with no derived row
// bakes on it, Uncalibrated.
Result<bakes::LightAssignment> global_light_law();
// Where global_light_law reads data/bake_calibration.tsv (bake/ beside the editor first); empty when there is none.
std::filesystem::path calibration_table_path();
// The law a bake of `doc` uses: the row derived from its stock level when it carries one (a stock map, or
// a project made from it), the light solver's fitted row, a blank map's template row, else the universal
// '*' row every custom map shares.
Result<bakes::LightAssignment> bake_law(const model::Document& doc);
// "law: derived(stock)", "law: fitted", "law: template" or "law: universal", as the bake log names the choice.
std::string bake_law_label(const model::Document& doc);

// sha256 (hex) of the level's stock CGLightMap resource; empty when it has none.
std::string stock_lightmap_sha256(const std::filesystem::path& corpus, const std::string& level);
// <user bake cache>/lighting: derivations are keyed by stock bytes, not by project.
std::filesystem::path lighting_cache_dir();
// data/derived_lighting (bake/derived_lighting beside the editor): derivations shipped with the editor,
// the same file names as the cache. A shipped one wins over this machine's own, so a level (and every
// template map made from it) bakes the same row on every machine. Empty when there is none.
std::filesystem::path shipped_lighting_dir();
// <level id, lowercased>-<stock sha 32>-m<fit method>-<law key 16>.lighting: one file per level, so levels that share a
// stock lightmap never share a file. Empty when the level id is not letters, digits, '_' or '-', or a hash is short.
std::string lighting_file_name(std::string_view level, std::string_view stock_sha256, u32 fit_method, std::string_view law_key);
std::string lighting_cache_name(const std::string& level, const std::string& stock_sha256, const bakes::LightAssignment& law);
// The record fitted to `level` under its file name; a file holding another level's fit misses.
std::optional<DerivedLighting> cached_lighting(const std::string& level, const std::string& stock_sha256, const bakes::LightAssignment& law);
bool store_cached_lighting(const DerivedLighting&);

}  // namespace echo::ui
