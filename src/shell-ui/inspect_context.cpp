#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/controller.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/spec-registry/registry.hpp>
#include <algorithm>
#include <cstring>
#include <type_traits>
#include <unordered_map>
#include <variant>

namespace echo::ui::inspect {

namespace {

using detail::ContextState;

Status refusal(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

template <class T>
Status refusal_of(const Result<T>& refused) {
    Status status;
    for (const Diagnostic& d : refused.diagnostics()) status.add(d);
    return status;
}

const model::Actor* actor_named(const ContextState& s, ActorId id) {
    return s.controller.session().commands().editor().actor(id);
}

const model::Actor* primary_actor(const ContextState& s) {
    return s.targets.empty() ? nullptr : actor_named(s, s.targets.front());
}

const model::ComponentInstance* primary_component(const ContextState& s) {
    const model::Actor* actor = primary_actor(s);
    if (actor == nullptr || s.component_index < 0
        || static_cast<std::size_t>(s.component_index) >= actor->components.size()) {
        return nullptr;
    }
    return &actor->components[static_cast<std::size_t>(s.component_index)];
}

const model::FieldValue* stored_value(const model::ComponentInstance& comp, FieldId id) {
    for (const auto& [field, value] : comp.fields) {
        if (field == id) return &value;
    }
    return nullptr;
}

const model::FieldValue* staged_value(const ContextState& s, FieldId id) {
    for (const FieldWrite& w : s.staged) {
        if (w.actor == s.targets.front() && w.component_index == s.component_index && w.field == id) return &w.value;
    }
    return nullptr;
}

const model::FieldValue* leaf_of(const model::NestedRow& row, std::string_view leaf) {
    for (const auto& [name, value] : row.leaves) {
        if (name == leaf) return &value;
    }
    return nullptr;
}

std::optional<u64> as_key(const model::FieldValue& v) {
    return std::visit([](const auto& x) -> std::optional<u64> {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) return static_cast<u64>(x);
        else return std::nullopt;
    }, v.v);
}

std::string_view root_table(std::string_view table, const RowRef* parent) {
    for (; parent != nullptr; parent = parent->parent) table = parent->table;
    return table;
}

// The table `table` names under `parent`, inside `root`, the outermost table of the chain.
const model::NestedTable* descend(const model::NestedTable& root, std::string_view table, const RowRef* parent) {
    std::vector<const RowRef*> chain;
    for (const RowRef* p = parent; p != nullptr; p = p->parent) chain.push_back(p);
    const model::NestedTable* current = &root;
    for (std::size_t i = chain.size(); i-- > 0;) {
        if (chain[i]->row >= current->rows.size()) return nullptr;
        const std::string_view next = i == 0 ? table : chain[i - 1]->table;
        const std::vector<model::NestedTable>& children = current->rows[chain[i]->row].children;
        const auto child = std::find_if(children.begin(), children.end(),
                                        [&](const model::NestedTable& t) { return t.name == next; });
        if (child == children.end()) return nullptr;
        current = &*child;
    }
    return current;
}

model::NestedTable* find_named(std::deque<model::NestedTable>& tables, std::string_view name) {
    const auto it = std::find_if(tables.begin(), tables.end(), [&](const model::NestedTable& t) { return t.name == name; });
    return it == tables.end() ? nullptr : &*it;
}

// The outermost table `name`: staged if any, else read once per document revision.
const model::NestedTable* root_view(ContextState& s, std::string_view name) {
    if (const model::NestedTable* staged = find_named(s.staged_tables, name)) return staged;
    const std::size_t now = s.controller.counters().publishes;
    if (s.read_revision != now) {
        s.read_tables.clear();
        s.read_revision = now;
    }
    if (const model::NestedTable* cached = find_named(s.read_tables, name)) return cached;
    const model::ComponentInstance* comp = primary_component(s);
    if (comp == nullptr) return nullptr;
    Result<model::NestedTable> read = model::read_nested(*comp, name);
    if (!read.has_value()) return nullptr;
    s.read_tables.push_back(std::move(read.value()));
    return &s.read_tables.back();
}

const model::NestedTable* table_at(ContextState& s, std::string_view table, const RowRef* parent) {
    const model::NestedTable* root = root_view(s, root_table(table, parent));
    return root == nullptr ? nullptr : descend(*root, table, parent);
}

const registry::CrLayout* layout_of(CsNameHash system) {
    static const std::unordered_map<u64, const registry::CrLayout*> by_system = [] {
        std::unordered_map<u64, const registry::CrLayout*> map;
        for (const registry::CrLayout& layout : registry::cr_layouts()) {
            if (layout.record != nullptr) map.emplace(static_cast<u64>(registry::system_key_of(layout)), &layout);
        }
        return map;
    }();
    const auto it = by_system.find(static_cast<u64>(system));
    return it == by_system.end() ? nullptr : it->second;
}

const ListSpec* list_spec(CsNameHash system, std::string_view table) {
    const ComponentEditor* editor = editor_for(system);
    if (editor == nullptr) return nullptr;
    for (const ListSpec& list : editor->lists) {
        if (list.table == table) return &list;
    }
    return nullptr;
}

// The component a card edits, on each other target: the same system, and the same place among those of that system.
const std::vector<detail::OtherCopy>& other_copies(ContextState& s) {
    const std::size_t now = s.controller.counters().publishes;
    if (s.others_revision == now) return s.others;
    s.others_revision = now;
    s.others.clear();
    s.spreads.clear();
    const model::Actor*             actor = primary_actor(s);
    const model::ComponentInstance* primary = primary_component(s);
    if (primary == nullptr) return s.others;
    int ordinal = 0;
    for (int i = 0; i < s.component_index; ++i) ordinal += actor->components[static_cast<std::size_t>(i)].system == primary->system ? 1 : 0;
    for (std::size_t t = 1; t < s.targets.size(); ++t) {
        const model::Actor* other = actor_named(s, s.targets[t]);
        if (other == nullptr) continue;
        int seen = 0;
        for (std::size_t c = 0; c < other->components.size(); ++c) {
            if (other->components[c].system != primary->system || seen++ != ordinal) continue;
            s.others.push_back({s.targets[t], static_cast<int>(c), &other->components[c]});
            break;
        }
    }
    return s.others;
}

// Nested FieldIds are positional, so a row leaf is staged on the primary target only.
void stage_own(ContextState& s, FieldId field, const model::FieldValue& value) {
    for (FieldWrite& w : s.staged) {
        if (w.actor == s.targets.front() && w.component_index == s.component_index && w.field == field) {
            w.value = value;
            return;
        }
    }
    s.staged.push_back({s.targets.front(), s.component_index, field, value});
}

void show_staged(ContextState& s) {
    s.controller.preview_component_fields(s.staged);
    s.last = HandleState::Dragging;
}

u32 differing_lanes(const model::FieldValue& a, const model::FieldValue& b) {
    constexpr u32 kAll = ~0u;
    if (a.v.index() != b.v.index()) return kAll;
    return std::visit([&](const auto& x) -> u32 {
        using T = std::decay_t<decltype(x)>;
        const T& y = std::get<T>(b.v);
        if constexpr (std::is_same_v<T, Vec3>) {
            return (x.x != y.x ? 1u : 0u) | (x.y != y.y ? 2u : 0u) | (x.z != y.z ? 4u : 0u);
        } else if constexpr (std::is_same_v<T, std::vector<u8>>) {
            return x == y ? 0u : kAll;
        } else {
            return std::memcmp(&x, &y, sizeof(T)) == 0 ? 0u : kAll;
        }
    }, a.v);
}

// A row edit: the outermost table copied, `change` applied to the rows of `table`, written back with one replace.
template <class Change>
Status edit_rows(EditContext& ctx, ContextState& s, std::string_view table, const RowRef* parent,
                 std::string_view label, Change change) {
    if (ctx.dragging()) {
        return refusal("INSPECT.DRAG_ACTIVE", "Finish or cancel the drag before adding, removing or moving rows.");
    }
    const model::NestedTable* stored = root_view(s, root_table(table, parent));
    if (stored == nullptr) return refusal("INSPECT.LIST_UNREADABLE", "This list can't be edited yet.");
    model::NestedTable root = *stored;
    auto* target = const_cast<model::NestedTable*>(descend(root, table, parent));
    if (target == nullptr) return refusal("INSPECT.ROW_MISSING", "The row that holds this list is gone.");
    if (Status refused = change(target->rows); !refused.ok()) return refused;
    Result<model::ComponentInstance> written = model::write_nested(ctx.component(), root);
    if (!written.has_value()) return refusal_of(written);
    return ctx.replace(std::move(written.value()), label);
}

}  // namespace

std::optional<FieldId> field_id(CsNameHash system, std::string_view field) {
    const registry::CrLayout* layout = layout_of(system);
    if (layout == nullptr) return std::nullopt;
    for (const registry::FieldSpec& spec : layout->record->fields) {
        if (spec.name == field) return spec.id;
    }
    return std::nullopt;
}

const model::Document&   Scope::document() const { return state_->controller.document(); }
const model::Actor&      Scope::actor() const { return *primary_actor(*state_); }
std::span<const ActorId> Scope::targets() const { return state_->targets; }
const NameTable&         Scope::names() const { return state_->controller.session().names(); }
bool                     Scope::locked() const { return state_->locked; }
std::string_view         Scope::map_name() const { return state_->controller.session().map_name(); }
HandleState              Scope::state() const { return state_->last; }

Status Scope::submit(persist::AuthoredCommand command, std::string_view label) {
    return state_->controller.submit_command(std::move(command), std::string(label));
}

const codecs::ShapeSet* Scope::level_shapes() const {
    const std::size_t now = state_->controller.counters().publishes;
    if (state_->level_shapes_revision != now) {
        Result<codecs::ShapeSet> set = codecs::compose_shape_set(document());
        state_->level_shapes = set.ok() ? std::make_shared<const codecs::ShapeSet>(std::move(set.value())) : nullptr;
        state_->level_shapes_revision = now;
    }
    return state_->level_shapes.get();
}

const model::ComponentInstance* Scope::edited_component() const {
    return primary_component(*state_);
}

u64 Scope::model_skeleton(u64 model) const { return state_->controller.model_skeleton(model); }

EditorController& Scope::controller() const { return state_->controller; }

void Scope::add_other_level_models(u64 own, std::vector<SymbolItem>& out) const {
    const std::shared_ptr<const importers::ResourceCatalog> catalog = state_->controller.resource_catalog();
    if (catalog == nullptr) return;
    const std::size_t before = out.size();
    for (const importers::CatalogModel* m : state_->controller.other_level_models(own)) {
        if (std::ranges::any_of(out, [&](const SymbolItem& item) { return item.value == m->model; })) continue;
        const std::string& level = catalog->levels()[m->levels.front()];
        const std::string more = m->levels.size() > 1 ? " and " + std::to_string(m->levels.size() - 1) + " more" : "";
        out.push_back({m->model, display_symbol(names(), m->model) + "   " + level,
                       "Drawn in " + level + more + ". The export lists its files, so the map loads it."});
    }
    if (out.size() == before && model_skeleton(own) != 0) {
        out.push_back({0, "No compatible models in other levels", "No other level has a model built on this model's skeleton.", true});
    }
}

Status Scope::set_level_shape_row(u64 shape_key, std::span<const u8> row, std::string_view label) {
    return state_->controller.set_level_shape_row(shape_key, row, std::string(label));
}

Status Scope::add_component(CsNameHash system, model::ComponentInstance init, std::string_view label) {
    if (state_->targets.empty()) {
        return Status(std::vector<Diagnostic>{{Severity::Blocking, "UI.EDIT.NO_ACTOR", "The edited object is no longer in the level.", {}, {}}});
    }
    return state_->controller.add_component(state_->targets.front(), system, std::move(init), std::string(label));
}

Status Scope::change_static_model(u64 next_model, std::string_view label) {
    const model::ComponentInstance* row = edited_component();
    if (row == nullptr || state_->targets.empty()) {
        return Status(std::vector<Diagnostic>{{Severity::Blocking, "UI.EDIT.NO_ACTOR", "The edited static prop is no longer in the level.", {}, {}}});
    }
    return state_->controller.swap_static_model(state_->targets.front(), row->instance_name, next_model, std::string(label));
}

Status Scope::make_movable(std::string_view label) {
    if (state_->targets.empty()) {
        return Status(std::vector<Diagnostic>{{Severity::Blocking, "UI.EDIT.NO_ACTOR", "The edited static prop is no longer in the level.", {}, {}}});
    }
    return state_->controller.make_movable(state_->targets.front(), std::string(label));
}

Status Scope::make_mover(Vec3 offset, f32 duration, std::string_view label) {
    return state_->controller.make_mover(state_->targets, offset, duration, std::string(label));
}

Status Scope::remove_component(int component_index, std::string_view label) {
    if (state_->targets.empty()) {
        return Status(std::vector<Diagnostic>{{Severity::Blocking, "UI.EDIT.NO_ACTOR", "The edited object is no longer in the level.", {}, {}}});
    }
    return state_->controller.remove_component(state_->targets.front(), component_index, std::string(label));
}

namespace {
struct PickMode {
    const ContextState*    owner = nullptr;
    ActorId                from{};
    std::optional<ActorId> picked;
    bool                   cancelled = false;
};
PickMode g_pick;
}  // namespace

bool Scope::pick_actor(ActorId& out) {
    if (g_pick.owner == state_) {
        if (g_pick.picked) {
            out = *g_pick.picked;
            g_pick = {};
            state_->last = HandleState::Released;
            return true;
        }
        if (g_pick.cancelled) {
            g_pick = {};
            state_->last = HandleState::Cancelled;
        }
        return false;
    }
    g_pick = {state_, state_->targets.empty() ? ActorId{} : state_->targets.front()};
    state_->last = HandleState::Dragging;
    return false;
}

bool                   picking() { return g_pick.owner != nullptr && !g_pick.picked && !g_pick.cancelled; }
std::optional<ActorId> pick_origin() { return picking() ? std::optional<ActorId>(g_pick.from) : std::nullopt; }
void                   deliver_pick(ActorId id) {
    if (picking()) g_pick.picked = id;
}
void cancel_pick() {
    if (picking()) g_pick.cancelled = true;
}

void Scope::navigate(const NavTarget& target) { state_->navigation = target; }

const model::ComponentInstance& EditContext::component() const { return *primary_component(*state_); }
int                             EditContext::component_index() const { return state_->component_index; }

const model::FieldValue* EditContext::value(std::string_view field) const {
    const std::optional<FieldId> id = field_id(component().system, field);
    if (!id) return nullptr;
    if (const model::FieldValue* staged = staged_value(*state_, *id)) return staged;
    return stored_value(component(), *id);
}

const model::FieldValue* EditContext::value(RowRef ref, std::string_view leaf) const {
    // With nothing staged, the stored row is the cached read of its table; resolving the row's FieldId would build
    // the whole column on every call.
    if (ref.parent == nullptr && !state_->staged.empty() && find_named(state_->staged_tables, ref.table) == nullptr) {
        const std::optional<FieldId> id = row_field(ref, leaf);
        if (!id) return nullptr;
        if (const model::FieldValue* staged = staged_value(*state_, *id)) return staged;
        return stored_value(component(), *id);
    }
    const model::NestedTable* table = table_at(*state_, ref.table, ref.parent);
    if (table == nullptr || ref.row >= table->rows.size()) return nullptr;
    return leaf_of(table->rows[ref.row], leaf);
}

// A child table's leaves have no FieldId of their own here: value() and stage() address them by row.
std::optional<FieldId> EditContext::row_field(RowRef ref, std::string_view leaf) const {
    if (ref.parent != nullptr) return std::nullopt;
    const model::ComponentInstance& comp = component();
    const Result<model::NestedFieldRef> resolved = model::NestedAccess::resolve(comp.system, ref.table, leaf);
    if (!resolved.has_value() || comp.fields.empty()) return std::nullopt;
    const std::vector<const model::FieldValue*> column = model::NestedAccess::read(comp, resolved.value());
    if (ref.row >= column.size()) return std::nullopt;
    const auto* first = reinterpret_cast<const char*>(&comp.fields.front().second);
    const std::ptrdiff_t offset = reinterpret_cast<const char*>(column[ref.row]) - first;
    if (offset < 0) return std::nullopt;
    const std::size_t index = static_cast<std::size_t>(offset) / sizeof(comp.fields.front());
    if (index >= comp.fields.size() || &comp.fields[index].second != column[ref.row]) return std::nullopt;
    return comp.fields[index].first;
}

u32 EditContext::row_count(std::string_view table, const RowRef* parent) const {
    const model::NestedTable* found = table_at(*state_, table, parent);
    return found == nullptr ? 0 : static_cast<u32>(found->rows.size());
}

std::optional<u32> EditContext::find_row(std::string_view table, std::string_view key_leaf, u64 key,
                                         const RowRef* parent) const {
    const model::NestedTable* found = table_at(*state_, table, parent);
    if (found == nullptr) return std::nullopt;
    for (u32 r = 0; r < found->rows.size(); ++r) {
        const model::FieldValue* v = leaf_of(found->rows[r], key_leaf);
        if (v != nullptr && as_key(*v) == key) return r;
    }
    return std::nullopt;
}

void EditContext::stage(FieldId field, model::FieldValue value) {
    static_cast<EditContextHost&>(*this).stage_each(field, [&](model::FieldValue& own) { own = value; });
}

void EditContextHost::stage_each(FieldId field, const std::function<void(model::FieldValue&)>& change) {
    ContextState& s = storage_;
    const model::ComponentInstance* primary = primary_component(s);
    if (primary == nullptr) return;
    const std::vector<detail::OtherCopy>& others = other_copies(s);
    std::erase_if(s.staged, [&](const FieldWrite& w) { return w.field == field; });
    s.staged.reserve(s.staged.size() + others.size() + 1);
    const auto put = [&](ActorId actor, int index, const model::ComponentInstance& comp) {
        const model::FieldValue* stored = stored_value(comp, field);
        if (stored == nullptr && actor != s.targets.front()) return;   // missing on the first one: the commit refuses by name
        model::FieldValue value = stored != nullptr ? *stored : model::FieldValue{};
        change(value);
        s.staged.push_back({actor, index, field, std::move(value)});
    };
    put(s.targets.front(), s.component_index, *primary);
    for (const detail::OtherCopy& other : others) put(other.actor, other.index, *other.component);
    show_staged(s);
}

Spread EditContextHost::spread(FieldId field, u32 bit) const {
    ContextState&                 s = *state_;
    const std::vector<detail::OtherCopy>& others = other_copies(s);
    for (const detail::FieldSpread& known : s.spreads) {
        if (known.field == field && known.bit == bit) return known.spread;
    }
    Spread out;
    out.total = static_cast<u32>(s.targets.size());
    const model::FieldValue* own = stored_value(component(), field);
    for (const detail::OtherCopy& other : others) {
        const model::FieldValue* value = stored_value(*other.component, field);
        if (value == nullptr || own == nullptr) continue;
        ++out.applies;
        const u32* a = std::get_if<u32>(&own->v);
        const u32* b = std::get_if<u32>(&value->v);
        if (bit != 0 && a != nullptr && b != nullptr) out.mixed_lanes |= (*a ^ *b) & bit;
        else out.mixed_lanes |= differing_lanes(*own, *value);
    }
    s.spreads.push_back({field, bit, out});
    return out;
}

void EditContext::stage_bit(FieldId field, u32 bit, bool on) {
    ContextState& s = *state_;
    const model::ComponentInstance* primary = primary_component(s);
    if (primary == nullptr) return;
    const auto put = [&](ActorId actor, int index, const model::FieldValue& stored) {
        for (FieldWrite& w : s.staged) {
            if (w.actor != actor || w.component_index != index || w.field != field) continue;
            if (u32* word = std::get_if<u32>(&w.value.v)) *word = on ? (*word | bit) : (*word & ~bit);
            return;
        }
        model::FieldValue value = stored;
        u32& word = std::get<u32>(value.v);
        word = on ? (word | bit) : (word & ~bit);
        s.staged.push_back({actor, index, field, value});
    };
    const auto is_word = [&](const model::ComponentInstance& comp) {
        const model::FieldValue* v = stored_value(comp, field);
        return v != nullptr && std::holds_alternative<u32>(v->v) ? v : nullptr;
    };
    const model::FieldValue* own = is_word(*primary);
    if (own == nullptr) return;
    put(s.targets.front(), s.component_index, *own);
    for (const detail::OtherCopy& other : other_copies(s)) {
        if (const model::FieldValue* v = is_word(*other.component)) put(other.actor, other.index, *v);
    }
    show_staged(s);
}

void EditContext::stage(RowRef ref, std::string_view leaf, model::FieldValue value) {
    ContextState& s = *state_;
    if (ref.parent == nullptr && find_named(s.staged_tables, ref.table) == nullptr) {
        if (const std::optional<FieldId> id = row_field(ref, leaf)) {
            stage_own(s, *id, value);
            show_staged(s);
        }
        return;
    }
    const std::string_view root_name = root_table(ref.table, ref.parent);
    model::NestedTable* root = find_named(s.staged_tables, root_name);
    if (root == nullptr) {
        const model::NestedTable* stored = root_view(s, root_name);
        if (stored == nullptr) return;
        s.staged_tables.push_back(*stored);
        root = &s.staged_tables.back();
    }
    auto* table = const_cast<model::NestedTable*>(descend(*root, ref.table, ref.parent));
    if (table == nullptr || ref.row >= table->rows.size()) return;
    for (auto& [name, stored_leaf] : table->rows[ref.row].leaves) {
        if (name != leaf) continue;
        stored_leaf = std::move(value);
        s.last = HandleState::Dragging;
        return;
    }
}

Status EditContext::commit(std::string_view label) {
    ContextState& s = *state_;
    if (!dragging()) return {};
    std::vector<FieldWrite>         writes = std::move(s.staged);
    std::deque<model::NestedTable> tables = std::move(s.staged_tables);
    s.staged.clear();
    s.staged_tables.clear();
    s.controller.cancel_component_preview();
    s.last = HandleState::Released;
    if (tables.empty()) return s.controller.commit_component_fields(writes, std::string(label));

    // Child-table leaves have no FieldId, so the primary component goes in whole, with its field writes folded in.
    model::ComponentInstance next = component();
    std::vector<FieldWrite>  others;
    for (FieldWrite& w : writes) {
        if (w.actor != s.targets.front() || w.component_index != s.component_index) {
            others.push_back(std::move(w));
            continue;
        }
        for (auto& [field, value] : next.fields) {
            if (field == w.field) value = w.value;
        }
    }
    for (const model::NestedTable& table : tables) {
        Result<model::ComponentInstance> written = model::write_nested(next, table);
        if (!written.has_value()) return refusal_of(written);
        next = std::move(written.value());
    }
    Status status = s.controller.replace_component(s.targets.front(), s.component_index, std::move(next), std::string(label));
    s.stale = true;
    if (status.ok() && !others.empty()) {
        for (const Diagnostic& d : s.controller.commit_component_fields(others, std::string(label)).diagnostics()) status.add(d);
    }
    return status;
}

void EditContext::cancel() {
    state_->staged.clear();
    state_->staged_tables.clear();
    state_->controller.cancel_component_preview();
    state_->last = HandleState::Cancelled;
}

bool EditContext::dragging() const { return !state_->staged.empty() || !state_->staged_tables.empty(); }

Status EditContext::replace(model::ComponentInstance next, std::string_view label) {
    if (dragging()) return refusal("INSPECT.DRAG_ACTIVE", "Finish or cancel the drag before changing the component's shape.");
    Status status = state_->controller.replace_component(state_->targets.front(), state_->component_index,
                                                         std::move(next), std::string(label));
    state_->stale = true;
    return status;
}

Status EditContext::insert_row(RowRef at, model::NestedRow row, std::string_view label) {
    const ListSpec* spec = list_spec(component().system, at.table);
    return edit_rows(*this, *state_, at.table, at.parent, label, [&](std::vector<model::NestedRow>& rows) {
        if (at.row > rows.size()) return refusal("INSPECT.ROW_RANGE", "A row can only be added inside the list or at its end.");
        if (spec != nullptr && spec->max_rows != 0 && rows.size() >= spec->max_rows) {
            return refusal("INSPECT.MAX_ROWS", "This list holds at most " + std::to_string(spec->max_rows) + " rows.");
        }
        rows.insert(rows.begin() + at.row, std::move(row));
        return Status{};
    });
}

Status EditContext::erase_row(RowRef ref, std::string_view label) {
    const ListSpec* spec = list_spec(component().system, ref.table);
    const u32 min_rows = spec == nullptr ? 0 : spec->min_rows;
    return edit_rows(*this, *state_, ref.table, ref.parent, label, [&](std::vector<model::NestedRow>& rows) {
        if (ref.row >= rows.size()) return refusal("INSPECT.ROW_RANGE", "That row is not in the list.");
        if (rows.size() <= min_rows) {
            return refusal("INSPECT.MIN_ROWS", "This list keeps at least " + std::to_string(min_rows) + " rows.");
        }
        rows.erase(rows.begin() + ref.row);
        return Status{};
    });
}

Status EditContext::move_row(RowRef from, u32 to, std::string_view label) {
    const ListSpec* spec = list_spec(component().system, from.table);
    if (spec == nullptr || !spec->reorderable) {
        return refusal("INSPECT.NOT_REORDERABLE", "The order of this list's rows means something to the game; it can't be changed.");
    }
    if (from.row == to) return {};
    return edit_rows(*this, *state_, from.table, from.parent, label, [&](std::vector<model::NestedRow>& rows) {
        if (from.row >= rows.size() || to >= rows.size()) return refusal("INSPECT.ROW_RANGE", "That row is not in the list.");
        const auto first = rows.begin();
        if (from.row < to) std::rotate(first + from.row, first + from.row + 1, first + to + 1);
        else std::rotate(first + to, first + from.row, first + from.row + 1);
        return Status{};
    });
}

EditContextHost::EditContextHost(EditorController& controller, std::span<const ActorId> targets, int component_index,
                                 bool locked)
    : storage_{controller, {targets.begin(), targets.end()}, component_index, locked, controller.counters().publishes} {
    state_ = &storage_;
}

EditContextHost::~EditContextHost() {
    if (g_pick.owner == &storage_) g_pick = {};
    if (dragging()) cancel();
}

bool EditContextHost::sync() {
    storage_.stale = false;
    const std::size_t now = storage_.controller.counters().publishes;
    if (now != storage_.revision) {
        storage_.revision = now;
        if (dragging()) cancel();
    }
    return primary_component(storage_) != nullptr;
}

const model::NestedTable* EditContextHost::table_view(std::string_view table, const RowRef* parent) {
    return table_at(storage_, table, parent);
}

ActorContextHost::ActorContextHost(EditorController& controller, std::span<const ActorId> targets, bool locked)
    : storage_{controller, {targets.begin(), targets.end()}, -1, locked, controller.counters().publishes} {
    state_ = &storage_;
}

bool ActorContextHost::sync() {
    storage_.stale = false;
    storage_.revision = storage_.controller.counters().publishes;
    return primary_actor(storage_) != nullptr;
}

OverlayHandleContextHost::OverlayHandleContextHost(EditorController& controller, std::span<const ActorId> selection)
    : storage_{controller, {selection.begin(), selection.end()}, -1, false, controller.counters().publishes} {
    state_ = &storage_;
}

ActorContextHost::~ActorContextHost() {
    if (g_pick.owner == &storage_) g_pick = {};
}

}  // namespace echo::ui::inspect
