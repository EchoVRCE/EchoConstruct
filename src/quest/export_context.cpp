#include <echo/quest/export_context.hpp>
#include <echo/quest/quest_wwise_ids.hpp>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_set>

#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/distribution/engine_mount.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/play.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/quest/keys.hpp>
#include <echo/quest/quest_shader_cache.hpp>
#include <echo/quest/rules.hpp>

#include "export_context_internal.hpp"
#include "port_witness.hpp"
#include "row_source_extract.hpp"

namespace echo::quest {
namespace fs = std::filesystem;
namespace {

using Context = std::shared_ptr<const QuestExportContext>;
constexpr char kMagic[4] = {'E', 'Q', 'X', 'C'};

std::vector<Diagnostic> refuse(std::string code, std::string message, std::string subject) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt}};
}

Diagnostic warning(std::string code, std::string message, std::string subject) {
    return Diagnostic{Severity::Warning, std::move(code), std::move(message), std::move(subject), std::nullopt};
}

template <class T, class U>
Result<T> pass_on(const Result<U>& r) {
    return std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end());
}

std::string hex16(u64 v) {
    char buf[20];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string hex_of(std::span<const u8> bytes) {
    std::string out;
    char        buf[3];
    for (u8 b : bytes) {
        std::snprintf(buf, sizeof buf, "%02x", b);
        out += buf;
    }
    return out;
}

std::optional<std::vector<u8>> read_whole(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::nullopt;
    std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) return std::nullopt;
    return bytes;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Canonical, case-folded: another spelling of the same folder must not slip past (QUEST_EXPORT_DESIGN §9.3).
bool inside(const fs::path& path, const fs::path& root) {
    std::error_code ec;
    const std::string p = lower(generic_path_utf8(fs::weakly_canonical(path, ec)));
    std::string       r = lower(generic_path_utf8(fs::weakly_canonical(root, ec)));
    if (r.empty()) return false;
    if (r.back() != '/') r += '/';
    return (p + "/").starts_with(r);
}

class Writer {
public:
    void u8_(u8 v) { bytes.push_back(v); }
    void u32_(u32 v) { put(&v, 4); }
    void u64_(u64 v) { put(&v, 8); }
    void f64_(double v) { put(&v, 8); }
    void str(const std::string& s) {
        u32_(static_cast<u32>(s.size()));
        put(s.data(), s.size());
    }
    std::vector<u8> bytes;

private:
    void put(const void* p, std::size_t n) {
        const auto* b = static_cast<const u8*>(p);
        bytes.insert(bytes.end(), b, b + n);
    }
};

// Bounds-checked: any short or oversized field turns `ok` false and every later read returns zero.
class Reader {
public:
    explicit Reader(std::span<const u8> b) : b_(b) {}
    u8     u8_() { return get<u8>(); }
    u32    u32_() { return get<u32>(); }
    u64    u64_() { return get<u64>(); }
    double f64_() { return get<double>(); }
    std::string str() {
        const u32 n = u32_();
        if (!ok || n > b_.size() - at_) return ok = false, std::string();
        std::string s(reinterpret_cast<const char*>(b_.data() + at_), n);
        at_ += n;
        return s;
    }
    // A count that cannot fit in the bytes left (each item at least `min_item` bytes) is damage, not an allocation.
    u32 count(std::size_t min_item) {
        const u32 n = u32_();
        if (ok && static_cast<u64>(n) * min_item > b_.size() - at_) ok = false;
        return ok ? n : 0;
    }
    bool done() const { return ok && at_ == b_.size(); }
    bool ok = true;

private:
    template <class T>
    T get() {
        T v{};
        if (!ok || sizeof(T) > b_.size() - at_) return ok = false, v;
        std::memcpy(&v, b_.data() + at_, sizeof(T));
        at_ += sizeof(T);
        return v;
    }
    std::span<const u8> b_;
    std::size_t         at_ = 0;
};

void write_measure(Writer& w, const FeatureMeasure& m) {
    w.u64_(m.count);
    w.f64_(m.intensity);
    w.u64_(m.digest);
}

FeatureMeasure read_measure(Reader& r) {
    FeatureMeasure m;
    m.count = r.u64_();
    m.intensity = r.f64_();
    m.digest = r.u64_();
    return m;
}

std::vector<u8> budget_bytes(const QuestBudget& b) {
    Writer w;
    w.u64_(b.texture_bytes);
    w.u64_(b.triangles);
    w.str(b.texture_level);
    w.str(b.triangle_level);
    for (const u64 v : {b.draws, b.instances, b.live_lights, b.audio_bytes, b.probe_bytes, b.mesh_bytes}) w.u64_(v);
    w.u32_(static_cast<u32>(b.levels.size()));
    for (const LevelLoad& l : b.levels) {
        w.str(l.level);
        w.u64_(l.texture_bytes);
        w.u64_(l.triangles);
        w.u32_(l.textures);
        w.u32_(l.meshes);
        w.u32_(l.undecoded);
        w.u32_(l.undecoded_meshes);
        for (const u64 v : {l.draws, l.instances, l.live_lights, l.audio_bytes, l.probe_bytes, l.mesh_bytes}) w.u64_(v);
    }
    w.u32_(static_cast<u32>(b.parent_assets.size()));
    for (const auto& [type, name] : b.parent_assets) w.u64_(type), w.u64_(name);
    return std::move(w.bytes);
}

std::optional<QuestBudget> budget_from(std::span<const u8> bytes) {
    Reader      r(bytes);
    QuestBudget b;
    b.texture_bytes = r.u64_();
    b.triangles = r.u64_();
    b.texture_level = r.str();
    b.triangle_level = r.str();
    for (u64* v : {&b.draws, &b.instances, &b.live_lights, &b.audio_bytes, &b.probe_bytes, &b.mesh_bytes}) *v = r.u64_();
    for (u32 n = r.count(84); n > 0; --n) {
        LevelLoad& l = b.levels.emplace_back();
        l.level = r.str();
        l.texture_bytes = r.u64_();
        l.triangles = r.u64_();
        l.textures = r.u32_();
        l.meshes = r.u32_();
        l.undecoded = r.u32_();
        l.undecoded_meshes = r.u32_();
        for (u64* v : {&l.draws, &l.instances, &l.live_lights, &l.audio_bytes, &l.probe_bytes, &l.mesh_bytes}) *v = r.u64_();
    }
    for (u32 n = r.count(16); n > 0; --n) {
        const u64 type = r.u64_(), name = r.u64_();
        b.parent_assets.emplace(type, name);
    }
    return r.done() ? std::optional(std::move(b)) : std::nullopt;
}

// The census evidence, not the policy: the policy is re-derived from it, so a rule change never reads stale steps.
std::vector<u8> evidence_bytes(const GraphicsPolicy& p) {
    Writer w;
    w.u32_(static_cast<u32>(p.features.size()));
    for (const FeatureCensus& f : p.features) {
        w.u8_(static_cast<u8>(f.feature));
        w.u32_(static_cast<u32>(f.pairs.size()));
        for (const TwinEvidence& e : f.pairs) {
            w.str(e.level);
            write_measure(w, e.pc);
            write_measure(w, e.lowspec);
        }
    }
    return std::move(w.bytes);
}

std::optional<GraphicsPolicy> policy_from(std::span<const u8> bytes) {
    Reader                     r(bytes);
    std::vector<FeatureCensus> features;
    for (u32 n = r.count(5); n > 0; --n) {
        const u8 feature = r.u8_();
        if (feature >= kGraphicsFeatureCount) return std::nullopt;
        FeatureCensus& f = features.emplace_back();
        f.feature = static_cast<GraphicsFeature>(feature);
        for (u32 k = r.count(52); k > 0; --k) {
            TwinEvidence& e = f.pairs.emplace_back();
            e.level = r.str();
            e.pc = read_measure(r);
            e.lowspec = read_measure(r);
        }
    }
    if (!r.done()) return std::nullopt;
    return graphics_policy_from(std::move(features));
}

std::vector<u8> draws_bytes(const MaterialDraws& draws) {
    Writer w;
    w.u32_(static_cast<u32>(draws.size()));
    for (const auto& [material, list] : draws) {
        w.u64_(material);
        w.u32_(static_cast<u32>(list.size()));
        for (const codecs::DrawVertexLayout& d : list) {
            w.u64_(d.model);
            w.u32_(d.draw);
            w.u64_(d.row.shaderset);
            w.u32_(d.row.element);
            w.u32_(static_cast<u32>(d.elements.size()));
            for (const codecs::MeshVertexElement& e : d.elements) {
                for (u8 v : {e.usage, e.offset, e.type, e.components, e.usage_index, e.bytes, e.stream, e.step}) w.u8_(v);
            }
        }
    }
    return std::move(w.bytes);
}

std::optional<MaterialDraws> draws_from(std::span<const u8> bytes) {
    Reader        r(bytes);
    MaterialDraws draws;
    for (u32 n = r.count(12); n > 0; --n) {
        std::vector<codecs::DrawVertexLayout>& list = draws[r.u64_()];
        for (u32 k = r.count(28); k > 0; --k) {
            codecs::DrawVertexLayout& d = list.emplace_back();
            d.model = r.u64_();
            d.draw = r.u32_();
            d.row.shaderset = r.u64_();
            d.row.element = r.u32_();
            for (u32 e = r.count(8); e > 0; --e) {
                codecs::MeshVertexElement& v = d.elements.emplace_back();
                v.usage = r.u8_();
                v.offset = r.u8_();
                v.type = r.u8_();
                v.components = r.u8_();
                v.usage_index = r.u8_();
                v.bytes = r.u8_();
                v.stream = r.u8_();
                v.step = r.u8_();
            }
        }
    }
    return r.done() ? std::optional(std::move(draws)) : std::nullopt;
}

u64 type_hash(std::string_view folder) { return static_cast<u64>(rad_hash(folder)); }

std::vector<u8> ports_bytes(const detail::PortWitness& witness) {
    const std::map<u64, std::vector<std::string>> sorted(witness.begin(), witness.end());
    Writer w;
    w.u32_(static_cast<u32>(sorted.size()));
    for (const auto& [hash, ports] : sorted) {
        w.u64_(hash);
        w.u32_(static_cast<u32>(ports.size()));
        for (const std::string& p : ports) w.str(p);
    }
    return std::move(w.bytes);
}

std::optional<detail::PortWitness> ports_from(std::span<const u8> bytes) {
    Reader r(bytes);
    detail::PortWitness witness;
    const u32 classes = r.count(12);
    for (u32 i = 0; i < classes && r.ok; ++i) {
        std::vector<std::string>& ports = witness[r.u64_()];
        const u32 n = r.count(4);
        for (u32 j = 0; j < n && r.ok; ++j) ports.push_back(r.str());
    }
    if (!r.done()) return std::nullopt;
    return witness;
}


std::optional<std::vector<u8>> row(const RowSource& rows, u64 type, u64 name) {
    if (!rows.has(type, name)) return std::nullopt;
    Result<std::vector<u8>> bytes = rows.read(type, name);
    if (!bytes.ok()) return std::nullopt;
    return std::move(bytes.value());
}

// Every draw of every PC stock model and level mesh list, by the material it draws with (the capability's evidence:
// QUEST-Q6). A row that does not decode adds no draws; its materials then have no evidence and convert to the fallback.
MaterialDraws pc_material_draws(const RowSource& pc) {
    constexpr u64 kModelGpu = 0xE7A8AB5CEAEF49CBull, kMeshListGpu = 0xE642BFB1ABCF76DFull;
    const u64     model_type = type_hash("CGInstancedModelResourceWin10"), mesh_list_type = type_hash("CGMeshListResourceWin10");
    const u64     scene_type = type_hash("CGSceneResourceWin10"), static_type = type_hash("CGStaticInstanceResourceWin10");

    std::map<u64, std::vector<codecs::ShadersetRowKey>> model_rows;
    for (u64 name : pc.names_of(static_type)) {
        const std::optional<std::vector<u8>> bytes = row(pc, static_type, name);
        if (!bytes) continue;
        Result<codecs::StaticInstanceResource> si = codecs::decode_static_instance_resource(*bytes);
        if (!si.ok()) continue;
        for (const codecs::StaticInstanceAsset& a : si.value().assets) {
            std::vector<codecs::ShadersetRowKey>& rows = model_rows[a.model];
            if (!rows.empty()) continue;
            for (u32 r = 0; r < a.shaderset_row_count && a.first_shaderset + r < si.value().shadersets.size(); ++r) {
                const codecs::KeyValue64& kv = si.value().shadersets[a.first_shaderset + r];
                rows.push_back({kv.key, static_cast<u32>(kv.value & 0xFFFFFFFFu)});
            }
        }
    }

    MaterialDraws draws;
    for (const auto& [model, rows] : model_rows) {
        const std::optional<std::vector<u8>> header = row(pc, model_type, model);
        const std::optional<std::vector<u8>> gpu = row(pc, kModelGpu, model);
        if (!header || !gpu) continue;
        Result<codecs::MeshImage>      image = codecs::decode_mesh_image(*header, *gpu);
        Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(*header);
        if (!image.ok() || !facts.ok()) continue;
        const auto&                    res = image.value().resource;
        const codecs::ModelLoadFacts&  f = facts.value();
        for (const auto& mesh : res.meshes) {
            for (u32 d = mesh.draw_first; d < mesh.draw_first + mesh.draw_count && d < res.draws.size(); ++d) {
                const u32 s = res.draws[d].shaderset_index;
                if (s >= f.shaderset_materials.size() || s >= rows.size() || mesh.vertex_buffer >= res.vertex_buffers.size()) continue;
                if (f.shaderset_materials[s] >= f.materials.size()) continue;
                draws[f.materials[f.shaderset_materials[s]]].push_back({model, d, res.vertex_buffers[mesh.vertex_buffer].elements, rows[s]});
            }
        }
    }

    for (u64 level : pc.names_of(scene_type)) {
        const std::optional<std::vector<u8>> scene_bytes = row(pc, scene_type, level);
        const std::optional<std::vector<u8>> list_bytes = row(pc, mesh_list_type, level);
        const std::optional<std::vector<u8>> list_gpu = row(pc, kMeshListGpu, level);
        if (!scene_bytes || !list_bytes || !list_gpu) continue;
        Result<codecs::SceneResource> scene = codecs::decode_scene_resource(*scene_bytes);
        codecs::MeshListReader        list;
        std::string                   error;
        if (!scene.ok() || !list.decode(*list_bytes, *list_gpu, error)) continue;
        const codecs::SceneResource& sc = scene.value();
        const auto&                  res = list.resource();
        for (const auto& mesh : res.meshes) {
            for (u32 d = mesh.draw_first; d < mesh.draw_first + mesh.draw_count && d < res.draws.size(); ++d) {
                const u32 s = res.draws[d].shaderset_index;
                if (s >= sc.table_2888.size() || mesh.vertex_buffer >= res.vertex_buffers.size()) continue;
                const u8* record = sc.table_2888[s].data();
                u64       shaderset = 0;
                u32       element = 0, material_row = 0;
                std::memcpy(&shaderset, record, 8);
                std::memcpy(&element, record + 16, 4);
                std::memcpy(&material_row, record + 20, 4);
                if (shaderset == 0 || material_row >= sc.symbols_2832.size()) continue;
                codecs::DrawVertexLayout layout{level, d, {}, {shaderset, element}};
                for (const auto& v : res.vertex_buffers[mesh.vertex_buffer].elements)
                    layout.elements.push_back({v.usage, v.offset, v.type, v.components, v.usage_index, v.bytes, v.stream, v.step});
                draws[sc.symbols_2832[material_row]].push_back(std::move(layout));
            }
        }
    }
    return draws;
}

std::optional<u64> family_type(std::string_view lower_name, bool sidecar = false) {
    for (const FamilyType& t : quest_family_types()) {
        if (t.sidecar == sidecar && lower(t.name) == lower_name) return t.win10;
    }
    return std::nullopt;
}

std::optional<u64> android_type(u64 win10_type) {
    const std::optional<AndroidKey> k = to_android(Win10Key{win10_type, 0});
    return k ? std::optional<u64>(k->type) : std::nullopt;
}

// The census classes (docs/QUEST_CENSUS.md "Classes") from what each corpus holds. Byte identity of the twins is
// the offline census's proof (tools/quest_census.py); here a type both corpora hold and no transform or carry owns is L.
TypeClassTable classify_types(const RowSource& pc, const RowSource& quest) {
    static const std::unordered_set<std::string> kTransformed = {
        "cgtextureresource", "rawtexturepackfile", "cgtexturestreamingresource", "cgmaterialresource", "streamingscript",
        "cphysicsresource", "cglightmapresource", "cgreflectionproberesource", "cuicanvasresource"};
    static const std::unordered_set<std::string> kCarried = {"cgshadersetresource", "cgstandaloneshaderresource", "cwwisesoundbankresource",
                                                             "canimsetresource", "carchiveresource"};
    TypeClassTable table;
    for (const FamilyType& t : quest_family_types()) {
        const std::string        name = lower(t.name);
        const std::optional<u64> target = android_type(t.win10);
        const bool               on_pc = !pc.names_of(t.win10).empty();
        const bool               on_quest = target && !quest.names_of(*target).empty();
        TypeClass                c = TypeClass::E1;
        if (on_pc && on_quest) c = kTransformed.contains(name) ? TypeClass::T : kCarried.contains(name) ? TypeClass::S : TypeClass::L;
        table.by_win10.emplace(t.win10, c);
    }
    return table;
}

QuestStockTwins stock_twins(const RowSource& quest) {
    QuestStockTwins twins;
    if (const auto bank = family_type("cwwisesoundbankresource"); bank) {
        if (const auto type = android_type(*bank))
            for (u64 name : quest.names_of(*type))
                if (auto bytes = row(quest, *type, name)) twins.add_bank(name, std::move(*bytes));
    }
    if (const auto animset = family_type("canimsetresource"); animset) {
        if (const auto type = android_type(*animset))
            for (u64 name : quest.names_of(*type))
                if (auto bytes = row(quest, *type, name)) twins.add_animset(name, std::move(*bytes));
    }
    return twins;
}

// FA-Q-05: the ports every Quest stock module's Bind functions name, by class typehash (P4 reads it by the catalogue's
// TypeSchema::typehash, which is the value Bind passes the resolver).
detail::PortWitness quest_port_witness(const RowSource& quest) {
    detail::PortWitness witness;
    const u64 module_type = type_hash("StreamingScriptAndroid");
    for (u64 name : quest.names_of(module_type))
        if (std::optional<std::vector<u8>> bytes = row(quest, module_type, name)) detail::witness_bind_ports(*bytes, witness);
    detail::finish_witness(witness);
    return witness;
}

QuestMaterialLayouts stock_layouts(const RowSource& quest) {
    QuestMaterialLayouts layouts;
    const std::optional<u64> gpu = android_type(type_hash("CGShaderSetResourceWin10gpu"));
    if (!gpu) return layouts;
    for (u64 name : quest.names_of(*gpu))
        if (const auto bytes = row(quest, *gpu, name)) add_shaderset_layouts(layouts, *bytes);
    return layouts;
}

// The Quest side of one load: its rows, its stock keys, and the bytes the fingerprint and the pack writer read.
struct QuestSide {
    std::shared_ptr<const RowSource>  rows;
    std::optional<QuestSource>        source;   // what `rows` reads; none for an extract
    std::shared_ptr<PlatformCorpus>   corpus = std::make_shared<PlatformCorpus>();
    std::vector<dist::StockKeySize>   keys;
    std::vector<u8>                   fingerprint_part;
    std::vector<u8>                   stock_manifest;
};

Result<QuestSide> open_android(const fs::path& android, const fs::path& cache_root, std::vector<Diagnostic>& notes) {
    Result<std::optional<fs::path>> copy = detail::context_switches().skip_pack_check ? Result<std::optional<fs::path>>(std::optional<fs::path>{})
                                                                                        : detail::installed_stock_copy(android);
    if (!copy.has_value()) return pass_on<QuestSide>(copy);

    QuestSide side;
    Result<PlatformCorpus> corpus = PlatformCorpus::load(android, Platform::Android);
    if (!corpus.has_value()) return pass_on<QuestSide>(corpus);
    side.corpus->platform = Platform::Android;
    side.corpus->root = android;
    if (copy.value()) {
        std::optional<std::vector<u8>> bytes = read_whole(*copy.value());
        Result<ManifestFile>           file = bytes ? unwrap_manifest_file(*bytes) : Result<ManifestFile>(refuse("QUEST.CORPUS.NOT_STOCK", "the stock manifest copy cannot be read", path_utf8(*copy.value())));
        if (!file.has_value()) return pass_on<QuestSide>(file);
        side.stock_manifest = std::move(*bytes);
        notes.push_back(warning("QUEST.CORPUS.PACK_INSTALLED",
                                "This Quest data holds an EchoConstruct pack; the export reads the game's own files from the stock manifest copy " +
                                    path_utf8(copy.value()->filename()) + ". To be sure, copy the game data from a headset without a pack.",
                                path_utf8(android)));
        const auto live = std::find_if(corpus.value().manifests.begin(), corpus.value().manifests.end(),
                                       [&](const CorpusManifest& m) { return copy.value()->stem() == hex16(m.hash); });
        if (live == corpus.value().manifests.end()) {
            return refuse("QUEST.CORPUS.NOT_STOCK", "the stock manifest copy is for a manifest this Quest data does not hold", path_utf8(*copy.value()));
        }
        Result<QuestSource> source = open_stock_under_pack(android, live->hash, side.stock_manifest);
        if (!source.has_value()) return pass_on<QuestSide>(source);
        side.source = std::move(source.value());
        // From here the corpus is the game's own rows too: the pack's scripts must never pass for the game's.
        Result<CorpusManifest> stock = load_corpus_manifest(android, *copy.value(), live->hash, Platform::Android);
        if (!stock.has_value()) return pass_on<QuestSide>(stock);
        stock.value().file = live->file;
        *live = std::move(stock.value());
    } else {
        Result<QuestSource> source = QuestSource::open(android, {}, cache_root / "quest_source");
        if (!source.has_value()) return pass_on<QuestSide>(source);
        side.source = std::move(source.value());
    }
    side.rows = quest_row_source(std::make_shared<const QuestSource>(*side.source));

    const CorpusManifest* main = nullptr;
    for (const CorpusManifest& m : corpus.value().manifests) {
        if (!main || m.hash == kfclvl::kStockManifestMain ||
            (main->hash != kfclvl::kStockManifestMain && m.payload.manifest.resources.size() > main->payload.manifest.resources.size()))
            main = &m;
    }
    for (const CorpusManifest& m : corpus.value().manifests) {
        for (const dist::ResourceIndexEntry& r : m.payload.manifest.resources) side.keys.push_back({r.type_hash, r.resource_hash, r.size});
        std::optional<std::vector<u8>> bytes = read_whole(m.file);
        if (!bytes) return refuse("QUEST.SRC.DAMAGED", "the Quest manifest cannot be read", path_utf8(m.file));
        if (&m == main && side.stock_manifest.empty()) side.stock_manifest = *bytes;
        side.fingerprint_part.insert(side.fingerprint_part.end(), bytes->begin(), bytes->end());
    }
    side.fingerprint_part.insert(side.fingerprint_part.end(), side.stock_manifest.begin(), side.stock_manifest.end());
    *side.corpus = std::move(corpus.value());
    return side;
}

Result<QuestSide> open_quest(const fs::path& quest_data, const fs::path& cache_root, std::vector<Diagnostic>& notes) {
    std::error_code ec;
    if (const std::optional<fs::path> android = quest_packages_root(quest_data)) return open_android(*android, cache_root, notes);
    if (fs::is_regular_file(quest_data, ec)) {
        return refuse("QUEST.SRC.ARCHIVE", "The Quest export reads the game's folder, not an archive: unzip the OBB and choose its rad15\\android folder.",
                      path_utf8(quest_data));
    }
    Result<detail::ExtractRows> extract = detail::open_extract_rows(quest_data, Platform::Android);
    if (!extract.has_value()) return pass_on<QuestSide>(extract);
    QuestSide side;
    side.rows = std::move(extract.value().rows);
    side.keys = std::move(extract.value().keys);
    side.corpus->platform = Platform::Android;
    side.corpus->root = quest_data;
    side.fingerprint_part.assign(extract.value().fingerprint.begin(), extract.value().fingerprint.end());
    notes.push_back(warning("QUEST.CORPUS.NO_HEADSET_MANIFEST",
                            "The Quest data is an extract, which has no manifest: the export can be planned and checked, but no headset pack can be "
                            "written. Choose the headset's rad15\\android folder to write one.",
                            path_utf8(quest_data)));
    return side;
}

Status lay_combat(QuestSide& side, const CombatLayer& combat, std::vector<Diagnostic>& notes) {
    if (!side.source) {
        return Status(refuse("QUEST.COMBAT.NO_HEADSET_DATA",
                             "A combat map needs the game data as it is on the headset: choose its rad15\\android folder in Settings.", path_utf8(side.corpus->root)));
    }
    Result<QuestSource> laid = lay_combat_over(*side.source, combat);
    if (!laid.has_value()) return Status(std::vector<Diagnostic>(laid.diagnostics().begin(), laid.diagnostics().end()));
    // The runtime lays the pack over another version of the game too, so this is no reason to stop.
    const std::string game = dist::digest_hex(dist::Digest::Sha256, side.stock_manifest);
    if (std::ranges::none_of(combat.base_manifests, [&](const auto& base) { return base.second == game; })) {
        notes.push_back(warning("QUEST.COMBAT.OTHER_GAME",
                                "The combat pack was made for another version of the Quest game than this game data. Copy both from the headset again.",
                                path_utf8(side.corpus->root)));
    }
    side.source = std::move(laid.value());
    side.rows = quest_row_source(std::make_shared<const QuestSource>(*side.source));
    side.keys.clear();
    for (const AndroidKey& key : side.source->keys()) side.keys.push_back({key.type, key.name, *side.source->size(key)});
    side.fingerprint_part.insert(side.fingerprint_part.end(), combat.pack_json_sha.begin(), combat.pack_json_sha.end());
    return {};
}

template <class T>
std::optional<T> cached(const fs::path& file, std::optional<T> (*parse)(std::span<const u8>)) {
    const std::optional<std::vector<u8>> payload = detail::read_cache_file(file);
    return payload ? parse(*payload) : std::nullopt;
}

bool cancelled(ContextProgress* progress, u8 step) {
    if (!progress) return false;
    progress->step = step;
    return progress->cancel.load();
}

void note_cache_failure(const Status& s, std::vector<Diagnostic>& notes) {
    for (const Diagnostic& d : s.diagnostics()) notes.push_back(warning(d.code, d.message, d.subject));
}

std::function<void()>& load_hook() {
    static std::function<void()> hook;
    return hook;
}

}  // namespace

namespace detail {

ContextSwitches& context_switches() {
    static ContextSwitches switches;
    return switches;
}

void set_context_load_hook(std::function<void()> hook) { load_hook() = std::move(hook); }

std::array<u8, 32> context_fingerprint(std::span<const u8> quest_part, std::span<const u8> pc_part) {
    const u32 version = kQuestExportContextVersion;
    const std::span<const u8> version_bytes(reinterpret_cast<const u8*>(&version), sizeof version);
    if (context_switches().fingerprint_without_quest) {
        const std::array<std::span<const u8>, 2> parts{pc_part, version_bytes};
        return sha256_parts(parts);
    }
    const std::array<std::span<const u8>, 3> parts{quest_part, pc_part, version_bytes};
    return sha256_parts(parts);
}

Status write_cache_file(const fs::path& file, std::span<const u8> payload) {
    std::vector<u8> bytes(kMagic, kMagic + 4);
    const u32       version = kQuestExportContextVersion;
    bytes.insert(bytes.end(), reinterpret_cast<const u8*>(&version), reinterpret_cast<const u8*>(&version) + 4);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    const std::array<std::span<const u8>, 1> parts{std::span<const u8>(bytes)};
    const std::array<u8, 32>                 sum = sha256_parts(parts);
    bytes.insert(bytes.end(), sum.begin(), sum.end());

    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    // Unique per writer: two editors sharing the cache never write the same temp file.
    const fs::path temp = file.parent_path() / (path_utf8(file.filename()) + "." + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())) + ".tmp");
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out) {
            fs::remove(temp, ec);
            return Status(refuse("QUEST.CONTEXT.CACHE_WRITE", "the Quest data cache cannot be written; the next export reads the Quest data again",
                                 path_utf8(file)));
        }
    }
    fs::rename(temp, file, ec);
    if (ec) {
        fs::remove(temp, ec);
        return Status(refuse("QUEST.CONTEXT.CACHE_WRITE", "the Quest data cache cannot be written; the next export reads the Quest data again", path_utf8(file)));
    }
    return {};
}

std::optional<std::vector<u8>> read_cache_file(const fs::path& file) {
    std::optional<std::vector<u8>> bytes = read_whole(file);
    if (!bytes || bytes->size() < 40 || std::memcmp(bytes->data(), kMagic, 4) != 0) return std::nullopt;
    u32 version = 0;
    std::memcpy(&version, bytes->data() + 4, 4);
    if (version != kQuestExportContextVersion) return std::nullopt;
    const std::span<const u8> body(bytes->data(), bytes->size() - 32);
    if (!context_switches().trust_cache_bytes) {
        const std::array<std::span<const u8>, 1> parts{body};
        if (std::memcmp(sha256_parts(parts).data(), bytes->data() + body.size(), 32) != 0) return std::nullopt;
    }
    return std::vector<u8>(bytes->begin() + 8, bytes->begin() + static_cast<std::ptrdiff_t>(body.size()));
}

// INSTALL.txt records the sha256 of the manifest it pushed as manifests/<id>.echoconstruct. A live manifest with that
// sha is a pack's own, even in a copy of the headset's data that left the zero-byte package markers behind.
bool live_manifest_is_recorded_pack(const fs::path& record) {
    const std::optional<std::vector<u8>> text = read_whole(record);
    const std::optional<std::vector<u8>> live = read_whole(record.parent_path() / record.stem());
    if (!text || !live || text->size() < 64) return false;
    const std::array<std::span<const u8>, 1> parts{*live};
    const std::array<u8, 32> sum = sha256_parts(parts);
    static constexpr char kHex[] = "0123456789abcdef";
    for (std::size_t i = 0; i < 32; ++i)
        if (std::tolower((*text)[2 * i]) != kHex[sum[i] >> 4] || std::tolower((*text)[2 * i + 1]) != kHex[sum[i] & 15]) return false;
    return true;
}

Result<std::optional<fs::path>> installed_stock_copy(const fs::path& android) {
    std::error_code ec;
    bool            markers = false;
    for (const fs::directory_entry& e : fs::directory_iterator(android / "packages", ec))
        markers = markers || e.path().extension() == ".echoconstruct";
    if (!context_switches().ignore_install_record)
        for (const fs::directory_entry& e : fs::directory_iterator(android / "manifests", ec))
            markers = markers || (e.path().extension() == ".echoconstruct" && live_manifest_is_recorded_pack(e.path()));
    for (const fs::directory_entry& e : fs::directory_iterator(android / "manifests", ec)) {
        if (e.path().extension() != ".stock") continue;
        const std::optional<std::vector<u8>> copy = read_whole(e.path());
        const std::optional<std::vector<u8>> live = read_whole(e.path().parent_path() / e.path().stem());
        // A copy equal to the live manifest is a backup left after the pack was removed: the folder is stock.
        if (copy && live && *copy == *live && !markers) continue;
        return std::optional<fs::path>(e.path());
    }
    if (markers) {
        return refuse("QUEST.CORPUS.NOT_STOCK",
                      "This Quest data holds an EchoConstruct pack and no copy of the stock manifest, so the game's own files cannot be told "
                      "from the pack's. Copy the game data from a headset without an EchoConstruct pack.",
                      path_utf8(android));
    }
    return std::optional<fs::path>{};
}

}  // namespace detail

std::optional<fs::path> quest_packages_root(const fs::path& quest_data) {
    if (quest_data.empty()) return std::nullopt;
    std::error_code ec;
    for (const fs::path& candidate : {quest_data, quest_data / "android", quest_data / "rad15" / "android"})
        if (fs::is_directory(candidate / "manifests", ec)) return candidate;
    return std::nullopt;
}

Result<Context> load_quest_export_context(const QuestExportPaths& paths, ContextProgress* progress) {
    std::error_code ec;
    if (paths.quest_data.empty() || !fs::exists(paths.quest_data, ec)) {
        return refuse("QUEST.CORPUS.MISSING", "Choose the Quest game data folder (rad15\\android from the headset) in Settings to export for Quest.",
                      path_utf8(paths.quest_data));
    }
    if (paths.pc_extract.empty() || !fs::is_directory(paths.pc_extract, ec)) {
        return refuse("QUEST.CORPUS.MISSING", "The PC game extract is missing; the Quest export reads the PC stock files from it.",
                      path_utf8(paths.pc_extract));
    }
    const fs::path cache_root = paths.cache_dir.empty() ? app_data_root() / "cache" : paths.cache_dir;
    if (inside(cache_root, paths.quest_data)) {
        return refuse("QUEST.WRITE.INSIDE_QUEST_DATA", "The Quest data cache must not be inside the Quest game data; choose another cache folder.",
                      path_utf8(cache_root));
    }
    const auto stop = [] { return refuse("QUEST.CONTEXT.CANCELLED", "Reading the Quest data was cancelled.", ""); };

    std::vector<Diagnostic> notes;
    if (cancelled(progress, 1)) return stop();
    Result<QuestSide> quest = open_quest(paths.quest_data, cache_root, notes);
    if (!quest.has_value()) return pass_on<Context>(quest);
    if (paths.combat)
        if (Status laid = lay_combat(quest.value(), *paths.combat, notes); !laid.ok())
            return std::vector<Diagnostic>(laid.diagnostics().begin(), laid.diagnostics().end());
    if (cancelled(progress, 2)) return stop();
    Result<detail::ExtractRows> pc_rows = detail::open_extract_rows(paths.pc_extract, Platform::Win10);
    if (!pc_rows.has_value()) return pass_on<Context>(pc_rows);
    Result<dist::StockIndex> pc_stock = dist::StockIndex::load(paths.pc_extract, Platform::Win10);
    if (!pc_stock.has_value()) return pass_on<Context>(pc_stock);
    Result<dist::StockIndex> quest_stock = dist::StockIndex::from_keys(Platform::Android, quest.value().keys);
    if (!quest_stock.has_value()) return pass_on<Context>(quest_stock);

    auto ctx = std::make_shared<QuestExportContext>();
    ctx->combat = paths.combat;
    ctx->quest = quest.value().rows;
    ctx->pc = std::shared_ptr<const RowSource>(std::move(pc_rows.value().rows));
    ctx->pc_stock = std::make_shared<const dist::StockIndex>(std::move(pc_stock.value()));
    ctx->quest_stock = std::make_shared<const dist::StockIndex>(std::move(quest_stock.value()));
    ctx->quest_corpus = quest.value().corpus;
    ctx->quest_manifest = std::move(quest.value().stock_manifest);
    if (!ctx->quest_manifest.empty()) {
        const std::array<std::span<const u8>, 1> parts{std::span<const u8>(ctx->quest_manifest)};
        ctx->quest_manifest_sha = sha256_parts(parts);
    }
    const std::array<u8, 32> fingerprint = detail::context_fingerprint(quest.value().fingerprint_part, pc_rows.value().fingerprint);
    const fs::path           dir = cache_root / "quest_export" / hex_of(fingerprint);
    const NameOf             level_names = roster_level_names();

    if (cancelled(progress, 3)) return stop();
    Result<LevelRoster> roster = LevelRoster::build(*ctx->pc_stock, *ctx->quest_stock, *ctx->quest, level_names);
    if (!roster.has_value()) return pass_on<Context>(roster);
    for (const Diagnostic& d : roster.diagnostics()) notes.push_back(d);
    ctx->roster = std::make_shared<const LevelRoster>(std::move(roster.value()));
    ctx->classes = classify_types(*ctx->pc, *ctx->quest);
    Result<std::unique_ptr<AssetGraph>> graph = AssetGraph::load(ctx->pc);
    if (!graph.has_value()) return pass_on<Context>(graph);
    ctx->pc_graph = std::shared_ptr<const AssetGraph>(std::move(graph.value()));

    if (cancelled(progress, 4)) return stop();
    if (std::optional<QuestBudget> budget = cached(dir / "budget.bin", &budget_from)) {
        ctx->budget = std::move(*budget);
    } else {
        Result<QuestBudget> derived = derive_quest_budget(ctx->quest, level_names);
        if (!derived.has_value()) return pass_on<Context>(derived);
        ctx->budget = std::move(derived.value());
        if (Status s = detail::write_cache_file(dir / "budget.bin", budget_bytes(ctx->budget)); !s.ok()) note_cache_failure(s, notes);
    }

    if (cancelled(progress, 5)) return stop();
    if (std::optional<GraphicsPolicy> policy = cached(dir / "policy.bin", &policy_from)) {
        ctx->graphics = std::move(*policy);
    } else {
        Result<GraphicsPolicy> derived = census_graphics(*ctx->pc, *ctx->quest, level_names);
        if (!derived.has_value()) return pass_on<Context>(derived);
        ctx->graphics = std::move(derived.value());
        if (Status s = detail::write_cache_file(dir / "policy.bin", evidence_bytes(ctx->graphics)); !s.ok()) note_cache_failure(s, notes);
        const std::string tsv = graphics_census_tsv(ctx->graphics);   // for people; the loader reads policy.bin
        std::ofstream(dir / "policy.tsv", std::ios::binary).write(tsv.data(), static_cast<std::streamsize>(tsv.size()));
    }

    if (cancelled(progress, 6)) return stop();
    ctx->layouts = std::make_shared<const QuestMaterialLayouts>(stock_layouts(*ctx->quest));
    std::optional<MaterialDraws> draws = cached(dir / "materials.bin", &draws_from);
    if (!draws) {
        draws = pc_material_draws(*ctx->pc);
        if (Status s = detail::write_cache_file(dir / "materials.bin", draws_bytes(*draws)); !s.ok()) note_cache_failure(s, notes);
    }
    {
        const u64 material_type = type_hash("CGMaterialResourceWin10");
        const std::optional<u64> quest_shaderset = android_type(type_hash("CGShaderSetResourceWin10"));
        std::unordered_set<u64> quest_shadersets;
        if (quest_shaderset)
            for (u64 name : ctx->quest->names_of(*quest_shaderset)) quest_shadersets.insert(name);
        std::vector<std::vector<u8>>  bytes;
        std::vector<StockMaterialUse> uses;
        const std::vector<u64>        materials = ctx->pc->names_of(material_type);
        ctx->quest_rows = std::make_shared<const QuestDrawRows>(*ctx->quest);
        ctx->pc_shader_sites = pc_shader_sites(*ctx->pc, *draws);
        const MaterialDraws quest_draws = ctx->quest_rows->draws();
        bytes.reserve(materials.size());
        for (u64 m : materials) {
            std::optional<std::vector<u8>> b = row(*ctx->pc, material_type, m);
            if (!b) continue;
            bytes.push_back(std::move(*b));
            // A material Quest has too is judged by the rows Quest draws it with, any other by its PC rows.
            if (const auto on_quest = quest_draws.find(m); on_quest != quest_draws.end()) uses.push_back({m, bytes.back(), on_quest->second});
            else if (const auto on_pc = draws->find(m); on_pc != draws->end()) uses.push_back({m, bytes.back(), on_pc->second});
        }
        ctx->materials = std::make_shared<const QuestMaterialCapability>(std::move(quest_shadersets), uses);
        ctx->stock_material_draws = std::make_shared<const MaterialDraws>(std::move(*draws));   // a map move keeps its nodes: `uses` stays valid
    }

    if (cancelled(progress, 7)) return stop();
    ctx->twins = stock_twins(*ctx->quest);
    if (std::optional<detail::PortWitness> ports = cached(dir / "ports.bin", &ports_from)) {
        ctx->quest_ports = std::move(*ports);
    } else {
        ctx->quest_ports = quest_port_witness(*ctx->quest);
        if (Status s = detail::write_cache_file(dir / "ports.bin", ports_bytes(ctx->quest_ports)); !s.ok()) note_cache_failure(s, notes);
    }
    if (ctx->quest_ports.empty()) {
        notes.push_back(warning("QUEST.CORPUS.NO_SCRIPT_PORTS",
                                "No Quest script module's port bindings could be read, so every port of an authored script will be listed as unwitnessed on Quest.",
                                path_utf8(paths.quest_data)));
    }
    if (const auto texture = family_type("cgtextureresource"); texture) {
        const std::optional<u64> type = android_type(*texture);
        for (std::string_view name : {"common_white", "def_white"}) {
            if (type && ctx->quest->has(*type, static_cast<u64>(rad_hash(name)))) {
                ctx->quest_default_texture = static_cast<u64>(rad_hash(name));
                break;
            }
        }
    }
    if (ctx->quest_default_texture == 0) {
        notes.push_back(warning("QUEST.CORPUS.NO_DEFAULT_TEXTURE",
                                "The Quest data has no common_white texture, so a material whose texture cannot be carried keeps a binding to nothing.",
                                path_utf8(paths.quest_data)));
    }

    ctx->quest_wwise_ids = quest_stock_wwise_ids(ctx->twins);
    // Every map shares that list, and an arena map can't count on the combat pack's sounds.
    if (!ctx->combat) publish_quest_wwise_ids(paths, std::make_shared<const std::vector<u32>>(ctx->quest_wwise_ids));

    Result<Context> out(Context(std::move(ctx)));
    for (Diagnostic& d : notes) out.add(std::move(d));
    return out;
}

Result<QuestStockTwins> load_quest_stock_twins(const QuestExportPaths& paths) {
    std::error_code ec;
    if (paths.quest_data.empty() || !fs::exists(paths.quest_data, ec)) {
        return refuse("QUEST.CORPUS.MISSING", "Choose the Quest game data folder (rad15\\android from the headset) in Settings to export for Quest.",
                      path_utf8(paths.quest_data));
    }
    const fs::path cache_root = paths.cache_dir.empty() ? app_data_root() / "cache" : paths.cache_dir;
    if (inside(cache_root, paths.quest_data)) {
        return refuse("QUEST.WRITE.INSIDE_QUEST_DATA", "The Quest data cache must not be inside the Quest game data; choose another cache folder.",
                      path_utf8(cache_root));
    }
    std::vector<Diagnostic> notes;
    Result<QuestSide> quest = open_quest(paths.quest_data, cache_root, notes);
    if (!quest.has_value()) return pass_on<QuestStockTwins>(quest);
    return stock_twins(*quest.value().rows);
}

struct QuestContextCache::State {
    std::mutex                       lock;
    std::condition_variable          done;
    u64                              generation = 0;   // the latest request
    u64                              finished = 0;     // the request `result` answers
    std::optional<Result<Context>>   result;
    std::shared_ptr<ContextProgress> progress;
    std::vector<std::thread>         workers;
};

QuestContextCache::QuestContextCache() : state_(std::make_unique<State>()) {}

QuestContextCache::~QuestContextCache() {
    std::vector<std::thread> workers;
    {
        std::lock_guard hold(state_->lock);
        if (state_->progress) state_->progress->cancel = true;
        workers.swap(state_->workers);
    }
    for (std::thread& t : workers) t.join();
}

void QuestContextCache::request(const QuestExportPaths& paths) {
    std::lock_guard hold(state_->lock);
    if (state_->progress) state_->progress->cancel = true;
    const u64 generation = ++state_->generation;
    auto      progress = std::make_shared<ContextProgress>();
    state_->progress = progress;
    state_->result.reset();
    State* state = state_.get();
    state_->workers.emplace_back([state, paths, generation, progress] {
        if (const std::function<void()>& hook = load_hook()) hook();
        Result<Context> loaded = load_quest_export_context(paths, progress.get());
        std::lock_guard hold(state->lock);
        if (generation != state->generation) return;   // a newer request superseded this one
        state->result = std::move(loaded);
        state->finished = generation;
        state->done.notify_all();
    });
}

std::shared_ptr<const QuestExportContext> QuestContextCache::ready() const noexcept {
    std::lock_guard hold(state_->lock);
    return state_->result && state_->result->ok() ? state_->result->value() : nullptr;
}

Result<Context> QuestContextCache::wait() {
    std::unique_lock hold(state_->lock);
    if (state_->generation == 0) return refuse("QUEST.CORPUS.MISSING", "No Quest data was requested; choose the Quest data folder in Settings.", "");
    state_->done.wait(hold, [&] { return state_->result.has_value() && state_->finished == state_->generation; });
    return *state_->result;
}

}  // namespace echo::quest
