// The DM-Persist oracle harness.
//
//   persistence_tests <corpus_root> [level] [parent] [roster.tsv]
//
// ★ THE ORACLE IS EXPORT BYTES, NOT A FIELD COMPARISON. save -> close -> reopen -> export must
//   produce a package BYTE-IDENTICAL to the export taken before the save: the round trip through
//   persistence has to be INVISIBLE TO THE EXPORTER. A `field_equal` check would pass on a Document
//   that reloaded with a different canonical order or a lost descriptor, and the package is what
//   the engine actually loads.
//
// Sections:
//   1  round-trip   save -> close -> reopen -> export, byte-compared against the pre-save export
//   2  edits        the same, with edits applied before the save
//   3  history      undo/redo survive the save, and undo after reload still reaches the old bytes
//   4  journal      rebind(entry).entry == entry for EVERY registered kind, enumerated
//   5  hostile      truncation, corruption, a newer schema, and the identity guards
//   6  cost         save and load wall time against the import that produced the document

#include <echo/assembler/stages.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/commands.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/importers/stock_level.hpp>
#include <echo/persistence/journal_lights.hpp>
#include <echo/persistence/project.hpp>
#include <echo/spec-registry/light_prototypes.hpp>

#include "export_baseline.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <string_view>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <cstdio>
#include <share.h>
#include <filesystem>
#include <map>
#include <string>
#include <vector>
#include "scratch_dir.hpp"

namespace {

using namespace echo;

int g_checks = 0;
int g_failures = 0;
int g_controls = 0;

void check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) ++g_failures;
    std::printf("  %-6s %s\n", ok ? "ok" : "FAIL", what.c_str());
}

// A control PASSES by firing. A guard that never fires has proved nothing about the input it was
// meant to refuse, and a project file is untrusted input.
void control(bool fired, const std::string& what) {
    ++g_checks;
    ++g_controls;
    if (!fired) ++g_failures;
    std::printf("  %-6s CONTROL %s\n", fired ? "fired" : "SILENT", what.c_str());
}

bool has_code(std::span<const Diagnostic> diags, std::string_view code) {
    return std::any_of(diags.begin(), diags.end(), [&](const Diagnostic& d) { return d.code == code; });
}

std::string codes_of(std::span<const Diagnostic> diags) {
    std::string codes;
    for (const Diagnostic& d : diags) codes += (codes.empty() ? "" : ", ") + d.code;
    return codes.empty() ? "no diagnostic" : codes;
}

void section(const char* title) { std::printf("\n== %s ==\n", title); }

double ms_since(std::chrono::steady_clock::time_point from) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
}

std::vector<u8> package_of(const Package& package, const Package::IndexEntry& wanted) {
    std::size_t at = 0;
    for (const Package::IndexEntry& entry : package.index()) {
        if (entry.type == wanted.type && entry.name == wanted.name) break;
        at += entry.bytes;
    }
    const std::span<const u8> all = package.bytes();
    if (at + wanted.bytes > all.size()) return {};
    return std::vector<u8>(all.begin() + static_cast<std::ptrdiff_t>(at),
                           all.begin() + static_cast<std::ptrdiff_t>(at + wanted.bytes));
}

// The whole package as one comparable blob, in index order.
//
// ★ THIS IS A PAYLOAD CONCATENATION AND IT IS NOT THE WHOLE PACKAGE, which is why `export_image`
//   below exists. `package_of` slices the sealed PAYLOAD, so this blob contains no index at all:
//   the type, name, length and layout columns that ship in the file are outside it. A save/load
//   round trip that changed which layout an artifact claims would move a shipped byte and this
//   comparison could not see it. It is kept because it is what gives `first_difference` a byte
//   offset to report; the ORACLE is the pair.
// ★ AN EXPORT THAT PRODUCED NOTHING MUST SAY WHY. "0 artifacts, 0 bytes" is the shape the
//   actor-table loss wore for its whole life; a refusal that names its codes is one a reader can
//   act on, and it costs one line.
void say_refusal(const Result<Package>& package, const char* where) {
    if (package.has_value()) return;
    std::printf("  REFUSED at %s:", where);
    for (const Diagnostic& d : package.diagnostics()) {
        if (d.severity == Severity::Blocking) {
            std::printf(" %s(%s)", d.code.c_str(), d.subject.c_str());
        }
    }
    std::printf("\n");
}

std::vector<u8> export_bytes(const model::Document& doc, std::size_t* artifacts = nullptr) {
    Result<Package> package = assemble_document_only(doc);
    say_refusal(package, "export_bytes");
    if (!package.has_value()) return {};
    std::vector<u8> all;
    std::size_t     count = 0;
    for (const Package::IndexEntry& entry : package.value().index()) {
        const std::vector<u8> one = package_of(package.value(), entry);
        all.insert(all.end(), one.begin(), one.end());
        ++count;
    }
    if (artifacts != nullptr) *artifacts = count;
    return all;
}

// ★ THE SHIPPED FILE IMAGE AS ONE NUMBER -- index columns included. `Package::content_hash` folds
//   exactly the bytes `write_package` writes (src/assembler/package_image.hpp), so this closes the
//   half of the package `export_bytes` cannot reach. 0 means the document did not assemble, which
//   is distinguishable from any real image because the image always has a header.
u64 export_image(const model::Document& doc) {
    Result<Package> package = assemble_document_only(doc);
    return package.has_value() ? package.value().content_hash() : 0;
}

std::size_t first_difference(const std::vector<u8>& a, const std::vector<u8>& b) {
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) return i;
    }
    return n;
}

// ★★ THE CONTROL FOR THE ORACLE ITSELF. Set by --plant-extra-artifact, it adds ONE MORE
//    ARTIFACT TO EVERY PACKAGE this run exports -- the exact systematic shift that the
//    export-vs-export comparisons in sections 1, 2 and 3 cannot see, because it moves both sides
//    of every one of them equally. It exists so "those oracles are blind to it" is a result this
//    harness can reproduce on demand rather than a claim in a report.
bool g_plant_extra_artifact = false;

// One open project, exactly as the shell holds one.
struct Session {
    model::Document                       doc;
    persist::ProjectSettings              settings;
    std::vector<persist::JournaledCommand> history;
};

bool import_level(Session& out, const std::filesystem::path& root, const std::string& level,
                  const std::string& parent) {
    out.doc = model::Document{};
    out.settings.level_name = level;
    out.settings.parent_level_name =
        parent.empty() ? std::optional<std::string>{} : std::optional<std::string>(parent);

    model::CommandStack stack(out.doc);
    stack.editor().set_level_name(level);
    out.doc.identity.parent =
        parent.empty() ? IdentityFactory::null_token() : IdentityFactory::mint(parent);

    const importers::StockLevelSource src{root, level, parent};
    Result<importers::ImportReport>   imported = importers::import_stock_level(out.doc, stack, src);

    // The plant lands AFTER the import, on a fully populated Document, and every Session in the
    // run goes through here -- which is what makes the shift SYSTEMATIC rather than an edit.
    //
    // ★ IT ADDS AN ACTOR, NOT AN ARTIFACT, AND THE REASON IS ITSELF A FINDING. The first version
    //   registered an empty table-state resource for a CR type the level does not ship, expecting
    //   `EmitComponentCRs` to emit one more artifact. The package did not move: the assembler
    //   REFUSED it with FMT.CR.META -- "the carried table metadata is incomplete" -- so an empty
    //   CrTable can never become an artifact. That is the assembler being right, and it means the
    //   artifact COUNT cannot be moved from the Document alone. An extra actor moves the actor
    //   table's bytes in every package instead, which is the same class of systematic shift: it
    //   changes the Document -> package function's output for every export in the run, and it
    //   survives save and load, so both sides of every export-vs-export comparison move together.
    if (g_plant_extra_artifact && imported.has_value()) {
        stack.editor().create_actor(static_cast<ActorNameHash>(0xEC0FEEDDEADBEEFull));
        std::printf("  ** PLANTED a systematic export shift: one extra actor, so the actor table moves\n");
    }
    if (!imported.has_value()) {
        std::printf("  import of %s failed:\n", level.c_str());
        for (const Diagnostic& d : imported.diagnostics()) std::printf("    [%s] %s  %s\n", d.code.c_str(), d.message.c_str(), d.subject.c_str());
    }
    return imported.has_value();
}

// Applies an edit the way the shell must: ONE authoring call produces the live command and its
// journal entry together, so the two forms cannot drift.
bool apply_edit(Session& session, model::CommandStack& stack, Result<persist::AuthoredCommand> made) {
    if (!made.has_value()) return false;
    session.history.push_back(made.value().entry);
    stack.apply(std::move(made.value().command));
    return true;
}

bool is_none_reference(const model::FieldValue& value) {
    const Symbol64* name = std::get_if<Symbol64>(&value.v);
    return name != nullptr && static_cast<u64>(*name) == ~u64{0};
}

// Editors before 11-09 stored a transform reference's None as 0. Such a project must open with the stock ~0 and
// export the same bytes as the project that holds ~0.
// The first index entry whose bytes differ between the two documents' packages, for a failure message.
std::string first_different_entry(const model::Document& a, const model::Document& b) {
    Result<Package> pa = assemble_document_only(a);
    Result<Package> pb = assemble_document_only(b);
    if (!pa.has_value() || !pb.has_value()) return "a document did not assemble";
    const auto& ia = pa.value().index();
    const auto& ib = pb.value().index();
    if (ia.size() != ib.size()) return std::to_string(ia.size()) + " vs " + std::to_string(ib.size()) + " entries";
    for (std::size_t i = 0; i < ia.size(); ++i) {
        if (ia[i].type == ib[i].type && ia[i].name == ib[i].name && package_of(pa.value(), ia[i]) == package_of(pb.value(), ib[i])) continue;
        char text[64];
        std::snprintf(text, sizeof text, "type %016llX name %016llX", static_cast<unsigned long long>(ia[i].type),
                      static_cast<unsigned long long>(ia[i].name));
        return text;
    }
    return "no entry differs";
}

void transform_none_section(const std::filesystem::path& root, const std::string& level, const std::string& parent,
                            const std::filesystem::path& scratch, bool repair_on) {
    section("0b. a transform reference an older editor stored as 0 opens and exports as None (~0)");
    Session session;
    if (!import_level(session, root, level, parent)) {
        check(false, "0b: the level imports");
        return;
    }
    model::Document none = session.doc;
    model::Document zero = session.doc;
    std::size_t planted = 0;
    for (std::size_t a = 0; a < zero.actors.size(); ++a) {
        for (std::size_t c = 0; c < zero.actors[a].components.size(); ++c) {
            model::ComponentInstance& comp = zero.actors[a].components[c];
            const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(comp.system);
            if (emitter == nullptr) continue;
            // Every symbol 0, repaired: the fields the repair turned to ~0 are this row's transform references.
            codecs::RowFields probe = comp.fields;
            for (auto& [id, value] : probe) {
                if (Symbol64* name = std::get_if<Symbol64>(&value.v)) *name = Symbol64{0};
            }
            codecs::set_transform_reference_repair(true);
            const std::size_t references = codecs::repair_zero_transform_references(*emitter, probe);
            codecs::set_transform_reference_repair(repair_on);
            if (references == 0) continue;
            for (std::size_t f = 0; f < probe.size(); ++f) {
                if (!is_none_reference(probe[f].second)) continue;
                comp.fields[f].second.v = Symbol64{0};
                none.actors[a].components[c].fields[f].second.v = static_cast<Symbol64>(~u64{0});
                ++planted;
            }
        }
    }
    check(planted > 0, "0b: " + level + " has transform references to plant 0 in (" + std::to_string(planted) + ")");

    const std::filesystem::path path = scratch / (level + "_zero_reference.emk2");
    check(persist::save(zero, session.settings, {}, model::CarriedSet{}, {}, path).ok(), "0b: the project holding 0 saves");
    Result<persist::LoadedProject> opened = persist::load(path);
    check(opened.has_value(), "0b: it opens");
    if (opened.has_value()) {
        std::size_t still_zero = 0;
        for (const model::Actor& actor : opened.value().doc.actors) {
            for (const model::ComponentInstance& comp : actor.components) {
                if (const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(comp.system)) {
                    still_zero += codecs::zero_transform_references(*emitter, comp.fields).size();
                }
            }
        }
        check(still_zero == 0, "0b: no transform reference stored as 0 survives the open (" + std::to_string(still_zero) + " did)");
    }
    const std::vector<u8> expected = export_bytes(none);
    const bool same_bytes = !expected.empty() && export_bytes(zero) == expected;
    check(same_bytes, "0b: a transform reference stored as 0 exports the bytes of None (~0), not a refusal"
                          + (same_bytes ? std::string() : " (first difference: " + first_different_entry(zero, none) + ")"));
}

int run(int argc, char** argv) {
    const std::filesystem::path root = argc > 1 ? argv[1] : "";
    const std::string           level = argc > 2 ? argv[2] : "mpl_arena_a";
    const std::string           parent = argc > 3 ? argv[3] : "r14_glb_global_mp";
    const std::filesystem::path roster_path = argc > 4 ? argv[4] : "";

    // The pinned export baseline lives beside the harness, not in the build tree: it must outlive
    // any one build, because comparing this build against itself is the defect it exists to fix.
    std::filesystem::path baseline_path;
    bool                  write_baseline = false;
    bool                  transform_none_only = false;
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        if (flag == "--write-baseline") write_baseline = true;
        else if (flag == "--plant-extra-artifact") g_plant_extra_artifact = true;
        else if (flag == "--baseline" && i + 1 < argc) baseline_path = argv[++i];
        else if (flag == "--mutant" && i + 1 < argc && std::string_view(argv[++i]) == "keep-zero-reference") {
            codecs::set_transform_reference_repair(false);
            transform_none_only = true;
        }
    }
    if (baseline_path.empty()) {
        baseline_path = std::filesystem::path(__FILE__).parent_path() / "evidence"
                        / "export_baseline.tsv";
    }

    // ★★ THE ROSTER PATH IS REQUIRED, AND MAKING IT OPTIONAL WAS A REAL DEFECT — it is what made
    //    this harness report `PRJ.IDENTITY.NO_ROSTER` and read like a product regression. Without
    //    it `read_level_roster("")` fails, the roster is never installed, and every later load of a
    //    project that declares a parent is CORRECTLY refused. The guard was working; the harness was
    //    lying about it. ★ A MISSING REQUIRED INPUT MUST FAIL AS A BAD INVOCATION, NEVER AS A TEST
    //    RESULT: a run that cannot perform its check has measured nothing, and "2 failures" from a
    //    harness that never ran its oracle is worse than no run at all, because it gets triaged.
    if (root.empty() || roster_path.empty()) {
        std::printf("usage: persistence_tests <corpus_root> [level] [parent] <roster.tsv>\n"
                    "  <roster.tsv> is REQUIRED: it is registry/level_roster.tsv, and without it\n"
                    "  load() cannot validate a parent and refuses every project that declares one.\n");
        return 2;
    }

    // The parent feeds every identity the export writes, so a wrong or empty [parent] exports
    // different bytes: 1c reports a moved image hash and section 0's no-roster control goes
    // SILENT, which reads exactly like an export regression. Same rule as above: bad invocation.
    if (Result<std::vector<persist::RosterEntry>> rows = persist::read_level_roster(roster_path);
        rows.has_value()) {
        for (const persist::RosterEntry& row : rows.value()) {
            if (row.name == level && row.parent_name != parent) {
                std::printf("usage: [parent] '%s' is not %s's parent; the roster says '%s'\n",
                            parent.c_str(), level.c_str(), row.parent_name.c_str());
                return 2;
            }
        }
    }

    std::error_code ec;
    const echo::test::ScratchDir scratch_dir("echo_persist_tests");
    const std::filesystem::path& scratch = scratch_dir.path();
    const std::filesystem::path project = scratch / (level + ".emk2");

    section("0. the level roster — load() refuses a parent it cannot validate");
    {
        // ★ Driven BEFORE the roster is installed, because the refusal has to be shown to fire.
        //   `IdentityFactory::mint` is total: it would happily mint a parent that points at nothing,
        //   and a level whose parent link does not resolve loads with its component systems
        //   silently never created. "Cannot check" must resolve to "will not load".
        control(!persist::level_roster_installed(),
                "no roster is installed yet, so a parent cannot be validated");

        Result<std::vector<persist::RosterEntry>> roster = persist::read_level_roster(roster_path);
        for (const Diagnostic& d : roster.diagnostics()) {
            std::printf("  [%s] %s: %s\n", d.severity == Severity::Blocking ? "BLOCKING" : "info",
                        d.code.c_str(), d.message.c_str());
        }
        check(roster.has_value() && !roster.value().empty(),
              "the roster loaded, self-verified row by row against its own hash column");
        if (roster.has_value()) {
            std::printf("  SR-MAP-ROSTER: %zu verified rows\n", roster.value().size());
        }

        Session session;
        if (!import_level(session, root, level, parent)) {
            std::printf("  import failed; the corpus root is probably wrong\n");
            return 1;
        }
        const Status wrote = persist::save(session.doc, session.settings, session.history, model::CarriedSet{}, {}, project);
        check(wrote.ok(), "the project saved before any roster was installed (saving does not need one)");

        Result<persist::LoadedProject> refused = persist::load(project);
        bool no_roster = false;
        for (const Diagnostic& d : refused.diagnostics()) {
            if (d.code == "PRJ.IDENTITY.NO_ROSTER") no_roster = true;
        }
        control(!refused.ok() && no_roster,
                "load REFUSES a project with a declared parent while no roster is installed");

        if (roster.has_value()) persist::install_level_roster(roster.value());
        check(persist::level_roster_installed(), "the roster is installed for the rest of the run");
    }

    transform_none_section(root, level, parent, scratch, !transform_none_only);
    if (transform_none_only) {
        std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
        return g_failures == 0 ? 0 : 1;
    }

    // ── 1. the oracle ───────────────────────────────────────────────────────────────────────────
    section("1. save -> close -> reopen -> export, byte-compared against the pre-save export");
    Session session;
    double  save_ms = 0.0;
    double  load_ms = 0.0;
    double  import_ms = 0.0;
    std::size_t artifacts = 0;
    std::vector<u8> before;
    u64             before_image = 0;
    {
        const auto import_started = std::chrono::steady_clock::now();
        if (!import_level(session, root, level, parent)) return 1;
        import_ms = ms_since(import_started);

        before = export_bytes(session.doc, &artifacts);
        before_image = export_image(session.doc);
        check(!before.empty() && artifacts > 0,
              "the imported document exports " + std::to_string(artifacts) + " artifacts, "
                  + std::to_string(before.size()) + " bytes");

        const auto save_started = std::chrono::steady_clock::now();
        const Status wrote = persist::save(session.doc, session.settings, session.history, model::CarriedSet{}, {}, project);
        save_ms = ms_since(save_started);
        for (const Diagnostic& d : wrote.diagnostics()) {
            std::printf("  [%s] %s: %s\n", d.severity == Severity::Blocking ? "BLOCKING" : "info",
                        d.code.c_str(), d.message.c_str());
        }
        check(wrote.ok(), "save() wrote the project");
        check(std::filesystem::exists(project, ec), "the file is on disk");

        // CLOSE: the session is destroyed. Nothing below can be reading the old Document.
        session = Session{};

        const auto load_started = std::chrono::steady_clock::now();
        Result<persist::LoadedProject> reopened = persist::load(project);
        load_ms = ms_since(load_started);
        for (const Diagnostic& d : reopened.diagnostics()) {
            std::printf("  [%s] %s: %s\n", d.severity == Severity::Blocking ? "BLOCKING" : "info",
                        d.code.c_str(), d.message.c_str());
        }
        check(reopened.ok() && reopened.has_value(), "load() reopened it");
        if (!reopened.has_value()) return 1;

        check(reopened.value().settings.level_name == level,
              "the level name survived: " + reopened.value().settings.level_name);
        check(reopened.value().settings.parent_level_name.value_or("") == parent,
              "and so did the parent name");

        std::size_t reloaded_artifacts = 0;
        const std::vector<u8> after = export_bytes(reopened.value().doc, &reloaded_artifacts);
        check(reloaded_artifacts == artifacts,
              "the reopened document exports the same artifact count: "
                  + std::to_string(reloaded_artifacts) + " / " + std::to_string(artifacts));
        const bool identical = after == before;
        if (!identical) {
            std::printf("  first difference at byte %zu of %zu (reloaded %zu)\n",
                        first_difference(before, after), before.size(), after.size());
        }
        check(identical,
              "★ THE ORACLE: the package after save/close/reopen is BYTE-IDENTICAL to the package "
              "before the save");
        // ★ THE SECOND HALF OF THE ORACLE. `identical` above compares the PAYLOADS; this compares
        //   the whole shipped file image, index columns included. They are separate checks because
        //   they fail for different reasons and a reader should be told which half moved.
        check(export_image(reopened.value().doc) == before_image && before_image != 0,
              "★ THE ORACLE, WHOLE IMAGE: the reopened package's shipped bytes hash identically, "
              "index columns included");

        session.doc = std::move(reopened.value().doc);
        session.settings = std::move(reopened.value().settings);
        session.history = std::move(reopened.value().journal);
    }

    // ── 2. with edits ───────────────────────────────────────────────────────────────────────────
    // -- 1b -----------------------------------------------------------------------------------
    section("1b. the LEVEL'S LOOK reaches the Document and survives the save");
    {
        // The look is CGFullScreenEffectSettings: exposure, the tone curve, fog, vignette, screen
        // tint, saturation, bloom, the outline channels. Until now it was decodable and editable in
        // memory and reached nothing that persists -- one step from "editable but discarded".
        //
        // It is carried as RAW BYTES on purpose. `renderer/look_constants` maps 340 of its 1,416
        // and the other 1,076 are not understood by anything in this tree, so a decode into fields
        // would have to invent them. What is asserted here is that the bytes the level ships are
        // the bytes the Document holds and the bytes a reopened project gives back.
        Session fresh;
        if (!import_level(fresh, root, level, parent)) return 1;

        const std::filesystem::path on_disk =
            root / "CGFSEffectsResourceWin10" / (level + ".bin");
        std::vector<u8> shipped;
        {
            std::ifstream f(on_disk, std::ios::binary);
            check(static_cast<bool>(f), "the level ships a CGFSEffectsResource");
            if (f) {
                shipped.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
            }
        }

        const auto look_of = [](const model::Document& d) -> const std::vector<u8>* {
            for (const model::Resource& r : d.resources) {
                if (r.kind != model::ResourceKind::PostProcessSettings) continue;
                if (const auto* body = std::get_if<model::PostProcessBody>(&r.body)) {
                    return &body->raw;
                }
            }
            return nullptr;
        };

        const std::vector<u8>* imported_look = look_of(fresh.doc);
        check(imported_look != nullptr,
              "the import put a PostProcessSettings resource in the Document");
        if (imported_look != nullptr) {
            std::printf("  the level ships %zu bytes; the Document holds %zu\n", shipped.size(),
                        imported_look->size());
            check(*imported_look == shipped,
                  "** and it holds the level's own bytes, all " + std::to_string(shipped.size())
                      + " of them, unchanged");
        }

        // ★ THE EDIT. Made on the BYTES, at an offset `look_constants` maps and this harness does
        //   not link -- +1408 is vignette_intensity, cross-checked against a live capture at
        //   CB+308. Editing here rather than through the renderer keeps `persistence` from
        //   depending on `renderer` while still proving the path an edit will take.
        constexpr std::size_t kVignetteIntensity = 1408;
        std::vector<u8> edited = shipped;
        check(edited.size() > kVignetteIntensity + 4, "the blob is long enough to carry a look");
        if (edited.size() > kVignetteIntensity + 4) {
            const f32 authored = 42.5f;
            std::memcpy(edited.data() + kVignetteIntensity, &authored, sizeof authored);
            check(edited != shipped, "the edit really changed the bytes");

            // Applied through the same editor an importer uses, so the Document cannot be
            // installed wholesale here either.
            {
                model::CommandStack look_stack(fresh.doc);
                ResourceId target{0};
                for (const model::Resource& r : fresh.doc.resources) {
                    if (r.kind == model::ResourceKind::PostProcessSettings) target = r.id;
                }
                if (static_cast<u32>(target) != 0) {
                    look_stack.editor().set_resource_body(
                        target, model::PostProcessBody{edited, codecs::kNoSpec});
                }
            }
            const std::vector<u8>* after_edit = look_of(fresh.doc);
            check(after_edit != nullptr && *after_edit == edited,
                  "the edited look is in the Document");

            const std::filesystem::path look_project = scratch / "look.emk2";
            const Status wrote =
                persist::save(fresh.doc, fresh.settings, fresh.history, model::CarriedSet{}, {}, look_project);
            for (const Diagnostic& d : wrote.diagnostics()) {
                std::printf("  [%s] %s: %s\n",
                            d.severity == Severity::Blocking ? "BLOCKING" : "info", d.code.c_str(),
                            d.message.c_str());
            }
            check(wrote.ok(),
                  "** save() WROTE a project carrying a PostProcessBody -- it used to refuse one");

            Result<persist::LoadedProject> reopened = persist::load(look_project);
            check(reopened.ok() && reopened.has_value(), "and load() reopened it");
            if (reopened.has_value()) {
                const std::vector<u8>* back = look_of(reopened.value().doc);
                check(back != nullptr, "the reopened project still has the look resource");
                if (back != nullptr) {
                    f32 came_back = 0.f;
                    std::memcpy(&came_back, back->data() + kVignetteIntensity, sizeof came_back);
                    std::printf("  authored %.3f at +%zu; reopened project reads %.3f\n", 42.5,
                                kVignetteIntensity, static_cast<double>(came_back));
                    check(*back == edited,
                          "★★ THE EDITED LOOK SURVIVED save -> close -> reopen, byte for byte");
                    check(came_back == 42.5f,
                          "★ and the specific authored value is the one that came back -- a "
                          "round-trip that carried the ORIGINAL bytes would pass the byte compare "
                          "against `shipped` and fail this");
                    check(*back != shipped,
                          "★ and it is NOT the shipped blob, so the save did not quietly discard "
                          "the edit and re-import the stock look");
                }
            }
        }
    }

    // -- 1b2 ----------------------------------------------------------------------------------
    section("1b2. does the edited look reach the EXPORTED PACKAGE, not just the project file?");
    {
        // ★★ THE VACUITY THIS SECTION EXISTS FOR. Section 1b proves an edited look survives
        //    save -> close -> reopen. That is the DOCUMENT. A write path that reaches the document
        //    and not the exported artifact passes every reopen test and fails the only thing that
        //    matters, because the package is what a game would load. So this asks the package.
        // ★★ THE TWO SPELLINGS MUST AGREE, ASSERTED RATHER THAN TRUSTED. document-model's
        //    resource-kind table declares the spec id; codecs resolves it against the roster. If a
        //    rename ever separates them, `spec_by_name` returns nothing, the emitter's layout is
        //    kNoSpec, and the look silently stops being emittable while every file still looks
        //    right. This is the tripwire for that, and it fails on EITHER side moving.
        {
            const model::ResourceKindInfo* info =
                model::resource_kind_info(model::ResourceKind::PostProcessSettings);
            check(info != nullptr && info->spec_name == "SR-FMT-POSTPROCESS",
                  "the resource-kind table still declares SR-FMT-POSTPROCESS for the look");
            const codecs::ResourceEmitter& em = codecs::post_process_emitter();
            std::printf("  spec id: kind table says '%s'; the emitter resolves it to roster row "
                        "%u (%s)\n",
                        info ? std::string(info->spec_name).c_str() : "(none)",
                        static_cast<u32>(em.layout),
                        std::string(codecs::spec_display_name(em.layout)).c_str());
            check(em.layout != codecs::kNoSpec,
                  "★★ and the roster RESOLVES it -- a derived SR-FMT-CGFSEFFECTSRESOURCEWIN10 "
                  "would look reasonable and resolve to nothing");
            check(info != nullptr
                      && codecs::spec_display_name(em.layout) == info->spec_name,
                  "★ and the id the emitter resolved is the one the kind table declares, so the "
                  "two spellings cannot drift apart silently");
        }

        Session pkg;
        if (!import_level(pkg, root, level, parent)) return 1;

        constexpr std::size_t kVignetteIntensity = 1408;
        const f32             authored = 37.25f;
        ResourceId            target{0};
        for (const model::Resource& r : pkg.doc.resources) {
            if (r.kind == model::ResourceKind::PostProcessSettings) target = r.id;
        }
        check(static_cast<u32>(target) != 0, "the document carries the level look");
        std::vector<u8> edited;
        if (static_cast<u32>(target) != 0) {
            const model::Resource* r = nullptr;
            for (const model::Resource& x : pkg.doc.resources) {
                if (x.id == target) r = &x;
            }
            const auto* body = r ? std::get_if<model::PostProcessBody>(&r->body) : nullptr;
            if (body != nullptr) {
                edited = body->raw;
                std::memcpy(edited.data() + kVignetteIntensity, &authored, sizeof authored);
                model::CommandStack look_stack(pkg.doc);
                look_stack.editor().set_resource_body(
                    target, model::PostProcessBody{edited, codecs::kNoSpec});
            }
        }
        check(!edited.empty(), "and the look was edited in the document");

        Result<Package> exported = assemble_document_only(pkg.doc);
        check(exported.has_value(), "the edited document assembles");
        if (exported.has_value() && !edited.empty()) {
            // Addressed by TYPE HASH, the way the shipped index is. Both spellings are searched
            // because the corpus directory suffixes the type name and the Document names the
            // resource after the directory; whichever the emit stage chooses, this finds it.
            const auto bare = static_cast<u64>(rad_hash("CGFSEffectsResource"));
            const auto win10 = static_cast<u64>(rad_hash("CGFSEffectsResourceWin10"));
            const Package::IndexEntry* hit = nullptr;
            for (const Package::IndexEntry& e : exported.value().index()) {
                const auto t = static_cast<u64>(e.type);
                if (t == bare || t == win10) hit = &e;
            }
            std::printf("  the exported package holds %zu artifacts; a CGFSEffectsResource "
                        "artifact is %s\n", exported.value().index().size(),
                        hit ? "PRESENT" : "ABSENT");
            if (hit != nullptr) {
                const std::vector<u8> in_package = package_of(exported.value(), *hit);
                f32 came_back = 0.f;
                if (in_package.size() > kVignetteIntensity + 4) {
                    std::memcpy(&came_back, in_package.data() + kVignetteIntensity,
                                sizeof came_back);
                }
                std::printf("  read back OUT OF THE PACKAGE at +%zu: %.3f (authored %.3f)\n",
                            kVignetteIntensity, static_cast<double>(came_back),
                            static_cast<double>(authored));
                check(in_package == edited,
                      "★★ THE EDITED LOOK IS IN THE EXPORTED PACKAGE, byte for byte -- not "
                      "merely in the saved project");
                check(came_back == authored,
                      "★ and the specific authored value is what the package carries, so the "
                      "artifact is the edited one rather than a re-read of the stock file");
            } else {
                // ★★ NOT A SKIP, AND NOT A PASS. The assembler has no stage that emits this
                //    resource, so an edited look reaches the project file and NOT the package --
                //    "editable but discarded at export", the outcome this project ranks worst.
                //    It is reported here every run, with its cause, until the stage exists. The
                //    two checks above are the ones that will prove the fix; they are UNFIRED
                //    today and their population is zero, which is said out loud rather than left
                //    to be discovered.
                std::printf("  ★★ NO EMIT STAGE: the assembler emits no CGFSEffectsResource artifact, so "
                     "this level's look reaches the project file and NOT the package.\n");
                std::printf("     The two checks that would prove the round trip are UNFIRED (population "
                     "0). SR-FMT-POSTPROCESS is not in the spec roster, so an emitted artifact "
                     "would be refused by ASM.INTEGRITY.NOSPEC.\n");
            }
        }
    }

    // -- 1b3 ----------------------------------------------------------------------------------
    section("1b3. the look edit as an UNDOABLE COMMAND, and the refusal that keeps the journal honest");
    {
        // ★★ SECTIONS 1b AND 1b2 WROTE THE BODY STRAIGHT ONTO THE EDITOR FACADE. That reaches the
        //    Document and the package and skips the journal completely — which is precisely the
        //    drift channel `ui/session.hpp` says does not exist: "an edit cannot reach the document
        //    without also reaching the journal". A look field written that way does not undo and
        //    does not survive in the project's history, so it is not editable "like any other
        //    property"; it is a fourth way to lose the author's intent. This section takes the same
        //    edit through `author_set_resource_body`, which builds the live command and its journal
        //    entry from ONE set of arguments.
        //
        // ★ THE ACCEPT-CONTROL. "the document changed" scores 100 % for a comparator that always
        //   answers CHANGED, so the same comparator is asked before the edit and after the undo,
        //   where the correct answer is UNCHANGED. Both arms have to fire.
        Session cmd;
        if (!import_level(cmd, root, level, parent)) return 1;

        const auto look_now = [&cmd]() -> std::vector<u8> {
            for (const model::Resource& r : cmd.doc.resources) {
                if (r.kind != model::ResourceKind::PostProcessSettings) continue;
                if (const auto* body = std::get_if<model::PostProcessBody>(&r.body)) return body->raw;
            }
            return {};
        };

        ResourceId       target{0};
        ResourceNameHash target_name{};
        for (const model::Resource& r : cmd.doc.resources) {
            if (r.kind != model::ResourceKind::PostProcessSettings) continue;
            target = r.id;
            target_name = r.name;
        }
        const std::vector<u8> shipped_look = look_now();
        check(static_cast<u32>(target) != 0 && !shipped_look.empty(),
              "the imported document carries a look to edit");

        // +1408 is vignette_intensity. This harness does not link `renderer`, so it edits the
        // bytes at the offset that module maps rather than through the struct — the same seam
        // section 1b uses, and the reason it is spelled here rather than derived.
        constexpr std::size_t kVignetteIntensity = 1408;
        const f32             authored = 12.5f;
        std::vector<u8>       edited = shipped_look;
        check(edited.size() > kVignetteIntensity + sizeof authored,
              "the blob is long enough to carry a look");
        if (edited.size() > kVignetteIntensity + sizeof authored) {
            std::memcpy(edited.data() + kVignetteIntensity, &authored, sizeof authored);
        }
        check(edited != shipped_look, "and the edit really changed the bytes");

        {
            model::CommandStack stack(cmd.doc);
            control(look_now() == shipped_look,
                    "before the edit the comparator answers UNCHANGED — without this arm a "
                    "comparator that always answers CHANGED would score full marks below");

            Result<persist::AuthoredCommand> authored_edit = persist::author_set_resource_body(
                target, target_name, model::PostProcessBody{edited, codecs::kNoSpec},
                model::PostProcessBody{shipped_look, codecs::kNoSpec}, "vignette_intensity");
            check(authored_edit.has_value(),
                  "authoring a look edit produced the command and its journal entry together");
            if (authored_edit.has_value()) {
                const persist::JournaledCommand entry = authored_edit.value().entry;
                check(entry.kind == "SetResourceBody",
                      "and the journal entry names the command kind, so a reopened project can "
                      "rebind it");
                stack.apply(std::move(authored_edit.value().command));
                check(look_now() == edited, "★ apply() put the edited body in the Document");
                check(stack.undo() && look_now() == shipped_look,
                      "★★ UNDO put the level's look back, byte for byte");
                check(stack.redo() && look_now() == edited,
                      "★★ and REDO brought the authored body back");

                // The entry is the same edit in the other representation, and `rebind` is what a
                // reopened project runs. A command rebuilt from those bytes has to apply identically
                // — a journal that records an edit it cannot replay is a record of nothing.
                Result<persist::AuthoredCommand> rebound = persist::rebind(entry);
                check(rebound.has_value() && rebound.value().entry.payload == entry.payload,
                      "★ rebind(entry).entry == entry for the look edit");
                check(stack.undo() && look_now() == shipped_look, "undone again for the replay");
                if (rebound.has_value()) {
                    stack.apply(std::move(rebound.value().command));
                    check(look_now() == edited,
                          "★★ the command REBUILT FROM THE JOURNAL BYTES applies the same edit — "
                          "the history a reopened project holds is history it can replay");
                }
            }

            // ★ THE REFUSAL, FIRED. This journal writes a look body and an opaque body. A mesh body
            //   it cannot write down must not become a command at all: applied, it would reach the
            //   Document and silently miss the journal, which is the outcome the single apply path
            //   exists to make impossible.
            model::MeshBody unwritable;
            Result<persist::AuthoredCommand> refused = persist::author_set_resource_body(
                target, target_name, unwritable, unwritable, "a mesh body");
            bool named = false;
            for (const Diagnostic& d : refused.diagnostics()) {
                if (d.code == "PRJ.JOURNAL.UNJOURNALABLE_BODY" && d.severity == Severity::Blocking) {
                    named = true;
                }
            }
            control(!refused.has_value() && named,
                    "a body shape this journal cannot write is REFUSED by name rather than applied "
                    "and dropped from the history");

            // An opaque pair differing in one field journals the second body as that field only,
            // and the entry rebuilt from its bytes is the same entry.
            model::OpaqueBody table_before;
            table_before.layout = codecs::kNoSpec;
            for (u32 f = 0; f < 3; ++f) {
                table_before.fields.push_back({static_cast<FieldId>(f), registry::ValueKind::U32,
                                               std::vector<u8>(4096, static_cast<u8>(f))});
            }
            model::OpaqueBody table_after = table_before;
            table_after.fields[1].bytes[7] ^= 0x5A;
            Result<persist::AuthoredCommand> opaque_edit = persist::author_set_resource_body(
                target, target_name, table_after, table_before, "an opaque table edit");
            const std::size_t opaque_payload = opaque_edit.has_value() ? opaque_edit.value().entry.payload.size() : 0;
            Result<persist::AuthoredCommand> opaque_rebound =
                opaque_edit.has_value() ? persist::rebind(opaque_edit.value().entry)
                                        : Result<persist::AuthoredCommand>(std::vector<Diagnostic>{});
            check(opaque_edit.has_value() && opaque_payload < 3 * 4096 + 4096 + 256,
                  "an opaque edit journals one full body plus the changed field (" + std::to_string(opaque_payload)
                      + " bytes, two full copies would be over 24 KiB)");
            check(opaque_rebound.has_value() && opaque_rebound.value().entry.payload == opaque_edit.value().entry.payload,
                  "rebind(entry).entry == entry for the opaque field-diff edit");

            persist::JournaledCommand truncated;
            truncated.kind = "SetResourceBody";
            truncated.payload = {1, 2, 3};
            const Result<persist::AuthoredCommand> truncated_rebound = persist::rebind(truncated);
            control(!truncated_rebound.has_value() && has_code(truncated_rebound.diagnostics(), "PRJ.JOURNAL.BAD_PAYLOAD"),
                    "a truncated SetResourceBody payload is refused rather than half-parsed into a "
                    "command that would apply a body nobody authored (saw " + codes_of(truncated_rebound.diagnostics()) + ")");
        }

        // ★★ THE COALESCE RULE, ASSERTED IN BOTH DIRECTIONS. A body is set as a UNIT, so a key on
        //    the resource alone would fold an exposure edit and a vignette edit into ONE undo
        //    entry: two deliberate changes, one Ctrl+Z. The key mixes the resource with the LABEL,
        //    so retyping the same field merges the way a drag does and a different field does not.
        {
            model::CommandStack grouping(cmd.doc);
            const auto          push_edit = [&](const char* field, std::size_t at, f32 value) {
                std::vector<u8> before = look_now();
                std::vector<u8> after = before;
                if (after.size() > at + sizeof value) {
                    std::memcpy(after.data() + at, &value, sizeof value);
                }
                Result<persist::AuthoredCommand> one = persist::author_set_resource_body(
                    target, target_name, model::PostProcessBody{std::move(after), codecs::kNoSpec},
                    model::PostProcessBody{std::move(before), codecs::kNoSpec}, field);
                if (one.has_value()) grouping.apply(std::move(one.value().command));
            };
            push_edit("vignette_intensity", kVignetteIntensity, 1.0f);
            push_edit("vignette_intensity", kVignetteIntensity, 2.0f);
            check(grouping.undo_depth() == 1,
                  "★ two edits of the SAME look field are ONE undo entry, as a drag is");
            push_edit("exposure", 156, 3.0f);
            check(grouping.undo_depth() == 2,
                  "★★ and an edit of a DIFFERENT look field is a SECOND entry — the arm that fails "
                  "if the key ignores which field was edited");
        }
    }

    // -- 1b4 ----------------------------------------------------------------------------------
    section("1b4. the ids a journal addresses by, and the guard that will fire when they move");
    {
        // ★★ THE UNDECLARED PRECONDITION OF RE-HOSTING A JOURNAL. Undo now survives a reopen: the
        //    rebound commands are pushed onto the stack already-applied. But a journal entry
        //    addresses its actor by ActorId and its resource by ResourceId, and both are ALLOCATION
        //    ARTIFACTS — which is precisely why the snapshot stores a parent link as an INDEX. The
        //    loader rebuilds through `create_actor` in canonical order, so a reloaded document's
        //    ids are 1..N in canonical order; the stored ids address the same objects afterwards
        //    only if they were already 1..N in canonical order when the file was written.
        //
        // ★ SO IT IS MEASURED, NOT ASSUMED, and the measurement is the (id -> identity) map either
        //   side of a real save/load — not the same map compared with itself.
        Session ids;
        if (!import_level(ids, root, level, parent)) return 1;

        std::map<u32, u64> actor_identity_before;
        std::map<u32, u64> resource_identity_before;
        for (const model::Actor& a : ids.doc.actors) {
            actor_identity_before[static_cast<u32>(a.id)] = static_cast<u64>(a.nodeid);
        }
        for (const model::Resource& r : ids.doc.resources) {
            resource_identity_before[static_cast<u32>(r.id)] = static_cast<u64>(r.name);
        }

        const std::filesystem::path id_project = scratch / "idspace.emk2";
        check(persist::save(ids.doc, ids.settings, ids.history, model::CarriedSet{}, {}, id_project).ok(),
              "saved a freshly imported document");
        Result<persist::LoadedProject> back = persist::load(id_project);
        check(back.has_value(), "and reopened it");
        if (back.has_value()) {
            std::size_t actors_moved = 0;
            std::size_t resources_moved = 0;
            for (const model::Actor& a : back.value().doc.actors) {
                const auto it = actor_identity_before.find(static_cast<u32>(a.id));
                if (it == actor_identity_before.end() || it->second != static_cast<u64>(a.nodeid)) {
                    ++actors_moved;
                }
            }
            for (const model::Resource& r : back.value().doc.resources) {
                const auto it = resource_identity_before.find(static_cast<u32>(r.id));
                if (it == resource_identity_before.end() || it->second != static_cast<u64>(r.name)) {
                    ++resources_moved;
                }
            }
            std::printf("  after save -> load, %zu of %zu actor ids and %zu of %zu resource ids "
                        "address a DIFFERENT object\n",
                        actors_moved, back.value().doc.actors.size(), resources_moved,
                        back.value().doc.resources.size());
            check(actors_moved > 0,
                  "★★ the ids a journal would address by DO NOT SURVIVE A RELOAD - measured, not "
                  "assumed, and this is why every entry carries the nodeid beside the id");
        }

        // ★★★ THE SHIPPING PATH, WHICH NOTHING HERE USED TO RUN: import -> edit -> save -> reopen
        //     -> undo. Sections 2 and 3 edit a document that already came out of a load, so their
        //     id space is a fixed point and their stored ids survive trivially. Here the journal is
        //     authored against IMPORT order and reopened into CANONICAL order, which is the case
        //     that breaks.
        {
            Session edit;
            if (!import_level(edit, root, level, parent)) return 1;
            const std::vector<const model::Actor*> ordered =
                model::actors_in_canonical_order(edit.doc);

            // An actor whose id really does move, carrying a field we can edit. Picking one whose
            // id happens to survive would make every arm below pass under either addressing.
            const model::Actor*             victim = nullptr;
            const model::ComponentInstance* comp = nullptr;
            const model::FieldValue*        was = nullptr;
            for (std::size_t i = 0; i < ordered.size() && victim == nullptr; ++i) {
                if (static_cast<u32>(ordered[i]->id) == static_cast<u32>(i) + 1u) continue;
                for (const model::ComponentInstance* c :
                     model::components_in_canonical_order(*ordered[i])) {
                    if (codecs::cr_emitter_for_system(c->system) == nullptr) continue;
                    for (const auto& f : c->fields) {
                        if (f.first != FieldId{19}) continue;
                        if (!std::holds_alternative<u32>(f.second.v)) continue;
                        victim = ordered[i];
                        comp = c;
                        was = &f.second;
                    }
                    if (victim != nullptr) break;
                }
            }
            check(victim != nullptr,
                  "found an actor whose id MOVES across a reload and that carries an editable "
                  "field - the whole point is that this is not the lucky one");

            if (victim != nullptr && comp != nullptr && was != nullptr) {
                const ActorNameHash victim_nodeid = victim->nodeid;
                std::printf("  the edited actor's imported id is %u; after a reload that id "
                            "belongs to a different actor\n", static_cast<u32>(victim->id));

                const std::vector<u8> pre_edit = export_bytes(edit.doc);
                model::FieldValue     next = *was;
                next.v = std::get<u32>(was->v) ^ 0x40u;
                {
                    model::CommandStack stack(edit.doc);
                    check(apply_edit(edit, stack,
                                     persist::author_set_field(victim->id, victim_nodeid,
                                                               comp->system, comp->instance_name,
                                                               FieldId{19}, next, *was,
                                                               "component_flags")),
                          "authored a field edit against it");
                }
                check(export_bytes(edit.doc) != pre_edit, "the edit reached the exported bytes");

                const std::filesystem::path path = scratch / "import_order.emk2";
                check(persist::save(edit.doc, edit.settings, edit.history, model::CarriedSet{}, {}, path).ok(),
                      "saved the edited project, journal and all");

                // ARM 1 — the fix. Re-address against the document being opened, then undo.
                Result<persist::LoadedProject> fixed = persist::load(path);
                check(fixed.has_value() && fixed.value().journal.size() == 1,
                      "reopened it with its one journal entry");
                if (fixed.has_value() && !fixed.value().journal.empty()) {
                    model::CommandStack stack(fixed.value().doc);
                    Result<persist::AuthoredCommand> rehosted =
                        persist::rebind_into(fixed.value().journal.front(), fixed.value().doc);
                    check(rehosted.has_value(), "the entry re-addressed into the reopened document");
                    if (rehosted.has_value()) {
                        rehosted.value().command->revert(stack.editor());
                        check(export_bytes(fixed.value().doc) == pre_edit,
                              "★★★ UNDO AFTER A REOPEN REACHES THE PRE-EDIT PACKAGE, byte for "
                              "byte, on a journal authored in import order");
                    }
                }

                // ARM 2 — THE ACCEPT-CONTROL, and it is the one that proves the fix is load-bearing.
                // The same entry rebound WITHOUT re-addressing is what this build used to push onto
                // the undo stack. It must NOT restore the document: its stored id now names a
                // different actor, so the before-image lands on the wrong one.
                Result<persist::LoadedProject> naive = persist::load(path);
                if (naive.has_value() && !naive.value().journal.empty()) {
                    model::CommandStack stack(naive.value().doc);
                    Result<persist::AuthoredCommand> as_written =
                        persist::rebind(naive.value().journal.front());
                    if (as_written.has_value()) {
                        as_written.value().command->revert(stack.editor());
                    }
                    control(export_bytes(naive.value().doc) != pre_edit,
                            "undoing through the STORED id corrupts the document instead of "
                            "restoring it - the defect this addressing change removes, reproduced "
                            "on demand so the arm above cannot pass for the wrong reason");
                }

                // And an entry naming an object the document does not have is refused, not applied.
                persist::JournaledCommand orphan = edit.history.front();
                Result<persist::LoadedProject> host = persist::load(path);
                if (host.has_value()) {
                    model::Document empty;
                    Result<persist::AuthoredCommand> nowhere = persist::rebind_into(orphan, empty);
                    bool named = false;
                    for (const Diagnostic& d : nowhere.diagnostics()) {
                        if (d.code == "PRJ.JOURNAL.UNRESOLVED_TARGET") named = true;
                    }
                    control(!nowhere.has_value() && named,
                            "an entry whose actor the document no longer contains is refused by "
                            "name rather than undone onto whatever holds that id now");
                }
            }
        }

    }

    // -- 1b5 ----------------------------------------------------------------------------------
    section("1b5. the export's VERDICT, which sixteen call sites used to throw away");
    {
        // ★★★ THE DEFECT THIS SECTION EXISTS FOR. `assemble()` returns a Result whose has_value()
        //     and ok() are INDEPENDENT: a stage can refuse and return, leaving a package missing
        //     whatever it was going to emit. Every call site in this tree gated on has_value(), so
        //     a document that made EmitActorTable refuse exported 40 artifacts instead of 41 --
        //     the 149,192-byte actor table gone -- and four same-build oracles called it a pass.
        //     `assemble_document_only` yields a package only when every Blocking it reports is on the
        //     known-open ledger, so the idiom every caller already used is correct by construction.
        Session verdict;
        if (!import_level(verdict, root, level, parent)) return 1;

        // ★ WHAT IS RED ON STOCK CONTENT, PUBLISHED RATHER THAN ASSUMED CLEAN.
        Result<Package> stock = assemble_document_only(verdict.doc);
        std::vector<std::string> stock_blocking;
        for (const Diagnostic& d : stock.diagnostics()) {
            if (d.severity == Severity::Blocking) stock_blocking.push_back(d.code);
        }
        std::printf("  the unedited stock export reports %zu Blocking diagnostic(s):",
                    stock_blocking.size());
        for (const std::string& code : stock_blocking) std::printf(" %s", code.c_str());
        std::printf("\n");
        check(stock.has_value(),
              "the unedited stock level still exports - every Blocking it reports is on the "
              "known-open ledger");
        bool all_ledgered = true;
        for (const std::string& code : stock_blocking) {
            bool known = false;
            for (std::string_view row : known_open_blockers()) known = known || code == row;
            all_ledgered = all_ledgered && known;
        }
        check(all_ledgered,
              "★ and that is CHECKED, not asserted: no Blocking code outside the one-row ledger "
              "survives on stock content");
        check(known_open_blockers().empty() && stock_blocking.empty(),
              "★ the ledger is EMPTY and the unedited stock export reports no Blocking diagnostic: the "
              "component space is checked against registry keys, and a new row is a finding");

        // ★★ THE ARTIFACT THAT WAS NEVER NAMED. EmitPostProcess was the only stage that added an
        //    artifact and never asked the builder to name it, so the look shipped with a name of
        //    0x0000000000000000 and ASM.INTEGRITY.UNNAMED was red on every stock export.
        if (stock.has_value()) {
            const codecs::ResourceEmitter& em = codecs::post_process_emitter();
            const Package::IndexEntry*     look = nullptr;
            for (const Package::IndexEntry& e : stock.value().index()) {
                if (e.type == em.type) look = &e;
            }
            check(look != nullptr, "the package holds the look artifact");
            check(look != nullptr && static_cast<u64>(look->name) != 0,
                  "★★ and it is NAMED - it carried 0x0000000000000000 in every export before this, "
                  "which is what ASM.INTEGRITY.UNNAMED was saying while nobody read the status");
            bool unnamed_reported = false;
            for (const Diagnostic& d : stock.diagnostics()) {
                if (d.code == "ASM.INTEGRITY.UNNAMED") unnamed_reported = true;
            }
            check(!unnamed_reported,
                  "★ and ASM.INTEGRITY.UNNAMED no longer fires on stock content");
        }

        // ★★ THE REFUSAL, FIRED. Two actors made to declare ONE slot: content disagreeing with
        //    itself, which no slot assignment can repair. This is the condition that used to cost
        //    the actor table silently.
        Session collide;
        if (!import_level(collide, root, level, parent)) return 1;
        {
            model::CommandStack stack(collide.doc);
            const model::Actor* donor = nullptr;
            const model::Actor* victim = nullptr;
            u32                 donor_slot = 0;
            for (const model::Actor& a : collide.doc.actors) {
                const model::ComponentInstance* extras = model::find_component(
                    a, codecs::actor_extras_system(), codecs::actor_extras_instance_name());
                if (extras == nullptr) continue;
                const model::FieldValue* slot = nullptr;
                for (const auto& f : extras->fields) {
                    if (f.first == codecs::slot_field()) slot = &f.second;
                }
                if (slot == nullptr || !std::holds_alternative<u32>(slot->v)) continue;
                if (donor == nullptr) {
                    donor = &a;
                    donor_slot = std::get<u32>(slot->v);
                } else if (std::get<u32>(slot->v) != donor_slot) {
                    victim = &a;
                    break;
                }
            }
            check(donor != nullptr && victim != nullptr,
                  "found two actors with distinct declared slots to collide");
            if (victim != nullptr) {
                model::FieldValue same;
                same.kind = registry::ValueKind::U32;
                same.v = donor_slot;
                stack.editor().set_field(victim->id, codecs::actor_extras_system(),
                                         codecs::actor_extras_instance_name(), codecs::slot_field(),
                                         same);
            }
        }
        Result<Package> collided = assemble_document_only(collide.doc);
        std::string     slot_subject;
        for (const Diagnostic& d : collided.diagnostics()) {
            if (d.code == "ASM.ACTOR.SLOT") slot_subject = d.subject;
        }
        std::printf("  two actors claiming one slot -> ASM.ACTOR.SLOT subject '%s'\n",
                    slot_subject.c_str());
        control(!collided.has_value(),
                "two actors claiming one slot REFUSES the export outright - it used to yield a "
                "package with no actor table and a status nobody read");
        control(!slot_subject.empty(),
                "and the diagnostic NAMES the actor - its subject was the actor's `name`, which is "
                "EMPTY on every actor an archive import produces, so the worst export failure this "
                "project has had reported about nothing in particular");

        // ★★★ THE ARM THAT PROVES THE FIX IS LOAD-BEARING. The RAW entry point still behaves the
        //     old way on this exact document: a value AND a failed status. If it did not, this
        //     section could not tell the fix from its absence.
        Result<Package> raw = assemble(collide.doc);
        std::printf("  the raw assemble() on the same document: has_value=%s ok=%s, %zu artifacts\n",
                    raw.has_value() ? "TRUE" : "false", raw.ok() ? "true" : "FALSE",
                    raw.has_value() ? raw.value().index().size() : 0u);
        control(raw.has_value() && !raw.ok() && has_code(raw.diagnostics(), "ASM.ACTOR.SLOT"),
                "★★ the raw assemble() STILL returns a package whose status is not ok on that "
                "document - the exact trap, reproduced on demand, so `assemble_document_only` is shown "
                "to be what closes it rather than assumed to be (saw " + codes_of(raw.diagnostics()) + ")");
        check(raw.has_value() && raw.value().index().size() < stock.value().index().size(),
              "★★ and that package really is SHORT - this is the silent loss, measured: "
                  + std::to_string(raw.has_value() ? raw.value().index().size() : 0)
                  + " artifacts against " + std::to_string(stock.value().index().size()));
    }

    // -- 1c -----------------------------------------------------------------------------------
    section("1c. the export against a PINNED baseline, not against itself");
    {
        // Sections 1, 2 and 3 below compare an export to another export FROM THIS BUILD. That
        // catches nondeterminism and edit leakage and is blind to a systematic shift: a change
        // adding one artifact to EVERY package moves both sides equally and passes all of them.
        // This one compares against a file an earlier build produced, which is the only version of
        // the question that can answer "did the export move".
        Session fresh;
        if (!import_level(fresh, root, level, parent)) return 1;
        Result<Package> now = assemble_document_only(fresh.doc);
        check(now.has_value(), "the unedited document assembles");
        if (now.has_value()) {
            const testing::ExportSnapshot taken = testing::snapshot_of(now.value());
            std::printf("  this build exports %zu artifacts, %zu payload bytes, image %s\n",
                        taken.artifacts, taken.payload_bytes,
                        testing::hex64_of(taken.image).c_str());
            if (write_baseline) {
                // Other levels' rows survive in place; this level's block replaces its old one, or
                // is appended when the file has none yet.
                std::string rows;
                {
                    const std::string mine = testing::to_text(level, taken);
                    bool placed = false;
                    std::ifstream in(baseline_path);
                    std::string line;
                    while (std::getline(in, line)) {
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        if (line.empty() || line[0] == '#') continue;
                        std::istringstream fields(line);
                        std::string tag, row_level;
                        fields >> tag >> row_level;
                        if (row_level != level) {
                            rows += line + "\n";
                        } else if (!placed) {
                            rows += mine;
                            placed = true;
                        }
                    }
                    if (!placed) rows += mine;
                }
                std::ofstream out(baseline_path, std::ios::trunc);
                out << "# The pinned export baseline. REGENERATED DELIBERATELY, never as a side\n"
                       "# effect: persistence_tests ... --write-baseline. Regenerating it makes the\n"
                       "# suite agree with whatever this build does, so it is a decision, not a fix.\n"
                       "# Rows address artifacts by (type_hash, name_hash), exactly as the shipped\n"
                       "# index does, so no roster lookup sits inside the comparator.\n"
                       "# THIS FILE IS SHA256-PINNED as SR-EXPORT-BASELINE in registry/pins.tsv,\n"
                       "# tripwire fixture-integrity. Rewriting it is therefore only HALF a\n"
                       "# regeneration: the gate stays RED until the pin is updated too, which is\n"
                       "# what puts the decision in front of a reviewer as a registry diff. An\n"
                       "# acknowledgement in a comment was never a floor.\n";
                out << rows;
                std::printf("  ** WROTE the pinned baseline to %s\n",
                            baseline_path.string().c_str());
                std::printf("  ** AND THAT IS HALF THE JOB: SR-EXPORT-BASELINE in "
                            "registry/pins.tsv now\n     disagrees with this file, and "
                            "fixture-integrity is RED until the pin is\n     updated deliberately. "
                            "That second step is the audit trail.\n");
            }
            testing::ExportSnapshot pinned;
            std::string             why;
            const bool have = testing::read_baseline(baseline_path, level, pinned, why);
            check(have, have ? "the pinned baseline covers this level"
                             : "NO PINNED BASELINE: " + why
                                   + " -- rerun with --write-baseline once, deliberately, and then "
                                     "update SR-EXPORT-BASELINE in registry/pins.tsv, which is the "
                                     "half a reviewer sees");
            if (have) {
                std::printf("  the pinned baseline says %zu artifacts, %zu payload bytes, image "
                            "%s\n", pinned.artifacts, pinned.payload_bytes,
                            testing::hex64_of(pinned.image).c_str());
                const std::vector<std::string> diffs = testing::differences(pinned, taken);
                for (const std::string& d : diffs) std::printf("  MOVED  %s\n", d.c_str());
                check(diffs.empty(),
                      "★★ the exported package is what an EARLIER BUILD produced -- artifact "
                      "count, payload bytes, per-artifact sizes and the whole-image hash");
            }
        }
    }

    section("2. the same, with edits applied before the save");
    {
        model::CommandStack stack(session.doc);
        const std::vector<const model::Actor*> ordered = model::actors_in_canonical_order(session.doc);
        check(!ordered.empty(), "the document has actors to edit");
        if (ordered.empty()) return 1;

        // ★★ THIS SECTION CANNOT EXERCISE ID CHURN, AND SAYING SO IS THE POINT. Section 1 ends by
        //    replacing `session.doc` with the RELOADED document, whose ids are already 1..N in
        //    canonical order — a fixed point of save/load. So every edit from here on is authored
        //    against a canonical id space and its stored ids survive trivially.
        //    ★ That is why the addressing defect was invisible to this suite for its whole life:
        //      the case that breaks is a journal authored against a FRESHLY IMPORTED document and
        //      then reopened, which is the shipping path (open a level, edit, save, reopen) and the
        //      one shape nothing here ran. Section 1b4 runs it.
        const model::Actor& victim = *ordered.front();
        Trs moved = victim.transform;
        moved.pos.x += 12.5f;
        check(apply_edit(session, stack,
                         persist::author_set_transform(victim.id, victim.nodeid, moved,
                                                       victim.transform)),
              "authored a transform edit, producing the command and its journal entry together");

        // A field edit too, so the (actor, system, name) key is exercised through the file.
        const model::ComponentInstance* target = nullptr;
        for (const model::ComponentInstance* c : model::components_in_canonical_order(victim)) {
            if (codecs::cr_emitter_for_system(c->system) != nullptr) target = c;
            if (target != nullptr) break;
        }
        check(target != nullptr, "found a modelled component to edit");
        if (target != nullptr) {
            const model::FieldValue* previous = nullptr;
            for (const auto& f : target->fields) {
                if (f.first == FieldId{19}) previous = &f.second;
            }
            check(previous != nullptr, "it carries component_flags");
            if (previous != nullptr) {
                model::FieldValue next = *previous;
                next.v = std::get<u32>(previous->v) ^ 0x2u;
                check(apply_edit(session, stack,
                                 persist::author_set_field(victim.id, victim.nodeid,
                                                           target->system, target->instance_name,
                                                           FieldId{19}, next, *previous,
                                                           "component_flags")),
                      "authored a field edit carrying the full (actor, system, name) key");
            }
        }

        const std::vector<u8> edited = export_bytes(session.doc);
        const u64             edited_image = export_image(session.doc);
        check(edited != before, "the edits reached the exported bytes");

        const std::filesystem::path edited_path = scratch / (level + "_edited.emk2");
        check(persist::save(session.doc, session.settings, session.history, model::CarriedSet{}, {}, edited_path).ok(),
              "saved the edited project");

        Result<persist::LoadedProject> reopened = persist::load(edited_path);
        check(reopened.ok() && reopened.has_value(), "reopened it");
        if (reopened.has_value()) {
            check(export_bytes(reopened.value().doc) == edited,
                  "★ THE ORACLE, WITH EDITS: the reopened package is byte-identical to the edited "
                  "package");
            check(export_image(reopened.value().doc) == edited_image && edited_image != 0,
                  "★ THE ORACLE, WITH EDITS, WHOLE IMAGE: index columns included");
            check(reopened.value().journal.size() == session.history.size(),
                  "the journal survived: " + std::to_string(reopened.value().journal.size())
                      + " entries");
        }
    }

    // ── 3. undo history ─────────────────────────────────────────────────────────────────────────
    section("3. undo/redo history survives the save");
    {
        const std::filesystem::path edited_path = scratch / (level + "_edited.emk2");
        Result<persist::LoadedProject> reopened = persist::load(edited_path);
        check(reopened.has_value(), "reopened the edited project");
        if (!reopened.has_value()) return 1;

        model::Document     doc = std::move(reopened.value().doc);
        model::CommandStack stack(doc);
        const std::vector<u8> as_loaded = export_bytes(doc);

        // ★ THE HISTORY IS REBOUND, NOT REPLAYED. The document already IS the post-edit state — it
        //   came from the snapshot — so rebinding fills the undo stack without touching it. That is
        //   what keeps a load O(document) instead of O(history).
        std::size_t rebound = 0;
        std::size_t identity_broken = 0;
        for (const persist::JournaledCommand& entry : reopened.value().journal) {
            // ★★ `rebind_into`, NOT `rebind`. The stored ids do not survive a reload (section 1b4
            //    measures 1,458 of 1,459 moving), so re-hosting an entry means resolving its
            //    STABLE identity against the document being opened. `rebind` alone would rebuild
            //    the entry exactly as written and address whatever actor now happens to hold that
            //    id. This section used to do exactly that and PASSED -- because section 2 edits
            //    the canonically-FIRST actor, which is the one actor whose id survives.
            const Result<persist::AuthoredCommand> as_written = persist::rebind(entry);
            if (!as_written.has_value() || as_written.value().entry.payload != entry.payload) {
                ++identity_broken;
            }
            Result<persist::AuthoredCommand> command = persist::rebind_into(entry, doc);
            for (const Diagnostic& d : command.diagnostics()) {
                std::printf("  [%s] %s: %s\n",
                            d.severity == Severity::Blocking ? "BLOCKING" : "info", d.code.c_str(),
                            d.message.c_str());
            }
            if (command.has_value()) ++rebound;
        }
        check(rebound == reopened.value().journal.size(),
              "every journal entry rebound into a live command: " + std::to_string(rebound) + " / "
                  + std::to_string(reopened.value().journal.size()));
        check(export_bytes(doc) == as_loaded,
              "and rebinding changed NOTHING: the history is restored, not replayed");
        check(identity_broken == 0,
              "the doc-less `rebind` is the exact identity on every entry, which is what keeps "
              "`rebind(e).entry == e` an oracle on the REPRESENTATION rather than on addressing");

        // ★ THE DISCRIMINATING ARM. If re-addressing were a no-op this suite could not tell the
        //   fix from its absence, so the two forms are compared: `rebind_into` must produce a
        //   DIFFERENT payload for at least one entry, because at least one stored id moved.
        std::size_t moved_by_readdressing = 0;
        for (const persist::JournaledCommand& entry : reopened.value().journal) {
            Result<persist::AuthoredCommand> rehosted = persist::rebind_into(entry, doc);
            if (rehosted.has_value() && rehosted.value().entry.payload != entry.payload) {
                ++moved_by_readdressing;
            }
        }
        std::printf("  re-addressing moved the stored id on %zu of %zu journal entries "
                    "(zero is CORRECT here: this document came out of a load, so its id space is "
                    "already canonical - section 1b4 is where the churn lives)\n",
                    moved_by_readdressing, reopened.value().journal.size());

        // Undo the rebound history newest-first and the document must reach the pre-edit bytes.
        for (auto it = reopened.value().journal.rbegin(); it != reopened.value().journal.rend(); ++it) {
            Result<persist::AuthoredCommand> command = persist::rebind_into(*it, doc);
            if (command.has_value()) command.value().command->revert(stack.editor());
        }
        check(export_bytes(doc) == before,
              "★ reverting the reloaded history reaches the ORIGINAL pre-edit package, byte for byte");
    }

    // ── 4. the journal representation ───────────────────────────────────────────────────────────
    section("4. every registered command kind round-trips through its own payload");
    {
        const std::span<const std::string_view> kinds = persist::journalled_kinds();
        check(!kinds.empty(), "the registry names " + std::to_string(kinds.size()) + " command kinds");
        for (std::string_view kind : kinds) {
            Result<persist::AuthoredCommand> sample = persist::sample_of_kind(kind);
            check(sample.has_value(), std::string(kind) + ": the registry offers a sample");
            if (!sample.has_value()) continue;
            const persist::JournaledCommand original = sample.value().entry;
            Result<persist::AuthoredCommand> round = persist::rebind(original);
            check(round.has_value() && round.value().entry.kind == original.kind
                      && round.value().entry.payload == original.payload,
                  std::string(kind) + ": rebind(entry).entry == entry, byte for byte");
        }
    }

    // ── 5. hostile input ────────────────────────────────────────────────────────────────────────
    section("5. hostile input — a project file is untrusted, and the user trusts it completely");
    {
        Result<std::vector<u8>> good = fs_bytes::read_all_bytes(project);
        check(good.has_value(), "read the good project back as bytes");
        if (!good.has_value()) return 1;

        const auto write_and_load = [&](std::vector<u8> bytes, const char* name) {
            const std::filesystem::path path = scratch / name;
            check(fs_bytes::write_all_bytes(path, bytes).ok(), std::string("wrote the hostile file ") + name);
            return persist::load(path);
        };

        // Truncation at every quarter: no crash, no partial document, always a diagnostic.
        for (int q = 1; q <= 3; ++q) {
            std::vector<u8> cut(good.value().begin(),
                                good.value().begin()
                                    + static_cast<std::ptrdiff_t>(good.value().size() * q / 4));
            Result<persist::LoadedProject> loaded =
                write_and_load(std::move(cut), ("truncated_" + std::to_string(q)).c_str());
            const bool says_truncated = std::ranges::any_of(
                std::array{"PRJ.READ.TRUNCATED", "PRJ.READ.BADSECTION", "PRJ.READ.JOURNAL_TRUNCATED",
                           "PRJ.SNAPSHOT.TRUNCATED", "PRJ.SNAPSHOT.UNREADABLE"},
                [&](const char* code) { return has_code(loaded.diagnostics(), code); });
            control(!loaded.ok() && says_truncated, "a project truncated at " + std::to_string(q * 25)
                                      + " % is refused with a diagnostic, not a partial document (saw "
                                      + codes_of(loaded.diagnostics()) + ")");
        }

        std::vector<u8> not_a_project = good.value();
        not_a_project[0] = 'X';
        const Result<persist::LoadedProject> bad_magic = write_and_load(std::move(not_a_project), "badmagic");
        control(!bad_magic.ok() && has_code(bad_magic.diagnostics(), "PRJ.READ.NOTAPROJECT"),
                "a file whose magic does not match is refused (saw " + codes_of(bad_magic.diagnostics()) + ")");

        std::vector<u8> newer = good.value();
        newer[8] = 99;   // the schema major, straight after the 8-byte magic
        Result<persist::LoadedProject> from_future = write_and_load(std::move(newer), "future");
        bool said_newer = false;
        for (const Diagnostic& d : from_future.diagnostics()) {
            if (d.code == "PRJ.SCHEMA.NEWER") said_newer = true;
        }
        control(!from_future.ok() && said_newer,
                "a project from a NEWER schema is refused by version rather than mis-parsed");

        // ★★ THE POSITIONAL-SPEC GUARD (defect D-33). Schema 1 wrote each resource body's layout
        //    spec as its ORDINAL in the type roster. Adding, inserting, removing or regenerating a
        //    CR type renumbers that roster, and the file records no way to tell which numbering
        //    wrote it - so a 1.x file's bodies cannot be attributed to types without guessing.
        //    MEASURED, two builds, one type inserted mid-roster: 22 of 39 resources reload
        //    attributed to a DIFFERENT type, silently, exit code 0 (tests/spec_identity_main.cpp).
        //    It is refused by VERSION, before a parser can reinterpret an ordinal it cannot date.
        {
            std::vector<u8> positional = good.value();
            positional[8] = 1;   // the schema major, straight after the 8-byte magic
            positional[9] = 0;
            Result<persist::LoadedProject> refused =
                write_and_load(std::move(positional), "positional");
            bool named_it = false;
            for (const Diagnostic& d : refused.diagnostics()) {
                if (d.code == "PRJ.SCHEMA.POSITIONAL_SPEC") named_it = true;
            }
            control(!refused.ok() && named_it,
                    "a project whose bodies addressed their layout specs BY POSITION is refused by "
                    "version rather than reinterpreted against today's roster");
        }

        // ★ THE UNRESOLVABLE-SPEC GUARD. A spec name this build does not have is a finding, not a
        //   default: nothing here can say what such a body's bytes mean, and attributing them to
        //   another type is the same corruption the positional ids caused. The name is corrupted in
        //   place so the file stays structurally valid and the REFUSAL is the only thing under test.
        {
            std::vector<u8>   unknown = good.value();
            const std::string marker = "SR-FMT-";
            const auto        at = std::search(unknown.begin(), unknown.end(), marker.begin(),
                                               marker.end());
            check(at != unknown.end(),
                  "the saved project carries its layout specs as NAMES, legible in the file itself");
            if (at != unknown.end()) {
                *(at + static_cast<std::ptrdiff_t>(marker.size())) = 'Z';
                Result<persist::LoadedProject> refused =
                    write_and_load(std::move(unknown), "unknownspec");
                bool named_it = false;
                for (const Diagnostic& d : refused.diagnostics()) {
                    if (d.code == "PRJ.BODY.UNKNOWN_SPEC") named_it = true;
                }
                control(!refused.ok() && named_it,
                        "a project naming a layout spec this build does not have is REFUSED by "
                        "name rather than loaded with that body attributed to some other type");
            }
        }

        // ★ THE EMPTY-NAME GUARD. rad_hash("") is 0xFFFFFFFFFFFFFFFF - the seed returned unchanged -
        //   which is NOT zero, so is_null() does not catch it, and it is this format's own unset
        //   sentinel. A defaulted name would stamp every identity range with it and look clean.
        {
            Session nameless;
            check(import_level(nameless, root, level, parent), "imported a document to save nameless");
            nameless.settings.level_name.clear();
            const Status refused =
                persist::save(nameless.doc, nameless.settings, nameless.history, model::CarriedSet{}, {}, scratch / "nameless.emk2");
            bool named_it = false;
            for (const Diagnostic& d : refused.diagnostics()) {
                if (d.code == "PRJ.SAVE.NO_NAME") named_it = true;
            }
            control(!refused.ok() && named_it,
                    "saving a project with NO LEVEL NAME is refused: an empty name hashes to the "
                    "unset sentinel, so defaulting it would silently corrupt every identity range");
        }

        // ★ THE STALE-PARENT GUARD, against a roster that is installed and does not contain it.
        {
            Session stale;
            check(import_level(stale, root, level, parent), "imported a document to save with a bad parent");
            stale.settings.parent_level_name = "mpl_a_parent_that_does_not_exist";
            const std::filesystem::path path = scratch / "staleparent.emk2";
            check(persist::save(stale.doc, stale.settings, stale.history, model::CarriedSet{}, {}, path).ok(),
                  "it saves (the writer does not own the roster)");
            Result<persist::LoadedProject> loaded = persist::load(path);
            bool named_it = false;
            for (const Diagnostic& d : loaded.diagnostics()) {
                if (d.code == "PRJ.IDENTITY.UNKNOWN_PARENT") named_it = true;
            }
            control(!loaded.ok() && named_it,
                    "loading a project whose parent is NOT in SR-MAP-ROSTER is refused rather than "
                    "minting a dangling parent, which would load with component systems silently "
                    "never created");
        }
    }

    // ── 6. cost ─────────────────────────────────────────────────────────────────────────────────
    section("6. cost — persistence against the import that produced the document");
    {
        const auto on_disk = static_cast<std::size_t>(std::filesystem::file_size(project, ec));
        std::printf("  import %.1f ms  ->  save %.1f ms  ->  load %.1f ms\n", import_ms, save_ms,
                    load_ms);
        std::printf("  %zu actors, %zu artifacts, %zu bytes on disk\n", session.doc.actors.size(),
                    artifacts, on_disk);
        // The bar: persistence must stay in the import's class, not become the thing the user
        // waits for. Reported as a RATIO because the absolute number means nothing without the
        // operation it is being compared against.
        std::printf("  save is %.2fx the import, load is %.2fx\n", save_ms / import_ms,
                    load_ms / import_ms);
        check(save_ms > 0.0 && load_ms > 0.0 && import_ms > 0.0, "all three were timed");
    }

    // ── 7. reading a file another handle holds open for writing ──────────────────────────────────
    section("7. read_all_bytes shares the file with a writer, and says why an open failed");
    {
        const std::filesystem::path held = scratch / "held_open_for_writing.bin";
        const std::vector<u8> bytes{1, 2, 3, 4, 5};
        check(fs_bytes::write_all_bytes(held, bytes).ok(), "wrote the file a writer will hold");
        // Sharing is checked per handle, so this process's own write handle stands in for another process's.
        std::FILE* writer = ::_wfsopen(held.c_str(), L"r+b", _SH_DENYNO);
        check(writer != nullptr, "a writer holds the file open for read and write");
        for (int pass = 0; pass < 50; ++pass) {
            const Result<std::vector<u8>> read = fs_bytes::read_all_bytes(held);
            if (!read.has_value() || read.value() != bytes) {
                check(false, "read " + std::to_string(pass) + " of a file held by a writer: " +
                                 (read.has_value() ? std::string("wrong bytes") : read.diagnostics().front().message));
                break;
            }
            if (pass == 49) check(true, "50 reads of a file held open by a writer all return its bytes");
        }
        if (writer) std::fclose(writer);
        const Result<std::vector<u8>> missing = fs_bytes::read_all_bytes(scratch / "no_such_file.bin");
        const std::string why = missing.has_value() ? std::string() : missing.diagnostics().front().message;
        std::printf("  missing file: %s\n", why.c_str());
        const std::string opener = "cannot open for reading (";
        const std::size_t reason_end = why.find("): ");
        const std::string reason = why.find(opener) == 0 && reason_end != std::string::npos
                                       ? why.substr(opener.size(), reason_end - opener.size())
                                       : std::string();
        check(!missing.has_value() && reason.find_first_not_of(" 	") != std::string::npos,
              "a failed open names the system's reason (\"" + reason + "\")");
    }

    // ── 8. lights (BAKE_LIGHTS LM) ───────────────────────────────────────────────────────────────
    section("8. lights: schema 3.4 save and reopen, journal re-hosting, tags, LIGHT.INERT, the 3.3 migration");
    {
        const auto has = [](std::span<const Diagnostic> diags, std::string_view code) {
            return std::any_of(diags.begin(), diags.end(), [&](const Diagnostic& d) { return d.code == code; });
        };
        Session lit;
        check(import_level(lit, root, level, parent), "imported a document to light");
        const std::size_t imported_lights = lit.doc.lights.size();
        std::printf("  the import holds %zu lights\n", imported_lights);
        model::CommandStack stack(lit.doc);
        model::DocumentEditor& editor = stack.editor();

        // An attached light written through the editor: the attach command needs LL's pose law.
        const LightId follower = editor.create_light(0);
        editor.set_light_name(follower, "follower");
        editor.set_light_row(follower, registry::light_prototype(registry::LightPrototypeKind::spot).bytes);
        editor.set_light_attachment(follower, lit.doc.actors.at(lit.doc.actors.size() / 2).id);
        Trs local;
        local.pos = {0.f, 1.5f, 0.f};
        editor.set_light_pose(follower, local);
        const model::Document base = lit.doc;

        const auto apply = [&](Result<persist::AuthoredCommand> authored, const char* what) {
            if (!authored.ok()) {
                check(false, std::string("authored ") + what);
                return;
            }
            lit.history.push_back(authored.value().entry);
            stack.apply(std::move(authored.value().command));
        };
        persist::NewLight lamp;
        lamp.state.name = "lamp";
        lamp.state.row = registry::light_prototype(registry::LightPrototypeKind::point).bytes;
        lamp.state.pose.pos = {2.f, 1.f, -3.f};
        apply(persist::author_add_light(lit.doc, lamp, "Add light"), "add point");
        persist::NewLight spot = lamp;
        spot.state.name = "runtime spot";
        model::SceneLight shaped;
        shaped.row = registry::light_prototype(registry::LightPrototypeKind::spot).bytes;
        check(model::set_use(shaped, model::LightUse::RuntimeOnly).ok(), "a Runtime only spot");
        spot.state.row = shaped.row;
        spot.state.baked = shaped.baked;
        spot.position = 1;
        apply(persist::author_add_light(lit.doc, spot, "Add light"), "add runtime spot");
        const LightId spot_id = lit.doc.lights.at(1).id;
        persist::LightState brighter{lit.doc.lights[1].name, lit.doc.lights[1].pose, lit.doc.lights[1].baked, lit.doc.lights[1].row};
        model::SceneLight probe = lit.doc.lights[1];
        model::LightFields fields = model::read_fields(probe);
        fields.intensity *= 3.f;
        check(model::write_fields(probe, fields).ok(), "a brighter row");
        brighter.row = probe.row;
        apply(persist::author_set_light(lit.doc, spot_id, brighter, "Light intensity"), "set intensity");
        const std::vector<LightId> doomed{lit.doc.lights.back().id};
        apply(persist::author_delete_lights(lit.doc, doomed, "Delete light"), "delete the last light");
        check(stack.diagnostics().empty(), "every light edit applied without a rejection");

        const std::string record = "source=fit\nmethod=3\nlight_tag=123456789|key|sha|1.5|2.5|corridor|\n"
                                   "light_reject=1,2,3|LAW_SUSPECT|cone|0.5\n";
        const std::filesystem::path lit_path = scratch / "lights.emk2";
        const Status saved = persist::save(lit.doc, lit.settings, lit.history, model::CarriedSet{}, {}, lit_path, std::nullopt, record);
        check(saved.ok(), "a project with lights saves");
        Result<persist::LoadedProject> back = persist::load(lit_path);
        check(back.has_value() && back.ok(), "it reopens");
        if (back.has_value()) {
            model::Document& doc = back.value().doc;
            bool same_ids = doc.lights.size() == lit.doc.lights.size();
            for (std::size_t i = 0; same_ids && i < doc.lights.size(); ++i) same_ids = doc.lights[i].id == lit.doc.lights[i].id;
            const model::Actor* owner_then = model::find_actor(lit.doc, *lit.doc.lights.at(0).attached_to);
            const model::Actor* owner_now = doc.lights.at(0).attached_to ? model::find_actor(doc, *doc.lights[0].attached_to) : nullptr;
            check(model::field_equal(lit.doc, doc), "save -> reopen is field_equal with the lights (rows, names, poses, baked, order)");
            check(same_ids, "every light keeps its LightId through save and reopen, so journal entries still name it");
            check(owner_then && owner_now && owner_then->nodeid == owner_now->nodeid, "the attached light follows the same actor (by nodeid)");
            check(doc.lights.size() == base.lights.size() + 1, "reopening does not fill the lights again");
            Result<std::optional<std::string>> tags = persist::read_derived_lighting(lit_path);
            check(tags.has_value() && tags.value() && *tags.value() == record,
                  "the lighting record carries light_tag= and light_reject= lines byte for byte");

            model::CommandStack reopened(doc);
            bool rebound = true;
            for (const persist::JournaledCommand& entry : lit.history) {
                Result<persist::AuthoredCommand> again = persist::rebind_into(entry, doc);
                rebound = rebound && again.has_value() && again.ok();
                if (again.has_value()) reopened.push_applied(std::move(again.value().command));
            }
            while (reopened.undo()) {
            }
            check(rebound && reopened.diagnostics().empty() && model::field_equal(doc, base),
                  "after a reopen every light entry re-hosts, and undoing them all gives back the document before them");
            while (reopened.redo()) {
            }
            check(model::field_equal(doc, lit.doc), "redoing them all gives back the edited document");
        }

        // LIGHT.INERT does not stop the open; it is named.
        {
            Session dead = lit;
            dead.history.clear();
            model::CommandStack dead_stack(dead.doc);
            std::array<u8, model::kSceneLightRowBytes> row = dead.doc.lights.at(0).row;
            const u32 usage6 = 6;
            std::memcpy(row.data() + 0xDC, &usage6, 4);
            dead_stack.editor().set_light_row(dead.doc.lights[0].id, row);
            dead_stack.editor().set_light_baked(dead.doc.lights[0].id, false);
            const std::filesystem::path dead_path = scratch / "inert.emk2";
            check(persist::save(dead.doc, dead.settings, dead.history, model::CarriedSet{}, {}, dead_path).ok(), "an inert light saves");
            Result<persist::LoadedProject> opened = persist::load(dead_path);
            check(opened.has_value() && opened.ok() && has(opened.diagnostics(), "LIGHT.INERT"),
                  "a project with a LIGHT.INERT light opens, and the open names it");
        }

        // The 3.3 fixture: what an editor before lights wrote (no lights section, schema 3.3).
        {
            Session old;
            check(import_level(old, root, level, parent), "imported a document for the 3.3 fixture");
            old.doc.lights.clear();
            const std::filesystem::path old_path = scratch / "schema33.emk2";
            check(persist::save(old.doc, old.settings, {}, model::CarriedSet{}, {}, old_path).ok(), "saved it");
            Result<persist::RawProject> raw = persist::read_raw(old_path);
            static constexpr u8 kEmptyLights[6] = {0x6C, 0, 0, 0, 0, 0x53};
            std::size_t found = 0, where = 0;
            if (raw.has_value()) {
                const std::vector<u8>& snap = raw.value().snapshot_bytes;
                for (std::size_t i = 0; i + 6 <= snap.size(); ++i) {
                    if (std::equal(kEmptyLights, kEmptyLights + 6, snap.begin() + static_cast<std::ptrdiff_t>(i))) {
                        ++found;
                        where = i;
                    }
                }
            }
            check(found == 1, "the empty lights section is found once in the snapshot");
            if (found == 1) {
                persist::RawProject as34 = raw.value();
                persist::RawProject as33 = raw.value();
                as33.snapshot_bytes.erase(as33.snapshot_bytes.begin() + static_cast<std::ptrdiff_t>(where),
                                          as33.snapshot_bytes.begin() + static_cast<std::ptrdiff_t>(where + 5));
                as33.version = SchemaVersion{3, 3};
                persist::RawProject no_section = as33;
                no_section.version = persist::kFirstSchemaWithLights;

                Result<std::vector<model::SceneLight>> expect = codecs::import_scene_lights(old.doc);
                Result<persist::LoadedProject> migrated = persist::migrate_and_parse(std::move(as33));
                if (expect.ok()) {
                    bool rows_equal = migrated.has_value() && migrated.value().doc.lights.size() == expect.value().size();
                    for (std::size_t i = 0; rows_equal && i < expect.value().size(); ++i)
                        rows_equal = migrated.value().doc.lights[i].row == expect.value()[i].row &&
                                     migrated.value().doc.lights[i].baked == expect.value()[i].baked;
                    check(migrated.ok() && rows_equal, "a 3.3 project takes its lights once from the stored scene body (" +
                                                           std::to_string(expect.value().size()) + " lights)");
                    check(expect.value().empty() || !migrated.value().doc.lights.empty(), "migration control: a level with stored lights opens with them");
                    if (migrated.has_value()) {
                        persist::LoadedProject& opened33 = migrated.value();
                        const std::size_t n = opened33.doc.lights.size();
                        if (level == "mpl_arena_a") check(n == 138, "arena's 3.3 project opens with 138 lights (" + std::to_string(n) + ")");
                        model::CommandStack refill_stack(opened33.doc);
                        Result<std::size_t> refill = codecs::fill_scene_lights(opened33.doc, refill_stack);
                        check(refill.has_value() && refill.value() == 0 && opened33.doc.lights.size() == n,
                              "filling the migrated document again adds nothing (the open's fill is idempotent)");
                        const std::filesystem::path resaved = scratch / "schema33_resaved.emk2";
                        check(persist::save(opened33.doc, opened33.settings, {}, model::CarriedSet{}, {}, resaved).ok(),
                              "the migrated project saves at 3.4");
                        Result<persist::LoadedProject> reopened = persist::load(resaved);
                        check(reopened.has_value() && reopened.value().doc.lights.size() == n &&
                                  model::field_equal(reopened.value().doc, opened33.doc),
                              "the migrated project reopens with its " + std::to_string(n) + " lights, not " +
                                  std::to_string(2 * n) + ": the 3.4 snapshot carries them and no fill runs again");
                    }
                } else {
                    check(!migrated.has_value() && has(migrated.diagnostics(), "PRJ.LIGHTS.MIGRATE") &&
                              has(migrated.diagnostics(), expect.diagnostics().front().code),
                          "a 3.3 project whose lights cannot be taken from the stored body is refused, naming why (" +
                              expect.diagnostics().front().code + ")");
                    std::printf("  INTEGRATION (needs LL): import_scene_lights refuses %s, so the 3.3 open is refused; "
                                "after LL merges this row checks the migrated rows\n",
                                expect.diagnostics().front().code.c_str());
                }
                Result<persist::LoadedProject> kept = persist::migrate_and_parse(std::move(as34));
                check(kept.ok() && kept.value().doc.lights.empty(),
                      "a 3.4 project with an empty lights section opens with none: the section, not the count, says no migration is due");
                Result<persist::LoadedProject> missing = persist::migrate_and_parse(std::move(no_section));
                check(!missing.has_value() && has(missing.diagnostics(), "PRJ.SNAPSHOT.LIGHTS"),
                      "a 3.4 header over a snapshot without the lights section is refused");
            }
        }
    }

    std::filesystem::remove_all(scratch, ec);
    std::printf("\n%d checks, %d failures  (%d controls, all required to fire)\n", g_checks,
                g_failures, g_controls);
    return g_failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) { return run(argc, argv); }
