#include <echo/persistence/project.hpp>

#include <echo/persistence/feature_origins.hpp>
#include <echo/persistence/scene_rows.hpp>

#include "edit_journal.hpp"
#include "journal_entry.hpp"
#include "parked_rows.hpp"
#include "scene_node_codec.hpp"
#include "snapshot.hpp"

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/retired_fields.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/document-model/commands.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/journal_lights.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <ostream>
#include <streambuf>
#include <string_view>
#include <optional>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace echo::persist {
namespace {

// â”€â”€ The container â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
//
//   "EMK2PROJ"  u16 major  u16 minor  u32 section_count
//   [ u32 kind, u64 offset, u64 length ] * section_count
//   payloads
//
// The section table is what makes an older reader survive a newer file's extra sections, and what
// makes `read_raw` cheap: the shell can see a file's schema before deciding to open it.
constexpr std::array<char, 8> kMagic{'E', 'M', 'K', '2', 'P', 'R', 'O', 'J'};
constexpr u32 kSectionSnapshot = 1;
constexpr u32 kSectionJournal = 2;
constexpr u32 kSectionAssets = 3;
// The carried-file list (persist::encode_carried text), so a reopened project exports every file.
constexpr u32 kSectionCarried = 4;
// The level's authored script graphs, each as its name and its script::serialize text.
constexpr u32 kSectionScriptGraphs = 5;
// The level's derived lighting record (text the shell owns). Written only when there is one, so a
// project without it has the five-section layout older readers expect byte for byte.
constexpr u32 kSectionDerivedLighting = 6;
constexpr u8  kLevelScriptHostTag = 1;   // after the graphs: the level script host's nodeid
// The label of the edit the saved history starts after; written only when older history was dropped.
constexpr u32 kSectionHistoryCut = 7;
constexpr u32 kSectionMintedEvents = 8;
// PERF_TABLES §3.7: the base of every table a tag-5 entry edits, as saved. `load` hands it to bind_history as
// a last journal entry of this kind.
constexpr u32              kSectionJournalBase = 9;
constexpr std::string_view kJournalBaseEntry = "JournalBase";

Diagnostic blocking(const char* code, std::string message, std::string subject) {
    return {Severity::Blocking, code, std::move(message), std::move(subject), {}};
}

// â”€â”€ The command factory â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
//
// â˜…â˜… ONE CONSTRUCTION SITE PER COMMAND KIND. `make` builds the live command AND its payload from
//    the SAME arguments; `read` parses a payload and calls `make`. So the two representations
//    cannot drift: there is no path that produces one without the other, and a field added to a
//    command's arguments that is not added to `write` fails to compile rather than silently
//    dropping out of the journal.
// The registry row type lives in journal_entry.hpp, so FROMSCRATCH's command kinds register from their
// own files (FS_SEAMS1.md Â§6); this file lists the core kinds and appends theirs.
using journal::Entry;

void write_field_value(ByteWriter& w, const model::FieldValue& v);
bool read_field_value(ByteReader& r, model::FieldValue& out);

void write_field_value(ByteWriter& w, const model::FieldValue& v) {
    w.u8v(static_cast<u8>(v.kind));
    switch (v.kind) {
        case registry::ValueKind::U32: w.u32v(std::get<u32>(v.v)); break;
        case registry::ValueKind::I32: w.i32v(std::get<i32>(v.v)); break;
        case registry::ValueKind::F32: w.f32v(std::get<f32>(v.v)); break;
        case registry::ValueKind::U64: w.u64v(std::get<u64>(v.v)); break;
        case registry::ValueKind::Sym: w.u64v(static_cast<u64>(std::get<Symbol64>(v.v))); break;
        case registry::ValueKind::Vec3: {
            const Vec3 a = std::get<Vec3>(v.v);
            w.f32v(a.x);
            w.f32v(a.y);
            w.f32v(a.z);
            break;
        }
        case registry::ValueKind::Quat: {
            const Quat q = std::get<Quat>(v.v);
            w.f32v(q.x);
            w.f32v(q.y);
            w.f32v(q.z);
            w.f32v(q.w);
            break;
        }
        case registry::ValueKind::Bytes: w.blob(std::get<std::vector<u8>>(v.v)); break;
        case registry::ValueKind::Ref: w.u32v(static_cast<u32>(std::get<ResourceId>(v.v))); break;
    }
}

bool read_field_value(ByteReader& r, model::FieldValue& out) {
    const u8 kind = r.u8v();
    if (!r.ok() || kind > static_cast<u8>(registry::ValueKind::Ref)) return false;
    out.kind = static_cast<registry::ValueKind>(kind);
    switch (out.kind) {
        case registry::ValueKind::U32: out.v = r.u32v(); break;
        case registry::ValueKind::I32: out.v = r.i32v(); break;
        case registry::ValueKind::F32: out.v = r.f32v(); break;
        case registry::ValueKind::U64: out.v = r.u64v(); break;
        case registry::ValueKind::Sym: out.v = static_cast<Symbol64>(r.u64v()); break;
        case registry::ValueKind::Vec3: {
            Vec3 a;
            a.x = r.f32v();
            a.y = r.f32v();
            a.z = r.f32v();
            out.v = a;
            break;
        }
        case registry::ValueKind::Quat: {
            Quat q;
            q.x = r.f32v();
            q.y = r.f32v();
            q.z = r.f32v();
            q.w = r.f32v();
            out.v = q;
            break;
        }
        case registry::ValueKind::Bytes: out.v = r.blob(); break;
        case registry::ValueKind::Ref: out.v = static_cast<ResourceId>(r.u32v()); break;
    }
    return r.ok();
}

void write_trs(ByteWriter& w, const Trs& t) {
    w.f32v(t.rot.x);
    w.f32v(t.rot.y);
    w.f32v(t.rot.z);
    w.f32v(t.rot.w);
    w.f32v(t.pos.x);
    w.f32v(t.pos.y);
    w.f32v(t.pos.z);
    w.f32v(t.scale.x);
    w.f32v(t.scale.y);
    w.f32v(t.scale.z);
}

Trs read_trs(ByteReader& r) {
    Trs t;
    t.rot.x = r.f32v();
    t.rot.y = r.f32v();
    t.rot.z = r.f32v();
    t.rot.w = r.f32v();
    t.pos.x = r.f32v();
    t.pos.y = r.f32v();
    t.pos.z = r.f32v();
    t.scale.x = r.f32v();
    t.scale.y = r.f32v();
    t.scale.z = r.f32v();
    return t;
}

constexpr std::string_view kSetField = "SetField";
constexpr std::string_view kSetActorTransform = "SetActorTransform";

// â˜… RESOLVING AN ENTRY'S ACTOR AGAINST THE DOCUMENT IT IS BEING RE-HOSTED INTO. With no document
//   the stored id rides through unchanged, which is what makes `rebind(e).entry == e` exact. With
//   one, the NODEID decides â€” the stored id is an allocation artifact and the loader mints its own.
ActorId resolve_actor(ActorId stored, ActorNameHash nodeid, const model::Document* doc,
                      bool* unresolved) {
    if (doc == nullptr) return stored;
    const model::Actor* found = model::find_actor_by_nodeid(*doc, nodeid);
    if (found == nullptr) {
        if (unresolved != nullptr) *unresolved = true;
        return ActorId{0};
    }
    return found->id;
}

// â˜… THE PAYLOAD CARRIES THE FULL (actor, SYSTEM, name) KEY. `(actor, name)` is not a unique address
//   â€” SR-G2-UNIQUENAME2 â€” and a STORED form can express arguments a typed call site no longer can.
//   D-28 removed the ambiguity from the signature; it must not walk back in through the file.
// â˜…â˜… AND IT CARRIES THE NODEID BESIDE THE ActorId, because only one of the two survives a reload.
AuthoredCommand make_set_field(ActorId actor, ActorNameHash nodeid, CsNameHash system,
                               Symbol64 instance, FieldId field, model::FieldValue next,
                               model::FieldValue previous, std::string label) {
    ByteWriter w;
    w.u32v(static_cast<u32>(actor));
    w.u64v(static_cast<u64>(nodeid));
    w.u64v(static_cast<u64>(system));
    w.u64v(static_cast<u64>(instance));
    w.u32v(static_cast<u32>(field));
    write_field_value(w, next);
    write_field_value(w, previous);
    w.str(label);

    AuthoredCommand out;
    out.entry.kind = std::string(kSetField);
    out.entry.payload = w.take();
    out.command = std::make_unique<model::SetFieldCommand>(actor, system, instance, field,
                                                           std::move(next), std::move(previous),
                                                           std::move(label));
    return out;
}

AuthoredCommand read_set_field(ByteReader& r, const model::Document* doc, bool* unresolved) {
    const auto stored = static_cast<ActorId>(r.u32v());
    const auto nodeid = static_cast<ActorNameHash>(r.u64v());
    const auto system = static_cast<CsNameHash>(r.u64v());
    const auto instance = static_cast<Symbol64>(r.u64v());
    const auto field = static_cast<FieldId>(r.u32v());
    model::FieldValue next;
    model::FieldValue previous;
    if (!read_field_value(r, next) || !read_field_value(r, previous)) return {};
    std::string label = r.str();
    if (!r.ok()) return {};
    const ActorId actor = resolve_actor(stored, nodeid, doc, unresolved);
    if (static_cast<u32>(actor) == 0 && doc != nullptr) return {};
    return make_set_field(actor, nodeid, system, instance, field, std::move(next),
                          std::move(previous), std::move(label));
}

AuthoredCommand make_set_transform(ActorId actor, ActorNameHash nodeid, const Trs& next,
                                   const Trs& previous) {
    ByteWriter w;
    w.u32v(static_cast<u32>(actor));
    w.u64v(static_cast<u64>(nodeid));
    write_trs(w, next);
    write_trs(w, previous);

    AuthoredCommand out;
    out.entry.kind = std::string(kSetActorTransform);
    out.entry.payload = w.take();
    out.command = std::make_unique<model::SetActorTransformCommand>(actor, next, previous);
    return out;
}

AuthoredCommand read_set_transform(ByteReader& r, const model::Document* doc, bool* unresolved) {
    const auto stored = static_cast<ActorId>(r.u32v());
    const auto nodeid = static_cast<ActorNameHash>(r.u64v());
    const Trs  next = read_trs(r);
    const Trs  previous = read_trs(r);
    if (!r.ok()) return {};
    const ActorId actor = resolve_actor(stored, nodeid, doc, unresolved);
    if (static_cast<u32>(actor) == 0 && doc != nullptr) return {};
    return make_set_transform(actor, nodeid, next, previous);
}

constexpr std::string_view kSetResourceBody = "SetResourceBody";

// The one body shape this journal can write. It is tagged rather than inferred from the resource's
// kind, because a journal entry stands alone: the snapshot reader can dispatch on the kind it just
// read off disk, and a command payload has no such neighbour.
constexpr u8 kBodyPostProcess = 1;

// â˜… THE LAYOUT SPEC GOES IN BY NAME, NEVER AS ITS SpecId â€” defect D-33, the same rule the snapshot
//   writer states at length. A SpecId is the roster row's ORDINAL, and inserting or regenerating a
//   type renumbers it, so a stored id resolves to whatever type later occupies that row. The look
//   carries `kNoSpec` today, whose display name is empty, and an empty name reads back as kNoSpec.
bool write_fragment(ByteWriter& w, const model::ModelFragment& body) {
    const auto* look = std::get_if<model::PostProcessBody>(&body);
    if (look == nullptr) return false;
    const std::string_view spec = codecs::spec_display_name(look->layout);
    if (spec.empty() && look->layout != codecs::kNoSpec) return false;
    w.u8v(kBodyPostProcess);
    w.str(spec);
    w.blob(look->raw);
    return true;
}

// A structural edit also journals the actor table's state body (its alias rows), which is opaque.
constexpr u8 kBodyOpaque = 2;

bool write_spec(ByteWriter& w, SpecId layout) {
    const std::string_view spec = codecs::spec_display_name(layout);
    if (spec.empty() && layout != codecs::kNoSpec) return false;
    w.str(spec);
    return true;
}

bool read_spec(ByteReader& r, SpecId& out) {
    const std::string spec = r.str();
    if (!r.ok()) return false;
    if (spec.empty()) {
        out = codecs::kNoSpec;
        return true;
    }
    const std::optional<SpecId> id = codecs::spec_id_of_name(spec);
    if (!id.has_value()) return false;
    out = *id;
    return true;
}

bool write_any_fragment(ByteWriter& w, const model::ModelFragment& body) {
    const auto* opaque = std::get_if<model::OpaqueBody>(&body);
    if (opaque == nullptr) return write_fragment(w, body);
    w.u8v(kBodyOpaque);
    if (!write_spec(w, opaque->layout)) return false;
    w.u32v(static_cast<u32>(opaque->fields.size()));
    for (const model::OpaqueRawField& f : opaque->fields) {
        w.u32v(static_cast<u32>(f.id));
        w.u8v(static_cast<u8>(f.kind));
        w.blob(f.bytes);
    }
    return true;
}

bool read_opaque(ByteReader& r, model::ModelFragment& out) {
    model::OpaqueBody body;
    if (!read_spec(r, body.layout)) return false;
    const u32 count = r.u32v();
    if (!r.plausible(count, 4 + 1 + 4)) return false;
    body.fields.resize(count);
    for (model::OpaqueRawField& f : body.fields) {
        f.id = static_cast<FieldId>(r.u32v());
        const u8 kind = r.u8v();
        if (kind > static_cast<u8>(registry::ValueKind::Ref)) return false;
        f.kind = static_cast<registry::ValueKind>(kind);
        f.bytes = r.blob();
    }
    if (!r.ok()) return false;
    out = std::move(body);
    return true;
}

bool read_tagged_fragment(ByteReader& r, u8 tag, model::ModelFragment& out) {
    if (tag == kBodyOpaque) return read_opaque(r, out);
    if (tag != kBodyPostProcess) return false;
    model::PostProcessBody look;
    const std::string spec = r.str();
    if (!r.ok()) return false;
    if (spec.empty()) {
        look.layout = codecs::kNoSpec;
    } else {
        const std::optional<SpecId> id = codecs::spec_id_of_name(spec);
        if (!id.has_value()) return false;
        look.layout = *id;
    }
    look.raw = r.blob();
    if (!r.ok()) return false;
    out = std::move(look);
    return true;
}

bool read_fragment(ByteReader& r, model::ModelFragment& out) {
    const u8 tag = r.u8v();
    return r.ok() && read_tagged_fragment(r, tag, out);
}

// The second body of an edit is usually the first with one field rewritten (a material pick
// changes one table of the static-instance body), so it is written as the fields that differ.
constexpr u8 kBodyOpaqueChanges = 3;

bool write_fragment_against(ByteWriter& w, const model::ModelFragment& body, const model::ModelFragment& base) {
    const auto* opaque = std::get_if<model::OpaqueBody>(&body);
    const auto* from = std::get_if<model::OpaqueBody>(&base);
    const bool same_shape = opaque != nullptr && from != nullptr && opaque->layout == from->layout
                            && std::ranges::equal(opaque->fields, from->fields, [](const auto& a, const auto& b) {
                                   return a.id == b.id && a.kind == b.kind;
                               });
    if (!same_shape) return write_any_fragment(w, body);
    w.u8v(kBodyOpaqueChanges);
    u32 changed = 0;
    for (std::size_t i = 0; i < opaque->fields.size(); ++i) changed += opaque->fields[i].bytes != from->fields[i].bytes;
    w.u32v(changed);
    for (std::size_t i = 0; i < opaque->fields.size(); ++i) {
        if (opaque->fields[i].bytes == from->fields[i].bytes) continue;
        w.u32v(static_cast<u32>(i));
        w.blob(opaque->fields[i].bytes);
    }
    return true;
}

bool read_fragment_against(ByteReader& r, model::ModelFragment& out, const model::ModelFragment& base) {
    const u8 tag = r.u8v();
    if (!r.ok()) return false;
    if (tag != kBodyOpaqueChanges) return read_tagged_fragment(r, tag, out);
    const auto* from = std::get_if<model::OpaqueBody>(&base);
    if (from == nullptr) return false;
    model::OpaqueBody body = *from;
    const u32 changed = r.u32v();
    if (!r.plausible(changed, 4 + 4) || changed > body.fields.size()) return false;
    for (u32 n = 0; n < changed; ++n) {
        const u32 index = r.u32v();
        if (!r.ok() || index >= body.fields.size()) return false;
        body.fields[index].bytes = r.blob();
    }
    if (!r.ok()) return false;
    out = std::move(body);
    return true;
}

// An actor-set body patch as its field deltas (model::compact_body_patches), in place of its two
// bodies. Journals written before it hold both bodies, and reading one compacts it.
constexpr u8 kBodyOpaqueSplices = 4;

void write_delta(ByteWriter& w, const model::ByteDelta& delta) {
    w.u32v(static_cast<u32>(delta.ops.size()));
    for (const model::DeltaOp& op : delta.ops) {
        w.u64v(op.from);
        w.u64v(op.length);
    }
    w.blob(delta.literals);
}

bool read_delta(ByteReader& r, model::ByteDelta& delta) {
    const u32 count = r.u32v();
    if (!r.plausible(count, 8 + 8)) return false;
    delta.ops.resize(count);
    for (model::DeltaOp& op : delta.ops) {
        op.from = r.u64v();
        op.length = r.u64v();
    }
    delta.literals = r.blob();
    return r.ok();
}

void write_splices(ByteWriter& w, const std::vector<model::FieldDelta>& fields) {
    w.u8v(kBodyOpaqueSplices);
    w.u32v(static_cast<u32>(fields.size()));
    for (const model::FieldDelta& f : fields) {
        w.u32v(f.field);
        w.u64v(static_cast<u64>(f.before_size));
        w.u64v(static_cast<u64>(f.after_size));
        w.u64v(f.before_hash);
        w.u64v(f.after_hash);
        write_delta(w, f.forward);
        write_delta(w, f.backward);
    }
}

// Shape only: whether the deltas fit the body they name is checked against the live body on apply.
bool read_splices(ByteReader& r, std::vector<model::FieldDelta>& out) {
    const u32 count = r.u32v();
    if (!r.plausible(count, 4 + 8 + 8 + 8 + 8 + 2 * (4 + 8))) return false;
    out.resize(count);
    for (model::FieldDelta& f : out) {
        f.field = r.u32v();
        f.before_size = static_cast<std::size_t>(r.u64v());
        f.after_size = static_cast<std::size_t>(r.u64v());
        f.before_hash = r.u64v();
        f.after_hash = r.u64v();
        if (!read_delta(r, f.forward) || !read_delta(r, f.backward)) return false;
    }
    return r.ok();
}

// Returns a null command when either body is one this journal cannot write down. `author_â€¦` turns
// that into a NAMED Blocking refusal; nothing here may return a command whose payload lost a body.
// A ResourceId is the same kind of allocation artifact an ActorId is, and the resource NAME is the
// authored identity that survives â€” the key the package index itself is built on.
ResourceId resolve_resource(ResourceId stored, ResourceNameHash name, const model::Document* doc,
                            bool* unresolved) {
    if (doc == nullptr) return stored;
    for (const model::Resource& r : doc->resources) {
        if (r.name == name) return r.id;
    }
    if (unresolved != nullptr) *unresolved = true;
    return ResourceId{0};
}

AuthoredCommand make_set_resource_body(ResourceId resource, ResourceNameHash name,
                                       model::ModelFragment next, model::ModelFragment previous,
                                       std::string label) {
    ByteWriter w;
    w.u32v(static_cast<u32>(resource));
    w.u64v(static_cast<u64>(name));
    if (!write_any_fragment(w, next) || !write_fragment_against(w, previous, next)) return {};
    w.str(label);

    AuthoredCommand out;
    out.entry.kind = std::string(kSetResourceBody);
    out.entry.payload = w.take();
    out.command = std::make_unique<model::SetResourceBodyCommand>(
        resource, std::move(next), std::move(previous), std::move(label));
    return out;
}

AuthoredCommand read_set_resource_body(ByteReader& r, const model::Document* doc,
                                       bool* unresolved) {
    const auto           stored = static_cast<ResourceId>(r.u32v());
    const auto           name = static_cast<ResourceNameHash>(r.u64v());
    model::ModelFragment next;
    model::ModelFragment previous;
    if (!read_fragment(r, next) || !read_fragment_against(r, previous, next)) return {};
    std::string label = r.str();
    if (!r.ok()) return {};
    const ResourceId resource = resolve_resource(stored, name, doc, unresolved);
    if (static_cast<u32>(resource) == 0 && doc != nullptr) return {};
    return make_set_resource_body(resource, name, std::move(next), std::move(previous),
                                  std::move(label));
}

model::FieldValue u32_value(u32 v) {
    model::FieldValue value;
    value.kind = registry::ValueKind::U32;
    value.v = v;
    return value;
}

// â”€â”€ Structural edits: ActorSet (add / delete / duplicate), Reparent, Compound â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
constexpr std::string_view kActorSet = "ActorSet";
constexpr std::string_view kReparent = "Reparent";
constexpr std::string_view kCompound = "Compound";

Result<AuthoredCommand> rebind_resolved(const JournaledCommand& entry, const model::Document* doc);

void write_component(ByteWriter& w, const model::ComponentInstance& comp) {
    w.u64v(static_cast<u64>(comp.system));
    w.u64v(static_cast<u64>(comp.instance_name));
    w.u32v(static_cast<u32>(comp.fields.size()));
    for (const auto& [field, value] : comp.fields) {
        w.u32v(static_cast<u32>(field));
        write_field_value(w, value);
    }
}

bool read_component(ByteReader& r, model::ComponentInstance& comp) {
    comp.system = static_cast<CsNameHash>(r.u64v());
    comp.instance_name = static_cast<Symbol64>(r.u64v());
    const u32 count = r.u32v();
    if (!r.plausible(count, 4 + 1)) return false;
    comp.fields.resize(count);
    for (auto& [field, value] : comp.fields) {
        field = static_cast<FieldId>(r.u32v());
        if (!read_field_value(r, value)) return false;
    }
    // An undo can bring this component back into the document, so it upgrades like the snapshot's.
    codecs::upgrade_retired_fields(comp);
    return r.ok();
}

void write_image(ByteWriter& w, const model::ActorImage& image) {
    w.u32v(static_cast<u32>(image.id));
    w.u64v(static_cast<u64>(image.nodeid));
    w.str(image.name);
    w.boolv(image.parent.has_value());
    w.u64v(image.parent ? static_cast<u64>(*image.parent) : 0);
    write_trs(w, image.transform);
    w.boolv(image.visible);
    w.u32v(static_cast<u32>(image.components.size()));
    for (const model::ComponentInstance& comp : image.components) write_component(w, comp);
}

bool read_image(ByteReader& r, model::ActorImage& image) {
    image.id = static_cast<ActorId>(r.u32v());
    image.nodeid = static_cast<ActorNameHash>(r.u64v());
    image.name = r.str();
    const bool has_parent = r.boolv();
    const auto parent = static_cast<ActorNameHash>(r.u64v());
    if (has_parent) image.parent = parent;
    image.transform = read_trs(r);
    image.visible = r.boolv();
    const u32 count = r.u32v();
    if (!r.plausible(count, 8 + 8 + 4)) return false;
    image.components.resize(count);
    for (model::ComponentInstance& comp : image.components) {
        if (!read_component(r, comp)) return false;
    }
    return r.ok();
}

// A native body patch (PERF_TABLES §3.4) as its own edits: O(changed) bytes, plus rows/8 per adjust bitmap.
constexpr u8 kBodyOpaqueEdits = 5;

void write_native_edits(ByteWriter& w, const model::BodyPatch& p) {
    w.u8v(kBodyOpaqueEdits);
    w.u32v(static_cast<u32>(p.field_ops.size()));
    for (const model::FieldOp& op : p.field_ops) {
        w.u8v(static_cast<u8>(op.kind));
        w.u32v(op.index);
        w.u32v(op.to);
        w.u32v(static_cast<u32>(op.field.id));
        w.u8v(static_cast<u8>(op.field.kind));
        w.blob(op.field.bytes);
    }
    w.u32v(static_cast<u32>(p.sizes_before.size()));
    for (const auto& [id, size] : p.sizes_before) {
        w.u32v(id);
        w.u64v(size);
    }
    w.u32v(static_cast<u32>(p.adjusts.size()));
    for (const model::StridedAdjust& a : p.adjusts) {
        w.u32v(a.field_id);
        w.u64v(a.base);
        w.u32v(a.stride);
        w.u32v(a.rows);
        w.u32v(static_cast<u32>(a.marked.size()));
        for (const u64 word : a.marked) w.u64v(word);
        w.u64v(static_cast<u64>(a.delta));
    }
    w.u32v(static_cast<u32>(p.field_splices.size()));
    for (const model::FieldSplice& s : p.field_splices) {
        w.u32v(s.field_id);
        w.u64v(s.at);
        w.blob(s.erased);
        w.blob(s.inserted);
    }
    w.u32v(static_cast<u32>(p.row_notes.size()));
    for (const model::RowNote& n : p.row_notes) {
        w.u64v(n.nodeid);
        w.boolv(n.added);
    }
}

// Shape only, like read_splices: whether the edits fit the body is checked against the live body on apply.
bool read_native_edits(ByteReader& r, model::BodyPatch& p) {
    p.native = true;
    const u32 ops = r.u32v();
    if (!r.plausible(ops, 1 + 4 + 4 + 4 + 1 + 4)) return false;
    p.field_ops.resize(ops);
    for (model::FieldOp& op : p.field_ops) {
        const u8 kind = r.u8v();
        if (kind > static_cast<u8>(model::FieldOp::Kind::Move)) return false;
        op.kind = static_cast<model::FieldOp::Kind>(kind);
        op.index = r.u32v();
        op.to = r.u32v();
        op.field.id = static_cast<FieldId>(r.u32v());
        const u8 value_kind = r.u8v();
        if (value_kind > static_cast<u8>(registry::ValueKind::Ref)) return false;
        op.field.kind = static_cast<registry::ValueKind>(value_kind);
        op.field.bytes = r.blob();
    }
    const u32 sizes = r.u32v();
    if (!r.plausible(sizes, 4 + 8)) return false;
    p.sizes_before.resize(sizes);
    for (auto& [id, size] : p.sizes_before) {
        id = r.u32v();
        size = r.u64v();
    }
    const u32 adjusts = r.u32v();
    if (!r.plausible(adjusts, 4 + 8 + 4 + 4 + 4 + 8)) return false;
    p.adjusts.resize(adjusts);
    for (model::StridedAdjust& a : p.adjusts) {
        a.field_id = r.u32v();
        a.base = r.u64v();
        a.stride = r.u32v();
        a.rows = r.u32v();
        const u32 words = r.u32v();
        if (!r.plausible(words, 8) || words != (static_cast<u64>(a.rows) + 63) / 64) return false;
        a.marked.resize(words);
        for (u64& word : a.marked) word = r.u64v();
        a.delta = static_cast<i64>(r.u64v());
    }
    const u32 splices = r.u32v();
    if (!r.plausible(splices, 4 + 8 + 4 + 4)) return false;
    p.field_splices.resize(splices);
    for (model::FieldSplice& s : p.field_splices) {
        s.field_id = r.u32v();
        s.at = r.u64v();
        s.erased = r.blob();
        s.inserted = r.blob();
    }
    const u32 notes = r.u32v();
    if (!r.plausible(notes, 8 + 1)) return false;
    p.row_notes.resize(notes);
    for (model::RowNote& n : p.row_notes) {
        n.nodeid = r.u64v();
        n.added = r.boolv();
    }
    return r.ok();
}

// SE-R: after the label, an ActorSet payload whose images carry scene data (scene_rows, scene_node) holds
// this mark and each image's carriage. It is written only then, so every other payload, and every journal
// written before SE-R, is byte-identical to the old format.
constexpr u32 kSceneCarriageMark = 0x3152'4553u;   // "SER1"

bool carries_scene(const std::vector<model::ActorImage>& images) {
    return std::any_of(images.begin(), images.end(), [](const model::ActorImage& image) {
        return !image.scene_rows.empty() || image.scene_node.has_value();
    });
}

// Set on a body patch's kind word when the patch creates or removes its resource; no ResourceKind
// reaches them, and journals written before they existed never set them.
constexpr u32 kCreatesResource = 0x8000'0000u;
constexpr u32 kRemovesResource = 0x4000'0000u;

AuthoredCommand read_actor_set(ByteReader& r, const model::Document*, bool*) {
    const u8 direction = r.u8v();
    if (direction > static_cast<u8>(model::ActorSetCommand::Direction::Remove)) return {};
    model::SlotKeys keys;
    keys.actor_system = static_cast<CsNameHash>(r.u64v());
    keys.actor_instance = static_cast<Symbol64>(r.u64v());
    keys.slot_field = static_cast<FieldId>(r.u32v());

    const u32 image_count = r.u32v();
    if (!r.plausible(image_count, 4 + 8 + 4)) return {};
    std::vector<model::ActorImage> images(image_count);
    for (model::ActorImage& image : images) {
        if (!read_image(r, image)) return {};
    }
    const u32 field_count = r.u32v();
    if (!r.plausible(field_count, 8 + 8 + 8 + 4)) return {};
    std::vector<model::FieldPatch> fields(field_count);
    for (model::FieldPatch& p : fields) {
        p.actor = static_cast<ActorNameHash>(r.u64v());
        p.system = static_cast<CsNameHash>(r.u64v());
        p.instance = static_cast<Symbol64>(r.u64v());
        p.field = static_cast<FieldId>(r.u32v());
        if (!read_field_value(r, p.before) || !read_field_value(r, p.after)) return {};
    }
    const u32 body_count = r.u32v();
    if (!r.plausible(body_count, 4 + 8)) return {};
    std::vector<model::BodyPatch> bodies(body_count);
    for (model::BodyPatch& p : bodies) {
        const u32 kind = r.u32v();
        p.kind = static_cast<model::ResourceKind>(kind & ~(kCreatesResource | kRemovesResource));
        p.creates = (kind & kCreatesResource) != 0;
        p.removes = (kind & kRemovesResource) != 0;
        p.name = static_cast<ResourceNameHash>(r.u64v());
        const u8 tag = r.u8v();
        if (!r.ok()) return {};
        if (tag == kBodyOpaqueEdits) {
            if (!read_native_edits(r, p)) return {};
            continue;
        }
        if (tag == kBodyOpaqueSplices) {
            if (!read_splices(r, p.splices)) return {};
            p.spliced = true;
            continue;
        }
        if (!read_tagged_fragment(r, tag, p.before) || !read_fragment_against(r, p.after, p.before)) return {};
    }
    std::string label = r.str();
    if (r.ok() && !r.exhausted()) {
        if (r.u32v() != kSceneCarriageMark) return {};
        for (model::ActorImage& image : images) {
            if (!read_scene_rows(r, image.scene_rows) || !read_scene_node(r, image.scene_node)) return {};
        }
        u32 mark = r.ok() && !r.exhausted() ? r.u32v() : 0;
        if (mark == kShapeOrderMark) {
            for (model::ActorImage& image : images) {
                if (!read_shape_order(r, image.scene_node)) return {};
            }
            mark = r.ok() && !r.exhausted() ? r.u32v() : 0;
        }
        if (mark == kShapeClaimMark) {
            for (model::ActorImage& image : images) {
                if (!read_shape_claim(r, image.scene_node)) return {};
            }
            mark = r.ok() && !r.exhausted() ? r.u32v() : 0;
        }
        if (mark != 0) return {};
    }
    if (!r.ok()) return {};
    // Actors are named by nodeid and resolved when the command runs; an actor the document lacks
    // at that point is refused by the editor rather than guessed at here.
    return make_actor_set(static_cast<model::ActorSetCommand::Direction>(direction),
                          std::move(images), keys, std::move(fields), std::move(bodies),
                          std::move(label));
}

void write_optional_actor(ByteWriter& w, std::optional<ActorId> id,
                          std::optional<ActorNameHash> nodeid) {
    w.boolv(id.has_value());
    w.u32v(id ? static_cast<u32>(*id) : 0);
    w.u64v(nodeid ? static_cast<u64>(*nodeid) : 0);
}

bool read_optional_actor(ByteReader& r, const model::Document* doc, bool* unresolved,
                         std::optional<ActorId>& id, std::optional<ActorNameHash>& nodeid) {
    const bool present = r.boolv();
    const auto stored = static_cast<ActorId>(r.u32v());
    const auto hash = static_cast<ActorNameHash>(r.u64v());
    if (!r.ok()) return false;
    if (!present) return true;
    nodeid = hash;
    id = resolve_actor(stored, hash, doc, unresolved);
    return true;
}

AuthoredCommand read_reparent(ByteReader& r, const model::Document* doc, bool* unresolved) {
    const u32 count = r.u32v();
    if (!r.plausible(count, 4 + 8 + 2 * (1 + 4 + 8))) return {};
    std::vector<ParentRow> rows(count);
    for (ParentRow& row : rows) {
        const auto stored = static_cast<ActorId>(r.u32v());
        row.nodeid = static_cast<ActorNameHash>(r.u64v());
        row.actor = resolve_actor(stored, row.nodeid, doc, unresolved);
        if (!read_optional_actor(r, doc, unresolved, row.before, row.before_nodeid)
            || !read_optional_actor(r, doc, unresolved, row.after, row.after_nodeid)) {
            return {};
        }
    }
    if (!r.ok()) return {};
    return make_reparent(std::move(rows));
}

AuthoredCommand read_compound(ByteReader& r, const model::Document* doc, bool* unresolved) {
    std::string label = r.str();
    const u32   count = r.u32v();
    if (!r.plausible(count, 4 + 4)) return {};
    std::vector<AuthoredCommand> parts;
    parts.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        JournaledCommand entry;
        entry.kind = r.str();
        entry.payload = r.blob();
        if (!r.ok()) return {};
        Result<AuthoredCommand> part = rebind_resolved(entry, doc);
        if (!part.has_value()) {
            for (const Diagnostic& d : part.diagnostics()) {
                if (d.code == "PRJ.JOURNAL.UNRESOLVED_TARGET") *unresolved = true;
            }
            return {};
        }
        parts.push_back(std::move(part.value()));
    }
    return make_compound(std::move(parts), std::move(label));
}

model::ActorImage sample_image(u64 nodeid, u32 slot) {
    model::ActorImage image;
    image.id = ActorId{11};
    image.nodeid = static_cast<ActorNameHash>(nodeid);
    image.name = "sample_actor";
    image.parent = static_cast<ActorNameHash>(0x0102030405060708ull);
    image.transform.pos = Vec3{1.f, 2.f, 3.f};
    model::ComponentInstance comp;
    comp.system = static_cast<CsNameHash>(0x1122334455667788ull);
    comp.instance_name = static_cast<Symbol64>(0x99AABBCCDDEEFF00ull);
    comp.fields.emplace_back(codecs::slot_field(), u32_value(slot));
    image.components.push_back(std::move(comp));
    return image;
}

}  // namespace

AuthoredCommand make_actor_set(model::ActorSetCommand::Direction direction,
                               std::vector<model::ActorImage> images, model::SlotKeys keys,
                               std::vector<model::FieldPatch> fields,
                               std::vector<model::BodyPatch> bodies, std::string label) {
    ByteWriter w;
    w.u8v(static_cast<u8>(direction));
    w.u64v(static_cast<u64>(keys.actor_system));
    w.u64v(static_cast<u64>(keys.actor_instance));
    w.u32v(static_cast<u32>(keys.slot_field));
    w.u32v(static_cast<u32>(images.size()));
    for (const model::ActorImage& image : images) write_image(w, image);
    w.u32v(static_cast<u32>(fields.size()));
    for (const model::FieldPatch& p : fields) {
        w.u64v(static_cast<u64>(p.actor));
        w.u64v(static_cast<u64>(p.system));
        w.u64v(static_cast<u64>(p.instance));
        w.u32v(static_cast<u32>(p.field));
        write_field_value(w, p.before);
        write_field_value(w, p.after);
    }
    model::compact_body_patches(bodies);
    // A placed prop's collision body is megabytes: growing the buffer step by step copied it again and again.
    std::size_t opaque_bytes = 0;
    for (const model::BodyPatch& p : bodies) {
        if (p.native || p.spliced) continue;
        for (const model::ModelFragment* side : {&p.before, &p.after}) {
            const auto* opaque = std::get_if<model::OpaqueBody>(side);
            for (std::size_t i = 0; opaque != nullptr && i < opaque->fields.size(); ++i) opaque_bytes += opaque->fields[i].bytes.size();
        }
    }
    w.reserve(w.size() + opaque_bytes + 4096);
    w.u32v(static_cast<u32>(bodies.size()));
    for (const model::BodyPatch& p : bodies) {
        w.u32v(static_cast<u32>(p.kind) | (p.creates ? kCreatesResource : 0) | (p.removes ? kRemovesResource : 0));
        w.u64v(static_cast<u64>(p.name));
        if (p.native) {
            write_native_edits(w, p);
            continue;
        }
        if (p.spliced) {
            write_splices(w, p.splices);
            continue;
        }
        if (!write_any_fragment(w, p.before) || !write_fragment_against(w, p.after, p.before)) return {};
    }
    w.str(label);
    if (carries_scene(images)) {
        w.u32v(kSceneCarriageMark);
        for (const model::ActorImage& image : images) {
            write_scene_rows(w, image.scene_rows);
            write_scene_node(w, image.scene_node);
        }
        if (std::any_of(images.begin(), images.end(), [](const model::ActorImage& image) { return has_shape_order(image.scene_node); })) {
            w.u32v(kShapeOrderMark);
            for (const model::ActorImage& image : images) write_shape_order(w, image.scene_node);
        }
        if (std::any_of(images.begin(), images.end(), [](const model::ActorImage& image) { return has_shape_claim(image.scene_node); })) {
            w.u32v(kShapeClaimMark);
            for (const model::ActorImage& image : images) write_shape_claim(w, image.scene_node);
        }
    }

    AuthoredCommand out;
    out.entry.kind = std::string(kActorSet);
    out.entry.payload = w.take();
    out.command = std::make_unique<model::ActorSetCommand>(direction, std::move(images), keys,
                                                           std::move(fields), std::move(bodies),
                                                           std::move(label));
    return out;
}

namespace {
std::optional<u32> image_slot(const model::ActorImage& image, const model::SlotKeys& keys) {
    for (const model::ComponentInstance& comp : image.components) {
        if (comp.system != keys.actor_system || comp.instance_name != keys.actor_instance) continue;
        for (const auto& [field, value] : comp.fields) {
            if (field != keys.slot_field) continue;
            if (const u32* slot = std::get_if<u32>(&value.v)) return *slot;
            return std::nullopt;
        }
    }
    return std::nullopt;
}

// The editor nests a few compounds at most. A file that nests more would run the stack out.
constexpr u32 kMaxCompoundDepth = 16;

bool collect_actor_sets(const JournaledCommand& entry, std::vector<ActorSetEvent>& out, u32 depth = 0) {
    if (depth > kMaxCompoundDepth) return false;
    ByteReader r(entry.payload);
    if (entry.kind == kCompound) {
        r.str();
        const u32 count = r.u32v();
        if (!r.plausible(count, 4 + 4)) return false;
        for (u32 i = 0; i < count; ++i) {
            JournaledCommand part;
            part.kind = r.str();
            part.payload = r.blob();
            if (!r.ok() || !collect_actor_sets(part, out, depth + 1)) return false;
        }
        return true;
    }
    if (entry.kind != kActorSet) return true;
    const u8 direction = r.u8v();
    if (direction > static_cast<u8>(model::ActorSetCommand::Direction::Remove)) return false;
    model::SlotKeys keys;
    keys.actor_system = static_cast<CsNameHash>(r.u64v());
    keys.actor_instance = static_cast<Symbol64>(r.u64v());
    keys.slot_field = static_cast<FieldId>(r.u32v());
    const u32 image_count = r.u32v();
    if (!r.plausible(image_count, 4 + 8 + 4)) return false;
    ActorSetEvent event;
    event.insert = direction == static_cast<u8>(model::ActorSetCommand::Direction::Insert);
    for (u32 i = 0; i < image_count; ++i) {
        model::ActorImage image;
        if (!read_image(r, image)) return false;
        event.actors.emplace_back(static_cast<u64>(image.nodeid), image_slot(image, keys));
    }
    out.push_back(std::move(event));
    return true;
}

// The resources an entry's body patches write, with the fields each native patch touches. Section 9 and the
// token chain key on these. A payload that does not parse stops here and fails its rebind later.
struct BodyTouch {
    model::ResourceKind kind{};
    ResourceNameHash    name{};
    bool                native{};
    std::vector<u32>    fields;   // native only: field-op, adjust and splice field ids, sorted and unique
};

std::vector<u32> touched_fields(const model::BodyPatch& p) {
    std::vector<u32> ids;
    for (const model::FieldOp& op : p.field_ops) ids.push_back(static_cast<u32>(op.field.id));
    for (const model::StridedAdjust& a : p.adjusts) ids.push_back(a.field_id);
    for (const model::FieldSplice& s : p.field_splices) ids.push_back(s.field_id);
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

bool collect_body_touches(const JournaledCommand& entry, std::vector<BodyTouch>& out, u32 depth = 0) {
    if (depth > kMaxCompoundDepth) return false;
    ByteReader r(entry.payload);
    if (entry.kind == kCompound) {
        r.str();
        const u32 count = r.u32v();
        if (!r.plausible(count, 4 + 4)) return false;
        for (u32 i = 0; i < count; ++i) {
            JournaledCommand part;
            part.kind = r.str();
            part.payload = r.blob();
            if (!r.ok() || !collect_body_touches(part, out, depth + 1)) return false;
        }
        return true;
    }
    if (entry.kind != kActorSet) return true;
    r.u8v();
    r.u64v();
    r.u64v();
    r.u32v();
    const u32 image_count = r.u32v();
    if (!r.plausible(image_count, 4 + 8 + 4)) return false;
    for (u32 i = 0; i < image_count; ++i) {
        model::ActorImage image;
        if (!read_image(r, image)) return false;
    }
    const u32 field_count = r.u32v();
    if (!r.plausible(field_count, 8 + 8 + 8 + 4)) return false;
    for (u32 i = 0; i < field_count; ++i) {
        model::FieldPatch skipped;
        r.u64v();
        r.u64v();
        r.u64v();
        r.u32v();
        if (!read_field_value(r, skipped.before) || !read_field_value(r, skipped.after)) return false;
    }
    const u32 body_count = r.u32v();
    if (!r.plausible(body_count, 4 + 8)) return false;
    for (u32 i = 0; i < body_count; ++i) {
        model::BodyPatch p;
        BodyTouch        touch;
        touch.kind = static_cast<model::ResourceKind>(r.u32v() & ~(kCreatesResource | kRemovesResource));
        touch.name = static_cast<ResourceNameHash>(r.u64v());
        const u8 tag = r.u8v();
        if (!r.ok()) return false;
        if (tag == kBodyOpaqueEdits) {
            if (!read_native_edits(r, p)) return false;
            touch.native = true;
            touch.fields = touched_fields(p);
        } else if (tag == kBodyOpaqueSplices) {
            if (!read_splices(r, p.splices)) return false;
        } else if (!read_tagged_fragment(r, tag, p.before) || !read_fragment_against(r, p.after, p.before)) {
            return false;
        }
        out.push_back(std::move(touch));
    }
    return r.ok();
}

std::vector<std::vector<BodyTouch>> journal_touches(std::span<const JournaledCommand* const> journal) {
    std::vector<std::vector<BodyTouch>> out(journal.size());
    for (std::size_t i = 0; i < journal.size(); ++i) collect_body_touches(*journal[i], out[i]);
    return out;
}

bool holds_native(const std::vector<BodyTouch>& touches) {
    return std::ranges::any_of(touches, &BodyTouch::native);
}

struct BaseField {
    u32 id{};
    u64 size{};
    u64 hash{};
};
struct BaseResource {
    model::ResourceKind    kind{};
    ResourceNameHash       name{};
    u64                    list_hash{};
    std::vector<BaseField> fields;
};
constexpr u64 kAbsent = ~u64{0};

const model::OpaqueBody* opaque_of(const model::Document& doc, model::ResourceKind kind, ResourceNameHash name) {
    for (const model::Resource& r : doc.resources)
        if (r.kind == kind && r.name == name) return std::get_if<model::OpaqueBody>(&r.body);
    return nullptr;
}

u64 field_list_hash(const model::OpaqueBody* body) {
    if (body == nullptr) return kAbsent;
    std::vector<u8> ids;
    ids.reserve(body->fields.size() * 4);
    for (const model::OpaqueRawField& f : body->fields) {
        const u32 id = static_cast<u32>(f.id);
        for (u32 shift = 0; shift < 32; shift += 8) ids.push_back(static_cast<u8>(id >> shift));
    }
    return model::field_hash(ids);
}

BaseField base_field(const model::OpaqueBody* body, u32 id) {
    if (body != nullptr) {
        for (const model::OpaqueRawField& f : body->fields)
            if (static_cast<u32>(f.id) == id) return {id, f.bytes.size(), model::field_hash(f.bytes)};
    }
    return {id, kAbsent, 0};
}

// Every resource a native edit touches, as `doc` holds it now: its field-id list hash, and (size, hash) of
// each touched field. O(touched fields).
std::vector<BaseResource> journal_base(const model::Document& doc, const std::vector<std::vector<BodyTouch>>& touches) {
    std::vector<BaseResource> out;
    for (const std::vector<BodyTouch>& entry : touches) {
        for (const BodyTouch& t : entry) {
            if (!t.native) continue;
            auto base = std::ranges::find_if(out, [&](const BaseResource& b) { return b.kind == t.kind && b.name == t.name; });
            if (base == out.end()) {
                out.push_back({t.kind, t.name});
                base = out.end() - 1;
            }
            for (const u32 id : t.fields)
                if (std::ranges::none_of(base->fields, [&](const BaseField& f) { return f.id == id; })) base->fields.push_back({id});
        }
    }
    for (BaseResource& base : out) {
        const model::OpaqueBody* body = opaque_of(doc, base.kind, base.name);
        base.list_hash = field_list_hash(body);
        for (BaseField& f : base.fields) f = base_field(body, f.id);
    }
    return out;
}

std::vector<u8> encode_journal_base(const std::vector<BaseResource>& bases) {
    ByteWriter w;
    w.u32v(static_cast<u32>(bases.size()));
    for (const BaseResource& b : bases) {
        w.u32v(static_cast<u32>(b.kind));
        w.u64v(static_cast<u64>(b.name));
        w.u64v(b.list_hash);
        w.u32v(static_cast<u32>(b.fields.size()));
        for (const BaseField& f : b.fields) {
            w.u32v(f.id);
            w.u64v(f.size);
            w.u64v(f.hash);
        }
    }
    return w.take();
}

std::optional<std::vector<BaseResource>> decode_journal_base(const JournaledCommand& entry) {
    ByteReader r(entry.payload);
    const u32  count = r.u32v();
    if (!r.plausible(count, 4 + 8 + 8 + 4)) return std::nullopt;
    std::vector<BaseResource> out(count);
    for (BaseResource& b : out) {
        b.kind = static_cast<model::ResourceKind>(r.u32v());
        b.name = static_cast<ResourceNameHash>(r.u64v());
        b.list_hash = r.u64v();
        const u32 fields = r.u32v();
        if (!r.plausible(fields, 4 + 8 + 8)) return std::nullopt;
        b.fields.resize(fields);
        for (BaseField& f : b.fields) {
            f.id = r.u32v();
            f.size = r.u64v();
            f.hash = r.u64v();
        }
    }
    if (!r.ok()) return std::nullopt;
    return out;
}

std::vector<const JournaledCommand*> history_entries(std::span<const JournaledCommand> journal) {
    std::vector<const JournaledCommand*> out;
    out.reserve(journal.size());
    for (const JournaledCommand& entry : journal)
        if (entry.kind != kJournalBaseEntry) out.push_back(&entry);
    return out;
}

std::vector<u8> journal_base_bytes(const model::Document& doc, std::span<const JournaledCommand> journal) {
    const std::vector<std::vector<BodyTouch>> touches = journal_touches(history_entries(journal));
    if (std::ranges::none_of(touches, holds_native)) return {};
    return encode_journal_base(journal_base(doc, touches));
}
}  // namespace

std::optional<std::vector<ActorSetEvent>> actor_set_events(std::span<const JournaledCommand> journal) {
    std::vector<ActorSetEvent> out;
    for (const JournaledCommand& entry : journal) {
        if (!collect_actor_sets(entry, out)) return std::nullopt;
    }
    return out;
}

AuthoredCommand make_reparent(std::vector<ParentRow> rows) {
    ByteWriter w;
    w.u32v(static_cast<u32>(rows.size()));
    std::vector<model::ParentChange> changes;
    changes.reserve(rows.size());
    for (const ParentRow& row : rows) {
        w.u32v(static_cast<u32>(row.actor));
        w.u64v(static_cast<u64>(row.nodeid));
        write_optional_actor(w, row.before, row.before_nodeid);
        write_optional_actor(w, row.after, row.after_nodeid);
        changes.push_back({row.actor, row.before, row.after});
    }
    AuthoredCommand out;
    out.entry.kind = std::string(kReparent);
    out.entry.payload = w.take();
    out.command = std::make_unique<model::ReparentCommand>(std::move(changes));
    return out;
}

JournaledCommand compound_entry(std::span<const JournaledCommand> parts, const std::string& label) {
    ByteWriter w;
    w.str(label);
    w.u32v(static_cast<u32>(parts.size()));
    for (const JournaledCommand& part : parts) {
        w.str(part.kind);
        w.blob(part.payload);
    }
    JournaledCommand out;
    out.kind = std::string(kCompound);
    out.payload = w.take();
    return out;
}

AuthoredCommand make_compound(std::vector<AuthoredCommand> parts, std::string label) {
    std::vector<JournaledCommand> entries;
    std::vector<std::unique_ptr<model::Command>> commands;
    entries.reserve(parts.size());
    commands.reserve(parts.size());
    for (AuthoredCommand& part : parts) {
        entries.push_back(std::move(part.entry));
        commands.push_back(std::move(part.command));
    }
    AuthoredCommand out;
    out.entry = compound_entry(entries, label);
    out.command = std::make_unique<model::CompoundCommand>(std::move(commands), std::move(label));
    return out;
}

namespace {

constexpr std::string_view kResourceSet = "ResourceSet";

struct ResourceRow {
    ResourceId                          id{};
    u32                                 position{};
    model::ResourceKind                 kind{};
    ResourceNameHash                    name{};
    std::optional<model::ModelFragment> before;
    std::optional<model::ModelFragment> after;
};

class ResourceSetCommand final : public model::Command {
public:
    ResourceSetCommand(std::vector<ResourceRow> rows, std::string label, std::size_t bytes)
        : rows_(std::move(rows)), label_(std::move(label)), bytes_(bytes) {}

    void apply(model::DocumentEditor& editor) override { move(editor, &ResourceRow::after); }
    void revert(model::DocumentEditor& editor) override { move(editor, &ResourceRow::before); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override { return sizeof(*this) + bytes_; }

private:
    // Rows are in ascending position, so restoring them in order puts each back where it was.
    void move(model::DocumentEditor& editor, std::optional<model::ModelFragment> ResourceRow::*side) {
        for (const ResourceRow& row : rows_) {
            const std::optional<model::ModelFragment>& body = row.*side;
            if (!body) {
                if (editor.resource(row.id) != nullptr) editor.remove_resource(row.id);
                continue;
            }
            if (editor.resource(row.id) == nullptr) editor.restore_resource(row.id, row.kind, row.name, row.position);
            editor.set_resource_body(row.id, *body);
        }
    }

    std::vector<ResourceRow> rows_;
    std::string              label_;
    std::size_t              bytes_{};
};

// Payload: the (id, name) of every resource a body references, then each row with its bodies in
// the snapshot's format (references by name), then the label.
AuthoredCommand make_resource_set(std::vector<ResourceRow> rows, const std::unordered_map<u32, u64>& names,
                                  std::string label) {
    ByteWriter w;
    std::vector<std::pair<u32, u64>> sorted(names.begin(), names.end());
    std::sort(sorted.begin(), sorted.end());
    w.u32v(static_cast<u32>(sorted.size()));
    for (const auto& [id, name] : sorted) {
        w.u32v(id);
        w.u64v(name);
    }
    w.u32v(static_cast<u32>(rows.size()));
    for (const ResourceRow& row : rows) {
        w.u32v(static_cast<u32>(row.id));
        w.u32v(row.position);
        w.u8v(static_cast<u8>(row.kind));
        w.u64v(static_cast<u64>(row.name));
        for (const std::optional<model::ModelFragment>* body : {&row.before, &row.after}) {
            w.boolv(body->has_value());
            if (!body->has_value()) continue;
            model::Resource carrier;
            carrier.kind = row.kind;
            carrier.name = row.name;
            carrier.body = **body;
            if (!write_resource_body(w, carrier, names).ok()) return {};
        }
    }
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(kResourceSet);
    out.entry.payload = w.take();
    const std::size_t bytes = out.entry.payload.size();
    out.command = std::make_unique<ResourceSetCommand>(std::move(rows), std::move(label), bytes);
    return out;
}

// With a document, each row takes the id its resource has there, else its stored id when that is
// free, else a fresh one; references resolve by name against the rows first, then the document.
AuthoredCommand read_resource_set(ByteReader& r, const model::Document* doc, bool*) {
    std::unordered_map<u32, u64> stored_names;
    const u32 name_count = r.u32v();
    if (!r.plausible(name_count, 12)) return {};
    for (u32 i = 0; i < name_count && r.ok(); ++i) {
        const u32 id = r.u32v();
        stored_names[id] = r.u64v();
    }
    const u32 count = r.u32v();
    if (!r.plausible(count, 19)) return {};
    std::vector<ResourceRow> rows(count);
    std::vector<std::array<std::vector<u64>, 2>> refs(count);
    for (u32 i = 0; i < count && r.ok(); ++i) {
        ResourceRow& row = rows[i];
        row.id = static_cast<ResourceId>(r.u32v());
        row.position = r.u32v();
        const u8 kind = r.u8v();
        if (kind > static_cast<u8>(model::ResourceKind::ParticleEffectEdit)) return {};
        row.kind = static_cast<model::ResourceKind>(kind);
        row.name = static_cast<ResourceNameHash>(r.u64v());
        std::size_t side = 0;
        for (std::optional<model::ModelFragment>* body : {&row.before, &row.after}) {
            if (r.boolv()) {
                model::ModelFragment read;
                if (!read_resource_body(r, row.kind, read, refs[i][side])) return {};
                *body = std::move(read);
            }
            ++side;
        }
    }
    std::string label = r.str();
    if (!r.ok()) return {};

    std::unordered_map<u64, u32> id_of_name;
    if (doc == nullptr) {
        for (const auto& [id, name] : stored_names) id_of_name.emplace(name, id);
        for (const ResourceRow& row : rows) id_of_name[static_cast<u64>(row.name)] = static_cast<u32>(row.id);
    } else {
        std::unordered_set<u32> taken;
        u32 next = 1;
        for (const model::Resource& res : doc->resources) {
            taken.insert(static_cast<u32>(res.id));
            next = std::max(next, static_cast<u32>(res.id) + 1);
        }
        for (ResourceRow& row : rows) {
            const auto live = std::find_if(doc->resources.begin(), doc->resources.end(), [&](const model::Resource& res) {
                return res.kind == row.kind && res.name == row.name;
            });
            if (live != doc->resources.end()) {
                row.id = live->id;
            } else if (static_cast<u32>(row.id) == 0 || taken.contains(static_cast<u32>(row.id))) {
                row.id = static_cast<ResourceId>(next++);
            }
            taken.insert(static_cast<u32>(row.id));
            id_of_name[static_cast<u64>(row.name)] = static_cast<u32>(row.id);
        }
        for (const model::Resource& res : doc->resources) id_of_name.emplace(static_cast<u64>(res.name), static_cast<u32>(res.id));
    }
    std::unordered_map<u32, u64> names;
    for (u32 i = 0; i < count; ++i) {
        std::size_t side = 0;
        for (std::optional<model::ModelFragment>* body : {&rows[i].before, &rows[i].after}) {
            if (body->has_value()) {
                std::vector<ResourceId> ids;
                for (u64 name : refs[i][side]) {
                    const auto found = name == 0 ? id_of_name.end() : id_of_name.find(name);
                    ids.push_back(found == id_of_name.end() ? ResourceId{0} : static_cast<ResourceId>(found->second));
                    if (found != id_of_name.end()) names[found->second] = name;
                }
                set_body_refs(**body, ids);
            }
            ++side;
        }
    }
    return make_resource_set(std::move(rows), names, std::move(label));
}

}  // namespace

Result<AuthoredCommand> author_resource_set(const model::Document& doc, std::span<const ResourceChange> changes,
                                            std::string label) {
    std::vector<ResourceRow> rows;
    const auto add_row = [&](ResourceId id, std::optional<model::ModelFragment> after) {
        const auto at = std::find_if(doc.resources.begin(), doc.resources.end(), [&](const model::Resource& r) { return r.id == id; });
        if (at == doc.resources.end()) return false;
        rows.push_back({at->id, static_cast<u32>(at - doc.resources.begin()), at->kind, at->name, at->body, std::move(after)});
        return true;
    };
    std::unordered_set<u32> leaving;
    for (const ResourceChange& change : changes) {
        if (!change.after) leaving.insert(static_cast<u32>(change.id));
        if (!add_row(change.id, change.after)) {
            return Result<AuthoredCommand>(std::vector<Diagnostic>{
                blocking("PRJ.RESOURCE.NONE", "This change names an item that is no longer in the map (it may have been deleted or undone). Nothing was changed; select it again and retry.", label)});
        }
    }
    // A model never leaves its copies behind without an original, whoever removes it.
    if (!leaving.empty()) {
        for (const model::CopyOriginal& copy : model::orphaned_copies(doc.resources, leaving)) {
            auto row = std::find_if(rows.begin(), rows.end(), [&](const ResourceRow& r) { return r.id == copy.mesh; });
            if (row == rows.end()) {
                add_row(copy.mesh, model::find_resource(doc, copy.mesh)->body);
                row = rows.end() - 1;
            }
            if (auto* mesh = std::get_if<model::MeshBody>(&*row->after)) mesh->split_root = copy.original;
        }
    }
    std::sort(rows.begin(), rows.end(), [](const ResourceRow& a, const ResourceRow& b) { return a.position < b.position; });
    std::unordered_map<u32, u64> all;
    for (const model::Resource& r : doc.resources) all.emplace(static_cast<u32>(r.id), static_cast<u64>(r.name));
    std::unordered_map<u32, u64> used;   // only the references the journalled bodies carry
    const auto note = [&](ResourceId id) {
        const auto found = all.find(static_cast<u32>(id));
        if (found != all.end()) used.insert(*found);
    };
    for (const ResourceRow& row : rows) {
        for (const std::optional<model::ModelFragment>* body : {&row.before, &row.after}) {
            if (!body->has_value()) continue;
            for (ResourceId id : body_refs(**body)) note(id);
        }
    }
    AuthoredCommand authored = make_resource_set(std::move(rows), used, label);
    if (authored.command == nullptr) {
        return Result<AuthoredCommand>(std::vector<Diagnostic>{
            blocking("PRJ.JOURNAL.UNJOURNALABLE_BODY",
                     "This change was not made: the map could not save it or undo it. Your map is unchanged; "
                     "copy details and report it.",
                     label)});
    }
    return Result<AuthoredCommand>(std::move(authored));
}

Result<AuthoredCommand> author_resource_moves(const model::Document& doc, std::span<const ResourceMove> moves,
                                              std::span<const ResourceChange> rewrites, std::string label) {
    const auto refuse = [&](const char* code, std::string message) {
        return Result<AuthoredCommand>(std::vector<Diagnostic>{blocking(code, std::move(message), label)});
    };
    u32 next = 1;
    for (const model::Resource& r : doc.resources) next = std::max(next, static_cast<u32>(r.id) + 1);
    std::unordered_map<u32, std::pair<u32, ResourceNameHash>> moved;   // old id -> fresh id, new name
    std::vector<std::pair<model::ResourceKind, u64>>           new_keys;
    for (const ResourceMove& m : moves) {
        const model::Resource* res = model::find_resource(doc, m.id);
        if (res == nullptr) return refuse("PRJ.RESOURCE.NONE", "This change names an item that is no longer in the map (it may have been deleted or undone). Nothing was changed; select it again and retry.");
        const bool taken = std::any_of(doc.resources.begin(), doc.resources.end(),
                                       [&](const model::Resource& r) { return r.kind == res->kind && r.name == m.name; });
        const std::pair<model::ResourceKind, u64> key{res->kind, static_cast<u64>(m.name)};
        if (taken || std::find(new_keys.begin(), new_keys.end(), key) != new_keys.end() ||
            !moved.emplace(static_cast<u32>(m.id), std::pair(next, m.name)).second) {
            return refuse("PRJ.RESOURCE.TAKEN", "Another item in the map already has that name. Pick a different name.");
        }
        new_keys.push_back(key);
        ++next;
    }
    std::unordered_map<u32, const model::ModelFragment*> rewrite_of;
    for (const ResourceChange& c : rewrites) {
        if (!c.after || model::find_resource(doc, c.id) == nullptr) {
            return refuse("PRJ.RESOURCE.NONE", "This change names an item that is no longer in the map (it may have been deleted or undone). Nothing was changed; select it again and retry.");
        }
        rewrite_of[static_cast<u32>(c.id)] = &*c.after;
    }
    const auto references_moved = [&](const model::ModelFragment& body) {
        const std::vector<ResourceId> ids = body_refs(body);
        return std::any_of(ids.begin(), ids.end(), [&](ResourceId id) { return moved.contains(static_cast<u32>(id)); });
    };
    const auto repointed = [&](model::ModelFragment body) {
        std::vector<ResourceId> ids = body_refs(body);
        for (ResourceId& id : ids) {
            if (const auto m = moved.find(static_cast<u32>(id)); m != moved.end()) id = static_cast<ResourceId>(m->second.first);
        }
        set_body_refs(body, ids);
        return body;
    };

    std::unordered_map<u32, u64> name_of;
    for (const model::Resource& r : doc.resources) name_of.emplace(static_cast<u32>(r.id), static_cast<u64>(r.name));
    for (const auto& [old_id, fresh] : moved) name_of.emplace(fresh.first, static_cast<u64>(fresh.second));

    // Removals and replacements in ascending position, then the re-added rows at the end, so restoring the rows in
    // order on undo puts each back where it was.
    std::vector<ResourceRow> rows;
    std::vector<ResourceRow> added;
    for (std::size_t at = 0; at < doc.resources.size(); ++at) {
        const model::Resource& r       = doc.resources[at];
        const auto             rewrite = rewrite_of.find(static_cast<u32>(r.id));
        const auto             move    = moved.find(static_cast<u32>(r.id));
        if (move == moved.end() && rewrite == rewrite_of.end() && !references_moved(r.body)) continue;
        model::ModelFragment after = repointed(rewrite != rewrite_of.end() ? *rewrite->second : r.body);
        ResourceRow row;
        row.id       = r.id;
        row.position = static_cast<u32>(at);
        row.kind     = r.kind;
        row.name     = r.name;
        row.before   = r.body;
        if (move == moved.end()) {
            row.after = std::move(after);
            rows.push_back(std::move(row));
            continue;
        }
        rows.push_back(std::move(row));
        ResourceRow fresh;
        fresh.id    = static_cast<ResourceId>(move->second.first);
        fresh.kind  = r.kind;
        fresh.name  = move->second.second;
        fresh.after = std::move(after);
        added.push_back(std::move(fresh));
    }
    const u32 kept = static_cast<u32>(doc.resources.size() - moved.size());
    for (std::size_t k = 0; k < added.size(); ++k) {
        added[k].position = kept + static_cast<u32>(k);
        rows.push_back(std::move(added[k]));
    }
    std::unordered_map<u32, u64> used;   // only the references the journalled bodies carry
    for (const ResourceRow& row : rows) {
        for (const std::optional<model::ModelFragment>* body : {&row.before, &row.after}) {
            if (!body->has_value()) continue;
            for (ResourceId id : body_refs(**body)) {
                if (const auto found = name_of.find(static_cast<u32>(id)); found != name_of.end()) used.insert(*found);
            }
        }
    }
    AuthoredCommand authored = make_resource_set(std::move(rows), used, label);
    if (authored.command == nullptr) {
        return refuse("PRJ.JOURNAL.UNJOURNALABLE_BODY",
                      "This change was not made: the map could not save it or undo it. Your map is unchanged; copy details and report it.");
    }
    return Result<AuthoredCommand>(std::move(authored));
}

Result<AuthoredCommand> author_resource_add(const model::Document& doc, model::ResourceKind kind, ResourceNameHash name,
                                            model::ModelFragment body, std::string label) {
    std::vector<model::Resource> one;
    one.push_back({next_resource_id(doc), kind, name, std::move(body)});
    return author_resources_add(doc, std::move(one), std::move(label));
}

ResourceId next_resource_id(const model::Document& doc) {
    u32 next = 1;
    for (const model::Resource& r : doc.resources) next = std::max(next, static_cast<u32>(r.id) + 1);
    return static_cast<ResourceId>(next);
}

Result<AuthoredCommand> author_resources_add(const model::Document& doc, std::vector<model::Resource> added, std::string label) {
    std::unordered_map<u32, u64> name_of;
    for (const model::Resource& r : doc.resources) name_of.emplace(static_cast<u32>(r.id), static_cast<u64>(r.name));
    for (const model::Resource& r : added) {
        const bool taken = std::any_of(doc.resources.begin(), doc.resources.end(),
                                       [&](const model::Resource& held) { return held.kind == r.kind && held.name == r.name; });
        if (taken || !name_of.emplace(static_cast<u32>(r.id), static_cast<u64>(r.name)).second) {
            return Result<AuthoredCommand>(std::vector<Diagnostic>{
                blocking("PRJ.RESOURCE.TAKEN", "This item is already in the map. Edit the one that is there instead of adding it again.", label)});
        }
    }
    // The bodies' references are journalled by name, as author_resource_set journals them.
    std::unordered_map<u32, u64> used;
    std::vector<ResourceRow>     rows;
    for (model::Resource& r : added) {
        for (ResourceId ref : body_refs(r.body)) {
            if (const auto at = name_of.find(static_cast<u32>(ref)); at != name_of.end()) used.insert(*at);
        }
        ResourceRow row;
        row.id = r.id;
        row.position = static_cast<u32>(doc.resources.size() + rows.size());
        row.kind = r.kind;
        row.name = r.name;
        row.after = std::move(r.body);
        rows.push_back(std::move(row));
    }
    AuthoredCommand authored = make_resource_set(std::move(rows), used, label);
    if (authored.command == nullptr) {
        return Result<AuthoredCommand>(std::vector<Diagnostic>{
            blocking("PRJ.JOURNAL.UNJOURNALABLE_BODY",
                     "This item was not added: the map could not save it or undo it. Your map is unchanged; copy details and report it.",
                     label)});
    }
    return Result<AuthoredCommand>(std::move(authored));
}

namespace {

const std::array<Entry, 7>& core_table() {
    static const std::array<Entry, 7> kTable{{
        {kResourceSet, &read_resource_set,
         [] {
             model::MaterialBody before;
             before.bindings.push_back({static_cast<Symbol64>(0x1111222233334444ull), ResourceId{3}});
             model::MaterialBody after = before;
             after.bakecolor = Vec4{0.5f, 0.25f, 1.f, 1.f};
             std::vector<ResourceRow> rows(2);
             rows[0] = {ResourceId{3}, 4, model::ResourceKind::Texture,
                        static_cast<ResourceNameHash>(0x0102030405060708ull), model::TextureBody{}, std::nullopt};
             rows[1] = {ResourceId{5}, 6, model::ResourceKind::Material,
                        static_cast<ResourceNameHash>(0x1112131415161718ull), before, after};
             return make_resource_set(std::move(rows), {{3u, 0x0102030405060708ull}}, "remove unused");
         }},
        {kActorSet, &read_actor_set,
         [] {
             model::SlotKeys keys{static_cast<CsNameHash>(0x0A0B0C0D0E0F1011ull),
                                  static_cast<Symbol64>(0x2122232425262728ull),
                                  codecs::slot_field()};
             model::FieldPatch patch{static_cast<ActorNameHash>(0x3132333435363738ull),
                                     static_cast<CsNameHash>(0x4142434445464748ull),
                                     static_cast<Symbol64>(0x5152535455565758ull), FieldId{20},
                                     u32_value(1), u32_value(2)};
             return make_actor_set(model::ActorSetCommand::Direction::Remove,
                                   {sample_image(0x6162636465666768ull, 3)}, keys, {patch}, {},
                                   "sample delete");
         }},
        {kReparent, &read_reparent,
         [] {
             ParentRow row;
             row.actor = ActorId{5};
             row.nodeid = static_cast<ActorNameHash>(0x7172737475767778ull);
             row.after = ActorId{6};
             row.after_nodeid = static_cast<ActorNameHash>(0x8182838485868788ull);
             return make_reparent({row});
         }},
        {kCompound, &read_compound,
         [] {
             Trs a;
             a.pos = Vec3{1.f, 0.f, 0.f};
             Trs b;
             b.pos = Vec3{2.f, 0.f, 0.f};
             std::vector<AuthoredCommand> parts;
             parts.push_back(make_set_transform(ActorId{3},
                                                static_cast<ActorNameHash>(0x9192939495969798ull),
                                                b, a));
             parts.push_back(make_set_transform(ActorId{4},
                                                static_cast<ActorNameHash>(0xA1A2A3A4A5A6A7A8ull),
                                                b, a));
             return make_compound(std::move(parts), "move");
         }},
        {kSetField, &read_set_field,
         [] {
             return make_set_field(ActorId{7}, static_cast<ActorNameHash>(0xA1B2C3D4E5F60718ull),
                                   static_cast<CsNameHash>(0x1122334455667788ull),
                                   static_cast<Symbol64>(0x99AABBCCDDEEFF00ull), FieldId{19},
                                   u32_value(5), u32_value(4), "sample");
         }},
        {kSetActorTransform, &read_set_transform,
         [] {
             Trs a;
             a.pos = Vec3{1.f, 2.f, 3.f};
             Trs b;
             b.pos = Vec3{4.f, 5.f, 6.f};
             return make_set_transform(ActorId{9},
                                       static_cast<ActorNameHash>(0x0F1E2D3C4B5A6978ull), a, b);
         }},
        {kSetResourceBody, &read_set_resource_body,
         [] {
             // Sized like the artifact this command exists to carry: every stock level's
             // `CGFullScreenEffectSettings` is 1,416 bytes. The constant itself lives in
             // `renderer/look_constants.hpp`, which `persistence` may not link, so this is a
             // SAMPLE SIZE and not a second declaration of the format.
             constexpr std::size_t   kSampleBody = 1416;
             model::PostProcessBody  before;
             model::PostProcessBody  after;
             before.raw.resize(kSampleBody);
             after.raw.resize(kSampleBody);
             for (std::size_t i = 0; i < kSampleBody; ++i) {
                 before.raw[i] = static_cast<u8>(i * 7 + 3);
                 after.raw[i] = static_cast<u8>(i * 11 + 5);
             }
             before.layout = codecs::kNoSpec;
             after.layout = codecs::kNoSpec;
             return make_set_resource_body(ResourceId{4},
                                           static_cast<ResourceNameHash>(0x5A6B7C8D9EAFB0C1ull),
                                           std::move(after), std::move(before),
                                           "vignette_intensity");
         }},
    }};
    return kTable;
}

// The core kinds, then each FROMSCRATCH extension's (journal_level.cpp: LS0; journal_scene.cpp: SE).
const std::vector<Entry>& registry_table() {
    static const std::vector<Entry> kAll = [] {
        std::vector<Entry> out(core_table().begin(), core_table().end());
        for (const Entry& e : journal::level_journal_entries()) out.push_back(e);
        for (const Entry& e : journal::scene_journal_entries()) out.push_back(e);
        for (const Entry& e : journal::scene_node_journal_entries()) out.push_back(e);   // SE-R (SEAMS-1b)
        for (const Entry& e : journal::inherited_journal_entries()) out.push_back(e);   // IH
        for (const Entry& e : journal::light_journal_entries()) out.push_back(e);   // BAKE_LIGHTS LM
        for (const Entry& e : journal::script_const_journal_entries()) out.push_back(e);   // S4P
        for (const Entry& e : journal::canvas_edit_journal_entries()) out.push_back(e);    // U1a
        for (const Entry& e : journal::stock_graph_journal_entries()) out.push_back(e);   // X1c
        for (const Entry& e : journal::backdrop_journal_entries()) out.push_back(e);      // BACKDROP
        for (const Entry& e : journal::kept_bake_journal_entries()) out.push_back(e);     // LIGHTFIX29
        for (const Entry& e : journal::vis_zone_journal_entries()) out.push_back(e);      // VISZONES
        for (const Entry& e : journal::quest_override_journal_entries()) out.push_back(e); // QO1
        for (const Entry& e : journal::derived_mark_journal_entries()) out.push_back(e);   // CDN E5
        for (const Entry& e : journal::feature_origin_journal_entries()) out.push_back(e);   // FW-ORIGIN
        return out;
    }();
    return kAll;
}

// Streams a section straight into the project file, or only counts its bytes when there is no file, so a record
// written this way is never held as text.
class SectionStreamBuf final : public std::streambuf {
public:
    explicit SectionStreamBuf(std::FILE* file) : file_(file) {}
    u64 written() const noexcept { return written_; }

private:
    int_type overflow(int_type ch) override {
        if (traits_type::eq_int_type(ch, traits_type::eof())) return traits_type::not_eof(ch);
        const char c = traits_type::to_char_type(ch);
        return xsputn(&c, 1) == 1 ? ch : traits_type::eof();
    }
    std::streamsize xsputn(const char* data, std::streamsize size) override {
        const auto count = static_cast<std::size_t>(size);
        if (file_ != nullptr && std::fwrite(data, 1, count, file_) != count) return 0;
        written_ += count;
        return size;
    }

    std::FILE* file_;
    u64        written_ = 0;
};

using SectionWriter = std::function<void(std::ostream&)>;

// The bytes `write` puts into `file` (nullptr: counted only); ~0 when the stream failed.
u64 stream_section(const SectionWriter& write, std::FILE* file) {
    SectionStreamBuf buf(file);
    std::ostream     out(&buf);
    write(out);
    return out ? buf.written() : ~u64{0};
}

Status write_file(const std::filesystem::path& path, const model::Document& doc,
                  const ProjectSettings& settings, std::span<const JournaledCommand> journal,
                  const model::CarriedSet& carried, std::span<const ScriptGraphText> graphs,
                  std::optional<u64> level_script_host, std::string_view derived_lighting,
                  const SectionWriter* streamed_lighting,
                  std::string_view history_cut, std::span<const MintedEvent> minted_events) {
    Status status;
    if (settings.level_name.empty()) {
        status.add(blocking("PRJ.SAVE.NO_NAME",
                            "a project has no identity without a level name, and a project file "
                            "that cannot carry its identity reloads as a different level",
                            echo::path_utf8(path)));
        return status;
    }

    Result<std::vector<u8>> snapshot = write_snapshot(doc, settings);
    for (const Diagnostic& d : snapshot.diagnostics()) status.add(d);
    if (!snapshot.has_value() || !status.ok()) return status;

    // The journal is the bulk of a long session, so it is streamed from the history's own buffers.
    u64 journal_size = 4;
    for (const JournaledCommand& entry : journal) journal_size += 4 + entry.kind.size() + 8 + entry.payload.size();
    ByteWriter a;
    a.str({});   // the asset cache root is relative to the project and re-derived on load

    Result<std::string> carried_text = encode_carried(carried);
    for (const Diagnostic& d : carried_text.diagnostics()) status.add(d);
    if (!carried_text.has_value()) return status;
    const std::string&    text = carried_text.value();
    const std::vector<u8> carried_bytes(text.begin(), text.end());

    const std::vector<u8>& snap = snapshot.value();
    const std::vector<u8>  journal_placeholder;
    const std::vector<u8>  asset_bytes = a.take();
    ByteWriter g;
    g.u32v(static_cast<u32>(graphs.size()));
    for (const ScriptGraphText& graph : graphs) {
        g.str(graph.name);
        g.str(graph.text);
    }
    if (level_script_host) {
        g.u8v(kLevelScriptHostTag);
        g.u64v(*level_script_host);
    }
    const std::vector<u8> graph_bytes = g.take();
    const std::vector<u8> lighting_bytes(derived_lighting.begin(), derived_lighting.end());

    std::vector<std::pair<u32, const std::vector<u8>*>> sections{{kSectionSnapshot, &snap},
                                                                 {kSectionJournal, &journal_placeholder},
                                                                 {kSectionAssets, &asset_bytes},
                                                                 {kSectionCarried, &carried_bytes},
                                                                 {kSectionScriptGraphs, &graph_bytes}};
    if (!lighting_bytes.empty()) sections.emplace_back(kSectionDerivedLighting, &lighting_bytes);
    // A streamed record is sized here and written into the file below; its section sits where the text's would.
    const u64             streamed_lighting_size = streamed_lighting != nullptr ? stream_section(*streamed_lighting, nullptr) : 0;
    const std::vector<u8> streamed_lighting_placeholder;
    if (streamed_lighting_size != 0) sections.emplace_back(kSectionDerivedLighting, &streamed_lighting_placeholder);

    std::vector<u8> cut_bytes;
    if (!history_cut.empty()) {
        ByteWriter c;
        c.str(std::string(history_cut));
        cut_bytes = c.take();
    }
    if (!cut_bytes.empty()) sections.push_back({kSectionHistoryCut, &cut_bytes});

    std::vector<u8> event_bytes;
    if (!minted_events.empty()) {
        ByteWriter ev;
        ev.u32v(static_cast<u32>(minted_events.size()));
        for (const MintedEvent& e : minted_events) {
            ev.str(e.name);
            ev.u64v(e.hash);
        }
        event_bytes = ev.take();
        sections.push_back({kSectionMintedEvents, &event_bytes});
    }

    const std::vector<u8> base_bytes = journal_base_bytes(doc, journal);
    if (!base_bytes.empty()) sections.push_back({kSectionJournalBase, &base_bytes});

    const SchemaVersion written = written_schema(doc, journal);
    ByteWriter head;
    for (char c : kMagic) head.u8v(static_cast<u8>(c));
    head.u16v(written.major);
    head.u16v(written.minor);
    head.u32v(static_cast<u32>(sections.size()));
    const auto section_size = [&](const std::vector<u8>* bytes) {
        if (bytes == &streamed_lighting_placeholder) return streamed_lighting_size;
        return bytes == &journal_placeholder ? journal_size : static_cast<u64>(bytes->size());
    };
    u64 at = 8 + 2 + 2 + 4 + sections.size() * (4 + 8 + 8);
    for (const auto& [kind, bytes] : sections) {
        head.u32v(kind);
        head.u64v(at);
        head.u64v(section_size(bytes));
        at += section_size(bytes);
    }

    // â˜… WRITTEN TO A TEMPORARY AND THEN RENAMED. A crash or a full disk halfway through a direct
    //   overwrite destroys the previous save as well as the new one â€” the user would lose the work
    //   they were saving AND the work they had already saved. A rename is atomic on NTFS.
    std::error_code ec;
    const std::filesystem::path temp = std::filesystem::path(path) += ".writing";
    if (!temp.parent_path().empty()) std::filesystem::create_directories(temp.parent_path(), ec);
    std::FILE* out = nullptr;
    // N: a script compiler started during the save must not inherit the handle, or it blocks the rename until it ends.
    if (::_wfopen_s(&out, temp.wstring().c_str(), L"wbN") != 0 || out == nullptr) {
        status.add(blocking("PRJ.SAVE.OPEN", "The map could not be saved: '" + echo::path_utf8(temp) + "' could not be created. Check that the folder exists and is not read-only, or use Save As to pick another folder. The previous save is untouched.", echo::path_utf8(path)));
        return status;
    }
    bool bytes_written = true;
    const auto put = [&](const void* data, std::size_t size) {
        bytes_written = bytes_written && (size == 0 || std::fwrite(data, 1, size, out) == size);
    };
    const auto put_u32 = [&](u32 v) { put(&v, sizeof v); };
    const auto put_u64 = [&](u64 v) { put(&v, sizeof v); };
    put(head.bytes().data(), head.size());
    for (const auto& [kind, bytes] : sections) {
        if (bytes == &streamed_lighting_placeholder) {
            bytes_written = bytes_written && stream_section(*streamed_lighting, out) == streamed_lighting_size;
            continue;
        }
        if (bytes != &journal_placeholder) {
            put(bytes->data(), bytes->size());
            continue;
        }
        put_u32(static_cast<u32>(journal.size()));
        for (const JournaledCommand& entry : journal) {
            put_u32(static_cast<u32>(entry.kind.size()));
            put(entry.kind.data(), entry.kind.size());
            put_u64(static_cast<u64>(entry.payload.size()));
            put(entry.payload.data(), entry.payload.size());
        }
    }
    const bool closed = std::fclose(out) == 0;
    if (!bytes_written || !closed) {
        std::filesystem::remove(temp, ec);
        status.add(blocking("PRJ.SAVE.SHORT", "The map could not be saved in full to '" + echo::path_utf8(temp)
                                                  + "'. Free some disk space, or use Save As to pick another drive. The previous save is untouched.",
                            echo::path_utf8(path)));
        return status;
    }
    // The previous save is never deleted first: MoveFileEx replaces it in one step. Virus scanners, search indexers
    // and cloud sync hold a just-closed file for a moment, so a refused replace is retried for about a second.
    const int attempts = perf::mutant("save_no_retry") ? 1 : 40;
    DWORD     replace_error = 0;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        if (::MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return status;
        replace_error = ::GetLastError();
        if (attempt + 1 < attempts) std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    status.add(blocking("PRJ.SAVE.RENAME",
                        "The map was written to '" + echo::path_utf8(temp) + "' but could not replace '"
                            + echo::path_utf8(path) + "' ("
                            + std::system_category().message(static_cast<int>(replace_error))
                            + "). The previous save is untouched and the new one is kept beside it. Close any other "
                              "program that has the map open, then save again.",
                        echo::path_utf8(path)));
    return status;
}

Status write_file(const std::filesystem::path& path, const model::Document& doc, const ProjectSettings& settings,
                  std::span<const JournaledCommand> journal, const model::CarriedSet& carried, std::span<const ScriptGraphText> graphs,
                  std::optional<u64> level_script_host, std::string_view derived_lighting, std::string_view history_cut,
                  std::span<const MintedEvent> minted_events) {
    return write_file(path, doc, settings, journal, carried, graphs, level_script_host, derived_lighting, nullptr, history_cut,
                      minted_events);
}

// The writer overloads' record: none for an empty writer, and none under the must-fail plant.
const SectionWriter* lighting_writer(const SectionWriter& write) {
    return !write || perf::mutant("lighting-writer-dropped") ? nullptr : &write;
}

}  // namespace

// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// The journal
// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
Result<AuthoredCommand> author_set_field(ActorId actor, ActorNameHash nodeid, CsNameHash system,
                                        Symbol64 instance, FieldId field, model::FieldValue next,
                                        model::FieldValue previous, std::string label) {
    return Result<AuthoredCommand>(make_set_field(actor, nodeid, system, instance, field,
                                                  std::move(next), std::move(previous),
                                                  std::move(label)));
}

Result<AuthoredCommand> author_set_transform(ActorId actor, ActorNameHash nodeid, const Trs& next,
                                             const Trs& previous) {
    return Result<AuthoredCommand>(make_set_transform(actor, nodeid, next, previous));
}

Result<AuthoredCommand> author_set_resource_body(ResourceId resource, ResourceNameHash name,
                                                model::ModelFragment next,
                                                model::ModelFragment previous, std::string label) {
    const std::string subject = label;
    AuthoredCommand   authored = make_set_resource_body(resource, name, std::move(next),
                                                        std::move(previous), std::move(label));
    if (authored.command == nullptr) {
        return Result<AuthoredCommand>(std::vector<Diagnostic>{
            blocking("PRJ.JOURNAL.UNJOURNALABLE_BODY",
                     "This change was not made: this version of the editor can't save or undo a change to this kind of item, "
                     "so making it would lose it at the next save. Your map is unchanged; "
                     "copy details and report it.",
                     subject)});
    }
    return Result<AuthoredCommand>(std::move(authored));
}

namespace {

// The one parser. `doc` null means "rebuild the entry exactly as written"; non-null means "re-host
// it into this document", which is the only form that may reach a live undo stack.
Result<AuthoredCommand> rebind_resolved(const JournaledCommand& entry, const model::Document* doc) {
    thread_local u32 depth = 0;   // a compound's reader comes back here for each of its parts
    for (const Entry& row : registry_table()) {
        if (row.kind != entry.kind) continue;
        ByteReader      r(entry.payload);
        bool            unresolved = false;
        AuthoredCommand authored;
        if (depth <= kMaxCompoundDepth) {
            ++depth;
            authored = row.read(r, doc, &unresolved);
            --depth;
        }
        if (unresolved) {
            return Result<AuthoredCommand>(std::vector<Diagnostic>{
                blocking("PRJ.JOURNAL.UNRESOLVED_TARGET",
                         "this project's journal has an entry ('" + entry.kind
                             + "') that edits an object this document no longer contains, so there "
                               "is nothing for it to undo onto. The document is intact - it comes "
                               "from the snapshot - but this undo entry cannot be restored.",
                         entry.kind)});
        }
        // A payload that parses but leaves bytes behind is a format disagreement, not a success:
        // the reader and the writer are different builds and nothing in it is trustworthy.
        if (authored.command == nullptr || !r.ok() || !r.exhausted()) {
            return Result<AuthoredCommand>(std::vector<Diagnostic>{
                blocking("PRJ.JOURNAL.BAD_PAYLOAD",
                         "the journal entry '" + entry.kind
                             + "' does not parse as its own payload format; it was written by a "
                               "different build",
                         entry.kind)});
        }
        return Result<AuthoredCommand>(std::move(authored));
    }
    return Result<AuthoredCommand>(std::vector<Diagnostic>{
        blocking("PRJ.JOURNAL.UNKNOWN_KIND",
                 "this project's journal names a command kind '" + entry.kind
                     + "' this build does not have. The document itself is intact - it comes from "
                       "the snapshot - but this undo entry cannot be restored.",
                 entry.kind)});
}

}  // namespace

Result<AuthoredCommand> rebind(const JournaledCommand& entry) {
    return rebind_resolved(entry, nullptr);
}

Result<AuthoredCommand> rebind_into(const JournaledCommand& entry, const model::Document& doc) {
    return rebind_resolved(entry, &doc);
}

std::span<const std::string_view> journalled_kinds() noexcept {
    static const std::vector<std::string_view> kKinds = [] {
        std::vector<std::string_view> out;
        for (const Entry& entry : registry_table()) out.push_back(entry.kind);
        return out;
    }();
    return kKinds;
}

Result<AuthoredCommand> sample_of_kind(std::string_view kind) {
    for (const Entry& entry : registry_table()) {
        if (entry.kind == kind) return Result<AuthoredCommand>(entry.sample());
    }
    return Result<AuthoredCommand>(std::vector<Diagnostic>{
        blocking("PRJ.JOURNAL.UNKNOWN_KIND", "no registered command kind named '"
                                                 + std::string(kind) + "'",
                 std::string(kind))});
}

// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// SR-MAP-ROSTER
// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
namespace {

std::vector<RosterEntry>& roster_store() {
    static std::vector<RosterEntry> store;
    return store;
}
bool roster_installed_flag = false;

std::vector<std::string> split(const std::string& line, char sep) {
    std::vector<std::string> out;
    std::size_t              from = 0;
    while (from <= line.size()) {
        const std::size_t at = std::min(line.find(sep, from), line.size());
        out.push_back(line.substr(from, at - from));
        from = at + 1;
    }
    return out;
}

}  // namespace

void install_level_roster(std::vector<RosterEntry> roster) {
    roster_store() = std::move(roster);
    roster_installed_flag = true;
}

bool level_roster_installed() noexcept { return roster_installed_flag; }

Result<std::vector<RosterEntry>> read_level_roster(const std::filesystem::path& path) {
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
    if (!bytes.has_value()) {
        return Result<std::vector<RosterEntry>>(std::vector<Diagnostic>{
            blocking("PRJ.ROSTER.NOFILE", "The editor's own list of game levels is missing or locked; reinstall or repair EchoConstruct. It was looked for at '" + echo::path_utf8(path) + "'",
                     echo::path_utf8(path))});
    }

    std::vector<RosterEntry> out;
    std::size_t              rejected = 0;
    const std::string text(reinterpret_cast<const char*>(bytes.value().data()),
                           bytes.value().size());
    for (const std::string& raw_line : split(text, '\n')) {
        std::string line = raw_line;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;

        const std::vector<std::string> cols = split(line, '\t');
        if (cols.size() < 4 || cols[0].size() < 3 || cols[1].empty()) {
            ++rejected;
            continue;
        }
        // â˜… SELF-VERIFYING, like the symbol pool. The row states its own hash, so a hand-edited or
        //   stale roster cannot admit a name that does not hash to its key. A row that fails is
        //   DROPPED and counted, never trusted â€” this table decides whether a level loads at all.
        const u64 declared = std::strtoull(cols[0].c_str() + 2, nullptr, 16);
        if (static_cast<u64>(rad_hash(cols[1])) != declared) {
            ++rejected;
            continue;
        }
        out.push_back(RosterEntry{cols[1], cols[3]});
    }

    const bool empty = out.empty();
    Result<std::vector<RosterEntry>> result(std::move(out));
    if (empty) {
        result.add(blocking("PRJ.ROSTER.EMPTY",
                            "The editor's own list of game levels at '" + echo::path_utf8(path) + "' is damaged: none of its rows check out. Reinstall or repair EchoConstruct.", echo::path_utf8(path)));
    } else if (rejected != 0) {
        result.add({Severity::Warning, "PRJ.ROSTER.REJECTED",
                    std::to_string(rejected)
                        + " row(s) of the editor's own list of game levels were damaged and were left out, so the levels they name can't be picked. Reinstall or repair EchoConstruct if a level is missing.",
                    echo::path_utf8(path), {}});
    }
    return result;
}

// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// Save / load
// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
Status save(const model::Document& doc, const ProjectSettings& settings,
            std::span<const JournaledCommand> history, const model::CarriedSet& carried,
            std::span<const ScriptGraphText> graphs, const std::filesystem::path& path,
            std::optional<u64> level_script_host, std::string_view derived_lighting, std::string_view history_cut,
            std::span<const MintedEvent> minted_events) {
    return write_file(path, doc, settings, history, carried, graphs, level_script_host, derived_lighting, history_cut, minted_events);
}

Status save(const model::Document& doc, const ProjectSettings& settings,
            std::span<const JournaledCommand> history, const model::CarriedSet& carried,
            std::span<const ScriptGraphText> graphs, const std::filesystem::path& path,
            std::optional<u64> level_script_host, const std::function<void(std::ostream&)>& derived_lighting,
            std::string_view history_cut, std::span<const MintedEvent> minted_events) {
    return write_file(path, doc, settings, history, carried, graphs, level_script_host, {}, lighting_writer(derived_lighting), history_cut,
                      minted_events);
}

namespace {

// One section's bytes, or nullopt for a file saved before that section existed.
Result<std::optional<std::vector<u8>>> read_section(const std::filesystem::path& path, u32 wanted) {
    using Out = Result<std::optional<std::vector<u8>>>;
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
    if (!bytes.has_value()) {
        return Out(std::vector<Diagnostic>{
            blocking("PRJ.READ.NOFILE", "The map file '" + echo::path_utf8(path) + "' could not be read. Check that it exists and that no other program has it open, then open it again.", echo::path_utf8(path))});
    }
    const std::span<const u8> all = bytes.value();
    ByteReader r(all);
    for (char c : kMagic) {
        if (r.u8v() != static_cast<u8>(c)) {
            return Out(std::vector<Diagnostic>{
                blocking("PRJ.READ.NOTAPROJECT",
                         "'" + echo::path_utf8(path) + "' is not a map saved by EchoConstruct, so it can't be opened as one. Pick a .emk2 map file.", echo::path_utf8(path))});
        }
    }
    r.u16v();
    r.u16v();
    const u32 sections = r.u32v();
    if (!r.plausible(sections, 4 + 8 + 8)) {
        return Out(std::vector<Diagnostic>{
            blocking("PRJ.READ.TRUNCATED", "This map file is damaged: it ends too early, so it can't be opened. Open its autosave if one is offered, or a backup copy of the map.",
                     echo::path_utf8(path))});
    }
    for (u32 i = 0; i < sections; ++i) {
        const u32 kind = r.u32v();
        const u64 offset = r.u64v();
        const u64 length = r.u64v();
        if (!r.ok() || offset > all.size() || length > all.size() - offset) {
            return Out(std::vector<Diagnostic>{
                blocking("PRJ.READ.BADSECTION",
                         "This map file is damaged: part of it is missing, so it can't be opened. Open its autosave if one is offered, or a backup copy of the map.",
                         echo::path_utf8(path))});
        }
        if (kind != wanted) continue;
        const auto from = all.begin() + static_cast<std::ptrdiff_t>(offset);
        return Out(std::optional<std::vector<u8>>(std::vector<u8>(from, from + static_cast<std::ptrdiff_t>(length))));
    }
    return Out(std::optional<std::vector<u8>>{});
}

}  // namespace

Result<model::CarriedSet> read_carried(const std::filesystem::path& path) {
    Result<std::optional<std::vector<u8>>> section = read_section(path, kSectionCarried);
    if (!section.has_value()) return Result<model::CarriedSet>(std::vector<Diagnostic>(section.diagnostics().begin(), section.diagnostics().end()));
    // A project saved before the carried list existed exports only the files its document holds.
    if (!section.value()) return Result<model::CarriedSet>(model::CarriedSet{});
    const std::vector<u8>& bytes = *section.value();
    return decode_carried(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), is_earlier_project(path));
}

Result<std::optional<std::string>> read_derived_lighting(const std::filesystem::path& path) {
    using Out = Result<std::optional<std::string>>;
    Result<std::optional<std::vector<u8>>> section = read_section(path, kSectionDerivedLighting);
    if (!section.has_value()) return Out(std::vector<Diagnostic>(section.diagnostics().begin(), section.diagnostics().end()));
    if (!section.value()) return Out(std::optional<std::string>{});
    return Out(std::optional<std::string>(std::string(section.value()->begin(), section.value()->end())));
}

struct GraphSection {
    std::vector<ScriptGraphText> graphs;
    std::optional<u64>           level_script_host;
};

Result<GraphSection> read_graph_section(const std::filesystem::path& path) {
    using Out = Result<GraphSection>;
    Result<std::optional<std::vector<u8>>> section = read_section(path, kSectionScriptGraphs);
    if (!section.has_value()) return Out(std::vector<Diagnostic>(section.diagnostics().begin(), section.diagnostics().end()));
    if (!section.value()) return Out(GraphSection{});   // saved before graphs were
    ByteReader r(*section.value());
    const u32 count = r.u32v();
    std::vector<ScriptGraphText> graphs;
    if (r.plausible(count, 4 + 4)) {
        graphs.reserve(count);
        for (u32 i = 0; i < count && r.ok(); ++i) {
            ScriptGraphText graph;
            graph.name = r.str();
            graph.text = r.str();
            graphs.push_back(std::move(graph));
        }
    }
    GraphSection out{std::move(graphs), std::nullopt};
    if (r.ok() && !r.exhausted() && r.u8v() == kLevelScriptHostTag) out.level_script_host = r.u64v();
    if (!r.ok() || !r.exhausted()) {
        return Out(std::vector<Diagnostic>{
            blocking("PRJ.READ.GRAPHS_CORRUPT",
                     "This map file is damaged: its scripts can't be read, and opening it would lose them at the next save, "
                     "so it was not opened. Open its autosave if one is offered, or a backup copy of the map.",
                     echo::path_utf8(path))});
    }
    return Out(std::move(out));
}

Result<std::vector<ScriptGraphText>> read_script_graphs(const std::filesystem::path& path) {
    Result<GraphSection> section = read_graph_section(path);
    if (!section.has_value()) {
        return Result<std::vector<ScriptGraphText>>(std::vector<Diagnostic>(section.diagnostics().begin(), section.diagnostics().end()));
    }
    return Result<std::vector<ScriptGraphText>>(std::move(section.value().graphs));
}

Result<std::string> read_history_cut(const std::filesystem::path& path) {
    using Out = Result<std::string>;
    Result<std::optional<std::vector<u8>>> section = read_section(path, kSectionHistoryCut);
    if (!section.has_value()) return Out(std::vector<Diagnostic>(section.diagnostics().begin(), section.diagnostics().end()));
    if (!section.value()) return Out(std::string());
    ByteReader r(*section.value());
    std::string cut = r.str();
    if (!r.ok()) return Out(std::string());   // a display hint only: an unreadable one is left out
    return Out(std::move(cut));
}

Result<std::vector<MintedEvent>> read_minted_events(const std::filesystem::path& path) {
    using Out = Result<std::vector<MintedEvent>>;
    Result<std::optional<std::vector<u8>>> section = read_section(path, kSectionMintedEvents);
    if (!section.has_value()) return Out(std::vector<Diagnostic>(section.diagnostics().begin(), section.diagnostics().end()));
    if (!section.value()) return Out(std::vector<MintedEvent>{});
    ByteReader r(*section.value());
    const u32 count = r.u32v();
    std::vector<MintedEvent> events;
    if (r.plausible(count, 4 + 8)) {
        events.reserve(count);
        for (u32 i = 0; i < count && r.ok(); ++i) {
            MintedEvent e;
            e.name = r.str();
            e.hash = r.u64v();
            events.push_back(std::move(e));
        }
    }
    if (!r.ok() || !r.exhausted() || events.size() != count) {
        return Out(std::vector<Diagnostic>{
            blocking("PRJ.READ.EVENTS_CORRUPT",
                     "This map file is damaged: the names of the events its scripts listen for can't be read, "
                     "and opening it would lose them at the next save, so it was not opened. Open its autosave if one is offered, or a backup copy of the map.",
                     echo::path_utf8(path))});
    }
    return Out(std::move(events));
}

Result<std::optional<u64>> read_level_script_host(const std::filesystem::path& path) {
    Result<GraphSection> section = read_graph_section(path);
    if (!section.has_value()) {
        return Result<std::optional<u64>>(std::vector<Diagnostic>(section.diagnostics().begin(), section.diagnostics().end()));
    }
    return Result<std::optional<u64>>(section.value().level_script_host);
}

Result<RawProject> read_raw(const std::filesystem::path& path) {
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
    if (!bytes.has_value()) {
        Result<RawProject> failed(std::vector<Diagnostic>{
            blocking("PRJ.READ.NOFILE", "The map file '" + echo::path_utf8(path) + "' could not be read. Check that it exists and that no other program has it open, then open it again.", echo::path_utf8(path))});
        for (const Diagnostic& d : bytes.diagnostics()) failed.add(d);
        return failed;
    }

    ByteReader r(bytes.value());
    for (char c : kMagic) {
        if (r.u8v() != static_cast<u8>(c)) {
            return Result<RawProject>(std::vector<Diagnostic>{
                blocking("PRJ.READ.NOTAPROJECT",
                         "'" + echo::path_utf8(path) + "' is not a map saved by EchoConstruct, so it can't be opened as one. Pick a .emk2 map file.", echo::path_utf8(path))});
        }
    }
    RawProject raw;
    raw.version.major = r.u16v();
    raw.version.minor = r.u16v();
    const u32 sections = r.u32v();
    if (!r.plausible(sections, 4 + 8 + 8)) {
        return Result<RawProject>(std::vector<Diagnostic>{
            blocking("PRJ.READ.TRUNCATED", "This map file is damaged: it ends too early, so it can't be opened. Open its autosave if one is offered, or a backup copy of the map.",
                     echo::path_utf8(path))});
    }

    const std::span<const u8> all = bytes.value();
    std::vector<u8>           journal_bytes;
    for (u32 i = 0; i < sections; ++i) {
        const u32 kind = r.u32v();
        const u64 offset = r.u64v();
        const u64 length = r.u64v();
        if (!r.ok() || offset > all.size() || length > all.size() - offset) {
            return Result<RawProject>(std::vector<Diagnostic>{
                blocking("PRJ.READ.BADSECTION",
                         "This map file is damaged: part of it is missing, so it can't be opened. Open its autosave if one is offered, or a backup copy of the map.",
                         echo::path_utf8(path))});
        }
        const auto from = all.begin() + static_cast<std::ptrdiff_t>(offset);
        const auto to = from + static_cast<std::ptrdiff_t>(length);
        // An unknown section kind is SKIPPED on purpose: that is what lets a newer build add one
        // without making its files unreadable here. An unknown COMMAND kind is different and is
        // reported, because it is a lost undo entry rather than a lost byte range.
        if (kind == kSectionSnapshot) raw.snapshot_bytes.assign(from, to);
        else if (kind == kSectionJournal) journal_bytes.assign(from, to);
    }

    ByteReader j(journal_bytes);
    const u32  count = j.u32v();
    if (j.plausible(count, 4 + 8)) {
        raw.journal.reserve(count);
        for (u32 i = 0; i < count; ++i) {
            JournaledCommand entry;
            entry.kind = j.str();
            entry.payload = j.blob();
            if (!j.ok()) break;
            raw.journal.push_back(std::move(entry));
        }
    }
    raw.assets.root = path.parent_path();

    Result<RawProject> out(std::move(raw));
    if (!j.ok()) {
        // Only undo steps are lost: the document comes from the snapshot, and the entries before the cut replay.
        Diagnostic cut = blocking("PRJ.READ.JOURNAL_TRUNCATED",
                                  "The end of this map's undo history is damaged, so the last undo steps could not be "
                                  "restored. The map itself opened whole.",
                                  echo::path_utf8(path));
        if (!perf::mutant("journal_truncated_refuses")) cut.severity = Severity::Warning;
        out.add(std::move(cut));
    }
    return out;
}

namespace {

// The lights a pre-3.4 project takes from its stored scene body: the fill a fresh import runs, so an opened 3.3
// project and a re-import hold the same lights.
Status migrate_lights(model::Document& doc) {
    model::CommandStack stack(doc);
    Result<std::size_t> filled = codecs::fill_scene_lights(doc, stack);
    Status status(std::vector<Diagnostic>(filled.diagnostics().begin(), filled.diagnostics().end()));
    if (!filled.has_value() && status.ok()) status.add(blocking("PRJ.LIGHTS.MIGRATE", "The lights of this older map could not be read.", {}));
    return status;
}

}  // namespace

SchemaVersion normalised_schema(SchemaVersion v) {
    if (v.major == kOriginSchemaMajor || v.major == kMergeSchemaMajor) v.major = kCurrentSchema.major;
    return v;
}

bool saved_schema_at_least(const std::filesystem::path& project, SchemaVersion threshold) {
    std::ifstream in(project, std::ios::binary);
    std::array<char, 12> head{};
    if (!in.read(head.data(), head.size())) return false;
    if (std::string_view(head.data(), 8) != "EMK2PROJ") return false;
    SchemaVersion saved{};
    std::memcpy(&saved.major, head.data() + 8, 2);
    std::memcpy(&saved.minor, head.data() + 10, 2);
    if (journal::origin_mutant() != journal::OriginMutant::FactsAs4x) saved = normalised_schema(saved);
    return saved.major > threshold.major || (saved.major == threshold.major && saved.minor >= threshold.minor);
}

Result<LoadedProject> migrate_and_parse(RawProject raw) {
    const SchemaVersion read_as = journal::origin_mutant() == journal::OriginMutant::ReaderAs4x
                                      ? raw.version
                                      : normalised_schema(raw.version);   // 4.m holds the 3.m format plus records
    if (raw.version.major > kMergeSchemaMajor) {
        return Result<LoadedProject>(std::vector<Diagnostic>{
            blocking("PRJ.SCHEMA.NEWER",
                     "This map was saved in format " + std::to_string(raw.version.major) + "."
                         + std::to_string(raw.version.minor) + ", which is newer than this version of the editor reads (up to "
                         + std::to_string(kMergeSchemaMajor) + "."
                         + std::to_string(kCurrentSchema.minor)
                         + "). Open it with the newer version of EchoConstruct.",
                     {})});
    }
    // â˜… A SCHEMA OLDER THAN THE ONE THAT CARRIES SETTINGS CANNOT BE MIGRATED, ONLY REFUSED.
    //   There is no name to recover from such a file, and the only thing migration could do is
    //   DEFAULT one â€” which lands on GUARD 1 below with the seed sentinel. A default here is not a
    //   convenience, it is a corrupt project that looks fine, so it is refused by VERSION before it
    //   can reach a parser that would invent a name.
    if (read_as.major < kFirstSchemaWithSettings.major) {
        return Result<LoadedProject>(std::vector<Diagnostic>{
            blocking("PRJ.SCHEMA.NO_SETTINGS",
                     "This map was saved in format " + std::to_string(raw.version.major) + "."
                         + std::to_string(raw.version.minor)
                         + ", before map files recorded the game level they are made from, and that can't be worked out now. "
                           "Import the level again from the game "
                           "and redo your changes there.",
                     {})});
    }
    // â˜…â˜… A SCHEMA THAT ADDRESSED ITS LAYOUT SPECS BY POSITION CANNOT BE MIGRATED, ONLY REFUSED.
    //    See `kFirstSchemaWithNamedSpecs`: a 1.x file stores roster ORDINALS and carries no record
    //    of which roster generation minted them, so reinterpreting them means choosing a generation
    //    by guess. The failure that would produce is the worst shape this project has: every body
    //    silently attributed to a different type, inside a file the user trusts completely and
    //    cannot inspect. A refusal that names the reason is the only honest outcome.
    if (read_as.major < kFirstSchemaWithNamedSpecs.major) {
        return Result<LoadedProject>(std::vector<Diagnostic>{
            blocking("PRJ.SCHEMA.POSITIONAL_SPEC",
                     "This map was saved in format " + std::to_string(raw.version.major) + "."
                         + std::to_string(raw.version.minor)
                         + ", which stored some of its contents in a way this version can no longer read safely. "
                           "Guessing could damage the map, "
                           "so it was not opened. "
                           "Import the level again from the game "
                           "and redo your changes there."
                           "",
                     {})});
    }
    // Schema 2.0 names its specs, so there is nothing older left to migrate FROM. When 3.0 lands,
    // an upgrade from 2.x goes here, operating on `snapshot_bytes` â€” which is why RawProject is
    // bytes plus a version rather than a parsed Document (`14` Â§4).

    Result<Snapshot> snapshot = read_snapshot(raw.snapshot_bytes);
    Result<LoadedProject> out;
    for (const Diagnostic& d : snapshot.diagnostics()) out.add(d);
    if (!snapshot.has_value()) {
        if (out.ok()) {
            out.add(blocking("PRJ.SNAPSHOT.UNREADABLE", "This map file is damaged, so it can't be opened. Open its autosave if one is offered, or a backup copy of the map.", {}));
        }
        return out;
    }

    LoadedProject loaded;
    loaded.doc = std::move(snapshot.value().doc);
    // G9 (plan Â§4.2a, audit F3): a snapshot older than SE-R's section carries no scene_node, so each live
    // actor whose node is in the stored scene body gets it here, as the importer derives it. It also runs on
    // a 3.2 snapshot: a project imported before the importer's own fill saved the section with no nodes,
    // and only actors still lacking one are touched. From 3.3 a node-less actor was made so by an edit
    // (every 3.3 import fills), and refilling it would undo that edit on every open. A failure is not a
    // refusal to open: export's guard (SCN.GRAPH.NO_SOURCE) refuses the unmigrated scene, and the user can
    // still re-import.
    const bool absence_is_an_edit = read_as.major > kFirstSchemaKeepingNodeAbsence.major
                                    || (read_as.major == kFirstSchemaKeepingNodeAbsence.major
                                        && read_as.minor >= kFirstSchemaKeepingNodeAbsence.minor);
    if (!absence_is_an_edit) {
        Result<std::size_t> migrated = migrate_scene_nodes(loaded.doc, raw.journal);
        if (migrated.has_value()) {
            for (const Diagnostic& d : migrated.diagnostics()) out.add(d);
        } else {
            std::string reason;
            for (const Diagnostic& d : migrated.diagnostics()) reason += (reason.empty() ? "" : "; ") + d.code + ": " + d.message;
            out.add(Diagnostic{Severity::Warning, "SCN.NODE.MIGRATE_FAILED",
                               "this project's scene nodes could not be derived from "
                               "the stored scene body (" + reason + "). Export will refuse its scene until the level is "
                               "re-imported.", {}, {}});
        }
    }
    // Schema 3.4: a snapshot without the lights section was written before Document::lights existed, so the
    // lights come once from the stored scene body, as a fresh import takes them. A failure refuses the open:
    // opening with no lights would export the level without its lights and save it that way for good.
    const bool writes_lights = read_as.major > kFirstSchemaWithLights.major
                               || (read_as.major == kFirstSchemaWithLights.major
                                   && read_as.minor >= kFirstSchemaWithLights.minor);
    if (writes_lights && !snapshot.value().lights_section) {
        return Result<LoadedProject>(std::vector<Diagnostic>{
            blocking("PRJ.SNAPSHOT.LIGHTS", "This map file is damaged: its lights are missing, so it was not opened. "
                                            "Open its autosave if one is offered, or a backup copy of the map.", {})});
    }
    if (!snapshot.value().lights_section && loaded.doc.lights.empty()) {
        Status migrated = migrate_lights(loaded.doc);
        if (!migrated.ok()) {
            std::vector<Diagnostic> refusal(migrated.diagnostics().begin(), migrated.diagnostics().end());
            std::string reason;
            for (const Diagnostic& d : refusal) reason += (reason.empty() ? "" : "; ") + d.code + ": " + d.message;
            refusal.push_back(blocking("PRJ.LIGHTS.MIGRATE",
                                       "This map was saved by an older version of the editor, and its lights could not "
                                       "be read (" + reason + "). Opening it would drop every light, so it was not opened. "
                                       "The map file is unchanged; copy details and report it.",
                                       {}));
            return Result<LoadedProject>(std::move(refusal));
        }
    }
    if (const std::vector<std::string> demoted = keep_one_sun(loaded.doc); !demoted.empty()) {
        std::string names;
        for (const std::string& name : demoted) names += (names.empty() ? "'" : ", '") + name + "'";
        out.add({Severity::Warning, "LIGHT.SUN_COUNT",
                 "This map had " + std::to_string(demoted.size() + 1) + " suns and a level has one: the first in the light "
                     "list stays the sun, and " + names + (demoted.size() == 1 ? " is" : " are") + " now plain directional "
                     "light" + (demoted.size() == 1 ? "" : "s") + ". This is not an undo step; save to keep the change.",
                 {}, {}});
    }
    // A light that breaks the rules (LIGHT.INERT and the rest) does not stop the open; export refuses it.
    for (Diagnostic d : check_lights_at_open(loaded.doc)) {
        d.severity = Severity::Warning;
        out.add(std::move(d));
    }

    loaded.settings = std::move(snapshot.value().settings);
    loaded.journal = std::move(raw.journal);
    loaded.assets = std::move(raw.assets);

    // â˜…â˜… THE IDENTITY IS RE-MINTED FROM THE NAME, HERE, AND NOWHERE ELSE (D-29) â€” BUT ONLY AFTER
    //    THE NAME HAS EARNED IT. `IdentityFactory::mint` is TOTAL: it returns a well-formed token
    //    for any string and cannot fail. So every route that reaches it with a name we cannot
    //    honour produces bytes that are silently wrong instead of an error, and the firewall that
    //    makes a token unreadable also makes a WRONG one undetectable by inspection. Each guard
    //    below closes one such route.
    //
    // â˜… GUARD 1 â€” THE EMPTY NAME, THE SHARPEST OF THE THREE.
    //   `rad_hash("")` returns the seed 0xFFFFFFFFFFFFFFFF unchanged: the loop never executes
    //   (src/foundation/primitives.cpp; tests/wave1_main.cpp asserts it). That value is NOT zero,
    //   so `LevelToken::is_null()` does not catch it â€” and it is this format's own "unset" sentinel.
    //   Defaulting a missing name would therefore stamp 17,664 bytes with the sentinel and look
    //   like a clean load. Refuse and ask; never default.
    if (loaded.settings.level_name.empty()) {
        return Result<LoadedProject>(std::vector<Diagnostic>{
            blocking("PRJ.IDENTITY.NO_NAME",
                     "This map file does not record which game level it is, so it can't be opened: "
                     "guessing would make every export point at the wrong level. "
                     "Import the level again from the game "
                     "and redo your changes there."
                     "",
                     {})});
    }

    // â˜… GUARD 2 â€” A PARENT THAT NO LONGER RESOLVES. `mint()` succeeds on a stale parent name just
    //   as readily, and the engine's identity law is unforgiving: if the parent link drifts,
    //   `CreateComponentSystems` SILENTLY NEVER RUNS â€” no crash, no message, the level simply does
    //   nothing, and no offline check sees it. So the parent is validated against SR-MAP-ROSTER
    //   BEFORE it is minted. That check does not belong in `mint()`: mint is a hash and should not
    //   know about rosters. THE BOUNDARY THAT OWNS THE CONTEXT OWNS THE CHECK, and this one holds
    //   the roster.
    if (loaded.settings.parent_level_name.has_value()) {
        const std::string& parent = *loaded.settings.parent_level_name;
        if (!roster_installed_flag) {
            return Result<LoadedProject>(std::vector<Diagnostic>{
                blocking("PRJ.IDENTITY.NO_ROSTER",
                         "This map is made from the game level '" + parent
                             + "', and the editor's own list of game levels is missing, so that can't be checked and the map was not opened. "
                               "Reinstall or repair EchoConstruct, "
                               "then open the map again.",
                         parent)});
        }
        const std::vector<RosterEntry>& roster = roster_store();
        const bool known = std::any_of(roster.begin(), roster.end(),
                                       [&](const RosterEntry& e) { return e.name == parent; });
        if (!known) {
            return Result<LoadedProject>(std::vector<Diagnostic>{
                blocking("PRJ.IDENTITY.UNKNOWN_PARENT",
                         "This map is made from the game level '" + parent
                             + "', which is not in the editor's own list of game levels, so it can't be opened: "
                               "the game would load it with its objects not working. "
                               "Update or repair EchoConstruct so its list includes that level.",
                         parent)});
        }
    }

    loaded.doc.identity.self = IdentityFactory::mint(loaded.settings.level_name);
    loaded.doc.identity.parent = loaded.settings.parent_level_name
                                     ? IdentityFactory::mint(*loaded.settings.parent_level_name)
                                     : IdentityFactory::null_token();

    Result<LoadedProject> result(std::move(loaded));
    for (const Diagnostic& d : out.diagnostics()) result.add(d);
    return result;
}

Result<LoadedProject> load(const std::filesystem::path& path) {
    Result<RawProject> raw = read_raw(path);
    if (!raw.has_value()) {
        Result<LoadedProject> failed(std::vector<Diagnostic>(raw.diagnostics().begin(),
                                                             raw.diagnostics().end()));
        return failed;
    }
    Result<LoadedProject> parsed = migrate_and_parse(std::move(raw.value()));
    for (const Diagnostic& d : raw.diagnostics()) parsed.add(d);
    if (parsed.has_value()) {
        codecs::repair_zero_transform_references(parsed.value().doc);
        Result<std::optional<std::vector<u8>>> base = read_section(path, kSectionJournalBase);
        if (base.has_value() && base.value().has_value()) {
            JournaledCommand marker;
            marker.kind = std::string(kJournalBaseEntry);
            marker.payload = std::move(*base.value());
            parsed.value().journal.push_back(std::move(marker));
        }
    }
    if (parsed.has_value()) codecs::repair_net_id_dependency(parsed.value().doc);
    return parsed;
}

// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
// Autosave
// â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
std::filesystem::path autosave_path_for(const std::filesystem::path& project) {
    return std::filesystem::path(project) += ".autosave";
}

Status write_autosave(const model::Document& doc, const ProjectSettings& settings,
                      std::span<const JournaledCommand> history, const model::CarriedSet& carried,
                      std::span<const ScriptGraphText> graphs, const std::filesystem::path& project,
                      std::optional<u64> level_script_host, std::string_view derived_lighting, std::string_view history_cut,
                      std::span<const MintedEvent> minted_events) {
    return write_file(autosave_path_for(project), doc, settings, history, carried, graphs, level_script_host, derived_lighting,
                      history_cut, minted_events);
}

Status write_autosave(const model::Document& doc, const ProjectSettings& settings,
                      std::span<const JournaledCommand> history, const model::CarriedSet& carried,
                      std::span<const ScriptGraphText> graphs, const std::filesystem::path& project,
                      std::optional<u64> level_script_host, const std::function<void(std::ostream&)>& derived_lighting,
                      std::string_view history_cut, std::span<const MintedEvent> minted_events) {
    return write_file(autosave_path_for(project), doc, settings, history, carried, graphs, level_script_host, {},
                      lighting_writer(derived_lighting), history_cut, minted_events);
}

// â”€â”€ Parked grab rows â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
constexpr u8 kParkedRowsVersion = 1;

std::optional<std::vector<u8>> encode_parked_rows(const ParkedRows& parked) {
    ByteWriter w;
    w.u8v(kParkedRowsVersion);
    w.u64v(static_cast<u64>(parked.owner));
    w.u32v(static_cast<u32>(parked.rows.size()));
    for (const model::ComponentInstance& comp : parked.rows) write_component(w, comp);
    w.u32v(static_cast<u32>(parked.tables.size()));
    for (const ParkedTable& t : parked.tables) {
        w.u32v(static_cast<u32>(t.state.kind));
        w.u64v(static_cast<u64>(t.state.name));
        w.boolv(t.withdrawn);
        w.u64v(t.space_key);
        w.u64v(static_cast<u64>(t.space_at));
        if (!write_any_fragment(w, t.state.body)) return std::nullopt;
    }
    return w.take();
}

std::optional<ParkedRows> decode_parked_rows(std::span<const u8> bytes) {
    ByteReader r(bytes);
    if (r.u8v() != kParkedRowsVersion) return std::nullopt;
    ParkedRows parked;
    parked.owner = static_cast<ActorNameHash>(r.u64v());
    const u32 rows = r.u32v();
    if (!r.plausible(rows, 8 + 8 + 4)) return std::nullopt;
    parked.rows.resize(rows);
    for (model::ComponentInstance& comp : parked.rows) {
        if (!read_component(r, comp)) return std::nullopt;
    }
    const u32 tables = r.u32v();
    if (!r.plausible(tables, 4 + 8 + 1 + 8 + 8 + 1)) return std::nullopt;
    parked.tables.resize(tables);
    for (ParkedTable& t : parked.tables) {
        t.state.kind = static_cast<model::ResourceKind>(r.u32v());
        t.state.name = static_cast<ResourceNameHash>(r.u64v());
        t.withdrawn = r.boolv();
        t.space_key = r.u64v();
        t.space_at = static_cast<std::size_t>(r.u64v());
        if (!read_fragment(r, t.state.body)) return std::nullopt;
    }
    if (!r.ok() || !r.exhausted()) return std::nullopt;
    return parked;
}

JournaledCommand journal_base_entry(const model::Document& doc, std::span<const JournaledCommand> journal) {
    JournaledCommand entry;
    entry.kind = std::string(kJournalBaseEntry);
    entry.payload = journal_base_bytes(doc, journal);
    return entry;
}

Result<std::vector<BoundEntry>> bind_history(const LoadedProject& loaded, model::Document& doc, model::CommandStack& stack,
                                             const std::function<void(model::DocumentEditor&)>& open_repairs) {
    if (open_repairs) open_repairs(stack.editor());

    std::vector<Diagnostic> diags;
    const auto warn = [&](const char* code, std::string message) {
        diags.push_back({Severity::Warning, code, std::move(message), {}, {}});
    };
    const JournaledCommand* base_entry = nullptr;
    for (const JournaledCommand& entry : loaded.journal)
        if (entry.kind == kJournalBaseEntry) base_entry = &entry;
    const std::vector<const JournaledCommand*>  journal = history_entries(loaded.journal);
    const std::vector<std::vector<BodyTouch>> touches = journal_touches(journal);

    std::size_t first = 0;   // entries before `first` are cut
    const auto newest_touching = [&](const BaseResource& base, std::optional<u32> field) -> std::optional<std::size_t> {
        for (std::size_t i = journal.size(); i-- > 0;) {
            for (const BodyTouch& t : touches[i]) {
                if (t.native && t.kind == base.kind && t.name == base.name
                    && (!field || std::ranges::binary_search(t.fields, *field)))
                    return i;
            }
        }
        return std::nullopt;
    };
    if (std::ranges::any_of(touches, holds_native) && !perf::mutant("skip_base_fingerprint")) {
        const std::optional<std::vector<BaseResource>> saved =
            base_entry != nullptr ? decode_journal_base(*base_entry) : std::nullopt;
        if (!saved) {
            for (std::size_t i = journal.size(); i-- > 0;) {
                if (holds_native(touches[i])) {
                    first = i + 1;
                    break;
                }
            }
            warn("PRJ.JOURNAL.BASE_MISSING",
                 "this project's history holds native table edits but no record of the tables they were saved against, "
                 "so those edits and everything older were dropped from undo");
        } else {
            for (const BaseResource& now : journal_base(doc, touches)) {
                const auto was = std::ranges::find_if(*saved, [&](const BaseResource& b) { return b.kind == now.kind && b.name == now.name; });
                std::optional<std::size_t> cut;
                if (was == saved->end() || was->list_hash != now.list_hash) {
                    cut = newest_touching(now, std::nullopt);
                } else {
                    for (const BaseField& f : now.fields) {
                        const auto old = std::ranges::find_if(was->fields, [&](const BaseField& o) { return o.id == f.id; });
                        if (old != was->fields.end() && old->size == f.size && old->hash == f.hash) continue;
                        const std::optional<std::size_t> at = newest_touching(now, f.id);
                        if (at && (!cut || *at > *cut)) cut = at;
                    }
                }
                if (cut) first = std::max(first, *cut + 1);
            }
            if (first > 0)
                warn("PRJ.JOURNAL.BASE_CHANGED",
                     std::to_string(first) + " older history entries were dropped: a table they edit changed since the "
                         "save, so undoing them would not be exact");
        }
    }

    std::vector<BoundEntry>  bound;
    std::vector<std::size_t> source;   // bound[k] came from journal[source[k]]
    std::vector<std::string> skipped;
    for (std::size_t i = first; i < journal.size(); ++i) {
        const JournaledCommand& entry = *journal[i];
        Result<AuthoredCommand> command = rebind_into(entry, doc);
        if (!command.has_value() || !command.value().command) {
            // The map comes from the snapshot and is whole; only this undo step is lost, so its refusal is a note.
            for (Diagnostic d : command.diagnostics()) {
                d.severity = Severity::Info;
                diags.push_back(std::move(d));
            }
            skipped.push_back(entry.kind);
            if (perf::mutant("journal_all_or_nothing")) {
                bound.clear();
                source.clear();
                break;
            }
            if (!bound.empty() && !perf::mutant("keep_older_on_failed_rebind")) {
                warn("PRJ.JOURNAL.HISTORY_DROPPED",
                     std::to_string(bound.size()) + " older history entries were dropped with an entry that does not "
                         "rebind, so undo never crosses the gap");
                bound.clear();
                source.clear();
            }
            continue;
        }
        // A journal from before compact table edits rebinds to the compact form; keeping that entry shrinks
        // the history in memory and in the next save, with every step still undoable.
        const JournaledCommand& rebound = command.value().entry;
        const bool  compacted = rebound.kind == entry.kind && rebound.payload.size() < entry.payload.size();
        std::string label = command.value().command->label();
        bound.push_back({compacted ? rebound : entry, std::move(command.value().command), std::move(label)});
        source.push_back(i);
    }

    // Tokens newest to oldest: per key the newest entry's `after` is the live generation, and each entry's
    // fresh `before` is the next older entry's `after`.
    using Key = model::CommandStack::ResourceKey;
    std::vector<std::pair<Key, u64>> expected;
    for (std::size_t k = bound.size(); k-- > 0;) {
        std::vector<model::CommandStack::GenLink> links;
        for (const BodyTouch& t : touches[source[k]]) {
            const Key  key{t.kind, t.name};
            const auto link = std::ranges::find_if(links, [&](const auto& l) { return l.key == key; });
            if (link != links.end()) link->checked = link->checked || t.native;
            else links.push_back({key, 0, 0, t.native});
        }
        for (model::CommandStack::GenLink& link : links) {
            auto e = std::ranges::find_if(expected, [&](const auto& x) { return x.first == link.key; });
            if (e == expected.end()) {
                expected.emplace_back(link.key, stack.resource_generation(link.key));
                e = expected.end() - 1;
            }
            link.after = e->second;
            link.before = stack.mint_generation();
            e->second = link.before;
        }
        stack.set_rebound_generations(bound[k].command.get(), std::move(links));
    }

    if (!skipped.empty()) {
        std::string kinds;
        for (const std::string& kind : skipped) kinds += (kinds.empty() ? "" : ", ") + kind;
        warn("PRJ.JOURNAL.ENTRIES_SKIPPED",
             "The map opened whole. " + std::to_string(skipped.size()) + " undo step(s) could not be restored and were left out ("
                 + kinds + "); the " + std::to_string(bound.size()) + " step(s) after them can still be undone.");
    }
    Result<std::vector<BoundEntry>> out(std::move(bound));
    for (const Diagnostic& d : diags) out.add(d);
    return out;
}

}  // namespace echo::persist
