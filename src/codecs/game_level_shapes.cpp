// The CGameLevelResource codec, its shape list writer and the shape
// transplant (FROMSCRATCH_PLAN §4.2a; evidence in our notes).
#include <echo/codecs/game_level_shapes.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_graph.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/shape_list.hpp>
#include <echo/document-model/document.hpp>
#include <echo/codecs/tables.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <iterator>
#include <vector>

namespace echo::codecs {
namespace {

constexpr std::size_t kHeaderSize = 1400;
constexpr std::size_t kArrayHeaderSize = 56;
constexpr u32 kSymbolTableOffset[4] = {48, 112, 168, 224};
constexpr u32 kShapeArrayBase[kShapeArrayCount] = {280, 464, 648, 832, 1016, 1200};
constexpr u32 kMap1Offset = 64;
constexpr u32 kRowsOffset = 128;
constexpr u32 kRowStride[kShapeArrayCount] = {12, 32, 16, 40, 232, 136};
constexpr u32 kRowAlign[kShapeArrayCount] = {4, 4, 4, 4, 8, 8};
constexpr std::size_t kSplineArray = 4;
constexpr std::size_t kConvexArray = 5;
constexpr u32 kSplineArrayOffset[4] = {0, 56, 112, 168};   // knots, control points, samples, derivatives
constexpr u32 kSplineArrayStride[4] = {4, 12, 12, 12};
constexpr u32 kSplineDegreeOffset = 224;
constexpr u32 kSplineFormOffset = 228;
constexpr u32 kConvexMiddleOffset = 56;
constexpr u32 kConvexPointsOffset = 80;
constexpr u32 kNestedAlign = 4;
constexpr u64 kStructArrayWord32 = 32;   // header +32 of an array in the struct; nested headers hold 0

const char* const kArrayName[kShapeArrayCount] = {"point", "line", "sphere", "box", "spline", "convex"};

template <class T>
T load(std::span<const u8> bytes, std::size_t offset) {
    T v;
    std::memcpy(&v, bytes.data() + offset, sizeof v);
    return v;
}
template <class T>
void store(std::vector<u8>& out, std::size_t offset, T v) {
    std::memcpy(out.data() + offset, &v, sizeof v);
}
bool signed_less(u64 a, u64 b) { return static_cast<i64>(a) < static_cast<i64>(b); }
// Map order: signed key, then index (equal map1 symbols sit in index order on every stock map).
bool row_less(const GameLevelShapeRow& x, const GameLevelShapeRow& y) {
    return x.key != y.key ? signed_less(x.key, y.key) : x.index < y.index;
}
// map1 symbols are shared; inside an equal-key run the engine's order is carried (map1_position), and shapes
// without one follow by index.
bool map1_less(const ShapeRef* x, const ShapeRef* y) {
    if (x->map1_key != y->map1_key) return signed_less(x->map1_key, y->map1_key);
    if (x->map1_position.has_value() != y->map1_position.has_value()) return x->map1_position.has_value();
    if (x->map1_position != y->map1_position) return *x->map1_position < *y->map1_position;
    return x->index < y->index;
}
std::string hex(u64 v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}
Diagnostic blocking(const char* code, std::string message) {
    return Diagnostic{Severity::Blocking, code, std::move(message), "CGameLevelResourceWin10", {}};
}

// The attach stream: each array's elements at the next position aligned to the element alignment
// (CBinaryStreamInspectorAttach), nothing for an empty array.
class AttachReader {
public:
    explicit AttachReader(std::span<const u8> file) : file_(file) {}

    bool failed() const { return !error_.empty(); }
    const std::string& error() const { return error_; }
    std::size_t position() const { return pos_; }

    // The array header at `at` holds the attach form: no pointer, allocator or alignment, flags 1,
    // capacity == count, byte size == count * stride. Returns the count (0 after a failure).
    u64 header(std::size_t at, u32 stride, bool nested) {
        if (failed()) return 0;
        const u64 count = load<u64>(file_, at + 48);
        if (count > file_.size() / stride) return fail(at, "a count past the end of the file");
        const bool canonical = load<u64>(file_, at) == 0 && load<u64>(file_, at + 8) == count * stride &&
                               load<u64>(file_, at + 16) == 0 && load<u32>(file_, at + 24) == 0 &&
                               load<u32>(file_, at + 28) == 1 &&
                               load<u64>(file_, at + 32) == (nested ? 0 : kStructArrayWord32) &&
                               load<u64>(file_, at + 40) == count;
        if (!canonical) return fail(at, "a header field outside the attach form");
        return count;
    }

    // Returns the file offset of the elements.
    std::size_t elements(u64 count, u32 stride, u32 align) {
        if (failed() || count == 0) return pos_;
        const std::size_t start = (pos_ + align - 1) / align * align;
        if (start > file_.size() || count * stride > file_.size() - start) {
            fail(pos_, "elements past the end of the file");
            return pos_;
        }
        for (std::size_t i = pos_; i < start; ++i)
            if (file_[i] != 0) {
                fail(i, "non-zero padding");
                return pos_;
            }
        pos_ = start + static_cast<std::size_t>(count * stride);
        return start;
    }

    std::vector<u8> array_bytes(std::size_t header_at, u32 stride, u32 align, bool nested) {
        const u64 count = header(header_at, stride, nested);
        const std::size_t start = elements(count, stride, align);
        if (failed() || count == 0) return {};
        const auto bytes = file_.subspan(start, static_cast<std::size_t>(count * stride));
        return {bytes.begin(), bytes.end()};
    }

    template <class Row>
    std::vector<Row> array_rows(std::size_t header_at, u32 align) {
        const std::vector<u8> bytes = array_bytes(header_at, sizeof(Row), align, false);
        std::vector<Row> rows(bytes.size() / sizeof(Row));
        if (!rows.empty()) std::memcpy(rows.data(), bytes.data(), bytes.size());
        return rows;
    }

private:
    u64 fail(std::size_t at, const char* what) {
        if (error_.empty()) error_ = std::string(what) + " at byte " + std::to_string(at);
        return 0;
    }

    std::span<const u8> file_;
    std::size_t         pos_ = kHeaderSize;
    std::string         error_;
};

class AttachWriter {
public:
    explicit AttachWriter(const std::array<u8, kHeaderSize>& header) : out_(header.begin(), header.end()) {}

    void header(std::size_t at, u64 count, u32 stride, bool nested) {
        std::memset(out_.data() + at, 0, kArrayHeaderSize);
        store<u64>(out_, at + 8, count * stride);
        store<u32>(out_, at + 28, 1);
        store<u64>(out_, at + 32, nested ? 0 : kStructArrayWord32);
        store<u64>(out_, at + 40, count);
        store<u64>(out_, at + 48, count);
    }

    // Appends `bytes` aligned; returns their offset.
    std::size_t elements(std::span<const u8> bytes, u32 align) {
        if (bytes.empty()) return out_.size();
        out_.resize((out_.size() + align - 1) / align * align, 0);
        const std::size_t start = out_.size();
        out_.insert(out_.end(), bytes.begin(), bytes.end());
        return start;
    }

    void array(std::size_t header_at, std::span<const u8> bytes, u32 stride, u32 align, bool nested) {
        header(header_at, bytes.size() / stride, stride, nested);
        elements(bytes, align);
    }

    std::vector<u8>& bytes() { return out_; }

private:
    std::vector<u8> out_;
};

template <class Row>
std::span<const u8> as_bytes(const std::vector<Row>& rows) {
    return {reinterpret_cast<const u8*>(rows.data()), rows.size() * sizeof(Row)};
}

// The packed (CGSceneResource) form: u32-counted tables, no alignment.
class PackedReader {
public:
    explicit PackedReader(std::span<const u8> bytes) : bytes_(bytes) {}
    bool failed() const { return failed_; }
    std::size_t position() const { return pos_; }
    bool at_end() const { return pos_ == bytes_.size(); }

    u32 u32v() {
        if (failed_ || bytes_.size() - pos_ < 4) return fail();
        const u32 v = load<u32>(bytes_, pos_);
        pos_ += 4;
        return v;
    }
    std::span<const u8> raw(std::size_t n) {
        if (failed_ || bytes_.size() - pos_ < n) {
            fail();
            return {};
        }
        const auto s = bytes_.subspan(pos_, n);
        pos_ += n;
        return s;
    }
    std::vector<u8> table(u32 stride) {
        const u32 count = u32v();
        if (failed_ || count > (bytes_.size() - pos_) / stride) {
            fail();
            return {};
        }
        const auto s = raw(static_cast<std::size_t>(count) * stride);
        return {s.begin(), s.end()};
    }

private:
    u32 fail() {
        failed_ = true;
        return 0;
    }
    std::span<const u8> bytes_;
    std::size_t         pos_ = 0;
    bool                failed_ = false;
};

void put_table(std::vector<u8>& out, std::span<const u8> bytes, u32 stride) {
    const u32 count = static_cast<u32>(bytes.size() / stride);
    const auto* c = reinterpret_cast<const u8*>(&count);
    out.insert(out.end(), c, c + 4);
    out.insert(out.end(), bytes.begin(), bytes.end());
}

std::optional<GameLevelSpline> spline_from_packed(std::span<const u8> packed) {
    PackedReader r(packed);
    GameLevelSpline s;
    s.degree = r.u32v();
    s.knots = r.table(4);
    s.control_points = r.table(12);
    s.form = r.u32v();
    s.samples = r.table(12);
    s.derivatives = r.table(12);
    if (r.failed() || !r.at_end()) return std::nullopt;
    return s;
}
std::optional<GameLevelConvex> convex_from_packed(std::span<const u8> packed) {
    PackedReader r(packed);
    GameLevelConvex c;
    c.planes = r.table(16);
    const auto middle = r.raw(c.middle.size());
    if (!middle.empty()) std::memcpy(c.middle.data(), middle.data(), middle.size());
    c.points = r.table(12);
    if (r.failed() || !r.at_end()) return std::nullopt;
    return c;
}

std::string shape_name(const ShapeRef& s) {
    const std::size_t array = s.shapelists_array;
    return std::string(array < kShapeArrayCount ? kArrayName[array] : "unknown") + " shape " + hex(s.key);
}

}  // namespace

std::size_t GameLevelShapeArray::size() const { return map0.size(); }

Result<GameLevelResource> decode_game_level_resource(std::span<const u8> file) {
    if (file.size() < kHeaderSize)
        return Result<GameLevelResource>({blocking("GLR.LAYOUT", "The CGameLevelResource is " + std::to_string(file.size()) +
                                                                     " bytes, shorter than its 1400-byte header; re-extract it from the game.")});
    GameLevelResource res;
    std::memcpy(res.header.data(), file.data(), kHeaderSize);
    AttachReader r(file);
    for (std::size_t t = 0; t < 4; ++t) {
        const std::vector<u8> bytes = r.array_bytes(kSymbolTableOffset[t], 8, 8, false);
        res.symbol_tables[t].resize(bytes.size() / 8);
        if (!bytes.empty()) std::memcpy(res.symbol_tables[t].data(), bytes.data(), bytes.size());
    }
    for (std::size_t k = 0; k < kShapeArrayCount && !r.failed(); ++k) {
        GameLevelShapeArray& a = res.shape_arrays[k];
        const std::size_t base = kShapeArrayBase[k];
        a.map0 = r.array_rows<GameLevelShapeRow>(base, 8);
        a.map1 = r.array_rows<GameLevelShapeRow>(base + kMap1Offset, 8);
        const u64 count = r.header(base + kRowsOffset, kRowStride[k], false);
        const std::size_t start = r.elements(count, kRowStride[k], kRowAlign[k]);
        if (r.failed()) break;
        if (k < 4) {
            const auto rows = file.subspan(start, static_cast<std::size_t>(count * kRowStride[k]));
            a.fixed_rows.assign(rows.begin(), rows.end());
            continue;
        }
        for (u64 i = 0; i < count && !r.failed(); ++i) {
            const std::size_t row = start + static_cast<std::size_t>(i) * kRowStride[k];
            if (k == kSplineArray) {
                GameLevelSpline s;
                std::vector<u8>* arrays[4] = {&s.knots, &s.control_points, &s.samples, &s.derivatives};
                for (std::size_t n = 0; n < 4; ++n)
                    *arrays[n] = r.array_bytes(row + kSplineArrayOffset[n], kSplineArrayStride[n], kNestedAlign, true);
                s.degree = load<u32>(file, row + kSplineDegreeOffset);
                s.form = load<u32>(file, row + kSplineFormOffset);
                a.splines.push_back(std::move(s));
            } else {
                GameLevelConvex c;
                c.planes = r.array_bytes(row, 16, kNestedAlign, true);
                std::memcpy(c.middle.data(), file.data() + row + kConvexMiddleOffset, c.middle.size());
                c.points = r.array_bytes(row + kConvexPointsOffset, 12, kNestedAlign, true);
                a.convexes.push_back(std::move(c));
            }
        }
    }
    if (!r.failed() && r.position() != file.size())
        return Result<GameLevelResource>({blocking("GLR.LAYOUT", "The CGameLevelResource holds " + std::to_string(file.size() - r.position()) +
                                                                     " bytes after its last array; the editor does not model them, so it will not rewrite this file.")});
    if (r.failed())
        return Result<GameLevelResource>({blocking("GLR.LAYOUT", "The CGameLevelResource does not match the attach layout the editor writes (" + r.error() +
                                                                     "); the editor will not rewrite this file.")});
    return Result<GameLevelResource>(std::move(res));
}

GameLevelResource blank_game_level_resource() {
    GameLevelResource res;
    std::vector<u8> header(kHeaderSize, 0);
    store<u64>(header, kGameLevelParentOffset, kUnsetSymbol);
    store<u64>(header, 24, kUnsetSymbol);
    store<u64>(header, 32, kUnsetSymbol);
    store<u64>(header, 40, 4);
    store<u64>(header, kGameLevelSelfOffset, kUnsetSymbol);
    store<u64>(header, 1384, 0x3C0);
    store<u64>(header, 1392, 0x40);
    std::memcpy(res.header.data(), header.data(), kHeaderSize);
    return res;
}

Result<std::vector<u8>> encode_game_level_resource(const GameLevelResource& res) {
    for (std::size_t k = 0; k < kShapeArrayCount; ++k) {
        const GameLevelShapeArray& a = res.shape_arrays[k];
        const std::size_t rows = k < 4 ? a.fixed_rows.size() / kFixedShapeStride[k] : k == kSplineArray ? a.splines.size() : a.convexes.size();
        const bool torn = (k < 4 && a.fixed_rows.size() % kFixedShapeStride[k] != 0) || (k != kSplineArray && !a.splines.empty()) ||
                          (k != kConvexArray && !a.convexes.empty());
        if (torn || a.map0.size() != rows || a.map1.size() != rows)
            return Result<std::vector<u8>>({blocking("GLR.ENCODE", std::string("The ") + kArrayName[k] + " array has " + std::to_string(rows) + " rows, " +
                                                                       std::to_string(a.map0.size()) + " map0 and " + std::to_string(a.map1.size()) +
                                                                       " map1 entries; every row needs one entry in each map.")});
    }
    AttachWriter w(res.header);
    for (std::size_t t = 0; t < 4; ++t) w.array(kSymbolTableOffset[t], as_bytes(res.symbol_tables[t]), 8, 8, false);
    for (std::size_t k = 0; k < kShapeArrayCount; ++k) {
        const GameLevelShapeArray& a = res.shape_arrays[k];
        const std::size_t base = kShapeArrayBase[k];
        w.array(base, as_bytes(a.map0), 16, 8, false);
        w.array(base + kMap1Offset, as_bytes(a.map1), 16, 8, false);
        if (k < 4) {
            w.array(base + kRowsOffset, a.fixed_rows, kRowStride[k], kRowAlign[k], false);
            continue;
        }
        const std::size_t count = k == kSplineArray ? a.splines.size() : a.convexes.size();
        w.header(base + kRowsOffset, count, kRowStride[k], false);
        const std::vector<u8> zero_rows(count * kRowStride[k], 0);
        const std::size_t start = w.elements(zero_rows, kRowAlign[k]);
        std::vector<u8>& out = w.bytes();
        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t row = start + i * kRowStride[k];
            if (k == kSplineArray) {
                const GameLevelSpline& s = a.splines[i];
                const std::vector<u8>* arrays[4] = {&s.knots, &s.control_points, &s.samples, &s.derivatives};
                for (std::size_t n = 0; n < 4; ++n) w.array(row + kSplineArrayOffset[n], *arrays[n], kSplineArrayStride[n], kNestedAlign, true);
                store<u32>(out, row + kSplineDegreeOffset, s.degree);
                store<u32>(out, row + kSplineFormOffset, s.form);
            } else {
                const GameLevelConvex& c = a.convexes[i];
                w.array(row, c.planes, 16, kNestedAlign, true);
                std::memcpy(out.data() + row + kConvexMiddleOffset, c.middle.data(), c.middle.size());
                w.array(row + kConvexPointsOffset, c.points, 12, kNestedAlign, true);
            }
        }
    }
    return Result<std::vector<u8>>(std::move(w.bytes()));
}

Result<std::vector<ShapeRef>> shape_refs_from_scene_shape_lists(std::span<const u8> packed) {
    PackedReader r(packed);
    std::vector<ShapeRef> refs;
    for (std::size_t k = 0; k < kShapeArrayCount && !r.failed(); ++k) {
        std::vector<GameLevelShapeRow> maps[2];
        for (auto& map : maps) {
            const std::vector<u8> bytes = r.table(16);
            map.resize(bytes.size() / 16);
            if (!bytes.empty()) std::memcpy(map.data(), bytes.data(), bytes.size());
            r.u32v();   // the map's tail word
        }
        const u32 count = r.u32v();
        if (r.failed()) break;
        const std::size_t first = refs.size();
        refs.resize(first + count);
        for (u32 i = 0; i < count && !r.failed(); ++i) {
            ShapeRef& s = refs[first + i];
            s.shapelists_array = static_cast<u8>(k);
            s.index = i;
            const std::size_t start = r.position();
            if (k < 4) {
                r.raw(kFixedShapeStride[k]);
            } else if (k == kSplineArray) {
                r.u32v();
                r.table(4);
                r.table(12);
                r.u32v();
                r.table(12);
                r.table(12);
            } else {
                r.table(16);
                r.raw(24);
                r.table(12);
            }
            if (r.failed()) break;
            const auto row = packed.subspan(start, r.position() - start);
            s.geometry.assign(row.begin(), row.end());
        }
        if (r.failed()) break;
        for (std::size_t m = 0; m < 2; ++m) {
            std::vector<bool> seen(count, false);
            if (maps[m].size() != count)
                return Result<std::vector<ShapeRef>>({blocking("GLR.SCENE_SHAPES", std::string("The scene's ") + kArrayName[k] + " map" + std::to_string(m) + " has " +
                                                                                       std::to_string(maps[m].size()) + " entries for " + std::to_string(count) +
                                                                                       " rows; the shape lists are inconsistent, re-extract the level.")});
            for (u32 position = 0; position < count; ++position) {
                const GameLevelShapeRow& row = maps[m][position];
                if (row.index >= count || seen[row.index])
                    return Result<std::vector<ShapeRef>>({blocking("GLR.SCENE_SHAPES", std::string("The scene's ") + kArrayName[k] + " map" + std::to_string(m) +
                                                                                           " gives " + hex(row.key) + " the index " + std::to_string(row.index) +
                                                                                           ", which is out of range or taken; re-extract the level.")});
                seen[row.index] = true;
                ShapeRef& s = refs[first + row.index];
                if (m == 0) {
                    s.key = row.key;
                } else {
                    s.map1_key = row.key;
                    s.map1_position = position;
                }
            }
        }
    }
    if (r.failed() || !r.at_end())
        return Result<std::vector<ShapeRef>>({blocking("GLR.SCENE_SHAPES", "The scene's SShapeLists block does not parse as six shape arrays; re-extract the level.")});
    return Result<std::vector<ShapeRef>>(std::move(refs));
}

namespace {

Result<SceneResource> read_stored_scene_resource(const model::Document& doc) {
    const std::string_view scene_type = scene_emitter().type_name;
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(std::string(scene_type))));
    const model::OpaqueBody* body = nullptr;
    for (const model::Resource& res : doc.resources)
        if (res.kind == model::ResourceKind::Opaque && res.name == name) body = std::get_if<model::OpaqueBody>(&res.body);
    if (body == nullptr)
        return Result<SceneResource>({blocking("GLR.NO_SCENE", "The level holds no " + std::string(scene_type) +
                                                                   ", so its shape lists have no source; re-import the level.")});
    Result<ScenePlacementModel> model = scene_model_from_body(*body);
    if (!model.ok()) return Result<SceneResource>(std::vector<Diagnostic>(model.diagnostics().begin(), model.diagnostics().end()));
    return decode_scene_resource(model.value().remainder);
}

template <class T, class U>
Result<T> forward_failure(const Result<U>& from) {
    return Result<T>(std::vector<Diagnostic>(from.diagnostics().begin(), from.diagnostics().end()));
}

}  // namespace

Result<ShapeSet> stored_shape_set(const model::Document& doc) {
    Result<SceneResource> scene = read_stored_scene_resource(doc);
    if (!scene.ok()) return forward_failure<ShapeSet>(scene);
    Result<std::vector<ShapeRef>> refs = shape_refs_from_scene_shape_lists(scene.value().shape_lists);
    if (!refs.ok()) return forward_failure<ShapeSet>(refs);
    return Result<ShapeSet>(ShapeSet{std::move(refs.value())});
}

Result<std::vector<u8>> encode_scene_shape_lists(const ShapeSet& set) {
    std::array<std::vector<const ShapeRef*>, kShapeArrayCount> by_index;
    for (const ShapeRef& s : set.shapes) {
        if (s.shapelists_array >= kShapeArrayCount)
            return Result<std::vector<u8>>({blocking("GLR.SCENE_SHAPES", "Shape " + hex(s.key) + " names no SShapeLists array.")});
        auto& slots = by_index[s.shapelists_array];
        if (s.index >= slots.size()) slots.resize(s.index + 1, nullptr);
        if (slots[s.index] != nullptr)
            return Result<std::vector<u8>>({blocking("GLR.SCENE_SHAPES", "Shapes " + hex(slots[s.index]->key) + " and " + hex(s.key) +
                                                                             " share one SShapeLists index; recompose the shape set.")});
        slots[s.index] = &s;
    }
    std::vector<u8> out;
    const auto put_u32 = [&](u32 v) {
        const std::size_t at = out.size();
        out.resize(at + 4);
        std::memcpy(out.data() + at, &v, 4);
    };
    const auto put_map = [&](const std::vector<GameLevelShapeRow>& rows) {
        put_u32(static_cast<u32>(rows.size()));
        const std::size_t at = out.size();
        out.resize(at + rows.size() * 16);
        if (!rows.empty()) std::memcpy(out.data() + at, rows.data(), rows.size() * 16);
        put_u32(0);
    };
    for (std::size_t k = 0; k < kShapeArrayCount; ++k) {
        const auto& slots = by_index[k];
        for (std::size_t i = 0; i < slots.size(); ++i)
            if (slots[i] == nullptr)
                return Result<std::vector<u8>>({blocking("GLR.SCENE_SHAPES", std::string("The ") + kArrayName[k] + " array has no shape at index " +
                                                                                 std::to_string(i) + "; recompose the shape set.")});
        std::vector<GameLevelShapeRow> map0;
        map0.reserve(slots.size());
        for (const ShapeRef* s : slots) map0.push_back({s->key, s->index});
        std::sort(map0.begin(), map0.end(), [](const GameLevelShapeRow& a, const GameLevelShapeRow& b) {
            return static_cast<std::int64_t>(a.key) < static_cast<std::int64_t>(b.key);
        });
        put_map(map0);
        std::vector<GameLevelShapeRow> map1;
        map1.reserve(slots.size());
        for (const std::size_t at : map1_order(set, static_cast<u8>(k))) map1.push_back({set.shapes[at].map1_key, set.shapes[at].index});
        put_map(map1);
        put_u32(static_cast<u32>(slots.size()));
        for (const ShapeRef* s : slots) out.insert(out.end(), s->geometry.begin(), s->geometry.end());
    }
    return Result<std::vector<u8>>(std::move(out));
}

Result<std::unordered_map<u64, std::optional<u64>>> stored_node_parents(const model::Document& doc) {
    using Parents = std::unordered_map<u64, std::optional<u64>>;
    Result<SceneResource> scene = read_stored_scene_resource(doc);
    if (!scene.ok()) return forward_failure<Parents>(scene);
    Result<LogicalGraph> graph = decode_logical_graph(scene.value().node_graph);
    if (!graph.ok()) return forward_failure<Parents>(graph);
    Parents parents;
    parents.reserve(graph.value().nodes.size());
    for (const LogicalNode& n : graph.value().nodes) parents.emplace(n.key, n.parent);
    return Result<Parents>(std::move(parents));
}

namespace {

template <class Wanted>
Result<std::vector<model::SceneShape>> lift_shapes_of(const Result<SceneResource>& scene, const LogicalGraph& graph, const std::string& whose, Wanted wanted);

// The shape nodes `wanted` picks from the donor's stored graph, each with its SShapeLists row, map1 key, node
// type, names and +872 entry, in graph order.
template <class Wanted>
Result<std::vector<model::SceneShape>> lift_stored_shapes(const model::Document& donor, const std::string& whose, Wanted wanted) {
    using Shapes = std::vector<model::SceneShape>;
    Result<SceneResource> scene = read_stored_scene_resource(donor);
    if (!scene.ok()) return forward_failure<Shapes>(scene);
    Result<LogicalGraph> graph = decode_logical_graph(scene.value().node_graph);
    if (!graph.ok()) return forward_failure<Shapes>(graph);
    return lift_shapes_of(scene, graph.value(), whose, wanted);
}

template <class Wanted>
Result<std::vector<model::SceneShape>> lift_shapes_of(const Result<SceneResource>& scene, const LogicalGraph& graph, const std::string& whose, Wanted wanted) {
    using Shapes = std::vector<model::SceneShape>;
    std::vector<const LogicalNode*> picked;
    for (const LogicalNode& n : graph.nodes)
        if (shapelists_array_of(n.type) && wanted(n)) picked.push_back(&n);
    Shapes shapes;
    if (picked.empty()) return Result<Shapes>(std::move(shapes));

    Result<std::vector<ShapeRef>> refs = shape_refs_from_scene_shape_lists(scene.value().shape_lists);
    if (!refs.ok()) return forward_failure<Shapes>(refs);
    std::unordered_map<u64, const ShapeRef*> ref_of;
    for (const ShapeRef& r : refs.value()) ref_of.emplace(r.key, &r);
    Result<ShapeList> list = decode_shape_list(scene.value().block_872);
    if (!list.ok()) return forward_failure<Shapes>(list);
    std::unordered_map<u64, const ShapeListEntry*> entry_of;
    for (const ShapeListEntry& e : list.value().shapes) entry_of.emplace(e.key, &e);

    for (const LogicalNode* n : picked) {
        const auto ref = ref_of.find(n->key);
        if (ref == ref_of.end() || ref->second->shapelists_array != *shapelists_array_of(n->type))
            return Result<Shapes>({blocking("GLR.LIFT", "Shape node " + hex(n->key) + " of " + whose +
                                                            " has no SShapeLists row of its node type; the donor's shape lists are inconsistent.")});
        model::SceneShape shape;
        shape.key = n->key;
        shape.map1_key = ref->second->map1_key;
        shape.node_type = n->type;
        shape.names = n->names;
        shape.geometry = ref->second->geometry;
        shape.map1_position = ref->second->map1_position;
        if (const auto entry = entry_of.find(n->key); entry != entry_of.end()) {
            Result<std::vector<u8>> bytes = encode_shape_list_entry(*entry->second);
            if (!bytes.ok()) return forward_failure<Shapes>(bytes);
            shape.shape_list_entry = std::move(bytes.value());
        }
        shapes.push_back(std::move(shape));
    }
    return Result<Shapes>(std::move(shapes));
}

}  // namespace

Result<std::unordered_map<u64, LiftedShapes>> lift_all_actor_shapes(const model::Document& donor) {
    using ByOwner = std::unordered_map<u64, LiftedShapes>;
    std::unordered_map<u64, const model::Actor*> actor_of;
    for (const model::Actor& a : donor.actors) actor_of.emplace(static_cast<u64>(a.nodeid), &a);
    std::vector<u64> owners;   // of the shapes, in their order
    Result<std::vector<model::SceneShape>> shapes = lift_stored_shapes(donor, "the level", [&](const LogicalNode& n) {
        if (!n.parent || !actor_of.contains(*n.parent)) return false;
        owners.push_back(*n.parent);
        return true;
    });
    if (!shapes.ok()) return forward_failure<ByOwner>(shapes);
    ByOwner lifted;
    for (std::size_t i = 0; i < owners.size(); ++i) {
        LiftedShapes& own = lifted[owners[i]];
        own.ref_pose = actor_of.at(owners[i])->transform;
        own.shapes.push_back(std::move(shapes.value()[i]));
    }
    return Result<ByOwner>(std::move(lifted));
}

Result<std::unordered_map<u64, LiftedShapes>> lift_shapes_to_copy(const model::Document& level) {
    using ByOwner = std::unordered_map<u64, LiftedShapes>;
    Result<SceneResource> scene = read_stored_scene_resource(level);
    if (!scene.ok()) {
        // A level made from scratch holds no stored scene, so its objects hold every shape themselves.
        const bool none = std::ranges::all_of(scene.diagnostics(), [](const Diagnostic& d) { return d.code == "GLR.NO_SCENE"; });
        return none ? Result<ByOwner>(ByOwner{}) : forward_failure<ByOwner>(scene);
    }
    Result<LogicalGraph> graph = decode_logical_graph(scene.value().node_graph);
    if (!graph.ok()) return forward_failure<ByOwner>(graph);
    Result<std::vector<ShapeRef>> refs = shape_refs_from_scene_shape_lists(scene.value().shape_lists);
    if (!refs.ok()) return forward_failure<ByOwner>(refs);

    std::unordered_map<u64, const model::Actor*> actor_of;
    for (const model::Actor& a : level.actors) actor_of.emplace(static_cast<u64>(a.nodeid), &a);
    const std::unordered_map<u64, u64> single = single_shape_owners(level, graph.value(), refs.value());
    std::vector<u64> owners;   // of the shapes, in their order
    Result<std::vector<model::SceneShape>> shapes = lift_shapes_of(scene, graph.value(), "the level", [&](const LogicalNode& n) {
        if (n.parent && actor_of.contains(*n.parent)) {
            owners.push_back(*n.parent);
            return true;
        }
        const auto named_by = single.find(n.key);
        if (n.parent || named_by == single.end()) return false;
        owners.push_back(named_by->second);
        return true;
    });
    if (!shapes.ok()) return forward_failure<ByOwner>(shapes);

    const std::unordered_map<u64, Trs> import_poses = import_pose_map(level).value_or(std::unordered_map<u64, Trs>{});
    ByOwner lifted;
    for (std::size_t i = 0; i < owners.size(); ++i) {
        LiftedShapes& own = lifted[owners[i]];
        const auto    pose = import_poses.find(owners[i]);
        own.ref_pose = pose != import_poses.end() ? pose->second : actor_of.at(owners[i])->transform;
        own.shapes.push_back(std::move(shapes.value()[i]));
    }
    return Result<ByOwner>(std::move(lifted));
}

Result<LiftedShapes> lift_actor_shapes(const model::Document& donor, u64 owner_nodeid) {
    const model::Actor* owner = model::find_actor_by_nodeid(donor, static_cast<ActorNameHash>(owner_nodeid));
    if (owner == nullptr)
        return Result<LiftedShapes>({blocking("GLR.LIFT", "The donor level has no actor " + hex(owner_nodeid) + " to lift shapes from.")});
    Result<std::vector<model::SceneShape>> shapes =
        lift_stored_shapes(donor, "actor " + hex(owner_nodeid), [&](const LogicalNode& n) { return n.parent == owner_nodeid; });
    if (!shapes.ok()) return forward_failure<LiftedShapes>(shapes);
    LiftedShapes lifted;
    lifted.ref_pose = owner->transform;
    lifted.shapes = std::move(shapes.value());
    return Result<LiftedShapes>(std::move(lifted));
}

Result<std::unordered_map<u64, LiftedShapes>> lift_shapes_of_actors(const model::Document& donor, std::span<const u64> owners) {
    using ByOwner = std::unordered_map<u64, LiftedShapes>;
    ByOwner lifted;
    if (owners.empty()) return Result<ByOwner>(std::move(lifted));
    const std::unordered_set<u64> wanted(owners.begin(), owners.end());
    for (const model::Actor& a : donor.actors)
        if (const u64 nodeid = static_cast<u64>(a.nodeid); wanted.contains(nodeid)) lifted.try_emplace(nodeid, LiftedShapes{a.transform, {}});
    for (const u64 owner : owners)
        if (!lifted.contains(owner))
            return Result<ByOwner>({blocking("GLR.LIFT", "The donor level has no actor " + hex(owner) + " to lift shapes from.")});
    std::vector<u64> owner_of;   // of the shapes, in their order
    Result<std::vector<model::SceneShape>> shapes = lift_stored_shapes(donor, "the objects to copy", [&](const LogicalNode& n) {
        if (!n.parent || !wanted.contains(*n.parent)) return false;
        owner_of.push_back(*n.parent);
        return true;
    });
    if (!shapes.ok()) return forward_failure<ByOwner>(shapes);
    for (std::size_t i = 0; i < owner_of.size(); ++i) lifted.at(owner_of[i]).shapes.push_back(std::move(shapes.value()[i]));
    return Result<ByOwner>(std::move(lifted));
}

Result<std::vector<model::SceneShape>> lift_root_shapes(const model::Document& donor, std::span<const u64> keys) {
    using Shapes = std::vector<model::SceneShape>;
    const std::unordered_set<u64> wanted(keys.begin(), keys.end());
    Result<Shapes> shapes = lift_stored_shapes(donor, "the scene root", [&](const LogicalNode& n) { return !n.parent && wanted.contains(n.key); });
    if (!shapes.ok()) return shapes;
    for (const u64 key : wanted) {
        if (std::ranges::none_of(shapes.value(), [&](const model::SceneShape& s) { return s.key == key; }))
            return Result<Shapes>({blocking("GLR.LIFT", "The donor level holds no root shape " + hex(key) + ".")});
    }
    return shapes;
}

Status check_game_level_shapes(std::span<const u8> game_level, const ShapeSet& set) {
    Result<GameLevelResource> res = decode_game_level_resource(game_level);
    if (!res.ok()) return Status(std::vector<Diagnostic>(res.diagnostics().begin(), res.diagnostics().end()));
    Status status;
    for (std::size_t k = 0; k < kShapeArrayCount; ++k) {
        const GameLevelShapeArray& a = res.value().shape_arrays[k];
        for (std::size_t m = 0; m < 2; ++m) {
            std::vector<GameLevelShapeRow> stored = m == 0 ? a.map0 : a.map1;
            std::vector<GameLevelShapeRow> expected;
            for (const ShapeRef& s : set.shapes)
                if (s.shapelists_array == k) expected.push_back({m == 0 ? s.key : s.map1_key, s.index});
            std::sort(stored.begin(), stored.end(), row_less);
            std::sort(expected.begin(), expected.end(), row_less);
            const std::string map = std::string(kArrayName[k]) + " map" + std::to_string(m);
            if (m == 0)
                for (std::size_t i = 1; i < stored.size(); ++i)
                    if (stored[i].key == stored[i - 1].key)
                        status.add(blocking("GLR.SHAPE_MAP", map + " holds " + hex(stored[i].key) + " twice; re-emit the shape lists from the shape set."));
            std::vector<GameLevelShapeRow> missing, extra;
            std::set_difference(expected.begin(), expected.end(), stored.begin(), stored.end(), std::back_inserter(missing), row_less);
            std::set_difference(stored.begin(), stored.end(), expected.begin(), expected.end(), std::back_inserter(extra), row_less);
            for (const GameLevelShapeRow& row : missing)
                status.add(blocking("GLR.SHAPE_MAP", map + " lacks the row " + hex(row.key) + " -> SShapeLists index " + std::to_string(row.index) +
                                                         "; re-emit the shape lists from the shape set."));
            for (const GameLevelShapeRow& row : extra)
                status.add(blocking("GLR.SHAPE_MAP", map + " row " + hex(row.key) + " -> " + std::to_string(row.index) +
                                                         " is no shape of the shape set; re-emit the shape lists from the shape set."));
        }
    }
    return status;
}

Result<std::vector<u8>> emit_game_level_shapes(const model::Document&, const ShapeSet& set, std::span<const u8> stored_game_level) {
    Result<GameLevelResource> decoded = decode_game_level_resource(stored_game_level);
    if (!decoded.ok()) return Result<std::vector<u8>>(std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end()));
    GameLevelResource res = std::move(decoded.value());

    std::array<std::vector<const ShapeRef*>, kShapeArrayCount> buckets;
    for (const ShapeRef& s : set.shapes) {
        if (s.shapelists_array >= kShapeArrayCount)
            return Result<std::vector<u8>>({blocking("GLR.SHAPESET.ARRAY", shape_name(s) + " names SShapeLists array " + std::to_string(s.shapelists_array) +
                                                                               "; only 0-5 exist. The shape set is malformed.")});
        buckets[s.shapelists_array].push_back(&s);
    }
    for (std::size_t k = 0; k < kShapeArrayCount; ++k) {
        const std::vector<const ShapeRef*>& bucket = buckets[k];
        std::vector<const ShapeRef*> by_index(bucket.size(), nullptr);
        for (const ShapeRef* s : bucket) {
            if (s->index >= by_index.size() || by_index[s->index] != nullptr)
                return Result<std::vector<u8>>({blocking("GLR.SHAPESET.INDEX", shape_name(*s) + " has index " + std::to_string(s->index) + " among " +
                                                                                   std::to_string(bucket.size()) + " " + kArrayName[k] +
                                                                                   " shapes; indices must be 0..n-1, each once.")});
            by_index[s->index] = s;
        }
        GameLevelShapeArray& a = res.shape_arrays[k];
        a = GameLevelShapeArray{};
        a.map0.reserve(by_index.size());
        for (const ShapeRef* s : by_index) a.map0.push_back({s->key, s->index});
        std::sort(a.map0.begin(), a.map0.end(), row_less);
        const auto dup = std::adjacent_find(a.map0.begin(), a.map0.end(), [](const GameLevelShapeRow& x, const GameLevelShapeRow& y) { return x.key == y.key; });
        if (dup != a.map0.end())
            return Result<std::vector<u8>>({blocking("GLR.SHAPESET.DUPLICATE_KEY", std::string("Two ") + kArrayName[k] + " shapes share the map0 key " + hex(dup->key) +
                                                                                       "; each shape needs its own symbols.")});
        std::vector<const ShapeRef*> map1_order = by_index;
        std::sort(map1_order.begin(), map1_order.end(), map1_less);
        a.map1.reserve(map1_order.size());
        for (const ShapeRef* s : map1_order) a.map1.push_back({s->map1_key, s->index});
        if (k < 4) a.fixed_rows.reserve(by_index.size() * kFixedShapeStride[k]);
        for (const ShapeRef* s : by_index) {
            bool parsed = true;
            if (k < 4) {
                parsed = s->geometry.size() == kFixedShapeStride[k];
                if (parsed) a.fixed_rows.insert(a.fixed_rows.end(), s->geometry.begin(), s->geometry.end());
            } else if (k == kSplineArray) {
                std::optional<GameLevelSpline> spline = spline_from_packed(s->geometry);
                parsed = spline.has_value();
                if (parsed) a.splines.push_back(std::move(*spline));
            } else {
                std::optional<GameLevelConvex> convex = convex_from_packed(s->geometry);
                parsed = convex.has_value();
                if (parsed) a.convexes.push_back(std::move(*convex));
            }
            if (!parsed)
                return Result<std::vector<u8>>({blocking("GLR.SHAPESET.GEOMETRY", shape_name(*s) + " carries " + std::to_string(s->geometry.size()) +
                                                                                      " bytes of geometry that are not a packed SShapeLists row of its array.")});
        }
    }
    return encode_game_level_resource(res);
}

Result<model::OpaqueBody> scene_body_with_shape_row(const model::OpaqueBody& body, u64 shape_key, std::span<const u8> row) {
    const auto refuse = [&](std::string message) {
        return Result<model::OpaqueBody>({blocking("GLR.SHAPE_EDIT", "Shape " + hex(shape_key) + ": " + std::move(message))});
    };
    Result<ScenePlacementModel> model = scene_model_from_body(body);
    if (!model.ok()) return forward_failure<model::OpaqueBody>(model);
    Result<SceneResource> scene = decode_scene_resource(model.value().remainder);
    if (!scene.ok()) return forward_failure<model::OpaqueBody>(scene);
    // Every stage re-encodes what it decoded; each must give the stored bytes back unedited, or the edit
    // would rewrite more than the one shape.
    Result<std::vector<u8>> same_scene = encode_scene_resource(scene.value());
    if (!same_scene.ok() || same_scene.value() != model.value().remainder) return refuse("the stored scene does not re-encode to its own bytes.");

    Result<std::vector<ShapeRef>> refs = shape_refs_from_scene_shape_lists(scene.value().shape_lists);
    if (!refs.ok()) return forward_failure<model::OpaqueBody>(refs);
    ShapeSet set{std::move(refs.value())};
    Result<std::vector<u8>> same_lists = encode_scene_shape_lists(set);
    if (!same_lists.ok() || same_lists.value() != scene.value().shape_lists) return refuse("the stored SShapeLists do not re-encode to their own bytes.");
    const auto shape = std::find_if(set.shapes.begin(), set.shapes.end(), [&](const ShapeRef& r) { return r.key == shape_key; });
    if (shape == set.shapes.end()) return refuse("the level's stored scene holds no such shape.");
    if (shape->shapelists_array >= std::size(kFixedShapeStride) || row.size() != kFixedShapeStride[shape->shapelists_array])
        return refuse("only point, line, sphere and box rows can be rewritten, at their own row size.");

    Result<ShapeList> list = decode_shape_list(scene.value().block_872);
    if (!list.ok()) return forward_failure<model::OpaqueBody>(list);
    Result<std::vector<u8>> same_872 = encode_shape_list(list.value());
    if (!same_872.ok() || same_872.value() != scene.value().block_872) return refuse("the stored +872 shape list does not re-encode to its own bytes.");
    // The +872 entry's object is an 8-byte prefix and then the very row SShapeLists holds (move_shape's rule).
    constexpr std::size_t kObjectPrefix = 8;
    auto entry = std::find_if(list.value().shapes.begin(), list.value().shapes.end(), [&](const ShapeListEntry& e) { return e.key == shape_key; });
    if (entry == list.value().shapes.end()) return refuse("the stored +872 shape list holds no entry for it.");
    if (entry->object.size() < kObjectPrefix + row.size()
        || !std::equal(shape->geometry.begin(), shape->geometry.end(), entry->object.begin() + kObjectPrefix))
        return refuse("its +872 entry object does not hold its SShapeLists row where measured.");

    std::copy(row.begin(), row.end(), entry->object.begin() + kObjectPrefix);
    shape->geometry.assign(row.begin(), row.end());
    Result<std::vector<u8>> lists = encode_scene_shape_lists(set);
    if (!lists.ok()) return forward_failure<model::OpaqueBody>(lists);
    Result<std::vector<u8>> list_872 = encode_shape_list(list.value());
    if (!list_872.ok()) return forward_failure<model::OpaqueBody>(list_872);
    scene.value().shape_lists = std::move(lists.value());
    scene.value().block_872 = std::move(list_872.value());
    Result<std::vector<u8>> remainder = encode_scene_resource(scene.value());
    if (!remainder.ok()) return forward_failure<model::OpaqueBody>(remainder);
    model.value().remainder = std::move(remainder.value());
    return Result<model::OpaqueBody>(scene_model_to_body(model.value()));
}

}  // namespace echo::codecs

