#include <echo/codecs/matbvh_resource.hpp>

#include <algorithm>
#include <cstring>
#include <string>

namespace echo::codecs {
namespace {

constexpr std::size_t kHeaderBytes = 64;
constexpr std::size_t kEntryBytes = 16;
constexpr u64 kGrowChunk = 32;

Diagnostic blocking(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CMaterialTypesBVHResourceWin10";
    return d;
}

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{blocking(std::move(code), std::move(message))});
}

u64 rd_u64(std::span<const u8> b, std::size_t o) noexcept {
    u64 v = 0;
    std::memcpy(&v, b.data() + o, 8);
    return v;
}

u64 key_of(const MaterialTypeEntry& e) noexcept { return (u64{e.geom_id} << 32) | e.prim_id; }

std::vector<u8> header_for(u64 count) {
    std::vector<u8> h(kHeaderBytes, 0);
    const u64 size = count * kEntryBytes;
    const u32 flags = 1;
    std::memcpy(h.data() + 8, &size, 8);
    std::memcpy(h.data() + 28, &flags, 4);
    std::memcpy(h.data() + 32, &kGrowChunk, 8);
    std::memcpy(h.data() + 40, &count, 8);
    std::memcpy(h.data() + 48, &count, 8);
    return h;
}

// Index of the first entry whose key is not strictly above its predecessor, or entries.size().
std::size_t first_out_of_order(const std::vector<MaterialTypeEntry>& entries) {
    for (std::size_t i = 1; i < entries.size(); ++i) {
        if (key_of(entries[i]) <= key_of(entries[i - 1])) return i;
    }
    return entries.size();
}

}  // namespace

Result<MaterialTypesResource> decode_material_types_resource(std::span<const u8> bytes) {
    if (bytes.size() < kHeaderBytes) {
        return refuse<MaterialTypesResource>("MATBVH.SHORT", "the file is shorter than its 64-byte header");
    }
    const u64 count = rd_u64(bytes, 48);
    if (count > (bytes.size() - kHeaderBytes) / kEntryBytes || kHeaderBytes + count * kEntryBytes != bytes.size()) {
        return refuse<MaterialTypesResource>("MATBVH.CLOSURE", "64 + 16 x " + std::to_string(count)
                                                                   + " entries is not the file size "
                                                                   + std::to_string(bytes.size()));
    }
    if (!std::ranges::equal(bytes.first(kHeaderBytes), header_for(count))) {
        return refuse<MaterialTypesResource>("MATBVH.HEADER",
                                             "the descriptor differs from the stock form (size 16n, flags 1, grow 32, "
                                             "capacity = count = n, the rest zero)");
    }
    MaterialTypesResource out;
    out.entries.resize(static_cast<std::size_t>(count));
    for (std::size_t i = 0; i < out.entries.size(); ++i) {
        const std::size_t o = kHeaderBytes + i * kEntryBytes;
        const u64 key = rd_u64(bytes, o);
        out.entries[i] = {static_cast<u32>(key >> 32), static_cast<u32>(key), rd_u64(bytes, o + 8)};
    }
    if (const std::size_t bad = first_out_of_order(out.entries); bad != out.entries.size()) {
        return refuse<MaterialTypesResource>("MATBVH.ORDER", "entry " + std::to_string(bad) + " is not above its predecessor");
    }
    return Result<MaterialTypesResource>(std::move(out));
}

Result<std::vector<u8>> encode_material_types_resource(const MaterialTypesResource& res) {
    if (const std::size_t bad = first_out_of_order(res.entries); bad != res.entries.size()) {
        return refuse<std::vector<u8>>("MATBVH.ENCODE.ORDER", "entry " + std::to_string(bad)
                                                                  + " is not above its predecessor; the engine "
                                                                    "binary-searches this table");
    }
    std::vector<u8> out = header_for(res.entries.size());
    out.resize(kHeaderBytes + res.entries.size() * kEntryBytes);
    for (std::size_t i = 0; i < res.entries.size(); ++i) {
        const u64 key = key_of(res.entries[i]);
        std::memcpy(out.data() + kHeaderBytes + i * kEntryBytes, &key, 8);
        std::memcpy(out.data() + kHeaderBytes + i * kEntryBytes + 8, &res.entries[i].material, 8);
    }
    return Result<std::vector<u8>>(std::move(out));
}

Result<MaterialTypesResource> build_material_types(std::vector<MaterialTypeEntry> entries) {
    std::sort(entries.begin(), entries.end(),
              [](const MaterialTypeEntry& a, const MaterialTypeEntry& b) { return key_of(a) < key_of(b); });
    MaterialTypesResource out{std::move(entries)};
    if (const std::size_t bad = first_out_of_order(out.entries); bad != out.entries.size()) {
        return refuse<MaterialTypesResource>(
            "MATBVH.BUILD.DUPLICATE", "geom " + std::to_string(out.entries[bad].geom_id) + " prim "
                                          + std::to_string(out.entries[bad].prim_id) + " has two entries");
    }
    return Result<MaterialTypesResource>(std::move(out));
}

std::optional<u64> material_type_of(const MaterialTypesResource& res, u32 geom_id, u32 prim_id) {
    const u64 key = (u64{geom_id} << 32) | prim_id;
    const auto it = std::lower_bound(res.entries.begin(), res.entries.end(), key,
                                     [](const MaterialTypeEntry& e, u64 k) { return key_of(e) < k; });
    if (it == res.entries.end() || key_of(*it) != key) return std::nullopt;
    return it->material;
}

std::span<const SurfaceType> stock_surface_types() {
    static const SurfaceType types[] = {
        {"", static_cast<u64>(rad_hash(""))},
        {"plastic_default", static_cast<u64>(rad_hash("plastic_default"))},
        {"metal_default", static_cast<u64>(rad_hash("metal_default"))},
        {"metal_env_goal_post", static_cast<u64>(rad_hash("metal_env_goal_post"))},
    };
    return types;
}

}  // namespace echo::codecs
