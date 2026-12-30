// Kit_closure.
#include <echo/persistence/kit_closure.hpp>

#include <echo/codecs/cr_ownership.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/game_level_shapes.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/document-model/gameplay_hosts.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/persistence/edit_ops.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace echo::persist {
namespace {

constexpr std::string_view kCrSuffix = "CRWin10";

std::string table_name(std::string_view type_name) {
    if (type_name.ends_with(kCrSuffix)) type_name.remove_suffix(kCrSuffix.size());
    return std::string(type_name);
}

// The tables that make an actor an objective (K-5): the closure stops at their owners.
bool is_objective_table(std::string_view table) {
    return table == "CR15NetCaptureVolume" || table == "CR15NetPayload" || table == "CR15TrackPoint"
           || table == "CR15NetTrackMover";
}

// A root that draws or carries a shape is Placed whatever its role (§10.3). The spectator camera's
// cameras[].boxes[] are COBBs (R_K_FRAMES: the arena camera host is Placed).
bool is_shape_table(std::string_view table) {
    return table == "CEvent" || table == "CR15NetSpectatorCamera" || table == "CModel" || table == "CInstanceModel"
           || table == "CStaticInstanceModel";
}

// K-3: the measured offsets of same-level nodeids in tables without a layout (KITS_K0 §K0a-1). Never a
// blind word scan.
struct MeasuredRef { std::string_view table; u32 offset; };
constexpr MeasuredRef kMeasuredRefs[] = {
    {"CR15NetGun", 0x50}, {"CR15NetGun", 0x68}, {"CR15NetAutoTarget", 0x50}, {"CR15ButtonInteract", 0xF8},
};
constexpr std::string_view kBalanceTable = "CR15NetBalanceSettings";

u64 read_u64(std::span<const u8> bytes, std::size_t at) {
    u64 v = 0;
    std::memcpy(&v, bytes.data() + at, sizeof v);
    return v;
}

std::optional<u64> held_u64(const model::FieldValue& value) {
    if (const auto* sym = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*sym);
    if (const auto* raw = std::get_if<u64>(&value.v)) return *raw;
    return std::nullopt;
}

Diagnostic blocking(const char* code, std::string message) {
    return Diagnostic{Severity::Blocking, code, std::move(message), {}, {}};
}

const codecs::CrEmitter* emitter_named(std::string_view type_name) {
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        if (e.type_name == type_name) return &e;
    }
    return nullptr;
}

bool has_layout_and_emitter(const codecs::CrEmitter* e) {
    return e != nullptr && e->layout != codecs::kNoSpec && codecs::spec_is_locked(e->layout);
}

// The row's own key fields: never a reference out of the row.
bool is_row_key(CsNameHash system, FieldId id) {
    return codecs::record_field_id(system, "name") == id || codecs::record_field_id(system, "actornodeid") == id;
}

// The registry name of a declared actor-reference field holding `target`, else a stable spelling of the id.
std::string reference_field_name(const model::Actor& actor, CsNameHash system, FieldId id, u64 target) {
    std::vector<model::GameplayReference> declared;
    model::gameplay_references(actor, declared);
    for (const model::GameplayReference& r : declared) {
        if (r.system == system && static_cast<u64>(r.to) == target) return std::string(r.field);
    }
    return "field_" + std::to_string(static_cast<u32>(id));
}

std::vector<codecs::ActorAlias> actor_aliases(const model::Document& doc) {
    const model::Resource* state = codecs::table_state(doc, codecs::actor_table_emitter().type_name);
    const auto* body = state != nullptr ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
    if (body == nullptr) return {};
    Result<codecs::ActorTable> table = codecs::actor_table_state_from_body(*body);
    return table.has_value() ? table.value().aliases : std::vector<codecs::ActorAlias>{};
}

class ClosureBuilder {
public:
    ClosureBuilder(const model::Document& doc, const kits::ClosureOptions& options)
        : doc_(doc), source_(source_level(doc, {})), script_(emitter_named("CScriptCRWin10")),
          balance_(emitter_named("CR15NetBalanceSettingsCRWin10")), capture_(emitter_named("CR15NetCaptureVolumeCRWin10")) {
        for (const model::Actor& a : doc.actors) {
            by_nodeid_.emplace(static_cast<u64>(a.nodeid), &a);
            by_id_.emplace(a.id, &a);
        }
        for (const model::Actor& a : doc.actors) {
            if (!a.parent) continue;
            if (auto p = by_id_.find(*a.parent); p != by_id_.end()) children_[static_cast<u64>(p->second->nodeid)].push_back(&a);
        }
        for (const auto& [asset, host] : options.scripts) script_filter_[host].insert(asset);
        for (const u64 n : options.parent_provided) parent_provided_.insert(n);
        for (const auto& [n, evidence] : options.declared_drops) declared_drops_.emplace(n, evidence);
        for (const kits::CarriedSourceRow& row : options.carried) carried_by_owner_[row.owner].push_back(&row);
        if (script_ != nullptr) {
            Result<model::NestedFieldRef> ref = model::NestedAccess::resolve(script_->system, "actordata", "actor_name");
            if (ref.has_value()) actordata_ = ref.value();
        }
        if (has_layout_and_emitter(balance_)) {
            Result<model::NestedFieldRef> ref = model::NestedAccess::resolve(balance_->system, "names", "name");
            if (ref.has_value()) balance_files_ = ref.value();
        }
        if (has_layout_and_emitter(capture_)) {
            Result<model::NestedFieldRef> ref = model::NestedAccess::resolve(capture_->system, "shapes", "shape.nodeid");
            if (ref.has_value()) capture_shapes_ = ref.value();
        }
    }

    Result<kits::Closure> run(std::span<const kits::ClosureRoot> roots) {
        for (const kits::ClosureRoot& root : roots) {
            if (by_nodeid_.find(root.nodeid) == by_nodeid_.end()) {
                return Result<kits::Closure>(std::vector<Diagnostic>{blocking("KIT.CLOSURE.ROOT_MISSING",
                    "kit root " + hex(root.nodeid) + " is not an actor of the source level")});
            }
            if (index_.contains(root.nodeid)) continue;
            // Step 7 holds for roots too: only a root that is itself the objective may own an objective table.
            if (!kits::is_objective_role(root.role) && owns_table(root.nodeid, is_objective_table)) {
                drop(root.nodeid, "objective-kit");
                continue;
            }
            kits::Why why;
            why.role = root.role;
            // The gun pool attaches on join, so it stays Fixed even though its pieces draw (§10.3).
            const bool shape = root.role != kits::Role::GunPool && draws_or_carries_shape(root.nodeid);
            const bool spatial = root.placed || shape || kits::default_pose(root.role) == kits::Pose::Placed;
            const kits::Pose pose = spatial ? kits::Pose::Placed : kits::Pose::Fixed;
            add(root.nodeid, why, pose);
            if (root.reparent) {
                reparented_.insert(root.nodeid);
                const model::Actor& a = *by_nodeid_.at(root.nodeid);
                if (a.parent) left_parents_.insert(static_cast<u64>(by_id_.at(*a.parent)->nodeid));
            }
            if (root.role == kits::Role::NetSettings || root.role == kits::Role::SpectatorCamera) keep_.insert(root.nodeid);
        }
        while (!queue_.empty()) {
            const u64 x = queue_.front();
            queue_.pop_front();
            walk(x);
        }
        if (!refusals_.empty()) return Result<kits::Closure>(std::move(refusals_));
        refs_in();
        finish();
        return Result<kits::Closure>(std::move(out_));
    }

private:
    static std::string hex(u64 v) {
        char buf[19];
        std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
        return buf;
    }

    bool owns_table(u64 nodeid, bool (*pred)(std::string_view)) const {
        const model::Actor& a = *by_nodeid_.at(nodeid);
        for (const model::ComponentInstance& c : a.components) {
            const codecs::CrEmitter* e = codecs::cr_emitter_for_system(c.system);
            if (e != nullptr && pred(table_name(e->type_name))) return true;
        }
        if (auto it = carried_by_owner_.find(nodeid); it != carried_by_owner_.end()) {
            for (const kits::CarriedSourceRow* row : it->second) {
                if (pred(row->table)) return true;
            }
        }
        return false;
    }

    bool draws_or_carries_shape(u64 nodeid) const {
        return !by_nodeid_.at(nodeid)->scene_rows.empty() || owns_table(nodeid, is_shape_table);
    }

    void add(u64 nodeid, kits::Why why, kits::Pose pose) {
        index_.emplace(nodeid, out_.members.size());
        kits::ClosureMember m;
        m.nodeid = nodeid;
        m.pose = pose;
        m.why = std::move(why);
        m.identity = model::gameplay_identity(*by_nodeid_.at(nodeid));
        out_.members.push_back(std::move(m));
        queue_.push_back(nodeid);
    }

    void drop(u64 nodeid, const std::string& evidence) {
        if (dropped_.insert(nodeid).second) out_.drops.emplace_back(nodeid, evidence);
    }

    // A reference from member `from` (or a structural edge) to `target`; follows it unless step 7 or 8 says otherwise.
    void follow(u64 from, u64 target, kits::Why why, bool by_name) {
        if (by_name) keep_.insert(target);
        if (index_.contains(target)) return;
        if (auto d = declared_drops_.find(target); d != declared_drops_.end()) { drop(target, d->second); return; }
        if (parent_provided_.contains(target)) return;
        // K-5: the parent a re-parented root leaves behind is not pulled through a sibling either.
        if (left_parents_.contains(target)) { drop(target, "reparent"); return; }
        if (!by_nodeid_.contains(target)) {
            out_.unclassified.push_back({from, why.kind == kits::WhyKind::TailRef ? why.table : why.field, target});
            return;
        }
        if (owns_table(target, is_objective_table)) { drop(target, "objective-kit"); return; }
        add(target, std::move(why), out_.members[index_.at(from)].pose);
    }

    bool carries_script(u64 host, u64 asset) const {
        const auto it = script_filter_.find(host);
        return it == script_filter_.end() || it->second.contains(asset);
    }

    u64 script_asset(const model::ComponentInstance& c) const {
        const std::optional<FieldId> asset = codecs::record_field_id(script_->system, "scriptasset");
        for (const auto& [id, value] : c.fields) {
            if (id == asset) return held_u64(value).value_or(0);
        }
        return 0;
    }

    // A capture volume names its zones by scene shape node; a zone travels with the actor that parents it.
    void follow_capture_shapes(u64 x, const model::ComponentInstance& c) {
        if (!node_parents_) {
            Result<std::unordered_map<u64, std::optional<u64>>> parents = codecs::stored_node_parents(doc_);
            node_parents_ = parents.has_value() ? std::move(parents.value()) : std::unordered_map<u64, std::optional<u64>>{};
        }
        for (const model::FieldValue* value : model::NestedAccess::read(c, *capture_shapes_)) {
            const std::optional<u64> shape = held_u64(*value);
            if (!shape) continue;
            // Stock zones may hang under helper nodes; the zone's owner is its nearest actor ancestor. A zone whose
            // chain reaches a graph root without one is a root-level shape, and the kit carries the shape itself.
            std::optional<u64> owner;
            bool reaches_root = false;
            std::string chain = hex(*shape);
            auto node = node_parents_->find(*shape);
            for (std::size_t depth = 0; node != node_parents_->end() && depth < node_parents_->size(); ++depth) {
                if (!node->second) { reaches_root = true; break; }
                chain += " <- " + hex(*node->second);
                if (by_nodeid_.contains(*node->second)) { owner = node->second; break; }
                node = node_parents_->find(*node->second);
            }
            if (!owner && reaches_root) {
                if (root_shape_set_.insert(*shape).second) out_.root_shapes.push_back(*shape);
                continue;
            }
            if (!owner) {
                refusals_.push_back(blocking("KIT.CLOSURE.SHAPE_UNOWNED", "capture volume " + hex(x) + " names shape " + chain +
                                                 ", which neither an actor nor a root of the source scene graph holds"));
                continue;
            }
            if (*owner == x) continue;
            kits::Why why;
            why.kind = kits::WhyKind::Ref;
            why.from = x;
            why.field = "shapes.shape.nodeid";
            follow(x, *owner, why, true);
        }
    }

    void walk(u64 x) {
        const model::Actor& actor = *by_nodeid_.at(x);
        for (const model::Actor* child : children_[x]) {
            kits::Why why;
            why.kind = kits::WhyKind::ChildOf;
            follow(x, static_cast<u64>(child->nodeid), why, false);
        }
        if (actor.parent && !reparented_.contains(x)) {
            kits::Why why;
            why.kind = kits::WhyKind::ParentOf;
            follow(x, static_cast<u64>(by_id_.at(*actor.parent)->nodeid), why, false);
        }
        for (const model::ComponentInstance& c : actor.components) {
            const codecs::CrEmitter* e = codecs::cr_emitter_for_system(c.system);
            if (e == nullptr) continue;   // the actor-table extras: parent links are walked above
            if (e == capture_ && capture_shapes_) follow_capture_shapes(x, c);
            std::vector<const model::FieldValue*> actordata;
            if (e == script_) {
                const u64 asset = script_asset(c);
                if (!carries_script(x, asset)) continue;
                out_.scripts.push_back(kits::Script{asset, x, false});
                if (actordata_) actordata = model::NestedAccess::read(c, *actordata_);
            }
            for (const auto& [id, value] : c.fields) {
                if (static_cast<u32>(id) < kFirstStoredField) continue;
                const std::optional<u64> target = held_u64(value);
                if (!target || *target == x) continue;
                if (is_row_key(c.system, id)) continue;
                if (classify_source_value(source_, c, id, value) != SourceRef::Actor) continue;
                const bool script_param = std::find(actordata.begin(), actordata.end(), &value) != actordata.end();
                kits::Why why;
                why.kind = kits::WhyKind::Ref;
                why.from = x;
                why.field = script_param ? "actordata.actor_name" : reference_field_name(actor, c.system, id, *target);
                follow(x, *target, why, script_param);
            }
        }
        if (auto it = carried_by_owner_.find(x); it != carried_by_owner_.end()) {
            for (const kits::CarriedSourceRow* row : it->second) {
                for (const auto& [offset, target] : row->refs) {
                    if (target == x) continue;
                    kits::Why why;
                    why.kind = kits::WhyKind::TailRef;
                    why.table = row->table;
                    why.offset = offset;
                    follow(x, target, why, true);
                }
            }
        }
    }

    // Step 8 for references INTO the kit: a carried-looking logic row on a non-member that names a member
    // must be a member, a declared drop or parent-provided; it is never followed automatically.
    void refs_in() {
        for (const model::Actor& a : doc_.actors) {
            const u64 host = static_cast<u64>(a.nodeid);
            if (index_.contains(host) || parent_provided_.contains(host) || dropped_.contains(host)) continue;
            for (const model::ComponentInstance& c : a.components) {
                const codecs::CrEmitter* e = codecs::cr_emitter_for_system(c.system);
                if (e == nullptr) continue;
                const std::vector<const model::FieldValue*> actordata =
                    e == script_ && actordata_ ? model::NestedAccess::read(c, *actordata_) : std::vector<const model::FieldValue*>{};
                for (const auto& [id, value] : c.fields) {
                    if (static_cast<u32>(id) < kFirstStoredField) continue;
                    const std::optional<u64> target = held_u64(value);
                    if (!target || *target == host || !index_.contains(*target)) continue;
                    if (is_row_key(c.system, id)) continue;
                    if (classify_source_value(source_, c, id, value) != SourceRef::Actor) continue;
                    if (auto d = declared_drops_.find(host); d != declared_drops_.end()) {
                        drop(host, d->second);
                        continue;
                    }
                    const bool script_param = std::find(actordata.begin(), actordata.end(), &value) != actordata.end();
                    out_.unclassified.push_back({host, script_param ? "actordata.actor_name" : reference_field_name(a, c.system, id, *target), *target});
                }
            }
        }
    }

    void finish() {
        for (const codecs::ActorAlias& alias : actor_aliases(doc_)) {
            const u64 target = static_cast<u64>(alias.target);
            if (!index_.contains(target)) continue;
            out_.aliases.emplace_back(static_cast<u64>(alias.alias), target);
            keep_.insert(target);
        }
        std::unordered_set<std::string> tables;
        for (kits::ClosureMember& m : out_.members) {
            const model::Actor& actor = *by_nodeid_.at(m.nodeid);
            std::optional<kits::BalanceOwner> balance;
            for (const model::ComponentInstance& c : actor.components) {
                const codecs::CrEmitter* e = codecs::cr_emitter_for_system(c.system);
                if (e == nullptr) continue;
                if (e == script_ && !carries_script(m.nodeid, script_asset(c))) continue;
                tables.insert(table_name(e->type_name));
                if (!has_layout_and_emitter(e)) {
                    out_.carried_rows.push_back({m.nodeid, table_name(e->type_name)});
                } else if (e == balance_) {
                    if (!balance) balance = kits::BalanceOwner{m.nodeid, kits::Naming::Keep, {}};
                    if (balance_files_) {
                        for (const model::FieldValue* file : model::NestedAccess::read(c, *balance_files_)) {
                            if (const std::optional<u64> v = held_u64(*file)) balance->files.push_back(*v);
                        }
                    }
                }
            }
            if (auto it = carried_by_owner_.find(m.nodeid); it != carried_by_owner_.end()) {
                std::unordered_set<std::string> carried_here;
                for (const kits::CarriedSourceRow* row : it->second) {
                    tables.insert(row->table);
                    if (carried_here.insert(row->table).second) out_.carried_rows.push_back({m.nodeid, row->table});
                    if (row->table == kBalanceTable) {
                        if (!balance) balance = kits::BalanceOwner{m.nodeid, kits::Naming::Keep, {}};
                        balance->files.insert(balance->files.end(), row->files.begin(), row->files.end());
                    }
                }
            }
            if (balance) {
                out_.balance_owners.push_back(std::move(*balance));
                keep_.insert(m.nodeid);
            }
            if (!actor.scene_rows.empty()) out_.scene_rows.push_back(m.nodeid);
        }
        for (kits::ClosureMember& m : out_.members) {
            m.naming = m.identity || keep_.contains(m.nodeid) ? kits::Naming::Keep : kits::Naming::Mint;
        }
        out_.table_count = static_cast<u32>(tables.size());
    }

    const model::Document&                                         doc_;
    SourceLevel                                                    source_;
    const codecs::CrEmitter*                                       script_;
    const codecs::CrEmitter*                                       balance_;
    std::optional<model::NestedFieldRef>                           balance_files_;
    const codecs::CrEmitter*                                       capture_;
    std::optional<model::NestedFieldRef>                           capture_shapes_;
    std::optional<std::unordered_map<u64, std::optional<u64>>>     node_parents_;
    std::unordered_set<u64>                                        root_shape_set_;
    std::vector<Diagnostic>                                        refusals_;
    std::optional<model::NestedFieldRef>                           actordata_;
    std::unordered_map<u64, const model::Actor*>                   by_nodeid_;
    std::unordered_map<ActorId, const model::Actor*>               by_id_;
    std::unordered_map<u64, std::vector<const model::Actor*>>      children_;
    std::unordered_map<u64, std::unordered_set<u64>>               script_filter_;
    std::unordered_set<u64>                                        parent_provided_;
    std::unordered_map<u64, std::string>                           declared_drops_;
    std::unordered_map<u64, std::vector<const kits::CarriedSourceRow*>> carried_by_owner_;
    std::unordered_map<u64, std::size_t>                           index_;
    std::unordered_set<u64>                                        reparented_;
    std::unordered_set<u64>                                        left_parents_;
    std::unordered_set<u64>                                        keep_;
    std::unordered_set<u64>                                        dropped_;
    std::deque<u64>                                                queue_;
    kits::Closure                                                  out_;
};

}  // namespace

namespace {

// One carried file's rows, or the sentence saying why they cannot be read.
std::variant<std::vector<kits::CarriedSourceRow>, std::string> carried_file_rows(const model::CarriedFile& file,
                                                                                const std::filesystem::path& corpus) {
    std::ifstream in(corpus / file.locator, std::ios::binary);
    const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::optional<std::vector<u64>> owners = codecs::carried_cr_owners(file.type_name, bytes);
    if (!owners) return "the carried file " + file.locator + " does not decode as " + file.type_name;
    const std::string table = table_name(file.type_name);
    std::vector<kits::CarriedSourceRow> rows;
    rows.reserve(owners->size());
    for (const u64 owner : *owners) rows.push_back({owner, table, {}, {}});
    const bool measured = std::any_of(std::begin(kMeasuredRefs), std::end(kMeasuredRefs),
                                      [&](const MeasuredRef& m) { return m.table == table; });
    if (!measured && table != kBalanceTable) return rows;
    // These tables are flat CTables: a 56-byte header (size +8, ialloc +40, count +48), rows of
    // size/ialloc bytes with the owner at +8, then any nested elements in row order.
    if (bytes.size() < 56) return rows;
    const u64 ialloc = read_u64(bytes, 40);
    const u64 stride = ialloc != 0 ? read_u64(bytes, 8) / ialloc : 0;
    const u64 count = read_u64(bytes, 48);
    if (count != owners->size() || stride < 16 || 56 + stride * count > bytes.size()) {
        return "the carried file " + file.locator + " has rows the K-3 reader cannot frame";
    }
    std::size_t nested = 56 + stride * count;
    for (u64 i = 0; i < count; ++i) {
        const std::size_t row = 56 + stride * i;
        kits::CarriedSourceRow& out = rows[i];
        for (const MeasuredRef& m : kMeasuredRefs) {
            if (m.table != table || m.offset + 8 > stride) continue;
            const u64 v = read_u64(bytes, row + m.offset);
            if (v != 0 && v != ~u64{0}) out.refs.emplace_back(m.offset, v);
        }
        if (table == kBalanceTable && stride >= 0x58) {
            const u64 files = read_u64(bytes, row + 0x50);   // nested CTable<u64> at +0x20, iused at +0x50
            if (nested + files * 8 > bytes.size()) return "the balance file list of " + file.locator + " runs past its end";
            for (u64 k = 0; k < files; ++k) out.files.push_back(read_u64(bytes, nested + 8 * k));
            nested += files * 8;
        }
    }
    return rows;
}

}  // namespace

CarriedSourceRead read_carried_source_rows(const model::CarriedSet& carried, const std::filesystem::path& corpus) {
    CarriedSourceRead out;
    for (const model::CarriedFile& file : carried.files) {
        if (!file.type_name.ends_with(kCrSuffix)) continue;
        auto rows = carried_file_rows(file, corpus);
        if (auto* why = std::get_if<std::string>(&rows)) {
            out.unread.push_back(blocking("KIT.CARRIED.DECODE", std::move(*why)));
            out.unread_types.push_back(file.type_name);
            continue;
        }
        auto& read = std::get<std::vector<kits::CarriedSourceRow>>(rows);
        out.rows.insert(out.rows.end(), std::make_move_iterator(read.begin()), std::make_move_iterator(read.end()));
    }
    return out;
}

Result<std::vector<kits::CarriedSourceRow>> carried_source_rows(const model::CarriedSet& carried,
                                                                const std::filesystem::path& corpus) {
    CarriedSourceRead read = read_carried_source_rows(carried, corpus);
    if (!read.unread.empty()) return Result<std::vector<kits::CarriedSourceRow>>(std::move(read.unread));
    return Result<std::vector<kits::CarriedSourceRow>>(std::move(read.rows));
}

Result<kits::Closure> kit_closure(const model::Document& source, std::span<const kits::ClosureRoot> roots,
                                  const kits::ClosureOptions& options) {
    return ClosureBuilder(source, options).run(roots);
}

std::vector<u64> script_actordata_targets(const model::Document& source, u64 host, u64 asset) {
    std::vector<u64> out;
    const codecs::CrEmitter* script = emitter_named("CScriptCRWin10");
    if (script == nullptr) return out;
    const Result<model::NestedFieldRef> actordata = model::NestedAccess::resolve(script->system, "actordata", "actor_name");
    const std::optional<FieldId> asset_field = codecs::record_field_id(script->system, "scriptasset");
    if (!actordata.has_value() || !asset_field) return out;
    std::unordered_set<u64> actors;
    for (const model::Actor& a : source.actors) actors.insert(static_cast<u64>(a.nodeid));
    for (const model::Actor& a : source.actors) {
        if (static_cast<u64>(a.nodeid) != host) continue;
        for (const model::ComponentInstance& c : a.components) {
            if (codecs::cr_emitter_for_system(c.system) != script) continue;
            const auto held_asset = std::find_if(c.fields.begin(), c.fields.end(), [&](const auto& f) { return f.first == *asset_field; });
            if (held_asset == c.fields.end() || held_u64(held_asset->second) != asset) continue;
            for (const model::FieldValue* value : model::NestedAccess::read(c, actordata.value())) {
                const std::optional<u64> target = held_u64(*value);
                if (target && *target != host && actors.contains(*target)
                    && std::find(out.begin(), out.end(), *target) == out.end()) {
                    out.push_back(*target);
                }
            }
        }
    }
    return out;
}

}  // namespace echo::persist
