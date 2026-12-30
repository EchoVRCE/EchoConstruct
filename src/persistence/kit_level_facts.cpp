#include <echo/persistence/kit_level_facts.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/document-model/kit.hpp>

#include <echo/document-model/gameplay.hpp>
#include <echo/foundation/keys.hpp>

#include <algorithm>
#include <array>
#include <utility>

namespace echo::persist {
namespace {

// The game compares the level symbol against these four.
constexpr std::array<std::string_view, 4> kPayloadLevelNames{
    "mpl_combat_fission", "mpl_combat_gauss", "mpl_combat_pebbles", "pty_mpl_combat_pebbles"};

template <class T>
std::vector<Diagnostic> diagnostics_of(const Result<T>& r) {
    return {r.diagnostics().begin(), r.diagnostics().end()};
}

// A kit diagnostic keeps the kit's key as its handle.
Result<KitFacts> refuse(std::string code, std::string message, std::string kit_key) {
    return std::vector{Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(kit_key), {}, 0, foundation::IdKind::Kit}};
}

std::string kit_called(const kits::Kit& kit) {
    const std::optional<persistence::KitKey> key = persistence::parse_kit_key(kit.key);
    return key ? persistence::kit_shown_name(*key, &kit) : kit.key;
}

std::optional<model::StoredMode> stored_mode_of(kits::KitMode mode) {
    switch (mode) {
        case kits::KitMode::Arena: return model::StoredMode::Arena;
        case kits::KitMode::Combat: return model::StoredMode::Combat;
        case kits::KitMode::Social: return model::StoredMode::Social;
        case kits::KitMode::Any: break;
    }
    return std::nullopt;
}

std::optional<model::gameplay::Mode> gameplay_mode_of(kits::KitMode mode) {
    switch (mode) {
        case kits::KitMode::Arena: return model::gameplay::Mode::Arena;
        case kits::KitMode::Combat: return model::gameplay::Mode::Combat;
        case kits::KitMode::Social: return model::gameplay::Mode::Social;
        case kits::KitMode::Any: break;
    }
    return std::nullopt;
}

bool owners_list(const kits::Kit& kit, u64 file) {
    return std::ranges::any_of(kit.balance_owners,
                               [&](const kits::BalanceOwner& b) { return std::ranges::find(b.files, file) != b.files.end(); });
}

}  // namespace

Result<KitFacts> kit_level_facts_step(const model::Document& target, const kits::Kit& kit, const KitFactsRequest& request,
                                      std::string label) {
    const std::string current_parent(request.current_parent);
    const model::LevelToken held = current_parent.empty() ? IdentityFactory::null_token() : IdentityFactory::mint(current_parent);
    if (!(held == target.identity.parent)) {
        // Undo restores the parent by name: a wrong name here would restore a parent the level never had.
        return refuse("KIT.FACTS.PARENT_STALE",
                      "The parent level '" + current_parent + "' handed to the " + kit_called(kit) +
                          " kit is not the level's parent; reopen the level and add the kit again.",
                      kit.key);
    }
    if (kit.rules_source) {
        Result<keys::LevelDerivedKey> file = keys::map_settings(*kit.rules_source);
        if (!file.has_value()) return diagnostics_of(file);
        if (!owners_list(kit, static_cast<u64>(file.value().hash))) {
            return refuse("KIT.FACTS.RULES_SOURCE",
                          "The " + kit_called(kit) + " kit takes its rules from '" + file.value().name +
                              "', but none of its balance owners lists that file. " + std::string(echo::kits::damaged_kit_advice()),
                          kit.key);
        }
    }
    if (kit.gametype) {
        const std::optional<model::gameplay::Mode> mode = gameplay_mode_of(kit.mode);
        if (mode && model::gameplay::preset_of(*mode).gametype != *kit.gametype) {
            return refuse("KIT.FACTS.GAMETYPE",
                          "The " + kit_called(kit) + " kit names the gametype '" + *kit.gametype + "', but its mode plays as '" +
                              std::string(model::gameplay::preset_of(*mode).gametype) + "'. " + std::string(echo::kits::damaged_kit_advice()),
                          kit.key);
        }
    }
    const LevelSettings previous{target.export_name, current_parent, target.level};
    KitFacts out;
    out.next = previous;
    out.next.facts.mode = request.settled_mode;
    out.next.facts.kits.push_back(request.instance);

    const std::optional<model::StoredMode> kit_mode = stored_mode_of(kit.mode);
    const bool takes_kit_mode = kit_mode && *kit_mode == request.settled_mode;
    if (takes_kit_mode && kit.parent && *kit.parent != current_parent) {
        out.next.parent_level = *kit.parent;
        out.notes.push_back({Severity::Info, "KIT.FACTS.PARENT",
                             "The level now loads under '" + *kit.parent + "' (was " +
                                 (current_parent.empty() ? std::string("none") : "'" + current_parent + "'") + "), as the " + kit_called(kit) + " kit needs.",
                             kit.key, {}, 0, foundation::IdKind::Kit});
    }
    // The game itself picks payload by the names of its own maps; the map file's sub-mode does it for any name.
    if (takes_kit_mode && kit.required_level_name && kit.objective != "payload") {
        const std::string exported = target.export_name.empty() ? std::string(request.map_name) : target.export_name;
        if (exported != *kit.required_level_name) {
            out.next.map_name = *kit.required_level_name;
            out.notes.push_back({Severity::Warning, "KIT.FACTS.RENAMED",
                                 "The map now exports as '" + *kit.required_level_name + "' instead of '" + exported +
                                     "': the game picks the " + kit_called(kit) + " kit's rules only for a map of that name.",
                                 kit.key, {}, 0, foundation::IdKind::Kit});
        }
    }

    Result<AuthoredCommand> cmd = author_set_level_settings(out.next, previous, std::move(label));
    if (!cmd.has_value()) return diagnostics_of(cmd);
    out.cmd = std::move(cmd.value());
    return Result<KitFacts>(std::move(out));
}

}  // namespace echo::persist
