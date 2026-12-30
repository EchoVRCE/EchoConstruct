#include <echo/importers/resource_catalog.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/material_convert_rows.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <unordered_map>
#include <variant>

namespace echo::importers {
namespace fs = std::filesystem;
namespace {

constexpr std::string_view kCacheTag = "EMK2-RESCAT 1";
constexpr std::string_view kStaticInstanceDir = "CGStaticInstanceResourceWin10";
constexpr std::string_view kModelDir = "CGInstancedModelResourceWin10";
constexpr std::string_view kModelCrDir = "CModelCRWin10";
constexpr std::string_view kSkeletonDir = "CSkeletonResourceWin10";

u64 type_of(std::string_view dir) { return static_cast<u64>(rad_hash(dir)); }
bool signed_less(u64 a, u64 b) { return static_cast<i64>(a) < static_cast<i64>(b); }

double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

template <class T, class U>
Result<T> failed_with(const Result<U>& failed) {
    return Result<T>(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
}

struct Draw {
    u64 material{};
    u32 shaderset_index{};
};

struct MaterialRows {
    std::vector<std::pair<ShadersetRow, std::vector<u16>>> rows;
    std::vector<u16>                                       levels;
};

void add_level(std::vector<u16>& levels, u16 level) {
    if (levels.empty() || levels.back() != level) levels.push_back(level);
}

// Draws of the model's file, in row order; nullopt when the file is absent or does not decode.
std::optional<std::vector<Draw>> read_draws(const CorpusResources& corpus, u64 model) {
    const fs::path* path = corpus.find(type_of(kModelDir), model);
    if (path == nullptr) return std::nullopt;
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(*path);
    if (!bytes.has_value()) return std::nullopt;
    codecs::MeshResourceReader reader;
    std::string error;
    if (!reader.decode_header(bytes.value(), error)) return std::nullopt;
    const codecs::MeshResource& res = reader.resource();
    std::vector<Draw> draws;
    for (const codecs::MeshRow& row : res.meshes) {
        for (u32 d = row.draw_first; d < row.draw_first + row.draw_count && d < res.draws.size(); ++d) {
            const codecs::MeshDraw& draw = res.draws[d];
            if (draw.material_index < res.material_names.size()) draws.push_back({res.material_names[draw.material_index], draw.shaderset_index});
        }
    }
    return draws;
}

std::optional<u64> symbol_of(const model::FieldValue& value) {
    if (const Symbol64* s = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*s);
    if (const u64* w = std::get_if<u64>(&value.v)) return *w;
    return std::nullopt;
}

class Writer {
public:
    template <class T>
    void put(T v) {
        const auto* p = reinterpret_cast<const char*>(&v);
        bytes.append(p, sizeof v);
    }
    void levels(const std::vector<u16>& v) {
        put(static_cast<u32>(v.size()));
        for (u16 l : v) put(l);
    }
    std::string bytes;
};

class Reader {
public:
    explicit Reader(std::string_view b) : bytes_(b) {}
    template <class T>
    bool get(T& v) {
        if (bytes_.size() - at_ < sizeof v) return false;
        std::memcpy(&v, bytes_.data() + at_, sizeof v);
        at_ += sizeof v;
        return true;
    }
    // A count no larger than the bytes left could hold, so a damaged file cannot ask for a huge allocation.
    bool count(u32& n, std::size_t min_item_bytes) { return get(n) && n <= (bytes_.size() - at_) / min_item_bytes; }
    bool levels(std::vector<u16>& v, std::size_t roster) {
        u32 n = 0;
        if (!count(n, sizeof(u16))) return false;
        v.resize(n);
        for (u16& l : v) {
            if (!get(l) || l >= roster) return false;
        }
        return true;
    }
    bool text(std::string& s) {
        u32 n = 0;
        if (!count(n, 1)) return false;
        s.assign(bytes_.substr(at_, n));
        at_ += n;
        return true;
    }
    bool done() const { return at_ == bytes_.size(); }

private:
    std::string_view bytes_;
    std::size_t      at_{};
};

std::string header_line(u64 key) {
    char line[64];
    std::snprintf(line, sizeof line, "%s\t%016llX\n", kCacheTag.data(), static_cast<unsigned long long>(key));
    return line;
}

std::string serialize(const ResourceCatalog& c) {
    Writer w;
    w.put(static_cast<u32>(c.levels().size()));
    for (const std::string& l : c.levels()) {
        w.put(static_cast<u32>(l.size()));
        w.bytes += l;
    }
    w.put(static_cast<u32>(c.materials().size()));
    for (const CatalogMaterial& m : c.materials()) {
        w.put(m.material);
        w.put(static_cast<u32>(m.rows.size()));
        for (const CatalogShaderRow& r : m.rows) {
            w.put(r.row.shaderset);
            w.put(r.row.element);
            w.put(r.levels);
            w.put(r.gi_k);
        }
        w.levels(m.levels);
    }
    w.put(static_cast<u32>(c.models().size()));
    for (const CatalogModel& m : c.models()) {
        w.put(m.model);
        w.put(m.skeleton_key);
        w.levels(m.levels);
    }
    return std::move(w.bytes);
}

bool deserialize(std::string_view bytes, std::vector<std::string>& levels, std::vector<CatalogMaterial>& materials,
                 std::vector<CatalogModel>& models) {
    Reader r(bytes);
    u32 n = 0;
    if (!r.count(n, sizeof(u32))) return false;
    levels.resize(n);
    for (std::string& l : levels) {
        if (!r.text(l)) return false;
    }
    if (!r.count(n, 16)) return false;
    materials.resize(n);
    for (CatalogMaterial& m : materials) {
        u32 rows = 0;
        if (!r.get(m.material) || !r.count(rows, 21)) return false;
        m.rows.resize(rows);
        for (CatalogShaderRow& row : m.rows) {
            if (!r.get(row.row.shaderset) || !r.get(row.row.element) || !r.get(row.levels) || !r.get(row.gi_k)) return false;
        }
        if (!r.levels(m.levels, levels.size())) return false;
    }
    if (!r.count(n, 20)) return false;
    models.resize(n);
    for (CatalogModel& m : models) {
        if (!r.get(m.model) || !r.get(m.skeleton_key) || !r.levels(m.levels, levels.size())) return false;
    }
    return r.done();
}

bool read_cache(const fs::path& file, u64 key, std::vector<std::string>& levels, std::vector<CatalogMaterial>& materials,
                std::vector<CatalogModel>& models) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::string head = header_line(key);
    if (!std::string_view(bytes).starts_with(head)) return false;
    return deserialize(std::string_view(bytes).substr(head.size()), levels, materials, models);
}

void write_cache(const fs::path& file, u64 key, const ResourceCatalog& catalog) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    // Written beside and renamed over, so a reader never sees a cut-short catalog under a good key.
    fs::path part = file;
    part += ".part";
    {
        std::ofstream out(part, std::ios::binary | std::ios::trunc);
        out << header_line(key) << serialize(catalog);
        if (!out.flush()) {
            out.close();
            fs::remove(part, ec);
            return;
        }
    }
    fs::rename(part, file, ec);
    if (ec) fs::remove(part, ec);
}

}  // namespace

u64 resource_catalog_key(const fs::path& corpus, std::vector<std::string> roster, std::string_view build) {
    u64 h = 1469598103934665603ull;
    const auto mix = [&h](std::string_view text) {
        for (unsigned char c : text) h = (h ^ c) * 1099511628211ull;
        h = (h ^ 0xFF) * 1099511628211ull;
    };
    mix(kCacheTag);
    char palette[24];
    std::snprintf(palette, sizeof palette, "%016llX", static_cast<unsigned long long>(palette_cache_key(corpus, std::move(roster), build)));
    mix(palette);
    for (std::string_view dir : {kStaticInstanceDir, kModelDir, kModelCrDir, kSkeletonDir}) {
        std::vector<std::string> rows;
        std::error_code ec;
        for (const fs::directory_entry& f : fs::directory_iterator(corpus / dir, ec)) {
            const auto stamp = f.last_write_time(ec).time_since_epoch().count();
            rows.push_back(path_utf8(f.path().filename()) + ":" + std::to_string(f.file_size(ec)) + ":" + std::to_string(stamp));
        }
        std::sort(rows.begin(), rows.end());
        mix(dir);
        for (const std::string& row : rows) mix(row);
    }
    return h;
}

const CatalogMaterial* ResourceCatalog::material(u64 key) const {
    const auto it = std::ranges::lower_bound(materials_, key, signed_less, &CatalogMaterial::material);
    return it != materials_.end() && it->material == key ? &*it : nullptr;
}

const CatalogModel* ResourceCatalog::model(u64 key) const {
    const auto it = std::ranges::lower_bound(models_, key, signed_less, &CatalogModel::model);
    return it != models_.end() && it->model == key ? &*it : nullptr;
}

int ResourceCatalog::level_index(std::string_view level) const {
    const auto it = std::ranges::find(levels_, level);
    return it == levels_.end() ? -1 : static_cast<int>(it - levels_.begin());
}

Result<std::shared_ptr<const ResourceCatalog>> ResourceCatalog::build(const CorpusResources& corpus, std::vector<std::string> roster,
                                                                      const fs::path& cache_file, BuildStats* stats_out) {
    const auto t0 = std::chrono::steady_clock::now();
    std::sort(roster.begin(), roster.end());
    roster.erase(std::unique(roster.begin(), roster.end()), roster.end());
    BuildStats stats;
    stats.levels = roster.size();
    auto out = std::make_shared<ResourceCatalog>();
    const u64 key = resource_catalog_key(corpus.root(), roster, running_build_identity());
    stats.key_ms = ms_since(t0);
    if (!cache_file.empty() && read_cache(cache_file, key, out->levels_, out->materials_, out->models_) && out->levels_ == roster) {
        stats.from_cache = true;
        stats.ms = ms_since(t0);
        if (stats_out != nullptr) *stats_out = stats;
        return Result<std::shared_ptr<const ResourceCatalog>>(std::shared_ptr<const ResourceCatalog>(std::move(out)));
    }
    out = std::make_shared<ResourceCatalog>();
    out->levels_ = roster;

    std::vector<Diagnostic> skipped;
    std::unordered_map<u64, std::optional<std::vector<Draw>>> draws_of;
    std::unordered_map<u64, MaterialRows> materials;
    std::unordered_map<u64, std::vector<u16>> models;
    const codecs::CrEmitter* model_cr = codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(type_of(kModelCrDir)));
    const std::optional<FieldId> model_field = model::physics::field_id(kModelCrDir, "init.modelasset");
    for (u16 level = 0; level < roster.size(); ++level) {
        const u64 name = static_cast<u64>(rad_hash(roster[level]));
        bool failed = false;
        // A level without a static-instance table places no static props; one that does not decode fails.
        if (const fs::path* path = corpus.find(type_of(kStaticInstanceDir), name)) {
            Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(*path);
            Result<codecs::StaticInstanceResource> table =
                bytes.has_value() ? codecs::decode_static_instance_resource(bytes.value()) : failed_with<codecs::StaticInstanceResource>(bytes);
            if (!table.has_value()) {
                failed = true;
            } else {
                const codecs::StaticInstanceResource& t = table.value();
                for (const codecs::StaticInstanceAsset& asset : t.assets) {
                    auto [hit, fresh] = draws_of.try_emplace(asset.model);
                    if (fresh) {
                        hit->second = read_draws(corpus, asset.model);
                        stats.models_unread += !hit->second.has_value();
                    }
                    if (!hit->second) continue;
                    for (const Draw& d : *hit->second) {
                        const std::size_t row = std::size_t{asset.first_shaderset} + d.shaderset_index;
                        if (d.material == 0 || d.shaderset_index >= asset.shaderset_row_count || row >= t.shadersets.size()) continue;
                        const ShadersetRow shader{t.shadersets[row].key, t.shadersets[row].value};
                        MaterialRows& m = materials[d.material];
                        add_level(m.levels, level);
                        auto r = std::ranges::find(m.rows, shader, &std::pair<ShadersetRow, std::vector<u16>>::first);
                        if (r == m.rows.end()) r = m.rows.insert(m.rows.end(), {shader, {}});
                        add_level(r->second, level);
                    }
                }
            }
        }
        if (const fs::path* path = model_cr != nullptr && model_field ? corpus.find(type_of(kModelCrDir), name) : nullptr) {
            Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(*path);
            Result<codecs::CrTable> table = bytes.has_value() ? codecs::decode_cr_table(*model_cr, bytes.value()) : failed_with<codecs::CrTable>(bytes);
            if (!table.has_value()) {
                failed = true;
            } else {
                for (const codecs::ComponentRecord& record : table.value().records) {
                    for (const auto& [id, value] : record.fields) {
                        if (id != *model_field) continue;
                        const std::optional<u64> m = symbol_of(value);
                        if (m && *m != 0 && *m != ~0ull) add_level(models[*m], level);
                    }
                }
            }
        }
        if (failed) {
            ++stats.failed;
            skipped.push_back({Severity::Warning, "XLEVEL.CATALOG.LEVEL", "The All-levels lists skipped a level whose tables did not decode.",
                               roster[level], {}});
        }
    }

    out->materials_.reserve(materials.size());
    for (auto& [material, found] : materials) {
        CatalogMaterial m{material, {}, std::move(found.levels)};
        for (const auto& [row, levels] : found.rows) {
            m.rows.push_back({row, static_cast<u32>(levels.size()), codecs::row_gi_slices(row.shaderset, static_cast<u32>(row.element))});
        }
        std::ranges::sort(m.rows, [](const CatalogShaderRow& a, const CatalogShaderRow& b) {
            if (a.levels != b.levels) return a.levels > b.levels;
            if (a.row.shaderset != b.row.shaderset) return signed_less(a.row.shaderset, b.row.shaderset);
            return signed_less(a.row.element, b.row.element);
        });
        out->materials_.push_back(std::move(m));
    }
    std::ranges::sort(out->materials_, signed_less, &CatalogMaterial::material);
    out->models_.reserve(models.size());
    for (auto& [model, levels] : models) {
        u64 skeleton = 0;
        if (const fs::path* path = corpus.find(type_of(kSkeletonDir), model)) {
            if (Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(*path); bytes.has_value()) skeleton = skeleton_key(bytes.value());
        }
        out->models_.push_back({model, skeleton, std::move(levels)});
    }
    std::ranges::sort(out->models_, signed_less, &CatalogModel::model);

    if (!cache_file.empty() && stats.failed == 0) write_cache(cache_file, key, *out);
    stats.ms = ms_since(t0);
    if (stats_out != nullptr) *stats_out = stats;
    Result<std::shared_ptr<const ResourceCatalog>> result(std::shared_ptr<const ResourceCatalog>(std::move(out)));
    for (Diagnostic& d : skipped) result.add(std::move(d));
    return result;
}

}  // namespace echo::importers
