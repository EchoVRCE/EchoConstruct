#pragma once

// CShapeList: the +872 CMemBlock of CGSceneResourceWin10, the table CModelCS::RefPointIndex and the
// other RefPoint* calls search with CShapeList::IndexOfName. Layout and evidence:
// our notes.
//
// The block is a self-relative CDynStruct: every pointer is an i64 offset from its own address, and
// every item starts with an offset to its type record in the block's type table. The decoder keeps
// what cannot be derived (types, shape rows, object payloads, the order of equal names) and the
// encoder lays out and points everything else, so an edit cannot leave a stale offset. A block the
// model cannot reproduce byte for byte is refused, never carried.

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/codecs/shape_list_entry.hpp>

namespace echo::codecs {

struct ShapeListType {             // one 24-byte CDynStruct type record
    u64                symbol{};
    u64                hash{};
    std::optional<u32> parent;     // index of the parent record; none on the root type
};

struct ShapeList {
    bool absent{};                 // the scene stores a zero-byte block (shipped data does): no types, no list
    std::vector<ShapeListType> types;
    u64  root_type{};              // type symbols of the block's own items
    u64  types_header{};
    u64  types_element{};
    u64  list_header{};
    bool populated{};              // false: the list has no slots and no shapes
    u64  objects_header{};
    std::optional<u64> splines_header;   // the second object pool, present only where splines are
    u64  refs_header{};
    u64  refs_element{};
    u64  names_header{};
    u64  names_element{};
    std::vector<ShapeListEntry> shapes;  // CShapeRef order: position == shape index
};

// Refuses a variant it does not model (FMT.SHAPELIST.LAYOUT), a pointer to no type record
// (FMT.SHAPELIST.TYPE), an IndexOfName table that is unsorted, does not give every shape exactly its
// two names, or points elsewhere (FMT.SHAPELIST.INDEX), and anything else the model would not write
// back byte for byte (FMT.SHAPELIST.NONCANONICAL). Both directions refuse two shapes with one key
// (FMT.SHAPELIST.DUPLICATE_KEY) and a kind outside 0..4 (FMT.SHAPELIST.KIND), naming the shape.
Result<ShapeList>       decode_shape_list(std::span<const u8> block);
Result<std::vector<u8>> encode_shape_list(const ShapeList&);

// CShapeList::IndexOfName on the list as it would be encoded: a signed binary search of the name
// rows. With several rows under one name it returns the row the engine's search lands on.
std::optional<std::size_t> shape_index_of_name(const ShapeList&, u64 name);

struct RemovedShape {
    std::size_t    index{};        // its shape index before the removal
    ShapeListEntry entry;
};

// Removes every shape whose key is listed; later shapes move down. Returned in index order, so
// re-inserting each at its `index` in that order restores the list.
std::vector<RemovedShape> remove_shapes(ShapeList&, std::span<const u64> keys);

// Inserts the entries at shape index `at` (== size appends); later shapes move up. Refuses an index
// past the end, an object type the list has no record for, a spline where the list has no spline
// pool, a malformed spline, a key already in the list, and an unpopulated list.
std::vector<Diagnostic> insert_shapes(ShapeList&, std::size_t at, std::span<const ShapeListEntry> entries);

// Gives `list` what `entries` need and it lacks: the object, CShapeRef and name pools of a populated list, a
// spline pool for a spline, and the type record (with its parent chain) of every type symbol they name. The
// records and pool types are the stock ones: every stock +872 lists them alike (26 distinct records over
// 1256 files of both corpora, no symbol with two hashes or parents). A level built from a template with no
// shapes, or with no splines, can then take a kit's shapes. Nothing changes when `entries` is empty, and a
// symbol outside the stock records is left for insert_shapes to refuse (SHAPELIST.TYPE_ABSENT).
void provide_stock_types(ShapeList&, std::span<const ShapeListEntry> entries);

}  // namespace echo::codecs
