#include <echo/codecs/shape_list.hpp>

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace echo::codecs {

namespace {

constexpr u64 kTypeTable = 56;   // top struct (32) + its type-table item header (8) + array header (16)
constexpr u64 kTypeRecord = 24;
constexpr u64 kRefRow = 24;
constexpr u64 kNameRow = 16;
constexpr u64 kArrayHeader = 16;
constexpr u32 kSplineKind = 2;
constexpr u16 kSplineSlotOffset = 24;
constexpr std::size_t kSplineArrays = 4;
constexpr u32 kLastKind = 4;

std::string hex(u64 v) {
    static constexpr char kDigits[] = "0123456789ABCDEF";
    std::string s = "0x0000000000000000";
    for (std::size_t i = s.size(); v; v >>= 4) s[--i] = kDigits[v & 0xF];
    return s;
}

Diagnostic blocking(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CShapeList";
    return d;
}

struct Refusal {
    std::string code;
    std::string message;
};

class Blob {
public:
    explicit Blob(std::span<const u8> bytes) : bytes_(bytes) {}

    template <class T>
    T get(u64 at) const {
        if (at > bytes_.size() || sizeof(T) > bytes_.size() - at) throw Refusal{"FMT.SHAPELIST.LAYOUT", "a read at byte " + std::to_string(at) + " runs past the block"};
        T v;
        std::memcpy(&v, bytes_.data() + at, sizeof(T));
        return v;
    }

    // Target of the self-relative pointer stored at `at`; none for a null (zero) pointer.
    std::optional<u64> target(u64 at) const {
        const i64 rel = get<i64>(at);
        if (rel == 0) return std::nullopt;
        const i64 t = static_cast<i64>(at) + rel;
        if (t < 0 || static_cast<u64>(t) > bytes_.size()) throw Refusal{"FMT.SHAPELIST.LAYOUT", "the pointer at byte " + std::to_string(at) + " leaves the block"};
        return static_cast<u64>(t);
    }

    u64 required_target(u64 at) const {
        const std::optional<u64> t = target(at);
        if (!t) throw Refusal{"FMT.SHAPELIST.LAYOUT", "a null pointer at byte " + std::to_string(at)};
        return *t;
    }

    std::vector<u8> slice(u64 begin, u64 end) const {
        if (begin > end || end > bytes_.size()) throw Refusal{"FMT.SHAPELIST.LAYOUT", "an item overruns its neighbour at byte " + std::to_string(begin)};
        return {bytes_.begin() + static_cast<std::ptrdiff_t>(begin), bytes_.begin() + static_cast<std::ptrdiff_t>(end)};
    }

    u64 size() const { return bytes_.size(); }

private:
    std::span<const u8> bytes_;
};

void require(bool ok, const char* code, const std::string& message) {
    if (!ok) throw Refusal{code, message};
}

struct DynStruct {          // a CDynStruct: its trailing {u16 count, u16 slot offset} and its item addresses
    u64                             tail{};
    u16                             slot_offset{};
    std::vector<std::optional<u64>> items;
};

DynStruct read_struct(const Blob& b, u64 at) {
    DynStruct s;
    s.tail = b.required_target(at);
    const u16 count = b.get<u16>(s.tail);
    s.slot_offset = b.get<u16>(s.tail + 2);
    for (u16 i = 0; i < count; ++i) s.items.push_back(b.target(at + s.slot_offset + 8u * i));
    return s;
}

struct ArrayHeader {
    u64 element{};
    u16 stride{};
    u16 count{};
};

class Decoder {
public:
    explicit Decoder(std::span<const u8> bytes) : b_(bytes) {}

    ShapeList run();

private:
    u64 type_at(u64 pointer_at) const {
        const u64 t = b_.required_target(pointer_at);
        require(t >= kTypeTable && (t - kTypeTable) % kTypeRecord == 0 && (t - kTypeTable) / kTypeRecord < list_.types.size(),
                "FMT.SHAPELIST.TYPE", "the pointer at byte " + std::to_string(pointer_at) + " names no type record");
        return list_.types[static_cast<std::size_t>((t - kTypeTable) / kTypeRecord)].symbol;
    }

    ArrayHeader array_at(u64 at, u16 stride) const {
        ArrayHeader a;
        a.element = type_at(at);
        a.stride = b_.get<u16>(at + 10);
        a.count = b_.get<u16>(at + 12);
        require(b_.get<u16>(at + 8) == kArrayHeader && b_.get<u16>(at + 14) == 0 && (stride == 0 || a.stride == stride),
                "FMT.SHAPELIST.LAYOUT", "an array header at byte " + std::to_string(at) + " has an unmodelled form");
        return a;
    }

    // An object pool: a CDynStruct whose slots point at consecutive typed items; returns the end.
    u64 read_pool(u64 at, std::vector<std::pair<u64, u64>>& objects) const;
    void read_spline(u64 payload, u64 end, ShapeListEntry& entry) const;

    Blob      b_;
    ShapeList list_;
};

u64 Decoder::read_pool(u64 at, std::vector<std::pair<u64, u64>>& objects) const {
    const DynStruct pool = read_struct(b_, at);
    require(pool.slot_offset == 8, "FMT.SHAPELIST.LAYOUT", "an object pool has slot offset " + std::to_string(pool.slot_offset));
    // Each object ends where the next begins, so only the first address and the order are checkable.
    u64 cursor = at + 8 + 8u * pool.items.size();
    for (const std::optional<u64>& item : pool.items) {
        const bool first = objects.empty();
        require(item && (first ? *item == cursor : *item >= cursor), "FMT.SHAPELIST.LAYOUT", "an object pool's items are out of order at byte " + std::to_string(cursor));
        if (!first) objects.back().second = *item;
        objects.emplace_back(*item, 0);
        cursor = *item + 8;
    }
    if (!pool.items.empty()) objects.back().second = pool.tail;
    require(pool.tail >= cursor, "FMT.SHAPELIST.LAYOUT", "an object pool's tail precedes its items");
    return pool.tail + 4;
}

void Decoder::read_spline(u64 payload, u64 end, ShapeListEntry& entry) const {
    const DynStruct s = read_struct(b_, payload);
    require(s.tail + 4 == end && s.slot_offset == kSplineSlotOffset && s.items.size() == kSplineArrays,
            "FMT.SHAPELIST.LAYOUT", "a spline object at byte " + std::to_string(payload) + " has an unmodelled form");
    entry.object = b_.slice(payload + 8, payload + kSplineSlotOffset);
    u64 cursor = payload + kSplineSlotOffset + 8u * kSplineArrays;
    for (const std::optional<u64>& item : s.items) {
        require(item && *item == cursor, "FMT.SHAPELIST.LAYOUT", "a spline's arrays are not consecutive at byte " + std::to_string(cursor));
        ShapeListArray a;
        a.header_type = type_at(*item);
        const ArrayHeader h = array_at(*item + 8, 0);
        a.element_type = h.element;
        a.stride = h.stride;
        a.count = h.count;
        const u64 rows = *item + 8 + kArrayHeader;
        a.rows = b_.slice(rows, rows + u64{h.stride} * h.count);
        cursor = rows + a.rows.size();
        entry.spline_arrays.push_back(std::move(a));
    }
    require(cursor == s.tail, "FMT.SHAPELIST.LAYOUT", "a spline object has bytes after its arrays");
}

ShapeList Decoder::run() {
    const DynStruct top = read_struct(b_, 0);
    require(top.tail + 4 == b_.size() && top.slot_offset == 16 && top.items.size() == 2 && top.items[0] == u64{32},
            "FMT.SHAPELIST.LAYOUT", "the block's top struct has an unmodelled form");

    const u16 type_count = b_.get<u16>(52);
    require(b_.get<u16>(48) == kArrayHeader && b_.get<u16>(50) == kTypeRecord && b_.get<u16>(54) == 0,
            "FMT.SHAPELIST.LAYOUT", "the type table header has an unmodelled form");
    for (u16 i = 0; i < type_count; ++i) {
        const u64 at = kTypeTable + kTypeRecord * i;
        ShapeListType t{b_.get<u64>(at), b_.get<u64>(at + 8), std::nullopt};
        if (const std::optional<u64> parent = b_.target(at + 16)) {
            require(*parent >= kTypeTable && (*parent - kTypeTable) % kTypeRecord == 0 && (*parent - kTypeTable) / kTypeRecord < type_count,
                    "FMT.SHAPELIST.TYPE", "type record " + std::to_string(i) + " has a parent outside the table");
            t.parent = static_cast<u32>((*parent - kTypeTable) / kTypeRecord);
        }
        list_.types.push_back(t);
    }
    std::unordered_set<u64> symbols;
    for (const ShapeListType& t : list_.types) {
        require(symbols.insert(t.symbol).second, "FMT.SHAPELIST.TYPE", "the type table lists a symbol twice");
    }

    list_.root_type = type_at(8);
    list_.types_header = type_at(32);
    list_.types_element = type_at(40);

    const u64 list_item = kTypeTable + kTypeRecord * type_count;
    require(top.items[1] == list_item, "FMT.SHAPELIST.LAYOUT", "the shape list does not follow the type table");
    list_.list_header = type_at(list_item);
    const u64 list_at = list_item + 8;
    const DynStruct list = read_struct(b_, list_at);
    require(list.tail + 8 == b_.size() && list.slot_offset == 8 && (list.items.empty() || list.items.size() == 4),
            "FMT.SHAPELIST.LAYOUT", "the shape list struct has an unmodelled form");
    list_.populated = !list.items.empty();
    if (!list_.populated) return std::move(list_);

    u64 cursor = list_at + 8 + 8u * list.items.size();
    std::vector<std::pair<u64, u64>> objects[2];   // per pool: {item address, item end}
    for (int pool = 0; pool < 2; ++pool) {
        const std::optional<u64>& item = list.items[pool];
        if (!item) {
            require(pool == 1, "FMT.SHAPELIST.LAYOUT", "the shape list has no object pool");
            continue;
        }
        require(*item == cursor, "FMT.SHAPELIST.LAYOUT", "object pool " + std::to_string(pool) + " is not where the layout puts it");
        (pool == 0 ? list_.objects_header : list_.splines_header.emplace()) = type_at(*item);
        cursor = read_pool(*item + 8, objects[pool]);
    }

    require(list.items[2] == cursor, "FMT.SHAPELIST.LAYOUT", "the CShapeRef array is not where the layout puts it");
    list_.refs_header = type_at(cursor);
    const ArrayHeader refs = array_at(cursor + 8, kRefRow);
    list_.refs_element = refs.element;
    const u64 ref_rows = cursor + 8 + kArrayHeader;
    cursor = ref_rows + kRefRow * refs.count;

    require(list.items[3] == cursor, "FMT.SHAPELIST.LAYOUT", "the name array is not where the layout puts it");
    list_.names_header = type_at(cursor);
    const ArrayHeader names = array_at(cursor + 8, kNameRow);
    list_.names_element = names.element;
    const u64 name_rows = cursor + 8 + kArrayHeader;
    require(name_rows + kNameRow * names.count == list.tail, "FMT.SHAPELIST.LAYOUT", "the name array does not end at the list's tail");

    std::unordered_map<u64, std::pair<int, std::size_t>> object_of;   // payload address -> {pool, index}
    for (int pool = 0; pool < 2; ++pool) {
        for (std::size_t i = 0; i < objects[pool].size(); ++i) object_of.emplace(objects[pool][i].first + 8, std::pair{pool, i});
    }
    std::size_t next_object[2] = {0, 0};
    for (u16 i = 0; i < refs.count; ++i) {
        const u64 row = ref_rows + kRefRow * i;
        ShapeListEntry e;
        e.names = b_.get<u64>(row);
        e.kind = b_.get<u32>(row + 16);
        require(b_.get<u32>(row + 20) == 2u * i, "FMT.SHAPELIST.INDEX", "CShapeRef " + std::to_string(i) + " has the wrong name ordinal");
        const auto found = object_of.find(b_.required_target(row + 8));
        require(found != object_of.end(), "FMT.SHAPELIST.INDEX", "CShapeRef " + std::to_string(i) + " points at no object");
        const auto [pool, index] = found->second;
        require(pool == (e.kind == kSplineKind ? 1 : 0) && index == next_object[pool], "FMT.SHAPELIST.INDEX",
                "CShapeRef " + std::to_string(i) + " points out of object order");
        ++next_object[pool];
        const auto [item, end] = objects[pool][index];
        e.object_type = type_at(item);
        if (pool == 1) read_spline(item + 8, end, e);
        else e.object = b_.slice(item + 8, end);
        list_.shapes.push_back(std::move(e));
    }
    require(next_object[0] == objects[0].size() && next_object[1] == objects[1].size(), "FMT.SHAPELIST.INDEX", "an object has no CShapeRef");

    std::vector<std::vector<std::pair<u64, u32>>> rows_of(list_.shapes.size());   // per shape: {key, tie}
    std::unordered_map<u64, u32> seen;
    i64 previous = 0;
    for (u16 i = 0; i < names.count; ++i) {
        const u64 row = name_rows + kNameRow * i;
        const i64 key = b_.get<i64>(row);
        require(i == 0 || previous <= key, "FMT.SHAPELIST.INDEX", "name row " + std::to_string(i) + " breaks the signed sort");
        previous = key;
        const u64 target = b_.required_target(row + 8);
        require(target >= ref_rows && (target - ref_rows) % kRefRow == 0 && (target - ref_rows) / kRefRow < refs.count,
                "FMT.SHAPELIST.INDEX", "name row " + std::to_string(i) + " points at no CShapeRef");
        rows_of[static_cast<std::size_t>((target - ref_rows) / kRefRow)].emplace_back(static_cast<u64>(key), seen[static_cast<u64>(key)]++);
    }
    for (std::size_t i = 0; i < list_.shapes.size(); ++i) {
        ShapeListEntry& e = list_.shapes[i];
        const auto& rows = rows_of[i];
        require(rows.size() == 2 && (rows[0].first == e.names || rows[1].first == e.names), "FMT.SHAPELIST.INDEX",
                "shape " + std::to_string(i) + " does not have exactly its two name rows");
        const std::size_t names_row = rows[0].first == e.names ? 0 : 1;
        e.names_tie = rows[names_row].second;
        e.key = rows[1 - names_row].first;
        e.key_tie = rows[1 - names_row].second;
    }
    return std::move(list_);
}

struct NameRow {
    i64         key;
    u32         tie;
    std::size_t shape;
    int         names_row;   // 0: the key row, 1: the names row
    bool operator<(const NameRow& o) const { return std::tie(key, tie, shape, names_row) < std::tie(o.key, o.tie, o.shape, o.names_row); }
};

std::vector<NameRow> name_rows(const ShapeList& list) {
    std::vector<NameRow> rows;
    rows.reserve(list.shapes.size() * 2);
    for (std::size_t i = 0; i < list.shapes.size(); ++i) {
        const ShapeListEntry& e = list.shapes[i];
        rows.push_back({static_cast<i64>(e.key), e.key_tie, i, 0});
        rows.push_back({static_cast<i64>(e.names), e.names_tie, i, 1});
    }
    std::sort(rows.begin(), rows.end());
    return rows;
}

class Writer {
public:
    std::vector<u8> out;

    u64 size() const { return out.size(); }
    template <class T>
    void put(T v) {
        const std::size_t at = out.size();
        out.resize(at + sizeof(T));
        std::memcpy(out.data() + at, &v, sizeof(T));
    }
    template <class T>
    void patch(u64 at, T v) { std::memcpy(out.data() + at, &v, sizeof(T)); }
    void zeros(u64 n) { out.resize(out.size() + n, 0); }
    void bytes(const std::vector<u8>& b) { out.insert(out.end(), b.begin(), b.end()); }
    void pointer(u64 at, u64 target) { patch<i64>(at, static_cast<i64>(target) - static_cast<i64>(at)); }
    void put_pointer(u64 target) {
        const u64 at = size();
        zeros(8);
        pointer(at, target);
    }
};

class Encoder {
public:
    explicit Encoder(const ShapeList& list) : list_(list) {
        for (u32 i = 0; i < list.types.size(); ++i) index_.emplace(list.types[i].symbol, i);
    }

    std::vector<u8> run();

private:
    // A repeated key would make IndexOfName's answer for it depend on row order, and the encoder
    // knows how to lay out only the CShapeRef kinds the corpus holds.
    void check_shapes() const {
        std::unordered_map<u64, std::size_t> first_with_key;
        for (std::size_t i = 0; i < list_.shapes.size(); ++i) {
            const ShapeListEntry& e = list_.shapes[i];
            const auto which = [&] { return "shape " + std::to_string(i) + " (key " + hex(e.key) + ", kind " + std::to_string(e.kind) + ")"; };
            if (e.kind > kLastKind) throw Refusal{"FMT.SHAPELIST.KIND", which() + " has a kind outside 0.." + std::to_string(kLastKind)};
            const auto [first, fresh] = first_with_key.emplace(e.key, i);
            if (!fresh) throw Refusal{"FMT.SHAPELIST.DUPLICATE_KEY", which() + " repeats the key of shape " + std::to_string(first->second)};
        }
    }

    u64 type(u64 symbol) const {
        const auto found = index_.find(symbol);
        if (found == index_.end()) throw Refusal{"FMT.SHAPELIST.TYPE", "the list has no type record for symbol " + std::to_string(symbol)};
        return kTypeTable + kTypeRecord * found->second;
    }

    // An array item: its type pointer, then the element type pointer and {16, stride, count, 0}.
    void array_item(u64 header_type, u64 element_type, u16 stride, u16 count) {
        w_.put_pointer(type(header_type));
        w_.put_pointer(type(element_type));
        w_.put<u16>(static_cast<u16>(kArrayHeader));
        w_.put<u16>(stride);
        w_.put<u16>(count);
        w_.put<u16>(0);
    }

    void spline(const ShapeListEntry& e) {
        require(e.object.size() == kSplineSlotOffset - 8 && e.spline_arrays.size() == kSplineArrays, "FMT.SHAPELIST.LAYOUT", "a spline entry has an unmodelled form");
        const u64 at = w_.size();
        w_.zeros(8);
        w_.bytes(e.object);
        const u64 slots = w_.size();
        w_.zeros(8 * kSplineArrays);
        for (std::size_t k = 0; k < kSplineArrays; ++k) {
            const ShapeListArray& a = e.spline_arrays[k];
            require(a.rows.size() == std::size_t{a.stride} * a.count, "FMT.SHAPELIST.LAYOUT", "a spline array's rows do not match its stride and count");
            w_.pointer(slots + 8 * k, w_.size());
            array_item(a.header_type, a.element_type, a.stride, a.count);
            w_.bytes(a.rows);
        }
        w_.pointer(at, w_.size());
        w_.put<u16>(static_cast<u16>(kSplineArrays));
        w_.put<u16>(kSplineSlotOffset);
    }

    // Writes one object pool and records each shape's payload address.
    void pool(u64 header, bool splines, std::vector<u64>& payload_of) {
        std::vector<std::size_t> members;
        for (std::size_t i = 0; i < list_.shapes.size(); ++i) {
            if ((list_.shapes[i].kind == kSplineKind) == splines) members.push_back(i);
        }
        require(members.size() <= 0xFFFF, "FMT.SHAPELIST.LAYOUT", "an object pool holds more than 65535 objects");
        w_.put_pointer(type(header));
        const u64 at = w_.size();
        w_.zeros(8 + 8 * members.size());
        for (std::size_t j = 0; j < members.size(); ++j) {
            const ShapeListEntry& e = list_.shapes[members[j]];
            w_.pointer(at + 8 + 8 * j, w_.size());
            w_.put_pointer(type(e.object_type));
            payload_of[members[j]] = w_.size();
            if (splines) spline(e);
            else w_.bytes(e.object);
        }
        w_.pointer(at, w_.size());
        w_.put<u16>(static_cast<u16>(members.size()));
        w_.put<u16>(8);
    }

    const ShapeList&             list_;
    std::unordered_map<u64, u32> index_;
    Writer                       w_;
};

std::vector<u8> Encoder::run() {
    require(list_.types.size() <= 0xFFFF && index_.size() == list_.types.size(), "FMT.SHAPELIST.TYPE", "the type table is too long or lists a symbol twice");
    check_shapes();
    w_.zeros(32);
    array_item(list_.types_header, list_.types_element, static_cast<u16>(kTypeRecord), static_cast<u16>(list_.types.size()));
    for (const ShapeListType& t : list_.types) {
        w_.put<u64>(t.symbol);
        w_.put<u64>(t.hash);
        if (t.parent) {
            require(*t.parent < list_.types.size(), "FMT.SHAPELIST.TYPE", "a type record's parent is outside the table");
            w_.put_pointer(kTypeTable + kTypeRecord * *t.parent);
        } else {
            w_.put<i64>(0);
        }
    }

    const u64 list_item = w_.size();
    w_.put_pointer(type(list_.list_header));
    const u64 list_at = w_.size();
    if (!list_.populated) {
        require(list_.shapes.empty(), "FMT.SHAPELIST.LAYOUT", "an unpopulated list cannot hold shapes");
        w_.zeros(8);
        w_.pointer(list_at, w_.size());
        w_.put<u16>(0);
        w_.put<u16>(8);
    } else {
        const bool has_splines = std::any_of(list_.shapes.begin(), list_.shapes.end(), [](const ShapeListEntry& e) { return e.kind == kSplineKind; });
        require(!has_splines || list_.splines_header, "FMT.SHAPELIST.LAYOUT", "the list holds a spline but has no spline pool");
        require(list_.shapes.size() <= 0x7FFF, "FMT.SHAPELIST.LAYOUT", "the name array would hold more than 65535 rows");
        const u64 slots = list_at + 8;
        w_.zeros(8 + 8 * 4);
        std::vector<u64> payload_of(list_.shapes.size());
        w_.pointer(slots, w_.size());
        pool(list_.objects_header, false, payload_of);
        if (list_.splines_header) {
            w_.pointer(slots + 8, w_.size());
            pool(*list_.splines_header, true, payload_of);
        }

        w_.pointer(slots + 16, w_.size());
        array_item(list_.refs_header, list_.refs_element, static_cast<u16>(kRefRow), static_cast<u16>(list_.shapes.size()));
        const u64 ref_rows = w_.size();
        for (std::size_t i = 0; i < list_.shapes.size(); ++i) {
            const ShapeListEntry& e = list_.shapes[i];
            w_.put<u64>(e.names);
            w_.put_pointer(payload_of[i]);
            w_.put<u32>(e.kind);
            w_.put<u32>(static_cast<u32>(2 * i));
        }

        w_.pointer(slots + 24, w_.size());
        array_item(list_.names_header, list_.names_element, static_cast<u16>(kNameRow), static_cast<u16>(2 * list_.shapes.size()));
        for (const NameRow& row : name_rows(list_)) {
            w_.put<i64>(row.key);
            w_.put_pointer(ref_rows + kRefRow * row.shape);
        }
        w_.pointer(list_at, w_.size());
        w_.put<u16>(4);
        w_.put<u16>(8);
    }

    w_.pointer(0, w_.size());
    w_.pointer(8, type(list_.root_type));
    w_.pointer(16, 32);
    w_.pointer(24, list_item);
    w_.put<u16>(2);
    w_.put<u16>(16);
    return std::move(w_.out);
}

template <class T>
Result<T> refused(const Refusal& r) {
    return Result<T>(std::vector<Diagnostic>{blocking(r.code, r.message)});
}

}  // namespace

Result<ShapeList> decode_shape_list(std::span<const u8> block) {
    ShapeList list;
    if (block.empty()) {
        list.absent = true;
        return Result<ShapeList>(std::move(list));
    }
    try {
        list = Decoder(block).run();
        const std::vector<u8> again = Encoder(list).run();
        if (!std::equal(again.begin(), again.end(), block.begin(), block.end())) {
            return refused<ShapeList>({"FMT.SHAPELIST.NONCANONICAL", "the block decodes but does not re-encode to the same bytes"});
        }
    } catch (const Refusal& r) {
        return refused<ShapeList>(r);
    }
    return Result<ShapeList>(std::move(list));
}

Result<std::vector<u8>> encode_shape_list(const ShapeList& list) {
    try {
        if (list.absent) {
            require(list.types.empty() && list.shapes.empty(), "FMT.SHAPELIST.LAYOUT", "an absent list cannot hold types or shapes");
            return Result<std::vector<u8>>(std::vector<u8>{});
        }
        return Result<std::vector<u8>>(Encoder(list).run());
    } catch (const Refusal& r) {
        return refused<std::vector<u8>>(r);
    }
}

std::optional<std::size_t> shape_index_of_name(const ShapeList& list, u64 name) {
    const std::vector<NameRow> rows = name_rows(list);
    const i64 key = static_cast<i64>(name);
    std::size_t low = 0, high = rows.size();
    while (low < high) {
        const std::size_t mid = low + (high - low) / 2;
        if (rows[mid].key > key) high = mid;
        else if (rows[mid].key < key) low = mid + 1;
        else return rows[mid].shape;
    }
    return std::nullopt;
}

std::vector<RemovedShape> remove_shapes(ShapeList& list, std::span<const u64> keys) {
    const std::unordered_set<u64> doomed(keys.begin(), keys.end());
    std::vector<RemovedShape> removed;
    std::vector<ShapeListEntry> kept;
    kept.reserve(list.shapes.size());
    for (std::size_t i = 0; i < list.shapes.size(); ++i) {
        if (doomed.contains(list.shapes[i].key)) removed.push_back({i, std::move(list.shapes[i])});
        else kept.push_back(std::move(list.shapes[i]));
    }
    list.shapes = std::move(kept);
    return removed;
}

std::vector<Diagnostic> insert_shapes(ShapeList& list, std::size_t at, std::span<const ShapeListEntry> entries) {
    std::vector<Diagnostic> out;
    if (list.absent) {
        if (!entries.empty()) out.push_back(blocking("SHAPELIST.ABSENT", "this level stores no shape list at all, so it has nowhere to add shapes"));
    } else if (!list.populated) out.push_back(blocking("SHAPELIST.UNPOPULATED", "this list has no shape pools to add to"));
    if (at > list.shapes.size()) out.push_back(blocking("SHAPELIST.INDEX_RANGE", "insert index " + std::to_string(at) + " is past the end (" + std::to_string(list.shapes.size()) + ")"));
    std::unordered_set<u64> symbols, keys;
    for (const ShapeListType& t : list.types) symbols.insert(t.symbol);
    for (const ShapeListEntry& e : list.shapes) keys.insert(e.key);
    for (const ShapeListEntry& e : entries) {
        const std::string which = "shape " + std::to_string(e.key);
        if (!keys.insert(e.key).second) out.push_back(blocking("SHAPELIST.DUPLICATE_KEY", which + " is already in the list"));
        if (!symbols.contains(e.object_type)) out.push_back(blocking("SHAPELIST.TYPE_ABSENT", which + ": the list has no type record for its object"));
        if (e.kind == kSplineKind) {
            if (!list.splines_header) out.push_back(blocking("SHAPELIST.NO_SPLINE_POOL", which + " is a spline and this list has no spline pool"));
            bool well_formed = e.object.size() == kSplineSlotOffset - 8 && e.spline_arrays.size() == kSplineArrays;
            for (const ShapeListArray& a : e.spline_arrays) {
                well_formed = well_formed && a.rows.size() == std::size_t{a.stride} * a.count && symbols.contains(a.header_type) && symbols.contains(a.element_type);
            }
            if (!well_formed) out.push_back(blocking("SHAPELIST.SPLINE_FORM", which + " is a malformed spline"));
        } else if (!e.spline_arrays.empty()) {
            out.push_back(blocking("SHAPELIST.SPLINE_FORM", which + " carries spline arrays but is not a spline"));
        }
    }
    if (list.shapes.size() + entries.size() > 0x7FFF) out.push_back(blocking("SHAPELIST.TOO_MANY", "the list would exceed 32767 shapes"));
    if (!out.empty()) return out;
    list.shapes.insert(list.shapes.begin() + static_cast<std::ptrdiff_t>(at), entries.begin(), entries.end());
    return out;
}

namespace {

struct StockType {
    u64 symbol;
    u64 hash;
    int parent;   // index into kStockTypes; -1 on the root type
};

// mpl_arena_a's type table, the only kind of stock table that lists all 26 records.
constexpr StockType kStockTypes[] = {
    {0xC39191EA231762FAull, 0x9A5F2C7AC214E6BEull, 17}, {0x25E595072CED8160ull, 0xA61706795BD4E644ull, 18},
    {0x246CE2D3F783D1CFull, 0xAE7A789E92365E3Dull, 4},  {0x32F49A163BED857Full, 0xB10609684CD4E25Bull, 18},
    {0xE32DC7DCD09741B4ull, 0xB106096F57DEE646ull, 18}, {0x3474E6D7EB8DD3DEull, 0xBE627C9A8E385C2Cull, 23},
    {0x34F937E724A9D5CCull, 0xC90BB9E2C9C7B332ull, 18}, {0x34F937E73AA5C7D4ull, 0xC90BB9E2D7CBA12Aull, 17},
    {0x41D2D42D162A091Bull, 0xC90BB9E2DFC3A63Full, 23}, {0x41D2D42D1226151Bull, 0xCD07A5E2DFC3A63Full, 13},
    {0x359167E38D14CBE7ull, 0xCE78C1715BDDCA7Bull, 3},  {0x2B9D72F68D09C5EAull, 0xD074D4645BC0C476ull, 5},
    {0x833D0172EC675909ull, 0xDAF3BCE20D64DD4Dull, 3},  {0x6D712F475BDAED6Full, 0xE767B50A3E6F629Dull, 18},
    {0x453964C03C982FF6ull, 0xF34B7E35B74DD572ull, 18}, {0xD498273355042783ull, 0x1A089F982612B25Bull, 3},
    {0x088C7259DBB6C6F6ull, 0x2B674F7740A0E248ull, 23}, {0x2FD39691527D449Eull, 0x35E98D1925F69772ull, 18},
    {0x2FD396915C75448Full, 0x35E98D192BFE9763ull, -1}, {0xC8E8D0B1A892EDF2ull, 0x35EF9B0F2DFE9067ull, 13},
    {0x8944FEE5A2101DB3ull, 0x47D4464ED106886Bull, 3},  {0xE32DC7CAD6864AA4ull, 0x51843B93A11050E3ull, 13},
    {0x49A211F01C9B9C09ull, 0x55C6AC8787927939ull, 13}, {0x7C9EE7C5C7351840ull, 0x5F75DAEB5C233CFEull, 18},
    {0xB86AA82BB731124Bull, 0x649CDDE08403B251ull, 3},  {0xD39B36DE5D83EF20ull, 0x65E92C2BD65615A4ull, 18},
};
constexpr u64 kStockObjectsHeader = 0xC39191EA231762FAull;
constexpr u64 kStockSplinesHeader = 0x34F937E73AA5C7D4ull;
constexpr u64 kStockRefsHeader = 0x359167E38D14CBE7ull;
constexpr u64 kStockRefsElement = 0x25E595072CED8160ull;
constexpr u64 kStockNamesHeader = 0xD498273355042783ull;
constexpr u64 kStockNamesElement = 0xD39B36DE5D83EF20ull;

std::optional<u32> provide_type(ShapeList& list, std::unordered_map<u64, u32>& index, u64 symbol) {
    if (const auto it = index.find(symbol); it != index.end()) return it->second;
    const auto stock = std::find_if(std::begin(kStockTypes), std::end(kStockTypes), [&](const StockType& t) { return t.symbol == symbol; });
    if (stock == std::end(kStockTypes)) return std::nullopt;
    std::optional<u32> parent;
    if (stock->parent >= 0) parent = provide_type(list, index, kStockTypes[stock->parent].symbol);
    const u32 at = static_cast<u32>(list.types.size());
    list.types.push_back({symbol, stock->hash, parent});
    index.emplace(symbol, at);
    return at;
}

}  // namespace

void provide_stock_types(ShapeList& list, std::span<const ShapeListEntry> entries) {
    if (entries.empty() || list.absent) return;
    if (!list.populated) {
        list.populated = true;
        list.objects_header = kStockObjectsHeader;
        list.refs_header = kStockRefsHeader;
        list.refs_element = kStockRefsElement;
        list.names_header = kStockNamesHeader;
        list.names_element = kStockNamesElement;
    }
    const bool has_spline = std::any_of(entries.begin(), entries.end(), [](const ShapeListEntry& e) { return e.kind == kSplineKind; });
    if (has_spline && !list.splines_header) list.splines_header = kStockSplinesHeader;

    std::unordered_map<u64, u32> index;
    for (u32 i = 0; i < list.types.size(); ++i) index.emplace(list.types[i].symbol, i);
    for (const u64 symbol : {list.root_type, list.types_header, list.types_element, list.list_header, list.objects_header,
                             list.splines_header.value_or(0), list.refs_header, list.refs_element, list.names_header, list.names_element}) {
        if (symbol != 0) provide_type(list, index, symbol);
    }
    for (const ShapeListEntry& e : entries) {
        provide_type(list, index, e.object_type);
        for (const ShapeListArray& a : e.spline_arrays) {
            provide_type(list, index, a.header_type);
            provide_type(list, index, a.element_type);
        }
    }
}

}  // namespace echo::codecs
