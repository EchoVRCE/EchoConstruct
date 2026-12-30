#include <ui/map_cost.hpp>
#include <ui/app_jobs.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <numeric>
#include <set>
#include <sstream>
#include <unordered_set>

#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/bakes/probe_set.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/quest_wwise_ids.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <ui/views.hpp>

namespace echo::ui {
namespace fs = std::filesystem;
namespace {

u64 hash_of(std::string_view s) { return static_cast<u64>(rad_hash(s)); }

const u64 kModel = hash_of("CGInstancedModelResourceWin10");
const u64 kMeshList = hash_of("CGMeshListResourceWin10");
const u64 kTexture = hash_of("cgtextureresourceWin10");
const u64 kMeshListGpu = hash_of("CGMeshListResourceWin10gpu");
const u64 kSoundBank = hash_of("CWWiseSoundBankResourceWin10");
const u64 kProbeSet = hash_of("CGReflectionProbeResourceWin10");

std::atomic<CostMutant> g_mutant{CostMutant::None};

u64 share_percent(u64 value, u64 reference) { return reference == 0 ? 0 : (value * 100 + reference / 2) / reference; }

u64 chain_total(const std::vector<u64>& level_bytes) {
    u64 total = 0;
    for (const u64 b : level_bytes) total += b;
    return total;
}


// The Quest planning estimate of a Document texture, as budget_texture_from_pc_header_astc4x4 makes for a PC one:
// every level at ASTC 4x4, largest first (the Document keeps its mips smallest first).
quest::BudgetTexture astc4x4_of(const model::Resource& r, const model::TextureBody& t) {
    quest::BudgetTexture out;
    out.key = {kTexture, static_cast<u64>(r.name)};
    out.name = foundation::id_name(out.key.second, foundation::IdKind::Texture);
    for (auto mip = t.mips.rbegin(); mip != t.mips.rend(); ++mip) {
        if (out.level_bytes.empty()) out.width = mip->width, out.height = mip->height;
        out.level_bytes.push_back(static_cast<u64>((mip->width + 3) / 4) * ((mip->height + 3) / 4) * 16);
    }
    return out;
}

ModelCost document_mesh_cost(const model::MeshBody& m) {
    return {m.indices.size() / 3, static_cast<u32>(std::max<std::size_t>(m.submeshes.size(), 1))};
}

u64 placed_model(const model::Actor& a) {
    if (const u64 m = actor_model_asset(a); m != 0) return m;
    return importers::static_model_of(a).value_or(0);
}

// The byte size of a WAV file's data chunk; 0 when the file is missing or not RIFF/WAVE.
u64 wav_pcm_bytes(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    char          riff[12];
    if (!in.read(riff, 12) || std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(riff + 8, "WAVE", 4) != 0) return 0;
    char chunk[8];
    while (in.read(chunk, 8)) {
        u32 size = 0;
        std::memcpy(&size, chunk + 4, 4);
        if (std::memcmp(chunk, "data", 4) == 0) return size;
        in.seekg(size + (size & 1), std::ios::cur);
    }
    return 0;
}

u64 mix64(u64 h, u64 word) {
    for (int i = 0; i < 8; ++i) {
        h ^= (word >> (i * 8)) & 0xFF;
        h *= 0x100000001b3ull;
    }
    return h;
}

u64 mix_text(u64 h, std::string_view text) {
    for (const char ch : text) {
        h ^= static_cast<u8>(ch);
        h *= 0x100000001b3ull;
    }
    return mix64(h, text.size());
}

std::string local_hhmm() {
    const std::time_t now = std::time(nullptr);
    std::tm           local{};
    localtime_s(&local, &now);
    char out[8];
    std::snprintf(out, sizeof out, "%02d:%02d", local.tm_hour, local.tm_min);
    return out;
}

}  // namespace

u32 CostColumn::percent() const noexcept {
    if (!measured) return 0;
    if (ref_memory_bytes != 0) return static_cast<u32>(share_percent(memory_bytes, ref_memory_bytes));
    return static_cast<u32>(std::max(share_percent(triangles, ref_triangles), share_percent(texture_bytes, ref_texture_bytes)));
}

QuestFit quest_fit(const CostColumn& quest, std::optional<u64> spot) {
    if (!quest.measured || !spot) return {};
    const auto grouped = [](u64 value) {
        std::string out = std::to_string(value);
        for (std::size_t at = out.size(); at > 3; at -= 3) out.insert(at - 3, 1, ',');
        return out;
    };
    const auto  megabytes = [](u64 bytes) { return std::to_string((bytes + (1u << 19)) >> 20) + " MB"; };
    const std::string smooth = "Quest draws about " + grouped(kQuestSpotTriangles) + " smoothly.";
    QuestFit fit;
    fit.percent = std::max(quest.percent(), static_cast<u32>(share_percent(*spot, kQuestSpotMost)));
    if (quest.ref_memory_bytes != 0 && quest.memory_bytes > quest.ref_memory_bytes) {
        fit.verdict = QuestFit::Verdict::TooHeavy;
        fit.text = "doesn't fit. It needs " + megabytes(quest.memory_bytes) + " of memory after the export shrinks its pictures, and the limit is "
                   + megabytes(quest.ref_memory_bytes) + ". Use fewer or smaller pictures and models.";
    } else if (*spot > kQuestSpotMost) {
        fit.verdict = QuestFit::Verdict::TooHeavy;
        fit.text = "probably too heavy. The busiest spot has " + grouped(*spot) + " triangles. " + smooth
                   + " The export combines and simplifies what stands still, but only to about " + grouped(*spot / kQuestExportLeaves)
                   + ", and imported models may simplify less. Spread the objects out, or use simpler models.";
    } else if (*spot > kQuestSpotTriangles) {
        fit.verdict = QuestFit::Verdict::LosesDetail;
        fit.text = "fits, with less detail. The busiest spot has " + grouped(*spot) + " triangles. " + smooth
                   + " The export combines and simplifies what stands still until it fits. Imported models may simplify less.";
    } else {
        fit.verdict = QuestFit::Verdict::Fits;
        fit.text = "fits.";
    }
    return fit;
}

std::string cost_basis_text(const MapCost& cost) {
    if (cost.basis == CostBasis::None || g_mutant.load() == CostMutant::HideBasis) return {};
    return "Live: measured at " + cost.measured_at + " from the map as it is now. Baked lighting counts as the stock level's until the next bake.";
}

CostMutant parse_cost_mutant(std::string_view name) {
    if (name == "quest-raw-bytes") return CostMutant::QuestRawBytes;
    if (name == "hide-basis") return CostMutant::HideBasis;
    if (name == "settings-not-folded") return CostMutant::SettingsNotFolded;
    if (name == "stock-probes") return CostMutant::StockProbes;
    return CostMutant::None;
}
void set_cost_mutant(CostMutant m) { g_mutant.store(m); }

PcLoad measure_pc_load(const quest::AssetGraph& pc, std::span<const quest::AssetKey> entries) {
    // The walk measure_level_input makes, so the PC and Quest columns count the same files.
    std::set<quest::AssetKey> keys;
    for (const quest::AssetKey& entry : entries) {
        if (!quest::AssetGraph::walks(entry.first) || !pc.contains(entry)) continue;
        for (const quest::AssetKey& k : pc.closure(entry)) keys.insert(k);
    }
    PcLoad load;
    for (const quest::AssetKey& k : keys) {
        if (k.first != kTexture && k.first != kModel && k.first != kMeshList) continue;
        const std::optional<std::vector<u8>> header = pc.read(k);
        if (!header) {
            ++load.undecoded;
            continue;
        }
        if (k.first == kTexture) {
            const std::optional<quest::BudgetTexture> t = quest::budget_texture_from_header(*header);
            if (!t) {
                ++load.undecoded;
                continue;
            }
            load.texture_bytes += chain_total(t->level_bytes);
            continue;
        }
        ModelCost   cost;
        std::string error;
        if (k.first == kModel) {
            codecs::MeshResourceReader reader;
            if (!reader.decode_header(*header, error)) {
                ++load.undecoded;
                continue;
            }
            const codecs::MeshResource& res = reader.resource();
            for (const std::uint32_t row : res.rows_for_distance(0.0f)) {
                const codecs::MeshRow& r = res.meshes[row];
                for (u32 d = r.draw_first; d < r.draw_first + r.draw_count && d < res.draws.size(); ++d) {
                    cost.triangles += res.draws[d].index_count / 3;
                    ++cost.draws;
                }
            }
        } else {
            const std::optional<std::vector<u8>> gpu = pc.read_sidecar(k, kMeshListGpu);
            codecs::MeshListReader               reader;
            if (!gpu || !reader.decode(*header, *gpu, error)) {
                ++load.undecoded;
                continue;
            }
            for (const codecs::MeshListDraw& d : reader.resource().draws) {
                cost.triangles += d.index_count / 3;
                ++cost.draws;
            }
        }
        load.triangles += cost.triangles;
        load.models.emplace(k.second, cost);
    }
    return load;
}

u64 pc_reference_key(std::span<const importers::StockList> lists, std::size_t file_count) {
    u64        h = 0xcbf29ce484222325ull;
    const auto mix = [&h](u64 word) {
        for (int i = 0; i < 8; ++i) {
            h ^= (word >> (i * 8)) & 0xFF;
            h *= 0x100000001b3ull;
        }
    };
    mix(2);   // the measure's version: bump when measure_pc_load counts differently
    mix(file_count);
    for (const importers::StockList& s : lists) {
        mix(s.level);
        mix(s.list.entries.size());
        for (const auto& [type, name] : s.list.entries) mix(type), mix(name);
    }
    return h;
}

std::optional<PcReference> pc_reference(const quest::AssetGraph& pc, const importers::CorpusResources& corpus, const std::atomic<bool>* cancel) {
    PcReference ref;
    ref.key = pc_reference_key(corpus.stock_lists(), corpus.file_count());
    for (const importers::StockList& s : corpus.stock_lists()) {
        if (cancel != nullptr && cancel->load()) return std::nullopt;
        const std::optional<std::string> name = dist::stock_level_name(s.level);
        if (!name) continue;
        const PcLoad load = measure_pc_load(pc, s.list.entries);
        if (load.triangles > ref.triangles) ref.triangles = load.triangles, ref.triangle_level = *name;
        if (load.texture_bytes > ref.texture_bytes) ref.texture_bytes = load.texture_bytes, ref.texture_level = *name;
    }
    return ref;
}

std::optional<PcReference> read_pc_reference(const fs::path& file, u64 key) {
    std::ifstream in(file);
    std::string   line;
    if (!std::getline(in, line)) return std::nullopt;
    std::istringstream fields(line);
    std::string        version, key_hex;
    PcReference        ref;
    if (!(fields >> version >> key_hex >> ref.triangles >> ref.texture_bytes >> ref.triangle_level >> ref.texture_level)) return std::nullopt;
    if (version != "v1" || !foundation::HexKey(key).spells(key_hex)) return std::nullopt;
    ref.key = key;
    return ref;
}

void write_pc_reference(const fs::path& file, const PcReference& ref) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    const fs::path partial = fs::path(file).concat(".partial");
    {
        std::ofstream out(partial, std::ios::trunc);
        out << "v1\t" << foundation::HexKey(ref.key) << '\t' << ref.triangles << '\t' << ref.texture_bytes << '\t' << ref.triangle_level << '\t'
            << ref.texture_level << '\n';
        if (!out) return;
    }
    fs::rename(partial, file, ec);
}

std::vector<quest::AssetKey> map_stock_entries(const importers::CorpusResources& corpus, const model::Document& doc, std::string_view level,
                                               std::string_view parent, std::span<const u64> opened_values) {
    const importers::StockList* stock = corpus.stock_list(hash_of(level));
    const importers::LoadList   base = stock != nullptr ? stock->list : importers::LoadList{};
    std::vector<quest::AssetKey> out(base.entries.begin(), base.entries.end());
    Result<importers::LoadedSet> loaded = importers::LoadedSet::of(corpus, base);
    if (!loaded.has_value()) return out;
    Result<std::vector<importers::PlannedRoot>> planned =
        importers::plan_document_roots(corpus, loaded.value(), parent.empty() ? 0 : hash_of(parent), doc, opened_values);
    if (!planned.has_value()) return out;
    importers::EntrySet added;
    const auto          add = [&](const importers::Entry& e) {
        if (!loaded.value().contains(e) && added.insert(e).second) out.push_back(e);
    };
    for (const importers::PlannedRoot& p : planned.value()) {
        if (p.root.channel == importers::RootChannel::StockTexture) {
            add({p.root.type, p.root.name});
            continue;
        }
        if (p.donor == nullptr) continue;   // export refuses it (CB.LOADLIST.NO_DONOR); the export check names it
        Result<std::shared_ptr<const importers::ClosureFiles>> closure = corpus.closure(p.root.type, p.root.name);
        if (!closure.has_value()) continue;
        for (const importers::Entry& e : closure.value()->entries) add(e);
    }
    return out;
}

quest::BudgetInput quest_budget_input(const CostInputs& in) {
    quest::BudgetInput budget;
    if (in.pc_graph != nullptr) {
        Result<quest::BudgetInput> stock = quest::measure_level_input(*in.pc_graph, in.stock_entries, platform::Platform::Win10, nullptr,
                                                                        in.quest_budget != nullptr ? &in.quest_budget->parent_assets : nullptr);
        if (stock.has_value()) budget = std::move(stock.value());
    }
    for (const model::Resource& r : in.doc->resources) {
        if (const auto* mesh = std::get_if<model::MeshBody>(&r.body); mesh != nullptr && r.kind == model::ResourceKind::Mesh) {
            const u64 name = static_cast<u64>(r.name);
            const ModelCost m = document_mesh_cost(*mesh);
            budget.meshes.push_back(quest::BudgetMesh{{kModel, name}, foundation::id_name(name, foundation::IdKind::Mesh), m.triangles, std::nullopt});
            budget.draws += m.draws;
        } else if (const auto* texture = std::get_if<model::TextureBody>(&r.body); texture != nullptr && r.kind == model::ResourceKind::Texture) {
            budget.textures.push_back(astc4x4_of(r, *texture));
        }
    }
    budget.instances = static_cast<u64>(std::ranges::count_if(in.doc->actors, [](const model::Actor& a) { return placed_model(a) != 0; }));
    return budget;
}

quest::BudgetPlan quest_memory_plan(const CostInputs& in) {
    CostInputs added = in;
    if (!in.quest_levels.empty()) added.stock_entries = in.stock_entries.subspan(std::min(in.level_entries, in.stock_entries.size()));
    quest::BudgetInput own = quest_budget_input(added);
    for (quest::BudgetTexture& t : own.textures) t.use = quest::TextureUse::Surface;
    for (const model::Resource& r : in.doc->resources)
        if (const auto* mesh = std::get_if<model::MeshBody>(&r.body); mesh != nullptr && r.kind == model::ResourceKind::Mesh) {
            constexpr u64 kVertexBytes = 48, kIndexBytes = 2;   // what the importer's vertex layout takes
            own.mesh_bytes += mesh->positions.size() * kVertexBytes + mesh->indices.size() * kIndexBytes;
        }
    std::vector<quest::LevelDemand> levels(in.quest_levels.begin(), in.quest_levels.end());
    if (const std::optional<u64> probes = own_probe_set_quest_bytes(*in.doc)) {
        own.probe_bytes = *probes;
        if (!levels.empty()) levels.front().probe_bytes = 0;
    }
    const model::QuestOverrides& settings = in.doc->quest_overrides;
    return quest::plan_map_memory(levels, {std::move(own.textures), own.probe_bytes, own.mesh_bytes}, *in.quest_budget,
                                  {settings.keep_full_size ? quest::BudgetMode::Report : quest::BudgetMode::Fit, settings.texture_max_dim});
}

MapCost measure_map_cost(const CostInputs& in) {
    const model::Document& doc = *in.doc;
    MapCost                cost;
    cost.revision = in.revision;
    cost.basis = CostBasis::Live;
    cost.measured_at = local_hhmm();
    cost.objects = static_cast<u32>(doc.actors.size());
    cost.lights = static_cast<u32>(doc.lights.size());
    cost.runtime_lights = static_cast<u32>(
        std::ranges::count_if(doc.lights, [](const model::SceneLight& l) { return model::use_of(l) != model::LightUse::BakedOnly; }));
    cost.scripts = static_cast<u32>(script::script_assets(doc).size());

    PcLoad pc = in.pc_graph != nullptr ? measure_pc_load(*in.pc_graph, in.stock_entries) : PcLoad{};
    cost.undecoded = pc.undecoded;
    for (const model::Resource& r : doc.resources) {
        if (const auto* mesh = std::get_if<model::MeshBody>(&r.body); mesh != nullptr && r.kind == model::ResourceKind::Mesh) {
            const ModelCost m = document_mesh_cost(*mesh);
            pc.triangles += m.triangles;
            pc.models[static_cast<u64>(r.name)] = m;
        } else if (const auto* texture = std::get_if<model::TextureBody>(&r.body); texture != nullptr && r.kind == model::ResourceKind::Texture) {
            for (const model::TextureMip& mip : texture->mips) pc.texture_bytes += mip.blocks.size();
        }
    }
    cost.pc.triangles = pc.triangles;
    cost.pc.texture_bytes = pc.texture_bytes;
    if (in.pc_graph == nullptr || in.pc_reference == nullptr) {
        cost.pc.missing = in.pc_missing.empty() ? "Measuring the stock levels..." : in.pc_missing;
    } else {
        cost.pc.measured = true;
        cost.pc.ref_triangles = in.pc_reference->triangles;
        cost.pc.ref_texture_bytes = in.pc_reference->texture_bytes;
        cost.pc.ref_triangle_level = in.pc_reference->triangle_level;
        cost.pc.ref_texture_level = in.pc_reference->texture_level;
    }

    if (in.quest_budget == nullptr) {
        cost.quest.missing = in.quest_missing.empty() ? "Set the Quest data folder" : in.quest_missing;
    } else {
        const quest::BudgetInput input = quest_budget_input(in);
        const quest::BudgetPlan  plan = quest::plan_budget(input, *in.quest_budget);
        for (const quest::BudgetTexture& t : input.textures)
            cost.quest_textures.push_back({t.name, std::accumulate(t.level_bytes.begin(), t.level_bytes.end(), u64{0})});
        cost.quest_textures = quest::heaviest_items(std::move(cost.quest_textures));
        cost.quest.measured = true;
        cost.quest.triangles = plan.triangles_before;
        cost.quest.texture_bytes = g_mutant.load() == CostMutant::QuestRawBytes ? cost.pc.texture_bytes : plan.texture_bytes_before;
        cost.quest.ref_triangles = in.quest_budget->triangles;
        cost.quest.ref_texture_bytes = in.quest_budget->texture_bytes;
        cost.quest.ref_triangle_level = in.quest_budget->triangle_level;
        cost.quest.ref_texture_level = in.quest_budget->texture_level;
        cost.quest.memory_bytes = cost.quest_load.memory_bytes = quest_memory_plan(in).memory();
        cost.quest.ref_memory_bytes = in.quest_budget->memory_limit();
        cost.quest_load.texture_bytes = plan.texture_bytes_before;
        cost.quest_load.triangles = plan.triangles_before;
        cost.quest_load.draws = plan.draws;
        cost.quest_load.instances = plan.instances;
        cost.quest_load.live_lights = cost.runtime_lights;
    }

    for (const model::Actor& a : doc.actors) {
        const u64 model = placed_model(a);
        if (model == 0) continue;
        const auto it = pc.models.find(model);
        if (it == pc.models.end()) continue;
        cost.draw_calls += it->second.draws;
        if (importers::static_model_of(a)) cost.object_triangles.push_back({a.id, it->second.triangles});
        cost.top.push_back({static_cast<u64>(a.nodeid), a.name, it->second.triangles, it->second.draws});
    }
    const auto heavier = [](const CostContributor& x, const CostContributor& y) {
        return x.triangles != y.triangles ? x.triangles > y.triangles : x.nodeid < y.nodeid;
    };
    const std::size_t kept = std::min(cost.top.size(), kCostTopCount);
    std::partial_sort(cost.top.begin(), cost.top.begin() + static_cast<std::ptrdiff_t>(kept), cost.top.end(), heavier);
    cost.top.resize(kept);
    return cost;
}

std::vector<quest::TypeUse> quest_type_uses(const model::Document& doc) {
    std::unordered_map<u64, u64>                type_of_system;
    std::unordered_map<u64, quest::TypeUse>     by_type;
    for (const model::Actor& a : doc.actors) {
        for (const model::ComponentInstance& c : a.components) {
            const u64 system = static_cast<u64>(c.system);
            auto [known, added] = type_of_system.try_emplace(system, 0);
            if (added) {
                const codecs::CrEmitter* e = codecs::cr_emitter_for_system(c.system);
                known->second = e != nullptr ? static_cast<u64>(e->type) : 0;
            }
            if (known->second == 0) continue;
            quest::TypeUse& use = by_type[known->second];
            use.win10_type = known->second;
            ++use.count;
            if (use.nodeids.size() < 8) use.nodeids.push_back(static_cast<u64>(a.nodeid));
        }
    }
    std::vector<quest::TypeUse> out;
    out.reserve(by_type.size());
    for (auto& [type, use] : by_type) out.push_back(std::move(use));
    std::ranges::sort(out, [](const quest::TypeUse& x, const quest::TypeUse& y) { return x.win10_type < y.win10_type; });
    return out;
}

std::optional<u64> own_probe_set_quest_bytes(const model::Document& doc) {
    const model::ProbeSetBody* own = bakes::document_probe_set(doc);
    if (own == nullptr) return std::nullopt;
    return static_cast<u64>(own->placements.size()) * codecs::kProbeCubeBytes;
}

std::vector<quest::PreflightSound> preflight_sounds(const CustomSoundSet& set) {
    std::vector<quest::PreflightSound> out;
    out.reserve(set.sounds.size());
    for (const CustomSound& s : set.sounds)
        out.push_back({s.name, {s.ids.sound, s.ids.media, s.ids.event, s.ids.action, s.ids.attenuation, set.bank_id}, 0});
    return out;
}

u64 cost_settings_fingerprint(const CostSettings& s) noexcept {
    u64 h = 0xcbf29ce484222325ull;
    h = mix64(h, s.quest_target);
    h = mix64(h, static_cast<u64>(s.runtime));
    h = mix64(h, s.graph_revision);
    h = mix64(h, s.lights);
    h = mix64(h, s.runtime_lights);
    h = mix_text(h, s.mode_answer);
    h = mix_text(h, s.quest_data);
    if (s.sounds != nullptr) {
        h = mix64(h, s.sounds->bank_id);
        for (const CustomSound& sound : s.sounds->sounds) {
            h = mix_text(h, sound.name);
            for (const u32 id : {sound.ids.sound, sound.ids.media, sound.ids.event, sound.ids.action, sound.ids.attenuation}) h = mix64(h, id);
        }
    }
    return h;
}

u64 CostRevision::operator()(u64 edit_revision, u64 scene_revision, const CostSettings& settings) noexcept {
    const u64 fingerprint = cost_settings_fingerprint(settings);
    if (fingerprint_ && *fingerprint_ != fingerprint) ++changes_;
    fingerprint_ = fingerprint;
    if (g_mutant.load() == CostMutant::SettingsNotFolded) return edit_revision + scene_revision;
    return edit_revision + scene_revision + changes_;
}

fs::path map_cost_cache_dir() { return fs::temp_directory_path() / "echo_editor" / "map_cost"; }

namespace {
// play_job.cpp's Quest export context cache, so the meter and the export share one warm cache.
fs::path quest_context_cache_dir() { return fs::temp_directory_path() / "echo_editor" / "quest_export_cache"; }
}  // namespace

struct MapCostMeter::Caches {
    fs::path                                          pc_corpus;
    std::shared_ptr<const importers::CorpusResources> corpus;
    std::unique_ptr<quest::AssetGraph>                own_graph;
    bool                                              graph_failed{};
    std::optional<PcReference>                        reference;
    fs::path                                          quest_data;
    quest::QuestContextCache                          quest;
    std::string                                       opened_level;
    u64                                               opened_generation{};
    std::vector<u64>                                  opened_values;
    struct WavSize {
        fs::file_time_type mtime;
        u64                pcm_bytes{};
    };
    std::unordered_map<std::string, WavSize>          wav_sizes;     // by path
    std::unordered_map<u64, u64>                      bank_bytes, probe_bytes;   // by stock row name, per Quest data
    std::map<std::string, std::optional<quest::LevelDemand>> level_demand;       // by stock level, per Quest data; none: it can't be measured
};

MapCostMeter::MapCostMeter() : caches_(std::make_unique<Caches>()) {}

MapCostMeter::~MapCostMeter() {
    cancel_.store(true);
    quest_progress_.cancel.store(true);
    if (worker_.valid()) worker_.wait();
}

std::shared_ptr<const MapCost> MapCostMeter::snapshot() const {
    std::lock_guard lock(mutex_);
    return snapshot_;
}

void MapCostMeter::clear() {
    generation_.fetch_add(1);
    seen_revision_ = ~0ull;
    due_ = forced_ = false;
    std::lock_guard lock(mutex_);
    snapshot_.reset();
}

bool MapCostMeter::quest_ready() const noexcept { return caches_->quest.ready() != nullptr; }

void MapCostMeter::start(CostRequest request) {
    busy_.store(true, std::memory_order_release);
    worker_ = ui::app_async([this, r = std::move(request)]() mutable {
        foundation::ScopedIdNamer names(r.names.document, r.names.game);
        struct Done {
            std::atomic<bool>& busy;
            ~Done() { busy.store(false, std::memory_order_release); }
        } done{busy_};
        run(std::move(r));
    });
}

void MapCostMeter::run(CostRequest req) {
    const u64 generation = generation_.load();
    Caches&   c = *caches_;
    if (req.pc_corpus != c.pc_corpus) {
        c.pc_corpus = req.pc_corpus;
        c.corpus.reset();
        c.own_graph.reset();
        c.level_demand.clear();
        c.graph_failed = false;
        c.reference.reset();
    }
    if (!c.pc_corpus.empty() && c.corpus == nullptr) {
        Result<std::shared_ptr<const importers::CorpusResources>> opened = importers::CorpusResources::shared(c.pc_corpus);
        if (opened.has_value()) c.corpus = opened.value();
    }
    if (req.quest_data != c.quest_data) {
        c.quest_data = req.quest_data;
        c.bank_bytes.clear();
        c.probe_bytes.clear();
        c.level_demand.clear();
        if (!c.quest_data.empty()) c.quest.request({c.quest_data, c.pc_corpus.parent_path(), quest_context_cache_dir()});
    }
    const std::shared_ptr<const quest::QuestExportContext> ctx = c.quest_data.empty() ? nullptr : c.quest.ready();
    quest_waiting_.store(!c.quest_data.empty() && ctx == nullptr);

    const quest::AssetGraph* graph = ctx != nullptr && ctx->pc_graph != nullptr ? ctx->pc_graph.get() : c.own_graph.get();
    if (graph == nullptr && c.corpus != nullptr && !c.graph_failed) {
        // The extract root holds the manifest folders; the session's corpus is the main one.
        const fs::path root = fs::is_directory(c.pc_corpus / "carchiveresourceWin10") ? c.pc_corpus.parent_path() : c.pc_corpus;
        Result<std::unique_ptr<quest::AssetGraph>> loaded = quest::AssetGraph::load(root, platform::Platform::Win10);
        if (loaded.has_value()) c.own_graph = std::move(loaded.value());
        c.graph_failed = c.own_graph == nullptr;
        graph = c.own_graph.get();
    }
    if (cancel_.load()) return;

    if (req.level != c.opened_level || generation != c.opened_generation) {
        // What the level held when the meter first saw it stands in for the level as opened: its row values are never
        // new load-list roots (extend_load_list's opened_values).
        c.opened_level = req.level;
        c.opened_generation = generation;
        c.opened_values = importers::row_values(*req.doc);
    }
    const std::vector<quest::AssetKey> entries =
        c.corpus != nullptr ? map_stock_entries(*c.corpus, *req.doc, req.level, req.parent, c.opened_values) : std::vector<quest::AssetKey>{};

    CostInputs in;
    in.doc = req.doc.get();
    in.revision = req.revision;
    in.stock_entries = entries;
    in.pc_graph = graph;
    in.quest_budget = ctx != nullptr ? &ctx->budget : nullptr;
    std::vector<std::string> stock_levels;   // the ones whose Quest memory counts
    const importers::StockList* own_list = c.corpus != nullptr ? c.corpus->stock_list(hash_of(req.level)) : nullptr;
    if (ctx != nullptr && req.quest_target) {
        if (own_list != nullptr) stock_levels.push_back(req.level);
        stock_levels.insert(stock_levels.end(), req.copied_levels.begin(), req.copied_levels.end());
    }
    const bool levels_measured = std::ranges::all_of(stock_levels, [&](const std::string& level) { return c.level_demand.contains(level); });
    if (!levels_measured) in.quest_budget = nullptr;
    in.pc_missing = c.pc_corpus.empty() ? "Set the game folder in Settings > Game"
                    : graph == nullptr  ? "The game's level files did not load"
                                        : "";
    in.quest_missing = c.quest_data.empty() ? "Set the Quest data folder" : ctx == nullptr ? "Loading the Quest data..." : "Measuring the map for Quest...";
    const auto quest_lines = [&](MapCost& cost) {
        if (!req.quest_target) return;
        std::vector<quest::PreflightSound> sounds = req.sounds;
        for (quest::PreflightSound& s : sounds) {
            const fs::path  file = req.sounds_dir / "sounds" / (s.name + ".wav");
            std::error_code ec;
            const fs::file_time_type mtime = fs::last_write_time(file, ec);
            if (ec) continue;
            auto [cached, added] = c.wav_sizes.try_emplace(path_utf8(file));
            if (added || cached->second.mtime != mtime) cached->second = {mtime, wav_pcm_bytes(file)};
            s.pcm_bytes = cached->second.pcm_bytes;
            cost.quest_load.audio_bytes += s.pcm_bytes;
        }
        const std::optional<u64> own_probes =
            g_mutant.load() == CostMutant::StockProbes ? std::nullopt : own_probe_set_quest_bytes(*req.doc);
        if (own_probes) cost.quest_load.probe_bytes += *own_probes;
        if (ctx != nullptr) {
            std::set<quest::AssetKey> counted;   // a load list names a bank once for each of its users: 22 times in the arena's
            for (const quest::AssetKey& k : entries) {
                if (k.first != kSoundBank && (k.first != kProbeSet || own_probes)) continue;
                if (!counted.insert(k).second) continue;
                std::unordered_map<u64, u64>& memo = k.first == kSoundBank ? c.bank_bytes : c.probe_bytes;
                auto [size, added] = memo.try_emplace(k.second, 0);
                if (added && k.first == kSoundBank) {
                    // The Quest twin when the Quest data has one, else the PC bank that would be carried.
                    if (const auto twin = ctx->twins.banks.find(k.second); twin != ctx->twins.banks.end()) size->second = twin->second.size();
                    else if (ctx->pc != nullptr && ctx->pc->has(k.first, k.second))
                        if (Result<std::vector<u8>> bytes = ctx->pc->read(k.first, k.second); bytes.ok()) size->second = bytes.value().size();
                } else if (added && ctx->pc != nullptr && ctx->pc->has(k.first, k.second)) {
                    // The PC probe set's sidecar at the ASTC 4x4 rate, which is BC6H's: the same bytes (no decode here).
                    if (Result<std::vector<u8>> bytes = ctx->pc->read(k.first, k.second); bytes.ok())
                        if (Result<codecs::ReflectionProbeResource> p = codecs::decode_probe_resource(bytes.value()); p.has_value())
                            size->second = p.value().gpumemsize;
                }
                (k.first == kSoundBank ? cost.quest_load.audio_bytes : cost.quest_load.probe_bytes) += size->second;
            }
        }
        const quest::QuestExportPaths paths{c.quest_data, c.pc_corpus.parent_path(), quest_context_cache_dir()};
        const std::shared_ptr<const std::vector<u32>> quest_ids =
            c.quest_data.empty() ? nullptr : quest::quest_wwise_ids_ready(paths);
        const std::vector<quest::TypeUse> types = quest_type_uses(*req.doc);
        quest::QuestPreflightInput input;
        input.quest_target = true;
        input.quest_data = !c.quest_data.empty();
        input.ctx = ctx.get();
        if (quest_ids != nullptr) input.quest_ids = *quest_ids;
        input.runtime = req.quest_runtime;
        input.types = types;
        input.sounds = sounds;
        const std::vector<u64> script_assets = script::script_assets(*req.doc);
        input.script_assets = script_assets;
        input.pc_only = req.pc_only;
        input.load = cost.quest_load;
        cost.quest_preflight = quest::quest_preflight(input);
    };
    const auto publish = [&] {
        MapCost cost = measure_map_cost(in);
        quest_lines(cost);
        auto measured = std::make_shared<const MapCost>(std::move(cost));
        std::lock_guard lock(mutex_);
        if (generation_.load() == generation) snapshot_ = std::move(measured);
    };

    if (!c.reference && graph != nullptr && c.corpus != nullptr) {
        const fs::path file = map_cost_cache_dir() / "pc_reference.tsv";
        c.reference = read_pc_reference(file, pc_reference_key(c.corpus->stock_lists(), c.corpus->file_count()));
        if (!c.reference) {
            publish();   // the map's own numbers while the stock levels are measured, once per install
            c.reference = pc_reference(*graph, *c.corpus, &cancel_);
            if (!c.reference) return;
            write_pc_reference(file, *c.reference);
        }
    }
    in.pc_reference = c.reference ? &*c.reference : nullptr;
    if (!levels_measured) publish();   // the rest, while the Quest half takes its seconds, once per level
    std::vector<quest::LevelDemand> levels;
    for (const std::string& level : stock_levels) {
        const auto [demand, fresh] = c.level_demand.try_emplace(level);
        if (fresh) demand->second = quest::stock_level_demand(*ctx, level, &quest_progress_);
        if (cancel_.load()) return;
        if (!demand->second) continue;
        if (own_list != nullptr && level == req.level) in.level_entries = own_list->list.entries.size();
        levels.push_back(*demand->second);
    }
    in.quest_levels = levels;
    if (ctx != nullptr) in.quest_budget = &ctx->budget;
    if (!cancel_.load()) publish();
}

MapCostMeter& map_cost_meter() {
    static MapCostMeter meter;
    return meter;
}

namespace {
std::optional<u64> g_busiest_spot;
}  // namespace

std::optional<u64> busiest_quest_spot() { return g_busiest_spot; }
void               set_busiest_quest_spot(std::optional<u64> triangles) { g_busiest_spot = triangles; }

QuestFit quest_fit_now() {
    const std::shared_ptr<const MapCost> cost = map_cost_meter().snapshot();
    return cost != nullptr ? quest_fit(cost->quest, g_busiest_spot) : QuestFit{};
}

}  // namespace echo::ui
