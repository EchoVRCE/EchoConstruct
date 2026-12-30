// versions_tests <scratch> [--version-mutant restore-no-backup|export-no-dedup|skip-write]: W4-SHARE's persist::versions. A
// version holds exactly what the writer wrote, a restore keeps the current work first, an export version equal to
// the newest is not kept, a failed write lists nothing, and a never-saved project is refused.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#include <echo/persistence/versions.hpp>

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

std::string read_text(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_text(const fs::path& file, std::string_view text) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
}

persist::ProjectWriter writer_of(std::string text) {
    return [text](const fs::path& file) {
        write_text(file, text);
        write_text(fs::path(file) += ".rules", "rules of " + text);
        return Status{};
    };
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: versions_tests <scratch> [--version-mutant restore-no-backup|export-no-dedup|skip-write]\n");
        return 2;
    }
    const fs::path scratch = argv[1];
    for (int i = 2; i + 1 < argc; ++i) {
        if (std::string_view(argv[i]) != "--version-mutant") continue;
        const std::string_view arm = argv[i + 1];
        persist::g_mutant_restore_no_backup = arm == "restore-no-backup";
        persist::g_mutant_export_no_dedup = arm == "export-no-dedup";
        persist::g_mutant_skip_version_write = arm == "skip-write";
    }
    std::error_code ec;
    if (!echo::test::claim_scratch(scratch)) return 2;
    const fs::path project = scratch / "arena.ecproj";
    write_text(project, "saved project");

    {
        Result<persist::VersionInfo> saved = persist::save_version(project, "Door test 1!", persist::VersionKind::Manual, writer_of("state A"));
        check(saved.ok(), "version.save");
        check(saved.ok() && fs::is_regular_file(saved.value().file) && read_text(saved.value().file) == "state A",
              "version.save_keeps_file (Save version succeeds only with the version file on disk)");
        if (saved.ok()) {
            const persist::VersionInfo& v = saved.value();
            check(read_text(v.file) == "state A" && read_text(fs::path(v.file) += ".rules") == "rules of state A", "version.roundtrip_bytes");
            check(v.file.parent_path() == persist::versions_dir(project) && path_utf8(v.file.filename()).find("door-test-1") != std::string::npos &&
                      v.file.extension() == ".ecproj",
                  "version.named_in_versions_dir");
            const auto listed = persist::list_versions(project);
            check(listed.size() == 1 && listed.front().label == "Door test 1!" && listed.front().kind == persist::VersionKind::Manual &&
                      listed.front().bytes == v.bytes && v.bytes > 0,
                  "version.listed_with_note");
        }
        Result<persist::VersionInfo> again = persist::save_version(project, "Door test 1!", persist::VersionKind::Manual, writer_of("state B"));
        check(again.ok() && saved.ok() && again.value().file != saved.value().file && read_text(saved.value().file) == "state A",
              "version.slug_collision_kept_both");
    }

    {
        const std::size_t before = persist::list_versions(project).size();
        const persist::ProjectWriter writes_nothing = [](const fs::path&) { return Status{}; };
        Result<persist::VersionInfo> unwritten = persist::save_version(project, "nothing", persist::VersionKind::Manual, writes_nothing);
        check(!unwritten.ok() && persist::list_versions(project).size() == before,
              "version.unwritten_refused (a writer that reports success but writes no file is refused, and nothing is listed)");
    }

    {
        const std::size_t before = persist::list_versions(project).size();
        const persist::ProjectWriter refuses = [](const fs::path& file) {
            write_text(file, "half");
            return Status(std::vector{Diagnostic{Severity::Blocking, "TEST.FULL", "disk full", path_utf8(file), {}}});
        };
        Result<persist::VersionInfo> failed = persist::save_version(project, "full disk", persist::VersionKind::Manual, refuses);
        const bool names_path = !failed.ok() && !failed.diagnostics().empty() &&
                                failed.diagnostics().front().message.find(path_utf8(persist::versions_dir(project))) != std::string::npos;
        check(names_path && persist::list_versions(project).size() == before, "version.failed_write_unlisted");
        check(!persist::save_version({}, "x", persist::VersionKind::Manual, writer_of("y")).ok(), "version.unsaved_refused");
    }

    // Nothing is listed when no save above kept its file (--version-mutant skip-write).
    if (const auto listed = persist::list_versions(project); check(!listed.empty(), "version.restore_has_a_version")) {
        const fs::path target = listed.back().file;   // the oldest: "state A"
        bool backup_first = false;
        fs::path opened;
        const Status restored = persist::restore_version(project, target, writer_of("current work"), [&](const fs::path& v) {
            for (const persist::VersionInfo& info : persist::list_versions(project)) {
                if (info.kind == persist::VersionKind::BeforeRestore && read_text(info.file) == "current work") backup_first = true;
            }
            opened = v;
            return Status{};
        });
        check(restored.ok() && opened == target && backup_first, "version.restore_saves_first");

        bool opened_after_failed_backup = false;
        const persist::ProjectWriter refuses = [](const fs::path&) {
            return Status(std::vector{Diagnostic{Severity::Blocking, "TEST.FULL", "disk full", {}, {}}});
        };
        const Status refused = persist::restore_version(project, target, refuses, [&](const fs::path&) {
            opened_after_failed_backup = true;
            return Status{};
        });
        if (!persist::g_mutant_restore_no_backup) check(!refused.ok() && !opened_after_failed_backup, "version.restore_refused_without_backup");

        // Every restore keeps the work first, not only the first one: a second restore adds a second "Before restore".
        const auto backups_of = [&](std::string_view text) {
            int n = 0;
            for (const persist::VersionInfo& info : persist::list_versions(project)) {
                if (info.kind == persist::VersionKind::BeforeRestore && info.label == persist::kBeforeRestoreLabel && read_text(info.file) == text) ++n;
            }
            return n;
        };
        const int before_again = backups_of("work after the restore");
        bool kept_before_open = false;
        const Status again = persist::restore_version(project, target, writer_of("work after the restore"), [&](const fs::path&) {
            kept_before_open = backups_of("work after the restore") == before_again + 1;
            return Status{};
        });
        check(again.ok() && kept_before_open && backups_of("current work") == 1 && std::string_view(persist::kBeforeRestoreLabel) == "Before restore",
              "version.restore_always_backs_up");
    }

    {
        const std::size_t kept_forever = persist::list_versions(project).size();   // the manual and "Before restore" versions above
        Result<std::optional<persist::VersionInfo>> first = persist::save_export_version(project, writer_of("exported 1"));
        Result<std::optional<persist::VersionInfo>> same = persist::save_export_version(project, writer_of("exported 1"));
        Result<std::optional<persist::VersionInfo>> next = persist::save_export_version(project, writer_of("exported 2"));
        check(first.ok() && first.value().has_value() && same.ok() && !same.value().has_value() && next.ok() && next.value().has_value(),
              "version.export_dedup");
        for (int i = 3; i < 30; ++i) (void)persist::save_export_version(project, writer_of("exported " + std::to_string(i)));
        std::size_t exports = 0, manual = 0;
        for (const persist::VersionInfo& v : persist::list_versions(project)) {
            if (v.kind == persist::VersionKind::Export) ++exports;
            else ++manual;
        }
        check(exports == persist::kKeptExportVersions && kept_forever == 4 && manual == kept_forever, "version.export_pruned_manual_kept");
    }

    std::printf("%s versions_tests: %d failure(s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
