#include <echo/persistence/edit_ops.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/document-model/kit.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/persistence/kit_insert.hpp>
#include <echo/persistence/journal_lights.hpp>
#include <echo/persistence/project.hpp>
#include <echo/persistence/patch_set.hpp>
#include <echo/persistence/resource_copy.hpp>
#include <echo/codecs/table_edits.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/doc_index.hpp>

#include "edit_journal.hpp"
#include "parked_rows.hpp"
#include <echo/persistence/scene_rows.hpp>

#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/scene_graph.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/gameplay_hosts.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/codecs/zone_frames.hpp>
#include <echo/document-model/platform_points.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <array>
#include <mutex>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <charconv>
#include <optional>
#include <set>
#include <tuple>
#include <utility>
#include <type_traits>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

namespace echo::persist {
namespace {

using model::Actor;
using model::ActorImage;
using model::ComponentInstance;
using model::Document;
using Direction = model::ActorSetCommand::Direction;
using codecs::space_patch;
using codecs::table_state;

Diagnostic blocking(const char* code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, code, std::move(message), std::move(subject), {}};
}

template <class T>
Result<T> refuse(const char* code, std::string message, std::string subject = {}) {
    return Result<T>(std::vector<Diagnostic>{blocking(code, std::move(message), std::move(subject))});
}

model::SlotKeys slot_keys() {
    return {codecs::actor_extras_system(), codecs::actor_extras_instance_name(), codecs::slot_field()};
}

bool is_actor_extras(const ComponentInstance& comp) {
    return comp.system == codecs::actor_extras_system()
        && comp.instance_name == codecs::actor_extras_instance_name();
}

u64 key(ActorNameHash nodeid) { return static_cast<u64>(nodeid); }

std::optional<u32> u32_field(const ComponentInstance& comp, FieldId field) {
    for (const auto& [id, value] : comp.fields) {
        if (id != field) continue;
        if (const u32* v = std::get_if<u32>(&value.v)) return *v;
        return std::nullopt;
    }
    return std::nullopt;
}

void set_u32_field(ComponentInstance& comp, FieldId field, u32 v);

// A row's bitmap bit and its `component_flags` bit 0 are one fact (the engine derives the bit from the flag, and
// author_cr_table refuses a row whose two seats differ), so a row entering a table takes its bit from its flags.
void seat_bitmap_bit(ComponentInstance& row) {
    if (perf::mutant("bitmap_bit_unseated") || !u32_field(row, codecs::bitmap_bit_field())) return;
    const std::optional<FieldId> flags = codecs::record_field_id(row.system, "component_flags");
    const std::optional<u32> value = flags ? u32_field(row, *flags) : std::nullopt;
    if (value) set_u32_field(row, codecs::bitmap_bit_field(), *value & 1u);
}

void set_u32_field(ComponentInstance& comp, FieldId field, u32 v) {
    model::FieldValue value;
    value.kind = registry::ValueKind::U32;
    value.v = v;
    for (auto& [id, existing] : comp.fields) {
        if (id == field) {
            existing = std::move(value);
            return;
        }
    }
    comp.fields.emplace_back(field, std::move(value));
}

// A copy is lit from the root of its copy chain: only a prop with its own row in the level's
// static-instance table has baked spans, so a copy of a copy keeps naming the prop the first copy named.
// The actor extras hold it for every copy: the export gives a copy its source's rows in the stock
// tables the model carries as bytes (assembler/carried_stage.cpp).
void record_copied_from(std::vector<ComponentInstance>& comps, ActorNameHash source) {
    const FieldId field = codecs::copied_from_field();
    for (ComponentInstance& comp : comps) {
        if (comp.system != codecs::static_instance_system() && !is_actor_extras(comp)) continue;
        if (std::any_of(comp.fields.begin(), comp.fields.end(), [&](const auto& f) { return f.first == field; })) {
            continue;
        }
        model::FieldValue value;
        value.kind = registry::ValueKind::U64;
        value.v = static_cast<u64>(source);
        comp.fields.emplace_back(field, std::move(value));
    }
}

// A nodeid from another level would name nothing here, or worse, a same-named prop placed elsewhere.
void forget_copied_from(std::vector<ComponentInstance>& comps) {
    const FieldId field = codecs::copied_from_field();
    for (ComponentInstance& comp : comps) {
        std::erase_if(comp.fields, [&](const auto& f) { return f.first == field; });
    }
}

std::optional<u32> actor_slot(const Actor& actor) {
    for (const ComponentInstance& comp : actor.components) {
        if (is_actor_extras(comp)) return u32_field(comp, codecs::slot_field());
    }
    return std::nullopt;
}

std::optional<u32> row_slot(const ComponentInstance& comp) {
    return u32_field(comp, codecs::slot_field());
}

bool is_live(const Actor& a) {
    const FieldId live_bit = codecs::actor_extra_field(codecs::ActorExtra::Bit0);
    for (const ComponentInstance& comp : a.components) {
        if (is_actor_extras(comp)) return u32_field(comp, live_bit).value_or(0) != 0;
    }
    return false;
}

bool is_live(const std::vector<ComponentInstance>& comps) {
    const FieldId live_bit = codecs::actor_extra_field(codecs::ActorExtra::Bit0);
    for (const ComponentInstance& comp : comps) {
        if (is_actor_extras(comp)) return u32_field(comp, live_bit).value_or(0) != 0;
    }
    return false;
}

// Read-only views over the Document the commands will edit, built once per authoring call.
struct Index {
    explicit Index(const Document& d) : doc(d) {
        for (const Actor& a : doc.actors) {
            by_id.emplace(static_cast<u32>(a.id), &a);
            nodeids.insert(key(a.nodeid));
            if (a.parent) children[static_cast<u32>(*a.parent)].push_back(&a);
        }
    }

    const Actor* actor(ActorId id) const {
        const auto it = by_id.find(static_cast<u32>(id));
        return it == by_id.end() ? nullptr : it->second;
    }

    void push_children(const Actor& a, std::vector<const Actor*>& out) const {
        if (auto it = children.find(static_cast<u32>(a.id)); it != children.end()) out.insert(out.end(), it->second.begin(), it->second.end());
    }

    std::optional<ActorNameHash> parent_nodeid(const Actor& a) const {
        if (!a.parent) return std::nullopt;
        const Actor* p = actor(*a.parent);
        if (p == nullptr) return std::nullopt;
        return p->nodeid;
    }

    const Document&                                         doc;
    std::unordered_map<u32, const Actor*>                   by_id;
    std::unordered_map<u32, std::vector<const Actor*>>      children;
    std::unordered_set<u64>                                 nodeids;
};

// The selection plus every descendant, each actor once, ordered by actor slot so the images read
// top to bottom the way the actor table does.
template <class View>
Result<std::vector<const Actor*>> with_subtrees(const View& index, std::span<const ActorId> ids) {
    if (ids.empty()) return refuse<std::vector<const Actor*>>("E1.EDIT.EMPTY", "Nothing is selected.");
    std::vector<const Actor*> out;
    std::unordered_set<u32>   seen;
    std::vector<const Actor*> stack;
    for (ActorId id : ids) {
        const Actor* a = index.actor(id);
        if (a == nullptr) {
            return refuse<std::vector<const Actor*>>(
                "E1.EDIT.NO_ACTOR", "The selection names an actor that is no longer in the level.");
        }
        stack.push_back(a);
    }
    while (!stack.empty()) {
        const Actor* a = stack.back();
        stack.pop_back();
        if (!seen.insert(static_cast<u32>(a->id)).second) continue;
        out.push_back(a);
        index.push_children(*a, stack);
    }
    std::stable_sort(out.begin(), out.end(), [](const Actor* x, const Actor* y) {
        const std::optional<u32> a = actor_slot(*x);
        const std::optional<u32> b = actor_slot(*y);
        if (a.has_value() != b.has_value()) return a.has_value();
        return a.value_or(0) < b.value_or(0);
    });
    return Result<std::vector<const Actor*>>(std::move(out));
}

template <class View>
ActorImage image_of(const View& index, const Actor& a) {
    ActorImage image;
    image.id = a.id;
    image.nodeid = a.nodeid;
    image.name = a.name;
    image.parent = index.parent_nodeid(a);
    image.transform = a.transform;
    image.visible = a.visible;
    image.components = a.components;
    image.scene_rows = a.scene_rows;
    image.scene_node = a.scene_node;
    return image;
}

// Replaces every Sym field naming one actor with another, so a copy points at its own subtree.
void remap_symbols(ActorImage& image, const std::unordered_map<u64, u64>& remap) {
    for (ComponentInstance& comp : image.components) {
        for (auto& entry : comp.fields) {
            auto* sym = std::get_if<Symbol64>(&entry.second.v);
            if (sym == nullptr) continue;
            if (auto it = remap.find(static_cast<u64>(*sym)); it != remap.end()) {
                *sym = static_cast<Symbol64>(it->second);
            }
        }
    }
}

// "<map>/<donor map>/lobby_b2_prop_3_(2)" -> "lobby_b2_prop_3": a copy of a copy is named after the
// original, so neither scope prefixes nor copy numbers pile up.
std::string name_base(std::string_view name, ActorNameHash nodeid) {
    if (const std::size_t slash = name.find_last_of('/'); slash != std::string_view::npos) name.remove_prefix(slash + 1);
    if (const std::size_t open = name.rfind("_("); open != std::string_view::npos && name.ends_with(')')) {
        const std::string_view digits = name.substr(open + 2, name.size() - open - 3);
        if (!digits.empty() && std::all_of(digits.begin(), digits.end(),
                                           [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; })) {
            name = name.substr(0, open);
        }
    }
    std::string base(name);
    if (base.empty()) {
        char hex[24];
        std::snprintf(hex, sizeof hex, "actor_%016llX", static_cast<unsigned long long>(nodeid));
        base = hex;
    }
    return base;
}

// The first of "<base>", "<base>_(2)", "<base>_(3)"... from `first` on (map-scoped when the project
// has a name) whose hash no actor holds. A copy starts at 2, so it never reads like its source.
bool claim(std::unordered_set<u64>& taken, u64 hash) { return taken.insert(hash).second; }

// The live index's names plus the ones this gesture has minted, so naming never walks the level.
struct LiveNames {
    const model::DocIndex&  ix;
    std::unordered_set<u64> minted;
};
bool claim(LiveNames& taken, u64 hash) { return !taken.ix.name_taken(hash) && taken.minted.insert(hash).second; }

// `next`: the number to try first; afterwards the one behind the name given.
template <class Taken>
Result<std::string> fresh_name(Taken& taken, std::string_view map_name, const std::string& base, u32& next) {
    while (next < 1'000'000) {
        const u32         n = next++;
        const std::string local = n == 1 ? base : base + "_(" + std::to_string(n) + ")";
        std::string name = local;
        if (!map_name.empty()) {
            Result<keys::MapScopedKey> scoped = keys::map_scoped(map_name, local);
            if (!scoped.has_value()) {
                return Result<std::string>(std::vector<Diagnostic>(scoped.diagnostics().begin(),
                                                                   scoped.diagnostics().end()));
            }
            name = scoped.value().name;
        }
        if (claim(taken, static_cast<u64>(rad_hash(name)))) {
            return Result<std::string>(std::move(name));
        }
    }
    return refuse<std::string>("E1.NAME.EXHAUSTED", "No free name is left for this actor.", base);
}

// The CR table type names `comps` use, once each.
std::vector<std::string_view> table_types(const std::vector<ComponentInstance>& comps) {
    std::vector<std::string_view> out;
    for (const ComponentInstance& comp : comps) {
        const codecs::CrEmitter* emitter = is_actor_extras(comp) ? nullptr : codecs::cr_emitter_for_system(comp.system);
        if (emitter != nullptr && std::ranges::find(out, emitter->type_name) == out.end()) out.push_back(emitter->type_name);
    }
    return out;
}

std::unordered_set<u64> systems_of(const std::vector<ComponentInstance>& comps) {
    std::unordered_set<u64> out;
    for (const ComponentInstance& c : comps) {
        if (!is_actor_extras(c)) out.insert(static_cast<u64>(c.system));
    }
    return out;
}

// Every key a new name could collide with: nodeids, and the hashes of actor names (which can differ
// from the nodeid on a renamed actor) in the same map-scoped key space.
std::unordered_set<u64> names_taken(const Document& doc) {
    std::unordered_set<u64> taken;
    for (const Actor& a : doc.actors) {
        taken.insert(key(a.nodeid));
        if (!a.name.empty()) taken.insert(static_cast<u64>(rad_hash(a.name)));
    }
    return taken;
}

// LOAD_CONTRACT L-21: the arena's objective wiring looks these actors up by name on load, and a
// missing one crashes the runtime with no assert. Hosts are found by component type (a goal, or
// the disc stack: A15 puts every CR15FlagCR row on a disc actor) and by the names the wiring
// looks up.
constexpr u64 kGoalSystem = 0x8B5329AB0AC01796ull;   // CR15FlagBaseCR

const std::unordered_set<u64>& host_systems() {
    static const std::unordered_set<u64> kHostSystems = {
        kGoalSystem,
        0x3DC5C3DD185587B2ull,   // CR15FlagCR, on a disc actor
        0x1875FEBBEAB23F44ull,   // CR15FrisbeeCR, the disc
    };
    return kHostSystems;
}

// Every actor with a host row in the 32 stock levels (physics_objects_tests rescans the corpus and
// fails if this drifts). Stock-ness is read from the nodeid rather than from an editor-side mark,
// so a copy stays an extra after its level is exported and imported again.
constexpr std::array<u64, 21> kStockHosts = {
    0x05E329B818A6F4B6ull, 0x0B53172E221366BDull, 0x0B53172E221671AAull, 0x14013F5F3B370A8Dull,
    0x1D2166D2C0A46B4Bull, 0x1DF6455A4E706D30ull, 0x1EAB10CDA9746112ull, 0x434A201E656B90A3ull,
    0x6C0F862952A4B42Aull, 0x7435764D2C648580ull, 0x7AF6FF1C30638391ull, 0x8800891129FDAE03ull,
    0x8825E75EEDB08B7Eull, 0x90EDEFF8B9B351BCull, 0x91A4A5864D973E76ull, 0xA5709578C67BF9B3ull,
    0xAC97EA0C677C6528ull, 0xB2321CFBC5470418ull, 0xE63C45DCB6789065ull, 0xF46506C5BE371E46ull,
    0xF56B6046A2E0C35Eull,
};

const std::unordered_set<u64>& looked_up_names() {
    static const std::unordered_set<u64> kLookedUpNames = {
        static_cast<u64>(rad_hash("blue_goal")),
        static_cast<u64>(rad_hash("orange_goal")),
        static_cast<u64>(rad_hash("game_frisbee")),
    };
    return kLookedUpNames;
}

bool is_host_row(const ComponentInstance& comp) {
    return host_systems().contains(static_cast<u64>(comp.system));
}

StockTableLookup g_stock_table_lookup;

// The tables a level lacks for `comps`, each created from the donor level's table state (else any stock
// level's, with an Info) and declared in the level's component space by the placing command, so one undo
// takes them out again.
Result<std::vector<model::BodyPatch>> table_patches(const Document& doc, const std::vector<ComponentInstance>& comps,
                                                    std::span<const model::Resource> donor_states,
                                                    const std::string& subject, CompoundTables* earlier_parts = nullptr) {
    using Patches = std::vector<model::BodyPatch>;
    Patches                 patches;
    std::vector<Symbol64>   created;
    std::vector<u64>        declared;
    std::vector<Diagnostic> notes;
    for (const ComponentInstance& comp : comps) {
        if (is_actor_extras(comp)) continue;
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(comp.system);
        if (emitter == nullptr) {
            return refuse<Patches>("E1.ADD.UNKNOWN_SYSTEM",
                                   "This object uses a component type the editor cannot export yet, so it "
                                   "cannot be placed.",
                                   subject);
        }
        const auto system_key = static_cast<Symbol64>(static_cast<u64>(comp.system));
        if (table_state(doc, emitter->type_name) != nullptr || std::ranges::find(created, system_key) != created.end()
            || (earlier_parts && std::ranges::find(earlier_parts->created, static_cast<u64>(system_key)) != earlier_parts->created.end())) {
            continue;
        }
        const codecs::ComponentSpaceKey* space_key = codecs::component_space_key(comp.system);
        if (space_key == nullptr) {
            return refuse<Patches>("E1.ADD.NO_SPACE_KEY",
                                   "This object needs " + std::string(emitter->type_name)
                                       + ", which no stock level declares, so this level cannot be given it.",
                                   subject);
        }
        const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(emitter->type_name)));
        const auto donor = std::ranges::find_if(donor_states, [&](const model::Resource& r) {
            return r.kind == model::ResourceKind::Opaque && r.name == name;
        });
        std::optional<StockTableState> stock;
        if (donor == donor_states.end() && g_stock_table_lookup) stock = g_stock_table_lookup(emitter->type_name);
        if (donor == donor_states.end() && !stock) {
            return refuse<Patches>("E1.ADD.SYSTEM_NOT_IN_LEVEL",
                                   "This object needs a kind of part that neither this level nor any game level has, so it "
                                   "cannot be placed. Place a similar object from the Library instead.",
                                   subject);
        }
        const auto& body = stock ? stock->state.body : donor->body;
        if (stock) {
            notes.push_back({Severity::Info, "E1.ADD.BROUGHT_IN",
                             "Brought a part " + subject + " needs in from " + stock->level + ", which this level did not have.",
                             subject, {}});
        }
        model::BodyPatch patch;
        patch.kind = model::ResourceKind::Opaque;
        patch.name = name;
        patch.before = body;
        patch.after = body;
        patch.creates = true;
        patches.push_back(std::move(patch));
        created.push_back(system_key);
        declared.push_back(space_key->key);
    }
    if (!declared.empty()) {
        std::vector<u64> keys = earlier_parts ? earlier_parts->declared : std::vector<u64>{};
        keys.insert(keys.end(), declared.begin(), declared.end());
        Result<std::optional<model::BodyPatch>> space = space_patch(doc, keys, {});
        if (!space.has_value()) return Result<Patches>(std::vector<Diagnostic>(space.diagnostics().begin(), space.diagnostics().end()));
        if (space.value()) patches.push_back(std::move(*space.value()));
    }
    if (earlier_parts) {
        for (const Symbol64 system : created) earlier_parts->created.push_back(static_cast<u64>(system));
        earlier_parts->declared.insert(earlier_parts->declared.end(), declared.begin(), declared.end());
    }
    Result<Patches> out(std::move(patches));
    for (Diagnostic& note : notes) out.add(std::move(note));
    return out;
}

// A command's own Info lines (a table brought in from another level) ride its result to the user.
template <typename T, typename U>
Result<T> with_notes(Result<T> result, const Result<U>& from) {
    if (!result.has_value()) return result;
    for (const Diagnostic& d : from.diagnostics()) {
        if (d.severity == Severity::Info) result.add(d);
    }
    return result;
}

// Actor-table aliases whose target is leaving: the table refuses an alias to an actor it does not
// hold (FMT.ACTOR.ALIAS), so the rows go with the actor and come back on undo.
Result<std::vector<model::BodyPatch>> alias_repair(const Document& doc,
                                                  const std::unordered_set<u64>& leaving) {
    perf::PhaseScope phase(perf::Phase::alias_repair);
    std::vector<model::BodyPatch> patches;
    const model::Resource* state = table_state(doc, codecs::actor_table_emitter().type_name);
    if (state == nullptr) return Result<std::vector<model::BodyPatch>>(std::move(patches));
    const auto* body = std::get_if<model::OpaqueBody>(&state->body);
    if (body == nullptr) return Result<std::vector<model::BodyPatch>>(std::move(patches));

    Result<codecs::ActorTable> table = codecs::actor_table_state_from_body(*body);
    if (!table.has_value()) {
        return Result<std::vector<model::BodyPatch>>(
            std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end()));
    }
    std::vector<codecs::ActorAlias>& aliases = table.value().aliases;
    const std::size_t before = aliases.size();
    std::erase_if(aliases, [&](const codecs::ActorAlias& a) {
        return leaving.contains(static_cast<u64>(a.target));
    });
    if (aliases.size() == before) return Result<std::vector<model::BodyPatch>>(std::move(patches));

    model::BodyPatch patch;
    patch.kind = state->kind;
    patch.name = state->name;
    patch.before = *body;
    patch.after = codecs::actor_table_state_body(table.value(), body->layout);
    patches.push_back(std::move(patch));
    return Result<std::vector<model::BodyPatch>>(std::move(patches));
}

std::vector<codecs::ActorAlias> actor_aliases(const Document& doc) {
    const model::Resource* state = table_state(doc, codecs::actor_table_emitter().type_name);
    const auto* body = state != nullptr ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
    if (body == nullptr) return {};
    Result<codecs::ActorTable> table = codecs::actor_table_state_from_body(*body);
    return table.has_value() ? std::move(table.value().aliases) : std::vector<codecs::ActorAlias>{};
}

// The actors the arena wiring finds by name: those holding a looked-up name, and the targets of
// the actor-table aliases that carry one (arena_a's disc is found through the game_frisbee alias).
std::unordered_set<u64> wired_actors(const Document& doc) {
    std::unordered_set<u64> out;
    for (const Actor& a : doc.actors) {
        if (looked_up_names().contains(key(a.nodeid))
            || (!a.name.empty() && looked_up_names().contains(static_cast<u64>(rad_hash(a.name))))) {
            out.insert(key(a.nodeid));
        }
    }
    for (const codecs::ActorAlias& alias : actor_aliases(doc)) {
        if (looked_up_names().contains(static_cast<u64>(alias.alias))) out.insert(static_cast<u64>(alias.target));
    }
    return out;
}

std::optional<HostStatus> host_status(const Actor& a, const std::unordered_set<u64>& wired) {
    HostStatus status;
    status.wired = wired.contains(key(a.nodeid));
    bool host = status.wired;
    for (const ComponentInstance& comp : a.components) {
        if (!is_host_row(comp)) continue;
        host = true;
        status.disc = status.disc || static_cast<u64>(comp.system) != kGoalSystem;
    }
    if (!host) return std::nullopt;
    status.required = status.wired || std::ranges::find(kStockHosts, key(a.nodeid)) != kStockHosts.end();
    return status;
}

struct SourceRow {
    u32                      slot;
    const Actor*             owner;
    const ComponentInstance* row;
};

// Row slots for copies appended after every row of one table (SG-REBUILD ruling: a duplicate moves no
// existing slot). Each copy's rows enter as one run, so an actor with several script rows keeps them
// adjacent; copies go in the order of their sources' last rows.
std::unordered_map<const ComponentInstance*, u32> slots_after_table(std::vector<SourceRow> rows, u32 first_free) {
    std::sort(rows.begin(), rows.end(), [](const SourceRow& a, const SourceRow& b) { return a.slot < b.slot; });
    std::vector<const Actor*> owners;   // by last row
    std::unordered_map<const Actor*, std::vector<const SourceRow*>> of_owner;
    std::unordered_map<const Actor*, u32> last;
    for (const SourceRow& r : rows) {
        if (of_owner[r.owner].empty()) owners.push_back(r.owner);
        of_owner[r.owner].push_back(&r);
        last[r.owner] = r.slot;
    }
    std::sort(owners.begin(), owners.end(), [&](const Actor* a, const Actor* b) { return last[a] < last[b]; });
    std::unordered_map<const ComponentInstance*, u32> out;
    u32 next = first_free;
    for (const Actor* owner : owners) {
        for (const SourceRow* r : of_owner[owner]) out[r->row] = next++;
    }
    return out;
}

// Extras copied from another placement: the second name, prefab membership and pooling belong to
// the source. They are written as the table's own "none" values, as an import of such a row reads.
// A kit member is the source's object entering another level, not a second copy, so it keeps all three
// (kit_insert rewrites the ones that name its source nodeid): the game binds some components by the
// actor's name entry (R15NetVar binds game_state only to an actor named mp_echovr_actor), and the CS
// sizes its pool from the descriptors' numpooled.
void clear_placement_extras(std::vector<ComponentInstance>& comps) {
    model::FieldValue unset_sym;
    unset_sym.kind = registry::ValueKind::Sym;
    unset_sym.v = static_cast<Symbol64>(codecs::kUnsetSymbol);
    model::FieldValue unpooled;
    unpooled.kind = registry::ValueKind::U32;
    unpooled.v = u32{0xFFFF};
    const std::pair<FieldId, model::FieldValue> resets[] = {
        {codecs::actor_extra_field(codecs::ActorExtra::NameSymbol), unset_sym},
        {codecs::actor_extra_field(codecs::ActorExtra::PrefabId), unset_sym},
        {codecs::actor_extra_field(codecs::ActorExtra::NumPooled), unpooled},
    };
    for (ComponentInstance& comp : comps) {
        if (!is_actor_extras(comp)) continue;
        for (const auto& [field, value] : resets) {
            for (auto& entry : comp.fields) {
                if (entry.first == field) entry.second = value;
            }
        }
    }
}

// A CR table's descriptor capacity is carried state, and the codec refuses a table whose rows
// outgrow it (FMT.CR.CAPACITY). Rows entering past it grow the capacity in the table's state body,
// as one patch the command reverts. Slot roles live in the registry, which persistence does not
// link, so they are read from the numbers: a slot sized for the current rows is a per-row slot and
// grows to the new row count; one sized for the rows' bitmap words grows to the new word count.
Result<std::vector<model::BodyPatch>> capacity_patches(const Document& doc,
                                                      const std::vector<ActorImage>& entering) {
    std::unordered_map<u64, u64> added;
    for (const ActorImage& image : entering) {
        for (const ComponentInstance& comp : image.components) {
            if (!is_actor_extras(comp) && row_slot(comp)) ++added[static_cast<u64>(comp.system)];
        }
    }
    std::unordered_map<u64, u64> current;
    for (const Actor& a : doc.actors) {
        for (const ComponentInstance& comp : a.components) {
            if (added.contains(static_cast<u64>(comp.system)) && row_slot(comp)) {
                ++current[static_cast<u64>(comp.system)];
            }
        }
    }

    std::vector<model::BodyPatch> patches;
    for (const auto& [system, extra] : added) {
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(static_cast<CsNameHash>(system));
        if (emitter == nullptr) continue;
        const model::Resource* state = table_state(doc, emitter->type_name);
        const auto* body = state ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
        if (body == nullptr) continue;
        Result<codecs::CrTable> meta = codecs::table_meta_from_body(*emitter, *body);
        if (!meta.has_value()) {
            return Result<std::vector<model::BodyPatch>>(
                std::vector<Diagnostic>(meta.diagnostics().begin(), meta.diagnostics().end()));
        }
        const u64 rows_now = current[system];
        const u64 rows_after = rows_now + extra;
        const auto words = [](u64 rows) { return (rows + 63) / 64; };
        bool grew = false;
        for (codecs::TableSlotMeta& slot : meta.value().slots) {
            if (slot.capacity >= rows_now && slot.capacity < rows_after) {
                slot.capacity = rows_after;
                grew = true;
            } else if (slot.capacity >= words(rows_now) && slot.capacity < words(rows_after)) {
                slot.capacity = words(rows_after);
                grew = true;
            }
        }
        if (!grew) continue;
        model::BodyPatch patch;
        patch.kind = state->kind;
        patch.name = state->name;
        patch.before = *body;
        patch.after = codecs::table_meta_to_body(*emitter, meta.value());
        patches.push_back(std::move(patch));
    }
    return Result<std::vector<model::BodyPatch>>(std::move(patches));
}

// The actor table's descriptor capacity is carried state too. The emitter writes
// max(carried, count), so an export stays valid without this, but the re-import would then hold a
// larger capacity than the edited Document; growing it here keeps the two equal.
std::optional<model::BodyPatch> actor_capacity_patch(const Document& doc, std::size_t entering) {
    const model::Resource* state = table_state(doc, codecs::actor_table_emitter().type_name);
    const auto* body = state ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
    if (body == nullptr) return std::nullopt;
    Result<codecs::ActorTable> meta = codecs::actor_table_state_from_body(*body);
    if (!meta.has_value()) return std::nullopt;
    if (!codecs::grow_actor_table_capacity(meta.value(), doc.actors.size() + entering)) return std::nullopt;
    model::BodyPatch patch;
    patch.kind = state->kind;
    patch.name = state->name;
    patch.before = *body;
    patch.after = codecs::actor_table_state_body(meta.value(), body->layout);
    return patch;
}

// Re-derives every pooled table `images` touch (the model lists and hlod parents SResource::Finalize
// keeps sorted and deduplicated) from the rows it holds once they enter or leave: the pool is those
// rows' distinct values in the engine's order, so an entering model is inserted at its sorted place
// and a model no row names any more goes. Entering rows are rewritten in place; a staying row whose
// index moves gets a FieldPatch, and the table state a BodyPatch (folded into one `bodies` already
// holds for it), so one undo restores every index and the pool.
Status repool_patches(const Document& doc, std::vector<ActorImage>& images, bool entering,
                      std::vector<model::BodyPatch>& bodies, std::vector<model::FieldPatch>& fields) {
    perf::PhaseScope phase(perf::Phase::repool_patches);
    std::unordered_set<u64> leaving;
    std::vector<u64>        systems;
    for (const ActorImage& image : images) {
        if (!entering) leaving.insert(key(image.nodeid));
        for (const ComponentInstance& comp : image.components) {
            const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(comp.system);
            if (emitter == nullptr || codecs::pooled_indices(*emitter).empty()) continue;
            if (std::ranges::find(systems, static_cast<u64>(comp.system)) == systems.end()) systems.push_back(static_cast<u64>(comp.system));
        }
    }
    for (const u64 system : systems) {
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(static_cast<CsNameHash>(system));
        const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(emitter->type_name)));
        const auto folded = std::ranges::find_if(bodies, [&](const model::BodyPatch& b) { return b.name == name; });
        if (folded != bodies.end() && folded->removes) continue;
        const model::Resource* state = table_state(doc, emitter->type_name);
        const model::OpaqueBody* base = folded != bodies.end() ? std::get_if<model::OpaqueBody>(&folded->after)
                                        : state != nullptr     ? std::get_if<model::OpaqueBody>(&state->body)
                                                               : nullptr;
        if (base == nullptr) {
            return Status(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "E1.TABLE.POOL",
                                                             "This edit changes " + std::string(emitter->type_name)
                                                                 + ", but the level carries no state for that table.",
                                                             std::string(emitter->type_name), std::nullopt}});
        }

        struct Staying {
            const Actor*             actor;
            const ComponentInstance* comp;
            codecs::RowFields        fields;
        };
        std::vector<Staying> staying;
        for (const Actor& a : doc.actors) {
            if (leaving.contains(key(a.nodeid))) continue;
            for (const ComponentInstance& comp : a.components) {
                if (static_cast<u64>(comp.system) == system) staying.push_back({&a, &comp, comp.fields});
            }
        }
        std::vector<codecs::RowFields*> rows;
        for (Staying& row : staying) rows.push_back(&row.fields);
        if (entering) {
            for (ActorImage& image : images) {
                for (ComponentInstance& comp : image.components) {
                    if (static_cast<u64>(comp.system) == system) rows.push_back(&comp.fields);
                }
            }
        }
        Result<model::OpaqueBody> pooled = codecs::repool(*emitter, *base, rows);
        if (!pooled.has_value()) return Status(std::vector<Diagnostic>(pooled.diagnostics().begin(), pooled.diagnostics().end()));

        const std::vector<codecs::PooledIndex> pooled_fields = codecs::pooled_indices(*emitter);
        for (const Staying& row : staying) {
            for (std::size_t f = 0; f < row.fields.size(); ++f) {
                const FieldId id = row.fields[f].first;
                if (std::ranges::none_of(pooled_fields, [&](const codecs::PooledIndex& p) { return p.index == id; })) continue;
                const model::FieldValue& before = row.comp->fields[f].second;
                const model::FieldValue& after = row.fields[f].second;
                if (std::get_if<u32>(&before.v) != nullptr && std::get_if<u32>(&after.v) != nullptr
                    && *std::get_if<u32>(&before.v) == *std::get_if<u32>(&after.v)) {
                    continue;
                }
                fields.push_back({row.actor->nodeid, row.comp->system, row.comp->instance_name, id, before, after});
            }
        }
        if (folded != bodies.end()) {
            folded->after = std::move(pooled.value());
        } else {
            model::BodyPatch patch;
            patch.kind = state->kind;
            patch.name = state->name;
            patch.before = *base;
            patch.after = std::move(pooled.value());
            bodies.push_back(std::move(patch));
        }
    }
    return Status();
}

// Adds actor-table aliases to the actor table's patch in `bodies`, or to a new patch of the level's state.
Status add_aliases(const Document& doc, std::span<const std::pair<u64, u64>> aliases, std::vector<model::BodyPatch>& bodies) {
    if (aliases.empty()) return {};
    const model::Resource* state = table_state(doc, codecs::actor_table_emitter().type_name);
    const auto* body = state != nullptr ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
    if (body == nullptr) {
        return Status(std::vector<Diagnostic>{{Severity::Blocking, "E1.ALIAS.NO_TABLE", "This level has no actor table to hold the alias.", {}, {}}});
    }
    auto patch = std::find_if(bodies.begin(), bodies.end(), [&](const model::BodyPatch& b) { return b.kind == state->kind && b.name == state->name; });
    if (patch == bodies.end()) {
        model::BodyPatch fresh;
        fresh.kind = state->kind;
        fresh.name = state->name;
        fresh.before = *body;
        fresh.after = *body;
        bodies.push_back(std::move(fresh));
        patch = std::prev(bodies.end());
    }
    const auto* after = std::get_if<model::OpaqueBody>(&patch->after);
    Result<codecs::ActorTable> table = codecs::actor_table_state_from_body(after != nullptr ? *after : *body);
    if (!table.has_value()) return Status(std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end()));
    for (const auto& [alias, target] : aliases) {
        const auto held = std::find_if(table.value().aliases.begin(), table.value().aliases.end(),
                                       [&](const codecs::ActorAlias& a) { return static_cast<u64>(a.alias) == alias; });
        if (held == table.value().aliases.end()) {
            table.value().aliases.push_back({static_cast<Symbol64>(alias), static_cast<Symbol64>(target)});
        } else if (static_cast<u64>(held->target) != target) {
            char names[96];
            std::snprintf(names, sizeof names, "%016llX to %016llX, not %016llX", static_cast<unsigned long long>(alias),
                          static_cast<unsigned long long>(held->target), static_cast<unsigned long long>(target));
            return Status(std::vector<Diagnostic>{{Severity::Blocking, "E1.ALIAS.TAKEN",
                                                   std::string("This level already resolves alias ") + names + ".", {}, {}}});
        }
    }
    patch->after = codecs::actor_table_state_body(table.value(), body->layout);
    return {};
}

bool g_copies_get_own_rows = true;

// A copy made on this level gets its own static-instance and lightmap rows, cloned from its source's, riding the
// copy's command so one undo takes them out with it.
Status own_rows_for_copies(const Document& doc, const std::vector<ActorImage>& images, std::vector<model::BodyPatch>& bodies) {
    perf::PhaseScope phase(perf::Phase::own_rows_for_copies);
    if (!g_copies_get_own_rows) return Status{};
    std::unordered_map<u64, const Actor*> placed;
    for (const Actor& a : doc.actors) placed.emplace(key(a.nodeid), &a);
    std::vector<codecs::CopyRows> copies;
    for (const ActorImage& image : images) {
        for (const ComponentInstance& comp : image.components) {
            if (comp.system != codecs::static_instance_system()) continue;
            for (const auto& [id, value] : comp.fields) {
                const u64* source = id == codecs::copied_from_field() ? std::get_if<u64>(&value.v) : nullptr;
                if (source == nullptr) continue;
                if (const auto it = placed.find(*source); it != placed.end()) copies.push_back({key(image.nodeid), *source, it->second->transform});
            }
        }
    }
    if (copies.empty()) return Status{};

    const std::string_view types[] = {codecs::static_instance_emitter().type_name, codecs::lightmap_uv_emitter().type_name};
    Document tables;
    for (const std::string_view type : types) {
        const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type)));
        const auto stored = std::ranges::find_if(doc.resources, [&](const model::Resource& r) { return r.kind == model::ResourceKind::Opaque && r.name == name; });
        if (stored == doc.resources.end()) return Status{};
        tables.resources.push_back(*stored);
        for (const model::BodyPatch& patch : bodies)
            if (patch.name == name && !patch.removes) tables.resources.back().body = patch.after;
    }
    if (Status s = codecs::give_copies_own_rows(tables, copies); !s.ok()) return s;
    for (model::Resource& r : tables.resources) {
        const auto patched = std::ranges::find_if(bodies, [&](const model::BodyPatch& p) { return p.name == r.name; });
        if (patched != bodies.end()) {
            patched->after = std::move(r.body);
            continue;
        }
        model::BodyPatch patch;
        patch.kind = r.kind;
        patch.name = r.name;
        patch.before = std::ranges::find_if(doc.resources, [&](const model::Resource& d) { return d.name == r.name; })->body;
        patch.after = std::move(r.body);
        bodies.push_back(std::move(patch));
    }
    return Status{};
}


// ---- PERF_TABLES s3.10: the native chains. Each runs the producers over the original bodies in today's order
// and composes them in one PatchSet; any producer or composition fallback reruns today's chain (counted).

bool        g_legacy_producers = false;
std::string g_last_fallback;

void note_fallback(std::string reason, bool counted = true) {
    if (counted) ++perf::counters().fallbacks;
    g_last_fallback = std::move(reason);
}

// The carry-recipe index of the last document a live stack let a copy index (PERF_TABLES s3.9.1), so a copy finds
// its source's recipe without walking the field. One slot: the editor copies within one document, and a scratch
// stack's copy costs the next live copy one walk. Without a live stack nothing names the field's state, so the
// producer walks it.
struct RecipeIndexSlot {
    std::mutex          mutex;
    const Document*     doc{};
    u64                 stack{};
    codecs::RecipeIndex index;
};
RecipeIndexSlot& recipe_index_slot() {
    static RecipeIndexSlot& slot = *new RecipeIndexSlot;   // never destroyed, like the live-index registry
    return slot;
}

codecs::ProducerResult own_rows_with_index(const Document& doc, const model::OpaqueBody& si, const model::OpaqueBody& uv,
                                           std::span<const codecs::CopyRows> copies) {
    const auto uv_name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::lightmap_uv_emitter().type_name)));
    const std::optional<model::LiveGeneration> live =
        model::live_resource_generation(doc, {model::ResourceKind::Opaque, uv_name});
    if (!live || perf::mutant("recipe_index_per_copy")) return codecs::own_rows_edits(si, uv, copies);
    RecipeIndexSlot&      slot = recipe_index_slot();
    const std::lock_guard lock(slot.mutex);
    if (slot.doc != &doc || slot.stack != live->stack) {
        slot.doc   = &doc;
        slot.stack = live->stack;
        slot.index = {};
    }
    return codecs::own_rows_edits(si, uv, copies, &slot.index, live->generation);
}

const model::OpaqueBody* opaque_named(const Document& doc, std::string_view type) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type)));
    const auto it = std::ranges::find_if(doc.resources, [&](const model::Resource& r) {
        return r.kind == model::ResourceKind::Opaque && r.name == name;
    });
    return it == doc.resources.end() ? nullptr : std::get_if<model::OpaqueBody>(&it->body);
}

const model::OpaqueBody* state_body(const Document& doc, std::string_view type) {
    const model::Resource* state = table_state(doc, type);
    return state != nullptr ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
}

const model::DocIndex& live_index(const Document& doc) {
    register_doc_index_schema_once();
    return model::synced_index_of(doc);
}

const Actor* actor_at(const Document& doc, const model::DocIndex& ix, ActorId id) {
    const std::optional<std::size_t> at = ix.position(id);
    return at ? &doc.actors[*at] : nullptr;
}

// Index's view of the actors, answered by the live DocIndex.
struct LiveView {
    const Document&        doc;
    const model::DocIndex& ix;

    const Actor* actor(ActorId id) const { return actor_at(doc, ix, id); }
    std::optional<ActorNameHash> parent_nodeid(const Actor& a) const {
        if (!a.parent) return std::nullopt;
        const Actor* p = actor(*a.parent);
        if (p == nullptr) return std::nullopt;
        return p->nodeid;
    }
    void push_children(const Actor& a, std::vector<const Actor*>& out) const {
        for (const ActorId child : ix.children(a.id))
            if (const Actor* c = actor(child)) out.push_back(c);
    }
};

bool take(PatchSet& set, codecs::ProducerResult result, std::string_view producer) {
    if (result.fallback) {
        note_fallback(std::string(producer) + ":" + *result.fallback);
        return false;
    }
    for (model::BodyPatch& p : result.patches) set.add_native(std::move(p), producer);
    return true;
}

std::optional<std::vector<model::BodyPatch>> finish(PatchSet& set) {
    if (set.fallback()) {
        note_fallback(*set.fallback(), false);   // PatchSet counted it
        return std::nullopt;
    }
    return std::move(set).finish();
}

// The pooled systems `images` touch, in first-appearance order, as repool_patches visits them.
std::vector<u64> pooled_systems(const std::vector<ActorImage>& images) {
    std::vector<u64> systems;
    for (const ActorImage& image : images) {
        for (const ComponentInstance& comp : image.components) {
            const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(comp.system);
            if (emitter == nullptr || codecs::pooled_indices(*emitter).empty()) continue;
            if (std::ranges::find(systems, static_cast<u64>(comp.system)) == systems.end()) systems.push_back(static_cast<u64>(comp.system));
        }
    }
    return systems;
}

codecs::PoolRefs pool_refs_of(const model::DocIndex& ix, u64 system) {
    return [&ix, system](std::size_t pool, const codecs::PoolEntry& entry) {
        return ix.pool_refs(static_cast<CsNameHash>(system), model::PoolKey{static_cast<u32>(pool), entry});
    };
}

// Writes both bodies of a native `patch` out, for a producer that rewrites whole bodies.
Status write_out_bodies(const Document& doc, model::BodyPatch& patch) {
    if (!patch.native) return {};
    const auto stored = std::ranges::find_if(doc.resources, [&](const model::Resource& r) { return r.kind == patch.kind && r.name == patch.name; });
    const auto* body = stored != doc.resources.end() ? std::get_if<model::OpaqueBody>(&stored->body) : nullptr;
    model::BodyPatch whole;
    whole.kind = patch.kind;
    whole.name = patch.name;
    if (body != nullptr) {
        model::OpaqueBody after = *body;
        if (apply_native_forward(after, patch)) {
            whole.before = *body;
            whole.after = std::move(after);
            patch = std::move(whole);
            return {};
        }
    }
    return Status(std::vector<Diagnostic>{{Severity::Blocking, "E1.TABLE.STALE", "This edit was made for another state of the map's tables. Try it again.", {}, {}}});
}

// insert()'s chain: the closure's edits, capacity, actor capacity, own rows, aliases, repool. `images` is the caller's trial
// copy: the repool rewrites entering rows' pooled indices in it.
std::optional<std::vector<model::BodyPatch>> native_insert(const Document& doc, std::vector<ActorImage>& images,
                                                           std::span<const std::pair<u64, u64>> aliases,
                                                           std::span<const model::BodyPatch> closure) {
    const model::DocIndex& ix = live_index(doc);
    PatchSet               set(doc);
    for (const model::BodyPatch& patch : closure) set.add_native(patch, "closure");

    std::map<u64, u64> added;   // ordered, so the patch order does not depend on hashing
    for (const ActorImage& image : images) {
        for (const ComponentInstance& comp : image.components) {
            if (!is_actor_extras(comp) && row_slot(comp)) ++added[static_cast<u64>(comp.system)];
        }
    }
    for (const auto& [system, extra] : added) {
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(static_cast<CsNameHash>(system));
        if (emitter == nullptr) continue;
        const model::OpaqueBody* body = state_body(doc, emitter->type_name);
        if (body == nullptr) continue;
        const u64 rows_now = ix.row_count(static_cast<CsNameHash>(system));
        // repool_follows: the repool below owns the Independent pool slots (P4).
        if (!take(set, codecs::capacity_edits(*emitter, body, rows_now, rows_now + extra, true), "capacity")) return std::nullopt;
    }
    if (const model::OpaqueBody* actors = state_body(doc, codecs::actor_table_emitter().type_name)) {
        if (!take(set, codecs::actor_capacity_edit(actors, doc.actors.size() + images.size()), "actor_capacity")) return std::nullopt;
    }
    if (g_copies_get_own_rows) {
        std::vector<codecs::CopyRows> copies;
        for (const ActorImage& image : images) {
            for (const ComponentInstance& comp : image.components) {
                if (comp.system != codecs::static_instance_system()) continue;
                for (const auto& [id, value] : comp.fields) {
                    const u64* source = id == codecs::copied_from_field() ? std::get_if<u64>(&value.v) : nullptr;
                    if (source == nullptr) continue;
                    const std::optional<ActorId> placed = ix.by_nodeid(static_cast<ActorNameHash>(*source));
                    const Actor*                 from = placed ? actor_at(doc, ix, *placed) : nullptr;
                    if (from != nullptr) copies.push_back({key(image.nodeid), *source, from->transform});
                }
            }
        }
        if (!copies.empty() && !closure.empty()) {   // own rows are planned from the stored tables, without the closure's
            note_fallback("insert:extra_closure");
            return std::nullopt;
        }
        const model::OpaqueBody* si = copies.empty() ? nullptr : opaque_named(doc, codecs::static_instance_emitter().type_name);
        const model::OpaqueBody* uv = copies.empty() ? nullptr : opaque_named(doc, codecs::lightmap_uv_emitter().type_name);
        if (si != nullptr && uv != nullptr && !take(set, own_rows_with_index(doc, *si, *uv, copies), "own_rows")) return std::nullopt;
    }
    if (!aliases.empty()) {
        const model::OpaqueBody* actors = state_body(doc, codecs::actor_table_emitter().type_name);
        if (!take(set, codecs::alias_edits(actors, aliases, {}), "aliases")) return std::nullopt;
    }
    for (const u64 system : pooled_systems(images)) {
        const codecs::CrEmitter*        emitter = codecs::cr_emitter_for_system(static_cast<CsNameHash>(system));
        std::vector<codecs::RowFields*> entering;
        for (ActorImage& image : images) {
            for (ComponentInstance& comp : image.components) {
                if (static_cast<u64>(comp.system) == system) entering.push_back(&comp.fields);
            }
        }
        if (!take(set, codecs::repool_fast(*emitter, state_body(doc, emitter->type_name), entering, {}, pool_refs_of(ix, system)), "repool"))
            return std::nullopt;
    }
    return finish(set);
}

codecs::PlacementQueries placement_queries(const Document& doc, const model::DocIndex& ix) {
    const auto id_of = [&ix](u64 nodeid) { return ix.by_nodeid(static_cast<ActorNameHash>(nodeid)); };
    codecs::PlacementQueries q;
    q.si_model = [&ix, id_of](u64 nodeid) -> std::optional<u64> {
        const std::optional<ActorId> id = id_of(nodeid);
        return id ? ix.si_model(*id) : std::nullopt;
    };
    q.copied_from = [&ix, id_of](u64 nodeid) -> std::optional<u64> {
        const std::optional<ActorId> id = id_of(nodeid);
        return id ? ix.copied_from(*id) : std::nullopt;
    };
    q.si_placements = [&ix](u64 model) { return ix.si_placements(model); };
    q.movable_placements = [&ix](u64 model) { return ix.movable_placements(model); };
    q.rowless_si_placements = [&ix, &doc](u64 model) {
        std::vector<u64> nodeids;
        for (const ActorId id : ix.rowless_si_placements(model))
            if (const Actor* a = actor_at(doc, ix, id)) nodeids.push_back(key(a->nodeid));
        return nodeids;
    };
    q.position = [&ix, id_of](u64 nodeid) -> std::size_t {
        const std::optional<ActorId>     id = id_of(nodeid);
        const std::optional<std::size_t> at = id ? ix.position(*id) : std::nullopt;
        return at.value_or(static_cast<std::size_t>(-1));
    };
    q.is_mesh_body = [&ix](u64 name) { return ix.is_mesh_body(name); };
    return q;
}

struct Removal {
    std::vector<ActorImage>        images;
    std::vector<model::FieldPatch> fields;
    std::vector<model::BodyPatch>  bodies;
    std::vector<ActorId>           leaving_ids;
};

// delete_actors' chain: the referrer unsets, then aliases, withdraw, repool.
std::optional<Removal> native_removal(const Document& doc, std::span<const ActorId> ids) {
    const model::DocIndex& ix = live_index(doc);
    const LiveView         view{doc, ix};
    Result<std::vector<const Actor*>> leaving = with_subtrees(view, ids);
    if (!leaving.has_value()) return std::nullopt;   // today's path refuses it the same way

    Removal                 out;
    std::unordered_set<u64> gone;
    std::vector<std::pair<std::size_t, u64>> by_position;
    for (const Actor* a : leaving.value()) {
        gone.insert(key(a->nodeid));
        out.images.push_back(image_of(view, *a));
        out.leaving_ids.push_back(a->id);
        by_position.emplace_back(static_cast<std::size_t>(a - doc.actors.data()), key(a->nodeid));
    }

    // The survivors' Symbol64 fields naming a leaving actor, in the document order delete_actors' scan visits them.
    std::vector<std::tuple<std::size_t, std::size_t, std::size_t>> refs;   // position, component, field index
    for (const u64 nodeid : gone) {
        for (const model::ReferrerField& r : ix.referrers(nodeid)) {
            const std::optional<std::size_t> at = ix.position(r.actor);
            if (!at) continue;
            const Actor& a = doc.actors[*at];
            if (gone.contains(key(a.nodeid)) || r.component >= a.components.size()) continue;
            const ComponentInstance& comp = a.components[r.component];
            for (std::size_t f = 0; f < comp.fields.size(); ++f) {
                const auto* sym = std::get_if<Symbol64>(&comp.fields[f].second.v);
                if (comp.fields[f].first == r.field && sym != nullptr && static_cast<u64>(*sym) == nodeid) refs.emplace_back(*at, r.component, f);
            }
        }
    }
    std::ranges::sort(refs);
    refs.erase(std::unique(refs.begin(), refs.end()), refs.end());
    if (perf::mutant("native_skip_referrers")) refs.clear();
    for (const auto& [position, component, field_at] : refs) {
        const Actor&             a = doc.actors[position];
        const ComponentInstance& comp = a.components[component];
        const auto& [field, value] = comp.fields[field_at];
        model::FieldValue unset = value;
        unset.v = static_cast<Symbol64>(codecs::kUnsetSymbol);
        out.fields.push_back({a.nodeid, comp.system, comp.instance_name, field, value, unset});
    }

    PatchSet set(doc);
    if (!take(set, codecs::alias_edits(state_body(doc, codecs::actor_table_emitter().type_name), {}, gone), "aliases")) return std::nullopt;
    const model::OpaqueBody* si = opaque_named(doc, codecs::static_instance_emitter().type_name);
    if (si == nullptr) {
        note_fallback("withdraw:no_si_table");
        return std::nullopt;
    }
    std::ranges::sort(by_position);
    std::vector<u64> leaving_in_order;
    for (const auto& [position, nodeid] : by_position) leaving_in_order.push_back(nodeid);
    if (!take(set, codecs::withdrawn_edits(*si, opaque_named(doc, codecs::lightmap_uv_emitter().type_name), leaving_in_order,
                                           placement_queries(doc, ix)), "withdraw"))
        return std::nullopt;
    for (const u64 system : pooled_systems(out.images)) {
        const codecs::CrEmitter*              emitter = codecs::cr_emitter_for_system(static_cast<CsNameHash>(system));
        std::vector<const codecs::RowFields*> rows;
        for (const ActorImage& image : out.images) {
            for (const ComponentInstance& comp : image.components) {
                if (static_cast<u64>(comp.system) == system) rows.push_back(&comp.fields);
            }
        }
        if (!take(set, codecs::repool_fast(*emitter, state_body(doc, emitter->type_name), {}, rows, pool_refs_of(ix, system)), "repool"))
            return std::nullopt;
    }
    std::optional<std::vector<model::BodyPatch>> bodies = finish(set);
    if (!bodies) return std::nullopt;
    out.bodies = std::move(*bodies);
    return out;
}

enum class OriginMutant : u8 { None, DeleteKeepsRecord, KitEntryKeepsRecord, StaleReattach, DuplicateUnmarked,
                                BareEntryWrapped, DeleteOverPrune, EntryOverClear };
OriginMutant g_origin_mutant = OriginMutant::None;

bool prunes_on_delete() noexcept {
    return g_origin_mutant != OriginMutant::DeleteKeepsRecord && g_origin_mutant != OriginMutant::StaleReattach;
}
bool clears_on_entry() noexcept {
    return g_origin_mutant != OriginMutant::KitEntryKeepsRecord && g_origin_mutant != OriginMutant::StaleReattach;
}

std::vector<u64> nodeids_of(std::span<const ActorImage> images) {
    std::vector<u64> out;
    out.reserve(images.size());
    for (const ActorImage& image : images) out.push_back(key(image.nodeid));
    return out;
}

// J1: an empty records step is never journaled, so an edit that meets no record journals exactly what it did
// before FW (a bare entry stays bare).
bool needs_origins_step(std::span<const model::FeatureOrigin> added, std::span<const model::FeatureOrigin> removed) {
    return g_origin_mutant == OriginMutant::BareEntryWrapped || !added.empty() || !removed.empty();
}

void append_origins_step(std::vector<AuthoredCommand>& parts, const Document& doc,
                         std::span<const model::FeatureOrigin> added, std::span<const model::FeatureOrigin> removed,
                         const std::string& label) {
    if (std::optional<AuthoredCommand> step = author_set_feature_origins(doc, added, removed, label)) {
        parts.push_back(std::move(*step));
    }
}

// Whether insert_images' whole-body steps can edit the table `name`: the capacities and pools of the entering rows,
// the actor table, and the static-instance and lightmap rows a copy made on this level gets.
bool edited_by_insert_steps(ResourceNameHash name, std::span<const ActorImage> images) {
    const auto is = [name](std::string_view type) { return name == static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type))); };
    if (is(codecs::actor_table_emitter().type_name)) return true;
    const bool own_rows = is(codecs::static_instance_emitter().type_name) || is(codecs::lightmap_uv_emitter().type_name);
    for (const ActorImage& image : images) {
        for (const ComponentInstance& comp : image.components) {
            const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(comp.system);
            if (emitter != nullptr && is(emitter->type_name)) return true;
            if (own_rows && comp.system == codecs::static_instance_system() &&
                std::ranges::any_of(comp.fields, [](const auto& f) { return f.first == codecs::copied_from_field(); })) return true;
        }
    }
    return false;
}

Result<AuthoredCommand> insert_images(const Document& doc, std::vector<ActorImage> images, const std::string& label,
                                      std::vector<model::BodyPatch> extra, std::span<const std::pair<u64, u64>> aliases) {
    if (!g_legacy_producers) {
        if (!std::ranges::all_of(extra, &model::BodyPatch::native)) {
            // s3.10.2: a closure that writes whole bodies (R4); the copy producer cannot compose with it.
            note_fallback("insert:extra_closure");
        } else {
            std::vector<ActorImage> trial = images;
            if (std::optional<std::vector<model::BodyPatch>> bodies = native_insert(doc, trial, aliases, extra)) {
                AuthoredCommand authored = make_actor_set(Direction::Insert, std::move(trial), slot_keys(), {},
                                                          std::move(*bodies), label);
                if (authored.command == nullptr) {
                    return refuse<AuthoredCommand>("E1.JOURNAL.UNWRITABLE",
                                                   "This edit touches a table state the journal cannot record.");
                }
                return Result<AuthoredCommand>(std::move(authored));
            }
        }
    }
    Result<std::vector<model::BodyPatch>> bodies = capacity_patches(doc, images);
    if (!bodies.has_value()) {
        return Result<AuthoredCommand>(
            std::vector<Diagnostic>(bodies.diagnostics().begin(), bodies.diagnostics().end()));
    }
    if (std::optional<model::BodyPatch> actors = actor_capacity_patch(doc, images.size())) {
        bodies.value().push_back(std::move(*actors));
    }
    for (model::BodyPatch& patch : extra) {
        // The lightmap and collision tables are megabytes: written out only where a step below edits them too.
        if (patch.native && !g_legacy_producers && !edited_by_insert_steps(patch.name, images)) {
            bodies.value().push_back(std::move(patch));
            continue;
        }
        if (Status whole = write_out_bodies(doc, patch); !whole.ok()) {
            return Result<AuthoredCommand>(std::vector<Diagnostic>(whole.diagnostics().begin(), whole.diagnostics().end()));
        }
        bodies.value().push_back(std::move(patch));
    }
    if (Status owned = own_rows_for_copies(doc, images, bodies.value()); !owned.ok()) {
        return Result<AuthoredCommand>(std::vector<Diagnostic>(owned.diagnostics().begin(), owned.diagnostics().end()));
    }
    if (Status aliased = add_aliases(doc, aliases, bodies.value()); !aliased.ok()) {
        return Result<AuthoredCommand>(std::vector<Diagnostic>(aliased.diagnostics().begin(), aliased.diagnostics().end()));
    }
    std::vector<model::FieldPatch> fields;
    if (Status pooled = repool_patches(doc, images, true, bodies.value(), fields); !pooled.ok()) {
        return Result<AuthoredCommand>(std::vector<Diagnostic>(pooled.diagnostics().begin(), pooled.diagnostics().end()));
    }
    AuthoredCommand authored = make_actor_set(Direction::Insert, std::move(images), slot_keys(),
                                              std::move(fields), std::move(bodies.value()), label);
    if (authored.command == nullptr) {
        return refuse<AuthoredCommand>("E1.JOURNAL.UNWRITABLE",
                                       "This edit touches a table state the journal cannot record.");
    }
    return Result<AuthoredCommand>(std::move(authored));
}

// Every actor insertion returns through here (2.7 rule 2). A live actor never holds an entering nodeid, so the
// records on one are dormant, left by an object that is gone; they are cleared so a restored stock object never
// inherits them. `carried` are Duplicate's records for its copies: one step takes `removed` out before it upserts
// `added` (author_set_feature_origins), so a carried record is never cleared.
Result<AuthoredCommand> insert(const Document& doc, std::vector<ActorImage> images,
                               const std::string& label, std::vector<model::BodyPatch> extra = {},
                               std::span<const std::pair<u64, u64>> aliases = {},
                               std::span<const model::FeatureOrigin> carried = {}) {
    std::vector<model::FeatureOrigin> dormant;
    if (clears_on_entry() && !doc.feature_origins.empty()) {
        dormant = g_origin_mutant == OriginMutant::EntryOverClear ? doc.feature_origins : origins_keyed_on(doc, nodeids_of(images));
    }
    Result<AuthoredCommand> inserted = insert_images(doc, std::move(images), label, std::move(extra), aliases);
    if (!inserted.has_value() || !needs_origins_step(carried, dormant)) return inserted;
    std::vector<AuthoredCommand> parts;
    parts.push_back(std::move(inserted.value()));
    append_origins_step(parts, doc, carried, dormant, label);
    Result<AuthoredCommand> out = author_compound(std::move(parts), label);
    for (const Diagnostic& d : inserted.diagnostics()) out.add(d);
    return out;
}

}  // namespace

namespace testing {
void carry_ignores_flag_for_test(bool on) noexcept;   // feature_origins.cpp, FW-ORIGIN E's region

bool set_origin_mutant(std::string_view name) noexcept {
    static constexpr std::pair<std::string_view, OriginMutant> kNames[] = {
        {"", OriginMutant::None},
        {"origin-delete-keeps-record", OriginMutant::DeleteKeepsRecord},
        {"origin-kit-entry-keeps-record", OriginMutant::KitEntryKeepsRecord},
        {"origin-stale-reattach", OriginMutant::StaleReattach},
        {"origin-duplicate-unmarked", OriginMutant::DuplicateUnmarked},
        {"origin-bare-entry-wrapped", OriginMutant::BareEntryWrapped},
        {"origin-delete-over-prune", OriginMutant::DeleteOverPrune},
        {"origin-entry-over-clear", OriginMutant::EntryOverClear},
    };
    carry_ignores_flag_for_test(name == "origin-carry-move-whole");
    if (name == "origin-carry-move-whole") return true;
    for (const auto& [known, mutant] : kNames) {
        if (known != name) continue;
        g_origin_mutant = mutant;
        return true;
    }
    return false;
}
}  // namespace testing

Result<ActorTemplate> template_from_actor(const Document& source, ActorId id) {
    const Actor* actor = model::find_actor(source, id);
    if (actor == nullptr) {
        return refuse<ActorTemplate>("E1.TEMPLATE.NO_ACTOR",
                                     "The palette entry names an actor its level does not hold.");
    }
    ActorTemplate out;
    out.name = actor->name;
    out.source = actor->nodeid;
    out.source_pose = actor->transform;
    out.components = actor->components;
    for (const std::string_view type_name : table_types(actor->components)) {
        if (const model::Resource* state = table_state(source, type_name)) out.table_states.push_back(*state);
    }
    return Result<ActorTemplate>(std::move(out));
}

std::span<const u64> stock_gameplay_hosts() { return kStockHosts; }

void set_copies_get_own_rows(bool on) noexcept { g_copies_get_own_rows = on; }

void set_stock_table_lookup(StockTableLookup lookup) { g_stock_table_lookup = std::move(lookup); }

namespace testing {
void use_legacy_producers(bool on) noexcept { g_legacy_producers = on; }
std::string take_last_fallback() { return std::exchange(g_last_fallback, {}); }
}  // namespace testing

std::unordered_set<u64> named_gameplay_hosts(const Document& doc) { return wired_actors(doc); }

std::optional<u64> actor_of_alias(const Document& doc, u64 alias) {
    for (const codecs::ActorAlias& row : actor_aliases(doc)) {
        if (static_cast<u64>(row.alias) == alias) return static_cast<u64>(row.target);
    }
    return std::nullopt;
}

std::optional<HostStatus> gameplay_host_status(const Document& doc, const Actor& actor) {
    return host_status(actor, wired_actors(doc));
}

namespace {
Result<AuthoredCommand> delete_actors(const Document& doc, std::span<const ActorId> ids);
}

Result<AuthoredCommand> author_delete(const Document& doc, std::span<const ActorId> ids) { return delete_actors(doc, ids); }

Result<AuthoredCommand> author_stock_omission(const Document& doc, std::span<const u64> nodeids) {
    std::unordered_map<u64, ActorId> by_nodeid;
    for (const Actor& a : doc.actors) by_nodeid.emplace(key(a.nodeid), a.id);
    std::vector<ActorId> ids;
    for (const u64 nodeid : nodeids) {
        const auto found = by_nodeid.find(nodeid);
        if (found == by_nodeid.end()) {
            const std::string stale = foundation::id_name(nodeid, foundation::IdKind::Actor);
            Diagnostic d{Severity::Blocking, "E1.OMIT.STALE",
                         "The level has no object " + stale + " to leave out. " + std::string(echo::kits::stale_template_advice()), stale, {}};
            d.subject_id = nodeid;
            d.subject_kind = foundation::IdKind::Actor;
            return Result<AuthoredCommand>(std::vector<Diagnostic>{std::move(d)});
        }
        ids.push_back(found->second);
    }
    return delete_actors(doc, ids);
}

namespace {
Result<AuthoredCommand> removal_command(const Document& doc, Removal removal);

Result<AuthoredCommand> delete_actors(const Document& doc, std::span<const ActorId> ids) {
    perf::PhaseScope phase(perf::Phase::delete_actors);
    if (!g_legacy_producers) {
        if (std::optional<Removal> removal = native_removal(doc, ids)) return removal_command(doc, std::move(*removal));
    }
    perf::counters().actors_scanned += doc.actors.size();
    const Index index(doc);
    Result<std::vector<const Actor*>> leaving = with_subtrees(index, ids);
    if (!leaving.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
        leaving.diagnostics().begin(), leaving.diagnostics().end()));

    std::unordered_set<u64>        gone;
    std::vector<ActorImage>        images;
    for (const Actor* a : leaving.value()) {
        gone.insert(key(a->nodeid));
        images.push_back(image_of(index, *a));
    }

    // Survivors that name a leaving actor by nodeid would name nothing; they become unset, which is
    // how the stock tables spell "no actor".
    std::vector<model::FieldPatch> fields;
    for (const Actor& a : doc.actors) {
        if (gone.contains(key(a.nodeid))) continue;
        for (const ComponentInstance& comp : a.components) {
            for (const auto& [field, value] : comp.fields) {
                const auto* sym = std::get_if<Symbol64>(&value.v);
                if (sym == nullptr || !gone.contains(static_cast<u64>(*sym))) continue;
                model::FieldValue unset = value;
                unset.v = static_cast<Symbol64>(codecs::kUnsetSymbol);
                fields.push_back({a.nodeid, comp.system, comp.instance_name, field, value, unset});
            }
        }
    }

    Result<std::vector<model::BodyPatch>> bodies = alias_repair(doc, gone);
    if (!bodies.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
        bodies.diagnostics().begin(), bodies.diagnostics().end()));
    std::vector<const ComponentInstance*> leaving_rows;
    for (const ActorImage& image : images) {
        for (const ComponentInstance& comp : image.components) leaving_rows.push_back(&comp);
    }
    const std::vector<u64> gone_ids(gone.begin(), gone.end());
    Result<std::vector<model::BodyPatch>> withdrawn = codecs::withdrawn_import_patches(doc, gone_ids);
    if (!withdrawn.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
        withdrawn.diagnostics().begin(), withdrawn.diagnostics().end()));
    for (model::BodyPatch& p : withdrawn.value()) bodies.value().push_back(std::move(p));
    if (Status pooled = repool_patches(doc, images, false, bodies.value(), fields); !pooled.ok()) {
        return Result<AuthoredCommand>(std::vector<Diagnostic>(pooled.diagnostics().begin(), pooled.diagnostics().end()));
    }

    Removal removal{std::move(images), std::move(fields), std::move(bodies.value()), {}};
    removal.leaving_ids.reserve(leaving.value().size());
    for (const Actor* a : leaving.value()) removal.leaving_ids.push_back(a->id);
    return removal_command(doc, std::move(removal));
}

Result<AuthoredCommand> removal_command(const Document& doc, Removal removal) {
    const std::string label = removal.images.size() == 1 ? "Delete object"
                                                         : "Delete " + std::to_string(removal.images.size()) + " objects";
    // 2.7 rule 1: a delete takes its objects' records in the same undo entry, so none outlives its object.
    std::vector<model::FeatureOrigin> pruned;
    if (prunes_on_delete() && !doc.feature_origins.empty()) {
        pruned = g_origin_mutant == OriginMutant::DeleteOverPrune ? doc.feature_origins
                                                                   : origins_keyed_on(doc, nodeids_of(removal.images));
    }
    AuthoredCommand authored = make_actor_set(Direction::Remove, std::move(removal.images), slot_keys(),
                                              std::move(removal.fields), std::move(removal.bodies), label);
    if (authored.command == nullptr) {
        return refuse<AuthoredCommand>("E1.JOURNAL.UNWRITABLE",
                                       "This delete touches a table state the journal cannot record.");
    }
    // A light that follows a leaving actor detaches at its world pose in the same undo entry; left attached, it
    // would name an actor the level no longer has and export would refuse it (LIGHT.OWNER_GONE).
    const std::vector<ActorId>& leaving_ids = removal.leaving_ids;
    const std::set<ActorId> leaving_set(leaving_ids.begin(), leaving_ids.end());
    const bool lights_follow = std::any_of(doc.lights.begin(), doc.lights.end(), [&](const model::SceneLight& l) {
        return l.attached_to && leaving_set.count(*l.attached_to) != 0;
    });
    const bool records_step = needs_origins_step({}, pruned);
    if (!lights_follow && !records_step) return Result<AuthoredCommand>(std::move(authored));
    std::vector<AuthoredCommand> parts;
    if (lights_follow) {
        Result<AuthoredCommand> detach = author_detach_lights_of(doc, leaving_ids, label);
        if (!detach.has_value()) return detach;
        parts.push_back(std::move(detach.value()));
    }
    parts.push_back(std::move(authored));
    if (records_step) append_origins_step(parts, doc, {}, pruned, label);
    return author_compound(std::move(parts), label);
}
}  // namespace

namespace {

std::optional<u64> held_u64(const model::FieldValue& value) {
    if (const auto* sym = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*sym);
    if (const auto* raw = std::get_if<u64>(&value.v)) return *raw;
    return std::nullopt;
}

model::FieldValue with_u64(model::FieldValue value, u64 v) {
    if (std::holds_alternative<Symbol64>(value.v)) value.v = static_cast<Symbol64>(v);
    else value.v = v;
    return value;
}

// Points every field of `image` that names a member of the copied set at that member's copy.
void remap_references(ActorImage& image, const std::unordered_map<u64, u64>& copy_of, const SourceLevel& source) {
    for (ComponentInstance& comp : image.components) {
        for (auto& [field, value] : comp.fields) {
            if (classify_source_value(source, comp, field, value) != SourceRef::Actor) continue;
            if (const auto it = copy_of.find(*held_u64(value)); it != copy_of.end()) value = with_u64(value, it->second);
        }
    }
}

}  // namespace

SourceLevel source_level(const Document& doc, std::string level) {
    SourceLevel out;
    out.level = std::move(level);
    out.actors.reserve(doc.actors.size());
    for (const Actor& a : doc.actors) out.actors.emplace(key(a.nodeid), model::gameplay_identity(a));
    for (const model::Resource& r : doc.resources) out.resource_names.insert(static_cast<u64>(r.name));
    return out;
}

// source_level narrowed to the actors `sources`' own values can name, found through the live index.
SourceLevel source_level_of(const Document& doc, const model::DocIndex& ix, std::span<const Actor* const> sources) {
    SourceLevel out;
    for (const Actor* a : sources) {
        for (const ComponentInstance& comp : a->components) {
            for (const auto& [field, value] : comp.fields) {
                const std::optional<u64> v = held_u64(value);
                if (!v || out.actors.contains(*v)) continue;
                const std::optional<ActorId> id = ix.by_nodeid(static_cast<ActorNameHash>(*v));
                if (const Actor* target = id ? actor_at(doc, ix, *id) : nullptr)
                    out.actors.emplace(*v, model::gameplay_identity(*target));
            }
        }
    }
    for (const model::Resource& r : doc.resources) out.resource_names.insert(static_cast<u64>(r.name));
    return out;
}

SourceRef classify_source_value(const SourceLevel& source, const ComponentInstance& comp, FieldId field,
                                const model::FieldValue& value) {
    if (static_cast<u32>(field) < kFirstStoredField) return SourceRef::None;
    const std::optional<u64> v = held_u64(value);
    if (!v || *v == 0 || *v == ~0ull || !source.actors.contains(*v)) return SourceRef::None;
    if (source.resource_names.contains(*v) && !model::is_actor_reference_field(comp, value)) return SourceRef::ResourceName;
    return SourceRef::Actor;
}

Result<CopyLinks> author_link_copies(const Document& doc, std::span<const PlacedCopy> copies, const SourceLevel& source) {
    const Index index(doc);
    std::unordered_map<u64, u64> copy_of;   // source nodeid -> copy nodeid
    std::unordered_set<u64>      copies_placed;
    std::vector<const Actor*>    placed;
    for (const PlacedCopy& c : copies) {
        const Actor* a = index.actor(c.copy);
        if (a == nullptr || c.from == nullptr) {
            return refuse<CopyLinks>("E1.LINK.NO_COPY", "A placed copy is no longer in the level; its references were not linked.");
        }
        copy_of[key(c.from->source)] = key(a->nodeid);
        copies_placed.insert(key(a->nodeid));
        placed.push_back(a);
    }
    // The level's own actors by game-mode identity; an identity two of them hold names neither.
    std::unordered_set<u64>                                present;
    std::unordered_map<std::string, std::optional<u64>> by_identity;
    for (const Actor& a : doc.actors) {
        if (copies_placed.contains(key(a.nodeid))) continue;
        present.insert(key(a.nodeid));
        if (std::optional<std::string> identity = model::gameplay_identity(a)) {
            const auto [it, fresh] = by_identity.try_emplace(std::move(*identity), key(a.nodeid));
            if (!fresh) it->second.reset();
        }
    }
    std::unordered_map<u64, u64> zone_copy_of;   // source shape key -> the copy's
    for (std::size_t i = 0; i < copies.size(); ++i) {
        const std::optional<model::SceneNode>& from = copies[i].from->scene_node;
        const std::optional<model::SceneNode>& to = placed[i]->scene_node;
        if (!from || !to || from->shapes.size() != to->shapes.size()) continue;
        for (std::size_t s = 0; s < from->shapes.size(); ++s) zone_copy_of.emplace(from->shapes[s].key, to->shapes[s].key);
    }
    // The template's values, not the copy's: author_add already pointed each copy's own source at
    // itself, and a copy's new nodeid can equal another member's source.
    CopyLinks out;
    for (std::size_t i = 0; i < copies.size(); ++i) {
        const Actor& a = *placed[i];
        for (const ComponentInstance& original : copies[i].from->components) {
            const auto comp = std::find_if(a.components.begin(), a.components.end(), [&](const ComponentInstance& c) {
                return c.system == original.system && c.instance_name == original.instance_name;
            });
            if (comp == a.components.end()) continue;
            for (const auto& [field, value] : original.fields) {
                const bool names_actor = classify_source_value(source, original, field, value) == SourceRef::Actor;
                const auto zone = names_actor || zone_copy_of.empty() ? zone_copy_of.end() : zone_copy_of.find(held_u64(value).value_or(0));
                if (!names_actor && zone == zone_copy_of.end()) continue;
                const u64 target = *held_u64(value);
                std::optional<u64> next;
                if (zone != zone_copy_of.end()) {
                    const auto placed_value = std::ranges::find(comp->fields, field, &std::pair<FieldId, model::FieldValue>::first);
                    if (placed_value != comp->fields.end() && held_u64(placed_value->second) != target) continue;   // its own zone: author_add linked it
                    next = zone->second;
                } else if (const auto member = copy_of.find(target); member != copy_of.end()) {
                    next = member->second;
                } else if (const std::optional<std::string>& identity = source.actors.at(target)) {
                    if (const auto match = by_identity.find(*identity); match != by_identity.end()) next = match->second;
                }
                if (!next) {
                    if (present.contains(target)) next = target;
                    else {
                        out.dangling.push_back({a.id, comp->system, comp->instance_name, field, target});
                        continue;
                    }
                }
                const auto now = std::find_if(comp->fields.begin(), comp->fields.end(),
                                              [&](const auto& f) { return f.first == field; });
                if (now == comp->fields.end() || held_u64(now->second) == next) continue;
                Result<AuthoredCommand> edit = author_set_field(a.id, a.nodeid, comp->system, comp->instance_name, field,
                                                                with_u64(now->second, *next), now->second, "Link copy");
                if (!edit.has_value()) return Result<CopyLinks>(std::vector<Diagnostic>(
                    edit.diagnostics().begin(), edit.diagnostics().end()));
                out.edits.push_back(std::move(edit.value()));
            }
        }
    }
    return Result<CopyLinks>(std::move(out));
}

namespace {
bool g_refuse_protected_duplicate = false;
}  // namespace

void refuse_protected_duplicate_for_test(bool on) noexcept { g_refuse_protected_duplicate = on; }

Result<std::vector<ActorId>> duplicated_actors(const Document& doc, std::span<const ActorId> ids) {
    if (ids.empty()) return std::vector<ActorId>{};
    const Result<std::vector<const Actor*>> sources = with_subtrees(LiveView{doc, live_index(doc)}, ids);
    if (!sources.has_value()) return std::vector<Diagnostic>(sources.diagnostics().begin(), sources.diagnostics().end());
    std::vector<ActorId> out;
    for (const Actor* a : sources.value()) out.push_back(a->id);
    return out;
}

Result<AuthoredCommand> author_duplicate(const Document& doc, std::span<const ActorId> ids,
                                         std::string_view map_name,
                                         const std::function<std::string(const model::Actor&)>& readable_name,
                                         const std::function<std::string(const model::Actor&)>& noun) {
    perf::PhaseScope phase(perf::Phase::author_duplicate);
    const model::DocIndex& ix = live_index(doc);
    const LiveView         index{doc, ix};
    Result<std::vector<const Actor*>> sources = with_subtrees(index, ids);
    if (!sources.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
        sources.diagnostics().begin(), sources.diagnostics().end()));

    LiveNames                      taken{ix, {}};
    std::unordered_map<u64, u64>   copy_of;   // source nodeid -> copy nodeid
    std::vector<std::string>       names;
    std::unordered_map<u32, std::string> readable;   // source id -> its name, or its recovered label
    if (readable_name) {
        for (const Actor* a : sources.value()) readable[static_cast<u32>(a->id)] = a->name.empty() ? readable_name(*a) : a->name;
    }
    // An unnamed part with no recovered label is named after the nearest copied ancestor that has one.
    const auto copy_base = [&](const Actor& a) -> std::string {
        for (const Actor* at = &a; at != nullptr; at = at->parent ? index.actor(*at->parent) : nullptr) {
            const auto it = readable.find(static_cast<u32>(at->id));
            if (it == readable.end()) return {};
            if (it->second.empty()) continue;
            return at == &a ? it->second : name_base(it->second, at->nodeid) + "_part";
        }
        return {};
    };
    std::unordered_map<std::string, u32> next_number;   // by name: a thousand boxes would each start again at 2
    for (const Actor* a : sources.value()) {
        const std::string source_name = a->name.empty() ? copy_base(*a) : a->name;
        const std::string base = name_base(source_name, a->nodeid);
        Result<std::string> name = fresh_name(taken, map_name, base, next_number.try_emplace(base, 2).first->second);
        if (!name.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
            name.diagnostics().begin(), name.diagnostics().end()));
        copy_of[key(a->nodeid)] = static_cast<u64>(rad_hash(name.value()));
        names.push_back(std::move(name.value()));
    }

    // Each copy's actor slot and each copied row's slot go after everything its table holds.
    std::vector<SourceRow>                               actor_rows;
    std::unordered_map<u64, std::vector<SourceRow>>      system_rows;
    const u32                                            next_actor = ix.next_actor_slot();
    for (const Actor* a : sources.value()) {
        for (const ComponentInstance& comp : a->components) {
            const std::optional<u32> slot = row_slot(comp);
            if (!slot) continue;
            if (is_actor_extras(comp)) {
                actor_rows.push_back({*slot, a, &comp});
            } else {
                system_rows[static_cast<u64>(comp.system)].push_back({*slot, a, &comp});
            }
        }
    }
    std::unordered_map<const ComponentInstance*, u32> new_slot = slots_after_table(actor_rows, next_actor);
    for (auto& [system, rows] : system_rows)
        new_slot.merge(slots_after_table(std::move(rows), ix.next_row(static_cast<CsNameHash>(system))));

    // F2: the game looks a protected spawn (10000/10100) up by that id, so only its source keeps it; the copy
    // becomes an ordinary spawn of the same team, numbered below like any copied spawn.
    // Only the copied actors are read for spawns; the level's ids are read only when one of them is a spawn.
    model::Document copied_actors;
    for (const Actor* a : sources.value()) copied_actors.actors.push_back(*a);
    const auto source_spawns = model::gameplay::read_gameplay(copied_actors).spawns;
    std::unordered_map<u32, const model::gameplay::Spawn*> protected_sources;
    for (const model::gameplay::Spawn& spawn : source_spawns) {
        if (spawn.kind != model::gameplay::SpawnKind::Protected) continue;
        if (g_refuse_protected_duplicate) {
            return refuse<AuthoredCommand>("E1.DUPLICATE.PROTECTED_SPAWN",
                                           "Spawn point " + std::to_string(spawn.id) + " is a protected spawn: the game "
                                           "looks it up by that id, so a copy cannot take another one, and this level "
                                           "already holds it.");
        }
        protected_sources.emplace(static_cast<u32>(spawn.actor), &spawn);
    }
    std::vector<Diagnostic> spawn_notes;
    std::unordered_set<u32> spawn_ids = source_spawns.empty() ? std::unordered_set<u32>{} : model::gameplay::spawn_ids(doc);
    const SourceLevel source = source_level_of(doc, ix, sources.value());
    CopiedShapes                   shapes(doc);
    std::optional<ShapeKeyPool>    shape_keys;       // read once, only when a copy brings shapes
    std::unordered_map<u64, u64>   shape_copy_of;    // source shape key -> the copy's
    static const CsNameHash        checkpoint_system = codecs::system_of_type("CCheckpointCRWin10");
    std::vector<ActorImage> images;
    for (std::size_t i = 0; i < sources.value().size(); ++i) {
        const Actor& a = *sources.value()[i];
        ActorImage image = image_of(index, a);
        // G7: the copy gets its own type-0 node and +816 row, its word48 a new category-4 index (G4), and its source's
        // shapes under keys of their own. They keep their names: the game looks them up by name on their object.
        Result<std::optional<model::SceneNode>> with_shapes = shapes.node_of(a);
        if (!with_shapes.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
            with_shapes.diagnostics().begin(), with_shapes.diagnostics().end()));
        if (with_shapes.value()) {
            image.scene_node = std::move(with_shapes.value());
            if (!shape_keys) {
                Result<ShapeKeyPool> pool = shape_key_pool(doc);
                if (!pool.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
                    pool.diagnostics().begin(), pool.diagnostics().end()));
                shape_keys = std::move(pool.value());
                for (const auto& [from, to] : copy_of) shape_keys->taken.insert(to);
            }
            for (model::SceneShape& shape : image.scene_node->shapes) {
                const u64    source_key = shape.key;
                const Status claimed = claim_shape_key(shape, copy_of.at(key(a.nodeid)), *shape_keys);
                if (!claimed.ok()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
                    claimed.diagnostics().begin(), claimed.diagnostics().end()));
                shape_copy_of.emplace(source_key, shape.key);
            }
        } else if (image.scene_node) {
            image.scene_node->w48_stock.reset();
            image.scene_node->owned_shapes = 0;
        }
        image.id = ActorId{0};
        image.nodeid = static_cast<ActorNameHash>(copy_of.at(key(a.nodeid)));
        image.name = names[i];
        if (image.parent) {
            if (auto it = copy_of.find(key(*image.parent)); it != copy_of.end()) {
                image.parent = static_cast<ActorNameHash>(it->second);
            }
        }
        for (std::size_t c = 0; c < a.components.size(); ++c) {
            if (auto it = new_slot.find(&a.components[c]); it != new_slot.end()) {
                set_u32_field(image.components[c], codecs::slot_field(), it->second);
            }
        }
        clear_placement_extras(image.components);
        const std::size_t ids_before = spawn_ids.size();
        model::gameplay::renumber_copied_spawn(image.components, spawn_ids);
        if (const auto prot = protected_sources.find(static_cast<u32>(a.id)); prot != protected_sources.end()) {
            const std::string team(model::gameplay::team_name(prot->second->team));
            const std::string spawn = "spawn point " + std::to_string(prot->second->id);
            if (spawn_ids.size() == ids_before) {
                return refuse<AuthoredCommand>("E1.DUPLICATE.PROTECTED_SPAWN",
                                               "The copy of " + spawn + " needs a free " + team + " spawn slot and every one "
                                               "is taken. Delete a " + team + " spawn point, then duplicate again.");
            }
            spawn_notes.push_back(Diagnostic{Severity::Info, "E1.DUPLICATE.SPAWN_RENUMBERED",
                                             "The copy of " + spawn + " is an ordinary " + team + " spawn: the game looks the "
                                             "original up by its id, so only the original keeps it.", {}});
        }
        remap_references(image, copy_of, source);
        // A checkpoint made here is named after its object, so its copy is too: scripts find checkpoints by name.
        // The game's own names stay, because scripts on the copied object look their parts up by them.
        for (ComponentInstance& comp : image.components) {
            if (comp.system == checkpoint_system && static_cast<u64>(comp.instance_name) == key(a.nodeid))
                comp.instance_name = static_cast<Symbol64>(key(image.nodeid));
        }
        record_copied_from(image.components, a.nodeid);
        codecs::store_copied_zone_references(image.components);
        images.push_back(std::move(image));
    }

    // One click on one object is one copy, however many parts come along with it.
    std::unordered_set<u32> copied;
    for (const Actor* a : sources.value()) copied.insert(static_cast<u32>(a->id));
    std::vector<const Actor*> roots;
    for (const Actor* a : sources.value()) {
        const Actor* up = a->parent ? index.actor(*a->parent) : nullptr;
        if (up == nullptr || !copied.contains(static_cast<u32>(up->id))) roots.push_back(a);
    }
    std::string what = roots.size() == 1 && noun ? noun(*roots.front()) : std::string();
    if (what.empty()) what = "object";
    const std::string label = roots.size() == 1 ? "Duplicate " + what
                                                : "Duplicate " + std::to_string(roots.size()) + " objects";
    // 2.7: the copies carry the sources' records whose gate carries, in the same undo entry.
    std::vector<model::FeatureOrigin> carried;
    if (g_origin_mutant != OriginMutant::DuplicateUnmarked && !doc.feature_origins.empty()) {
        std::vector<std::pair<ActorNameHash, ActorNameHash>> copies;
        copies.reserve(sources.value().size());
        for (const Actor* a : sources.value()) {
            copies.emplace_back(a->nodeid, static_cast<ActorNameHash>(copy_of.at(key(a->nodeid))));
        }
        carried = carried_origins(doc, copies);
    }
    if (!shape_copy_of.empty()) {
        for (ActorImage& image : images) remap_symbols(image, shape_copy_of);
    }
    Result<AuthoredCommand> out = insert(doc, std::move(images), label, {}, {}, carried);
    if (out.has_value()) {
        for (Diagnostic& d : spawn_notes) out.add(std::move(d));
    }
    return out;
}

Result<AuthoredCommand> author_split_piece(const Document& doc, ActorId source_id, std::string name, u64 piece_asset,
                                          const std::string& label) {
    const Actor* source = model::find_actor(doc, source_id);
    const std::optional<FieldId> asset_field = codecs::record_field_id(codecs::static_instance_system(), "asset");
    if (source == nullptr || !asset_field) return refuse<AuthoredCommand>("UI.SPLIT.NOT_A_PROP", "The split's prop is not a static prop.");
    if (names_taken(doc).contains(static_cast<u64>(rad_hash(name)))) {
        return refuse<AuthoredCommand>("UI.SPLIT.NAME_TAKEN", "An object named " + name + " already exists.");
    }
    static const std::unordered_set<u64> stack = [] {
        std::unordered_set<u64> systems{static_cast<u64>(codecs::actor_extras_system())};
        for (const char* type : {"CTransformCRWin10", "CStaticInstanceModelCRWin10", "CFrustumCullCRWin10", "COcclusionCullCRWin10",
                                 "CLevelAABBCRWin10"})
            systems.insert(static_cast<u64>(codecs::system_of_type(type)));
        return systems;
    }();
    u32 next_actor = 0;
    std::unordered_map<u64, u32> next_row;
    for (const Actor& a : doc.actors) {
        for (const ComponentInstance& comp : a.components) {
            const std::optional<u32> slot = row_slot(comp);
            if (!slot) continue;
            u32& next = is_actor_extras(comp) ? next_actor : next_row[static_cast<u64>(comp.system)];
            next = std::max(next, *slot + 1);
        }
    }
    const Index index(doc);
    ActorImage image = image_of(index, *source);
    image.id = ActorId{0};
    image.name = std::move(name);
    image.nodeid = static_cast<ActorNameHash>(static_cast<u64>(rad_hash(image.name)));
    image.scene_rows.clear();
    std::erase_if(image.components, [](const ComponentInstance& c) { return !stack.contains(static_cast<u64>(c.system)); });
    bool placed = false;
    for (ComponentInstance& comp : image.components) {
        if (row_slot(comp)) set_u32_field(comp, codecs::slot_field(), is_actor_extras(comp) ? next_actor++ : next_row[static_cast<u64>(comp.system)]++);
        if (comp.system != codecs::static_instance_system()) continue;
        for (auto& [field, value] : comp.fields) {
            if (field != *asset_field) continue;
            value.v = Symbol64{piece_asset};
            placed = true;
        }
    }
    if (!placed) return refuse<AuthoredCommand>("UI.SPLIT.NOT_A_PROP", "The split's prop draws no model.");
    clear_placement_extras(image.components);
    if (image.scene_node) {
        image.scene_node->w48_stock.reset();
        image.scene_node->ref_pose = source->transform;
        image.scene_node->shapes.clear();
        image.scene_node->owned_shapes = 0;
    }
    std::vector<ActorImage> images;
    images.push_back(std::move(image));
    return insert(doc, std::move(images), label);
}

namespace {

struct EnteringSlots {
    std::vector<u32>  slot;
    std::vector<bool> returning;
};

// The final actor-table slot of each entering nodeid. One the level held at import, now deleted, returns to
// its stock place: right after the live actor that preceded it in the import table, so stripping actors and
// re-adding them restores the stock table. Every other one appends, after the returning ones.
EnteringSlots entering_actor_slots(const Document& doc, std::span<const u64> entering) {
    const std::unordered_map<u64, u32> stock = codecs::import_actor_slots(doc);
    std::optional<u32> last_slot;
    std::vector<std::pair<u32, u32>> recorded;   // (import slot, current slot) of live actors
    for (const Actor& a : doc.actors) {
        const std::optional<u32> slot = codecs::declared_actor_slot(a);
        if (!slot) continue;
        last_slot = std::max(last_slot.value_or(0), *slot);
        if (const auto it = stock.find(key(a.nodeid)); it != stock.end()) recorded.emplace_back(it->second, *slot);
    }
    std::sort(recorded.begin(), recorded.end());
    std::vector<i64> latest_before(recorded.size() + 1, -1);   // [k]: highest current slot among the first k
    for (std::size_t k = 0; k < recorded.size(); ++k) latest_before[k + 1] = std::max<i64>(latest_before[k], recorded[k].second);
    // Live actors of the import, in import order, give each returning actor its predecessor. Without any,
    // the level's actors did not come from that import and the record says nothing about where to go.
    struct Returning { i64 after; u32 stock; std::size_t index; };
    std::vector<Returning> returning;
    std::vector<std::size_t> appending;
    for (std::size_t i = 0; i < entering.size(); ++i) {
        const auto it = stock.find(entering[i]);
        if (it == stock.end() || recorded.empty()) {
            appending.push_back(i);
            continue;
        }
        const auto before = std::lower_bound(recorded.begin(), recorded.end(), std::pair<u32, u32>{it->second, 0});
        returning.push_back({latest_before[static_cast<std::size_t>(before - recorded.begin())], it->second, i});
    }
    std::sort(returning.begin(), returning.end(),
              [](const Returning& a, const Returning& b) { return a.after != b.after ? a.after < b.after : a.stock < b.stock; });
    EnteringSlots out{std::vector<u32>(entering.size()), std::vector<bool>(entering.size(), false)};
    for (std::size_t rank = 0; rank < returning.size(); ++rank) {
        out.slot[returning[rank].index] = static_cast<u32>(returning[rank].after + 1 + static_cast<i64>(rank));
        out.returning[returning[rank].index] = true;
    }
    u32 next = (last_slot ? *last_slot + 1 : 0) + static_cast<u32>(returning.size());
    for (std::size_t i : appending) out.slot[i] = next++;
    return out;
}

// A returning actor that stands at its import pose is the imported actor again, so its +816 words are its
// stock row's, the PVS index included (G4 keeps it on a level that keeps its PVS). Elsewhere its bits would
// describe another spot, and it keeps the donor's words with no stock index (a transplant).
void restore_stock_row(model::SceneNode& node, const codecs::SceneTransform& stock) {
    node.w0 = stock.word0;
    node.w8 = stock.word8;
    node.w52 = stock.word52;
    node.has_w48 = stock.word48 != codecs::kNoWord48;
    if (node.has_w48) node.w48_stock = stock.word48;
    else node.w48_stock.reset();
}

}  // namespace

Result<AuthoredCommand> author_insert_kit_actors(const Document& doc, std::vector<KitActor> actors,
                                                 std::span<const model::Resource> table_states, const std::string& label,
                                                 std::span<const std::pair<u64, u64>> aliases, CompoundTables* earlier_parts) {
    if (actors.empty() && aliases.empty()) return refuse<AuthoredCommand>("E1.EDIT.EMPTY", "The gesture changed nothing.");
    std::vector<ComponentInstance> all;
    for (const KitActor& a : actors) all.insert(all.end(), a.components.begin(), a.components.end());
    Result<std::vector<model::BodyPatch>> tables = table_patches(doc, all, table_states, label, earlier_parts);
    if (!tables.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
        tables.diagnostics().begin(), tables.diagnostics().end()));

    // The kit's component rows go after everything the level holds, in kit order, so its rows of one system
    // stay adjacent and the level's own slots never move.
    std::unordered_map<u64, u32> next_row;
    for (const Actor& a : doc.actors) {
        for (const ComponentInstance& comp : a.components) {
            const std::optional<u32> slot = row_slot(comp);
            if (slot && !is_actor_extras(comp)) {
                u32& next = next_row[static_cast<u64>(comp.system)];
                next = std::max(next, *slot + 1);
            }
        }
    }
    std::vector<u64> entering;
    entering.reserve(actors.size());
    for (const KitActor& a : actors) entering.push_back(static_cast<u64>(a.nodeid));
    const EnteringSlots actor_slots = entering_actor_slots(doc, entering);
    std::optional<std::unordered_map<u64, codecs::SceneTransform>> stock_rows;
    std::optional<std::unordered_map<u64, Trs>> import_poses;
    if (std::find(actor_slots.returning.begin(), actor_slots.returning.end(), true) != actor_slots.returning.end()) {
        Result<std::unordered_map<u64, codecs::SceneTransform>> rows = codecs::stock_rows_by_nodeid(doc);
        if (!rows.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(rows.diagnostics().begin(), rows.diagnostics().end()));
        stock_rows = std::move(rows.value());
        import_poses = codecs::import_pose_map(doc);
    }
    std::size_t entering_index = 0;
    const std::unordered_set<u64> taken = names_taken(doc);
    std::vector<ActorImage> images;
    images.reserve(actors.size());
    for (KitActor& a : actors) {
        if (taken.contains(static_cast<u64>(a.nodeid))) {
            return refuse<AuthoredCommand>("E1.KIT.NAME_TAKEN", "This level already holds an object named " + persistence::shown_actor_name(a.name) + ".",
                                           a.name);
        }
        ActorImage image;
        image.nodeid = a.nodeid;
        image.name = std::move(a.name);
        image.parent = a.parent;
        image.transform = a.transform;
        image.components = std::move(a.components);
        image.scene_node = std::move(a.scene_node);
        forget_copied_from(image.components);
        bool has_extras = false;
        const bool returning = actor_slots.returning[entering_index];
        const u32 actor_slot = actor_slots.slot[entering_index++];
        if (returning && image.scene_node && import_poses) {
            const auto pose = import_poses->find(key(image.nodeid));
            const auto row = stock_rows->find(key(image.nodeid));
            if (pose != import_poses->end() && row != stock_rows->end() && std::memcmp(&pose->second, &image.transform, sizeof(Trs)) == 0) {
                restore_stock_row(*image.scene_node, row->second);
            }
        }
        for (ComponentInstance& comp : image.components) {
            if (is_actor_extras(comp)) {
                has_extras = true;
                set_u32_field(comp, codecs::slot_field(), actor_slot);
            } else if (row_slot(comp)) {
                set_u32_field(comp, codecs::slot_field(), next_row[static_cast<u64>(comp.system)]++);
            }
        }
        if (!has_extras) {
            ComponentInstance extras;
            extras.system = codecs::actor_extras_system();
            extras.instance_name = codecs::actor_extras_instance_name();
            set_u32_field(extras, codecs::slot_field(), actor_slot);
            image.components.push_back(std::move(extras));
        }
        images.push_back(std::move(image));
    }
    return insert(doc, std::move(images), label, std::move(tables.value()), aliases);
}

std::optional<u64> copied_nodeid(std::string_view name) {
    constexpr std::string_view kPrefix = "actor_";
    constexpr std::size_t      kDigits = 16;
    name.remove_prefix(name.find_last_of('/') + 1);
    if (!name.starts_with(kPrefix) || name.size() < kPrefix.size() + kDigits) return std::nullopt;
    const std::string_view hex = name.substr(kPrefix.size(), kDigits);
    const std::string_view copy = name.substr(kPrefix.size() + kDigits);
    if (!copy.empty()) {
        const std::string_view digits =
            copy.size() > 3 && copy.starts_with("_(") && copy.ends_with(')') ? copy.substr(2, copy.size() - 3) : std::string_view{};
        if (digits.empty() || !std::ranges::all_of(digits, [](char c) { return c >= '0' && c <= '9'; })) return std::nullopt;
    }
    u64 nodeid = 0;
    const auto [end, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), nodeid, 16);
    if (ec != std::errc{} || end != hex.data() + hex.size()) return std::nullopt;
    return nodeid;
}

std::string readable_actor_name(std::string_view name) {
    if (copied_nodeid(name)) return "object";
    if (const persistence::ShownActorName shown = persistence::shown_actor_view(name); shown.minted()) return std::string(shown.view());
    std::string out(name.substr(name.find_last_of('/') + 1));
    std::replace(out.begin(), out.end(), '_', ' ');
    return out;
}

// A re-minted shape key: the template's own fields that named the old key name the new one.
static void rename_shape_references(std::vector<ComponentInstance>& components, u64 from, u64 to) {
    for (ComponentInstance& comp : components) {
        for (auto& [field, value] : comp.fields) {
            auto* sym = std::get_if<Symbol64>(&value.v);
            if (sym != nullptr && static_cast<u64>(*sym) == from) *sym = static_cast<Symbol64>(to);
        }
    }
}

// The template's scene node for the actor placed as `placed_nodeid`: keys the target already holds are
// re-minted (placing one template twice), and the export holds the node to every shape it brought.
static Result<model::SceneNode> placed_scene_node(const Document& doc, const model::SceneNode& source, u64 placed_nodeid,
                                                  std::vector<ComponentInstance>& components) {
    model::SceneNode node = source;
    node.w48_stock.reset();
    node.owned_shapes = static_cast<u32>(node.shapes.size());
    if (node.shapes.empty()) return Result<model::SceneNode>(std::move(node));
    Result<ShapeKeyPool> pool = shape_key_pool(doc);
    if (!pool.has_value()) return Result<model::SceneNode>(std::vector<Diagnostic>(
        pool.diagnostics().begin(), pool.diagnostics().end()));
    pool.value().taken.insert(placed_nodeid);
    // The level a template came from may be loaded beside this one, so its keys are never free.
    for (const model::SceneShape& shape : node.shapes) pool.value().co_loaded.insert(shape.key);
    for (model::SceneShape& shape : node.shapes) {
        const u64    was = shape.key;
        const Status claimed = claim_shape_key(shape, placed_nodeid, pool.value());
        if (!claimed.ok()) return Result<model::SceneNode>(std::vector<Diagnostic>(
            claimed.diagnostics().begin(), claimed.diagnostics().end()));
        if (shape.key != was) rename_shape_references(components, was, shape.key);
    }
    return Result<model::SceneNode>(std::move(node));
}

Result<AuthoredCommand> author_add(const Document& doc, const ActorTemplate& tmpl, const Trs& at,
                                   std::string_view map_name) {
    return author_add(doc, tmpl, at, map_name, {});
}

Result<AuthoredCommand> author_add(const Document& doc, const ActorTemplate& tmpl, const Trs& at,
                                   std::string_view map_name, std::string step) {
    // A system the level does not declare has no table to hold the row, and the export would refuse
    // the whole level for it: the table comes from the template's level, or the add is refused here.
    Result<std::vector<model::BodyPatch>> tables = table_patches(doc, tmpl.components, tmpl.table_states, tmpl.name);
    if (!tables.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
        tables.diagnostics().begin(), tables.diagnostics().end()));

    // Place it after the last actor with the same component systems and the same liveness: each
    // row then lands inside a block of rows like it, so it never starts a live run (L-11). With no
    // such actor it goes at the end.
    const std::unordered_set<u64> wanted = systems_of(tmpl.components);
    const auto has_wanted_systems = [&wanted](const std::vector<ComponentInstance>& components) {
        return std::ranges::all_of(components, [&](const ComponentInstance& c) { return is_actor_extras(c) || wanted.contains(static_cast<u64>(c.system)); })
               && systems_of(components).size() == wanted.size();
    };
    const bool                    live = is_live(tmpl.components);
    const model::DocIndex&                ix = live_index(doc);
    const std::span<const model::SlotRef> in_slot_order = ix.actor_slots_from(0);
    const Actor* anchor = nullptr;
    std::optional<u32> anchor_slot;
    for (const model::SlotRef& ref : std::views::reverse(in_slot_order)) {
        const Actor* a = actor_at(doc, ix, ref.actor);
        if (a == nullptr || is_live(*a) != live || !has_wanted_systems(a->components)) continue;
        anchor = a;
        anchor_slot = ref.slot;
        break;
    }

    std::unordered_map<u64, u32> row_after;   // system -> the row slot the new row takes
    if (anchor != nullptr) {
        for (const ComponentInstance& comp : anchor->components) {
            const std::optional<u32> slot = row_slot(comp);
            if (!slot || is_actor_extras(comp)) continue;
            u32& at_slot = row_after[static_cast<u64>(comp.system)];
            at_slot = std::max(at_slot, *slot + 1);
        }
    } else {
        for (const Actor& a : doc.actors) {
            for (const ComponentInstance& comp : a.components) {
                if (is_actor_extras(comp) || !row_slot(comp) || !wanted.contains(static_cast<u64>(comp.system))) {
                    continue;
                }
                ++row_after[static_cast<u64>(comp.system)];
            }
        }
    }

    LiveNames           taken{ix, {}};
    u32                 number = 1;
    Result<std::string> name = fresh_name(taken, map_name, name_base(tmpl.name, tmpl.source), number);
    if (!name.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
        name.diagnostics().begin(), name.diagnostics().end()));

    ActorImage image;
    image.nodeid = static_cast<ActorNameHash>(static_cast<u64>(rad_hash(name.value())));
    image.name = name.value();
    image.transform = at;
    image.components = tmpl.components;
    if (tmpl.source_pose) model::carry_platform_rows(image.components, *tmpl.source_pose, at);
    codecs::store_copied_zone_references(image.components);
    if (tmpl.from_this_level) {
        record_copied_from(image.components, tmpl.source);
    } else {
        forget_copied_from(image.components);
    }
    clear_placement_extras(image.components);
    static const CsNameHash spawn_system = codecs::system_of_type("CR15SpawnPointCRWin10");
    if (wanted.contains(static_cast<u64>(spawn_system))) {
        std::unordered_set<u32> spawn_ids = model::gameplay::spawn_ids(doc);
        model::gameplay::renumber_copied_spawn(image.components, spawn_ids);
    }
    if (tmpl.scene_node) {
        Result<model::SceneNode> node = placed_scene_node(doc, *tmpl.scene_node, key(image.nodeid), image.components);
        if (!node.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
            node.diagnostics().begin(), node.diagnostics().end()));
        image.scene_node = std::move(node.value());
    }

    const u32 actor_at = anchor_slot ? *anchor_slot + 1 : ix.next_actor_slot();
    bool has_extras = false;
    for (ComponentInstance& comp : image.components) {
        if (is_actor_extras(comp)) {
            has_extras = true;
            set_u32_field(comp, codecs::slot_field(), actor_at);
        } else if (row_slot(comp)) {
            // Two rows of one system on the template land in order after the anchor's.
            u32& next = row_after[static_cast<u64>(comp.system)];
            set_u32_field(comp, codecs::slot_field(), next++);
        }
    }
    if (!has_extras) {
        ComponentInstance extras;
        extras.system = codecs::actor_extras_system();
        extras.instance_name = codecs::actor_extras_instance_name();
        set_u32_field(extras, codecs::slot_field(), actor_at);
        image.components.push_back(std::move(extras));
        if (tmpl.from_this_level) record_copied_from(image.components, tmpl.source);
    }
    remap_symbols(image, {{key(tmpl.source), key(image.nodeid)}});

    std::vector<model::BodyPatch> closure = std::move(tables.value());
    if (tmpl.closure) {
        Result<std::vector<model::BodyPatch>> patches = tmpl.closure(doc, image);
        if (!patches.has_value()) {
            return Result<AuthoredCommand>(
                std::vector<Diagnostic>(patches.diagnostics().begin(), patches.diagnostics().end()));
        }
        for (model::BodyPatch& patch : patches.value()) closure.push_back(std::move(patch));
    }
    std::vector<ActorImage> images;
    images.push_back(std::move(image));
    if (step.empty()) step = "Add " + readable_actor_name(name.value());
    return with_notes(insert(doc, std::move(images), std::move(step), std::move(closure)), tables);
}

Result<AuthoredCommand> author_reparent(const Document& doc, std::span<const ActorId> ids,
                                        ActorId parent) {
    const LiveView index{doc, live_index(doc)};
    const Actor* new_parent = nullptr;
    if (static_cast<u32>(parent) != 0) {
        new_parent = index.actor(parent);
        if (new_parent == nullptr) {
            return refuse<AuthoredCommand>("E1.REPARENT.NO_PARENT",
                                           "The new parent is no longer in the level.");
        }
    }
    std::vector<ParentRow> rows;
    for (ActorId id : ids) {
        const Actor* a = index.actor(id);
        if (a == nullptr) {
            return refuse<AuthoredCommand>("E1.EDIT.NO_ACTOR",
                                           "The selection names an actor that is no longer in the level.");
        }
        // The new parent may not sit inside the subtree being moved under it.
        for (const Actor* walk = new_parent; walk != nullptr;
             walk = walk->parent ? index.actor(*walk->parent) : nullptr) {
            if (walk == a) {
                return refuse<AuthoredCommand>("E1.REPARENT.CYCLE",
                                               "An actor cannot be moved under its own child.",
                                               a->name);
            }
        }
        const std::optional<ActorId> after =
            new_parent ? std::optional<ActorId>(new_parent->id) : std::nullopt;
        if (a->parent == after) continue;
        ParentRow row;
        row.actor = a->id;
        row.nodeid = a->nodeid;
        row.before = a->parent;
        row.before_nodeid = index.parent_nodeid(*a);
        row.after = after;
        if (new_parent) row.after_nodeid = new_parent->nodeid;
        rows.push_back(row);
    }
    if (rows.empty()) {
        return refuse<AuthoredCommand>("E1.REPARENT.UNCHANGED",
                                       "Every selected actor already has this parent.");
    }
    return Result<AuthoredCommand>(make_reparent(std::move(rows)));
}

// A row entering an existing table goes right after the last row a live actor owns, so it extends
// a live run instead of starting one (L-11); with no live row it goes at the end. The receiver's own rows count as
// live: they re-enter with it, so a second row on an actor that is not live must not take its first row's slot.
// `freed` are slots rows have left since `doc`, each counted after the ones before it.
u32 entering_row_slot(const Document& doc, CsNameHash system, ActorId receiver, std::span<const u32> freed = {}) {
    u32 rows = 0;
    const model::DocIndex& ix = live_index(doc);
    const std::span<const model::SlotRef> held = ix.slots_from(system, 0);
    for (auto row = held.rbegin(); row != held.rend(); ++row) {   // freed slots keep the order, so the first live row is the last one
        std::optional<u32> slot = row->slot;
        for (const u32 left : freed) {
            if (slot && *slot == left) slot.reset();
            else if (slot && *slot > left) --*slot;
        }
        if (!slot) continue;
        ++rows;
        if (row->actor == receiver) return *slot + 1;
        if (const Actor* a = actor_at(doc, ix, row->actor); a != nullptr && is_live(*a)) return *slot + 1;
    }
    return rows;
}

namespace {

const ComponentInstance* extras_of(const std::vector<ComponentInstance>& comps) {
    const auto it = std::find_if(comps.begin(), comps.end(), is_actor_extras);
    return it != comps.end() ? &*it : nullptr;
}

std::optional<ParkedRows> parked_rows_of(const Actor& actor) {
    const ComponentInstance* extras = extras_of(actor.components);
    if (extras == nullptr) return std::nullopt;
    for (const auto& [field, value] : extras->fields) {
        if (field != codecs::parked_grab_field()) continue;
        const auto* bytes = std::get_if<std::vector<u8>>(&value.v);
        return bytes != nullptr ? decode_parked_rows(*bytes) : std::nullopt;
    }
    return std::nullopt;
}

// Sets or (with nullopt) removes the parked rows on the image's actor-table row.
void put_parked_rows(ActorImage& image, std::optional<std::vector<u8>> bytes) {
    for (ComponentInstance& comp : image.components) {
        if (!is_actor_extras(comp)) continue;
        const auto at = std::lower_bound(comp.fields.begin(), comp.fields.end(), codecs::parked_grab_field(),
                                         [](const auto& held, FieldId id) { return held.first < id; });
        const bool held = at != comp.fields.end() && at->first == codecs::parked_grab_field();
        if (!bytes) {
            if (held) comp.fields.erase(at);
            return;
        }
        model::FieldValue value;
        value.kind = registry::ValueKind::Bytes;
        value.v = std::move(*bytes);
        if (held) at->second = std::move(value);
        else comp.fields.emplace(at, codecs::parked_grab_field(), std::move(value));
        return;
    }
}

u32 rows_in_system(const Document& doc, CsNameHash system) {
    u32 rows = 0;
    for (const Actor& a : doc.actors) {
        for (const ComponentInstance& comp : a.components) rows += comp.system == system && !is_actor_extras(comp);
    }
    return rows;
}

bool same_body(const model::ModelFragment& a, const model::ModelFragment& b) {
    const auto* x = std::get_if<model::OpaqueBody>(&a);
    const auto* y = std::get_if<model::OpaqueBody>(&b);
    if (x == nullptr || y == nullptr || x->layout != y->layout || x->fields.size() != y->fields.size()) return false;
    for (std::size_t i = 0; i < x->fields.size(); ++i) {
        const model::OpaqueRawField& f = x->fields[i];
        const model::OpaqueRawField& g = y->fields[i];
        if (f.id != g.id || f.kind != g.kind || f.bytes != g.bytes) return false;
    }
    return true;
}

// The rows off takes away and the state of every table they leave, as it stands. A table they empty
// stays declared; `withdrawn` is only true in projects saved before that, and on puts such a table back.
Result<ParkedRows> park(const Document& doc, const Actor& actor, std::span<const ComponentInstance* const> leaving) {
    ParkedRows parked;
    parked.owner = actor.nodeid;
    std::unordered_set<u64> seen;
    for (const ComponentInstance* comp : leaving) {
        parked.rows.push_back(*comp);
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(comp->system);
        if (emitter == nullptr || !seen.insert(static_cast<u64>(comp->system)).second) continue;
        const model::Resource* state = table_state(doc, emitter->type_name);
        if (state == nullptr) continue;
        ParkedTable table;
        table.state = *state;
        // Recorded for every table: another object's off may withdraw it before this one's on.
        const codecs::ComponentSpaceKey* space_key = codecs::component_space_key(comp->system);
        const std::optional<std::size_t> at = space_key ? codecs::space_position(doc, space_key->key) : std::nullopt;
        if (at) {
            table.space_key = space_key->key;
            table.space_at = *at;
        }
        parked.tables.push_back(std::move(table));
    }
    return Result<ParkedRows>(std::move(parked));
}

struct Entering {
    std::vector<ComponentInstance> rows;
    std::vector<model::BodyPatch>  bodies;
};

// Grabbable on from the rows off parked: each row goes back to its slot and each emptied table
// comes back with its declaration where it stood, so an object toggled off and on is unchanged.
Result<Entering> unpark(const Document& doc, const Actor& actor, ParkedRows parked) {
    using model::BodyPatch;
    Entering out;
    const bool same_actor = parked.owner == actor.nodeid;
    std::unordered_set<u64> restored;   // tables recreated from their kept state
    std::unordered_set<u64> as_left;    // tables whose state is still what it was when the rows left
    std::vector<u64>         keys;
    std::vector<std::size_t> at;
    for (ParkedTable& table : parked.tables) {
        const auto present = std::find_if(doc.resources.begin(), doc.resources.end(), [&](const model::Resource& r) {
            return r.kind == table.state.kind && r.name == table.state.name;
        });
        if (present != doc.resources.end()) {
            // The rows fitted this exact state before: growing it again would rewrite its capacity.
            if (same_body(present->body, table.state.body)) as_left.insert(static_cast<u64>(table.state.name));
            continue;
        }
        if (table.space_key == 0) continue;
        BodyPatch patch;
        patch.kind = table.state.kind;
        patch.name = table.state.name;
        patch.before = table.state.body;
        patch.after = std::move(table.state.body);
        patch.creates = true;
        out.bodies.push_back(std::move(patch));
        restored.insert(static_cast<u64>(table.state.name));
        as_left.insert(static_cast<u64>(table.state.name));
        keys.push_back(table.space_key);
        at.push_back(table.space_at);
    }
    if (!keys.empty()) {
        Result<std::optional<BodyPatch>> space = space_patch(doc, keys, {}, at);
        if (!space.has_value()) return Result<Entering>(std::vector<Diagnostic>(space.diagnostics().begin(), space.diagnostics().end()));
        if (space.value()) out.bodies.push_back(std::move(*space.value()));
    }
    std::vector<ComponentInstance> unrestored;
    for (const ComponentInstance& row : parked.rows) {
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(row.system);
        if (emitter == nullptr || !restored.contains(static_cast<u64>(rad_hash(emitter->type_name)))) unrestored.push_back(row);
    }
    Result<std::vector<BodyPatch>> tables = table_patches(doc, unrestored, {}, actor.name);
    if (!tables.has_value()) return Result<Entering>(std::vector<Diagnostic>(tables.diagnostics().begin(), tables.diagnostics().end()));
    for (BodyPatch& p : tables.value()) out.bodies.push_back(std::move(p));

    std::unordered_map<u64, u32> next_slot;
    for (ComponentInstance& row : parked.rows) {
        const std::optional<u32> slot = row_slot(row);
        if (!slot) continue;
        if (same_actor) {
            set_u32_field(row, codecs::slot_field(), std::min(*slot, rows_in_system(doc, row.system)));
            continue;
        }
        const auto [it, fresh] = next_slot.try_emplace(static_cast<u64>(row.system), 0);
        if (fresh) it->second = entering_row_slot(doc, row.system, actor.id);
        set_u32_field(row, codecs::slot_field(), it->second++);
    }
    ActorImage rows;
    rows.components = std::move(parked.rows);
    if (!same_actor) remap_symbols(rows, {{key(parked.owner), key(actor.nodeid)}});
    ActorImage growing;
    for (const ComponentInstance& row : rows.components) {
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(row.system);
        if (emitter == nullptr || !as_left.contains(static_cast<u64>(rad_hash(emitter->type_name)))) growing.components.push_back(row);
    }
    Result<std::vector<BodyPatch>> capacity = capacity_patches(doc, {growing});
    if (!capacity.has_value()) return Result<Entering>(std::vector<Diagnostic>(capacity.diagnostics().begin(), capacity.diagnostics().end()));
    for (BodyPatch& p : capacity.value()) out.bodies.push_back(std::move(p));
    out.rows = std::move(rows.components);
    return Result<Entering>(std::move(out));
}

// `donor`'s rows of the given systems that `actor` lacks, re-keyed to `actor`, with the tables they need.
// `beside_held`: a donor row enters beside the actor's rows of its system instead of yielding to them.
Result<Entering> rows_from_donor(const Document& doc, const Actor& actor, const ActorTemplate& donor,
                                 const std::function<bool(CsNameHash)>& wanted, CompoundTables* earlier_parts = nullptr,
                                 bool beside_held = false) {
    using Patches = std::vector<model::BodyPatch>;
    const std::unordered_set<u64> held = systems_of(actor.components);
    ActorImage rows;
    for (const ComponentInstance& comp : donor.components) {
        if (wanted(comp.system) && (beside_held || !held.contains(static_cast<u64>(comp.system)))) rows.components.push_back(comp);
    }
    Result<Patches> tables = table_patches(doc, rows.components, donor.table_states, actor.name, earlier_parts);
    if (!tables.has_value()) return Result<Entering>(std::vector<Diagnostic>(tables.diagnostics().begin(), tables.diagnostics().end()));
    std::unordered_map<u64, u32> next_slot;
    for (ComponentInstance& comp : rows.components) {
        if (!row_slot(comp)) continue;
        const auto [it, fresh] = next_slot.try_emplace(static_cast<u64>(comp.system), 0);
        if (fresh) it->second = entering_row_slot(doc, comp.system, actor.id);
        set_u32_field(comp, codecs::slot_field(), it->second++);
    }
    remap_symbols(rows, {{key(donor.source), key(actor.nodeid)}});
    Result<Patches> capacity = capacity_patches(doc, {rows});
    if (!capacity.has_value()) return Result<Entering>(std::vector<Diagnostic>(capacity.diagnostics().begin(), capacity.diagnostics().end()));
    Entering out;
    out.bodies = std::move(tables.value());
    for (model::BodyPatch& p : capacity.value()) out.bodies.push_back(std::move(p));
    out.rows = std::move(rows.components);
    return Result<Entering>(std::move(out));
}

Result<Entering> from_donor(const Document& doc, const Actor& actor, const ActorTemplate& donor) {
    Actor gained;
    const std::unordered_set<u64> held = systems_of(actor.components);
    for (const ComponentInstance& comp : donor.components) {
        if (model::physics::is_grab_system(comp.system) && !held.contains(static_cast<u64>(comp.system))) gained.components.push_back(comp);
    }
    if (!model::physics::is_grabbable(gained)) {
        return refuse<Entering>("E1.GRAB.NO_DONOR", "The object the grab components would be copied from is not grabbable.",
                                donor.name);
    }
    return rows_from_donor(doc, actor, donor, [](CsNameHash system) { return model::physics::is_grab_system(system); });
}

// The actor and its subtree leave and re-enter under the same ids, `actor_id` with `gained` added and
// `parked` (when given) as its kept grab rows, so undo is exact.
Result<AuthoredCommand> reenter_with_rows(const Document&, const Index& index, ActorId actor_id, Entering gained,
                                          std::optional<std::optional<std::vector<u8>>> parked, bool drop_grab,
                                          const std::string& label) {
    // The engine parent link is only re-made for actors in the set, so the subtree travels along.
    Result<std::vector<const Actor*>> subtree = with_subtrees(index, std::span<const ActorId>(&actor_id, 1));
    if (!subtree.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
        subtree.diagnostics().begin(), subtree.diagnostics().end()));
    std::vector<ActorImage> before;
    for (const Actor* a : subtree.value()) before.push_back(image_of(index, *a));
    std::vector<ActorImage> after = before;
    for (ActorImage& image : after) {
        if (image.id != actor_id) continue;
        image.components.insert(image.components.end(), gained.rows.begin(), gained.rows.end());
        if (drop_grab) std::erase_if(image.components, [](const ComponentInstance& c) { return model::physics::is_grab_system(c.system); });
        if (parked) put_parked_rows(image, std::move(*parked));
    }
    std::vector<AuthoredCommand> parts;
    parts.push_back(make_actor_set(Direction::Remove, std::move(before), slot_keys(), {}, {}, label));
    parts.push_back(make_actor_set(Direction::Insert, std::move(after), slot_keys(), {}, std::move(gained.bodies), label));
    if (parts[0].command == nullptr || parts[1].command == nullptr) {
        return refuse<AuthoredCommand>("E1.JOURNAL.UNWRITABLE", "This edit touches a table state the journal cannot record.");
    }
    return Result<AuthoredCommand>(make_compound(std::move(parts), label));
}

}  // namespace

Result<AuthoredCommand> author_add_rows(const Document& doc, ActorId id, const ActorTemplate& donor,
                                        std::span<const CsNameHash> systems, const std::string& label,
                                        CompoundTables* earlier_parts) {
    const Index index(doc);
    const Actor* actor = index.actor(id);
    if (actor == nullptr) return refuse<AuthoredCommand>("E1.EDIT.NO_ACTOR", "The object is no longer in the level.");
    std::unordered_set<u64> wanted;
    for (CsNameHash system : systems) wanted.insert(static_cast<u64>(system));
    Result<Entering> gained =
        rows_from_donor(doc, *actor, donor, [&](CsNameHash s) { return wanted.contains(static_cast<u64>(s)); }, earlier_parts);
    if (!gained.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(gained.diagnostics().begin(), gained.diagnostics().end()));
    if (gained.value().rows.empty()) return refuse<AuthoredCommand>("E1.EDIT.EMPTY", "The object already has those components.", actor->name);
    return reenter_with_rows(doc, index, id, std::move(gained.value()), std::nullopt, false, label);
}

namespace {
std::string_view display_type(std::string_view type_name);
}

Result<AuthoredCommand> author_graft_rows(const Document& doc, ActorId id, const ActorTemplate& donor, const std::string& label,
                                          CompoundTables* earlier_parts) {
    const Index index(doc);
    const Actor* actor = index.actor(id);
    if (actor == nullptr) return refuse<AuthoredCommand>("E1.EDIT.NO_ACTOR", "The object is no longer in the level.");
    if (donor.components.empty()) return refuse<AuthoredCommand>("E1.EDIT.EMPTY", "There are no components to add.", actor->name);
    for (const ComponentInstance& comp : donor.components) {
        if (model::find_component(*actor, comp.system, comp.instance_name) != nullptr) {
            const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(comp.system);
            const std::string type = emitter != nullptr ? std::string(display_type(emitter->type_name)) : std::string("component");
            const std::string who = actor->name.empty() ? std::string("this object") : "\"" + readable_actor_name(actor->name) + "\"";
            return refuse<AuthoredCommand>("E1.EDIT.ROW_HELD",
                                           "The kit's " + type + " was not added to " + who + ": it already has one under the "
                                               "same instance name. Remove that component from it, then insert the kit again.",
                                           actor->name);
        }
    }
    Result<Entering> gained = rows_from_donor(doc, *actor, donor, [](CsNameHash) { return true; }, earlier_parts, true);
    if (!gained.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(gained.diagnostics().begin(), gained.diagnostics().end()));
    return reenter_with_rows(doc, index, id, std::move(gained.value()), std::nullopt, false, label);
}

bool has_parked_grab_rows(const model::Actor& actor) { return parked_rows_of(actor).has_value(); }

namespace {
Result<AuthoredCommand> replace_component_with(const Document& doc, ActorId id, std::vector<ComponentInstance> after_rows,
                                               std::vector<model::BodyPatch> bodies, const std::string& label) {
    const Index index(doc);
    const Actor* actor = index.actor(id);
    if (actor == nullptr) return refuse<AuthoredCommand>("E1.EDIT.NO_ACTOR", "The object is no longer in the level.");
    Result<std::vector<const Actor*>> subtree = with_subtrees(index, std::span<const ActorId>(&id, 1));
    if (!subtree.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
        subtree.diagnostics().begin(), subtree.diagnostics().end()));
    std::vector<ActorImage> before;
    for (const Actor* a : subtree.value()) before.push_back(image_of(index, *a));
    std::vector<ActorImage> after = before;
    std::size_t replaced = 0;
    for (ActorImage& image : after) {
        if (image.id != id) continue;
        for (ComponentInstance& row : after_rows) {
            const auto c = std::ranges::find_if(image.components, [&](const ComponentInstance& x) {
                return x.system == row.system && x.instance_name == row.instance_name;
            });
            if (c == image.components.end()) break;
            seat_bitmap_bit(row);
            *c = std::move(row);
            ++replaced;
        }
    }
    if (after_rows.empty() || replaced != after_rows.size()) return refuse<AuthoredCommand>("E1.EDIT.NO_COMPONENT", "The object no longer carries that component.", actor->name);
    std::vector<AuthoredCommand> parts;
    parts.push_back(make_actor_set(Direction::Remove, std::move(before), slot_keys(), {}, {}, label));
    parts.push_back(make_actor_set(Direction::Insert, std::move(after), slot_keys(), {}, std::move(bodies), label));
    if (parts[0].command == nullptr || parts[1].command == nullptr) {
        return refuse<AuthoredCommand>("E1.JOURNAL.UNWRITABLE", "This edit touches a table state the journal cannot record.");
    }
    return Result<AuthoredCommand>(make_compound(std::move(parts), label));
}
}  // namespace

Result<AuthoredCommand> author_replace_component(const Document& doc, ActorId id, ComponentInstance after_row,
                                                 const std::string& label) {
    std::vector<ComponentInstance> rows;
    rows.push_back(std::move(after_row));
    return replace_component_with(doc, id, std::move(rows), {}, label);
}

Result<AuthoredCommand> author_rename_rows(const Document& doc, CsNameHash system,
                                           const std::unordered_map<u32, std::unordered_map<u64, u64>>& renamed, const std::string& label) {
    std::vector<ActorId> ids;
    for (const auto& [id, names] : renamed) ids.push_back(static_cast<ActorId>(id));
    const Index index(doc);
    Result<std::vector<const Actor*>> leaving = with_subtrees(index, ids);
    if (!leaving.has_value()) return std::vector<Diagnostic>(leaving.diagnostics().begin(), leaving.diagnostics().end());
    std::vector<ActorImage> before;
    for (const Actor* a : leaving.value()) before.push_back(image_of(index, *a));
    std::vector<ActorImage> after = before;
    for (ActorImage& image : after) {
        const auto names = renamed.find(static_cast<u32>(image.id));
        if (names == renamed.end()) continue;
        for (ComponentInstance& comp : image.components) {
            if (comp.system != system) continue;
            rename_in(comp, names->second);
            if (const auto to = names->second.find(static_cast<u64>(comp.instance_name)); to != names->second.end())
                comp.instance_name = static_cast<Symbol64>(to->second);
        }
        std::ranges::stable_sort(image.components, {}, [](const ComponentInstance& c) { return std::pair(c.system, c.instance_name); });
    }
    std::vector<AuthoredCommand> parts;
    parts.push_back(make_actor_set(Direction::Remove, std::move(before), slot_keys(), {}, {}, label));
    parts.push_back(make_actor_set(Direction::Insert, std::move(after), slot_keys(), {}, {}, label));
    if (parts[0].command == nullptr || parts[1].command == nullptr) {
        return refuse<AuthoredCommand>("E1.JOURNAL.UNWRITABLE", "This edit touches a table state the journal cannot record.");
    }
    return Result<AuthoredCommand>(make_compound(std::move(parts), label));
}

namespace {

// `si` with `actor`'s row recorded as built for `model`. The codec's writer keeps a model recorded earlier, so every
// record is written again onto the bare table; fields neither write touches are kept.
Result<model::OpaqueBody> rerecorded_row_model(const model::OpaqueBody& si, u64 actor, u64 model) {
    Result<codecs::RowModels> models = codecs::recorded_row_models(si);
    Result<std::vector<u8>> bytes = codecs::static_instance_model_from_body(si);
    if (!models.has_value() || !bytes.has_value()) {
        std::vector<Diagnostic> failed(models.diagnostics().begin(), models.diagnostics().end());
        failed.insert(failed.end(), bytes.diagnostics().begin(), bytes.diagnostics().end());
        return Result<model::OpaqueBody>(std::move(failed));
    }
    models.value()[actor] = model;
    model::OpaqueBody out = codecs::static_instance_model_to_body(std::move(bytes.value()));
    for (const auto& [owner, built_for] : models.value()) {
        Result<model::OpaqueBody> next = codecs::static_instance_body_with_row_model(std::move(out), owner, built_for);
        if (!next.has_value()) return next;
        out = std::move(next.value());
    }
    for (const model::OpaqueRawField& field : si.fields) {
        if (std::ranges::find(out.fields, field.id, &model::OpaqueRawField::id) == out.fields.end()) out.fields.push_back(field);
    }
    return out;
}

// `bvh` with `nodeid`'s own collision released, as split_collision_patch releases it; nullopt when it does not read.
std::optional<model::OpaqueBody> with_collision_released(const model::OpaqueBody& bvh, u64 nodeid) {
    Result<codecs::BvhModel> collision = codecs::bvh_model_from_body(bvh);
    if (!collision.has_value()) return std::nullopt;
    std::vector<u64>& released = collision.value().released;
    const auto at = std::ranges::lower_bound(released, nodeid);
    if (at == released.end() || *at != nodeid) released.insert(at, nodeid);
    return codecs::bvh_model_to_body(collision.value());
}

Result<AuthoredCommand> swap_static_model(const Document& doc, ActorId id, Symbol64 instance, u64 next_model,
                                          const ActorTemplate* rows_from, const std::string& label) {
    const Actor* actor = model::find_actor(doc, id);
    if (actor == nullptr) return refuse<AuthoredCommand>("E1.EDIT.NO_ACTOR", "The object is no longer in the level.");
    const std::optional<FieldId> asset_field = codecs::record_field_id(codecs::static_instance_system(), "asset");
    const auto row = std::ranges::find_if(actor->components, [&](const ComponentInstance& c) {
        return c.system == codecs::static_instance_system() && c.instance_name == instance;
    });
    if (row == actor->components.end() || !asset_field) {
        return refuse<AuthoredCommand>("E1.EDIT.NO_COMPONENT", "The object no longer carries that static model.", actor->name);
    }
    ComponentInstance after = *row;
    Symbol64* drawn = nullptr;
    for (auto& [field, value] : after.fields)
        if (field == *asset_field) drawn = std::get_if<Symbol64>(&value.v);
    if (drawn == nullptr) return refuse<AuthoredCommand>("UI.MODEL.NO_ASSET", "This static prop names no model to change.", actor->name);
    if (static_cast<u64>(*drawn) == next_model) return refuse<AuthoredCommand>("UI.MODEL.SAME", "The prop already draws that model.", actor->name);
    const u64 was_drawn = static_cast<u64>(*drawn);
    *drawn = Symbol64{next_model};
    // A Document mesh is an imported model: the prop becomes one of its placements, its collision generated from the
    // mesh as every imported placement's is (Block everything until edited), so the export takes the imported path.
    // Reset on every swap to an import, so a choice made for an earlier model never carries over.
    const bool imported = std::ranges::any_of(doc.resources, [&](const model::Resource& r) {
        return r.kind == model::ResourceKind::Mesh && static_cast<u64>(r.name) == next_model;
    });
    if (imported) codecs::set_imported_collision(after, {});

    const u64 nodeid = key(actor->nodeid);
    const auto stored = [&](std::string_view type) -> const model::Resource* {
        const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type)));
        const auto found = std::ranges::find_if(doc.resources, [&](const model::Resource& r) { return r.kind == model::ResourceKind::Opaque && r.name == name; });
        return found != doc.resources.end() ? &*found : nullptr;
    };
    const auto diagnostics_of = [](const auto& failed) {
        return Result<AuthoredCommand>(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
    };
    const model::Resource* si = stored(codecs::static_instance_emitter().type_name);
    if (si == nullptr) return refuse<AuthoredCommand>("UI.MODEL.NO_TABLE", "This level has no static-instance table.", actor->name);
    const model::OpaqueBody& si_body = std::get<model::OpaqueBody>(si->body);
    Result<std::vector<u8>> table_bytes = codecs::static_instance_model_from_body(si_body);
    if (!table_bytes.has_value()) return diagnostics_of(table_bytes);
    Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(table_bytes.value());
    if (!table.has_value()) return diagnostics_of(table);
    // The engine finds a model's shaderset run and lightmap page only through the model's asset row.
    const bool has_asset_row =
        std::ranges::any_of(table.value().assets, [&](const codecs::StaticInstanceAsset& a) { return a.model == next_model; });
    // The asset row outlives the model's stock props: with every one deleted, nothing holds a row to light the prop from.
    const bool unplaced = has_asset_row && !imported && !model_has_row_source(doc, table.value(), next_model, nodeid);
    const bool brings_rows = (!has_asset_row || unplaced) && rows_from != nullptr && rows_from->closure;
    const auto no_row = [&] {
        if (unplaced) {
            const std::string who = actor->name.empty() ? std::string("this prop") : "\"" + readable_actor_name(actor->name) + "\"";
            return refuse<AuthoredCommand>("UI.MODEL.NO_PLACED_ROW",
                                           "No other prop in this level draws that model any more, so " + who
                                               + " would have no lighting row for it and the export would refuse it. Place "
                                                 "it once from the Library, then change the model.",
                                           actor->name);
        }
        return refuse<AuthoredCommand>("UI.MODEL.NO_ASSET_ROW",
                                       std::string("This level's static-instance table has no row for that model, so the game "
                                                   "could not load it here. ")
                                           + (imported ? "Place this imported model once from Library > Mine, then change the model."
                                                       : "Place it once from the Library, then change the model."),
                                       actor->name);
    };
    if ((!has_asset_row || unplaced) && !brings_rows) return no_row();

    std::vector<model::BodyPatch> bodies;
    const auto patch_body = [&](const model::Resource& r, model::OpaqueBody after_body) {
        model::BodyPatch patch;
        patch.kind = r.kind;
        patch.name = r.name;
        patch.before = r.body;
        patch.after = std::move(after_body);
        bodies.push_back(std::move(patch));
    };
    std::vector<Diagnostic> notes;
    const u64 release[] = {nodeid};
    std::optional<model::BodyPatch> collision = codecs::split_collision_patch(doc, release, {});
    if (brings_rows) {
        // The stock template writes the model's asset and shaderset rows when the table lacks them and rebuilds the
        // prop's stored row for the model in place, dropping the old row's carried charts. Recorded as built for the model, that row is the
        // prop's own, so it exports and lights from it and no other prop of the model has to stand in the level.
        model::ActorImage image;
        image.nodeid = actor->nodeid;
        image.transform = actor->transform;
        Result<std::vector<model::BodyPatch>> rows = rows_from->closure(doc, image);
        if (!rows.has_value()) return diagnostics_of(rows);
        notes.assign(rows.diagnostics().begin(), rows.diagnostics().end());
        bodies = std::move(rows.value());
        for (model::BodyPatch& patch : bodies) {
            if (const Status whole = write_out_bodies(doc, patch); !whole.ok()) return diagnostics_of(whole);
        }
        const auto si_rows = std::ranges::find(bodies, si->name, &model::BodyPatch::name);
        const auto* si_after = si_rows != bodies.end() ? std::get_if<model::OpaqueBody>(&si_rows->after) : nullptr;
        if (si_after == nullptr) return no_row();
        const u64 built_for = perf::mutant("model_swap_own_row_skip") ? was_drawn : next_model;
        Result<model::OpaqueBody> recorded = rerecorded_row_model(*si_after, nodeid, built_for);
        if (!recorded.has_value()) return diagnostics_of(recorded);
        si_rows->after = std::move(recorded.value());
        // The template may carry the model's collision into the same body the release writes.
        const auto carried = collision ? std::ranges::find(bodies, collision->name, &model::BodyPatch::name) : bodies.end();
        const auto* carried_after = carried != bodies.end() ? std::get_if<model::OpaqueBody>(&carried->after) : nullptr;
        if (carried_after != nullptr) {
            if (std::optional<model::OpaqueBody> released = with_collision_released(*carried_after, nodeid)) carried->after = std::move(*released);
            collision.reset();
        }
    } else {
        // The stored row keeps its model_slot: removing it breaks the permutation, closing the gap re-keys the stock
        // visibility bits. Recording the model it was built for makes it not the prop's any more.
        if (std::ranges::any_of(table.value().instances, [&](const codecs::StaticInstance& r) { return r.actor == nodeid; })) {
            Result<model::OpaqueBody> recorded = codecs::static_instance_body_with_row_model(si_body, nodeid, was_drawn);
            if (!recorded.has_value()) return diagnostics_of(recorded);
            patch_body(*si, std::move(recorded.value()));
        }
        if (const model::Resource* uv = stored(codecs::lightmap_uv_emitter().type_name)) {
            model::OpaqueBody uv_body = std::get<model::OpaqueBody>(uv->body);
            Result<bool> dropped = codecs::drop_carried_charts(uv_body, table.value(), nodeid);
            if (!dropped.has_value()) return diagnostics_of(dropped);
            if (dropped.value()) patch_body(*uv, std::move(uv_body));
        }
    }
    if (collision) bodies.push_back(std::move(*collision));
    // The game sizes the prop from its model; stored bounds go back to stock's zeros.
    std::vector<ComponentInstance> rows;
    rows.push_back(std::move(after));
    for (ComponentInstance& b : codecs::bounds_after_model_swap(*actor)) rows.push_back(std::move(b));
    Result<AuthoredCommand> swapped = replace_component_with(doc, id, std::move(rows), std::move(bodies), label);
    if (swapped.has_value()) {
        for (Diagnostic& note : notes) swapped.add(std::move(note));   // the template's lighting warnings
    }
    return swapped;
}

}  // namespace

Result<AuthoredCommand> author_swap_static_model(const Document& doc, ActorId id, Symbol64 instance, u64 next_model,
                                                 const std::string& label) {
    return swap_static_model(doc, id, instance, next_model, nullptr, label);
}

Result<AuthoredCommand> author_swap_static_model_with_rows(const Document& doc, ActorId id, Symbol64 instance, u64 next_model,
                                                           const ActorTemplate& rows_from, const std::string& label) {
    return swap_static_model(doc, id, instance, next_model, &rows_from, label);
}

bool model_has_row_source(const Document& doc, const codecs::StaticInstanceResource& table, u64 model, u64 except) {
    const std::optional<FieldId> asset_field = codecs::record_field_id(codecs::static_instance_system(), "asset");
    if (!asset_field) return false;
    const std::unordered_map<u64, u64> sources = codecs::lightmap_row_sources(doc, table);
    for (const Actor& actor : doc.actors) {
        const u64 nodeid = key(actor.nodeid);
        if (nodeid == except || !sources.contains(nodeid)) continue;
        for (const ComponentInstance& c : actor.components) {
            if (c.system != codecs::static_instance_system()) continue;
            for (const auto& [field, value] : c.fields) {
                const Symbol64* asset = field == *asset_field ? std::get_if<Symbol64>(&value.v) : nullptr;
                if (asset != nullptr && static_cast<u64>(*asset) == model) return true;
            }
        }
    }
    return false;
}

namespace {

CsNameHash g_denied_table{};
bool       g_generic_no_table = false;

std::string_view display_type(std::string_view type_name) {
    if (type_name.ends_with("Win10")) type_name.remove_suffix(5);
    return type_name;
}

std::string quoted_name(const Actor& actor) {
    return actor.name.empty() ? std::string("the object") : "'" + persistence::shown_actor_name(actor.name) + "'";
}

// An empty table state for `emitter`, or why this build cannot make one.
Result<model::Resource> empty_table_state(const codecs::CrEmitter& emitter, const Actor& actor) {
    const auto no_table = [&](std::string reason) {
        const std::string type(display_type(emitter.type_name));
        return refuse<model::Resource>(g_generic_no_table ? "E1.EDIT.FAILED" : "COMPONENT.NO_TABLE",
                                       "This level has no " + type + " table, and this editor build cannot create one ("
                                           + reason + "), so " + type + " was not added to " + quoted_name(actor) + ".",
                                       type);
    };
    if (codecs::component_space_key(emitter.system) == nullptr) return no_table("it has no component-space key for it");
    if (emitter.system == g_denied_table) return no_table("it has no record layout for it");
    Result<codecs::CrTable> table = codecs::empty_cr_table(emitter);
    if (!table.has_value()) return no_table("it has no record layout for it");
    model::Resource state;
    state.kind = model::ResourceKind::Opaque;
    state.name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(emitter.type_name)));
    state.body = codecs::table_meta_to_body(emitter, table.value());
    return Result<model::Resource>(std::move(state));
}

bool holds_symbol(const model::FieldValue& value, u64 symbol) {
    if (const u64* v = std::get_if<u64>(&value.v)) return *v == symbol;
    if (const Symbol64* v = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*v) == symbol;
    return false;
}

// "'door' (CEventCR)" for every other component holding `instance` in a field, at most `limit` of them. `owner_rows`
// are the owner's components as the edit has them so far.
std::vector<std::string> referrers(const Document& doc, ActorId owner, std::span<const ComponentInstance> owner_rows, CsNameHash system,
                                   Symbol64 instance, std::size_t limit) {
    std::vector<std::string> out;
    const u64 symbol = static_cast<u64>(instance);
    static const CsNameHash transform_system = codecs::system_of_type("CTransformCRWin10");
    // Every object's body is ncaPhysics, so another object's field holding a shared name points at this row only
    // beside this object's nodeid (an output actor and component pair); alone it means that object's own row.
    const bool shared_name = shared_component_name(doc, system) == instance || std::ranges::any_of(doc.actors, [&](const Actor& a) {
        return a.id != owner && model::find_component(a, system, instance) != nullptr;
    });
    const model::DocIndex& ix = live_index(doc);
    const Actor*           owner_actor = actor_at(doc, ix, owner);
    if (owner_actor == nullptr) return out;
    const auto held = [&](const Actor& a) { return &a == owner_actor ? owner_rows : std::span<const ComponentInstance>(a.components); };

    std::vector<std::pair<const Actor*, u32>> naming;   // the rows holding the symbol, in document order
    for (u32 c = 0; c < owner_rows.size(); ++c) naming.emplace_back(owner_actor, c);
    for (const model::ReferrerField& r : ix.referrers(symbol)) {
        const Actor* a = r.actor == owner ? nullptr : actor_at(doc, ix, r.actor);
        if (a == nullptr) continue;
        if (shared_name && std::ranges::none_of(a->components[r.component].fields, [&](const auto& f) { return holds_symbol(f.second, key(owner_actor->nodeid)); })) {
            continue;
        }
        naming.emplace_back(a, r.component);
    }
    std::ranges::sort(naming);
    naming.erase(std::unique(naming.begin(), naming.end()), naming.end());

    for (const auto& [a, row] : naming) {
        const ComponentInstance& c = held(*a)[row];
        if (a == owner_actor && c.system == system && c.instance_name == instance) continue;
        // A transformname names a transform row of its own object, and an import names all of an object's rows
        // alike, so it refers to this row only when this row is that object's transform.
        const bool its_transform = a == owner_actor && system == transform_system;
        const std::optional<FieldId> transform_name = its_transform ? std::nullopt : codecs::record_field_id(c.system, "transformname");
        const bool refers = std::ranges::any_of(c.fields, [&](const auto& f) { return f.first != transform_name && holds_symbol(f.second, symbol); });
        if (!refers) continue;
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(c.system);
        out.push_back(quoted_name(*a) + " ("
                      + std::string(emitter ? display_type(emitter->type_name) : std::string_view("component")) + ")");
        if (out.size() == limit) return out;
    }
    return out;
}

}  // namespace

void deny_table_creation_for_test(CsNameHash system, bool generic_code) noexcept {
    g_denied_table = system;
    g_generic_no_table = generic_code;
}

namespace {
bool g_owner_names_only = false;
bool g_offer_present_components = false;
}  // namespace

void name_components_by_owner_for_test(bool on) noexcept { g_owner_names_only = on; }

void offer_present_components_for_test(bool on) noexcept { g_offer_present_components = on; }

std::optional<Symbol64> shared_component_name(const Document& doc, CsNameHash system) {
    if (g_owner_names_only) return std::nullopt;
    if (const std::optional<Symbol64> stock = model::stock_component_name(system)) return stock;
    std::optional<u64> shared;
    std::size_t named = 0, by_owner = 0;
    for (const model::Actor& a : doc.actors) {
        for (const model::ComponentInstance& c : a.components) {
            if (c.system != system) continue;
            const u64 name = static_cast<u64>(c.instance_name);
            if (name == key(a.nodeid)) {
                ++by_owner;
                continue;
            }
            if (shared && *shared != name) return std::nullopt;
            shared = name;
            ++named;
        }
    }
    if (named < 2 || named <= by_owner) return std::nullopt;
    return static_cast<Symbol64>(*shared);
}

namespace {

Symbol64 default_component_name(const Document& doc, const Actor& actor, CsNameHash system) {
    return shared_component_name(doc, system).value_or(static_cast<Symbol64>(key(actor.nodeid)));
}

}  // namespace

bool add_component_duplicates(const Document& doc, const Actor& actor, CsNameHash system) {
    if (g_offer_present_components) return false;
    // The shared-name scan walks the level, so the menu asks it only for systems the object holds.
    const auto holds = [&](const ComponentInstance& c) { return c.system == system; };
    if (std::none_of(actor.components.begin(), actor.components.end(), holds)) return false;
    return model::find_component(actor, system, default_component_name(doc, actor, system)) != nullptr;
}

Result<AuthoredCommand> author_change_components(const Document& doc, ActorId id, std::span<const std::pair<CsNameHash, Symbol64>> removed,
                                                 std::vector<ComponentInstance> written, const std::string& label) {
    const LiveView index{doc, live_index(doc)};
    const Actor* actor = index.actor(id);
    if (actor == nullptr) return refuse<AuthoredCommand>("E1.EDIT.NO_ACTOR", "The object is no longer in the level.");
    if (removed.empty() && written.empty()) return refuse<AuthoredCommand>("E1.EDIT.EMPTY", "There are no components to change.", actor->name);
    // The engine parent link is only re-made for actors in the set, so the subtree travels along.
    Result<std::vector<const Actor*>> subtree = with_subtrees(index, std::span<const ActorId>(&id, 1));
    if (!subtree.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(subtree.diagnostics().begin(), subtree.diagnostics().end()));
    std::vector<ActorImage> before;
    for (const Actor* a : subtree.value()) before.push_back(image_of(index, *a));
    std::vector<ActorImage> after = before;
    std::vector<ComponentInstance>& held = std::ranges::find(after, id, &ActorImage::id)->components;
    const auto held_row = [&](CsNameHash system, Symbol64 instance) {
        return std::ranges::find_if(held, [&](const ComponentInstance& c) { return c.system == system && c.instance_name == instance; });
    };

    std::unordered_map<u64, std::vector<u32>> freed;   // system -> slots left, each counted after the ones before it
    for (const auto& [system, instance] : removed) {
        const auto target = held_row(system, instance);
        if (target == held.end()) return refuse<AuthoredCommand>("E1.EDIT.NO_COMPONENT", "The object no longer carries that component.", actor->name);
        if (is_actor_extras(*target)) {
            return refuse<AuthoredCommand>("COMPONENT.REMOVE.REQUIRED",
                                           "This row is " + quoted_name(*actor) + "'s own entry in the level; delete the object instead.",
                                           actor->name);
        }
        // An actor's components share its nodeid as their name, so a field holding it names the actor, not this row.
        if (static_cast<u64>(instance) != key(actor->nodeid)) {
            const std::vector<std::string> users = referrers(doc, id, held, system, instance, 4);
            if (!users.empty()) {
                std::string list;
                for (std::size_t i = 0; i < users.size() && i < 3; ++i) list += (i ? ", " : "") + users[i];
                if (users.size() > 3) list += " and more";
                return refuse<AuthoredCommand>("COMPONENT.REMOVE.REFERENCED",
                                               "This component is used by " + list + ". Change or remove those first.",
                                               actor->name);
            }
        }
        const std::optional<u32> left = row_slot(*target);
        held.erase(target);
        if (!left) continue;
        freed[static_cast<u64>(system)].push_back(*left);
        // The rows that come back state their slots, so the ones past the freed slot close the gap here.
        for (ActorImage& image : after) {
            for (ComponentInstance& comp : image.components) {
                const std::optional<u32> slot = comp.system == system && !is_actor_extras(comp) ? row_slot(comp) : std::nullopt;
                if (slot && *slot > *left) set_u32_field(comp, codecs::slot_field(), *slot - 1);
            }
        }
    }

    std::vector<model::Resource>    fresh_tables;
    std::unordered_map<u64, u32>    joined;   // system -> its rows added here
    ActorImage                      added;
    for (ComponentInstance& row : written) {
        const auto system = static_cast<u64>(row.system);
        if (const auto at = held_row(row.system, row.instance_name); at != held.end()) {
            if (const std::optional<u32> slot = row_slot(*at)) set_u32_field(row, codecs::slot_field(), *slot);
            seat_bitmap_bit(row);
            *at = std::move(row);
            continue;
        }
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(row.system);
        if (emitter == nullptr) {
            return refuse<AuthoredCommand>("COMPONENT.UNKNOWN_SYSTEM",
                                           "This editor build cannot write that component type, so it was not added.",
                                           actor->name);
        }
        if (table_state(doc, emitter->type_name) == nullptr && !joined.contains(system)) {
            Result<model::Resource> state = empty_table_state(*emitter, *actor);
            if (!state.has_value()) {
                return Result<AuthoredCommand>(std::vector<Diagnostic>(state.diagnostics().begin(), state.diagnostics().end()));
            }
            fresh_tables.push_back(std::move(state.value()));
        }
        std::map<FieldId, model::FieldValue> fields;
        for (auto& [field, value] : codecs::default_record_fields(*emitter)) fields[field] = std::move(value);
        for (auto& [field, value] : row.fields) fields[field] = std::move(value);
        // The layout defaults carry neither: the slot joins the end of the table, the bitmap bit follows the flags.
        fields[codecs::slot_field()] = model::FieldValue{registry::ValueKind::U32, entering_row_slot(doc, row.system, actor->id, freed[system]) + joined[system]++};
        fields.try_emplace(codecs::bitmap_bit_field(), model::FieldValue{registry::ValueKind::U32, u32{0}});
        row.fields.assign(fields.begin(), fields.end());
        seat_bitmap_bit(row);
        // A zone made here is laid out around its object.
        if (codecs::is_zone_system(row.system) && !codecs::stored_zone_reference(row)) codecs::store_zone_reference(row, Trs{});
        held.push_back(row);
        added.components.push_back(std::move(row));
    }
    Result<std::vector<model::BodyPatch>> tables = table_patches(doc, added.components, fresh_tables, actor->name);
    if (!tables.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(tables.diagnostics().begin(), tables.diagnostics().end()));
    // A row that takes a freed place needs no more room.
    std::erase_if(added.components, [&](const ComponentInstance& row) {
        std::vector<u32>& places = freed[static_cast<u64>(row.system)];
        if (places.empty()) return false;
        places.pop_back();
        return true;
    });
    Result<std::vector<model::BodyPatch>> capacity = capacity_patches(doc, {added});
    if (!capacity.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(capacity.diagnostics().begin(), capacity.diagnostics().end()));
    std::vector<model::BodyPatch> bodies = std::move(tables.value());
    for (model::BodyPatch& p : capacity.value()) bodies.push_back(std::move(p));

    std::vector<AuthoredCommand> parts;
    parts.push_back(make_actor_set(Direction::Remove, std::move(before), slot_keys(), {}, {}, label));
    parts.push_back(make_actor_set(Direction::Insert, std::move(after), slot_keys(), {}, std::move(bodies), label));
    if (parts[0].command == nullptr || parts[1].command == nullptr) {
        return refuse<AuthoredCommand>("E1.JOURNAL.UNWRITABLE", "This edit touches a table state the journal cannot record.");
    }
    return Result<AuthoredCommand>(make_compound(std::move(parts), label));
}

Result<AuthoredCommand> author_add_component(const Document& doc, ActorId id, ComponentInstance init,
                                             const std::string& label) {
    const auto actor = std::ranges::find(doc.actors, id, &Actor::id);
    if (actor == doc.actors.end()) return refuse<AuthoredCommand>("E1.EDIT.NO_ACTOR", "The object is no longer in the level.");
    if (init.instance_name == Symbol64{}) init.instance_name = default_component_name(doc, *actor, init.system);
    if (model::find_component(*actor, init.system, init.instance_name) != nullptr) {
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(init.system);
        return refuse<AuthoredCommand>("COMPONENT.ADD.DUPLICATE",
                                       quoted_name(*actor) + " already has a " + std::string(emitter != nullptr ? display_type(emitter->type_name) : "")
                                           + " component with that name.",
                                       actor->name);
    }
    std::vector<ComponentInstance> rows;
    rows.push_back(std::move(init));
    return author_change_components(doc, id, {}, std::move(rows), label);
}

Result<AuthoredCommand> author_remove_component(const Document& doc, ActorId id, CsNameHash system, Symbol64 instance,
                                                const std::string& label) {
    const std::pair<CsNameHash, Symbol64> row{system, instance};
    return author_change_components(doc, id, std::span(&row, 1), {}, label);
}

Result<AuthoredCommand> author_set_grabbable(const Document& doc, ActorId id, bool on, const ActorTemplate* donor) {
    const Index index(doc);
    const Actor* actor = index.actor(id);
    if (actor == nullptr) {
        return refuse<AuthoredCommand>("E1.EDIT.NO_ACTOR", "The object is no longer in the level.");
    }
    if (!model::physics::is_networked(*actor)) {
        return refuse<AuthoredCommand>("E1.GRAB.NOT_NETWORKED",
                                       "Only a networked physics object can be grabbed: hands hold what every "
                                       "player sees, so it needs a body and net physics.",
                                       actor->name);
    }
    if (model::physics::is_grabbable(*actor) == on) {
        return refuse<AuthoredCommand>("E1.EDIT.EMPTY", on ? "The object is already grabbable." : "The object is not grabbable.",
                                       actor->name);
    }
    if (extras_of(actor->components) == nullptr) {
        return refuse<AuthoredCommand>("E1.GRAB.NO_ACTOR_ROW",
                                       "The object has no actor-table row to keep its grab components on.", actor->name);
    }

    std::vector<ComponentInstance>  entering;
    std::vector<model::BodyPatch>   bodies;
    std::optional<std::vector<u8>>  parked_bytes;
    if (on) {
        std::optional<ParkedRows> parked = parked_rows_of(*actor);
        if (!parked && donor == nullptr) {
            return refuse<AuthoredCommand>("E1.GRAB.NO_DONOR",
                                           "The object never had grab components, and none were given to copy.", actor->name);
        }
        Result<Entering> gained = parked ? unpark(doc, *actor, std::move(*parked)) : from_donor(doc, *actor, *donor);
        if (!gained.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
            gained.diagnostics().begin(), gained.diagnostics().end()));
        entering = std::move(gained.value().rows);
        bodies = std::move(gained.value().bodies);
    } else {
        std::vector<const ComponentInstance*> leaving;
        for (const ComponentInstance& comp : actor->components) {
            if (model::physics::is_grab_system(comp.system)) leaving.push_back(&comp);
        }
        Result<ParkedRows> parked = park(doc, *actor, leaving);
        if (!parked.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(
            parked.diagnostics().begin(), parked.diagnostics().end()));
        parked_bytes = encode_parked_rows(parked.value());
        if (!parked_bytes) {
            return refuse<AuthoredCommand>("E1.GRAB.UNPARKABLE",
                                           "A grab table's state cannot be kept with the object, so Grabbable cannot be turned off.",
                                           actor->name);
        }
    }

    const std::string label = std::string(on ? "Make grabbable: " : "Make not grabbable: ") + persistence::shown_actor_name(actor->name);
    return reenter_with_rows(doc, index, id, Entering{std::move(entering), std::move(bodies)}, std::make_optional(std::move(parked_bytes)), !on, label);
}

Result<AuthoredCommand> author_compound(std::vector<AuthoredCommand> parts, std::string label) {
    if (parts.empty()) return refuse<AuthoredCommand>("E1.EDIT.EMPTY", "The gesture changed nothing.");
    for (const AuthoredCommand& part : parts) {
        if (part.command == nullptr) {
            return refuse<AuthoredCommand>("E1.COMPOUND.EMPTY_PART",
                                           "One step of this gesture was not built.", label);
        }
    }
    return Result<AuthoredCommand>(make_compound(std::move(parts), std::move(label)));
}

std::vector<SystemRuns> component_runs(const Document& doc) {
    // LOAD_CONTRACT L-11: each system builds "a run table of contiguous live-actor spans over its
    // CIs", tested per actor against a live bitmap, and counts 724 stock dynamics in 2 runs. Read
    // here as: walk a system's rows in row order and count the maximal blocks whose owner is live.
    // Taking the live bitmap to be the actor table's first bitfield (Bit0, the dynamic-prop marker)
    // is an inference; mpl_arena_a has exactly 724 actors with Bit0 set.
    std::unordered_map<u64, std::vector<std::pair<u32, bool>>> rows;   // system -> (row slot, live)
    for (const Actor& a : doc.actors) {
        const bool live = is_live(a);
        for (const ComponentInstance& comp : a.components) {
            const std::optional<u32> slot = row_slot(comp);
            if (slot && !is_actor_extras(comp)) rows[static_cast<u64>(comp.system)].emplace_back(*slot, live);
        }
    }
    std::vector<SystemRuns> out;
    out.reserve(rows.size());
    for (auto& [system, list] : rows) {
        std::sort(list.begin(), list.end());
        std::size_t runs = 0;
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (list[i].second && (i == 0 || !list[i - 1].second)) ++runs;
        }
        out.push_back({static_cast<CsNameHash>(system), runs});
    }
    std::sort(out.begin(), out.end(), [](const SystemRuns& a, const SystemRuns& b) {
        return static_cast<u64>(a.system) < static_cast<u64>(b.system);
    });
    return out;
}

}  // namespace echo::persist
