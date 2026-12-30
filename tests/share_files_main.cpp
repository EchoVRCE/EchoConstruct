// share_files_tests <scratch> [--share-mutant copy-only|no-stock-check|prefab-drops-ref]: W4-SHARE's kit and prefab
// files. A kit file round-trips, through export_kit_file too; it never carries an asset made from the game's files, nor
// a model whose bytes are a game file; entries that climb out of assets/ and a newer format are refused; importing
// registers each carried model in the project's import manifest under a free name; and a prefab file keeps every
// reference its prefab makes.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>
#include <echo/document-model/kit.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/project.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/mcp/json.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <miniz.h>
#include <ui/custom_sounds.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/prefabs.hpp>
#include <ui/project_assets.hpp>
#include <ui/scripts_by_others.hpp>
#include <ui/session.hpp>
#include <ui/share_files.hpp>
#include <ui/share_info.hpp>

#include "scratch_guard.hpp"

namespace fs = std::filesystem;
using namespace echo;

namespace {

int g_failures = 0;

bool check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failures;
    return ok;
}

std::vector<u8> bytes_of(std::string_view text) { return {text.begin(), text.end()}; }

std::string read_text(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_text(const fs::path& file, std::string_view text) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
}

// A zip written by hand, so the reader meets entries our writer would never make.
std::vector<u8> raw_zip(const std::vector<std::pair<std::string, std::string>>& entries) {
    mz_zip_archive zip{};
    mz_zip_writer_init_heap(&zip, 0, 4096);
    for (const auto& [name, text] : entries) mz_zip_writer_add_mem(&zip, name.c_str(), text.data(), text.size(), MZ_NO_COMPRESSION);
    void*  archive = nullptr;
    size_t size = 0;
    mz_zip_writer_finalize_heap_archive(&zip, &archive, &size);
    const auto* first = static_cast<const u8*>(archive);
    std::vector<u8> out(first, first + size);
    mz_free(archive);
    mz_zip_writer_end(&zip);
    return out;
}

bool has_code(std::span<const Diagnostic> diagnostics, std::string_view code) {
    return std::ranges::any_of(diagnostics, [&](const Diagnostic& d) { return d.code == code; });
}

void print(std::span<const Diagnostic> diagnostics) {
    for (const Diagnostic& d : diagnostics) std::printf("       %s: %s\n", d.code.c_str(), d.message.c_str());
}

const fs::path kShippedKit = fs::path(ECHO_SOURCE_DIR) / "data" / "kits" / "arena_match.tsv";

ui::ShareFile door_kit() {
    ui::ShareFile share;
    share.build = "test build";
    share.name = "Door kit";
    share.kit = kits::parse_kit(read_text(kShippedKit)).value();
    ui::ShareAsset door;
    door.name = "door";
    door.entry = "assets/0/door.obj";
    door.origin.scale = 0.5f;
    share.files[door.entry] = bytes_of("o door\nv 0 0 0\n");
    share.assets.push_back(door);
    share.by_reference.push_back("crate (made from the game's files)");
    return share;
}

// A stock extract in the layout the editor reads: <extract>/<manifest>/<bucket>/<file>. The stock model sits in the aux
// manifest, so the check must look past the corpus folder; a folder that is not a manifest's holds the user's own door.
constexpr std::string_view kStockBytes = "stock rock mesh, as the game ships it";
fs::path make_extract(const fs::path& scratch) {
    const fs::path extract = scratch / "extract";
    const fs::path corpus = extract / "48037DC70B0ECAB2";
    write_text(corpus / "0123456789ABCDEF" / "00000000000000A1", "a main-manifest file");
    write_text(extract / "2B47AAB238F60515" / "0123456789ABCDEF" / "00000000000000B2", kStockBytes);
    write_text(extract / "notes" / "copies" / "door.obj", "o door\nv 0 0 0\n");
    return corpus;
}

}  // namespace

int main(int argc, char** argv) {
    if (!test::positional_paths_ok(argc, argv, 1, 1, "usage: share_files_tests <scratch> [--share-mutant copy-only|no-stock-check|prefab-drops-ref]")) return 2;
    const fs::path scratch = argv[1];
    for (int i = 2; i + 1 < argc; ++i) {
        if (std::string_view(argv[i]) != "--share-mutant") continue;
        const std::string_view arm = argv[i + 1];
        ui::g_mutant_share_copy_only = arm == "copy-only";
        ui::g_mutant_share_no_stock_check = arm == "no-stock-check";
        ui::g_mutant_share_prefab_drops_ref = arm == "prefab-drops-ref";
    }
    if (!test::claim_scratch(scratch)) return 2;
    std::error_code ec;
    _wputenv_s(L"LOCALAPPDATA", fs::absolute(scratch / "appdata").c_str());   // the lists of this PC, not the user's own
    _wputenv_s(L"ECHO_APP_DATA", L"");
    fs::create_directories(scratch / "temp", ec);
    for (const wchar_t* name : {L"TMP", L"TEMP"}) _wputenv_s(name, fs::absolute(scratch / "temp").c_str());
    if (!check(kits::parse_kit(read_text(kShippedKit)).has_value(), "share.fixture_kit_reads")) return 1;
    const fs::path corpus = make_extract(scratch);
    const std::shared_ptr<const ui::StockContentCheck> stock = ui::extract_stock_check(corpus);

    {   // the line for the list of maps that EVR-Runtime gives every player
        constexpr std::string_view kSha256OfAbc = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
        write_text(scratch / "my_map.kfclvl", "abc");
        write_text(scratch / "content-my_map.zip", "abc");
        const Result<std::string> pc = ui::map_list_line(scratch / "my_map.kfclvl", "My \"best\" map", "Me");
        const Result<std::string> quest = ui::map_list_line(scratch / "content-my_map.zip", "My map", "Me");
        check(pc.ok() && pc.value() == R"("pc/dev/my_map.kfclvl": {"sha256": ")" + std::string(kSha256OfAbc) + R"(", "notes": "My \"best\" map by Me"})", "share.map_list_line_pc");
        check(quest.ok() && quest.value() == R"("quest/dev/content-my_map.zip": {"sha256": ")" + std::string(kSha256OfAbc) + R"(", "notes": "My map by Me"})", "share.map_list_line_quest");
        check(!ui::map_list_line(scratch / "gone.kfclvl", "My map", "Me").ok(), "share.map_list_line_missing_file");
        check(ui::is_social_lobby("mpl_lobby_b2") && ui::is_social_lobby("mpl_lobby_b2_lowspec") && !ui::is_social_lobby("mpl_arena_a"), "share.social_lobby");
    }

    Result<std::vector<u8>> packed = ui::write_share_file(door_kit(), stock.get());
    Result<ui::ShareFile> read = packed.ok() ? ui::read_share_file(packed.value()) : Result<ui::ShareFile>();
    if (!packed.ok()) print(packed.diagnostics());
    check(read.ok() && read.value().kit.key == door_kit().kit.key &&
              std::ranges::equal(read.value().kit.members, door_kit().kit.members, {}, &kits::Member::nodeid, &kits::Member::nodeid) &&
              read.value().assets.size() == 1 &&
              read.value().files.at("assets/0/door.obj") == door_kit().files.at("assets/0/door.obj") && read.value().assets[0].origin.scale == 0.5f &&
              read.value().assets[0].derived_from.empty() && read.value().by_reference == door_kit().by_reference,
          "share.roundtrip");

    {
        ui::ShareFile marked = door_kit();
        marked.assets[0].derived_from = "stock model 0x1234";
        const Result<std::vector<u8>> refused = ui::write_share_file(marked, stock.get());
        check(!refused.ok() && has_code(refused.diagnostics(), "SHARE.GAME_ASSET"), "share.never_carries_game_asset");
        const std::string marked_json = R"({"format":1,"build":"b","kind":"kit","name":"k","recipe":"r","assets":[{"name":"door","entry":"assets/0/door.obj","derived_from":"stock"}]})";
        const Result<ui::ShareFile> opened = ui::read_share_file(raw_zip({{"share.json", marked_json}, {"assets/0/door.obj", "bytes"}}));
        check(!opened.ok() && has_code(opened.diagnostics(), "SHARE.GAME_ASSET"), "share.marked_bytes_refused_on_read");
    }

    {
        // Stock content goes by reference only: no file without a check, no recipe that is not a kit, no model in a prefab.
        const Result<std::vector<u8>> unchecked = ui::write_share_file(door_kit(), nullptr);
        const std::string not_a_kit = R"({"format":1,"build":"b","kind":"kit","name":"k","recipe":"these are not kit rows","assets":[]})";
        const Result<ui::ShareFile> loose = ui::read_share_file(raw_zip({{"share.json", not_a_kit}}));
        ui::ShareFile prefab_with_model = door_kit();
        prefab_with_model.kind = ui::ShareKind::Prefab;
        const Result<std::vector<u8>> carried = ui::write_share_file(prefab_with_model, stock.get());
        check(!unchecked.ok() && has_code(unchecked.diagnostics(), "SHARE.STOCK_CHECK") && !loose.ok() && has_code(loose.diagnostics(), "SHARE.FORMAT") &&
                  !carried.ok() && has_code(carried.diagnostics(), "SHARE.FORMAT"),
              "share.by_reference_only");
    }

    // export_kit_file end to end: the user's own door is carried, the game's crate is listed by reference, and a model
    // whose bytes are a game file (copied out of the extract to the desktop) stops the export with nothing written.
    const fs::path kits_dir = scratch / "kits";
    fs::create_directories(kits_dir, ec);
    fs::copy_file(kShippedKit, kits_dir / kShippedKit.filename(), fs::copy_options::overwrite_existing, ec);
    const std::string kit_key = kits::parse_kit(read_text(kShippedKit)).value().key;
    ui::ShareGuard guard;
    guard.game_roots = {corpus};
    guard.stock = stock;
    ui::ImportSources sources(3);
    sources[0].name = "door";
    sources[0].origin.file = scratch / "desktop" / "door.obj";
    sources[0].origin.scale = 2.f;
    write_text(sources[0].origin.file, "o door\nv 0 0 0\n");
    sources[1].name = "crate";
    sources[1].origin.file = corpus / "0123456789ABCDEF" / "00000000000000A1";
    sources[2].name = "rock";
    sources[2].origin.file = scratch / "desktop" / "rock.bin";
    write_text(sources[2].origin.file, kStockBytes);
    {
        const fs::path out = scratch / "door.eckit";
        const std::vector<std::string> imports{"door", "crate"};
        const Result<ui::ShareFile> exported = ui::export_kit_file(kits_dir, sources, kit_key, imports, guard, out);
        if (!exported.ok()) print(exported.diagnostics());
        const std::string file = read_text(out);
        const Result<ui::ShareFile> reopened = ui::read_share_file(std::span(reinterpret_cast<const u8*>(file.data()), file.size()));
        const Result<kits::Kit> before = kits::parse_kit(read_text(kShippedKit));
        const Result<kits::Kit> after = reopened.ok() ? Result<kits::Kit>(reopened.value().kit) : Result<kits::Kit>();
        const bool same_kit = after.has_value() && after.value().key == before.value().key && after.value().members.size() == before.value().members.size() &&
                              std::ranges::equal(after.value().members, before.value().members, {}, &kits::Member::nodeid, &kits::Member::nodeid);
        const bool door_carried = reopened.ok() && reopened.value().assets.size() == 1 && reopened.value().assets[0].name == "door" &&
                                  reopened.value().assets[0].origin.scale == 2.f &&
                                  reopened.value().files.at(reopened.value().assets[0].entry) == bytes_of("o door\nv 0 0 0\n");
        const bool crate_by_reference = reopened.ok() && reopened.value().by_reference.size() == 1 && reopened.value().by_reference[0].starts_with("crate");
        check(exported.ok() && same_kit && door_carried && crate_by_reference, "share.kit_file_roundtrip");

        const fs::path refused_out = scratch / "rock.eckit";
        const std::vector<std::string> with_rock{"door", "rock"};
        const Result<ui::ShareFile> refused = ui::export_kit_file(kits_dir, sources, kit_key, with_rock, guard, refused_out);
        const bool names_it = !refused.ok() && has_code(refused.diagnostics(), "SHARE.STOCK_BYTES") &&
                              refused.diagnostics().front().subject == "rock" && refused.diagnostics().front().message.find("00000000000000B2") != std::string::npos;
        check(names_it && !fs::exists(refused_out, ec), "share.stock_bytes_refused");

        // Same size as the stock rock, other bytes: the user's own, so it is carried.
        std::string own(kStockBytes);
        own.front() = 'S';
        const Result<std::string> match = stock->stock_match(bytes_of(own));
        check(match.ok() && match.value().empty(), "share.same_size_own_bytes_carried");
    }

    {
        const bool names = ui::safe_share_entry("assets/0/door.obj") && !ui::safe_share_entry("../door.obj") && !ui::safe_share_entry("assets/../door.obj") &&
                           !ui::safe_share_entry("assets/0/../../x") && !ui::safe_share_entry("/assets/0/x") && !ui::safe_share_entry("assets\\0\\x") &&
                           !ui::safe_share_entry("assets/C:/x") && !ui::safe_share_entry("assets//x") && !ui::safe_share_entry("share/x");
        const std::string climbs = R"({"format":1,"build":"b","kind":"kit","name":"k","recipe":"r","assets":[{"name":"evil","entry":"assets/../../evil.dll","derived_from":""}]})";
        const Result<ui::ShareFile> opened = ui::read_share_file(raw_zip({{"share.json", climbs}, {"assets/../../evil.dll", "MZ"}}));
        check(names && !opened.ok() && has_code(opened.diagnostics(), "SHARE.UNSAFE"), "share.rejects_traversal");
    }

    {
        const std::string newer = R"({"format":2,"build":"EchoConstruct 9.9","kind":"kit","name":"k","recipe":"r","assets":[]})";
        const Result<ui::ShareFile> opened = ui::read_share_file(raw_zip({{"share.json", newer}}));
        check(!opened.ok() && has_code(opened.diagnostics(), "SHARE.NEWER") && opened.diagnostics().front().message.find("EchoConstruct 9.9") != std::string::npos,
              "share.newer_refused_naming_build");
    }

    {
        const fs::path project = scratch / "arena.ecproj";
        std::ofstream(project, std::ios::binary) << "project";
        ui::ImportSources existing(1);
        existing[0].name = "door";
        existing[0].origin.file = scratch / "door_source.obj";
        Result<ui::ShareImported> imported = ui::register_share_assets(project, existing, door_kit());
        const ui::ImportSources manifest = ui::read_import_sources(project);
        const auto added = std::ranges::find(manifest, std::string("door_2"), &ui::ImportSource::name);
        const bool unpacked = added != manifest.end() && fs::is_regular_file(added->origin.file, ec) &&
                              added->origin.file.parent_path() == project.parent_path() / "imports" / "door_2";
        check(imported.ok() && imported.value().imports == std::vector<std::string>{"door_2"} && unpacked &&
                  std::ranges::count(manifest, std::string("door"), &ui::ImportSource::name) == 1,
              "share.manifest_registered");
        check(imported.ok() && has_code(imported.value().notes, "SHARE.RENAMED") && has_code(imported.value().notes, "SHARE.BY_REFERENCE"),
              "share.renamed_and_by_reference_noted");
    }

    {
        // Audit B1: a name in somebody else's file is data. Whatever it is, nothing lands outside the folder meant for it
        // and nothing that was there changes. `home` has a neighbour, so a climb of one or more folders shows.
        const fs::path sandbox = fs::absolute(scratch / "hostile").lexically_normal(), home = sandbox / "a" / "b" / "map", shelf = sandbox / "a" / "b" / "kits";
        const std::string absolute = (sandbox / "absolute").make_preferred().string();
        const std::string names[] = {
            "../../../climbed", "..\\..\\..\\climbed", "..", ".", "x/../../y", absolute, "\\\\?\\" + absolute, "\\\\localhost\\" + absolute.substr(0, 1) + "$" + absolute.substr(2),
            absolute.substr(2), "door:stream","door::$DATA", "CON", "nul", "com1", "LPT9.obj", "aux.txt", "COM\xC2\xB9", "door.", "door ", "do\nor", "do\tor", "", "do*r", std::string(121, 'x'), std::string(4000, 'x')};
        write_text(home / "map.ecproj", "project");
        write_text(home / "imports" / "door" / "door.obj", "MINE");
        write_text(shelf / "frames.tsv", "MINE");
        write_text(shelf / "arena_tubes.tsv", "MINE");
        const std::string kit_text = read_text(kShippedKit);
        const auto files_in = [&] {
            std::vector<std::string> out;
            for (const auto& entry : fs::recursive_directory_iterator(sandbox)) out.push_back(path_utf8(entry.path()));
            std::ranges::sort(out);
            return out;
        };
        const std::vector<std::string> before = files_in();
        for (const std::string& name : names) {
            ui::ShareFile share = door_kit();
            share.assets[0].name = name;
            mcp::Json row = mcp::Json::object(), root = mcp::Json::object(), rows = mcp::Json::array();
            row.set("name", mcp::Json(name));
            row.set("entry", mcp::Json(std::string("assets/0/door.obj")));
            rows.push(std::move(row));
            root.set("format", mcp::Json(1.0));
            root.set("kind", mcp::Json(std::string("kit")));
            root.set("recipe", mcp::Json(kit_text));
            root.set("assets", std::move(rows));
            const Result<ui::ShareFile> model = ui::read_share_file(raw_zip({{"share.json", root.dump()}, {"assets/0/door.obj", "THEIRS"}}));
            const Result<ui::ShareImported> unpacked = ui::register_share_assets(home / "map.ecproj", {}, share);
            kits::Kit kit = door_kit().kit;
            kit.key = name;
            const Result<std::string> installed = ui::install_kit(shelf, kit);
            const bool refused = !model.ok() && !unpacked.ok() && !installed.ok();
            if (!refused || files_in() != before) check(false, ("share.hostile_name_stays_out: " + name.substr(0, 60)).c_str());
        }
        check(files_in() == before, "share.hostile_name_stays_out");

        Result<ui::ShareImported> added = ui::register_share_assets(home / "map.ecproj", {}, door_kit());
        kits::Kit kit = door_kit().kit;
        kit.key = "Arena_Tubes";
        const Result<std::string> second = ui::install_kit(shelf, kit);
        kit.key = "frames";
        const Result<std::string> table = ui::install_kit(shelf, kit);
        check(added.ok() && added.value().imports == std::vector<std::string>{"door_2"} && second.ok() && second.value() == "Arena_Tubes_2" && table.ok() &&
                  table.value() == "frames_2" && read_text(home / "imports" / "door" / "door.obj") == "MINE" && read_text(shelf / "frames.tsv") == "MINE" &&
                  read_text(shelf / "arena_tubes.tsv") == "MINE",
              "share.nothing_there_is_replaced");

        const fs::path linked = sandbox / "linked", target = sandbox / "target";
        fs::create_directories(linked, ec);
        fs::create_directories(target, ec);
        write_text(linked / "map.ecproj", "project");
        const std::string mklink = "mklink /J \"" + (linked / "imports").make_preferred().string() + "\" \"" + fs::path(target).make_preferred().string() + "\" >nul";
        const bool made = std::system(mklink.c_str()) == 0;
        check(made && !ui::register_share_assets(linked / "map.ecproj", {}, door_kit()).ok() && fs::is_empty(target, ec), "share.junction_not_followed");

        // The same rule for the sounds a map project lists: the editor copies, replaces and deletes those files.
        std::string listed = "emk2-sounds\t1\nbank\tseed\t7\t9\n";
        for (const auto& [name, file] : {std::pair<std::string, std::string>{"good", "sounds/good.wav"}, {"climbs", "sounds/../../../x.wav"}, {"drive", absolute}, {"stream", "sounds/a.wav:b"}})
            listed += name + "\t" + file + "\t0\t0\t10\t0\t1\t2\t3\t4\t5\n";
        write_text(home / "map.ecproj.sounds", listed);
        const ui::CustomSoundSet sounds = ui::read_custom_sounds(home / "map.ecproj");
        check(sounds.sounds.size() == 1 && sounds.sounds[0].name == "good", "sounds.hostile_file_left_out");
    }

    {
        // Files a sent project or model names. The folders are not there, so a look at them would only find nothing.
        const fs::path home = scratch / "hostile" / "a" / "b" / "map";
        const fs::path models = fs::absolute(home).parent_path() / "models";
        const fs::path chosen = models / "chosen.obj", unknown = models / "unknown.obj";
        note_chosen_files({&chosen, 1});
        const std::vector<std::string> outside{
            "\\\\echo-test.invalid\\share\\a.obj", "//echo-test.invalid/share/a.obj", "\\/echo-test.invalid/share/a.obj", "///echo-test.invalid/share/a.obj",
            "\\\\?\\UNC\\echo-test.invalid\\share\\a.obj", "\\??\\UNC\\echo-test.invalid\\share\\a.obj", "\\\\.\\pipe\\a", "file://echo-test.invalid/share/a.obj"};
        std::vector<std::string> named = outside;
        named.insert(named.end(), {"..\\a.obj", path_utf8(unknown), path_utf8(chosen)});
        std::string imports = "emk2-imports\t1\n", carried = "emk2-carried\t1\n";
        for (const std::string& file : named) {
            imports += "m" + std::to_string(imports.size()) + "\t1\tY\t1\t1\t0\t0\t1\t" + file + "\n";
            carried += "CThing\t0x1\t" + std::string(64, '0') + "\t8\t" + file + "\t\t\t\n";
        }
        write_text(home / "sent.ecproj.imports", imports);
        const ui::ImportSources sent_sources = ui::read_import_sources(home / "sent.ecproj");
        const auto kept_out = [&](const ui::ImportSource& s) { return s.origin.file.empty() && !s.origin.not_chosen.empty(); };
        check(std::ranges::none_of(outside, [](const std::string& file) { return is_local_reference(path_from_utf8(file)); }) &&
                  sent_sources.size() == named.size() && std::all_of(sent_sources.begin(), sent_sources.end() - 1, kept_out) && sent_sources.back().origin.file == chosen,
              "sent_project.reads_only_chosen_files");
        const Result<model::CarriedSet> level = persist::decode_carried(carried);
        check(level.has_value() && level.value().files.size() == named.size() && level.diagnostics().size() == named.size() - 1 &&
                  std::ranges::count_if(level.value().files, [](const model::CarriedFile& f) { return f.locator.starts_with("not-read/"); }) == static_cast<std::ptrdiff_t>(named.size() - 1),
              "sent_project.level_files_stay_inside");
        const Result<std::string> saved = level.has_value() ? persist::encode_carried(level.value()) : Result<std::string>();
        check(saved.has_value() && std::ranges::all_of(named, [&](const std::string& file) { return saved.value().find("\t" + file + "\t") != std::string::npos; }),
              "sent_project.save_keeps_the_names");

        // Damaged or hostile files that ended the editor.
        write_text(home / "torn.ecproj.imports", "emk2-imports\t1\nm\t1\tY\t1\t1\t0\t0\t1\ta\xFF.obj\n");
        const ui::ImportSources torn = ui::read_import_sources(home / "torn.ecproj");
        persist::JournaledCommand nested{"Compound", std::vector<u8>(8, 0)};
        const auto little = [](std::vector<u8>& out, u64 value, int bytes) {
            for (int i = 0; i < bytes; ++i) out.push_back(static_cast<u8>(value >> (8 * i)));
        };
        for (int level_down = 0; level_down < 1500; ++level_down) {
            std::vector<u8> outer(4, 0);   // no label
            little(outer, 1, 4);
            little(outer, nested.kind.size(), 4);
            outer.insert(outer.end(), nested.kind.begin(), nested.kind.end());
            little(outer, nested.payload.size(), 8);
            outer.insert(outer.end(), nested.payload.begin(), nested.payload.end());
            nested.payload = std::move(outer);
        }
        const auto refused = persist::rebind(nested);
        check(torn.size() == 1 && torn[0].origin.file.empty() && !refused.has_value() && refused.diagnostics().front().code == "PRJ.JOURNAL.BAD_PAYLOAD",
              "sent_project.damaged_files_are_refused");
    }

    {
        // The files a project names: its own folder and an older map of this PC need no question, the rest is one list.
        const fs::path home = fs::absolute(scratch) / "named" / "map", models = home.parent_path() / "models", project = home / "map.ecproj";
        for (const fs::path& file : {models / "a.obj", models / "b.obj", home / "beside.obj"}) write_text(file, "v");
        const std::string link = "mklink /J \"" + fs::path(home / "link").make_preferred().string() + "\" \"" + fs::path(models).make_preferred().string() + "\" >nul";
        const bool linked = std::system(link.c_str()) == 0;
        std::string imports = "emk2-imports\t1\n";
        for (const fs::path& file : {models / "a.obj", models / "b.obj", models / "a.obj", models / "gone.obj", home / "beside.obj", home / "link" / "a.obj",
                                     fs::path("//echo-test.invalid/share/a.obj")})
            imports += "m" + std::to_string(imports.size()) + "\t1\tY\t1\t1\t0\t0\t1\t" + path_utf8(file) + "\n";
        write_text(project, "a map");
        write_text(home / "map.ecproj.imports", imports);
        const auto read_now = [&] {
            const ui::ImportSources now = ui::read_import_sources(project);
            return std::ranges::count_if(now, [](const ui::ImportSource& s) { return !s.origin.file.empty(); });
        };
        const std::vector<fs::path> asked = ui::files_to_ask_about(project);
        check(linked && read_now() == 1 && asked == std::vector<fs::path>{home / "link" / "a.obj", models / "a.obj", models / "b.obj"},
              "named_files.one_list_without_network_missing_or_own_folder");
        note_earlier_projects({&project, 1});
        const bool own = read_now() == 6;   // all but the network one
        write_text(project, "a map sent later under the same name");
        check(own && read_now() == 1, "named_files.older_map_of_this_pc_needs_no_question");
        note_files_declined(project);
        check(ui::files_to_ask_about(project).empty(), "named_files.no_is_remembered");
    }

    {
        // Somebody else's script stays theirs through edits, copies and saves, until the user allows it here.
        const auto graph = [](std::string text) {
            script::AuthoredGraph g;
            g.comments.push_back({1, std::move(text)});
            return std::make_shared<const script::AuthoredGraph>(std::move(g));
        };
        const fs::path    sent = scratch / "scripts" / "sent.emk2", mine = scratch / "scripts" / "mine.emk2", kept = scratch / "scripts" / "kept.emk2";
        ui::EditorSession session;
        const auto        waiting = [&](const fs::path& project) { return session.open_project(project).ok() ? static_cast<int>(session.graphs()->count_by_others()) : -1; };
        fs::create_directories(sent.parent_path(), ec);
        bool ok = session.new_project("trust_test", "").ok();
        const std::vector<persist::ScriptGraphText> theirs{{"door", script::serialize(*graph("theirs"))}, {"lift", script::serialize(*graph("also theirs"))}};
        model::Document changed = session.document();
        changed.stock_graph_edits.push_back({0x08317e89cc3ae611ull, {{1, 0x1234, 0, 0}}});
        changed.script_const_edits.push_back({0x1122334455667788ull, "node_00ab", "speed", 7, {1, 2}});
        ok = ok && persist::save(changed, session.settings(), {}, model::CarriedSet{}, theirs, sent).ok();
        session.graphs()->set("own", graph("mine"));
        ok = ok && session.save_project(mine).ok();
        check(ok && waiting(mine) == 0 && waiting(sent) == 2 && !ui::refuse_scripts_by_others(session).ok(), "scripts.own_ones_never_wait");
        check(ui::scripts_by_others_text(session).starts_with("This map has 2 scripts by somebody else and changes 2 of the game's own scripts."),
              "scripts.changed_game_scripts_wait_too");

        session.graphs()->set("door", graph("theirs, edited"));
        session.graphs()->set("copy", session.graphs()->get("lift"));
        session.graphs()->set("own", graph("mine too"));
        ok = session.save_project(kept).ok();
        const int  after_save = waiting(kept);
        const bool game_waits = ui::scripts_by_others_text(session).find("changes 2 of the game's") != std::string::npos;
        ui::allow_scripts_by_others(session);
        check(ok && game_waits && after_save == 3 && ui::refuse_scripts_by_others(session).ok() && waiting(kept) == 0 && waiting(sent) == 1
                  && ui::scripts_by_others_text(session).starts_with("This map has 1 script by somebody else."),
              "scripts.saving_does_not_allow_them");
    }

    {
        // A prefab file is its rows alone: read back, they must name the same starter graph, steps and settings.
        std::string why;
        const ui::PrefabLibrary* library = ui::prefab_library(&why);
        const ui::Prefab* with_graph = nullptr;
        if (library != nullptr) {
            const auto it = std::ranges::find_if(library->prefabs, [](const ui::Prefab& p) { return !p.starter.empty(); });
            if (it != library->prefabs.end()) with_graph = &*it;
        }
        if (with_graph == nullptr) std::printf("       no prefab names a starter graph: %s\n", why.c_str());
        const fs::path out = scratch / "prefab.eckit";
        const Result<ui::ShareFile> exported = with_graph == nullptr ? Result<ui::ShareFile>() : ui::export_prefab_file(with_graph->key, out);
        if (with_graph != nullptr && !exported.ok()) print(exported.diagnostics());
        const std::string file = read_text(out);
        const Result<ui::ShareFile> reopened = ui::read_share_file(std::span(reinterpret_cast<const u8*>(file.data()), file.size()));
        const script::StarterLibrary* starters = ui::gamemode::mode_starter_library(nullptr);
        const Result<ui::PrefabLibrary> reread = reopened.ok() && starters != nullptr ? ui::parse_prefabs(reopened.value().recipe, *starters) : Result<ui::PrefabLibrary>();
        const bool same = with_graph != nullptr && reread.has_value() && reread.value().prefabs.size() == 1 && reread.value().problems.empty() &&
                          reread.value().prefabs[0].starter == with_graph->starter && reread.value().prefabs[0].steps == with_graph->steps &&
                          std::ranges::equal(reread.value().prefabs[0].args, with_graph->args, {}, &ui::PrefabArg::name, &ui::PrefabArg::name);
        check(exported.ok() && reopened.ok() && reopened.value().kind == ui::ShareKind::Prefab && reopened.value().assets.empty() && same,
              "share.prefab_roundtrip_keeps_references");
    }

    std::printf("%s share_files_tests: %d failure(s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
