#include <ui/screen_kinds.hpp>
#include <ui/stock_scripts.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <cctype>
#include <iterator>
#include <optional>
#include <variant>

namespace echo::ui {
namespace {

constexpr ScreenKind kScreenKinds[] = {
    {"CCanvasUICR", "A screen that shows a UI page."},
    {"CSharedCanvasUICR", "A screen every player sees the same way."},
    {"CR15UIPage2CR", "A screen page: the widgets, layouts and objects one screen shows."},
    {"CR15UIPageCR", "A screen page: the widgets one screen shows."},
    {"CSettingsUICR", "The in-game settings screen."},
    {"CR15UISettingsCR", "The settings file a screen reads."},
    {"CR15NetUISettingsCR", "The settings file a networked screen reads."},
    {"CR15PointerInterfaceCR", "Lets the player's pointer press a screen."},
    {"CR15PointerMeshCR", "The surface a screen with buttons is drawn on, flat or curved."},
    {"CSettingsTranslatorCR", "Turns the player's settings into the values a screen reads."},
};

std::string_view without_platform(std::string_view type_name) noexcept {
    if (type_name.ends_with("Win10")) type_name.remove_suffix(5);
    return type_name;
}

bool has_ui_word(std::string_view name) noexcept {
    for (std::size_t at = name.find("UI"); at != std::string_view::npos; at = name.find("UI", at + 1)) {
        const std::size_t next = at + 2;
        if (next == name.size() || std::islower(static_cast<unsigned char>(name[next])) == 0) return true;
    }
    return false;
}

bool is_screen_component(const model::ComponentInstance& comp) noexcept {
    const registry::CrLayout* layout = registry::cr_layout_for_system(comp.system);
    return layout != nullptr && is_screen_type(layout->type_name);
}

struct ScriptColumn {
    CsNameHash      system{};
    model::FieldRef asset;
};

const std::optional<ScriptColumn>& script_column() {
    static const std::optional<ScriptColumn> column = []() -> std::optional<ScriptColumn> {
        for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
            if (e.type_name != "CScriptCRWin10") continue;
            Result<model::FieldRef> ref = model::FieldAccess::resolve(e.system, "scriptasset");
            if (!ref.has_value()) return std::nullopt;
            return ScriptColumn{e.system, ref.value()};
        }
        return std::nullopt;
    }();
    return column;
}

}  // namespace

std::span<const ScreenKind> screen_kinds() noexcept { return kScreenKinds; }

const ScreenKind* screen_kind_for(std::string_view type_name) noexcept {
    const std::string_view name = without_platform(type_name);
    const auto found = std::find_if(std::begin(kScreenKinds), std::end(kScreenKinds),
                                    [&](const ScreenKind& kind) { return kind.type_name == name; });
    return found == std::end(kScreenKinds) ? nullptr : &*found;
}

bool is_screen_type(std::string_view type_name) noexcept {
    const std::string_view name = without_platform(type_name);
    return screen_kind_for(name) != nullptr || has_ui_word(name) || name.find("Canvas") != std::string_view::npos;
}

bool is_screen_actor(const model::Actor& actor) noexcept {
    return std::any_of(actor.components.begin(), actor.components.end(), is_screen_component);
}

std::vector<ScreenScript> screen_scripts_of(const model::Actor& actor, const StockLifts& lifts) {
    std::vector<ScreenScript> out;
    const std::optional<ScriptColumn>& column = script_column();
    if (!column || !is_screen_actor(actor)) return out;
    for (const model::ComponentInstance& comp : actor.components) {
        if (comp.system != column->system) continue;
        const model::FieldValue* value = model::FieldAccess::read(comp, column->asset);
        const u64*               asset = value != nullptr ? std::get_if<u64>(&value->v) : nullptr;
        if (asset == nullptr || *asset == 0) continue;
        ScreenScript script{actor.id, *asset, false, {}};
        const auto lift = lifts.find(*asset);
        if (lift == lifts.end() || lift->second == nullptr) {
            script.pending = true;
            script.why = "its lift has not finished yet";
        } else if (lift->second->complete()) {
            script.editable = true;
        } else {
            script.why = lift->second->reason.empty() ? "its lift came out empty" : lift->second->reason;
        }
        out.push_back(std::move(script));
    }
    return out;
}

std::vector<ScreenScript> screen_scripts(const model::Document& doc, const StockLifts& lifts) {
    std::vector<ScreenScript> out;
    for (const model::Actor& actor : doc.actors) {
        std::vector<ScreenScript> scripts = screen_scripts_of(actor, lifts);
        std::move(scripts.begin(), scripts.end(), std::back_inserter(out));
    }
    return out;
}

std::string screen_script_label(const model::Document& doc, ActorId screen, u64 asset) {
    return "screen script '" + script_name_on(doc, screen, asset) + "'";
}

}  // namespace echo::ui
