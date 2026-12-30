#pragma once

// The base snapshot: a Document as bytes, and back.
//
// ★ WRITTEN IN CANONICAL ORDER, NEVER INSERTION ORDER. `03` §2.3 derives canonical order from
//   CONTENT, so writing it that way makes the file a function of what the Document MEANS rather
//   than of the sequence of edits that produced it. Two Documents that are `field_equal` produce
//   byte-identical snapshots — which is what lets a save be compared rather than trusted.
//
// ★ PARENTS ARE STORED AS AN INDEX INTO THAT ORDER, NEVER AS AN ActorId. Ids are allocation
//   artifacts (`14` §0); a file keyed on one breaks the moment the loader mints them differently.

#include "bytes.hpp"

#include <echo/document-model/command_stack.hpp>

#include <unordered_map>

namespace echo::persist {

Result<std::vector<u8>> write_snapshot(const model::Document&, const ProjectSettings&);

// The parsed snapshot. `settings` is separate because the identity is re-minted from the NAME by
// the caller — this layer never handles a LevelToken.
struct Snapshot {
    model::Document doc;
    ProjectSettings settings;
    bool            scene_section{};   // schema 3.2 (SE-R): the actors' scene carriage was read, so no G9 migration
    bool            lights_section{};  // schema 3.4: Document::lights was read, so no light migration
};

// ★ EVERY FIELD IS RE-VALIDATED, BECAUSE A PROJECT FILE IS UNTRUSTED INPUT: written by a previous
//   version of this program, or by a disk that lied, and the user will trust it completely. The
//   document is rebuilt through `DocumentEditor` — the same single write path an import uses — so
//   a file cannot install a Document that the model's own laws would have rejected.
Result<Snapshot> read_snapshot(std::span<const u8>);

// One component field's value in the snapshot's format.
void write_snapshot_value(ByteWriter&, const model::FieldValue&);
bool read_snapshot_value(ByteReader&, model::FieldValue&);

// One resource body in the snapshot's format. References (a mesh's submesh materials, a material's
// texture bindings) are written by NAME through `names` (resource id -> name); reading gives the
// body with those references unset and their names in `refs`, in order, for the caller to resolve.
Status write_resource_body(ByteWriter&, const model::Resource&, const std::unordered_map<u32, u64>& names);
bool   read_resource_body(ByteReader&, model::ResourceKind, model::ModelFragment&, std::vector<u64>& refs);

// The resources a body references, in the order its written form names them (and `refs` above lists them):
// a mesh's submesh materials then its split_root; a material's binding textures; a material edit's textures.
std::vector<ResourceId> body_refs(const model::ModelFragment&);
void                    set_body_refs(model::ModelFragment&, std::span<const ResourceId>);

}  // namespace echo::persist
