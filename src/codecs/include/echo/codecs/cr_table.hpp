#pragma once

// The CR component-table codec: ONE decoder and ONE encoder for every type in the registry's
// layout table (03 §1 — all per-type knowledge is registry data, never a per-type class).
//
// The model this produces is what 03 §3 describes: rows become COMPONENT INSTANCES on ACTORS. The
// row's SLookup.name is the instance name, its SLookup.actornodeid names the owning actor, and
// everything else is a typed field. Where a file lays the same record out twice — SProperties and
// the runtime split — the decoder proves the two copies agree and keeps ONE (03 §4.0), so a model
// that could emit a structurally valid but semantically inconsistent file is unrepresentable.
//
// This header names `registry::CrLayout`, so only `codecs` itself and out-of-tree harnesses include
// it. The assembler's view is `emitters.hpp`, which names no registry type.

#include <echo/codecs/tables.hpp>
#include <echo/spec-registry/registry.hpp>

namespace echo::codecs {

Result<CrTable>         decode_cr_table(const registry::CrLayout&, std::span<const u8>);
Result<std::vector<u8>> author_cr_table(const registry::CrLayout&, const CrTable&);

// A record with no rows in any of its nested tables, in the walk order `author_cr_table` reads.
// A record is complete or it is not a record, so a NEW component instance starts with this rather
// than with a tail the author is expected to remember to build.
void append_empty_tail(const registry::CrLayout&,
                       std::vector<std::pair<FieldId, model::FieldValue>>&);

// The per-table descriptor state, carried in the Document as an Opaque resource so that a re-author
// does not have to invent it. Round-trips through OpaqueRawFields with sequential ids.
model::OpaqueBody table_meta_to_body(const registry::CrLayout&, const CrTable&, SpecId layout);
Result<CrTable>   table_meta_from_body(const registry::CrLayout&, const model::OpaqueBody&);

// True when `body` is exactly what table_meta_to_body writes for its own decode: sequential ids, the
// meta words as U64 with alignment and flags inside u32, every state value at its kind's width, and
// `layout_spec`. Only such a body lets an edit of a few of its words equal a decode, change, re-encode.
bool is_canonical_table_state(const registry::CrLayout&, const model::OpaqueBody&, SpecId layout_spec);

// One Independent slot's rows inside a canonical table-state body (field indices).
struct IndependentSpan {
    std::size_t slot{};             // into layout.slots
    std::size_t header{};           // the row count; the descriptor capacity is the next field
    std::size_t first_row{};
    u64         rows{};
    std::size_t fields_per_row{};
};
// The Independent slots in slot order. Nullopt when an Independent element has a tail (the pool rewrite
// refuses those) or the stream does not end with the last slot.
std::optional<std::vector<IndependentSpan>> independent_spans(const registry::CrLayout&, const model::OpaqueBody&);

// The rows of each Independent slot in the carried table state, in slot order, each row its
// element's leaf values. `with_independent_rows` replaces them and keeps each slot dense.
using IndependentRows = std::vector<std::vector<model::FieldValue>>;
Result<std::vector<IndependentRows>> independent_rows(const registry::CrLayout&, const CrTable&);
Result<CrTable> with_independent_rows(const registry::CrLayout&, CrTable, std::span<const IndependentRows>);

}  // namespace echo::codecs
