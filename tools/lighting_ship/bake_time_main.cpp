// Bakes one of the game's levels as Finish lighting does on Normal and prints how long it took:
//   bake_time <game files> <level> <out folder> [--check-volumes] [--against-original]
// The out folder gets the bake as the editor's cache keeps it. The "light" and "reflections" lines name the baked
// bytes without the key and the times, so two builds that print the same made the same light.
// --check-volumes also judges the light volumes against their reference bake and fails when they miss it.
// --against-original compares the light maps with the game's own and writes both side by side, the game's left.
// Every run fails when the lighting stage's progress goes back or stops short of its end.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <span>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include <echo/assembler/bake_stage.hpp>
#include <echo/bakes/gi_fit.hpp>
#include <echo/bakes/lightmap_merge.hpp>
#include <echo/codecs/bc_decode.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/renderer/bake.hpp>
#include <ui/bake_job.hpp>
#include <ui/controller.hpp>
#include <ui/map_builder.hpp>
#include <ui/session.hpp>

using namespace echo;
namespace fs = std::filesystem;

namespace {

constexpr u32 kSetSize = 1024;

int failed(const char* what, std::span<const Diagnostic> why) {
    std::printf("FAIL %s: %s\n", what, why.empty() ? "no reason given" : why.front().message.c_str());
    return 1;
}

class LightHash {   // FNV-1a
public:
    template <class T>
    void add(const std::vector<T>& values) {
        static_assert(std::is_arithmetic_v<T>);
        for (const std::byte b : std::as_bytes(std::span(values))) hash_ = (hash_ ^ static_cast<u64>(b)) * 0x100000001b3ull;
    }
    void add(const std::vector<bakes::ArtifactFile>& files) {
        for (const bakes::ArtifactFile& file : files) add(file.bytes);
    }
    unsigned long long value() const { return hash_; }

private:
    u64 hash_{0xcbf29ce484222325ull};
};

// Watches the lighting stage as the editor's bar does.
class ProgressCheck {
public:
    explicit ProgressCheck(const render::BakeProgress& progress) : watcher_([this, &progress](std::stop_token stop) {
        while (!stop.stop_requested()) {
            const u32 stage = progress.stage, done = progress.done, total = progress.total;
            if (stage == ui::kStageLighting && total != 0) {
                const double now = static_cast<double>(done) / total;
                back_ = std::max(back_, last_ - now);
                last_ = now;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }) {}
    bool passed() {
        watcher_.request_stop();
        watcher_.join();
        std::printf("progress: went back by %.4f, reached %.3f\n", back_, last_);
        return back_ <= 0.0 && last_ > 0.9;
    }

private:
    double       last_{}, back_{};
    std::jthread watcher_;
};

// A texel's light without its direction, from the values of its GI slices.
Rgb mean_light(const f32 (&slices)[5][3], u32 count) {
    f32 mean[3]{};
    if (count == 4) {
        const f32 four[4][3] = {{slices[0][0], slices[0][1], slices[0][2]}, {slices[1][0], slices[1][1], slices[1][2]},
                                {slices[2][0], slices[2][1], slices[2][2]}, {slices[3][0], slices[3][1], slices[3][2]}};
        const bakes::Texel4 texel = bakes::gi4_from_slices(four);
        for (int c = 0; c < 3; ++c) mean[c] = texel.dc[c];
    } else {
        for (u32 k = 0; k < count; ++k)
            for (int c = 0; c < 3; ++c) mean[c] += slices[k][c] / static_cast<f32>(count);
    }
    return {mean[0], mean[1], mean[2]};
}

double luminance(Rgb c) { return std::max(0.0, 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b); }

double middle(std::vector<double> values) {
    if (values.empty()) return 0.0;
    std::ranges::nth_element(values, values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2));
    return values[values.size() / 2];
}

std::vector<Rgb> original_set(const bakes::StockLayout::Page& page, u32 set, u32 slices) {
    std::vector<Rgb> out(u64{kSetSize} * kSetSize);
    for (u64 block = 0; block < bakes::kSetBlocks; ++block) {
        bakes::StockBlock decoded;
        bakes::decode_stock_block(page, set, block, decoded);
        for (u32 i = 0; i < 16; ++i) {
            f32 values[5][3]{};
            for (u32 k = 0; k < slices; ++k)
                for (int c = 0; c < 3; ++c) values[k][c] = codecs::half_to_float(decoded.gi[k][i][c]);
            const u64 x = block % 256 * 4 + i % 4, y = block / 256 * 4 + i / 4;
            out[y * kSetSize + x] = mean_light(values, slices);
        }
    }
    return out;
}

std::vector<Rgb> baked_set(const bakes::RawLighting& raw, u32 set, u32 slices) {
    constexpr u64 kTexels = u64{kSetSize} * kSetSize;
    std::vector<Rgb> out(kTexels);
    for (u64 t = 0; t < kTexels; ++t) {
        f32 values[5][3]{};
        for (u32 k = 0; k < slices; ++k)
            for (int c = 0; c < 3; ++c) values[k][c] = codecs::half_to_float(raw.gi[((u64{set} * raw.slices_per_set + k) * kTexels + t) * 4 + c]);
        out[t] = mean_light(values, slices);
    }
    return out;
}

void write_pair(const fs::path& file, const std::vector<Rgb>& left, const std::vector<Rgb>& right, double white) {
    std::ofstream out(file, std::ios::binary);
    out << "P6\n" << 2 * kSetSize << ' ' << kSetSize << "\n255\n";
    const auto put = [&](f32 v) { out.put(static_cast<char>(std::lround(255.0 * std::pow(std::clamp(v / white, 0.0, 1.0), 1.0 / 2.2)))); };
    for (u32 y = 0; y < kSetSize; ++y)
        for (const std::vector<Rgb>* side : {&left, &right})
            for (u32 x = 0; x < kSetSize; ++x) {
                const Rgb c = (*side)[u64{y} * kSetSize + x];
                put(c.r), put(c.g), put(c.b);
            }
}

// EV = log2(ours / the game's) over the texels a surface owns, as solve_main's PARITY line.
void compare_with_original(const bakes::BakeInputs& in, const bakes::LightingArtifacts& baked, const fs::path& out) {
    const bakes::RawLighting& raw = baked.lightmaps->raw;
    std::printf("against the original: %u sets, the same charts: %s\n", raw.set_count, baked.charts.identity ? "yes" : "no");
    for (u32 set = 0; set < raw.set_count; ++set) {
        const u32 slices = raw.set_slices[set];
        if (!bakes::stock_page_holds(in.stock.page, set, slices)) {
            std::printf("  set %u: the original has no such set\n", set);
            continue;
        }
        const std::vector<Rgb> original = original_set(in.stock.page, set, slices), ours = baked_set(raw, set, slices);
        std::vector<double> original_light, our_light, error;
        double error_sum = 0.0, signed_sum = 0.0;
        for (u64 t = 0; t < original.size(); ++t) {
            if (raw.owners[u64{set} * original.size() + t] == bakes::kNoIndex) continue;
            original_light.push_back(luminance(original[t]));
            our_light.push_back(luminance(ours[t]));
        }
        const double original_middle = middle(original_light);
        const double floor = std::max(original_middle, 1e-4) / 64.0;   // darker than this counts as black
        for (std::size_t i = 0; i < original_light.size(); ++i) {
            const double ev = std::log2((our_light[i] + floor) / (original_light[i] + floor));
            error.push_back(std::fabs(ev));
            error_sum += std::fabs(ev), signed_sum += ev;
        }
        const double n = std::max<double>(static_cast<double>(error.size()), 1.0);
        std::printf("  set %u: %zu texels, middle light original %.4f ours %.4f, |EV| median %.2f mean %.2f, bias %+.2f\n", set, error.size(),
                    original_middle, middle(our_light), middle(error), error_sum / n, signed_sum / n);
        write_pair(out / ("against_original_" + std::to_string(set) + ".ppm"), original, ours,
                   std::max({original_middle, middle(our_light), 1e-4}) * 4.0);
    }
}

// A level whose light the solver could not rebuild: one object moved, then one more added. Every texel an object of the
// level owns must stay the game's, and the export must take the result as current.
class KeptLightCheck {
public:
    explicit KeptLightCheck(const fs::path& out) : out_(out), cache_(out / "kept_light.ecproj.bake") {}

    int run(const fs::path& corpus, std::string_view level) {
        ui::HeadlessOptions sources;
        sources.corpus = corpus;
        sources.roster = fs::path(ECHO_SOURCE_DIR) / "registry/level_roster.tsv";
        sources.symbol_pool = fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/symbol_pool.txt";
        sources.level_names = fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/level_names.json";
        session_.set_corpus(corpus);
        ui::load_headless_sources(session_, sources);
        if (const Status opened = editor_.open_stock_level(corpus, level); !opened.ok()) return failed("open", opened.diagnostics());
        snapshot_stock_ = bakes::fingerprints_of(session_.document());
        if (!ui::keeps_game_light(session_.lighting_source(), session_.document())) return problem("the level does not keep the game's light");
        const std::optional<ActorId> prop = some_prop();
        if (!prop) return problem("no prop to move");
        const Trs before = model::find_actor(session_.document(), *prop)->transform;
        Trs       at = before;
        at.pos.x += 1.5f;
        if (const Status moved = editor_.move_actors(std::span(&*prop, 1), std::span(&at, 1)); !moved.ok()) return failed("move", moved.diagnostics());
        if (!lit("one moved", 0)) return 1;

        importers::ModelImportOptions options;
        options.file = fs::path(ECHO_SOURCE_DIR) / "tests/blender/triaxial_yup.obj";
        Result<importers::ImportedModel> model = importers::import_model(options);
        if (!model.ok()) return failed("import", model.diagnostics());
        importers::ImportedModel& m = model.value();
        ui::ImportOrigin          origin;
        origin.file = options.file;
        at.pos.x += 1.5f;
        // As in the editor: a table this level lacks comes from another level of the game.
        importers::Palette palette;
        if (const auto built = palette.build(corpus, {"mpl_arena_a"}, out_ / "palette.tsv"); !built.ok()) return failed("palette", built.diagnostics());
        persist::set_stock_table_lookup([&](std::string_view type_name) { return palette.stock_table_state(type_name); });
        ui::EditOps ops;
        ops.compound = [](std::vector<persist::AuthoredCommand> parts, std::string label) {
            return persist::author_compound(std::move(parts), std::move(label));
        };
        ops.add = [&](const model::Document& doc, ui::PaletteEntryId id, const ui::Transform& where) {
            return importers::author_palette_add(palette, doc, static_cast<std::size_t>(id), where, doc.export_name);
        };
        editor_.set_edit_ops(std::move(ops));
        Status placed = editor_.place_imported_model("new", m.parts, m.part_bounds, at, {m.textures, m.materials, m.part_submesh_materials}, origin);
        // Fission takes no imported model, only props of the game.
        for (std::size_t i = 0; i < palette.entries().size() && !placed.ok(); ++i) {
            const importers::PaletteEntry& entry = palette.entries()[i];
            if (entry.instance || entry.physics()) continue;
            Trs pose = entry.pose;
            pose.pos = at.pos;
            placed = editor_.add_from_palette(static_cast<ui::PaletteEntryId>(i), pose);
            if (placed.ok()) std::printf("no import here; placed the arena's %s\n", entry.label.c_str());
        }
        if (!placed.ok()) return failed("place", placed.diagnostics());
        new_nodeid_ = static_cast<u64>(session_.document().actors.back().nodeid);
        if (!lit("one moved, one new", 1)) return 1;
        if (const Status saved = editor_.save_project(out_ / "kept_light.ecproj"); !saved.ok()) return failed("save", saved.diagnostics());
        std::printf("the moved prop stood at %.2f %.2f %.2f, the new one is 3 m beside it in x\n", before.pos.x, before.pos.y, before.pos.z);
        return 0;
    }

private:
    static int problem(const char* what) { return std::printf("FAIL kept light: %s\n", what), 1; }

    // The fixed prop that reaches nearest to one metre from its origin.
    std::optional<ActorId> some_prop() {
        const ui::ExportSnapshot         snapshot = ui::snapshot_for_export(session_);
        const Result<bakes::BakeInputs> in = ui::editor_bake_pipeline()->gather(snapshot, bakes::BakeQuality::Final, {});
        if (!in.ok()) return failed("gather", in.diagnostics()), std::nullopt;
        std::optional<ActorId> best;
        f32                    best_reach = 0.f;
        for (const bakes::BakeInstance& instance : in.value().instances) {
            if (instance.ref_count == 0 || !model::find_actor(session_.document(), instance.actor)) continue;
            f32 reach = 0.f;
            for (const Vec3& p : in.value().meshes[in.value().refs[instance.first_ref].mesh].positions)
                reach = std::max({reach, std::fabs(p.x), std::fabs(p.y), std::fabs(p.z)});
            if (!best || std::fabs(reach - 1.f) < std::fabs(best_reach - 1.f)) best = instance.actor, best_reach = reach;
        }
        return best;
    }

    bool lit(const char* what, u32 new_objects) {
        ui::ExportSnapshot snapshot = ui::snapshot_for_export(session_);
        snapshot.stock_fingerprints = snapshot_stock_;
        const std::atomic<bool> cancel{false};
        ui::GpuLockedPipeline   pipeline(ui::editor_bake_pipeline(), "bake_time", cancel, [] { std::printf("waiting for the GPU\n"); });
        const Result<bakes::BakeParts> parts = ui::bake_parts_for(snapshot, bakes::kShippedBakeParts, pipeline);
        if (!parts.ok()) return failed(what, parts.diagnostics()) == 0;
        render::BakeProgress progress;
        const Result<ui::ShippedBake> shipped = ui::bake_for_ship(snapshot, bakes::BakeQuality::Final, true, parts.value(), cache_, progress, cancel, pipeline);
        if (!shipped.ok()) return failed(what, shipped.diagnostics()) == 0;
        const bakes::BakeState& state = shipped.value().state;
        if (!state.lighting || shipped.value().relit != new_objects) return problem("other objects than the new one were lit") == 0;

        const Result<BakeStageInput> stage = ui::bake_stage_input(snapshot, shipped.value(), pipeline);
        if (!stage.ok()) return failed(what, stage.diagnostics()) == 0;
        if (stage.value().keys.lighting != state.lighting->key) return problem("the export calls the light out of date") == 0;
        if (ui::shipped_staleness(bakes::fingerprints_of(snapshot.document), *snapshot_stock_, *state.covers, state).lighting_stale)
            return problem("the editor calls the light unfinished") == 0;
        return same_as_original(what, snapshot, pipeline, state.lighting->key);
    }

    bool same_as_original(const char* what, const ui::ExportSnapshot& snapshot, ui::BakePipeline& pipeline, const model::Sha256& key) {
        const std::shared_ptr<const bakes::LightmapBase> base = cache_.find_lightmaps(key);
        const Result<bakes::BakeInputs> in = pipeline.gather(snapshot, bakes::BakeQuality::Final, {.read_page = true});
        if (!base || !in.ok()) return problem("the light map does not read") == 0;
        const bakes::RawLighting& raw = base->raw;
        u64                 kept = 0, changed = 0;
        std::vector<double> new_light, level_light;
        for (u32 set = 0; set < raw.set_count; ++set) {
            const u32              slices = raw.set_slices[set];
            const bool             has_original = bakes::stock_page_holds(in.value().stock.page, set, slices);
            const std::vector<Rgb> ours = baked_set(raw, set, slices);
            const std::vector<Rgb> original = has_original ? original_set(in.value().stock.page, set, slices) : std::vector<Rgb>();
            for (u64 t = 0; t < ours.size(); ++t) {
                const u32 owner = raw.owners[u64{set} * ours.size() + t];
                if (owner == bakes::kNoIndex) continue;
                if (base->nodeids[owner] == new_nodeid_) {
                    new_light.push_back(luminance(ours[t]));
                } else {
                    ++kept;
                    level_light.push_back(luminance(ours[t]));
                    changed += !has_original || ours[t].r != original[t].r || ours[t].g != original[t].g || ours[t].b != original[t].b;
                }
            }
        }
        std::printf("kept light, %s: %llu texels of the level, %llu changed, middle light %.4f; the new object has %zu, middle light %.4f\n", what,
                    static_cast<unsigned long long>(kept), static_cast<unsigned long long>(changed), middle(level_light), new_light.size(), middle(new_light));
        return (kept != 0 && changed == 0 && new_light.empty() == (new_nodeid_ == 0)) || problem("the level's own light changed") == 0;
    }

    ui::EditorController                        editor_;
    ui::EditorSession&                          session_{editor_.session()};
    fs::path                                    out_;
    ui::BakeCache                               cache_;
    std::optional<bakes::LightingFingerprints> snapshot_stock_;
    u64                                         new_nodeid_{};
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) return std::printf("usage: bake_time <game files> <level> <out folder> [--check-volumes] [--against-original] [--keeps-light]\n"), 2;
    const fs::path out = argv[3];
    const std::span<char*> options(argv + 4, static_cast<std::size_t>(argc - 4));
    const auto given = [&](std::string_view name) { return std::ranges::any_of(options, [name](const char* o) { return name == o; }); };
    const bool against_original = given("--against-original");
    bakes::set_volume_reference_check(given("--check-volumes"));

    if (given("--keeps-light")) return KeptLightCheck(out).run(argv[1], argv[2]);

    ui::EditorSession session;
    (void)session.load_names(fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/symbol_pool.txt");
    (void)session.add_level_roster(fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/level_names.json");
    if (Status opened = session.open_stock_level(argv[1], argv[2]); !opened.ok()) return failed("open", opened.diagnostics());

    const ui::ExportSnapshot snapshot = ui::snapshot_for_export(session);
    const std::atomic<bool> cancel{false};
    ui::GpuLockedPipeline pipeline(ui::editor_bake_pipeline(), "bake_time", cancel, [] { std::printf("waiting for the GPU\n"); });
    bakes::StockState stock;
    stock.read_page = against_original;
    Result<bakes::BakeInputs> inputs = pipeline.gather(snapshot, bakes::BakeQuality::Final, stock);
    if (!inputs.ok()) return failed("gather", inputs.diagnostics());
    inputs.value().bake_volumes = true;
    inputs.value().keys = pipeline.keys(inputs.value());

    render::open_bake_log();
    render::BakeProgress progress;
    ProgressCheck progress_check(progress);
    const auto start = std::chrono::steady_clock::now();
    Result<bakes::LightingArtifacts> baked = pipeline.bake_lighting(inputs.value(), progress, cancel);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const bool progress_passed = progress_check.passed();
    if (!baked.ok()) return failed("bake", baked.diagnostics());
    Result<bakes::ProbeArtifacts> reflections = pipeline.bake_probes(snapshot, inputs.value(), &baked.value(), progress, cancel);
    render::close_bake_log();

    ui::BakeCache cache(out);
    if (Status stored = cache.store(baked.value()); !stored.ok()) return failed("store", stored.diagnostics());
    if (Status stored = cache.store_lightmaps(*baked.value().lightmaps); !stored.ok()) return failed("store", stored.diagnostics());
    std::printf("%s: %.1f s\n", argv[2], seconds);

    const bakes::RawLighting& raw = baked.value().lightmaps->raw;
    LightHash light;
    light.add(raw.gi), light.add(raw.ao0), light.add(raw.ao1), light.add(raw.dir_occ), light.add(raw.pun_occ);
    light.add(baked.value().irradiance_block);
    light.add(baked.value().files);
    std::printf("light %016llx\n", light.value());
    if (reflections.ok()) {
        LightHash probes;
        probes.add(reflections.value().files);
        std::printf("reflections %016llx\n", probes.value());
    } else {
        std::printf("reflections not baked: %s\n", reflections.diagnostics().empty() ? "no reason given" : reflections.diagnostics().front().message.c_str());
    }
    if (against_original) compare_with_original(inputs.value(), baked.value(), out);

    bool volumes_refused = false;
    for (const Diagnostic& warning : baked.value().report.warnings) {
        std::printf("%s: %s\n", warning.code.c_str(), warning.message.c_str());
        volumes_refused |= warning.code == "BAKE.VOLUMES.IMPLAUSIBLE";
    }
    return volumes_refused || !progress_passed ? 1 : 0;
}
