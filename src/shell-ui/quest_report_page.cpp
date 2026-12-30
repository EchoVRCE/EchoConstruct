#include <ui/quest_report_page.hpp>

#include <algorithm>
#include <charconv>
#include <map>
#include <optional>
#include <set>

#include <echo/document-model/minted_name.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/quest/merge_report.hpp>
#include <echo/quest/missing_scripts.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/rules.hpp>
#include <echo/quest/steps_script.hpp>
#include <ui/audio_parts.hpp>
#include <ui/names.hpp>
#include <ui/object_names.hpp>

namespace echo::ui {
namespace {

using quest::ConversionEntry;
using Target = QuestPageItem::Target;
using enum QuestShelf;

const u64             kSpotTriangles = quest::MergeOptions{}.cell_triangle_target;
constexpr std::size_t kNamed = 3;
constexpr std::string_view kNoBumps = "no bumps on Quest";   // steps_material.cpp ends a reason so
constexpr std::string_view kNoOnlineCopy = "an online map brings no copy of a game material";   // and emit_quest.cpp one so

std::string grouped(u64 value) {
    std::string out = std::to_string(value);
    for (std::size_t at = out.size(); at > 3; at -= 3) out.insert(at - 3, 1, ',');
    return out;
}

std::string thousands(u64 value) { return value < 1000 ? std::to_string(value) : grouped((value + 500) / 1000 * 1000); }

std::string megabytes(u64 bytes) { return grouped((bytes + (1u << 19)) >> 20) + " MB"; }

std::string counted(std::size_t n, std::string_view one, std::string_view many) { return grouped(n) + " " + std::string(n == 1 ? one : many); }

// The game files end a name in what the file is for: "Wall splash dcl ems" is that splash's glow.
std::string without_file_words(std::string name) {
    for (const std::string_view prefix : {"Pfx ", "Fx "})
        if (name.starts_with(prefix) && name.size() > prefix.size()) {
            name.erase(0, prefix.size());
            if (name[0] >= 'a' && name[0] <= 'z') name[0] = static_cast<char>(name[0] - 'a' + 'A');
            break;
        }
    bool glow = false;
    for (std::size_t space = name.rfind(' '); space != std::string::npos; space = name.rfind(' ')) {
        const std::string_view word = std::string_view(name).substr(space + 1);
        const bool             lod = name.ends_with(" lod " + std::string(word));
        if (!lod && word != "clr" && word != "cmp" && word != "ems" && word != "dcl" && word != "lod" && word != "bake" && word != "lowspec") break;
        glow |= word == "ems";
        name.resize(space);
    }
    return glow ? name + " (glow)" : name;
}

// A name as a person reads it; empty when nobody knows one.
std::string shown(std::string name) {
    if (name.starts_with('~')) name.erase(0, 1);
    if (name.empty() || name.starts_with("unnamed ") || has_id_token(name)) return {};
    if (name.find('_') != std::string::npos) name = plain_object_name(name);
    const std::size_t comma = name.find(", ");
    if (comma == std::string::npos) return without_file_words(std::move(name));
    return without_file_words(name.substr(0, comma)) + " (" + name.substr(comma + 2) + ")";   // names stand in lists with commas
}

std::string asset_name(u64 id) { return id == 0 ? std::string() : shown(foundation::id_name(id, foundation::IdKind::Asset)); }
std::string subject_name(const ConversionEntry& e) { return shown(persistence::shown_actor_name(e.subject)); }

// "CR15NetDynamicCoverCR" is "dynamic cover".
std::string part_name(std::string_view type) {
    for (const std::string_view prefix : {"CR15Net", "CR15", "C"})
        if (type.starts_with(prefix)) {
            type.remove_prefix(prefix.size());
            break;
        }
    if (type.ends_with("CR")) type.remove_suffix(2);
    std::string out = plain_object_name(type);
    if (!out.empty() && out[0] >= 'A' && out[0] <= 'Z') out[0] = static_cast<char>(out[0] - 'A' + 'a');
    return out;
}

u64 leading_number(std::string_view text) {
    u64 value = 0;
    std::from_chars(text.data(), text.data() + text.size(), value);
    return value;
}

class PageBuilder {
public:
    PageBuilder(const quest::ConversionReport& report, u64 file_bytes) : report_(report), file_bytes_(file_bytes) {}

    QuestReportPage build() {
        for (const Diagnostic& stop : report_.hard_stops()) page_.stops.push_back(stop.message);
        walk_only_ = std::ranges::any_of(report_.entries(), [](const ConversionEntry& e) { return e.rule == "QS.F4.COMBAT_WALK_ONLY"; });
        add_fit();
        add_scripts();
        for (const ConversionEntry& e : report_.entries()) add_entry(e);
        add_lights();
        add_levels();
        add_unchanged();
        std::erase_if(page_.lines, [](const QuestPageLine& line) { return line.count == 0; });
        std::ranges::stable_sort(page_.lines, {}, &QuestPageLine::shelf);
        return std::move(page_);
    }

private:
    struct Group {
        std::string_view one, many;   // after the count; `one` empty: the sentence has no count
        std::string_view advice;
        QuestShelf       shelf{};
    };

    // Counts `key` once in the group's line, and lists it when it has a name.
    void add(const Group& group, const std::pair<u64, std::string>& key, QuestPageItem item) {
        auto line = std::ranges::find(groups_, group.many, &std::pair<std::string_view, std::size_t>::first);
        if (line == groups_.end()) {
            page_.lines.push_back({group.shelf, {}, std::string(group.advice), {}, 0});
            line = groups_.insert(groups_.end(), {group.many, page_.lines.size() - 1});
        }
        if (!seen_.emplace(line->second, key).second) return;
        QuestPageLine& to = page_.lines[line->second];
        ++to.count;
        to.text = group.one.empty() ? std::string(group.many) : counted(to.count, group.one, group.many);
        if (!item.text.empty()) to.items.push_back(std::move(item));
    }
    void add_asset(const Group& group, const ConversionEntry& e, Target target = Target::None) {
        std::string name = asset_name(e.name);
        if (name.empty()) name = subject_name(e);
        add(group, {e.name, {}}, {std::move(name), target, e.name});
    }
    void add_subject(const Group& group, const ConversionEntry& e) {
        add(group, {e.actor, e.subject}, {subject_name(e), e.actor != 0 ? Target::Object : Target::None, e.actor});
    }
    void add_line(QuestShelf shelf, std::string text, std::string advice = {}, std::vector<QuestPageItem> items = {}) {
        const std::size_t count = std::max<std::size_t>(items.size(), 1);
        page_.lines.push_back({shelf, std::move(text), std::move(advice), std::move(items), count});
    }

    void add_fit() {
        const std::optional<quest::QuestMapWeight>& weight = report_.map_weight();
        if (!page_.stops.empty()) page_.verdict = "No Quest file was made.";
        if (!page_.stops.empty() || !weight) return;
        page_.fits = weight->fits();
        page_.verdict = walk_only_   ? "Combat maps on Quest are not finished, and only one has run on a headset so far."
                        : page_.fits ? "It should fit on a headset: it needs no more memory than the Quest game's own levels."
                                     : "It may not load: it needs more memory than any level of the Quest game.";
        std::string memory = "Pictures and models: " + megabytes(weight->memory) + " of memory. The game's heaviest level, " + sound_level_name(weight->limit_level) + ", uses "
                               + megabytes(weight->memory_limit) + ".";
        if (!page_.fits && weight->keeps_full_size) memory += " Turn off Keep full size pictures and export again.";
        else if (!page_.fits) memory += " Use fewer or smaller pictures and models, then export again.";
        page_.fit.push_back({std::move(memory), !page_.fits});
        if (weight->spot_triangles != 0) {
            const bool over = weight->spot_triangles >= kSpotTriangles + 1000;   // 200,085 reads 200,000 here
            page_.fit.push_back({"Busiest spot: " + thousands(weight->spot_triangles) + " triangles. "
                                     + (over ? "It may stutter there: spread the objects out until it is under " : "It runs smoothly up to about ") + grouped(kSpotTriangles) + ".",
                                 over});
        }
        page_.fit.push_back({"Whole map: " + thousands(weight->triangles) + " triangles; the game's own levels have up to " + thousands(weight->stock_triangles)
                                 + ". More is fine, because the headset skips rooms you can't see.",
                             false});
        if (file_bytes_ != 0) page_.fit.push_back({"File: " + megabytes(file_bytes_) + " to put on the headset.", false});
    }

    void add_scripts() {
        std::set<std::string> effects;
        for (const ConversionEntry& e : report_.entries()) {
            if (e.rule != "QS.F4.SCRIPT_MISSING") continue;
            const std::string effect = e.original.substr(0, e.original.rfind(':'));
            for (std::size_t at = 0; at < e.reason.size();) {
                const std::size_t end = std::min(e.reason.find(", ", at), e.reason.size());
                const std::string name = e.reason.substr(at, end - at);
                at = end + 2;
                const std::vector<u64> scripts = quest::missing_scripts_called(name);
                missing_[walk_only_ ? std::string() : effect].push_back({name, scripts.empty() ? Target::None : Target::Script, scripts.empty() ? 0 : scripts.front()});
            }
        }
        for (auto& [effect, items] : missing_) {
            const auto same = [](const QuestPageItem& a, const QuestPageItem& b) { return a.text == b.text; };
            std::ranges::sort(items, {}, &QuestPageItem::text);
            items.erase(std::unique(items.begin(), items.end(), same), items.end());
        }
        if (walk_only_) {
            std::vector<QuestPageItem> all = missing_.empty() ? std::vector<QuestPageItem>{} : std::move(missing_.begin()->second);
            const std::size_t count = all.size();
            add_line(Missing, "There is no combat match: no guns, no score" + (count == 0 ? "" : ", and " + counted(count, "more thing does", "more things do") + " nothing"),
                     "The Quest game has no combat scripts. For a match, export for PC.", std::move(all));
            return;
        }
        for (auto& [effect, items] : missing_)
            add_line(Missing, effect, "This works on PC only.", std::move(items));
    }

    void add_entry(const ConversionEntry& e) {
        const std::string_view rule = e.rule;
        if (e.step == quest::Step::Override) return add_override(e);
        if (rule == "QS.TYPE.PC_ONLY") return add_pc_only(e);
        if (rule == "QS.MAT.NEAREST" || rule == "QS.MAT.FALLBACK") return add_material(e);
        if (rule == "QS.F2.ENGINE_ABSENT" || rule == "QS.F2.PC_ONLY" || rule == "QS.F3.NEEDS_NEVR") return add_part(e);
        if (rule == "QS.F4.SCRIPT_DROPPED") {
            if (quest::is_known_missing_script(e.name)) return;   // add_scripts names it by what it does
            return add({"thing of yours is left out on Quest", "things of yours are left out on Quest", "The Quest map runs without them.", Missing},
                       {e.name, e.original}, {shown(e.original), Target::None, e.name});
        }
        if (rule == "QS.CARRY.UNREADABLE") {
            if (e.reason == "they do not hold it") return;   // the PC game lists it but never shipped it either
            return add_asset({"game file could not be read", "game files could not be read", "Check the PC game's files, then export again.", Missing}, e);
        }
        if (rule == "QS.FX.LIGHTS_REDUCED") lights_before_ += leading_number(e.original), lights_after_ += leading_number(e.replacement);
        if (rule == "QS.FX.REDUCED" && e.original.ends_with("light shafts")) blocks_before_ += leading_number(e.original), blocks_after_ += leading_number(e.replacement);

        struct Row {
            std::string_view rule;
            Group            group;
            bool             asset{};
        };
        static constexpr Row kRows[] = {
            {"QS.AUDIO.SILENT", {"set of sounds is silent", "sets of sounds are silent", "The Quest game does not have them. Pick other sounds where you miss them.", Missing}, true},
            {"QS.PARTICLE.DROPPED", {"particle effect does not show", "particle effects do not show", kNoParticles, Missing}, true},
            {"QS.TEX.UNREADABLE", {"picture could not be converted", "pictures could not be converted", "A plain picture stands in. Save it as PNG and import it again.", Missing}, true},
            {"QS.TEX.OVERRIDE_DROPPED", {"object loses its own picture", "objects lose their own picture", "Quest cannot swap this one. Give the object its own material instead.", Missing}, false},
            {"QS.F15.FAMILY_PC_ONLY", {"room of the map is left out", "rooms of the map are left out", "Its PC version failed. Fix that, then export again.", Missing}, false},
            {"QS.F15.RULES_PC_ONLY", {"changed rules file works on PC only", "changed rules files work on PC only", "The headset plays by the game's own rules there.", Missing}, true},
            {"QS.F4.SCRIPT_MODULE", {"", "Scripts on Quest are new", "Tell us if something doesn't work.", Different}, false},
            {"QS.F4.SCRIPT_TIMED_OUT", {"script of the game ran out of time", "scripts of the game ran out of time", "Your PC was too busy to finish them, so Quest runs without them or without your changes to them. Export again.", Missing}, true},
            {"QS.F4.EDIT_PC_ONLY", {"script change is left out on Quest", "script changes are left out on Quest", "On Quest these scripts run as the game made them.", Different}, true},
            {"QS.TEX.BELOW_GATE", {"picture loses fine detail", "pictures lose fine detail", "Quest pictures are compressed more than on PC. Look at them on a headset.", Different}, true},
            {"QS.PARTICLE.REDUCED", {"effect is weaker", "effects are weaker", "Quest levels use fewer live effects.", Different}, true},
            {"QS.TEX.OVERRIDE_REDUCED", {"picture swap is simpler", "picture swaps are simpler", "Quest levels use simpler ones.", Different}, false},
            {"QS.AUDIO.NEAREST_BANK", {"set of sounds is a close match", "sets of sounds are a close match", "Quest does not have the exact ones. Listen to them on a headset.", Different}, true},
            {"QS.AUDIO.PROJECT_BUS", {"", "Your own sounds may be louder or quieter", "Quest mixes them in another place than PC. Listen to them on a headset.", Different}, false},
            {"QS.F15.STOCK_REPLACED", {"", "On the headset this map takes the place of a level of the game", "Every match on that level plays your map until you restore the original game.", Different}, false},
            {"QS.MERGE.DISCARDED", {"", "Objects were not joined together, so the map may run slowly", "Try the map on a headset before you share it.", Different}, false},
        };
        if (const auto row = std::ranges::find(kRows, rule, &Row::rule); row != std::end(kRows)) row->asset ? add_asset(row->group, e) : add_subject(row->group, e);
    }

    static constexpr std::string_view kNoParticles = "The Quest game shows no smoke, sparks or dust. A glowing object can take their place.";

    void add_override(const ConversionEntry& e) {
        if (e.rule == "QS.OVERRIDE.MISSING_ACTOR") return add({"Quest setting is for an object that is gone", "Quest settings are for objects that are gone", {}, Normal}, {e.actor, e.subject}, {});
        add({"Quest setting of yours was used", "Quest settings of yours were used", {}, Normal}, {e.actor, e.rule + e.subject},
            {subject_name(e), e.actor != 0 ? Target::Object : Target::None, e.actor});
    }

    void add_pc_only(const ConversionEntry& e) {
        if (e.original == "CGParticleGraphResource") return;   // part of its particle effect
        if (e.original == "CGParticleEffectResource") return add_asset({"particle effect does not show", "particle effects do not show", kNoParticles, Missing}, e);
        if (e.original == "CDecalCR") return add({"", "Decals do not show", "Quest turns off pictures laid over walls and floors. Put the picture on the wall itself, or on a thin object.", Missing}, {}, {});
        add_part(e);
    }

    void add_part(const ConversionEntry& e) {
        if (e.rule == "QS.F3.NEEDS_NEVR" && walk_only_) return;   // the match line says it
        std::string name = part_name(e.original);
        add({"kind of object part does nothing", "kinds of object parts do nothing", "The Quest game cannot run them, so they are left out there.", Missing}, {0, e.original}, {std::move(name)});
    }

    void add_material(const ConversionEntry& e) {
        if (e.reason.find(kNoBumps) != std::string::npos)
            add({"material looks flatter", "materials look flatter", "The Quest game draws no bumps or scratches on surfaces. That is the same in its own levels.", Different}, {e.name, {}}, {});
        if (e.rule == "QS.MAT.NEAREST" && !e.reason.starts_with("lost")) return;
        if (e.reason.ends_with(kNoOnlineCopy))
            return add_asset({"material keeps the Quest game's older look", "materials keep the Quest game's older look",
                              "An online map cannot bring copies of the game's own materials. A map you export to your own headset shows them closer to PC.", Different}, e, Target::Material);
        const Group group{"material looks plainer", "materials look plainer", "Quest has no exact match, so a part of the look, such as a glow, is lost. Where it matters, use another material.", Different};
        if (e.actor != 0) add_subject(group, e);
        else add_asset(group, e, Target::Material);
    }

    void add_lights() {
        if (lights_before_ != 0)
            add_line(Different, lights_after_ == lights_before_ ? counted(lights_before_, "live light is", "live lights are") + " dimmer"
                                                                : grouped(lights_before_) + " live lights became " + grouped(lights_after_) + ", and dimmer",
                     "The headset can't run more. The light already baked into the map stays as it is.");
        if (blocks_after_ < blocks_before_)
            add_line(Different, grouped(blocks_before_) + " soft light blocks became " + grouped(blocks_after_), "The headset draws fewer of them, as in the game's own levels.");
    }

    void add_levels() {
        std::vector<quest::TextureStep> pictures;
        std::vector<QuestPageItem>      joined, separate;
        std::size_t                     simpler = 0, relit = 0, meshes = 0;
        for (const auto& level : report_.summaries()) {
            pictures.insert(pictures.end(), level->textures.begin(), level->textures.end());
            simpler += level->lost_detail;
            relit += level->relit;
            meshes += level->merged.size();
            if (!level->not_merged.empty()) continue;
            for (const quest::QuestMergedMesh& mesh : level->merged)
                for (const quest::QuestMapObject& o : mesh.objects) joined.push_back({o.name, Target::Object, o.actor});
            for (const quest::QuestSeparateObject& o : level->separate)
                separate.push_back({o.object.name + ": " + quest::kept_reason_text(o), Target::Object, o.object.actor});
        }
        if (!pictures.empty()) {
            std::ranges::sort(pictures, std::ranges::greater{}, [](const quest::TextureStep& t) { return std::pair(t.from_bytes - std::min(t.from_bytes, t.to_bytes), t.key); });
            const Group group{"picture is less sharp", "pictures are less sharp", "Made smaller to fit the headset. To keep one sharp, open this list in the Export window and press Keep full size.", Different};
            for (const quest::TextureStep& t : pictures) add(group, {t.key.second, {}}, {shown(t.name), Target::Picture, t.key.second});
        }
        if (simpler != 0)
            add_line(Different, counted(simpler, "object has a simpler shape", "objects have simpler shapes"),
                     "That keeps the busiest spot smooth. To keep an object as it is, tick Keep separate on Quest in Details.");
        if (relit != 0)
            add_line(Different, counted(relit, "object without baked light may look slightly brighter or darker", "objects without baked light may look slightly brighter or darker"),
                     "At most about 40% brighter or 30% darker. Joined objects share one light, and the editor leaves an object separate where that would show more.");
        const auto by_object = [](const QuestPageItem& a, const QuestPageItem& b) { return a.id < b.id; };
        std::ranges::stable_sort(joined, by_object);   // one with several materials is part of several meshes
        joined.erase(std::unique(joined.begin(), joined.end(), [](const QuestPageItem& a, const QuestPageItem& b) { return a.id == b.id; }), joined.end());
        if (!joined.empty()) {
            const std::string text = counted(joined.size(), "object", "objects") + " that never move are drawn as " + grouped(meshes) + ", which is faster";
            add_line(Normal, text, {}, std::move(joined));
        }
        if (!separate.empty()) {
            const std::string text = counted(separate.size(), "object stays", "objects stay") + " separate, because they move, change or match no other";
            add_line(Normal, text, {}, std::move(separate));
        }
    }

    // What the headset gets as the PC has it.
    void add_unchanged() {
        std::set<u64> models, collision, screens, animations, materials, unused;
        for (const ConversionEntry& e : report_.entries()) {
            if (e.rule == "QS.TEX.UNUSED") unused.insert(e.name);
            if (e.rule == "QS.MAT.NEAREST" && !e.reason.starts_with("lost") && e.reason.find(kNoBumps) == std::string::npos) materials.insert(e.name);
            if (!e.unverified && e.rule != "QS.KEEP_PC_ROW" && e.rule != "QS.ANIM.CARRY_PC") continue;
            if (e.family == "F5") models.insert(e.name);
            else if (e.family == "F11") collision.insert(e.name);
            else if (e.family == "F12") screens.insert(e.name);
            else if (e.family == "F14") animations.insert(e.name);
        }
        if (!materials.empty()) add_line(Normal, counted(materials.size(), "material uses", "materials use") + " the Quest game's own way of drawing and keep their pictures");
        if (!unused.empty()) add_line(Normal, counted(unused.size(), "picture is", "pictures are") + " left out because nothing on the Quest map shows them");
        std::string kept;
        const auto  say = [&](const std::set<u64>& what, std::string_view one, std::string_view many) {
            if (!what.empty()) kept += (kept.empty() ? "" : ", ") + counted(what.size(), one, many);
        };
        say(models, "model", "models");
        say(collision, "collision shape", "collision shapes");
        say(screens, "screen", "screens");
        say(animations, "animation", "animations");
        if (!kept.empty()) add_line(Normal, "Kept as on PC: " + kept + ". Look at the map on a headset once before you share it");
    }

    const quest::ConversionReport&                             report_;
    u64                                                        file_bytes_;
    bool                                                       walk_only_{};
    u64                                                        lights_before_{}, lights_after_{}, blocks_before_{}, blocks_after_{};
    std::map<std::string, std::vector<QuestPageItem>>          missing_;   // by effect
    std::vector<std::pair<std::string_view, std::size_t>>      groups_;    // a group's `many` and its line
    std::set<std::pair<std::size_t, std::pair<u64, std::string>>> seen_;
    QuestReportPage                                            page_;
};

}  // namespace

std::string_view quest_shelf_title(QuestShelf shelf) noexcept {
    switch (shelf) {
        case Missing: return "Missing on Quest";
        case Different: return "Different on Quest";
        case Normal: return "Normal, nothing to do";
    }
    return {};
}

QuestReportPage quest_report_page(const quest::ConversionReport& report, u64 file_bytes) { return PageBuilder(report, file_bytes).build(); }

std::string quest_page_names(const QuestPageLine& line) {
    std::vector<std::string_view> names;
    for (const QuestPageItem& item : line.items)
        if (names.size() < kNamed && std::ranges::find(names, item.text) == names.end()) names.push_back(item.text);
    if (names.empty()) return {};
    std::string       out;
    const std::size_t more = line.count - std::min(line.count, names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i != 0) out += more == 0 && i + 1 == names.size() ? " and " : ", ";
        out += names[i];
    }
    if (more != 0) out += " and " + grouped(more) + " more";
    return out;
}

std::string quest_report_text(const QuestReportPage& page, std::string_view map) {
    std::string out = "# " + std::string(map) + " on Quest\n\n" + page.verdict + "\n\n";
    for (const std::string& stop : page.stops) out += "- " + stop + "\n";
    for (const QuestFitLine& line : page.fit) out += "- " + line.text + "\n";
    std::optional<QuestShelf> shelf;
    for (const QuestPageLine& line : page.lines) {
        if (shelf != line.shelf) out += "\n## " + std::string(quest_shelf_title(line.shelf)) + "\n\n";
        shelf = line.shelf;
        const std::string names = line.shelf == Normal ? std::string() : quest_page_names(line);
        out += "- " + line.text + (names.empty() ? "" : ": " + names) + "." + (line.advice.empty() ? "" : " " + line.advice) + "\n";
    }
    return out + "\nThe complete technical list, for bug reports, is " + std::string(quest::kQuestReportList) + " in this folder.\n";
}

}  // namespace echo::ui
