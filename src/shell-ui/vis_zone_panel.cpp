#include <ui/vis_zone_panel.hpp>

#include <echo/assembler/level_script_reach.hpp>
#include <echo/assembler/visibility_policy.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <ui/app_jobs.hpp>
#include <ui/map_copy.hpp>
#include <ui/script_export.hpp>
#include <ui/settled_work.hpp>
#include <ui/vis_rooms.hpp>

#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <random>
#include <unordered_map>
#include <utility>

namespace echo::ui {

using model::VisRuleKind;

namespace {

using model::kVisStockZoneBit;
using model::VisZoneId;

Result<persist::AuthoredCommand> refused(std::string code, std::string message) {
    return Result<persist::AuthoredCommand>(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

bool is_stock(VisZoneId id) { return (id & kVisStockZoneBit) != 0; }
u32 volume_of(VisZoneId id) { return static_cast<u32>(id & ~kVisStockZoneBit); }

model::VisStockZoneEdit& stock_edit(model::VisZoneModel& m, u32 volume) {
    const auto at = std::lower_bound(m.stock.begin(), m.stock.end(), volume, [](const model::VisStockZoneEdit& e, u32 v) { return e.volume < v; });
    if (at != m.stock.end() && at->volume == volume) return *at;
    model::VisStockZoneEdit fresh;
    fresh.volume = volume;
    return *m.stock.insert(at, std::move(fresh));
}

template <class Model>
auto* user_zone(Model& m, VisZoneId id) {
    const auto at = std::lower_bound(m.user.begin(), m.user.end(), id, [](const model::VisUserZone& z, VisZoneId v) { return z.id < v; });
    return at != m.user.end() && at->id == id ? &*at : nullptr;
}

const model::VisObjectRule* rule_of(const model::Document& doc, ActorNameHash actor) {
    const auto at = std::lower_bound(doc.vis_rules.begin(), doc.vis_rules.end(), actor,
                                     [](const model::VisObjectRule& r, ActorNameHash a) { return r.actor < a; });
    return at != doc.vis_rules.end() && at->actor == actor ? &*at : nullptr;
}

const model::VisSeesOverride* override_of(const model::VisZoneModel& m, VisZoneId from, VisZoneId to) {
    const auto at = std::lower_bound(m.sees.begin(), m.sees.end(), std::pair{from, to}, [](const model::VisSeesOverride& o, const std::pair<VisZoneId, VisZoneId>& k) {
        return o.from != k.first ? o.from < k.first : o.to < k.second;
    });
    return at != m.sees.end() && at->from == from && at->to == to ? &*at : nullptr;
}

std::string name_list(const std::vector<std::string>& names) {
    constexpr std::size_t kShown = 8;
    std::string out;
    for (std::size_t i = 0; i < names.size() && i < kShown; ++i) out += (i == 0 ? "" : ", ") + names[i];
    if (names.size() > kShown) out += " and " + std::to_string(names.size() - kShown) + " more";
    return out;
}

std::string trimmed_reason(std::string why) {
    while (!why.empty() && (why.back() == '.' || why.back() == ' ')) why.pop_back();
    return why;
}

std::string visible_from(const VisRelations& rel, ActorNameHash actor, const model::VisObjectRule* rule,
                         const std::unordered_map<VisZoneId, std::string>& names) {
    const auto zone_name = [&names](VisZoneId id) {
        const auto it = names.find(id);
        return it != names.end() ? it->second : std::string("a deleted zone");
    };
    if (rel.pending) return "Working out where it is visible from...";
    const VisRuleKind kind = rule != nullptr ? rule->kind : VisRuleKind{};
    if (!rel.why.empty()) {
        if (kind == VisRuleKind::Always) return "Visible from everywhere: it is set to always visible.";
        return "Visible from everywhere: this map has no culling to apply rules to yet (" + trimmed_reason(rel.why) + ").";
    }
    const auto room = std::ranges::lower_bound(rel.in_rooms, actor, {}, [](const auto& r) { return r.first; });
    if (rule == nullptr && room != rel.in_rooms.end() && room->first == actor) {
        std::vector<std::string> own, blind;
        std::vector<std::size_t> at;
        for (std::size_t i = 0; i < rel.zones.size(); ++i)
            if (std::ranges::find(room->second, rel.zones[i]) != room->second.end()) {
                at.push_back(i);
                own.push_back(zone_name(rel.zones[i]));
            }
        const std::size_t n = rel.zones.size();
        for (std::size_t from = 0; from < n; ++from)
            if (std::ranges::all_of(at, [&](std::size_t to) { return rel.source[from * n + to] == VisSeesSource::Override && rel.sees[from * n + to] == 0; }))
                blind.push_back(zone_name(rel.zones[from]));
        if (!blind.empty()) return "It stands in " + name_list(own) + ", which you hid from " + name_list(blind) + ", so it is not drawn from there.";
    }
    const auto it = std::lower_bound(rel.resolved.begin(), rel.resolved.end(), actor, [](const auto& r, ActorNameHash a) { return r.first < a; });
    if (it == rel.resolved.end() || it->first != actor) return "Visible from everywhere: the culling does not track this object.";
    switch (it->second) {
        case VisResolved::Baked: return "Visible from where the level's own culling showed it: it is an unchanged stock object.";
        case VisResolved::Always:
            if (kind == VisRuleKind::Always) return "Visible from everywhere: it is set to always visible.";
            if (kind == VisRuleKind::Zones) return "Visible from everywhere: its tie cannot apply (its zones are gone, or its parts cannot be placed).";
            return "Visible from everywhere: it is new, changed or moves, so Auto never hides it. Tie it to a zone to hide it like the rest.";
        case VisResolved::Zones: break;
    }
    const std::size_t n = rel.zones.size();
    std::vector<std::size_t> tie;
    std::vector<std::string> own;
    for (VisZoneId id : rule != nullptr ? rule->zones : std::vector<VisZoneId>{}) {
        const auto at = std::find(rel.zones.begin(), rel.zones.end(), id);
        if (at == rel.zones.end()) continue;
        tie.push_back(static_cast<std::size_t>(at - rel.zones.begin()));
        own.push_back(zone_name(id));
    }
    std::vector<std::string> viewers;
    for (std::size_t a = 0; a < n; ++a) {
        if (std::find(tie.begin(), tie.end(), a) != tie.end()) continue;
        if (std::any_of(tie.begin(), tie.end(), [&](std::size_t t) { return rel.sees[a * n + t] != 0; })) viewers.push_back(zone_name(rel.zones[a]));
    }
    std::string text = "Visible from: " + name_list(own) + " (its zones)";
    if (!viewers.empty()) text += ", " + name_list(viewers) + " (zones that see them)";
    return text + ", and open space outside every zone. Hidden from every other zone.";
}

}  // namespace

namespace {

struct RelationsStamp {
    const void*                 doc{};
    u64                         generation{}, graphs{};
    std::size_t                 publishes{}, side_edits{};
    bool operator==(const RelationsStamp&) const = default;
};
RelationsStamp relations_stamp(const EditorController& c) {
    const EditorController::Counters& now = c.counters();
    return {&c.document(), c.document_generation(), c.session().graphs() ? c.session().graphs()->revision() : 0, now.publishes, now.side_edits};
}

using RelationsWork = SettledWork<RelationsStamp, VisRelations>;
RelationsWork& relations_work(const RelationsStamp& stamp) {
    static RelationsWork  work;
    static RelationsStamp last;
    if (last.doc != stamp.doc || last.generation != stamp.generation) work.clear();
    last = stamp;
    return work;
}

// No future yet while the copy is being taken: SettledWork asks again.
std::future<RelationsWork::Shared> start_relations(const EditorController& c, const RelationsStamp& stamp) {
    static MapCopy copy(MapCopy::After::Dropped);
    std::shared_ptr<const model::Document> doc = copy.next(c, stamp.publishes + stamp.side_edits);
    if (doc == nullptr) return {};
    const std::shared_ptr<script::GraphStore> graphs = c.session().graphs() ? snapshot_graphs(*c.session().graphs()) : nullptr;
    return app_async([doc = std::move(doc), graphs, corpus = c.session().corpus(), map = c.session().export_map_name(),
                      catalog = script_catalog()] {
        const StockFileFetch files = vis_files(corpus, *doc, graphs.get(), map);
        std::optional<ScriptReach> scripts;
        if (vis_hides_drawn_zone(doc->vis_zones)) scripts = objects_scripts_change(*doc, graphs.get(), catalog, map, &files);
        return std::make_shared<const VisRelations>(vis_relations(*doc, &files, scripts ? &*scripts : nullptr));
    });
}

}  // namespace

std::shared_ptr<const VisRelations> vis_relations_of(const EditorController& c) {
    static const auto    pending = std::make_shared<const VisRelations>(VisRelations{.pending = true});
    const RelationsStamp stamp = relations_stamp(c);
    const auto&          relations = relations_work(stamp).tick(stamp, RelationsWork::Clock::now(), [&] { return start_relations(c, stamp); });
    return relations != nullptr ? relations : pending;
}

bool vis_relations_updating(const EditorController& c) {
    const RelationsStamp stamp = relations_stamp(c);
    return relations_work(stamp).updating(stamp);
}

std::shared_ptr<const VisRelations> vis_relations_now(const EditorController& c) {
    const RelationsStamp stamp = relations_stamp(c);
    RelationsWork&       work = relations_work(stamp);
    if (work.updating(stamp)) {
        const std::filesystem::path& corpus = c.session().corpus();
        const StockFileFetch files = vis_files(corpus, c.document(), c.session().graphs().get(), c.session().export_map_name());
        work.put(stamp, std::make_shared<const VisRelations>(vis_relations(c.document(), &files, vis_scripts_of(c).get())));
    }
    return work.last();
}

std::vector<VisZoneRow> vis_zone_rows(const model::Document& doc, std::span<const VisZoneShape> shapes) {
    std::vector<VisZoneRow> out;
    out.reserve(shapes.size());
    const model::VisZoneModel& m = doc.vis_zones;
    for (const VisZoneShape& s : shapes) {
        VisZoneRow row{s.id, s.label, s.stock, model::VisZoneMode::Baked, s.box};
        if (s.stock) {
            const auto at = std::lower_bound(m.stock.begin(), m.stock.end(), volume_of(s.id),
                                             [](const model::VisStockZoneEdit& e, u32 v) { return e.volume < v; });
            if (at != m.stock.end() && at->volume == volume_of(s.id)) row.mode = at->mode;
        } else if (const auto* z = user_zone(m, s.id)) {
            row.mode = z->mode;
        }
        out.push_back(std::move(row));
    }
    return out;
}

std::string_view vis_mode_label(model::VisZoneMode mode) noexcept {
    switch (mode) {
        case model::VisZoneMode::Baked: return "Stock culling";
        case model::VisZoneMode::Rules: return "Rules";
        case model::VisZoneMode::AllVisible: return "Show everything";
    }
    return "Rules";
}

std::string_view vis_mode_tooltip(model::VisZoneMode mode) noexcept {
    switch (mode) {
        case model::VisZoneMode::Baked: return "Unchanged stock objects stay hidden or shown as the level's own culling had them.";
        case model::VisZoneMode::Rules: return "What this zone sees (the checklist) and each object's rule decide what is drawn.";
        case model::VisZoneMode::AllVisible: return "Every object is drawn while the camera is in this zone.";
    }
    return {};
}

std::string_view vis_sees_source_label(VisSeesSource s) noexcept {
    switch (s) {
        case VisSeesSource::Self: return "self";
        case VisSeesSource::Override: return "user";
        case VisSeesSource::StockBits: return "stock";
        case VisSeesSource::Adjacent: return "adjacent";
        case VisSeesSource::Default: return "default";
        case VisSeesSource::Computed: return "behind walls";
    }
    return "default";
}

std::string_view vis_sees_source_tooltip(VisSeesSource s) noexcept {
    switch (s) {
        case VisSeesSource::Self: return "A zone always sees itself.";
        case VisSeesSource::Override: return "You set this. Reset goes back to the derived value.";
        case VisSeesSource::StockBits: return "The level's own culling says so.";
        case VisSeesSource::Adjacent: return "The zones touch or overlap, so each sees the other.";
        case VisSeesSource::Default: return "No stock evidence for this pair, so it sees by default: nothing is hidden by guesswork.";
        case VisSeesSource::Computed: return "Walls close off every straight line between these zones. Pick Sees to show it anyway.";
    }
    return {};
}

std::string_view vis_sees_reason(VisSeesSource s) noexcept {
    switch (s) {
        case VisSeesSource::Self: return "the same zone";
        case VisSeesSource::Override: return "set by you";
        case VisSeesSource::StockBits: return "from the original level";
        case VisSeesSource::Adjacent: return "touching";
        case VisSeesSource::Default: return "not sure, so it stays visible";
        case VisSeesSource::Computed: return "behind walls";
    }
    return "not sure, so it stays visible";
}

std::vector<VisSeesRow> vis_sees_rows(const model::Document& doc, const VisRelations& rel, VisZoneId from, std::span<const VisZoneRow> zones) {
    std::unordered_map<VisZoneId, std::size_t> index;
    for (std::size_t i = 0; i < rel.zones.size(); ++i) index.emplace(rel.zones[i], i);
    const std::size_t n = rel.zones.size();
    const auto from_at = index.find(from);
    std::vector<VisSeesRow> out;
    out.reserve(zones.size());
    for (const VisZoneRow& z : zones) {
        if (z.id == from) continue;
        VisSeesRow row{z.id, true, VisSeesSource::Default};
        if (const model::VisSeesOverride* o = override_of(doc.vis_zones, from, z.id)) {
            row.sees = o->state == model::VisSees::See;
            row.source = VisSeesSource::Override;
        } else if (const auto to_at = index.find(z.id); from_at != index.end() && to_at != index.end()) {
            const std::size_t k = from_at->second * n + to_at->second;
            if (rel.source[k] != VisSeesSource::Override) {
                row.sees = rel.sees[k] != 0;
                row.source = rel.source[k];
            }
        }
        out.push_back(row);
    }
    return out;
}

VisRuleView vis_rule_view(const model::Document& doc, const VisRelations& rel, std::span<const ActorNameHash> actors, std::span<const VisZoneRow> zones) {
    VisRuleView view;
    if (actors.empty()) return view;
    std::unordered_map<VisZoneId, std::string> names;
    for (const VisZoneRow& z : zones) names.emplace(z.id, z.name);
    const model::VisObjectRule* first = rule_of(doc, actors.front());
    const auto same = [first](const model::VisObjectRule* r) {
        if (first == nullptr || r == nullptr) return first == r;
        return first->kind == r->kind && first->zones == r->zones;
    };
    bool mixed = false;
    std::string text = visible_from(rel, actors.front(), first, names);
    for (std::size_t i = 1; i < actors.size(); ++i) {
        const model::VisObjectRule* r = rule_of(doc, actors[i]);
        if (!same(r)) mixed = true;
        if (!text.empty() && visible_from(rel, actors[i], r, names) != text) text.clear();
    }
    if (mixed) view.choice = VisRuleChoice::Mixed;
    else if (first == nullptr) view.choice = VisRuleChoice::Auto;
    else if (first->kind == VisRuleKind::Always) view.choice = VisRuleChoice::Always;
    else {
        view.choice = VisRuleChoice::Zones;
        view.zones = first->zones;
    }
    view.visible_from = text.empty() ? std::string("The selected objects are visible from different places: select one to see where.") : std::move(text);
    return view;
}

Result<persist::AuthoredCommand> author_vis_rule(const model::Document& doc, std::span<const ActorNameHash> actors, VisRuleChoice choice,
                                                 std::span<const VisZoneId> zones) {
    if (choice == VisRuleChoice::Mixed) return refused("VIS.RULE.INVALID", "pick Auto, Always visible or a zone to tie to");
    if (actors.empty()) return refused("VIS.RULE.INVALID", "no objects are selected");
    if (choice == VisRuleChoice::Zones && zones.empty()) return refused("VIS.RULE.INVALID", "pick at least one zone to tie to");
    std::vector<ActorNameHash> sorted(actors.begin(), actors.end());
    std::ranges::sort(sorted);
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    std::vector<persist::VisRuleChange> changes;
    changes.reserve(sorted.size());
    for (ActorNameHash a : sorted) {
        persist::VisRuleChange change{a, std::nullopt};
        if (choice == VisRuleChoice::Always) change.next = model::VisObjectRule{a, VisRuleKind::Always, {}};
        if (choice == VisRuleChoice::Zones) change.next = model::VisObjectRule{a, VisRuleKind::Zones, {zones.begin(), zones.end()}};
        changes.push_back(std::move(change));
    }
    const char* label = choice == VisRuleChoice::Auto ? "Set visibility to Auto" : choice == VisRuleChoice::Always ? "Make always visible" : "Tie to visibility zone";
    return persist::author_set_vis_rules(doc, changes, label);
}

Result<persist::AuthoredCommand> author_vis_sees(const model::Document& doc, VisZoneId from, VisZoneId to, std::optional<model::VisSees> state) {
    if (from == to) return refused("VIS.MODEL.SELF_SEES", "a zone always sees itself");
    model::VisZoneModel next = doc.vis_zones;
    const auto at = std::lower_bound(next.sees.begin(), next.sees.end(), std::pair{from, to}, [](const model::VisSeesOverride& o, const std::pair<VisZoneId, VisZoneId>& k) {
        return o.from != k.first ? o.from < k.first : o.to < k.second;
    });
    const bool present = at != next.sees.end() && at->from == from && at->to == to;
    if (state) {
        if (present) at->state = *state;
        else next.sees.insert(at, model::VisSeesOverride{from, to, *state});
    } else if (present) {
        next.sees.erase(at);
    }
    const char* label = !state ? "Reset what a zone sees" : *state == model::VisSees::See ? "Zone sees zone" : "Zone hides zone";
    return persist::author_set_vis_zones(doc, std::move(next), label);
}

Result<persist::AuthoredCommand> author_vis_zone_reset(const model::Document& doc, VisZoneId from) {
    model::VisZoneModel next = doc.vis_zones;
    if (std::erase_if(next.sees, [from](const model::VisSeesOverride& o) { return o.from == from; }) == 0)
        return refused("VIS.MODEL.NO_CHOICES", "You have not changed what this zone sees.");
    return persist::author_set_vis_zones(doc, std::move(next), "Reset what a zone sees");
}

Result<persist::AuthoredCommand> author_vis_zone_name(const model::Document& doc, VisZoneId id, std::string name) {
    model::VisZoneModel next = doc.vis_zones;
    if (is_stock(id)) {
        stock_edit(next, volume_of(id)).name = std::move(name);
    } else {
        model::VisUserZone* z = user_zone(next, id);
        if (z == nullptr) return refused("VIS.MODEL.MISSING_ZONE", "the visibility zone does not exist");
        if (name.empty()) return refused("VIS.MODEL.NAME", "a zone needs a name");
        z->name = std::move(name);
    }
    return persist::author_set_vis_zones(doc, std::move(next), "Rename visibility zone");
}

Result<persist::AuthoredCommand> author_vis_zone_mode(const model::Document& doc, std::span<const VisZoneId> ids, model::VisZoneMode mode, std::string label) {
    if (ids.empty()) return refused("VIS.MODEL.MISSING_ZONE", "no visibility zone is named");
    model::VisZoneModel next = doc.vis_zones;
    for (VisZoneId id : ids) {
        if (is_stock(id)) {
            stock_edit(next, volume_of(id)).mode = mode;
            continue;
        }
        model::VisUserZone* z = user_zone(next, id);
        if (z == nullptr) return refused("VIS.MODEL.MISSING_ZONE", "the visibility zone does not exist");
        if (mode == model::VisZoneMode::Baked) return refused("VIS.MODEL.BAKED_USER_ZONE", "only stock zones carry the level's own culling");
        z->mode = mode;
    }
    return persist::author_set_vis_zones(doc, std::move(next), std::move(label));
}

Result<persist::AuthoredCommand> author_tie_to_new_zone(const model::Document& doc, std::span<const ActorNameHash> actors, const Obb& area,
                                                        const persist::VisIdSource& ids) {
    if (actors.empty()) return refused("VIS.RULE.INVALID", "no objects to tie");
    const std::string label = "Add area as zone and tie";
    std::mt19937_64 random{std::random_device{}()};
    VisZoneId drawn = 0;
    const persist::VisIdSource recording = [&]() {
        drawn = ids ? ids() : random();
        return drawn;
    };
    Result<persist::AuthoredCommand> zone = author_new_vis_zone(doc, area, label, recording);
    if (!zone.has_value()) return zone;

    // The rules step is checked against the model the zone step leaves behind.
    model::Document after = doc;
    model::VisUserZone added;
    added.id = drawn;
    added.name = "added";
    added.box = area;
    const auto at = std::lower_bound(after.vis_zones.user.begin(), after.vis_zones.user.end(), drawn,
                                     [](const model::VisUserZone& z, VisZoneId v) { return z.id < v; });
    after.vis_zones.user.insert(at, std::move(added));
    std::vector<persist::VisRuleChange> changes;
    std::vector<ActorNameHash> sorted(actors.begin(), actors.end());
    std::ranges::sort(sorted);
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    for (ActorNameHash a : sorted) {
        model::VisObjectRule rule{a, VisRuleKind::Zones, {drawn}};
        if (const model::VisObjectRule* old = rule_of(doc, a); old != nullptr && old->kind == VisRuleKind::Zones)
            rule.zones.insert(rule.zones.end(), old->zones.begin(), old->zones.end());
        changes.push_back({a, std::move(rule)});
    }
    Result<persist::AuthoredCommand> tie = persist::author_set_vis_rules(after, changes, label);
    if (!tie.has_value()) return tie;
    std::vector<persist::AuthoredCommand> parts;
    parts.push_back(std::move(zone.value()));
    parts.push_back(std::move(tie.value()));
    return persist::author_compound(std::move(parts), label);
}

}  // namespace echo::ui
