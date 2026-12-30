#include <echo/persistence/map_changes.hpp>

#include <map>

#include "bytes.hpp"

namespace echo::persist {
namespace {

constexpr u32 kMaxChanges = 1'000'000;
constexpr u8  kCopies = 1;

template <class T>
Result<T> refuse(const char* code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{{Severity::Blocking, code, std::move(message), {}, {}}});
}

using FieldKey = std::pair<u64, u32>;   // component system, field

}  // namespace

std::vector<u8> write_change_list(const ChangeList& list, const FieldNames& names) {
    ByteWriter w;
    w.u64v(list.base_hash);
    w.u64v(list.result_hash);
    w.u32v(static_cast<u32>(list.loose_systems.size()));
    for (u64 system : list.loose_systems) w.u64v(system);

    std::map<FieldKey, std::string> fields;
    for (const MapChange& c : list.changes)
        if (c.area == ChangeArea::Field) fields.try_emplace({c.part, c.field}, names.name_of(c.part, c.field));
    w.u32v(static_cast<u32>(fields.size()));
    for (const auto& [key, name] : fields) {
        w.u64v(key.first);
        w.u32v(key.second);
        w.str(name);
    }

    w.u32v(static_cast<u32>(list.changes.size()));
    for (const MapChange& c : list.changes) {
        w.u8v(static_cast<u8>(c.area));
        w.u8v(static_cast<u8>(c.op));
        w.u8v(c.copies ? kCopies : 0);
        w.u64v(c.object);
        w.u64v(c.part);
        w.u64v(c.item);
        w.u32v(c.field);
        w.u32v(c.at);
        w.str(c.key);
        if (c.copies) {
            w.str(c.from_level);
            w.u64v(c.from_object);
            w.u64v(c.from_item);
            w.str(c.from_key);
        }
        w.u32v(static_cast<u32>(c.value.ops.size()));
        for (const model::DeltaOp& op : c.value.ops) {
            w.u64v(op.from);
            w.u64v(op.length);
        }
        w.blob(c.value.literals);
    }
    return w.take();
}

Result<ChangeList> read_change_list(std::span<const u8> bytes, const FieldNames& names) {
    const auto damaged = [] { return refuse<ChangeList>("CHANGES.DAMAGED", "The list of changes in this file is damaged, so the map can't be made from it."); };
    ByteReader r(bytes);
    ChangeList list;
    list.base_hash = r.u64v();
    list.result_hash = r.u64v();
    const u32 loose = r.u32v();
    if (!r.plausible(loose, sizeof(u64))) return damaged();
    for (u32 i = 0; i < loose; ++i) list.loose_systems.push_back(r.u64v());

    std::map<FieldKey, u32> field_here;
    const u32               fields = r.u32v();
    if (!r.plausible(fields, 16)) return damaged();
    for (u32 i = 0; i < fields; ++i) {
        const u64         system = r.u64v();
        const u32         field = r.u32v();
        const std::string name = r.str();
        const std::optional<u32> here = name.empty() ? std::optional(field) : names.field_of(system, name);
        if (!r.ok()) return damaged();
        if (!here) return refuse<ChangeList>("CHANGES.NEWER", "This map uses a setting this version of EchoConstruct doesn't know. Update EchoConstruct to open it.");
        field_here[{system, field}] = *here;
    }

    const u32 count = r.u32v();
    if (count > kMaxChanges) return refuse<ChangeList>("CHANGES.TOO_BIG", "This file lists more than a million changes, which is more than a map can have.");
    if (!r.plausible(count, 51)) return damaged();   // the least an entry takes
    list.changes.resize(count);
    for (MapChange& c : list.changes) {
        const u8 area = r.u8v(), op = r.u8v(), flags = r.u8v();
        if (area > static_cast<u8>(ChangeArea::Import) || op > static_cast<u8>(ChangeOp::Place) || flags > kCopies) return damaged();
        c.area = static_cast<ChangeArea>(area);
        c.op = static_cast<ChangeOp>(op);
        c.copies = flags == kCopies;
        c.object = r.u64v();
        c.part = r.u64v();
        c.item = r.u64v();
        c.field = r.u32v();
        c.at = r.u32v();
        c.key = r.str();
        if (c.copies) {
            c.from_level = r.str();
            c.from_object = r.u64v();
            c.from_item = r.u64v();
            c.from_key = r.str();
        }
        const u32 ops = r.u32v();
        if (!r.plausible(ops, 2 * sizeof(u64))) return damaged();
        c.value.ops.resize(ops);
        u64 literal = 0;
        for (model::DeltaOp& o : c.value.ops) {
            o.from = r.u64v();
            o.length = r.u64v();
            if (o.from != model::kDeltaLiteral) continue;
            if (o.length > bytes.size() - literal) return damaged();
            literal += o.length;
        }
        c.value.literals = r.blob();
        if (!r.ok() || literal != c.value.literals.size()) return damaged();
        if (c.area != ChangeArea::Field) continue;
        const auto here = field_here.find({c.part, c.field});
        if (here == field_here.end()) return damaged();
        c.field = here->second;
    }
    return r.exhausted() ? Result<ChangeList>(std::move(list)) : damaged();
}

}  // namespace echo::persist
