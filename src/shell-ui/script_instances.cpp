#include <unordered_set>
#include <ui/script_instances.hpp>
#include <ui/finding_text.hpp>
#include <ui/stock_scripts.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/persistence/edit_ops.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <utility>

namespace echo::script {
namespace {

using model::ComponentInstance;
using model::FieldValue;
using model::NestedRow;
using model::NestedTable;
using registry::ValueKind;

bool g_wrong_table = false;
bool g_name_only_row = false;
bool g_hex_subject = false;

constexpr std::array<std::string_view, kScriptTableCount> kTableNames = {
    "realdata", "real2data", "real3data", "real4data", "intdata", "symdata",
    "soundsymdata", "flagdata", "stringdata", "actordata", "connectiondata", "assetelementdata",
};

// Leaf names after id and name, as the registry lays each row out (cr_shapes SScriptCD::S*Data).
struct LeafSpec { std::string_view name; ValueKind kind; };
std::span<const LeafSpec> value_leaves(ScriptTable t) {
    static constexpr LeafSpec real[] = {{"value", ValueKind::F32}, {"pad20", ValueKind::U32}};
    static constexpr LeafSpec real2[] = {{"val_x", ValueKind::F32}, {"val_y", ValueKind::F32}};
    static constexpr LeafSpec real3[] = {{"val_x", ValueKind::F32}, {"val_y", ValueKind::F32}, {"val_z", ValueKind::F32}, {"pad28", ValueKind::U32}};
    static constexpr LeafSpec real4[] = {{"val_x", ValueKind::F32}, {"val_y", ValueKind::F32}, {"val_z", ValueKind::F32}, {"val_w", ValueKind::F32}};
    static constexpr LeafSpec u64v[] = {{"value", ValueKind::U64}};
    static constexpr LeafSpec flag[] = {{"value", ValueKind::U32}, {"pad20", ValueKind::U32}};
    static constexpr LeafSpec str[] = {{"value", ValueKind::Bytes}};
    static constexpr LeafSpec actor[] = {{"actor_name", ValueKind::U64}, {"actor_type", ValueKind::U32}, {"actor_pad12", ValueKind::U32}};
    static constexpr LeafSpec conn[] = {{"node_name", ValueKind::U64}, {"node_type", ValueKind::U32}, {"node_pad12", ValueKind::U32}};
    static constexpr LeafSpec asset[] = {{"asset_lo", ValueKind::U64}, {"asset_hi", ValueKind::U64}, {"elementname", ValueKind::U64}, {"elementtype", ValueKind::U64}};
    switch (t) {
    case ScriptTable::Real: return real;
    case ScriptTable::Real2: return real2;
    case ScriptTable::Real3: return real3;
    case ScriptTable::Real4: return real4;
    case ScriptTable::Int:
    case ScriptTable::Symbol:
    case ScriptTable::SoundSymbol: return u64v;
    case ScriptTable::Flag: return flag;
    case ScriptTable::String: return str;
    case ScriptTable::Actor: return actor;
    case ScriptTable::Connection: return conn;
    case ScriptTable::AssetElement: return asset;
    }
    return {};
}

std::optional<ScriptTable> table_of_kind(VarKind k) {
    switch (k) {
    case VarKind::Real: return ScriptTable::Real;
    case VarKind::Real2: return ScriptTable::Real2;
    case VarKind::Real3: return ScriptTable::Real3;
    case VarKind::Real4:
    case VarKind::Rotation: return ScriptTable::Real4;
    case VarKind::Int: return ScriptTable::Int;
    case VarKind::Symbol: return ScriptTable::Symbol;
    case VarKind::SoundSymbol: return ScriptTable::SoundSymbol;
    case VarKind::Flag:
    case VarKind::Bool: return ScriptTable::Flag;
    case VarKind::String: return ScriptTable::String;
    case VarKind::Actor: return ScriptTable::Actor;
    case VarKind::AssetElement: return ScriptTable::AssetElement;
    }
    return std::nullopt;
}

// The tables a value of this alternative may live in.
std::vector<ScriptTable> tables_for(const ScriptParamValue& v) {
    switch (v.index()) {
    case 0: return {ScriptTable::Real};
    case 1: return {ScriptTable::Real2};
    case 2: return {ScriptTable::Real3};
    case 3: return {ScriptTable::Real4};
    case 4: return {ScriptTable::Int};
    case 5: return {ScriptTable::Symbol, ScriptTable::SoundSymbol};
    case 6: return {ScriptTable::Flag};
    case 7: return {ScriptTable::String};
    case 8: return {ScriptTable::Actor};
    case 9: return {ScriptTable::Connection};
    default: return {ScriptTable::AssetElement};
    }
}

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

Result<persist::AuthoredCommand> refuse(const char* code, std::string message, std::string subject = {}) {
    return Result<persist::AuthoredCommand>(std::vector<Diagnostic>{blocking(code, std::move(message), std::move(subject))});
}

const codecs::CrEmitter* script_emitter() {
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        if (e.type_name == "CScriptCRWin10") return &e;
    }
    return nullptr;
}

const FieldValue* leaf(const NestedRow& row, std::string_view name) {
    for (const auto& [n, v] : row.leaves) {
        if (n == name) return &v;
    }
    return nullptr;
}

FieldValue* leaf(NestedRow& row, std::string_view name) {
    for (auto& [n, v] : row.leaves) {
        if (n == name) return &v;
    }
    return nullptr;
}

u64 u64_of(const FieldValue* v) {
    if (v == nullptr) return 0;
    if (const u64* p = std::get_if<u64>(&v->v)) return *p;
    if (const Symbol64* p = std::get_if<Symbol64>(&v->v)) return static_cast<u64>(*p);
    if (const u32* p = std::get_if<u32>(&v->v)) return *p;
    return 0;
}
u32 u32_of(const FieldValue* v) { return static_cast<u32>(u64_of(v)); }
f32 f32_of(const FieldValue* v) {
    const f32* p = v ? std::get_if<f32>(&v->v) : nullptr;
    return p ? *p : 0.f;
}

std::optional<u32> u32_field(const ComponentInstance& c, CsNameHash system, std::string_view name) {
    Result<model::FieldRef> ref = model::FieldAccess::resolve(system, name);
    if (!ref.has_value()) return std::nullopt;
    const FieldValue* v = model::FieldAccess::read(c, ref.value());
    if (v == nullptr) return std::nullopt;
    return u32_of(v);
}

std::optional<u64> asset_of(const ComponentInstance& c, CsNameHash system) {
    Result<model::FieldRef> ref = model::FieldAccess::resolve(system, "scriptasset");
    if (!ref.has_value()) return std::nullopt;
    const FieldValue* v = model::FieldAccess::read(c, ref.value());
    if (v == nullptr) return std::nullopt;
    return u64_of(v);
}

ScriptParamValue decode_value(ScriptTable t, const NestedRow& row) {
    switch (t) {
    case ScriptTable::Real: return f32_of(leaf(row, "value"));
    case ScriptTable::Real2: return std::array<f32, 2>{f32_of(leaf(row, "val_x")), f32_of(leaf(row, "val_y"))};
    case ScriptTable::Real3: return std::array<f32, 3>{f32_of(leaf(row, "val_x")), f32_of(leaf(row, "val_y")), f32_of(leaf(row, "val_z"))};
    case ScriptTable::Real4:
        return std::array<f32, 4>{f32_of(leaf(row, "val_x")), f32_of(leaf(row, "val_y")), f32_of(leaf(row, "val_z")), f32_of(leaf(row, "val_w"))};
    case ScriptTable::Int: return static_cast<i64>(u64_of(leaf(row, "value")));
    case ScriptTable::Symbol:
    case ScriptTable::SoundSymbol: return u64_of(leaf(row, "value"));
    case ScriptTable::Flag: return u32_of(leaf(row, "value")) != 0;
    case ScriptTable::String: {
        const FieldValue* v = leaf(row, "value");
        const std::vector<u8>* b = v ? std::get_if<std::vector<u8>>(&v->v) : nullptr;
        if (b == nullptr) return std::string();
        const auto end = std::find(b->begin(), b->end(), u8{0});
        return std::string(b->begin(), end);
    }
    case ScriptTable::Actor: return ActorRefValue{u64_of(leaf(row, "actor_name")), u32_of(leaf(row, "actor_type"))};
    case ScriptTable::Connection: return ConnectionValue{u64_of(leaf(row, "node_name")), u32_of(leaf(row, "node_type"))};
    case ScriptTable::AssetElement:
        return AssetElementValue{u64_of(leaf(row, "asset_lo")), u64_of(leaf(row, "asset_hi")), u64_of(leaf(row, "elementname")),
                                 u64_of(leaf(row, "elementtype"))};
    }
    return f32{};
}

template <class T>
T start_as(const SchemaVar& var) {
    T out{};
    std::memcpy(&out, var.start.data(), std::min(sizeof out, var.start.size()));
    return out;
}

ScriptParamValue default_value(ScriptTable t, const SchemaVar& var) {
    switch (t) {
    case ScriptTable::Real: return start_as<f32>(var);
    case ScriptTable::Real2: return start_as<std::array<f32, 2>>(var);
    case ScriptTable::Real3: return start_as<std::array<f32, 3>>(var);
    case ScriptTable::Real4: return start_as<std::array<f32, 4>>(var);
    case ScriptTable::Int: return static_cast<i64>(start_as<i32>(var));   // the script holds 32 bits of the row's 64
    case ScriptTable::Symbol:
    case ScriptTable::SoundSymbol: return start_as<u64>(var);
    case ScriptTable::Flag: return start_as<u8>(var) != 0;
    case ScriptTable::String: return std::string(var.start.begin(), std::ranges::find(var.start, u8{0}));
    case ScriptTable::Actor: return ActorRefValue{start_as<u64>(var), 0};
    case ScriptTable::Connection: return ConnectionValue{};
    case ScriptTable::AssetElement: return AssetElementValue{};
    }
    return f32{};
}

void set_f32(NestedRow& row, std::string_view name, f32 v) {
    if (FieldValue* p = leaf(row, name)) p->v = v;
}
void set_u64(NestedRow& row, std::string_view name, u64 v) {
    if (FieldValue* p = leaf(row, name)) {
        if (std::holds_alternative<Symbol64>(p->v)) p->v = static_cast<Symbol64>(v);
        else p->v = v;
    }
}
void set_u32(NestedRow& row, std::string_view name, u32 v) {
    if (FieldValue* p = leaf(row, name)) p->v = v;
}

void encode_value(ScriptTable t, const ScriptParamValue& value, NestedRow& row) {
    std::visit([&](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, f32>) {
            set_f32(row, "value", v);
        } else if constexpr (std::is_same_v<T, std::array<f32, 2>> || std::is_same_v<T, std::array<f32, 3>> ||
                             std::is_same_v<T, std::array<f32, 4>>) {
            constexpr std::string_view axes[] = {"val_x", "val_y", "val_z", "val_w"};
            for (std::size_t i = 0; i < v.size(); ++i) set_f32(row, axes[i], v[i]);
        } else if constexpr (std::is_same_v<T, i64>) {
            set_u64(row, "value", static_cast<u64>(v));
        } else if constexpr (std::is_same_v<T, u64>) {
            set_u64(row, "value", v);
        } else if constexpr (std::is_same_v<T, bool>) {
            set_u32(row, "value", v ? 1u : 0u);
        } else if constexpr (std::is_same_v<T, std::string>) {
            if (FieldValue* p = leaf(row, "value")) {
                std::vector<u8> bytes(64, 0);
                std::copy(v.begin(), v.end(), bytes.begin());
                p->v = std::move(bytes);
            }
        } else if constexpr (std::is_same_v<T, ActorRefValue>) {
            set_u64(row, "actor_name", v.actor_name);
            set_u32(row, "actor_type", v.actor_type);
        } else if constexpr (std::is_same_v<T, ConnectionValue>) {
            set_u64(row, "node_name", v.node_name);
            set_u32(row, "node_type", v.node_type);
        }
    }, value);
    (void)t;
}

std::string friendly_label(const SchemaVar* var, u64 name) {
    if (var != nullptr && !var->debug_name.empty()) return var->debug_name;
    std::string shown = display_name(name);
    if (!shown.empty() && shown.rfind("0x", 0) != 0) return shown;
    return ui::shown_symbol(name);
}

bool answers(const SchemaVar& var, const ParamKey& key) {
    return table_of_kind(var.kind) == key.table && (var.name_hash == key.name || (var.row == SchemaVar::Row::ById && var.id == key.id));
}

const SchemaVar* schema_var(const std::shared_ptr<const ScriptSchema>& schema, const ParamKey& key) {
    if (schema == nullptr) return nullptr;
    const auto it = std::ranges::find_if(schema->vars, [&](const SchemaVar& v) { return answers(v, key); });
    return it != schema->vars.end() ? &*it : nullptr;
}

ParamKey row_key(ScriptTable table, const SchemaVar& var) {
    constexpr u64 kUnset = ~u64{0};
    return var.row == SchemaVar::Row::ById ? ParamKey{table, var.id, kUnset} : ParamKey{table, kUnset, var.name_hash};
}

void mark_authorable(ScriptParam& p) {
    if (p.usage == ParamUsage::Rotation) {
        p.authorable = false;
        p.why_not = "The game can't store a rotation on an object for its script. The script uses its own.";
    } else if (p.table == ScriptTable::AssetElement) {
        p.authorable = false;
        p.why_not = "Asset-element values are shown for reference; no stock level sets one.";
    }
}

ScriptInstanceView view_of(const model::Actor& a, const ComponentInstance& c, CsNameHash system) {
    ScriptInstanceView view;
    view.host = a.id;
    view.instance = c.instance_name;
    view.asset = asset_of(c, system).value_or(0);
    view.flags_raw = u32_field(c, system, "component_flags").value_or(0);
    view.starts_enabled = (view.flags_raw & 1u) == 0;
    view.numpooled = static_cast<u16>(u32_field(c, system, "numpooled").value_or(0));
    for (const auto& [id, value] : c.fields) {
        if (id == codecs::slot_field()) view.slot = u32_of(&value);
    }
    const std::shared_ptr<const ScriptSchema> schema = schema_for(view.asset);
    std::vector<const SchemaVar*> present;
    for (std::size_t t = 0; t < kScriptTableCount; ++t) {
        Result<NestedTable> table = model::read_nested(c, kTableNames[t]);
        if (!table.has_value()) continue;
        for (const NestedRow& row : table.value().rows) {
            ScriptParam p;
            p.table = static_cast<ScriptTable>(t);
            p.id = u64_of(leaf(row, "id"));
            p.name = u64_of(leaf(row, "name"));
            const SchemaVar* var = schema_var(schema, key_of(p));
            p.label = friendly_label(var, var != nullptr ? var->name_hash : p.name);
            p.value = decode_value(p.table, row);
            if (var != nullptr) {
                p.usage = var->usage;
                p.unit = var->unit;
                p.written = var->written;
                p.variable = var->name_hash;
                if (var->row != SchemaVar::Row::None) p.script_value = default_value(p.table, *var);
                present.push_back(var);
            }
            p.unused = var == nullptr && schema != nullptr && schema->whole && p.table != ScriptTable::Connection;
            mark_authorable(p);
            view.params.push_back(std::move(p));
        }
    }
    if (schema != nullptr && schema->whole) {
        for (const SchemaVar& var : schema->vars) {
            if (std::ranges::find(present, &var) != present.end()) continue;
            if (var.row == SchemaVar::Row::None && var.kind != VarKind::Rotation) continue;
            const std::optional<ScriptTable> table = table_of_kind(var.kind);
            if (!table) continue;
            const ParamKey key = row_key(*table, var);
            ScriptParam p;
            p.table = *table;
            p.id = key.id;
            p.name = key.name;
            p.label = friendly_label(&var, var.name_hash);
            p.usage = var.usage;
            p.unit = var.unit;
            p.written = var.written;
            p.variable = var.name_hash;
            p.value = default_value(*table, var);
            p.script_value = p.value;
            p.source = ScriptParam::Source::SchemaDefault;
            mark_authorable(p);
            view.params.push_back(std::move(p));
        }
    }
    return view;
}

struct Target {
    const model::Actor*      actor{};
    const ComponentInstance* row{};
};

std::optional<Target> find_target(const model::Document& doc, ActorId host, Symbol64 instance, CsNameHash system) {
    const model::Actor* a = model::find_actor(doc, host);
    if (a == nullptr) return std::nullopt;
    const ComponentInstance* c = model::find_component(*a, system, instance);
    if (c == nullptr) return std::nullopt;
    return Target{a, c};
}

// An unnamed row is named the way its card lists it: its place among the card's unnamed rows, and the script.
// A key stored twice names both places, so an ambiguous refusal points at each row it could mean.
std::string param_subject(const model::Document& doc, const model::Actor& a, const ComponentInstance& c, CsNameHash system,
                          const ParamKey& key) {
    const u64 asset = asset_of(c, system).value_or(0);
    const std::shared_ptr<const ScriptSchema> schema = schema_for(asset);
    const SchemaVar* var = schema_var(schema, key);
    std::string label = friendly_label(var, var != nullptr ? var->name_hash : key.name);
    if (g_hex_subject || !label.starts_with("unnamed ")) return label;
    const std::string script = "script '" + ui::script_display_name(doc, a.id, c.instance_name) + "'";
    std::vector<std::size_t> places;
    std::size_t number = 0;
    for (const ScriptParam& p : view_of(a, c, system).params) {
        if (!p.label.starts_with("unnamed ")) continue;
        ++number;
        if (p.source == ScriptParam::Source::Row && key_of(p) == key) places.push_back(number);
    }
    if (places.empty()) return "an unnamed setting of " + script;
    if (places.size() == 1) return "unnamed setting " + std::to_string(places[0]) + " of " + script;
    std::string list;
    for (std::size_t i = 0; i < places.size(); ++i) {
        list += (i == 0 ? "" : i + 1 == places.size() ? " and " : ", ") + std::to_string(places[i]);
    }
    return "unnamed settings " + list + " of " + script;
}

// Why `value` can't go into a row of `table`; empty when it can.
bool is_finite(const ScriptParamValue& value) {
    const auto all_finite = [](const auto& lanes) { return std::ranges::all_of(lanes, [](f32 lane) { return std::isfinite(lane); }); };
    if (const auto* v = std::get_if<f32>(&value)) return std::isfinite(*v);
    if (const auto* v = std::get_if<std::array<f32, 2>>(&value)) return all_finite(*v);
    if (const auto* v = std::get_if<std::array<f32, 3>>(&value)) return all_finite(*v);
    if (const auto* v = std::get_if<std::array<f32, 4>>(&value)) return all_finite(*v);
    return true;
}

std::string why_not_a_value(ScriptTable table, const ScriptParamValue& value) {
    if (const std::string* s = std::get_if<std::string>(&value);
        s != nullptr && (s->size() > 63 || std::any_of(s->begin(), s->end(), [](char ch) { return static_cast<u8>(ch) > 127; }))) {
        return "Text values hold at most 63 plain ASCII characters. Shorten it and retry.";
    }
    if (!is_finite(value)) return "That number is too large for the game. Enter a smaller one.";
    // The row has room for 64 bits, but a script reads the low 32.
    if (const i64* whole = std::get_if<i64>(&value); whole != nullptr && !std::in_range<i32>(*whole))
        return "A script's whole number goes from -2,147,483,648 to 2,147,483,647. Enter one in that range.";
    if (std::holds_alternative<AssetElementValue>(value)) return "Asset-element values can't be edited here yet.";
    const std::vector<ScriptTable> fits = tables_for(value);
    if (std::ranges::find(fits, table) == fits.end()) return "That value is not the kind this setting holds. Enter one of its own kind and retry.";
    return {};
}

Result<persist::AuthoredCommand> replace_table(const model::Document& doc, const Target& t, const NestedTable& table,
                                               const std::string& label) {
    Result<ComponentInstance> next = model::write_nested(*t.row, table);
    if (!next.has_value()) return Result<persist::AuthoredCommand>(std::vector<Diagnostic>(next.diagnostics().begin(), next.diagnostics().end()));
    return persist::author_replace_component(doc, t.actor->id, std::move(next.value()), label);
}

Result<persist::AuthoredCommand> refuse_ambiguous(const std::string& subject) {
    return refuse("SCR.PARAM.AMBIGUOUS",
                  "This script stores two values under the same id and name, so the editor can't tell which one to change. Nothing was changed.",
                  subject);
}

}  // namespace

std::string_view script_table_name(ScriptTable t) noexcept { return kTableNames[static_cast<std::size_t>(t)]; }

std::vector<StoredValue> stored_values(const ComponentInstance& c) {
    std::vector<StoredValue> out;
    for (std::size_t t = 0; t < kScriptTableCount; ++t) {
        const Result<NestedTable> table = model::read_nested(c, kTableNames[t]);
        if (!table.has_value()) continue;
        const auto kind = static_cast<ScriptTable>(t);
        for (const NestedRow& row : table.value().rows)
            out.push_back({{kind, u64_of(leaf(row, "id")), u64_of(leaf(row, "name"))}, decode_value(kind, row)});
    }
    return out;
}

u64 script_asset_of(const ComponentInstance& c) { return asset_of(c, c.system).value_or(0); }

std::vector<ScriptInstanceView> script_instances(const model::Document& doc, ActorId host) {
    std::vector<ScriptInstanceView> out;
    const codecs::CrEmitter* emitter = script_emitter();
    const model::Actor* a = model::find_actor(doc, host);
    if (emitter == nullptr || a == nullptr) return out;
    for (const ComponentInstance* c : model::components_in_canonical_order(*a)) {
        if (c->system == emitter->system) out.push_back(view_of(*a, *c, emitter->system));
    }
    return out;
}

std::vector<u64> script_assets_on(const model::Document& doc, ActorId host) {
    std::vector<u64> out;
    const codecs::CrEmitter* emitter = script_emitter();
    const model::Actor* a = model::find_actor(doc, host);
    if (emitter == nullptr || a == nullptr) return out;
    for (const ComponentInstance* c : model::components_in_canonical_order(*a)) {
        if (c->system == emitter->system) out.push_back(script_asset_of(*c));
    }
    return out;
}

std::vector<ScriptInstanceView> script_instances_of(const model::Document& doc, u64 asset) {
    std::vector<ScriptInstanceView> out;
    const codecs::CrEmitter* emitter = script_emitter();
    if (emitter == nullptr) return out;
    for (const model::Actor* a : model::actors_in_canonical_order(doc)) {
        for (const ComponentInstance* c : model::components_in_canonical_order(*a)) {
            if (c->system == emitter->system && asset_of(*c, emitter->system) == asset) out.push_back(view_of(*a, *c, emitter->system));
        }
    }
    return out;
}

std::vector<u64> script_assets_in(const model::Document& doc) {
    std::vector<u64> out;
    const codecs::CrEmitter* emitter = script_emitter();
    if (emitter == nullptr) return out;
    std::unordered_set<u64> seen;
    for (const model::Actor* a : model::actors_in_canonical_order(doc)) {
        for (const ComponentInstance* c : model::components_in_canonical_order(*a)) {
            if (c->system != emitter->system) continue;
            const auto asset = asset_of(*c, emitter->system);
            if (asset && *asset != 0 && seen.insert(*asset).second) out.push_back(*asset);
        }
    }
    return out;
}

std::size_t script_count_on(const model::Document& doc, ActorId host) {
    const model::Actor* a = model::find_actor(doc, host);
    return a != nullptr ? script_count_on(*a) : 0;
}

std::size_t script_count_on(const model::Actor& host) {
    static const codecs::CrEmitter* const emitter = script_emitter();
    if (emitter == nullptr) return 0;
    return static_cast<std::size_t>(std::ranges::count(host.components, emitter->system, &ComponentInstance::system));
}

std::vector<HostedScript> scripts_on(const model::Document& doc, ActorId host) {
    std::vector<HostedScript> out;
    const codecs::CrEmitter* emitter = script_emitter();
    const model::Actor* a = model::find_actor(doc, host);
    if (emitter == nullptr || a == nullptr) return out;
    for (const ComponentInstance* c : model::components_in_canonical_order(*a)) {
        if (c->system == emitter->system) out.push_back({host, c->instance_name, asset_of(*c, emitter->system).value_or(0)});
    }
    return out;
}

std::optional<HostedScript> first_script_of(const model::Document& doc, u64 asset) {
    const codecs::CrEmitter* emitter = script_emitter();
    if (emitter == nullptr) return std::nullopt;
    for (const model::Actor* a : model::actors_in_canonical_order(doc)) {
        for (const ComponentInstance* c : model::components_in_canonical_order(*a)) {
            if (c->system == emitter->system && asset_of(*c, emitter->system) == asset) return HostedScript{a->id, c->instance_name, asset};
        }
    }
    return std::nullopt;
}

Result<persist::AuthoredCommand> author_set_param(const model::Document& doc, ActorId host, Symbol64 instance, const ParamKey& key,
                                                  const ScriptParamValue& value) {
    const codecs::CrEmitter* emitter = script_emitter();
    if (emitter == nullptr) return refuse("SCR.PARAM.NO_INSTANCE", "This build does not know the game's script component table (CScriptCRWin10).");
    const std::optional<Target> t = find_target(doc, host, instance, emitter->system);
    if (!t) return refuse("SCR.PARAM.NO_INSTANCE", "That object no longer runs this script. Select it again and retry.");
    const std::string subject = param_subject(doc, *t->actor, *t->row, emitter->system, key);
    if (const std::string why = why_not_a_value(key.table, value); !why.empty()) return refuse("SCR.PARAM.NOT_AUTHORABLE", why, subject);
    const std::vector<ScriptTable> fits = tables_for(value);
    for (const ScriptTable table : fits) {
        if (table != key.table && !g_name_only_row) continue;
        Result<NestedTable> rows = model::read_nested(*t->row, script_table_name(table));
        if (!rows.has_value()) continue;
        NestedTable& nt = rows.value();
        const auto it = std::find_if(nt.rows.begin(), nt.rows.end(), [&](const NestedRow& r) {
            return u64_of(leaf(r, "name")) == key.name && (g_name_only_row || u64_of(leaf(r, "id")) == key.id);
        });
        if (it == nt.rows.end()) continue;
        if (!g_name_only_row && std::find_if(std::next(it), nt.rows.end(), [&](const NestedRow& r) {
                return u64_of(leaf(r, "id")) == key.id && u64_of(leaf(r, "name")) == key.name;
            }) != nt.rows.end()) {
            return refuse_ambiguous(subject);
        }
        if (!g_wrong_table) {
            encode_value(table, value, *it);
            return replace_table(doc, *t, nt, "Set " + subject);
        }
        std::optional<NestedTable> other;
        for (std::size_t step = 1; step < kScriptTableCount && !other; ++step) {
            const auto wrong = static_cast<ScriptTable>((static_cast<std::size_t>(table) + step) % kScriptTableCount);
            Result<NestedTable> candidate = model::read_nested(*t->row, script_table_name(wrong));
            if (candidate.has_value() && !candidate.value().rows.empty()) other = std::move(candidate.value());
        }
        if (!other) return refuse("SCR.PARAM.NO_ROW", "planted writer found no row", subject);
        NestedRow probe = *it;
        encode_value(table, value, probe);
        NestedRow& victim = other.value().rows.front();
        if (victim.leaves.size() > 2 && probe.leaves.size() > 2) victim.leaves[2].second = probe.leaves[2].second;
        return replace_table(doc, *t, other.value(), "Set " + subject);
    }
    return refuse("SCR.PARAM.NO_ROW", "This script instance has no stored value for that parameter yet. Press + to override it first.", subject);
}

Result<persist::AuthoredCommand> author_add_param(const model::Document& doc, ActorId host, Symbol64 instance, u64 name_hash) {
    const codecs::CrEmitter* emitter = script_emitter();
    const std::optional<Target> t = emitter != nullptr ? find_target(doc, host, instance, emitter->system) : std::nullopt;
    const std::shared_ptr<const ScriptSchema> schema = t ? schema_for(asset_of(*t->row, emitter->system).value_or(0)) : nullptr;
    if (schema != nullptr) {
        for (const SchemaVar& var : schema->vars) {
            const std::optional<ScriptTable> table = table_of_kind(var.kind);
            if (table && var.name_hash == name_hash) return author_add_param(doc, host, instance, row_key(*table, var), default_value(*table, var));
        }
    }
    return author_add_param(doc, host, instance, ParamKey{ScriptTable::Real, ~u64{0}, name_hash}, f32{});
}

Result<persist::AuthoredCommand> author_add_param(const model::Document& doc, ActorId host, Symbol64 instance, const ParamKey& key,
                                                  const ScriptParamValue& value) {
    const codecs::CrEmitter* emitter = script_emitter();
    if (emitter == nullptr) return refuse("SCR.PARAM.NO_INSTANCE", "This build does not know the game's script component table (CScriptCRWin10).");
    const std::optional<Target> t = find_target(doc, host, instance, emitter->system);
    if (!t) return refuse("SCR.PARAM.NO_INSTANCE", "That object no longer runs this script. Select it again and retry.");
    const std::shared_ptr<const ScriptSchema> schema = schema_for(asset_of(*t->row, emitter->system).value_or(0));
    const SchemaVar* var = schema_var(schema, key);
    const std::string subject = friendly_label(var, var != nullptr ? var->name_hash : key.name);
    if (var == nullptr || var->row == SchemaVar::Row::None) {
        return refuse("SCR.PARAM.NO_SCHEMA",
                      "We don't know how this script names its stored values, so a new one can't be added safely. Edit the values it already has.",
                      subject);
    }
    if (const std::string why = why_not_a_value(key.table, value); !why.empty()) return refuse("SCR.PARAM.NOT_AUTHORABLE", why, subject);
    Result<NestedTable> rows = model::read_nested(*t->row, script_table_name(key.table));
    if (!rows.has_value()) return Result<persist::AuthoredCommand>(std::vector<Diagnostic>(rows.diagnostics().begin(), rows.diagnostics().end()));
    NestedTable& nt = rows.value();
    if (std::ranges::any_of(nt.rows, [&](const NestedRow& r) { return answers(*var, {key.table, u64_of(leaf(r, "id")), u64_of(leaf(r, "name"))}); })) {
        return refuse("SCR.PARAM.ROW_EXISTS", "This value is already overridden on this object.", subject);
    }
    NestedRow row;
    auto add = [&](std::string_view name, ValueKind kind) {
        FieldValue v;
        v.kind = kind;
        if (kind == ValueKind::F32) v.v = f32{};
        else if (kind == ValueKind::U64) v.v = u64{};
        else if (kind == ValueKind::Bytes) v.v = std::vector<u8>(64, 0);
        else v.v = u32{};
        row.leaves.emplace_back(std::string(name), std::move(v));
    };
    add("id", ValueKind::U64);
    add("name", ValueKind::U64);
    for (const LeafSpec& l : value_leaves(key.table)) add(l.name, l.kind);
    const ParamKey stored = row_key(key.table, *var);
    set_u64(row, "id", stored.id);
    set_u64(row, "name", stored.name);
    encode_value(key.table, value, row);
    nt.rows.push_back(std::move(row));
    return replace_table(doc, *t, nt, "Override " + subject);
}

Result<persist::AuthoredCommand> author_remove_param(const model::Document& doc, ActorId host, Symbol64 instance, const ParamKey& key) {
    const codecs::CrEmitter* emitter = script_emitter();
    if (emitter == nullptr) return refuse("SCR.PARAM.NO_INSTANCE", "This build does not know the game's script component table (CScriptCRWin10).");
    const std::optional<Target> t = find_target(doc, host, instance, emitter->system);
    if (!t) return refuse("SCR.PARAM.NO_INSTANCE", "That object no longer runs this script. Select it again and retry.");
    const std::string subject = param_subject(doc, *t->actor, *t->row, emitter->system, key);
    Result<NestedTable> rows = model::read_nested(*t->row, script_table_name(key.table));
    if (rows.has_value()) {
        NestedTable& nt = rows.value();
        const auto is_key = [&](const NestedRow& r) { return u64_of(leaf(r, "id")) == key.id && u64_of(leaf(r, "name")) == key.name; };
        const auto it = std::find_if(nt.rows.begin(), nt.rows.end(), is_key);
        if (it != nt.rows.end() && std::find_if(std::next(it), nt.rows.end(), is_key) != nt.rows.end()) return refuse_ambiguous(subject);
        if (it != nt.rows.end()) {
            // The capacity a row was added with goes with it, so an added value taken back leaves the object as it was.
            if (nt.header.size() > 1) {
                if (u64* wide = std::get_if<u64>(&nt.header[1].v); wide != nullptr && *wide == nt.rows.size()) --*wide;
                if (u32* narrow = std::get_if<u32>(&nt.header[1].v); narrow != nullptr && *narrow == nt.rows.size()) --*narrow;
            }
            nt.rows.erase(it);
            return replace_table(doc, *t, nt, "Revert " + subject);
        }
    }
    return refuse("SCR.PARAM.NO_ROW", "This value already uses the script's default.", subject);
}

void plant_wrong_table_writer_for_test(bool on) { g_wrong_table = on; }
void plant_name_only_row_for_test(bool on) { g_name_only_row = on; }
void plant_hex_subject_for_test(bool on) { g_hex_subject = on; }

}  // namespace echo::script
