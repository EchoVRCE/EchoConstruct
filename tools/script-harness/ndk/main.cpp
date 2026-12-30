// SCR-NDK: the emitted module, built for the Quest build of the game.
//
// The Quest build loads each script as an arm64 ELF `lib<hash>.so` (dlopen + dlsym "setup_bindings")
// instead of a Windows DLL. This harness takes checked-in authored graphs through the editor's own
// path (parse_graph -> generate), builds each with the Android NDK (build_script_so) and requires
// `elf_validate` to pass. It compiles and links; it does not run a module (that needs a headset).
//
// ★ AND IT IS ABLATED, as script_emit is: four mutations of the first graph's build must each be
//   refused for their own reason. A mutation that survives is a FAILURE of this harness.
//   `--mutate <name>` builds the first graph WITH that mutation and no controls, so the run must
//   fail with the named code: the must-fail form of each control.

#include <echo/document-model/document.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/quest_script.hpp>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u8;

namespace {

int failures = 0;

void report(const std::string& label, bool ok, const std::string& detail) {
    std::printf("%-44s %-9s %s\n", label.c_str(), ok ? "PASS" : "**FAIL**", detail.c_str());
    if (!ok) ++failures;
}

std::string first_code(std::span<const echo::Diagnostic> ds) {
    return ds.empty() ? std::string("?") : ds.front().code + " " + ds.front().message.substr(0, 300);
}

bool replace_first(std::string& s, const std::string& a, const std::string& b) {
    const std::size_t i = s.find(a);
    if (i == std::string::npos) return false;
    s.replace(i, a.size(), b);
    return true;
}

std::vector<u8> slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::vector<u8>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// A control: a change to the generated source (or, for `machine`, to the built image) and the
// diagnostic code that must refuse it.
struct Control {
    const char* name;
    const char* code;
    const char* anchor;   // replaced by `with`; empty = append `with`
    const char* with;
};

const Control kControls[] = {
    {"rename", "SCR.BUILD.ELF_EXPORTS", "void setup_bindings(", "void setup_bindingz("},
    {"export", "SCR.BUILD.ELF_EXPORTS", "",
     "\nextern \"C\" __declspec(dllexport) int ndk_second_export() { return 1; }\n"},
    {"import", "SCR.BUILD.NDK_FAILED", "",
     "\nextern \"C\" void ndk_missing_import();\n"
     "extern \"C\" __declspec(noinline) void ndk_calls_missing_import() { ndk_missing_import(); }\n"},
    {"machine", "SCR.BUILD.ELF_INVALID", nullptr, nullptr},   // e_machine 183 (AArch64) -> 62 (x86-64)
};

// Builds `cpp` with control `c` applied; returns the diagnostics (empty = accepted).
std::vector<echo::Diagnostic> build_with(const es::NdkToolset& ndk, std::string cpp, const Control* c,
                                         const echo::keys::MapScopedKey& key, const fs::path& dir, std::string& note) {
    if (c && c->anchor) {
        if (c->anchor[0] == 0) {
            cpp += c->with;
        } else if (!replace_first(cpp, c->anchor, c->with)) {
            note = "the mutation ANCHOR did not match -- control is vacuous";
            return {echo::Diagnostic{}};
        }
    }
    const echo::Result<es::BuiltScriptSo> built = es::build_script_so(ndk, cpp, key, dir);
    if (!built.ok()) return {built.diagnostics().begin(), built.diagnostics().end()};
    std::vector<u8> image = slurp(built.value().so);
    note = std::to_string(image.size()) + " B " + built.value().so.filename().string();
    if (c && !c->anchor) {
        image[18] = 62;
        image[19] = 0;
        const echo::Status st = es::elf_validate(image, key.name);
        return {st.diagnostics().begin(), st.diagnostics().end()};
    }
    // The module ships inside StreamingScriptAndroid; the harness id stands in for the PC export's.
    es::ScriptModuleId id{};
    std::memcpy(id.data(), &key.hash, sizeof key.hash);
    const echo::Result<std::vector<u8>> wrapped = es::wrap_quest_script(id, image, key.name, es::QuestElfCheck::Full);
    if (!wrapped.has_value()) return {wrapped.diagnostics().begin(), wrapped.diagnostics().end()};
    const echo::Result<es::QuestScriptResource> back = es::unwrap_quest_script(wrapped.value(), key.name);
    if (!back.has_value()) return {back.diagnostics().begin(), back.diagnostics().end()};
    if (back.value().elf != image) return {echo::Diagnostic{echo::Severity::Blocking, "QUEST.EMIT.SCRIPT.ROUNDTRIP", "unwrap did not return the wrapped module", key.name, {}}};
    note += ", wrapped " + std::to_string(wrapped.value().size()) + " B";
    return {};
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 5) {
        std::printf("usage: script_ndk <catalog-dir> <exit-pins.tsv> <work-dir> [--ndk <ndk-root>] "
                    "[--mutate rename|export|import|machine] <graph file>...\n"
                    "       (no --ndk: ANDROID_NDK_ROOT, ANDROID_NDK_HOME, then <ANDROID_HOME>/ndk/<newest>)\n");
        return 2;
    }
    const fs::path work = argv[3];
    fs::path ndk_root;
    const Control* mutate = nullptr;
    std::vector<fs::path> graphs;
    for (int i = 4; i < argc; ++i) {
        if (std::strcmp(argv[i], "--ndk") == 0 && i + 1 < argc) {
            ndk_root = argv[++i];
        } else if (std::strcmp(argv[i], "--mutate") == 0 && i + 1 < argc) {
            const char* want = argv[++i];
            for (const Control& c : kControls) if (std::strcmp(c.name, want) == 0) mutate = &c;
            if (!mutate) { std::printf("unknown mutation: %s\n", want); return 2; }
        } else {
            graphs.emplace_back(argv[i]);
        }
    }
    if (graphs.empty()) { std::printf("no graph files\n"); return 2; }

    const echo::Result<es::NdkToolset> ndk = es::find_ndk_toolset(ndk_root);
    if (!ndk.ok()) { std::printf("NDK-FAIL: %s\n", first_code(ndk.diagnostics()).c_str()); return 1; }
    std::printf("toolset: Android NDK %s, aarch64-linux-android%d\n", ndk.value().version.c_str(), ndk.value().api);
    const auto cat = es::NodeCatalog::load(argv[1], argv[2]);
    if (!cat.has_value()) { std::printf("NDK-FAIL: catalogue: %s\n", first_code(cat.diagnostics()).c_str()); return 1; }

    const echo::model::Document doc{};
    std::string first_cpp;
    std::string first_name;
    for (const fs::path& file : graphs) {
        std::ifstream in(file, std::ios::binary);
        std::ostringstream text;
        text << in.rdbuf();
        const std::string name = file.stem().string();
        const echo::Result<es::AuthoredGraph> graph = es::parse_graph(text.str());
        if (!in || !graph.has_value()) {
            report(name + ": parse", false, in ? first_code(graph.diagnostics()) : "cannot read the file");
            continue;
        }
        const echo::Result<es::GeneratedModule> gen = es::generate(graph.value(), cat.value(), doc, name);
        if (!gen.has_value()) {
            report(name + ": generate", false, first_code(gen.diagnostics()));
            continue;
        }
        const auto key = echo::keys::map_scoped("script_ndk", name);
        std::string note;
        const Control* c = first_cpp.empty() ? mutate : nullptr;
        const std::vector<echo::Diagnostic> ds = build_with(ndk.value(), gen.value().cpp, c, key.value(), work / name, note);
        report(name + ": built + elf_validate", ds.empty(), ds.empty() ? note : first_code(ds));
        for (const echo::Diagnostic& d : ds) std::printf("NDK-FAIL: %s %s\n", d.code.c_str(), d.message.substr(0, 200).c_str());
        if (first_cpp.empty()) {
            first_cpp = gen.value().cpp;
            first_name = name;
        }
    }

    if (!mutate && !first_cpp.empty()) {
        std::printf("\n  ablation controls on %s -- each must be refused for its own reason\n", first_name.c_str());
        for (const Control& c : kControls) {
            const auto key = echo::keys::map_scoped("script_ndk", first_name + "_" + c.name);
            std::string note;
            const std::vector<echo::Diagnostic> ds =
                build_with(ndk.value(), first_cpp, &c, key.value(), work / ("ab_" + std::string(c.name)), note);
            bool caught = false;
            for (const echo::Diagnostic& d : ds) caught |= d.code == c.code;
            report(std::string("control: ") + c.name, caught,
                   caught ? std::string("caught: ") + c.code
                          : (ds.empty() ? "SURVIVED -- " + note : "refused for the WRONG reason: " + first_code(ds)));
        }
    }
    if (failures == 0) std::printf("\nNDK-OK\n");
    else std::printf("\n%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
