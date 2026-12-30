// W4-ERR-BAKE's one-click fixes (fix_registry.hpp): the probe-coverage warnings (BAKE.PROBES.*) offer
// Place probes automatically, so Problems, the Play/Export gate and the agent's validate.fix run the fit in one click.
// A light that lights nothing (LIGHT.INERT) offers Use Both; lights that share a script id (LIGHT.ID_CLASH) offer
// Give a fresh script id.
#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo/codecs/scene_emit.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/persistence/journal_lights.hpp>
#include <ui/controller.hpp>
#include <ui/fix_registry.hpp>

namespace echo::shell {
// bake_ui.hpp declares it too; repeated so a test can take this file without the window's headers.
Status fit_reflection_probes_fix(ui::EditorController&);
}

namespace echo::ui {
namespace detail {
// bake_heal3_tests' must-fail arm: the fix answers with the old advice instead of running the fit.
inline bool g_fit_probes_fix_refuses = false;
// bake6_tests' --bake6-mutant inert-fix: Use Both answers with the old advice and changes nothing.
inline bool g_light_use_both_refuses = false;
// bake6_tests' --bake6-mutant fresh-id: the fresh-id fix answers with the old advice and changes nothing.
inline bool g_light_fresh_id_refuses = false;
}  // namespace detail

namespace {

Status fit_probes_fix(EditorController& c, const PreflightFinding&) {
    if (detail::g_fit_probes_fix_refuses) {
        return Status({{Severity::Blocking, "BAKE.PROBES.FAR", "Use Lighting options > Place reflection points for me.", {}, {}}});
    }
    return shell::fit_reflection_probes_fix(c);
}

bool lights_nothing(const model::SceneLight& light) noexcept {
    return model::use_of(light) == model::LightUse::BakedOnly && !light.baked;
}

// The finding names no light id, so every light that lights nothing takes Both; it was dark, so nothing the user
// saw changes except that it now lights.
Status light_use_both_fix(EditorController& c, const PreflightFinding&) {
    if (detail::g_light_use_both_refuses) {
        return Status({{Severity::Blocking, "LIGHT.INERT", "Choose how the light works: Both, Live only or Finished only.", {}, {}}});
    }
    std::vector<LightId> dark;
    for (const model::SceneLight& light : c.document().lights) {
        if (lights_nothing(light)) dark.push_back(light.id);
    }
    if (dark.empty()) return Status({{Severity::Info, "LIGHT.INERT", "Every light already lights the level.", {}, {}}});
    Status out;
    for (LightId id : dark) {
        const Status used = c.set_light_use(id, model::LightUse::Both);
        for (const Diagnostic& d : used.diagnostics()) out.add(d);
    }
    if (out.ok()) {
        out.add({Severity::Info, "LIGHT.INERT",
                 dark.size() == 1 ? "The light that lit nothing now uses Both: it counts when the lighting is finished and shines live."
                                  : std::to_string(dark.size()) + " lights that lit nothing now use Both: they count when the lighting is finished and shine live.",
                 {}, {}});
    }
    return out;
}

Status refused(Severity severity, std::string message) {
    return Status({{severity, "LIGHT.ID_CLASH", std::move(message), {}, {}}});
}

// "Lamp 3" -> "Lamp", as light_ops.cpp's base_of names a copy.
std::string base_name(const std::string& name) {
    std::size_t end = name.size();
    while (end > 0 && std::isdigit(static_cast<unsigned char>(name[end - 1]))) --end;
    if (end == name.size() || end < 2 || name[end - 1] != ' ') return name.empty() ? std::string("Light") : name;
    return name.substr(0, end - 1);
}

// light_ops.cpp's NameMinter, which is private to that file: the first of "base", "base 2", ... whose name and
// minted engine id no light holds.
class FreshLightNames {
public:
    FreshLightNames(const model::Document& doc, std::string scope) : scope_(std::move(scope)) {
        for (const model::SceneLight& light : doc.lights) {
            names_.insert(light.name);
            ids_.insert(model::light_engine_id(light));
        }
    }
    // next() skips every name whose id mints as 0, so a scope that mints none would spin forever.
    bool can_mint() const { return !scope_.empty() && model::mint_light_engine_id(scope_, "light") != 0; }
    std::pair<std::string, u64> next(const std::string& base) {
        for (u32 n = 1;; ++n) {
            std::string name = n == 1 ? base : base + " " + std::to_string(n);
            if (names_.contains(name)) continue;
            const u64 id = model::mint_light_engine_id(scope_, name);
            if (id == 0 || ids_.contains(id)) continue;
            names_.insert(name);
            ids_.insert(id);
            return {std::move(name), id};
        }
    }

private:
    std::string             scope_;
    std::set<std::string>   names_;
    std::unordered_set<u64> ids_;
};

// The rows of `doc` to re-mint for one clash (`rows`, in row order). The lights that keep the shared id are the
// stored scene's: matched by name, then, for a stock row whose light was renamed, the earliest unmatched ones (stock
// lights precede added ones). With no stock light in the clash, the first in row order keeps it.
std::vector<std::size_t> added_in_clash(const model::Document& doc, const std::vector<std::size_t>& rows,
                                        std::vector<std::string> stock_names) {
    std::vector<bool> keep(rows.size(), false);
    for (std::size_t k = 0; k < rows.size(); ++k) {
        const auto named = std::find(stock_names.begin(), stock_names.end(), doc.lights[rows[k]].name);
        if (named == stock_names.end()) continue;
        stock_names.erase(named);
        keep[k] = true;
    }
    std::size_t unmatched_stock = stock_names.size();
    for (std::size_t k = 0; k < rows.size() && unmatched_stock > 0; ++k) {
        if (keep[k]) continue;
        keep[k] = true;
        --unmatched_stock;
    }
    if (std::find(keep.begin(), keep.end(), true) == keep.end()) keep.front() = true;
    std::vector<std::size_t> added;
    for (std::size_t k = 0; k < rows.size(); ++k) {
        if (!keep[k]) added.push_back(rows[k]);
    }
    return added;
}

// Every added light in a clash takes a fresh name and script id (light_ops' minting), as one undo step. A clash
// of the level's own lights is left alone: the game ships it that way.
Status light_fresh_id_fix(EditorController& c, const PreflightFinding&) {
    if (detail::g_light_fresh_id_refuses) {
        return refused(Severity::Blocking, "If you added one of them, delete it and add a fresh light.");
    }
    if (!c.session().is_open()) return refused(Severity::Blocking, "Open a level or project before editing.");
    const model::Document& doc = c.document();
    std::unordered_map<u64, std::vector<std::size_t>> rows_of_id;
    for (std::size_t i = 0; i < doc.lights.size(); ++i) rows_of_id[model::light_engine_id(doc.lights[i])].push_back(i);
    std::erase_if(rows_of_id, [](const auto& entry) { return entry.second.size() < 2; });
    if (rows_of_id.empty()) return Status({{Severity::Info, "LIGHT.ID_CLASH", "No two lights share a script id.", {}, {}}});

    // Without the stored scene's lights there is no telling added from stock, and a stock light's id must not move.
    const Result<std::vector<model::SceneLight>> stock = codecs::import_scene_lights(doc);
    if (!stock.has_value()) {
        return refused(Severity::Blocking, "The level's own lights could not be read, so the editor cannot tell which light "
                                           "you added. Delete the one you added and add a fresh light.");
    }
    std::unordered_map<u64, std::vector<std::string>> stock_names;
    for (const model::SceneLight& light : stock.value()) {
        const u64 id = model::light_engine_id(light);
        if (rows_of_id.contains(id)) stock_names[id].push_back(light.name);
    }
    std::vector<std::size_t> remint;
    std::size_t stock_clashes = 0;
    for (const auto& [id, rows] : rows_of_id) {
        const std::vector<std::size_t> added = added_in_clash(doc, rows, stock_names[id]);
        if (added.empty()) ++stock_clashes;
        remint.insert(remint.end(), added.begin(), added.end());
    }
    const std::string stock_note = std::to_string(stock_clashes) + " group(s) of lights that share a script id came with "
                                   "the level; the game ships them that way, so they are left as they are.";
    if (remint.empty()) return refused(Severity::Blocking, stock_note);

    FreshLightNames minter(doc, c.session().map_name().empty() ? c.session().settings().level_name : c.session().map_name());
    if (!minter.can_mint()) {
        return Status({{Severity::Blocking, "UI.LIGHT.NO_MAP_NAME",
                        "This level has no map name to mint a light's id from. Name the map in Level rules first.", {}, {}}});
    }
    std::sort(remint.begin(), remint.end());   // fresh names follow row order
    const std::string label = remint.size() == 1 ? "Fresh script id for " + doc.lights[remint.front()].name
                                                 : "Fresh script ids for " + std::to_string(remint.size()) + " lights";
    std::vector<persist::AuthoredCommand> parts;
    std::string renamed;
    for (std::size_t row : remint) {
        const model::SceneLight& light = doc.lights[row];
        auto [name, engine_id] = minter.next(base_name(light.name));
        renamed += (renamed.empty() ? "'" : ", '") + light.name + "' is now '" + name + "'";
        Result<persist::AuthoredCommand> part = persist::author_remint_light(doc, light.id, std::move(name), engine_id, label);
        if (!part.has_value()) return Status(std::vector<Diagnostic>(part.diagnostics().begin(), part.diagnostics().end()));
        parts.push_back(std::move(part.value()));
    }
    Result<persist::AuthoredCommand> authored = parts.size() == 1
        ? Result<persist::AuthoredCommand>(std::move(parts.front()))
        : persist::author_light_compound(doc, std::move(parts), label);
    if (!authored.has_value()) return Status(std::vector<Diagnostic>(authored.diagnostics().begin(), authored.diagnostics().end()));
    Status out = c.submit_command(std::move(authored.value()), label);
    if (out.ok()) {
        out.add({Severity::Info, "LIGHT.ID_CLASH",
                 "Gave each added light that shared a script id a fresh name and id: " + renamed
                     + ". A script that named its old id now reaches only the light that kept it.",
                 {}, {}});
        if (stock_clashes != 0) out.add({Severity::Info, "LIGHT.ID_CLASH", stock_note, {}, {}});
    }
    return out;
}

const FixHandlerRegistration kLightUseBoth{PreflightFix::LightUseBoth, light_use_both_fix, FixSafety::Safe};
const KnownFixRegistration kLightInert{"LIGHT.INERT", PreflightFix::LightUseBoth, "Use Both"};

// It changes a script id a script may name, so it never joins Fix all safe.
const FixHandlerRegistration kLightFreshId{PreflightFix::LightFreshId, light_fresh_id_fix};
const KnownFixRegistration kLightIdClash{"LIGHT.ID_CLASH", PreflightFix::LightFreshId, "Give a fresh script id"};

// The fit replaces the level's probes, hand-placed ones too, so it never joins Fix all safe.
const FixHandlerRegistration kFitReflectionProbes{PreflightFix::FitReflectionProbes, fit_probes_fix};
const KnownFixRegistration kProbesCoverage{"BAKE.PROBES.*", PreflightFix::FitReflectionProbes, "Place reflection points"};

}  // namespace
}  // namespace echo::ui
