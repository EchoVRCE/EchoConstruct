#pragma once
// FROMSCRATCH SEAMS-1b, OWNED BY SHP-872: one +872 CShapeList entry and its freestanding byte form
// (audit C3). The two structs are SHP-872's, copied verbatim from
// fs-shp872 @cf052d85 shape_list.hpp; at SHP-872's merge its shape_list.hpp includes this header and drops
// its own copies (an edit to SHP-872's own file). GLR (lift_actor_shapes), SE-R (the snapshot) and SHP-872
// (emit_shape_list) all use exactly this pair; nobody else defines an entry format.
//
// THE BYTE FORMAT (model::SceneShape::shape_list_entry; little-endian, no padding):
//   u32 version = 1
//   u64 key, u64 names, u32 kind, u64 object_type, u32 key_tie, u32 names_tie
//   u32 object_size, then object_size bytes of `object`
//   u32 array_count, then per spline array: u64 header_type, u64 element_type, u16 stride, u16 count,
//       stride * count bytes of `rows`
// An EMPTY byte vector means "no entry": the shape has no +872 record yet, and emit_shape_list derives one
// from the geometry (or refuses). It is never an encoding of a default entry.
// decode refuses SHP.ENTRY.FORMAT on: a wrong version, a short or trailing byte, rows.size() != stride *
// count, or an empty input (callers test empty first). encode(decode(b)) == b and decode(encode(e)) == e.
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

struct ShapeListArray {            // an array item inside a spline object
    u64             header_type{}; // type symbols
    u64             element_type{};
    u16             stride{};
    u16             count{};
    std::vector<u8> rows;          // stride * count bytes
};

struct ShapeListEntry {            // one shape: its CShapeRef row, its object and its two name rows
    u64             key{};         // the shape's own name; IndexOfName finds the shape under it
    u64             names{};       // CShapeRef +0, shared by alike shapes; IndexOfName finds it too
    u32             kind{};        // CShapeRef +16: 0 point, 1 transform (Transform() reads it), 2 spline, 3, 4 box
    u64             object_type{}; // type symbol of the object the row points at
    std::vector<u8> object;        // the object payload; for a spline, the 16 bytes before its arrays
    std::vector<ShapeListArray> spline_arrays;  // kind 2 only
    u32             key_tie{};     // order among name rows with an equal key (the stored order is
    u32             names_tie{};   // the engine's and cannot be derived; a donor's carries over)
};

Result<std::vector<u8>> encode_shape_list_entry(const ShapeListEntry&);
Result<ShapeListEntry>  decode_shape_list_entry(std::span<const u8> bytes);

}  // namespace echo::codecs
