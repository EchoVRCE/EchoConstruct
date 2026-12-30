#include <ui/add_component_list.hpp>

#include <ui/inspect.hpp>
#include <ui/views.hpp>

#include <echo/codecs/emitters.hpp>

#include <algorithm>
#include <cctype>
#include <span>

namespace echo::ui {

namespace {

std::string g_mutant;

std::string lowered(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

struct Everyday {
    std::string_view type, does, words;
};
constexpr Everyday kEveryday[] = {
    {"CEventCR", "Notices when players enter or leave", "trigger zone volume touch area player"},
    {"CR15ButtonInteractCR", "Players can press it", "button push click"},
    {"CPlatformCR", "Moves along a path", "platform mover door lift elevator"},
    {"CR15BounceCR", "Bounces", "ball bouncy"},
    {"CSoundCR", "Plays a sound", "noise music audio"},
    {"CAmbientSoundCR", "Plays a background sound", "noise music audio"},
    {"CParticleEffectCR", "Shows an effect", "particles sparks smoke fire"},
    {"CDecalCR", "Puts a picture on the walls near it", "decal image poster"},
    {"CCanvasUICR", "Is a screen", "text display board score"},
    {"CR15SpawnPointCR", "Players start here", "spawn respawn"},
    {"CR15FlagBaseCR", "Counts goals", "score points goal"},
    {"CR15NetCaptureVolumeCR", "Teams capture it by staying in it", "zone point score"},
    {"CR15KillVolCR", "Knocks out players who touch it", "kill die death out"},
    {"CCheckpointCR", "Is a checkpoint", "race lap"},
    {"CR15TeamCR", "Belongs to a team", "blue orange"},
    {"CScriptCR", "Runs a script", "code graph nodes timer"},
};

struct Hint {
    std::string_view words, says;
};
constexpr Hint kHints[] = {
    {"pick up grab hold carry throw", "\"Players can pick it up\" is a switch at the top of Behaviour."},
    {"climb", "\"Players can climb it\" is a switch at the top of Behaviour."},
    {"solid wall collision block", "\"What it stops\" at the top of Behaviour makes it solid or lets things through."},
    {"push hit shove loose physics", "\"Moves when hit\" is a switch at the top of Behaviour. To push players, place a Push zone from the Library."},
    {"teleport warp", "Place a Send-back zone from the Library: it moves players who fly in to the spot you click."},
    {"glow shine light neon", "Its glow belongs to its material: Look > More. For light on the things around it, place a light."},
    {"break destroy shatter smash", "The game has no objects that break. A script can hide an object when something happens, which looks close."},
};

}  // namespace

const std::vector<AddableComponent>& addable_components() {
    static const std::vector<AddableComponent> list = [] {
        std::vector<AddableComponent> out;
        for (const codecs::CrEmitter& emitter : codecs::cr_emitters()) {
            model::ComponentInstance probe;
            probe.system = emitter.system;
            const inspect::ComponentEditor* editor = inspect::editor_for(emitter.system);
            const std::string title = editor != nullptr ? std::string(editor->title) : component_display_name(probe);
            std::string_view type = emitter.type_name;
            if (type.ends_with("Win10")) type.remove_suffix(5);
            const auto row = std::ranges::find(kEveryday, type, &Everyday::type);
            if (row == std::end(kEveryday)) {
                out.push_back({title, lowered(title), emitter.system});
            } else {
                out.push_back({std::string(row->does), lowered(row->does) + " " + std::string(row->words) + " " + lowered(title), emitter.system, true});
            }
        }
        const auto order = [](const AddableComponent& c) {
            const auto row = std::ranges::find(kEveryday, std::string_view(c.name), &Everyday::does);
            return std::pair(c.everyday ? row - kEveryday : std::ssize(kEveryday), std::string_view(c.name));
        };
        std::ranges::sort(out, {}, order);
        return out;
    }();
    return list;
}

std::string_view behaviour_hint(std::string_view filter_lower) {
    if (filter_lower.size() < 3) return {};
    for (const Hint& hint : kHints) {
        for (std::size_t at = hint.words.find(filter_lower); at != std::string_view::npos; at = hint.words.find(filter_lower, at + 1))
            if (at == 0 || hint.words[at - 1] == ' ') return hint.says;
    }
    return {};
}

std::vector<AddComponentSection> add_component_sections(std::string_view filter_lower) {
    const bool fold = g_mutant != "no-fold";
    const bool hide_engine = g_mutant == "hide-engine";
    const bool searching = !filter_lower.empty();
    std::vector<AddComponentSection> sections(2);
    AddComponentSection& everyday = sections.front();
    everyday.title = "What it does";
    AddComponentSection& engine = sections.back();
    engine.title = std::string(kEnginePartsTitle);
    engine.engine_parts = true;
    engine.starts_open = searching;

    for (const AddableComponent& item : addable_components()) {
        if (searching && item.lower.find(filter_lower) == std::string::npos) continue;
        if (item.everyday || !fold) everyday.items.push_back(&item);
        else if (!hide_engine) engine.items.push_back(&item);
    }

    std::erase_if(sections, [&](const AddComponentSection& section) {
        if (section.engine_parts) return !fold || hide_engine || (searching && section.items.empty());
        return section.items.empty();
    });
    return sections;
}

void set_addcomp_mutant(std::string_view mutant) { g_mutant = std::string(mutant); }

}  // namespace echo::ui
