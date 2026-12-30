// portable_paths_tests --scratch <dir> [--mutant absolute]
// Paths on a user's PC hold letters outside the ANSI code page (a profile folder named with U+0141 or CJK letters),
// and an install can be moved or replaced by a newer one in another folder. Checks the UTF-8 path
// helpers on such names, that the program's manifest makes narrow text mean the same, that an OBJ's file names are found
// however they are stored, and that the settings file lets a moved install find its own tables.
// --mutant absolute sets ECHO_SETTINGS_MUTANT, the settings' old whole-path behaviour: it must fail.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>

#include <echo/foundation/primitives.hpp>
#include <echo/importers/model_import.hpp>
#include <ui/settings_paths.hpp>

#include "scratch_guard.hpp"

namespace fs = std::filesystem;
using namespace echo;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

const std::wstring kName = L"\u0141ukasz_\u6D4B\u8BD5";
const std::string  kNameUtf8 = "\xC5\x81ukasz_\xE6\xB5\x8B\xE8\xAF\x95";

bool write_text(const fs::path& file, std::string_view text) {
    return fs_bytes::write_all_bytes(file, {reinterpret_cast<const u8*>(text.data()), text.size()}).ok();
}

std::string read_text(const fs::path& file) {
    const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    return bytes.ok() ? std::string(bytes.value().begin(), bytes.value().end()) : std::string("<unreadable>");
}

using Conversion = std::function<std::string(const fs::path&)>;

// The conversion's text, or nullopt when it threw.
std::optional<std::string> converted(const Conversion& convert, const fs::path& path) {
    try {
        return convert(path);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

void path_text(const fs::path& scratch, const Conversion& convert, const Conversion& convert_generic) {
    std::printf("path text: names outside the ANSI code page\n");
    const std::optional<std::string> name = converted(convert, fs::path(kName));
    check(name.has_value(), "a name holding U+0141 and CJK letters converts without throwing");
    check(name == kNameUtf8, "the name's text is its UTF-8 bytes");
    const std::optional<std::string> generic = converted(convert_generic, fs::path(L"top\\" + kName + L"\\file.tsv"));
    check(generic == "top/" + kNameUtf8 + "/file.tsv", "the generic text uses forward slashes and UTF-8");
    check(converted(convert, fs::path(L"\U0001F600")) == "\xF0\x9F\x98\x80", "a character beyond U+FFFF is one 4-byte sequence");

    const fs::path folder = scratch / kName;
    std::error_code ec;
    fs::create_directories(folder, ec);
    const fs::path file = folder / L"level_roster.tsv";
    const std::optional<std::string> text = converted(convert, file);
    check(text.has_value() && path_from_utf8(*text) == file, "the full path's text converts back to the same path");
    check(text.has_value() && write_text(path_from_utf8(*text), "rows") && read_text(file) == "rows",
          "a file named by that text is written and read back");

    check(path_utf8(fs::path(std::wstring(1, wchar_t(0xD800)))) == "\xEF\xBF\xBD", "an unpaired surrogate becomes U+FFFD");
    check(path_from_utf8("a\xC3") == fs::path(L"a\uFFFD"), "a truncated UTF-8 sequence becomes U+FFFD");
    check(path_from_utf8("\xC0\xAF") == fs::path(L"\uFFFD\uFFFD"), "an overlong UTF-8 sequence is not decoded");
    check(path_from_utf8("\xED\xA0\x80") == fs::path(L"\uFFFD\uFFFD\uFFFD"), "an encoded surrogate is not decoded");
    check(utf16_from_utf8(kNameUtf8) == kName, "UTF-8 text widens to the same UTF-16");
}

// Two installs side by side under a folder whose name is outside the code page: the first one wrote the
// settings, then the user unzipped a second one elsewhere (and later deleted the first).
void moved_install(const fs::path& scratch) {
    std::printf("settings: an install that moves keeps reading its own tables\n");
    const fs::path root = scratch / kName / L"installs";
    const fs::path old_install = root / L"EchoConstruct-0.1.0";
    const fs::path new_install = root / L"EchoConstruct-0.2.0";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(old_install, ec);
    fs::create_directories(new_install, ec);
    check(write_text(old_install / L"level_roster.tsv", "old") && write_text(new_install / L"level_roster.tsv", "new"),
          "both installs hold a level_roster.tsv");

    const std::string stored = ui::stored_setting_path(old_install / L"level_roster.tsv", old_install);
    check(stored == "level_roster.tsv", "a table inside the install is stored relative to it (stored: " + stored + ")");
    const fs::path moved = ui::restored_setting_path(stored, new_install, "level_roster.tsv");
    check(read_text(moved) == "new", "the moved install reads its own roster, not the old install's");
    check(ui::stored_setting_path(new_install / L"." / L"level_roster.tsv", new_install) == "level_roster.tsv",
          "another spelling of a path inside the install is stored relative too");

    const std::string legacy = path_utf8(old_install / L"level_roster.tsv");
    check(ui::restored_setting_path(legacy, new_install, "level_roster.tsv").empty(),
          "an older settings file's whole path into another install is re-resolved, not used");
    check(read_text(ui::restored_setting_path(path_utf8(new_install / L"level_roster.tsv"), new_install, "level_roster.tsv")) == "new",
          "an older settings file's whole path into this install still works");

    const fs::path own = root / L"mine" / L"my_roster.tsv";
    fs::create_directories(own.parent_path(), ec);
    check(write_text(own, "mine"), "a roster of the user's own outside both installs");
    const std::string own_stored = ui::stored_setting_path(own, new_install);
    check(path_from_utf8(own_stored) == own, "a file the user chose outside the install is stored whole");
    check(read_text(ui::restored_setting_path(own_stored, new_install, "level_roster.tsv")) == "mine", "and read back as it is");

    fs::remove_all(old_install, ec);
    check(ui::restored_setting_path(legacy, new_install, "level_roster.tsv").empty(), "a path into a deleted install is re-resolved");
    check(ui::restored_setting_path(stored, root / L"EchoConstruct-0.3.0", "level_roster.tsv").empty(),
          "a stored relative path that this install lacks is re-resolved");
}

// Material files named with u-umlaut in UTF-8 and in Windows-1252 (this case needs a PC with that code page).
void obj_file_names(const fs::path& scratch) {
    std::printf("import: an OBJ's material file is found in either encoding\n");
    const fs::path folder = scratch / kName;
    check(write_text(folder / L"gr\u00FCn.mtl", "newmtl Paint\nKd 0 1 0\n"), "the material file is written");
    for (const char* name : {"gr\xC3\xBCn.mtl", "gr\xFCn.mtl"}) {
        importers::ModelImportOptions options;
        options.file = folder / L"\u6D4B.obj";
        options.defer_lightmap_uv = true;
        write_text(options.file, "mtllib " + std::string(name) + "\nusemtl Paint\nv 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
        const Result<importers::ImportedModel> model = importers::import_model(options);
        bool missing = false;
        for (const Diagnostic& d : model.diagnostics()) missing = missing || d.code == "IMP.OBJ.MTL_MISSING";
        check(model.has_value() && !missing, name[2] == '\xC3' ? "named in UTF-8" : "named in the PC's code page");
    }
}

}  // namespace

int main(int argc, char** argv) {
    fs::path scratch;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--scratch" && i + 1 < argc) scratch = argv[++i];
        else if (arg == "--mutant" && i + 1 < argc) _putenv_s("ECHO_SETTINGS_MUTANT", argv[++i]);
    }
    if (scratch.empty()) {
        std::printf("usage: portable_paths_tests --scratch <dir> [--mutant absolute]\n");
        return 2;
    }
    std::error_code ec;
    if (!echo::test::claim_scratch(scratch)) return 2;
    path_text(scratch, [](const fs::path& p) { return path_utf8(p); }, [](const fs::path& p) { return generic_path_utf8(p); });
    // Without the manifest's code page this is the crash a folder named with U+0141 caused.
    path_text(scratch, [](const fs::path& p) { return p.string(); }, [](const fs::path& p) { return p.generic_string(); });
    obj_file_names(scratch);
    moved_install(scratch);
    std::printf("%s: %d failure(s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
