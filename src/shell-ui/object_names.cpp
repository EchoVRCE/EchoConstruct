#include <ui/object_names.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <memory>
#include <mutex>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/minted_name.hpp>

#include <ui/views.hpp>

namespace echo::ui {
namespace {

bool digit(char c) { return c >= '0' && c <= '9'; }
char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
bool upper(char c) { return c >= 'A' && c <= 'Z'; }

template <std::size_t N>
bool one_of(std::string_view word, const std::string_view (&list)[N]) {
    return std::ranges::find(list, word) != std::end(list);
}

// Says who made it, how it is built or which file it is in, not what it is.
constexpr std::string_view kNoise[] = {"mpl", "mp", "cbt", "prp", "itt", "ui", "rig", "di", "r14", "r15", "utt", "tst", "josh", "cvnpe",
                                       "hra", "gpl", "filipk", "farfade", "nofade", "mirror", "1u", "025u", "cst", "helper", "proxy", "phys", "dsn", "robby", "actor", "glb", "inf", "pfx"};
constexpr std::string_view kLevels[] = {"dyson", "combustion", "comustion", "fission", "gauss"};
constexpr std::string_view kColours[] = {"blue", "orange", "pink", "cyan", "grey", "neutral"};
// These say by themselves that it is an effect.
constexpr std::string_view kEffectWords[] = {"effect", "smoke", "laser", "beam", "confetti", "celebration", "bubble", "glow", "glows", "steam", "sparks", "fire"};

struct Spelling {
    std::string_view engine, plain;
};
constexpr Spelling kSpellings[] = {
    {"ai", "bot"},                  {"btn", "button"},             {"amb", "ambient"},        {"sto", "store"},
    {"cll", "collision"},       {"celing", "ceiling"},          {"char", "character"},
    {"cntr", "center"},         {"cstm", "custom"},             {"echovr", "Echo VR"},
    {"mm", "matchmaking"},      {"interface", "screen"},        {"bg", "background"},
    {"bckg", "background"},     {"desc", "description"},        {"txt", "text"},
    {"ar", "assault rifle"},    {"det", "detonator"},           {"holomap", "holo map"},
    {"emi", "glow"},            {"eqp", "gear"},                {"frisbee", "disc"},
    {"gp", "grab point"},       {"gray", "grey"},               {"koth", "capture point"},
    {"lgt", "light"},           {"lightfixture", "light fixture"}, {"lowspec", "simple"},
    {"highspec", "detailed"},   {"npe", "tutorial"},            {"loc", "locator"},            {"med", "medium"},
    {"nav", "waypoint"},        {"navpt", "waypoint"},          {"netsettings", "settings"},
    {"ord", "grenade"},         {"plr", "player"},              {"red", "orange"},
    {"sm", "small"},            {"spwn", "spawn"},              {"striplight", "strip light"},
    {"tacmod", "ability"},      {"tri", "triangle"},            {"tris", "triangles"},
    {"veh", "vehicle"},         {"windowframe", "window frame"}, {"windowframes", "window frames"},
    {"windowglass", "window glass"}, {"wpn", "weapon"},         {"atttack", "attack"},
    {"bouncyball", "bouncy ball"},   {"cargobay", "cargo bay"}, {"ceilingpiece", "ceiling piece"},
    {"spawnroomfloor", "spawn room floor"}, {"spawnroomwall", "spawn room wall"},
};

// At "_", other punctuation and a capital after a small letter. "tube1" is "tube 1"; "1v1", "6x10" and "b2" stay whole.
std::vector<std::string> words_of(std::string_view name) {
    std::vector<std::string> words;
    std::string              word;
    const auto end_word = [&] {
        const std::size_t number = word.find_last_not_of("0123456789") + 1;
        if (number > 1 && number < word.size() && std::none_of(word.begin(), word.begin() + static_cast<std::ptrdiff_t>(number), digit)) {
            words.push_back(word.substr(0, number));
            word.erase(0, number);
        }
        if (!word.empty()) words.push_back(std::move(word));
        word.clear();
    };
    char before = '\0';
    for (const char c : name) {
        if (std::isalnum(static_cast<unsigned char>(c)) == 0) end_word();
        else {
            if (upper(c) && before >= 'a' && before <= 'z') end_word();
            word += lower(c);
        }
        before = c;
    }
    end_word();
    return words;
}

bool number(std::string_view word) { return !word.empty() && std::ranges::all_of(word, digit); }

// "s01b", "s10": a section of the level's file.
bool section(std::string_view word) { return word.size() >= 3 && word[0] == 's' && digit(word[1]) && digit(word[2]); }

// The words left once the level's own name and the noise are gone.
std::vector<std::string> telling_words(const std::vector<std::string>& all) {
    std::vector<std::string> kept;
    for (std::size_t i = 0; i < all.size(); ++i) {
        const std::string& word = all[i];
        // "mpl_arena_a_..." and "mpl_lobby_b_...": the level, with its letter
        if (i > 0 && (word == "arena" || word == "lobby") && (all[i - 1] == "mpl" || all[i - 1] == "cbt")) {
            if (i + 1 < all.size() && (all[i + 1] == "a" || all[i + 1] == "b" || all[i + 1] == "b2")) ++i;
            continue;
        }
        if (one_of(word, kNoise) || one_of(word, kLevels) || section(word)) continue;
        if (word == "display" && std::ranges::find(all, "interface") != all.end()) continue;   // "ui_display_..._interface"
        if (i > 0 && all[i - 1] == "gauss" && number(word)) continue;   // "mpl_cbt_gauss_02_...": a section too
        kept.push_back(word);
    }
    return kept;
}

constexpr std::string_view kEnginePrefixes[] = {"mpl_", "mp_", "prp_", "fx_", "ui_mp", "r14_", "r15_", "cbt_", "lgt_", "eqp_", "wpn_", "utt_"};

// The stored name without its map and without the "_(3)" of a copy.
std::string_view stored_base(std::string_view stored) {
    stored.remove_prefix(stored.find_last_of('/') + 1);
    const std::size_t open = stored.rfind("_(");
    if (open != std::string_view::npos && open > 0 && stored.ends_with(')') && number(stored.substr(open + 2, stored.size() - open - 3))) {
        stored = stored.substr(0, open);
    }
    return stored;
}

// What the editor files its own objects under, and the Library's word for each.
struct EditorName {
    std::string_view stored, shown;
};
constexpr EditorName kEditorNames[] = {
    {"blank_floor", "Floor"},   // a new map's own (map_templates.cpp)
    {"blank_room", "Room"},
    {"blockout_box", "Box"},
    {"blockout_ramp", "Ramp"},
    {"blockout_stairs", "Stairs"},
    {"blockout_cylinder", "Cylinder"},
    {"blockout_wedge", "Wedge"},
    {"blockout_floor", "Floor"},
    {"blockout_arch", "Arch"},
    {"trigger_volume", "Trigger zone"},
    {"kill", "Kill zone"},
    {"checkpoint", "Checkpoint"},
    {"checkpoint_scratch", "Checkpoint"},
    {"out_of_bounds_respawn", "Respawn zone"},
    {"out_of_bounds_return", "Send-back zone"},
    {"disc_reset", "Disc reset zone"},
    {"push", "Push zone"},
    {"push_path", "Push path"},
    {"player_gravity", "Gravity for players"},
    {"object_gravity", "Gravity for the disc and props"},
    {"sound_point", "Sound for scripts"},
};

bool is_engine_name(std::string_view name, const NameTable& names) {
    return std::ranges::any_of(kEnginePrefixes, [name](std::string_view prefix) { return name.starts_with(prefix); })
           || (name.find('_') != std::string_view::npos && names.knows(static_cast<u64>(rad_hash(name))));
}

std::mutex                       g_prop_titles_lock;
std::shared_ptr<const PropTitles> g_prop_titles;

std::shared_ptr<const PropTitles> prop_titles() {
    const std::scoped_lock hold(g_prop_titles_lock);
    return g_prop_titles;
}

// Says how a thing is shaped or how big it is: "Light, round", "Grips, curved short A".
constexpr std::string_view kShapes[] = {"round", "square", "angled", "curved", "straight", "tapered", "flat", "wide", "narrow", "short", "long", "small", "medium", "large", "half", "full"};

bool shapes_to_the_end(const std::vector<std::string>& words, std::size_t from) {
    return std::all_of(words.begin() + static_cast<std::ptrdiff_t>(from), words.end(), [](const std::string& word) {
        return word.size() == 1 || number(word) || one_of(word, kShapes) || one_of(word, kColours) || word == "red" || word == "gray";
    });
}

}  // namespace

bool publish_prop_titles(PropTitles titles) {
    const std::shared_ptr<const PropTitles> now = prop_titles();
    if (now != nullptr && *now == titles) return false;
    auto                   next = std::make_shared<const PropTitles>(std::move(titles));
    {
        const std::scoped_lock hold(g_prop_titles_lock);
        g_prop_titles = std::move(next);
    }
    shown_names_changed();
    return true;
}

bool names_an_effect(std::string_view engine_name) noexcept { return engine_name.starts_with("fx_"); }

std::string plain_object_name(std::string_view engine_name) {
    engine_name.remove_prefix(engine_name.find_last_of('/') + 1);
    if (const std::shared_ptr<const PropTitles> titles = prop_titles())
        if (const auto title = titles->find(engine_name); title != titles->end()) return title->second;
    return words_of_engine_name(engine_name);
}

std::string words_of_engine_name(std::string_view engine_name) {
    engine_name.remove_prefix(engine_name.find_last_of('/') + 1);
    engine_name = engine_name.substr(0, engine_name.find('~'));
    const std::vector<std::string> all = words_of(engine_name);
    std::vector<std::string>       words = telling_words(all);
    if (words.empty()) words = all;

    std::string text, colour;
    std::size_t spoken = 0;
    bool        effect = false, effect_said = false, shaped = false;
    const auto  say = [&](std::string_view word) {
        if (text == word || (word.size() > 2 && text.ends_with(word) && text[text.size() - word.size() - 1] == ' ')) return;   // "catapult_launcher"
        if (!text.empty()) text += ' ';
        text += word;
        ++spoken;
    };
    for (std::size_t i = 0; i < words.size(); ++i) {
        std::string_view word = words[i];
        const bool       counted = i + 1 < words.size() && number(words[i + 1]);
        if (word == "fx") {
            effect = true;
            continue;
        }
        if (word == "catapult") word = i + 1 < words.size() && words[i + 1] == "tube" ? "launch" : "launcher";
        else if (const auto spelling = std::ranges::find(kSpellings, word, &Spelling::engine); spelling != std::end(kSpellings)) word = spelling->plain;
        if (one_of(word, kColours)) {
            if (word == "neutral" && !colour.empty()) continue;
            colour = colour.empty() || colour == "neutral" ? std::string(word) : colour + " and " + std::string(word);
            continue;
        }
        if (number(word)) {
            word.remove_prefix(std::min(word.find_first_not_of('0'), word.size() - 1));
            say(word);
        } else if (word.size() == 3 && digit(word[0]) && word.ends_with("pt")) {
            say(std::string(1, word[0]) + " point");
        } else if (word.size() == 1 || (word.size() == 2 && digit(word[1]))) {
            const bool side = word.size() == 2 || counted;
            if (side && (word[0] == 'l' || word[0] == 'r')) say((word[0] == 'l' ? "left " : "right ") + std::string(word.substr(1)));
            else say(static_cast<char>(std::toupper(static_cast<unsigned char>(word[0]))) + std::string(word.substr(1)));
        } else {
            effect_said = effect_said || one_of(word, kEffectWords);
            if (!shaped && spoken > 0 && (word == "angled" || (one_of(word, kShapes) && shapes_to_the_end(words, i)))) {
                text += ',';
                shaped = true;
            }
            say(word);
        }
    }
    if (effect && !effect_said) say("effect");
    if (!colour.empty()) {
        if (text.empty()) text = colour;
        else if (spoken == 1) text = colour + " " + text;
        else text += ", " + colour;
    }
    if (!text.empty()) text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
    return text;
}

std::string plain_stored_name(std::string_view stored, const NameTable& names) {
    const std::string_view base = stored_base(stored);
    if (const auto own = std::ranges::find(kEditorNames, base, &EditorName::stored); own != std::end(kEditorNames)) return std::string(own->shown);
    return is_engine_name(base, names) ? plain_object_name(base) : persist::readable_actor_name(persistence::is_minted_name(stored) ? stored : base);
}

u64 own_name_number(std::string_view stored, const NameTable& names) {
    const std::string_view base = stored_base(stored);
    if (base.empty() || persistence::is_minted_name(stored) || is_engine_name(base, names)) return 0;
    const std::size_t end = stored.find_last_of('/') + 1 + base.size();
    if (end == stored.size()) return 1;
    u64 number = 0;
    std::from_chars(stored.data() + end + 2, stored.data() + stored.size() - 1, number);   // "_(3)"
    return number;
}

std::string engine_name(const model::Actor& actor, const NameTable& names) {
    if (std::string own = copy_name_base(actor, names); !own.empty()) return std::string(stored_base(own));
    const u64 model = actor_model_asset(actor);
    return model != 0 ? std::string(names.lookup(model)) : std::string();
}

NumberedName numbered_name(std::string_view label) noexcept {
    std::string_view base = label;
    const bool       bracket = base.ends_with(')');
    if (bracket) base.remove_suffix(1);
    const std::size_t digits = base.find_last_not_of("0123456789") + 1;
    const std::string_view opening = bracket ? " (" : " ";
    if (digits == base.size() || base.size() - digits > 18 || digits <= opening.size() || !base.substr(0, digits).ends_with(opening)) return {label, 0};
    u64 value = 0;
    for (const char c : base.substr(digits)) value = value * 10 + static_cast<u64>(c - '0');
    return {base.substr(0, digits - opening.size()), value};
}

std::string plain_light_name(std::string_view stored) {
    if (stored == "Directional light") return "Sunlight";
    const auto [base, value] = numbered_name(stored);
    if (base.size() == stored.size()) return std::string(stored);
    if (base == "Sun") return value == 0 ? std::string(base) : std::string(stored);
    const char* const plain = base == "Point" ? "Point light " : base == "Spot" ? "Spotlight " : base.starts_with("Directional") ? "Sunlight " : nullptr;
    return plain != nullptr ? plain + std::to_string(value) : std::string(stored);
}

bool natural_less(std::string_view a, std::string_view b) noexcept {
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (digit(a[i]) && digit(b[j])) {
            const auto run = [](std::string_view text, std::size_t& at) {
                while (at < text.size() && text[at] == '0') ++at;
                const std::size_t from = at;
                while (at < text.size() && digit(text[at])) ++at;
                return text.substr(from, at - from);
            };
            const std::string_view x = run(a, i), y = run(b, j);
            if (x.size() != y.size()) return x.size() < y.size();
            if (x != y) return x < y;
            continue;
        }
        const char x = lower(a[i++]), y = lower(b[j++]);
        if (x != y) return static_cast<unsigned char>(x) < static_cast<unsigned char>(y);
    }
    return a.size() - i < b.size() - j;
}

std::vector<std::string> telling_titles(std::span<const std::string> titles) {
    std::vector<std::string> out(titles.begin(), titles.end());
    for (std::size_t i = 0; i < titles.size(); ++i) {
        const std::string& title = titles[i];
        std::size_t        alike = 0;
        for (std::size_t k = 0; k < titles.size(); ++k) {
            if (k == i || titles[k] == title) continue;
            alike = std::max(alike, static_cast<std::size_t>(std::ranges::mismatch(title, titles[k]).in1 - title.begin()));
        }
        if (alike == 0) continue;
        std::size_t word = title.rfind(' ', alike - 1);
        if (word == std::string::npos) continue;
        const std::size_t end = std::min(title.find(' ', word + 1), title.size());
        constexpr std::size_t kTooShort = 3;   // a lone "1" says nothing: "goal 1" does
        if (end - word - 1 < kTooShort && word > 0) word = title.rfind(' ', word - 1);
        if (word != std::string::npos) out[i] = "..." + title.substr(word + 1);
    }
    return out;
}

}  // namespace echo::ui
