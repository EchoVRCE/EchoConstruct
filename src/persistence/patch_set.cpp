#include <echo/persistence/patch_set.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/doc_index.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <tuple>

namespace echo::persist {
namespace {

u32 id_of(const model::OpaqueRawField& f) { return static_cast<u32>(f.id); }

std::vector<u8>* field_bytes(model::OpaqueBody& body, u32 id) {
    for (model::OpaqueRawField& f : body.fields)
        if (id_of(f) == id) return &f.bytes;
    return nullptr;
}

bool touches(const model::BodyPatch& p, u32 id) {
    return std::ranges::any_of(p.field_ops, [&](const model::FieldOp& op) { return id_of(op.field) == id; })
           || std::ranges::any_of(p.adjusts, [&](const model::StridedAdjust& a) { return a.field_id == id; })
           || std::ranges::any_of(p.field_splices, [&](const model::FieldSplice& s) { return s.field_id == id; })
           || std::ranges::any_of(p.sizes_before, [&](const auto& s) { return s.first == id; });
}

// s3.5 R2: edits from two producers merge only when they cannot see each other. Splice ranges are compared closed,
// so two edits that merely touch also count as an overlap; that only costs a counted fallback.
bool disjoint(const model::BodyPatch& a, const model::BodyPatch& b) {
    if (!a.field_ops.empty() && !b.field_ops.empty()) return false;
    const model::BodyPatch& with_ops = a.field_ops.empty() ? b : a;
    const model::BodyPatch& other = a.field_ops.empty() ? a : b;
    for (const model::FieldOp& op : with_ops.field_ops)
        if (touches(other, id_of(op.field))) return false;
    for (const model::StridedAdjust& adj : a.adjusts)
        if (touches(b, adj.field_id)) return false;
    for (const model::StridedAdjust& adj : b.adjusts)
        if (touches(a, adj.field_id)) return false;
    for (const auto& [id, size] : a.sizes_before) {
        const auto same = std::ranges::find_if(b.sizes_before, [&](const auto& s) { return s.first == id; });
        if (same != b.sizes_before.end() && same->second != size) return false;
    }
    std::vector<std::tuple<u32, u64, u64, int>> ranges;   // field, lo, hi (closed), owner
    for (const model::FieldSplice& s : a.field_splices) ranges.emplace_back(s.field_id, s.at, s.at + s.erased.size(), 0);
    for (const model::FieldSplice& s : b.field_splices) ranges.emplace_back(s.field_id, s.at, s.at + s.erased.size(), 1);
    std::ranges::sort(ranges);
    for (std::size_t i = 1; i < ranges.size(); ++i) {
        const auto& [field, lo, hi, owner] = ranges[i];
        const auto& [prev_field, prev_lo, prev_hi, prev_owner] = ranges[i - 1];
        if (field == prev_field && owner != prev_owner && lo <= prev_hi) return false;
    }
    return true;
}

void merge_into(model::BodyPatch& into, model::BodyPatch from) {
    if (into.field_ops.empty()) into.field_ops = std::move(from.field_ops);
    for (model::StridedAdjust& a : from.adjusts) into.adjusts.push_back(std::move(a));
    for (model::FieldSplice& s : from.field_splices) into.field_splices.push_back(std::move(s));
    for (const auto& size : from.sizes_before)
        if (std::ranges::none_of(into.sizes_before, [&](const auto& s) { return s.first == size.first; }))
            into.sizes_before.push_back(size);
    for (const model::RowNote& n : from.row_notes) into.row_notes.push_back(n);
    std::ranges::stable_sort(into.field_splices, [](const model::FieldSplice& x, const model::FieldSplice& y) {
        return x.field_id != y.field_id ? x.field_id < y.field_id : x.at > y.at;
    });
}

bool is_empty(const model::BodyPatch& p) {
    return p.field_ops.empty() && p.adjusts.empty() && p.field_splices.empty() && p.row_notes.empty();
}

// The SI instance rows' actors, for DocIndex's row set. Cold path: a build or a re-read after a legacy SI write.
std::vector<u64> si_rows(const model::Document& doc) {
    const model::Resource* si = codecs::table_state(doc, codecs::static_instance_emitter().type_name);
    const auto* body = si != nullptr ? std::get_if<model::OpaqueBody>(&si->body) : nullptr;
    if (body == nullptr) return {};
    const Result<std::vector<u8>> bytes = codecs::static_instance_model_from_body(*body);
    if (!bytes.has_value()) return {};
    const Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(bytes.value());
    if (!table.has_value()) return {};
    std::vector<u64> rows;
    rows.reserve(table.value().instances.size());
    for (const codecs::StaticInstance& row : table.value().instances) rows.push_back(row.actor);
    return rows;
}

}  // namespace

bool apply_native_forward(model::OpaqueBody& body, const model::BodyPatch& patch) {
    for (const model::FieldOp& op : patch.field_ops) {
        auto& fields = body.fields;
        switch (op.kind) {
        case model::FieldOp::Kind::Insert:
            if (op.index > fields.size() || field_bytes(body, id_of(op.field)) != nullptr) return false;
            fields.insert(fields.begin() + op.index, op.field);
            break;
        case model::FieldOp::Kind::Erase:
            if (op.index >= fields.size() || id_of(fields[op.index]) != id_of(op.field)) return false;
            fields.erase(fields.begin() + op.index);
            break;
        case model::FieldOp::Kind::Move: {
            if (op.index >= fields.size() || op.to >= fields.size() || id_of(fields[op.index]) != id_of(op.field)) return false;
            model::OpaqueRawField moved = std::move(fields[op.index]);
            fields.erase(fields.begin() + op.index);
            fields.insert(fields.begin() + op.to, std::move(moved));
            break;
        }
        }
    }
    for (const auto& [id, size] : patch.sizes_before) {
        const std::vector<u8>* bytes = field_bytes(body, id);
        if (bytes == nullptr || bytes->size() != size) return false;
    }
    for (const model::StridedAdjust& a : patch.adjusts) {
        std::vector<u8>* bytes = field_bytes(body, a.field_id);
        if (bytes == nullptr) return false;
        if (a.rows == 0) continue;
        if (a.base + static_cast<u64>(a.rows - 1) * a.stride + 4 > bytes->size()) return false;
        for (u32 r = 0; r < a.rows; ++r) {
            if (r / 64 >= a.marked.size() || ((a.marked[r / 64] >> (r % 64)) & 1u) == 0) continue;
            u8* at = bytes->data() + a.base + static_cast<u64>(r) * a.stride;
            u32 word;
            std::memcpy(&word, at, 4);
            word += static_cast<u32>(a.delta);
            std::memcpy(at, &word, 4);
        }
    }
    for (const model::FieldSplice& s : patch.field_splices) {
        std::vector<u8>* bytes = field_bytes(body, s.field_id);
        if (bytes == nullptr || s.at + s.erased.size() > bytes->size()) return false;
        if (!std::equal(s.erased.begin(), s.erased.end(), bytes->begin() + static_cast<std::ptrdiff_t>(s.at))) return false;
        const auto at = bytes->begin() + static_cast<std::ptrdiff_t>(s.at);
        bytes->insert(bytes->erase(at, at + static_cast<std::ptrdiff_t>(s.erased.size())), s.inserted.begin(), s.inserted.end());
    }
    return true;
}

PatchSet::PatchSet(const model::Document& doc) : doc_(doc) {}

PatchSet::Entry* PatchSet::find(model::ResourceKind kind, ResourceNameHash name) {
    for (Entry& e : entries_)
        if (e.kind == kind && e.name == name) return &e;
    return nullptr;
}

PatchSet::Entry& PatchSet::touch(model::ResourceKind kind, ResourceNameHash name) {
    if (Entry* e = find(kind, name)) return *e;
    Entry& e = entries_.emplace_back();
    e.kind = kind;
    e.name = name;
    for (const model::Resource& r : doc_.resources) {
        if (r.kind != kind || r.name != name) continue;
        e.original = std::get_if<model::OpaqueBody>(&r.body);
        break;
    }
    return e;
}

void PatchSet::fall_back(std::string reason) {
    ++perf::counters().fallbacks;
    if (!fallback_) fallback_ = std::move(reason);
}

bool PatchSet::is_legacy(model::ResourceKind kind, ResourceNameHash name) const {
    for (const Entry& e : entries_)
        if (e.kind == kind && e.name == name) return e.legacy;
    return false;
}

void PatchSet::add_native(model::BodyPatch edits, std::string_view producer) {
    if (is_empty(edits)) return;
    Entry& e = touch(edits.kind, edits.name);
    if (e.legacy) {
        if (!apply_native_forward(e.working, edits)) fall_back("compose_legacy_apply:" + std::string(producer));
        return;
    }
    if (!e.has_native) {
        e.native = std::move(edits);
        e.native.native = true;
        e.has_native = true;
        return;
    }
    if (disjoint(e.native, edits)) {
        merge_into(e.native, std::move(edits));
        return;
    }
    fall_back("compose_overlap:" + std::string(producer));
    if (e.original != nullptr) e.working = *e.original;
    if (!apply_native_forward(e.working, e.native) || !apply_native_forward(e.working, edits))
        fall_back("compose_overlap_apply:" + std::string(producer));
    e.native = {};
    e.has_native = false;
    e.legacy = true;
}

model::OpaqueBody& PatchSet::legacy_body(model::ResourceKind kind, ResourceNameHash name, std::string_view reason) {
    Entry& e = touch(kind, name);
    if (e.legacy) return e.working;
    fall_back("compose_legacy:" + std::string(reason));
    if (e.original != nullptr) {
        e.working = *e.original;
        for (const model::OpaqueRawField& f : e.original->fields) perf::counters().bytes_decoded += f.bytes.size();
    }
    if (e.has_native && !apply_native_forward(e.working, e.native)) fall_back("compose_legacy_apply:" + std::string(reason));
    e.native = {};
    e.has_native = false;
    e.legacy = true;
    return e.working;
}

void PatchSet::set_legacy_after(model::ResourceKind kind, ResourceNameHash name, model::OpaqueBody after) {
    legacy_body(kind, name, "set_legacy_after") = std::move(after);
}

std::vector<model::BodyPatch> PatchSet::finish() && {
    std::vector<model::BodyPatch> out;
    out.reserve(entries_.size());
    for (Entry& e : entries_) {
        if (e.legacy) {
            model::BodyPatch p;
            p.kind = e.kind;
            p.name = e.name;
            if (e.original != nullptr) p.before = *e.original;
            else p.creates = true;
            p.after = std::move(e.working);
            out.push_back(std::move(p));
        } else if (e.has_native) {
            e.native.kind = e.kind;
            e.native.name = e.name;
            out.push_back(std::move(e.native));
        }
    }
    return out;
}

void register_doc_index_schema_once() {
    static std::once_flag once;
    std::call_once(once, [] {
        model::DocIndexKeys k;
        k.slots          = {codecs::actor_extras_system(), codecs::actor_extras_instance_name(), codecs::slot_field()};
        k.si_system      = codecs::static_instance_system();
        k.si_asset       = codecs::record_field_id(k.si_system, "asset");
        k.movable_system = codecs::system_of_type("CInstanceModelCRWin10");
        k.movable_asset  = codecs::record_field_id(k.movable_system, "asset");
        k.copied_from    = codecs::copied_from_field();
        for (const codecs::CrEmitter& e : codecs::cr_emitters())
            for (const codecs::PooledIndex& p : codecs::pooled_indices(e))
                k.pooled.push_back({e.system, static_cast<u32>(p.pool), p.index, p.key, p.unset});
        model::register_doc_index_schema(std::move(k), &si_rows);
        const auto si_name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::static_instance_emitter().type_name)));
        model::CommandStack::set_rows_resource({model::ResourceKind::Opaque, si_name});
    });
}

}  // namespace echo::persist
