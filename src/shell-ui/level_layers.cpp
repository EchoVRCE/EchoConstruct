#include <ui/level_layers.hpp>
#include <ui/share_info.hpp>
#include <echo/foundation/id_name.hpp>

#include <algorithm>
#include <iterator>
#include <cstdlib>
#include <format>

#include <echo/distribution/level_family.hpp>
#include <echo/distribution/play.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/importers/stock_level.hpp>

namespace echo::ui {

std::string_view layer_role_word(LayerRole role) noexcept {
    switch (role) {
        case LayerRole::Parent:  return "parent";
        case LayerRole::Host:    return "host";
        case LayerRole::Sibling: return "sibling";
        case LayerRole::Child:   return "sub-level";
    }
    return "layer";
}

Result<std::vector<LayerPlan>> plan_layers(u64 level_hash, std::span<const u64> loaded_children) {
    Result<dist::LevelFamily> family = dist::level_family(level_hash);
    if (!family.has_value()) return Result<std::vector<LayerPlan>>(std::vector<Diagnostic>(family.diagnostics().begin(), family.diagnostics().end()));
    const dist::LevelFamily& f = family.value();

    std::vector<LayerPlan>  plan;
    std::vector<Diagnostic> refused;
    const auto add = [&](u64 level, LayerRole role) {
        if (level == level_hash) return;
        const bool must_be_named = role == LayerRole::Child ? !layer_mutant("roster-children") : layer_mutant("named-all-roles");
        if (must_be_named && std::ranges::find(loaded_children, level) == loaded_children.end()) return;
        if (std::ranges::any_of(plan, [&](const LayerPlan& p) { return p.level == level; })) return;
        bool solve_parent = false;
        if (role == LayerRole::Parent) {
            Result<std::optional<levels::StockRole>> stock_role = dist::stock_level_role(level);
            if (!stock_role.has_value()) {
                refused.assign(stock_role.diagnostics().begin(), stock_role.diagnostics().end());
                return;
            }
            solve_parent = stock_role.value() == levels::StockRole::Parent;
        }
        plan.push_back({level, role, solve_parent});
    };
    for (u64 parent : f.parent_chain) add(parent, LayerRole::Parent);
    if (f.host) add(*f.host, LayerRole::Host);
    for (u64 sibling : f.siblings) add(sibling, LayerRole::Sibling);
    for (u64 child : stock_sublevels(level_hash)) add(child, LayerRole::Child);
    if (!refused.empty()) return Result<std::vector<LayerPlan>>(std::move(refused));
    return plan;
}

std::vector<u64> stock_sublevels(u64 level_hash) {
    const Result<dist::LevelFamily> family = dist::level_family(level_hash);
    if (!family.has_value()) return {};
    std::vector<u64> sublevels = family.value().children;
    if (!layer_mutant("host-only-sublevels")) std::ranges::copy(dist::stock_script_streams(level_hash), std::back_inserter(sublevels));
    std::ranges::sort(sublevels);
    sublevels.erase(std::ranges::unique(sublevels).begin(), sublevels.end());
    return sublevels;
}

namespace {

Diagnostic layer_note(std::string_view name, std::string why) {
    return {Severity::Warning, "UI.LAYER.NOT_LOADED", "The " + std::string(name) + " layer is not shown: " + std::move(why), std::string(name), {}};
}

}  // namespace

LayerLoad load_layers(const std::filesystem::path& corpus, std::span<const u64> game_levels, u64 level_hash,
                      std::vector<u64> loaded_children) {
    LayerLoad out;
    Result<std::vector<LayerPlan>> plan = plan_layers(level_hash, loaded_children);
    // Whole, with their name holes: a level the worker's sources lack is named at tick_layers' fill.
    for (Diagnostic d : plan.diagnostics()) {
        d.severity = Severity::Warning;
        out.notes.push_back(std::move(d));
    }
    if (!plan.has_value()) return out;

    for (const LayerPlan& p : plan.value()) {
        const std::optional<std::string> name = dist::stock_level_name(p.level);
        if (!name) {
            out.notes.push_back(layer_note(foundation::id_name(p.level, foundation::IdKind::Level), "it is not a level of level_session_roles.tsv."));
            continue;
        }
        std::string parent_name;
        if (Result<dist::LevelFamily> family = dist::level_family(p.level); family.has_value() && !family.value().parent_chain.empty()) {
            parent_name = dist::stock_level_name(family.value().parent_chain.front()).value_or(std::string{});
        }
        importers::StockLevelSource src{corpus, *name, parent_name};
        src.game_levels.assign(game_levels.begin(), game_levels.end());
        auto              doc = std::make_shared<model::Document>();
        model::CarriedSet carried;
        {
            model::CommandStack stack(*doc);
            Result<importers::ImportReport> imported = importers::import_stock_level(*doc, stack, src);
            if (!imported.has_value()) {
                const auto blocking = std::ranges::find(imported.diagnostics(), Severity::Blocking, &Diagnostic::severity);
                out.notes.push_back(layer_note(*name, blocking != imported.diagnostics().end() ? blocking->message : "its import failed."));
                continue;
            }
            carried = std::move(imported.value().carried);
        }
        out.layers.push_back({p.level, *name, p.role, std::move(doc), true, p.in_bake, std::move(carried), p.in_bake});
    }
    return out;
}

Result<std::string> hosted_play_name(const persist::ProjectSettings& settings, std::string_view map_name) {
    if (!settings.host_level_name || layer_mutant("ignore-host")) return std::string(map_name);
    if (settings.host_copy_suffix) {
        Result<HostCopyPlan> plan = host_copy_plan(settings, map_name);
        if (!plan.has_value()) return std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end());
        return std::string(map_name);
    }
    const std::string& host = *settings.host_level_name;
    if (!settings.replaces_sublevel) {
        return std::vector{Diagnostic{Severity::Blocking, "PLAY.HOST_NO_SUBLEVEL",
                                      std::string(map_name) + " is set to load inside " + host + ", but it does not say which of " + host
                                          + "'s sub-levels it replaces, so the game would never load it. Create the map again as a "
                                            "sub-level of " + host + " and choose the sub-level it replaces.",
                                      std::string(map_name), {}}};
    }
    const std::string&        sublevel = *settings.replaces_sublevel;
    Result<dist::LevelFamily> family = dist::level_family(static_cast<u64>(rad_hash(host)));
    const u64                 replaced = static_cast<u64>(rad_hash(sublevel));
    if (!family.has_value() || std::ranges::find(family.value().children, replaced) == family.value().children.end()) {
        return std::vector{Diagnostic{Severity::Blocking, "PLAY.HOST_SUBLEVEL",
                                      std::string(map_name) + " replaces " + sublevel + " inside " + host + ", but " + host
                                          + " does not load " + sublevel + " (level_session_roles.tsv), so the game would never load it.",
                                      std::string(map_name), {}}};
    }
    return sublevel;
}

Result<ExportTarget> export_target(const persist::ProjectSettings& settings, std::string_view map_name, const StockNameTest& is_stock) {
    Result<std::string> written = hosted_play_name(settings, map_name);
    if (!written.has_value()) return std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end());
    ExportTarget target{std::move(written.value()), std::nullopt, {}, {}};
    if (!is_stock(layer_mutant("ack-typed-name") ? map_name : std::string_view(target.written))) return target;
    target.replaces = target.written;
    if (settings.host_level_name) {
        const std::string& host = *settings.host_level_name;
        target.warning = std::string(map_name) + " replaces the stock level " + target.written + " inside " + host + ": whenever "
                         + host + " loads, everyone who installs this map gets " + std::string(map_name) + " in place of "
                         + target.written + ".";
        target.ack_label = "I understand: this replaces stock " + target.written + " inside " + host;
    } else {
        target.warning = dist::replaces_stock_warning(target.written, dist::stock_level_scope(target.written));
        target.ack_label = "I understand: replace " + target.written;
    }
    return target;
}

std::string stock_replacement_message(const ExportTarget& target, bool play) {
    if (!target.replaces || layer_mutant("silent-stock")) return {};
    if (play) {
        return "Play loads this map in place of the stock level " + *target.replaces
               + " for this test launch only: the test copy goes to maps\\.testmap, and the installed " + *target.replaces
               + " is unchanged.";
    }
    return "Export replaces the stock level " + *target.replaces + ". " + target.warning
           + " A game server that reads this map's server file from a folder takes it only when its host allows it with --stock-map."
           + (is_social_lobby(*target.replaces) ? "\n\n" + std::string(kLobbyOnlyForYou) : std::string());
}

std::string stock_copy_name(const persist::ProjectSettings& settings, const ExportTarget& target, const StockNameTest& is_stock) {
    if (!target.replaces || settings.host_level_name) return {};
    const std::string base = target.replaces->substr(0, 56);   // "_copy99" still fits the 63-character map name
    for (int n = 1; n < 100; ++n) {
        std::string name = base + "_copy" + (n == 1 ? std::string() : std::to_string(n));
        if (!is_stock(name)) return name;
    }
    return {};
}

std::string host_copy_name(std::string_view stock, std::string_view suffix) {
    return std::string(stock) + std::string(suffix);
}

Result<HostCopyPlan> host_copy_plan(const persist::ProjectSettings& settings, std::string_view map_name) {
    const auto refuse = [&](std::string code, std::string message) {
        return Result<HostCopyPlan>(std::vector{Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::string(map_name), {}}});
    };
    if (!settings.host_level_name || !settings.replaces_sublevel || !settings.host_copy_suffix) {
        return refuse("PLAY.HOST_COPY_UNSET", std::string(map_name) + " is not set to load inside a custom copy of a stock host.");
    }
    const std::string& host = *settings.host_level_name;
    const std::string& replaced = *settings.replaces_sublevel;
    const std::string& suffix = *settings.host_copy_suffix;
    Result<dist::LevelFamily> family = dist::level_family(static_cast<u64>(rad_hash(host)));
    const u64                 replaced_hash = static_cast<u64>(rad_hash(replaced));
    if (!family.has_value() || std::ranges::find(family.value().children, replaced_hash) == family.value().children.end()) {
        return refuse("PLAY.HOST_SUBLEVEL", std::string(map_name) + " stands in for " + replaced + " inside a copy of " + host + ", but "
                                                + host + " does not load " + replaced + " (level_session_roles.tsv).");
    }
    HostCopyPlan plan{host, host_copy_name(host, suffix), {}, {}};
    plan.renames.emplace_back(host, plan.host_copy);
    plan.renames.emplace_back(replaced, std::string(map_name));
    for (u64 child : family.value().children) {
        if (child == replaced_hash) continue;
        std::optional<std::string> sibling = dist::stock_level_name(child);
        if (!sibling) return refuse("PLAY.HOST_COPY_SIBLING", host + " loads a sub-level the level tables do not name, so it cannot be copied.");
        plan.siblings.emplace_back(*sibling, host_copy_name(*sibling, suffix));
        plan.renames.push_back(plan.siblings.back());
    }
    for (const auto& [stock, copy] : plan.renames) {
        if (!kfclvl::is_valid_map_name(copy)) {
            return refuse("PLAY.HOST_COPY_NAME", "The copy of " + stock + " would be named " + copy + ", which is not a valid map name. "
                                                     "Choose a shorter suffix of letters, digits and underscores.");
        }
        if (dist::stock_level_name(static_cast<u64>(rad_hash(copy)))) {
            return refuse("PLAY.HOST_COPY_NAME", copy + " is one of the game's own levels, so it cannot name a custom copy. "
                                                     "Choose another suffix or map name.");
        }
        if (copy == stock) return refuse("PLAY.HOST_COPY_NAME", "A custom copy needs a name of its own; " + copy + " is the stock level's.");
    }
    for (std::size_t i = 0; i < plan.renames.size(); ++i) {
        for (std::size_t j = i + 1; j < plan.renames.size(); ++j) {
            if (plan.renames[i].second == plan.renames[j].second) {
                return refuse("PLAY.HOST_COPY_NAME", "Two levels of the copied family would both be named " + plan.renames[i].second + ".");
            }
        }
    }
    return plan;
}

std::optional<std::string> hosted_parent(std::string_view replaces) {
    Result<dist::LevelFamily> family = dist::level_family(static_cast<u64>(rad_hash(replaces)));
    if (!family.has_value() || family.value().parent_chain.empty()) return std::nullopt;
    return dist::stock_level_name(family.value().parent_chain.front());
}

std::vector<HostChoice> stock_hosts(std::span<const std::string> levels) {
    std::vector<HostChoice> out;
    for (const std::string& level : levels) {
        Result<dist::LevelFamily> family = dist::level_family(static_cast<u64>(rad_hash(level)));
        if (!family.has_value() || family.value().children.empty()) continue;
        HostChoice choice{level, {}};
        for (u64 child : family.value().children) {
            if (std::optional<std::string> name = dist::stock_level_name(child)) choice.sublevels.push_back(std::move(*name));
        }
        if (!choice.sublevels.empty()) out.push_back(std::move(choice));
    }
    return out;
}

bool layer_in_bake(const LevelLayer& layer) {
    if (layer_mutant("eye-drops-bake")) return layer.visible && layer.in_bake;
    return layer.in_bake;
}

std::vector<std::string> bake_layer_names(std::span<const LevelLayer> layers) {
    std::vector<std::string> names;
    for (const LevelLayer& layer : layers)
        if (layer_in_bake(layer)) names.push_back(layer.name);
    return names;
}

u64 bake_layer_edits(std::span<const LevelLayer> layers) {
    if (layer_mutant("layers-unhashed")) return 0;
    u64 h = 0;
    for (const LevelLayer& layer : layers) {
        if (layer.in_bake == layer.planned_in_bake) continue;
        h = (h ^ layer.level) * 0x100000001b3ull;
        h = (h ^ (layer.in_bake ? 1u : 2u)) * 0x100000001b3ull;
    }
    return h;
}

std::optional<Diagnostic> layers_loading(std::optional<LayerRequest> pending, std::string_view what) {
    if (!pending || layer_mutant("start-before-layers")) return std::nullopt;
    return Diagnostic{Severity::Blocking, "LAYERS.LOADING",
                      std::string(what) + " waits for the level's layers, which are still loading: the "
                          "lighting needs the ones it bakes with. Try again in a moment.",
                      {}, {}};
}

bool layer_mutant(std::string_view arm) {
    static const std::string planted = [] {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_LAYER_MUTANT") != 0 || !value) return std::string();
        std::string arm(value);
        std::free(value);
        return arm;
    }();
    return !planted.empty() && planted == arm;
}

}  // namespace echo::ui
