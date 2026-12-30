// make_templates: derives data/templates/<key>.tsv from the stock levels and data/kits (G4, K9).
//   make_templates --corpus <dir> [--out <dir>] [--kits <dir>] [--roster <file>] [--symbol-pool <file>]
//                  [--level-names <file>] [--starters <dir>] [--check]
// The starters (ui::starter_recipes) go to <out>/starters, each with its steps file copied from --starters
// (default: the checkout's data/templates/starters, else data/templates/starters beside this executable).
// --check writes nothing and fails when a checked-in template differs from what the corpus derives. A dev build
// defaults the paths after --corpus to the checkout; the editor passes each one when it makes templates on the
// user's PC (ui/generated_content).
#include <algorithm>
#include <cstdio>
#include <echo/foundation/primitives.hpp>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <echo/foundation/stream_sinks.hpp>
#include <unordered_map>
#include <utility>
#include <vector>

#include <windows.h>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/gameplay.hpp>
#include <ui/controller.hpp>
#include <ui/map_templates.hpp>

namespace fs = std::filesystem;
using namespace echo;

int wmain(int argc, wchar_t** argv) {
    fs::path corpus, out, kits_dir, roster, symbol_pool, level_names, starters;
    {
        wchar_t exe[MAX_PATH];
        const DWORD length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (length > 0 && length < MAX_PATH) starters = fs::path(exe).parent_path() / "data" / "templates" / "starters";
    }
#ifdef ECHO_SOURCE_DIR
    const fs::path source = ECHO_SOURCE_DIR;
    out = source / "data" / "templates";
    kits_dir = source / "data" / "kits";
    roster = source / "registry" / "level_roster.tsv";
    symbol_pool = source / "recon" / "name_recovery" / "symbol_pool.txt";
    level_names = source / "recon" / "name_recovery" / "level_names.json";
    starters = source / "data" / "templates" / "starters";
#endif
    bool check_only = false;
    bool verbose = false;
    std::size_t part = 1, parts = 1;   // --part 2/3: every third template, starting with the second
    const char* usage = "usage: make_templates --corpus <dir> [--out <dir>] [--kits <dir>] [--roster <file>] "
                        "[--symbol-pool <file>] [--level-names <file>] [--starters <dir>] [--part <n>/<of>] [--check]\n";
    for (int i = 1; i < argc; ++i) {
        const std::string arg = echo::path_utf8(argv[i]);
        if (arg == "--corpus" && i + 1 < argc) corpus = argv[++i];
        else if (arg == "--out" && i + 1 < argc) out = argv[++i];
        else if (arg == "--kits" && i + 1 < argc) kits_dir = argv[++i];
        else if (arg == "--roster" && i + 1 < argc) roster = argv[++i];
        else if (arg == "--symbol-pool" && i + 1 < argc) symbol_pool = argv[++i];
        else if (arg == "--level-names" && i + 1 < argc) level_names = argv[++i];
        else if (arg == "--starters" && i + 1 < argc) starters = argv[++i];
        else if (arg == "--part" && i + 1 < argc && swscanf_s(argv[i + 1], L"%zu/%zu", &part, &parts) == 2 && part >= 1 && part <= parts) ++i;
        else if (arg == "--check") check_only = true;
        else if (arg == "--verbose") verbose = true;
        else {
            std::fprintf(stderr, "%s", usage);
            return 2;
        }
    }
    for (const auto& [flag, value] : {std::pair{"--corpus", &corpus}, {"--out", &out}, {"--kits", &kits_dir}, {"--roster", &roster},
                                      {"--symbol-pool", &symbol_pool}, {"--level-names", &level_names}}) {
        if (value->empty()) {
            std::fprintf(stderr, "make_templates: %s is required\n%s", flag, usage);
            return 2;
        }
    }
    ui::HeadlessOptions options;
    options.corpus = corpus;
    options.roster = roster;
    options.symbol_pool = symbol_pool;
    options.level_names = level_names;

    std::vector<kits::Kit> kits;
    for (Result<kits::Kit>& k : kits::read_kits(kits_dir)) {
        if (!k.has_value()) {
            for (const Diagnostic& d : k.diagnostics()) std::printf("FAIL  data/kits  %s %s\n", d.code.c_str(), d.message.c_str());
            return 1;
        }
        kits.push_back(std::move(k.value()));
    }

    std::vector<std::pair<const ui::TemplateRecipe*, fs::path>> jobs;
    for (const ui::TemplateRecipe& recipe : ui::template_recipes()) jobs.emplace_back(&recipe, out);
    for (const ui::TemplateRecipe& recipe : ui::starter_recipes()) jobs.emplace_back(&recipe, out / ui::kStartersFolder);

    int failures = 0;
    for (std::size_t job = part - 1; job < jobs.size(); job += parts) {
        const fs::path&           folder = jobs[job].second;
        const ui::TemplateRecipe& recipe = *jobs[job].first;
        ui::EditorController c;
        options.level = recipe.source;
        ui::load_headless_sources(c.session(), options);
        const Status opened = c.open_stock_level(corpus, recipe.source);
        const Result<ui::MapTemplate> derived = opened.ok() ? ui::derive_template(c, recipe, kits) : Result<ui::MapTemplate>(
            std::vector<Diagnostic>(opened.diagnostics().begin(), opened.diagnostics().end()));
        if (!derived.has_value()) {
            for (const Diagnostic& d : derived.diagnostics()) std::printf("FAIL  %.*s  %s %s\n", static_cast<int>(recipe.key.size()), recipe.key.data(), d.code.c_str(), d.message.c_str());
            ++failures;
            continue;
        }
        const ui::MapTemplate& t = derived.value();
        const fs::path         file = folder / (t.key + ".tsv");
        std::string kit_list;
        for (const ui::TemplateKit& k : t.kits) kit_list += (kit_list.empty() ? "" : " + ") + k.key;
        std::printf("%-13s from %-18s shell %zu of %zu actors, %zu left out for the kits, kits %s, room %.1f x %.1f x %.1f m\n", t.key.c_str(),
                    t.source.c_str(), t.keep.size(), c.document().actors.size(), t.omit.size(), kit_list.c_str(), t.box.hi.x - t.box.lo.x,
                    t.box.hi.y - t.box.lo.y, t.box.hi.z - t.box.lo.z);
        if (verbose) {
            for (const model::gameplay::Spawn& s : model::gameplay::read_gameplay(c.document()).spawns) {
                for (const model::Actor& a : c.document().actors) {
                    if (a.id == s.actor) std::printf("    spawn %5u %-9s kind %d at %8.2f %8.2f %8.2f\n", s.id, std::string(model::gameplay::team_name(s.team)).c_str(), static_cast<int>(s.kind), a.transform.pos.x, a.transform.pos.y, a.transform.pos.z);
                }
            }
            std::unordered_map<u32, u64> nodeid_of;
            for (const model::Actor& a : c.document().actors) nodeid_of.emplace(static_cast<u32>(a.id), static_cast<u64>(a.nodeid));
            for (const model::Actor& a : c.document().actors) {
                if (!std::binary_search(t.keep.begin(), t.keep.end(), static_cast<u64>(a.nodeid))) continue;
                std::string types;
                for (const model::ComponentInstance& comp : a.components) {
                    const codecs::CrEmitter* e = codecs::cr_emitter_for_system(comp.system);
                    char hex[24];
                    std::snprintf(hex, sizeof hex, "%016llX", static_cast<unsigned long long>(comp.system));
                    types += (types.empty() ? "" : ",") + (e != nullptr ? std::string(e->type_name) : std::string(hex));
                }
                const unsigned long long parent = a.parent ? nodeid_of[static_cast<u32>(*a.parent)] : 0;
                std::printf("    keep\t0x%016llX\t0x%016llX\t%s\n", static_cast<unsigned long long>(a.nodeid), parent, types.c_str());
            }
        }
        const fs::path ops_source = t.ops.empty() ? fs::path() : starters / t.ops;
        if (!t.ops.empty() && !fs::is_regular_file(ops_source)) {
            std::printf("FAIL  %s: its steps file %s is missing\n", t.key.c_str(), echo::path_utf8(ops_source).c_str());
            ++failures;
            continue;
        }
        if (check_only) {
            std::ifstream in(file, std::ios::binary);
            const std::string on_disk((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            foundation::SameBytes same(on_disk);
            ui::write_template(same, t);
            if (!same.same()) {
                std::printf("FAIL  %s differs from what %s derives; run make_templates\n", echo::path_utf8(file).c_str(), t.source.c_str());
                ++failures;
            }
            continue;
        }
        fs::create_directories(folder);
        std::ofstream o(file, std::ios::binary);
        ui::write_template(o, t);
        if (!o) {
            std::printf("FAIL  cannot write %s\n", echo::path_utf8(file).c_str());
            ++failures;
        }
        if (!t.ops.empty()) {
            std::error_code ec;
            const fs::path  ops_file = folder / t.ops;
            if (!fs::equivalent(ops_source, ops_file, ec)) fs::copy_file(ops_source, ops_file, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                std::printf("FAIL  cannot copy %s to %s\n", echo::path_utf8(ops_source).c_str(), echo::path_utf8(ops_file).c_str());
                ++failures;
            }
        }
    }
    return failures == 0 ? 0 : 1;
}
