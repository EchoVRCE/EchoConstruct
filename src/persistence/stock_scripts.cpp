#include <echo/persistence/stock_scripts.hpp>

#include "parked_rows.hpp"

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/keys.hpp>

#include <algorithm>
#include <map>
#include <set>
#include <optional>

namespace echo::persist {
namespace {

using model::ComponentInstance;
using model::Document;

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

Result<AuthoredCommand> refuse(const char* code, std::string message, std::string subject = {}) {
    return Result<AuthoredCommand>(std::vector<Diagnostic>{blocking(code, std::move(message), std::move(subject))});
}

std::string hex16(u64 v) {
    std::string s(16, '0');
    for (int i = 15; i >= 0; --i, v >>= 4) s[static_cast<std::size_t>(i)] = "0123456789abcdef"[v & 0xF];
    return s;
}

const codecs::CrEmitter* script_emitter() {
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        if (e.type_name == "CScriptCRWin10") return &e;
    }
    return nullptr;
}

std::optional<u64> asset_of(const ComponentInstance& row, const model::FieldRef& ref) {
    const model::FieldValue* v = model::FieldAccess::read(row, ref);
    const u64* asset = v ? std::get_if<u64>(&v->v) : nullptr;
    return asset ? std::optional<u64>(*asset) : std::nullopt;
}

u32 slot_of(const ComponentInstance& c) {
    for (const auto& [id, value] : c.fields) {
        if (id == codecs::slot_field()) {
            if (const u32* p = std::get_if<u32>(&value.v)) return *p;
        }
    }
    return 0;
}

void set_slot(ComponentInstance& c, u32 slot) {
    for (auto& [id, value] : c.fields) {
        if (id == codecs::slot_field()) value.v = slot;
    }
}

model::FieldValue u32_field(u32 v) {
    model::FieldValue f;
    f.kind = registry::ValueKind::U32;
    f.v = v;
    return f;
}

const ComponentInstance* extras_of(const model::Actor& a) {
    return model::find_component(a, codecs::actor_extras_system(), codecs::actor_extras_instance_name());
}

const std::vector<u8>* parked_bytes(const ComponentInstance& extras) {
    for (const auto& [id, value] : extras.fields) {
        if (id == codecs::parked_script_field()) return std::get_if<std::vector<u8>>(&value.v);
    }
    return nullptr;
}

std::optional<ParkedRows> parked_of(const model::Actor& a) {
    const ComponentInstance* extras = extras_of(a);
    const std::vector<u8>* bytes = extras ? parked_bytes(*extras) : nullptr;
    return bytes ? decode_parked_rows(*bytes) : std::nullopt;
}

struct LiveRow {
    const model::Actor*      actor;
    const ComponentInstance* row;
};

std::vector<LiveRow> live_rows(const Document& doc, CsNameHash system) {
    std::vector<LiveRow> rows;
    for (const model::Actor* a : model::actors_in_canonical_order(doc)) {
        for (const ComponentInstance* c : model::components_in_canonical_order(*a)) {
            if (c->system == system) rows.push_back({a, c});
        }
    }
    return rows;
}

bool has_table(const Document& doc, const codecs::CrEmitter& emitter) {
    const auto state_name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(emitter.type_name)));
    return std::any_of(doc.resources.begin(), doc.resources.end(), [&](const model::Resource& r) {
        return r.kind == model::ResourceKind::Opaque && r.name == state_name;
    });
}

class StockScriptCommand final : public model::Command {
public:
    struct Moved      { ActorId actor; ComponentInstance row; };
    struct SlotChange { ActorId actor; Symbol64 instance; u32 before, after; };
    // An owner's kept rows before and after; nullopt is no kept rows at all.
    struct KeepChange {
        ActorId                              actor;
        std::optional<std::vector<u8>>       before, after;
        std::vector<std::pair<FieldId, model::FieldValue>> extras;   // the actor-table row as it stood
    };

    bool                          on{};
    CsNameHash                    system{};
    std::vector<Moved>            moved;
    std::vector<SlotChange>       slots;
    std::vector<KeepChange>       keeps;
    std::string                   text;

    void apply(model::DocumentEditor& ed) override {
        if (on) {
            shift(ed, true);
            insert(ed);
        } else {
            erase(ed);
            shift(ed, true);
        }
        keep(ed, true);
    }

    void revert(model::DocumentEditor& ed) override {
        keep(ed, false);
        if (on) {
            erase(ed);
            shift(ed, false);
        } else {
            shift(ed, false);
            insert(ed);
        }
    }

    std::string label() const override { return text; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override {
        std::size_t bytes = sizeof(*this) + slots.size() * sizeof(SlotChange);
        for (const Moved& m : moved) bytes += sizeof(m) + m.row.fields.size() * sizeof(m.row.fields[0]);
        for (const KeepChange& k : keeps) {
            bytes += sizeof(k) + (k.before ? k.before->size() : 0) + (k.after ? k.after->size() : 0);
            bytes += k.extras.size() * sizeof(k.extras[0]);
        }
        return bytes;
    }

private:
    void insert(model::DocumentEditor& ed) {
        for (const Moved& m : moved) {
            ed.create_component(m.actor, system, m.row.instance_name);
            for (const auto& [id, value] : m.row.fields) ed.set_field(m.actor, system, m.row.instance_name, id, value);
        }
    }

    void erase(model::DocumentEditor& ed) {
        for (const Moved& m : moved) ed.remove_component(m.actor, system, m.row.instance_name);
    }

    void shift(model::DocumentEditor& ed, bool forward) {
        for (const SlotChange& s : slots) {
            ed.set_field(s.actor, system, s.instance, codecs::slot_field(), u32_field(forward ? s.after : s.before));
        }
    }

    // The document has no way to drop one field, so an owner left with nothing kept gets its
    // actor-table row back as it stood without the field.
    void keep(model::DocumentEditor& ed, bool forward) {
        const CsNameHash extras = codecs::actor_extras_system();
        const Symbol64   name = codecs::actor_extras_instance_name();
        for (const KeepChange& k : keeps) {
            const std::optional<std::vector<u8>>& value = forward ? k.after : k.before;
            if (value) {
                model::FieldValue f;
                f.kind = registry::ValueKind::Bytes;
                f.v = *value;
                ed.set_field(k.actor, extras, name, codecs::parked_script_field(), std::move(f));
                continue;
            }
            ed.remove_component(k.actor, extras, name);
            ed.create_component(k.actor, extras, name);
            for (const auto& [id, v] : k.extras) {
                if (id != codecs::parked_script_field()) ed.set_field(k.actor, extras, name, id, v);
            }
        }
    }
};

// "Open as graph": the script's rows switch off as StockScriptCommand does, and each owner gets a row
// for the graph in the slot its stock row left, carrying that row's fields (its per-row variable
// tables included) with only the instance name and scriptasset changed. The rows the off step closed
// up move back, so every other row keeps its slot.
class StockAsGraphCommand final : public model::Command {
public:
    std::unique_ptr<StockScriptCommand>     off;
    std::vector<StockScriptCommand::Moved>  rows;
    std::string                             text;

    void apply(model::DocumentEditor& ed) override {
        off->apply(ed);
        shift(ed, false);
        for (const auto& m : rows) {
            ed.create_component(m.actor, off->system, m.row.instance_name);
            for (const auto& [id, value] : m.row.fields) ed.set_field(m.actor, off->system, m.row.instance_name, id, value);
        }
    }
    void revert(model::DocumentEditor& ed) override {
        for (const auto& m : rows) ed.remove_component(m.actor, off->system, m.row.instance_name);
        shift(ed, true);
        off->revert(ed);
    }
    std::string label() const override { return text; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override {
        std::size_t bytes = sizeof(*this) + off->approx_bytes();
        for (const auto& m : rows) bytes += sizeof(m) + m.row.fields.size() * sizeof(m.row.fields[0]);
        return bytes;
    }

private:
    void shift(model::DocumentEditor& ed, bool closed) {
        for (const auto& s : off->slots) {
            ed.set_field(s.actor, off->system, s.instance, codecs::slot_field(), u32_field(closed ? s.after : s.before));
        }
    }
};

Result<AuthoredCommand> authored(std::unique_ptr<StockScriptCommand> cmd) {
    AuthoredCommand out{std::move(cmd), JournaledCommand{"script.stock", {}}};
    return Result<AuthoredCommand>(std::move(out));
}

}  // namespace

std::vector<ScriptRow> script_rows(const Document& doc) {
    std::vector<ScriptRow> out;
    const codecs::CrEmitter* emitter = script_emitter();
    if (emitter == nullptr) return out;
    Result<model::FieldRef> ref = model::FieldAccess::resolve(emitter->system, "scriptasset");
    if (!ref.has_value()) return out;
    for (const LiveRow& r : live_rows(doc, emitter->system)) {
        if (const std::optional<u64> asset = asset_of(*r.row, ref.value())) {
            out.push_back({r.actor->id, r.row->instance_name, *asset, slot_of(*r.row), true});
        }
    }
    for (const model::Actor* a : model::actors_in_canonical_order(doc)) {
        const std::optional<ParkedRows> parked = parked_of(*a);
        if (!parked) continue;
        for (const ComponentInstance& row : parked->rows) {
            if (const std::optional<u64> asset = asset_of(row, ref.value())) {
                out.push_back({a->id, row.instance_name, *asset, slot_of(row), false});
            }
        }
    }
    return out;
}

Result<AuthoredCommand> author_set_stock_script(const Document& doc, u64 asset, bool on) {
    const codecs::CrEmitter* emitter = script_emitter();
    if (emitter == nullptr) {
        return refuse("SCR.STOCK.NO_TABLE", "This build does not know the game's script component table (CScriptCRWin10).");
    }
    Result<model::FieldRef> ref = model::FieldAccess::resolve(emitter->system, "scriptasset");
    if (!ref.has_value()) return refuse("SCR.STOCK.NO_TABLE", "The script component table has no 'scriptasset' field.");

    auto cmd = std::make_unique<StockScriptCommand>();
    cmd->on = on;
    cmd->system = emitter->system;
    cmd->text = on ? "Switch on stock script" : "Switch off stock script";
    const std::vector<LiveRow> live = live_rows(doc, emitter->system);

    if (!on) {
        std::vector<const ComponentInstance*> leaving;
        std::map<ActorId, std::vector<ComponentInstance>> kept;   // by owner, in the order they leave
        for (const LiveRow& r : live) {
            if (asset_of(*r.row, ref.value()) != asset) continue;
            if (extras_of(*r.actor) == nullptr) {
                return refuse("SCR.STOCK.NO_ACTOR_ROW", "An object running this script has no actor-table row to keep its "
                              "script rows on, so the script cannot be switched off.", r.actor->name);
            }
            leaving.push_back(r.row);
            kept[r.actor->id].push_back(*r.row);
            cmd->moved.push_back({r.actor->id, *r.row});
        }
        if (leaving.empty()) return refuse("SCR.STOCK.EMPTY", "No object on this level runs script " + hex16(asset) + ".");
        std::vector<const LiveRow*>   staying;
        std::vector<codecs::TableRow> table;
        for (const LiveRow& r : live) {
            if (asset_of(*r.row, ref.value()) == asset) continue;
            staying.push_back(&r);
            table.push_back({r.actor->id, slot_of(*r.row)});
        }
        const std::vector<u32> closed = codecs::grouped_slots(table, {});
        for (std::size_t i = 0; i < staying.size(); ++i) {
            if (closed[i] != table[i].slot) cmd->slots.push_back({staying[i]->actor->id, staying[i]->row->instance_name, table[i].slot, closed[i]});
        }
        for (auto& [id, rows] : kept) {
            const model::Actor* owner = model::find_actor(doc, id);
            const ComponentInstance* extras = extras_of(*owner);
            ParkedRows parked = parked_of(*owner).value_or(ParkedRows{});
            parked.owner = owner->nodeid;
            for (ComponentInstance& row : rows) parked.rows.push_back(std::move(row));
            std::optional<std::vector<u8>> bytes = encode_parked_rows(parked);
            if (!bytes) return refuse("SCR.STOCK.UNKEEPABLE", "A script row cannot be kept with its object.", owner->name);
            const std::vector<u8>* before = parked_bytes(*extras);
            cmd->keeps.push_back({id, before ? std::optional(*before) : std::nullopt, std::move(bytes), extras->fields});
        }
        return authored(std::move(cmd));
    }

    if (!has_table(doc, *emitter)) {
        return refuse("SCR.STOCK.TABLE_GONE", "This level's script table left it when its last script was switched off; "
                      "undo that step to bring the script back.");
    }
    for (const model::Actor* a : model::actors_in_canonical_order(doc)) {
        std::optional<ParkedRows> parked = parked_of(*a);
        if (!parked) continue;
        ParkedRows remaining = *parked;
        remaining.rows.clear();
        bool took = false;
        for (ComponentInstance& row : parked->rows) {
            if (asset_of(row, ref.value()) != asset) {
                remaining.rows.push_back(std::move(row));
                continue;
            }
            if (model::find_component(*a, emitter->system, row.instance_name) != nullptr) {
                return refuse("SCR.STOCK.ROW_TAKEN", "Another script row on this object now holds the name the switched-off "
                              "row had.", a->name);
            }
            cmd->moved.push_back({a->id, std::move(row)});
            took = true;
        }
        if (!took) continue;
        const std::vector<u8>* before = parked_bytes(*extras_of(*a));
        std::optional<std::vector<u8>> after;
        if (!remaining.rows.empty()) after = encode_parked_rows(remaining);
        cmd->keeps.push_back({a->id, *before, std::move(after), extras_of(*a)->fields});
    }
    if (cmd->moved.empty()) return refuse("SCR.STOCK.EMPTY", "Script " + hex16(asset) + " is not switched off on this level.");

    // Each row asks for the slot it left and joins its actor's run (grouped_slots): off then on is
    // exact, and a row whose slot went stale (rows added or taken since) still lands beside its
    // actor's other rows instead of splitting them.
    std::vector<codecs::TableRow> table, entering;
    for (const LiveRow& r : live) table.push_back({r.actor->id, slot_of(*r.row)});
    for (const auto& m : cmd->moved) entering.push_back({m.actor, slot_of(m.row)});
    const std::vector<u32> slots = codecs::grouped_slots(table, entering);
    for (std::size_t i = 0; i < live.size(); ++i) {
        if (slots[i] != table[i].slot) cmd->slots.push_back({live[i].actor->id, live[i].row->instance_name, table[i].slot, slots[i]});
    }
    for (std::size_t k = 0; k < cmd->moved.size(); ++k) set_slot(cmd->moved[k].row, slots[live.size() + k]);
    return authored(std::move(cmd));
}

Result<std::unique_ptr<model::Command>> author_edit_stock_as_graph(const Document& doc, u64 stock_asset, std::string_view map,
                                                                   std::string_view graph_name) {
    const auto fail = [](const char* code, std::string message, std::string subject = {}) -> Result<std::unique_ptr<model::Command>> {
        return std::vector{blocking(code, std::move(message), std::move(subject))};
    };
    const Result<keys::MapScopedKey> key = keys::map_scoped(map, graph_name);
    if (!key.has_value()) return std::vector<Diagnostic>(key.diagnostics().begin(), key.diagnostics().end());
    Result<AuthoredCommand> off = author_set_stock_script(doc, stock_asset, false);
    if (!off.has_value()) return std::vector<Diagnostic>(off.diagnostics().begin(), off.diagnostics().end());

    auto cmd = std::make_unique<StockAsGraphCommand>();
    cmd->off.reset(static_cast<StockScriptCommand*>(off.value().command.release()));
    cmd->text = "Open stock script as graph " + std::string(graph_name);
    const Result<model::FieldRef> asset = model::FieldAccess::resolve(cmd->off->system, "scriptasset");
    if (!asset.has_value()) return fail("SCR.STOCK.NO_TABLE", "The script component table has no 'scriptasset' field.");
    // script::script_component_name; persistence does not link the scripting module
    const Symbol64 instance = rad_hash("script_" + std::string(graph_name));
    std::set<ActorId> owners;
    for (const StockScriptCommand::Moved& m : cmd->off->moved) {
        const model::Actor* owner = model::find_actor(doc, m.actor);
        if (!owners.insert(m.actor).second) {
            return fail("SCR.IMPORT.TWO_ROWS", "An object runs this script twice; one graph row cannot stand for both.", owner->name);
        }
        if (model::find_component(*owner, cmd->off->system, instance) != nullptr) {
            return fail("SCR.ATTACH.ALREADY", "'" + std::string(graph_name) + "' is already attached to this object.", owner->name);
        }
        ComponentInstance row = m.row;
        row.instance_name = instance;
        bool replaced = false;
        const model::FieldValue* current = model::FieldAccess::read(row, asset.value());
        for (auto& [id, value] : row.fields) {
            if (&value != current) continue;
            value.kind = registry::ValueKind::U64;
            value.v = static_cast<u64>(key.value().hash);
            replaced = true;
        }
        if (!replaced) return fail("SCR.STOCK.NO_TABLE", "A script row has no 'scriptasset' value to point at the graph.", owner->name);
        cmd->rows.push_back({m.actor, std::move(row)});
    }
    return std::unique_ptr<model::Command>(std::move(cmd));
}

}  // namespace echo::persist
