#include <echo/codecs/visibility_resource.hpp>

#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_set>

namespace echo::codecs {
namespace {

ResourceEmitter emitter_of(std::string_view type_name, std::string_view spec_name) {
    ResourceEmitter out;
    out.type_name = type_name;
    out.type = registry::type_key_of_name(type_name);
    const std::optional<SpecId> spec = registry::spec_by_name(spec_name);
    out.layout = spec.has_value() ? *spec : kNoSpec;
    return out;
}

template <class T>
Result<T> refuse(std::string_view subject, std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = std::string(subject);
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

class Reader {
public:
    explicit Reader(std::span<const u8> bytes) : bytes_(bytes) {}

    template <class T>
    bool get(T& out) {
        if (bytes_.size() - cursor_ < sizeof(T)) return false;
        std::memcpy(&out, bytes_.data() + cursor_, sizeof(T));
        cursor_ += sizeof(T);
        return true;
    }

    template <class Row>
    bool table(std::vector<Row>& out) {
        u32 count = 0;
        if (!get(count) || (bytes_.size() - cursor_) / sizeof(Row) < count) return false;
        out.resize(count);
        if (count != 0) std::memcpy(out.data(), bytes_.data() + cursor_, count * sizeof(Row));
        cursor_ += count * sizeof(Row);
        return true;
    }

    bool at_end() const { return cursor_ == bytes_.size(); }

private:
    std::span<const u8> bytes_;
    std::size_t         cursor_{0};
};

class Writer {
public:
    template <class T>
    void put(const T& value) {
        const auto* p = reinterpret_cast<const u8*>(&value);
        bytes.insert(bytes.end(), p, p + sizeof(T));
    }

    template <class Row>
    void table(const std::vector<Row>& rows) {
        put(static_cast<u32>(rows.size()));
        const auto* p = reinterpret_cast<const u8*>(rows.data());
        bytes.insert(bytes.end(), p, p + rows.size() * sizeof(Row));
    }

    std::vector<u8> bytes;
};

constexpr std::string_view kVisibility = "CGVisibilityResourceWin10";
constexpr std::string_view kOccluderCr = "COccluderMeshCRWin10";

Vec3 rotate(Quat q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const auto cross = [](Vec3 a, Vec3 b) {
        return Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    };
    const Vec3 t = cross(u, v);
    const Vec3 t2{2.f * t.x, 2.f * t.y, 2.f * t.z};
    const Vec3 c = cross(u, t2);
    return {v.x + q.w * t2.x + c.x, v.y + q.w * t2.y + c.y, v.z + q.w * t2.z + c.z};
}

// As CGVisibility::Query's per-volume helper: (half + local) * cells / (2 * half), clamped to the grid.
u32 cell_on_axis(f32 local, f32 half, u32 cells) {
    const int i = static_cast<int>((half + local) * static_cast<f32>(cells) / (half + half));
    return static_cast<u32>(std::clamp(i, 0, static_cast<int>(cells) - 1));
}

u64 grid_cells(const VisibilityGrid& g) { return static_cast<u64>(g.x) * g.y * g.z; }

bool get_bit(const std::vector<u32>& words, u64 word_base, u32 bit) {
    return (words[static_cast<std::size_t>(word_base + bit / 32)] >> (bit % 32) & 1u) != 0;
}

void set_bit(std::vector<u32>& words, u64 word_base, u32 bit) {
    words[static_cast<std::size_t>(word_base + bit / 32)] |= 1u << (bit % 32);
}

// Where each object of a remapped string takes its bit from: an old bit, or one of two fixed states.
constexpr u32 kOpenEverywhere = ~0u;        // set in every string
constexpr u32 kNeverListed = ~0u - 1;       // clear in every string

// Rebuilds `strings` bit strings of `old_words` words into strings of `new_words` words, object by
// object, through `source` (new object -> old bit or a fixed state).
std::vector<u32> remap_strings(const std::vector<u32>& old_bits, u32 old_words, u32 new_words, const std::vector<u32>& source) {
    if (old_words == 0) return {};
    const u64 strings = old_bits.size() / old_words;
    std::vector<u32> out(static_cast<std::size_t>(strings * new_words), 0u);
    for (u64 s = 0; s < strings; ++s) {
        const u64 old_base = s * old_words;
        const u64 new_base = s * new_words;
        for (u32 bit = 0; bit < source.size(); ++bit) {
            const u32 from = source[bit];
            if (from == kOpenEverywhere || (from != kNeverListed && get_bit(old_bits, old_base, from))) set_bit(out, new_base, bit);
        }
    }
    return out;
}

}  // namespace

const ResourceEmitter& visibility_emitter() noexcept {
    static const ResourceEmitter e = emitter_of(kVisibility, "SR-FMT-CGVISIBILITYRESOURCEWIN10");
    return e;
}

const ResourceEmitter& occluder_mesh_cr_emitter() noexcept {
    static const ResourceEmitter e = emitter_of(kOccluderCr, "SR-FMT-COCCLUDERMESHCRWIN10");
    return e;
}

u64 VisibilityResource::cell_count() const {
    u64 cells = 0;
    for (const VisibilityGrid& g : grids) cells += grid_cells(g);
    return cells;
}

u32 VisibilityResource::object_count() const {
    u32 total = 0;
    for (const VisibilityCategory& c : categories) total += c.count;
    return total;
}

Result<VisibilityResource> decode_visibility_resource(std::span<const u8> bytes) {
    VisibilityResource v;
    Reader r(bytes);
    if (!r.table(v.bits) || !r.table(v.grids) || !r.table(v.volumes) || !r.table(v.regions)
        || !r.table(v.shadow_bits) || !r.table(v.cascade_bits) || !r.table(v.cascade_rows)
        || !r.get(v.categories) || !r.get(v.string_words) || !r.get(v.shadow_lights)) {
        return refuse<VisibilityResource>(kVisibility, "FMT.VIS.SHORT", "a table runs past the end of the file");
    }
    if (!r.at_end()) {
        return refuse<VisibilityResource>(kVisibility, "FMT.VIS.CLOSURE", "bytes remain after the last member");
    }
    if (v.grids.size() != v.volumes.size()) {
        return refuse<VisibilityResource>(kVisibility, "FMT.VIS.GRIDS", "grid and volume counts differ");
    }
    u32 next = 0;
    for (const VisibilityCategory& c : v.categories) {
        if (c.offset != next) {
            return refuse<VisibilityResource>(kVisibility, "FMT.VIS.CATEGORIES", "category offsets are not contiguous");
        }
        next += c.count;
    }
    const u64 cells = v.cell_count();
    // A model's own PVS has no cells and a zero string size; the engine sizes its flags from the
    // object count then (CGVisibility::VisibilityStringSize).
    if (cells != 0 && static_cast<u64>(v.string_words) * 32 < next) {
        return refuse<VisibilityResource>(kVisibility, "FMT.VIS.STRING", "the bit string is shorter than the object count");
    }
    if (v.bits.size() != cells * v.string_words || v.shadow_bits.size() != cells * v.shadow_lights * v.string_words
        || v.cascade_bits.size() != cells * v.cascade_rows.size() * v.string_words) {
        return refuse<VisibilityResource>(kVisibility, "FMT.VIS.CELLS",
                                          "a bit table is not cells x strings x string_words words");
    }
    return v;
}

std::vector<u8> encode_visibility_resource(const VisibilityResource& v) {
    Writer w;
    w.table(v.bits);
    w.table(v.grids);
    w.table(v.volumes);
    w.table(v.regions);
    w.table(v.shadow_bits);
    w.table(v.cascade_bits);
    w.table(v.cascade_rows);
    w.put(v.categories);
    w.put(v.string_words);
    w.put(v.shadow_lights);
    return std::move(w.bytes);
}

namespace {

Vec3 box_local(const VisibilityBox& box, Vec3 p) {
    const Quat inverse{-box.rotation.x, -box.rotation.y, -box.rotation.z, box.rotation.w};
    return rotate(inverse, {p.x - box.centre.x, p.y - box.centre.y, p.z - box.centre.z});
}

bool inside_half(Vec3 local, Vec3 half) {
    return std::fabs(local.x) <= half.x && std::fabs(local.y) <= half.y && std::fabs(local.z) <= half.z;
}

}  // namespace

bool visibility_box_holds(const VisibilityBox& box, Vec3 p) { return inside_half(box_local(box, p), box.half); }

std::vector<u64> visibility_cells_at(const VisibilityResource& v, Vec3 p) {
    std::vector<u64> cells;
    u64 base = 0;
    for (std::size_t i = 0; i < v.volumes.size(); ++i) {
        const VisibilityBox& box = v.volumes[i];
        const VisibilityGrid& g = v.grids[i];
        const Vec3 local = box_local(box, p);
        if (inside_half(local, box.half) && g.x != 0 && g.y != 0 && g.z != 0) {
            cells.push_back(base + cell_on_axis(local.x, box.half.x, g.x)
                            + static_cast<u64>(cell_on_axis(local.y, box.half.y, g.y)) * g.x
                            + static_cast<u64>(cell_on_axis(local.z, box.half.z, g.z)) * g.x * g.y);
        }
        base += grid_cells(g);
    }
    return cells;
}

std::vector<u32> visibility_regions_at(const VisibilityResource& v, Vec3 p) {
    std::vector<u32> out;
    for (std::size_t i = 0; i < v.regions.size(); ++i) {
        if (inside_half(box_local(v.regions[i], p), v.regions[i].half)) out.push_back(static_cast<u32>(i));
    }
    return out;
}

bool visibility_bit(const VisibilityResource& v, u64 cell, std::size_t category, u32 index) {
    if (category >= kVisibilityCategories || index >= v.categories[category].count) return false;
    if (v.grids.empty()) return true;
    const u32 bit = v.categories[category].offset + index;
    if (cell >= v.cell_count() || bit / 32 >= v.string_words) return false;
    return get_bit(v.bits, cell * v.string_words, bit);
}

VisibilityResource remap_visibility(const VisibilityResource& stock, const VisibilityRemap& remap) {
    VisibilityResource out = stock;
    u32 next = 0;
    for (std::size_t k = 0; k < kVisibilityCategories; ++k) {
        out.categories[k].offset = next;
        if (k == kStaticInstanceCategory) out.categories[k].count = static_cast<u32>(remap.instance_source.size());
        if (k == kActorCategory) out.categories[k].count += remap.appended_actors;
        if (k == kLightCategory && !remap.light_source.empty()) out.categories[k].count = static_cast<u32>(remap.light_source.size());
        if (k == kVolumeLightCategory && !remap.volume_source.empty()) out.categories[k].count = static_cast<u32>(remap.volume_source.size());
        next += out.categories[k].count;
    }
    out.string_words = std::max(stock.string_words, (next + 31) / 32);

    // An object casts or it does not; where it stands only decides which lights it falls under. So an
    // opened object joins the shadow strings only if the stock PVS lists it as a caster somewhere.
    std::vector<bool> stock_caster(static_cast<std::size_t>(stock.string_words) * 32, false);
    for (const std::vector<u32>* strings : {&stock.shadow_bits, &stock.cascade_bits}) {
        for (std::size_t w = 0; w < strings->size(); ++w) {
            for (u32 b = 0; b < 32; ++b) {
                if ((*strings)[w] >> b & 1u) stock_caster[(w % stock.string_words) * 32 + b] = true;
            }
        }
    }

    std::vector<bool> moved_actor(stock.categories[kActorCategory].count, false);
    for (u32 i : remap.moved_actors) {
        if (i < moved_actor.size()) moved_actor[i] = true;
    }
    std::vector<u32> source;
    std::vector<u32> shadow_source;
    source.reserve(next);
    shadow_source.reserve(next);
    for (std::size_t k = 0; k < kVisibilityCategories; ++k) {
        const VisibilityCategory& old = stock.categories[k];
        if (k == kStaticInstanceCategory) {
            for (const std::optional<u32>& row : remap.instance_source) {
                source.push_back(row.has_value() ? old.offset + *row : kOpenEverywhere);
            }
            shadow_source.insert(shadow_source.end(), source.end() - remap.instance_source.size(), source.end());
            continue;
        }
        const bool open_all = remap.open_other_categories && k != kRegionCategory;
        if (k == kVolumeLightCategory && !remap.volume_source.empty()) {
            for (const std::optional<u32>& row : remap.volume_source) {
                const bool known = row.has_value() && *row < old.count;
                const u32  bit = known ? old.offset + *row : 0;
                source.push_back(!known || open_all ? kOpenEverywhere : bit);
                shadow_source.push_back(!known ? kNeverListed : open_all && stock_caster[bit] ? kOpenEverywhere : bit);
            }
            continue;
        }
        if (k == kLightCategory && !remap.light_source.empty()) {
            // R2-2: a light the PVS never saw is seen from every cell but was never traced as a caster.
            for (const std::optional<u32>& row : remap.light_source) {
                if (!row.has_value() || *row >= old.count) {
                    source.push_back(kOpenEverywhere);
                    shadow_source.push_back(kNeverListed);
                    continue;
                }
                const u32 bit = old.offset + *row;
                source.push_back(open_all ? kOpenEverywhere : bit);
                shadow_source.push_back(open_all && stock_caster[bit] ? kOpenEverywhere : bit);
            }
            continue;
        }
        for (u32 i = 0; i < old.count; ++i) {
            const u32 bit = old.offset + i;
            const bool open = open_all || (k == kActorCategory && moved_actor[i]);
            source.push_back(open ? kOpenEverywhere : bit);
            shadow_source.push_back(open && stock_caster[bit] ? kOpenEverywhere : bit);
        }
        if (k == kActorCategory) {
            source.insert(source.end(), remap.appended_actors, kOpenEverywhere);
            shadow_source.insert(shadow_source.end(), remap.appended_actors, kOpenEverywhere);
        }
    }

    out.bits = remap_strings(stock.bits, stock.string_words, out.string_words, source);
    out.shadow_bits = remap_strings(stock.shadow_bits, stock.string_words, out.string_words, shadow_source);
    out.cascade_bits = remap_strings(stock.cascade_bits, stock.string_words, out.string_words, shadow_source);

    // A cell's shadow strings are one block, light by light: CGVisibility's per-volume query ORs
    // lights * string_words words from cell * lights * string_words into the frame's shadow table,
    // and QueryShadowLight hands light l the words from l * string_words [libr15 18ebfac, 18c2408].
    const u64 cells = stock.cell_count();
    const u64 shadows_per_cell = stock.shadow_lights;
    const u64 cascades_per_cell = cells == 0 || stock.string_words == 0
                                      ? 0
                                      : stock.cascade_bits.size() / stock.string_words / cells;
    const auto lists = [&](const std::vector<u32>& strings, u64 cell, u64 per_cell, u32 bit) {
        for (u64 l = 0; l < per_cell; ++l) {
            if (get_bit(strings, (cell * per_cell + l) * stock.string_words, bit)) return true;
        }
        return false;
    };
    // Light l's casters over every cell: what the bake found within that light's reach. The engine
    // draws a light's string into its shadow map as listed, so opening a cell's shadow strings to
    // every object would draw the whole level once per light.
    const auto light_unions = [&](const std::vector<u32>& strings, u64 per_cell) {
        std::vector<u32> unions(static_cast<std::size_t>(per_cell * out.string_words), 0u);
        for (std::size_t w = 0; w < strings.size(); ++w) {
            const u64 slot = w / out.string_words % per_cell;
            unions[static_cast<std::size_t>(slot * out.string_words + w % out.string_words)] |= strings[w];
        }
        return unions;
    };
    const std::vector<u32> shadow_unions = light_unions(out.shadow_bits, shadows_per_cell);
    const std::vector<u32> cascade_unions = light_unions(out.cascade_bits, cascades_per_cell);
    const auto open_to_unions = [&](std::vector<u32>& strings, const std::vector<u32>& unions, u64 cell, u64 per_cell) {
        const std::size_t words = static_cast<std::size_t>(per_cell * out.string_words);
        const std::size_t base = static_cast<std::size_t>(cell) * words;
        for (std::size_t w = 0; w < words; ++w) strings[base + w] |= unions[w];
    };

    const VisibilityCategory& regions = out.categories[kRegionCategory];
    for (u64 cell = 0; cell < cells; ++cell) {
        bool exposed = remap.open_every_cell;
        for (std::size_t v = 0; v < remap.vacated.size() && !exposed; ++v) {
            const VisibilityObject& o = remap.vacated[v];
            if (o.category >= kVisibilityCategories || o.index >= stock.categories[o.category].count) continue;
            const u32 bit = stock.categories[o.category].offset + o.index;
            exposed = get_bit(stock.bits, cell * stock.string_words, bit) || lists(stock.shadow_bits, cell, shadows_per_cell, bit)
                      || lists(stock.cascade_bits, cell, cascades_per_cell, bit);
        }
        if (!exposed) continue;
        for (u32 bit = 0; bit < next; ++bit) {
            if (bit < regions.offset || bit >= regions.offset + regions.count) set_bit(out.bits, cell * out.string_words, bit);
        }
        open_to_unions(out.shadow_bits, shadow_unions, cell, shadows_per_cell);
        open_to_unions(out.cascade_bits, cascade_unions, cell, cascades_per_cell);
    }
    return out;
}

VisibilityResource all_visible(const VisibilityResource& stock, const ExportedCounts& exported) {
    VisibilityResource out = stock;
    out.categories[kActorCategory].count = std::max(out.categories[kActorCategory].count, exported.actors);
    if (exported.light_rows) out.categories[kLightCategory].count = *exported.light_rows;
    if (exported.static_instances) out.categories[kStaticInstanceCategory].count = *exported.static_instances;
    if (exported.mesh_rows) out.categories[kMeshCategory].count = *exported.mesh_rows;
    if (exported.volume_rows) out.categories[kVolumeLightCategory].count = *exported.volume_rows;
    u32 next = 0;
    for (VisibilityCategory& c : out.categories) {
        c.offset = next;
        next += c.count;
    }
    out.string_words = std::max(out.string_words, (next + 31) / 32);
    out.bits.clear();
    out.grids.clear();
    out.volumes.clear();
    out.shadow_bits.clear();
    out.cascade_bits.clear();
    return out;
}

VisibilityBox catch_all_region() noexcept {
    return {{0.f, 0.f, 0.f}, {0.f, 0.f, 0.f, 1.f}, {kCatchAllHalf, kCatchAllHalf, kCatchAllHalf}};
}

VisibilityResource all_visible_safe(const VisibilityResource* stock, const ExportedCounts& exported) {
    VisibilityResource base = stock ? *stock : VisibilityResource{};
    base.regions.push_back(catch_all_region());
    ++base.categories[kRegionCategory].count;
    return all_visible(base, exported);
}

Result<OccluderMeshTable> decode_occluder_mesh_cr(std::span<const u8> bytes) {
    OccluderMeshTable t;
    if (bytes.size() < kOccluderHeaderBytes) {
        return refuse<OccluderMeshTable>(kOccluderCr, "FMT.OCC.SHORT", "shorter than the table header");
    }
    std::memcpy(t.header.data(), bytes.data(), kOccluderHeaderBytes);
    u64 payload = 0, count = 0, capacity = 0;
    std::memcpy(&payload, t.header.data() + 8, sizeof payload);
    std::memcpy(&count, t.header.data() + 40, sizeof count);
    std::memcpy(&capacity, t.header.data() + 48, sizeof capacity);
    if (count != capacity || payload != count * sizeof(OccluderMeshRow)
        || bytes.size() - kOccluderHeaderBytes != payload) {
        return refuse<OccluderMeshTable>(kOccluderCr, "FMT.OCC.CLOSURE",
                                         "header size and count do not account for the file");
    }
    t.rows.resize(static_cast<std::size_t>(count));
    if (count != 0) std::memcpy(t.rows.data(), bytes.data() + kOccluderHeaderBytes, payload);
    return t;
}

std::vector<u8> encode_occluder_mesh_cr(const OccluderMeshTable& t) {
    std::array<u8, 56> header = t.header;
    const u64 count = t.rows.size();
    const u64 payload = count * sizeof(OccluderMeshRow);
    std::memcpy(header.data() + 8, &payload, sizeof payload);
    std::memcpy(header.data() + 40, &count, sizeof count);
    std::memcpy(header.data() + 48, &count, sizeof count);
    std::vector<u8> out(header.begin(), header.end());
    const auto* p = reinterpret_cast<const u8*>(t.rows.data());
    out.insert(out.end(), p, p + payload);
    return out;
}

namespace {

constexpr FieldId kBytesField{1};
constexpr FieldId kIdentityRowsField{2};

const model::OpaqueRawField* field_of(const model::OpaqueBody& body, FieldId id) {
    for (const model::OpaqueRawField& f : body.fields) {
        if (f.id == id) return &f;
    }
    return nullptr;
}

template <class T>
Result<T> malformed(std::string_view type_name, std::string what) {
    return refuse<T>(type_name, "PER.OPAQUE.MALFORMED",
                     "the project's " + std::string(type_name) + " model is malformed (" + what + ")");
}

}  // namespace

model::OpaqueBody visibility_model_to_body(std::vector<u8> stock_bytes) {
    model::OpaqueBody body;
    body.layout = visibility_emitter().layout;
    body.fields.push_back({kBytesField, registry::ValueKind::Bytes, std::move(stock_bytes)});
    return body;
}

Result<std::vector<u8>> visibility_model_from_body(const model::OpaqueBody& body) {
    const model::OpaqueRawField* bytes = field_of(body, kBytesField);
    if (bytes == nullptr) return malformed<std::vector<u8>>(kVisibility, "the file bytes are missing");
    return bytes->bytes;
}

Result<model::OpaqueBody> occluder_model_to_body(std::span<const u8> stock_bytes, u64 level_hash) {
    Result<OccluderMeshTable> decoded = decode_occluder_mesh_cr(stock_bytes);
    if (!decoded.has_value()) {
        return Result<model::OpaqueBody>(
            std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end()));
    }
    OccluderMeshTable& table = decoded.value();
    std::vector<u32> identity_rows;
    for (u32 i = 0; i < table.rows.size(); ++i) {
        if (table.rows[i].mesh_resource != level_hash) continue;
        table.rows[i].mesh_resource = 0;
        identity_rows.push_back(i);
    }
    const std::vector<u8> stored = encode_occluder_mesh_cr(table);
    for (std::size_t at = 0; at + sizeof level_hash <= stored.size(); ++at) {
        if (std::memcmp(stored.data() + at, &level_hash, sizeof level_hash) == 0) {
            return refuse<model::OpaqueBody>(kOccluderCr, "IMP.OCC.IDENTITY",
                                             "the level's hash appears outside a mesh_resource field");
        }
    }
    std::vector<u8> rows(identity_rows.size() * sizeof(u32));
    if (!rows.empty()) std::memcpy(rows.data(), identity_rows.data(), rows.size());
    model::OpaqueBody body;
    body.layout = occluder_mesh_cr_emitter().layout;
    body.fields.push_back({kBytesField, registry::ValueKind::Bytes, stored});
    body.fields.push_back({kIdentityRowsField, registry::ValueKind::Bytes, std::move(rows)});
    return body;
}

Result<OccluderMeshModel> occluder_model_from_body(const model::OpaqueBody& body) {
    const model::OpaqueRawField* bytes = field_of(body, kBytesField);
    const model::OpaqueRawField* rows = field_of(body, kIdentityRowsField);
    if (bytes == nullptr || rows == nullptr || rows->bytes.size() % sizeof(u32) != 0) {
        return malformed<OccluderMeshModel>(kOccluderCr, "a field is missing or truncated");
    }
    Result<OccluderMeshTable> table = decode_occluder_mesh_cr(bytes->bytes);
    if (!table.has_value()) {
        return Result<OccluderMeshModel>(
            std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end()));
    }
    OccluderMeshModel model;
    model.table = std::move(table.value());
    model.identity_rows.resize(rows->bytes.size() / sizeof(u32));
    if (!rows->bytes.empty()) std::memcpy(model.identity_rows.data(), rows->bytes.data(), rows->bytes.size());
    for (std::size_t i = 0; i < model.identity_rows.size(); ++i) {
        if (model.identity_rows[i] >= model.table.rows.size() || (i > 0 && model.identity_rows[i] <= model.identity_rows[i - 1])) {
            return malformed<OccluderMeshModel>(kOccluderCr, "an identity row is out of range or out of order");
        }
    }
    return model;
}

namespace {
bool g_split_visibility_rule = true;
}

void set_split_visibility_rule(bool enabled) noexcept { g_split_visibility_rule = enabled; }

std::unordered_set<u64> geometry_changed_actors(const model::Document& doc) {
    std::unordered_set<u64> out;
    const std::optional<FieldId> asset_field = record_field_id(static_instance_system(), "asset");
    if (!g_split_visibility_rule || !asset_field) return out;
    std::unordered_set<u64> cut;
    for (const model::Resource& r : doc.resources) {
        const auto* edit = std::get_if<model::ModelEditBody>(&r.body);
        const auto* mesh = std::get_if<model::MeshBody>(&r.body);
        if ((edit != nullptr && !edit->kept.empty()) || (mesh != nullptr && mesh->geometry_cut)) cut.insert(static_cast<u64>(r.name));
    }
    if (cut.empty()) return out;
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& comp : actor.components) {
            if (comp.system != static_instance_system()) continue;
            for (const auto& [id, value] : comp.fields) {
                const auto* asset = id == *asset_field ? std::get_if<Symbol64>(&value.v) : nullptr;
                if (asset != nullptr && cut.contains(static_cast<u64>(*asset))) out.insert(static_cast<u64>(actor.nodeid));
            }
        }
    }
    return out;
}

Result<OccluderMeshModel> exported_occluders(const model::Document& doc, const model::OpaqueBody& body) {
    Result<OccluderMeshModel> decoded = occluder_model_from_body(body);
    if (!decoded.has_value()) return decoded;
    OccluderMeshModel& model = decoded.value();

    const bool inherited_dropped = stock_world_removed(doc);
    std::unordered_set<u64> deleted;
    const model::Resource* scene = inherited_dropped ? nullptr : table_state(doc, scene_emitter().type_name);
    if (const auto* scene_body = scene != nullptr ? std::get_if<model::OpaqueBody>(&scene->body) : nullptr) {
        Result<ImportPoses> scene_poses = scene_import_poses_from_body(*scene_body);
        if (!scene_poses.has_value()) {
            return Result<OccluderMeshModel>(std::vector<Diagnostic>(scene_poses.diagnostics().begin(), scene_poses.diagnostics().end()));
        }
        for (const auto& [nodeid, pose] : scene_poses.value()) deleted.insert(nodeid);
        for (const model::Actor& actor : doc.actors) deleted.erase(static_cast<u64>(actor.nodeid));
    }
    // A cut occluder over a hole would hide what the hole shows; an occluder is only an optimisation.
    deleted.merge(geometry_changed_actors(doc));
    for (const u64 swapped : model_swapped_actors(doc)) deleted.insert(swapped);   // its stock occluder is the old model's

    std::vector<OccluderMeshRow> kept;
    std::vector<u32> identity_rows;
    std::size_t next_identity = 0;
    for (u32 i = 0; i < model.table.rows.size(); ++i) {
        const bool names_level = next_identity < model.identity_rows.size() && model.identity_rows[next_identity] == i;
        if (names_level) ++next_identity;
        if (inherited_dropped || deleted.contains(model.table.rows[i].actor)) continue;
        if (names_level) identity_rows.push_back(static_cast<u32>(kept.size()));
        kept.push_back(model.table.rows[i]);
    }
    model.table.rows = std::move(kept);
    model.identity_rows = std::move(identity_rows);
    return decoded;
}

}  // namespace echo::codecs
