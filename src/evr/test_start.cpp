#include "evr_internal.hpp"

#include <windows.h>

#include <cstdlib>
#include <memory>

#include <yyjson.h>

#include <echo/evr/test_start.hpp>

namespace echo::evr {

using namespace detail;

namespace {

struct DocFree { void operator()(yyjson_doc* d) const { yyjson_doc_free(d); } };
struct MutDocFree { void operator()(yyjson_mut_doc* d) const { yyjson_mut_doc_free(d); } };
struct TextFree { void operator()(char* text) const { std::free(text); } };
using Doc = std::unique_ptr<yyjson_doc, DocFree>;
using MutDoc = std::unique_ptr<yyjson_mut_doc, MutDocFree>;

Doc parse_object(std::string_view json) {
    Doc doc(yyjson_read(json.data(), json.size(), 0));
    if (doc && !yyjson_is_obj(yyjson_doc_get_root(doc.get()))) doc.reset();
    return doc;
}

std::string to_text(yyjson_mut_doc* doc) {
    std::size_t length = 0;
    const std::unique_ptr<char, TextFree> text(yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, &length));
    return text ? std::string(text.get(), length) + "\n" : std::string();
}

bool dev_is_on(const Doc& config) { return yyjson_is_true(yyjson_obj_get(yyjson_doc_get_root(config.get()), "dev")); }

// `value` null takes the key out; everything else is kept, in its order.
std::string with_dev(const Doc& config, yyjson_val* value) {
    const MutDoc edited(yyjson_doc_mut_copy(config.get(), nullptr));
    yyjson_mut_doc* d = edited.get();
    yyjson_mut_val* root = yyjson_mut_doc_get_root(d);
    if (value != nullptr) yyjson_mut_obj_put(root, yyjson_mut_str(d, "dev"), yyjson_val_mut_copy(d, value));
    else yyjson_mut_obj_remove_key(root, "dev");
    return to_text(d);
}

struct Note {
    fs::path    bin;
    std::string dll_sha256;
    bool        made_local = false;       // plugins\local wasn't there
    bool        log_was_there = false;
    bool        changed_config = false;   // false: the player had "dev" on himself
    std::optional<std::string> config_before;   // nullopt: there was no config.json
    std::string config_after_sha256;
    std::uint64_t editor_pid = 0, editor_started = 0;   // who began it; Windows gives a pid out again, so its start counts too
};

// When the process started; 0 when none of that id runs.
std::uint64_t start_of_process(std::uint64_t pid) {
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) return 0;
    DWORD exit_code = 0;
    FILETIME start{}, unused{};
    const bool runs = GetExitCodeProcess(process, &exit_code) && exit_code == STILL_ACTIVE && GetProcessTimes(process, &start, &unused, &unused, &unused);
    CloseHandle(process);
    return runs ? (static_cast<std::uint64_t>(start.dwHighDateTime) << 32) | start.dwLowDateTime : 0;
}

// Another editor began this and still runs: it takes everything back itself, and may be about to start the game.
bool belongs_to_another_editor(const Note& note) {
    return note.editor_started != 0 && note.editor_pid != GetCurrentProcessId() && start_of_process(note.editor_pid) == note.editor_started;
}

constexpr std::string_view kNotePrefix = "test-start-";

fs::path note_path(const fs::path& bin, const Seams& seams) {
    const std::string folder = lowered(path_utf8(fs::absolute(bin).lexically_normal()));
    return seams.work_dir / (std::string(kNotePrefix) + sha256_bytes(folder).substr(0, 16) + ".json");
}

std::string note_text(const Note& note) {
    const MutDoc doc(yyjson_mut_doc_new(nullptr));
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, root);
    const std::string bin = path_utf8(note.bin);
    yyjson_mut_obj_add_strn(d, root, "bin", bin.data(), bin.size());
    yyjson_mut_obj_add_strn(d, root, "dll_sha256", note.dll_sha256.data(), note.dll_sha256.size());
    yyjson_mut_obj_add_bool(d, root, "made_local", note.made_local);
    yyjson_mut_obj_add_bool(d, root, "log_was_there", note.log_was_there);
    yyjson_mut_obj_add_bool(d, root, "changed_config", note.changed_config);
    if (note.config_before) yyjson_mut_obj_add_strn(d, root, "config_before", note.config_before->data(), note.config_before->size());
    yyjson_mut_obj_add_strn(d, root, "config_after_sha256", note.config_after_sha256.data(), note.config_after_sha256.size());
    yyjson_mut_obj_add_uint(d, root, "editor_pid", note.editor_pid);
    yyjson_mut_obj_add_uint(d, root, "editor_started", note.editor_started);
    return to_text(d);
}

std::optional<Note> read_note(const fs::path& path) {
    const Doc doc = parse_object(read_file(path, 4 * kMaxManifestBytes).value_or(""));
    if (!doc) return std::nullopt;
    yyjson_val* root = yyjson_doc_get_root(doc.get());
    const auto text = [&](const char* key) -> std::optional<std::string> {
        yyjson_val* v = yyjson_obj_get(root, key);
        if (!yyjson_is_str(v)) return std::nullopt;
        return std::string(yyjson_get_str(v), yyjson_get_len(v));
    };
    const auto bin = text("bin"), dll = text("dll_sha256");
    if (!bin || !dll) return std::nullopt;
    Note note;
    note.bin = path_from_utf8(*bin);
    note.dll_sha256 = *dll;
    note.made_local = yyjson_is_true(yyjson_obj_get(root, "made_local"));
    note.log_was_there = yyjson_is_true(yyjson_obj_get(root, "log_was_there"));
    note.changed_config = yyjson_is_true(yyjson_obj_get(root, "changed_config"));
    note.config_before = text("config_before");
    note.config_after_sha256 = text("config_after_sha256").value_or("");
    note.editor_pid = yyjson_get_uint(yyjson_obj_get(root, "editor_pid"));
    note.editor_started = yyjson_get_uint(yyjson_obj_get(root, "editor_started"));
    return note;
}

bool there(const fs::path& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

fs::path local_dir(const fs::path& bin) { return plugins_dir(bin) / L"local"; }
fs::path config_file(const fs::path& bin) { return plugins_dir(bin) / L"config.json"; }

Problem remove_ours(const fs::path& path) {
    return !there(path) || delete_file(path) ? Problem{} : problem(Reason::WriteFailed, path);
}

Problem runtime_ready(const fs::path& bin, const Seams& seams) {
    const Installed found = inspect(bin, false, seams);
    switch (found.state) {
        case State::Ready: return {};
        case State::OldRuntime:
        case State::Both: return problem(Reason::NevrPresent, bin);
        case State::ForeignHid: return problem(Reason::ForeignHidDll, bin / kLoaderDll);
        case State::Damaged: return problem(Reason::RuntimeDamaged, found.fault_files.empty() ? std::string() : found.fault_files.front());
        case State::OwnBuild: return problem(Reason::OwnBuildNotAccepted, found.release_dir);
        case State::None: break;
    }
    return problem(Reason::NotInstalled, bin);
}

std::optional<std::string> other_plugin(const fs::path& bin) {
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(local_dir(bin), ec)) {
        const fs::path name = entry.path().filename();
        if (lowered(path_utf8(name.extension())) == ".dll" && _wcsicmp(name.c_str(), kTestStartDll.data()) != 0) return path_utf8(name);
    }
    return std::nullopt;
}

// The config as it was. When something else changed the file since, only our key goes back to what it was.
Problem restore_config(const Note& note) {
    const fs::path path = config_file(note.bin);
    if (!note.changed_config || !there(path)) return {};
    const auto now = read_file(path, kMaxManifestBytes);
    if (!now) return problem(Reason::WriteFailed, path);
    if (sha256_bytes(*now) == note.config_after_sha256) return note.config_before ? write_file(path, *note.config_before) : remove_ours(path);

    const Doc config = parse_object(*now);
    if (!config) return problem(Reason::BadConfig, path);
    if (!dev_is_on(config)) return {};
    const Doc before = parse_object(note.config_before.value_or("{}"));
    return write_file(path, with_dev(config, before ? yyjson_obj_get(yyjson_doc_get_root(before.get()), "dev") : nullptr));
}

Problem put_back(const fs::path& note_file, const Seams& seams) {
    if (!there(note_file)) return {};
    const std::optional<Note> note = read_note(note_file);
    if (!note) return problem(Reason::Malformed, note_file);
    if (seams.game_running() || belongs_to_another_editor(*note)) return problem(Reason::GameRunning, note->bin);
    if (!there(note->bin)) return problem(Reason::NotAGameFolder, note->bin);   // a drive that is off: the note stays

    seams.before_write();
    if (Problem config = restore_config(*note); !config.ok()) return config;
    seams.before_write();
    const fs::path local = local_dir(note->bin), dll = local / kTestStartDll;
    if (there(dll) && sha256_file(dll) == note->dll_sha256) {
        if (Problem kept = remove_ours(dll); !kept.ok()) return kept;
    }
    for (const fs::path& half_written : {temporary_name(dll), temporary_name(config_file(note->bin))}) {
        if (Problem kept = remove_ours(half_written); !kept.ok()) return kept;
    }
    if (!note->log_was_there) {
        if (Problem kept = remove_ours(local / kTestStartLog); !kept.ok()) return kept;
    }
    if (note->made_local) RemoveDirectoryW(local.c_str());   // only when it is empty
    seams.before_write();
    return remove_ours(note_file);
}

}  // namespace

Problem mend_test_start(const fs::path& bin, const fs::path& our_dll, const Seams& given) {
    const Seams seams = with_defaults(given);
    const fs::path note_file = note_path(bin, seams);
    fs::path aside = note_file;   // where earlier editors kept a damaged note, which holds a copy of config.json
    aside += L".damaged";
    if (Problem kept = remove_ours(aside); !kept.ok()) return kept;
    if (!there(note_file) || read_note(note_file)) return {};
    if (!read_file(note_file, 4 * kMaxManifestBytes)) return problem(Reason::WriteFailed, note_file);   // in use, not damaged
    if (seams.game_running()) return problem(Reason::GameRunning, bin);
    if (!there(bin)) return problem(Reason::NotAGameFolder, bin);

    const fs::path dll = local_dir(bin) / kTestStartDll, config_path = config_file(bin);
    const std::string ours = sha256_file(our_dll);
    if (!ours.empty() && sha256_file(dll) == ours) {
        if (Problem kept = remove_ours(dll); !kept.ok()) return kept;
    }
    // Whose "dev" it is can't be told any more. A plugin of the player's needs it; without one it does nothing.
    if (there(config_path) && !other_plugin(bin)) {
        const Doc config = parse_object(read_file(config_path, kMaxManifestBytes).value_or(""));
        if (config && dev_is_on(config)) {
            if (Problem kept = write_file(config_path, with_dev(config, nullptr)); !kept.ok()) return kept;
        }
    }
    return remove_ours(note_file);
}

bool game_is_running(const Seams& seams) { return with_defaults(seams).game_running(); }

fs::path test_start_log(const fs::path& bin) { return local_dir(bin) / kTestStartLog; }

Problem begin_test_start(const fs::path& bin, const fs::path& our_dll, const Seams& given) {
    const Seams seams = with_defaults(given);
    if (seams.game_running()) return problem(Reason::GameRunning, bin);
    if (seams.work_dir.empty()) return problem(Reason::WriteFailed, seams.work_dir);
    const fs::path note_file = note_path(bin, seams);
    if (Problem damaged = mend_test_start(bin, our_dll, seams); !damaged.ok()) return damaged;
    if (Problem earlier = put_back(note_file, seams); !earlier.ok()) return earlier;
    if (Problem runtime = runtime_ready(bin, seams); !runtime.ok()) return runtime;

    const fs::path local = local_dir(bin), dll = local / kTestStartDll, config_path = config_file(bin);
    for (const fs::path& dir : {plugins_dir(bin), local}) {
        if (is_link(dir)) return problem(Reason::LinkedFolder, dir);
    }
    Note note{fs::absolute(bin), sha256_file(our_dll)};
    if (note.dll_sha256.empty()) return problem(Reason::BadMapLoader, our_dll);
    if (there(dll) && sha256_file(dll) != note.dll_sha256) return problem(Reason::NameTaken, dll);
    note.editor_pid = GetCurrentProcessId();
    note.editor_started = start_of_process(note.editor_pid);
    note.made_local = !there(local);
    note.log_was_there = there(local / kTestStartLog);

    if (there(config_path)) {
        note.config_before = read_file(config_path, kMaxManifestBytes);
        if (!note.config_before) return problem(Reason::BadConfig, config_path);
    }
    const Doc config = parse_object(note.config_before.value_or("{}"));
    if (!config) return problem(Reason::BadConfig, config_path);
    std::string config_after;
    if (!dev_is_on(config)) {
        if (const auto other = other_plugin(bin)) return problem(Reason::OtherPlugins, *other);
        const Doc on = parse_object("{\"dev\": true}");
        config_after = with_dev(config, yyjson_obj_get(yyjson_doc_get_root(on.get()), "dev"));
        note.changed_config = true;
        note.config_after_sha256 = sha256_bytes(config_after);
    }

    seams.before_write();
    Problem failed = write_file(note_file, note_text(note));
    if (failed.ok()) {
        seams.before_write();
        failed = copy_checked(our_dll, dll, note.dll_sha256);
    }
    if (failed.ok() && note.changed_config) {
        seams.before_write();
        failed = write_file(config_path, config_after);
    }
    if (!failed.ok()) put_back(note_file, seams);   // a note that is still there afterwards is finished by the next call
    return failed;
}

Problem end_test_start(const fs::path& bin, const Seams& given) {
    const Seams seams = with_defaults(given);
    return seams.work_dir.empty() ? Problem{} : put_back(note_path(bin, seams), seams);
}

static std::vector<fs::path> all_notes(const Seams& seams) {
    std::vector<fs::path> notes;
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(seams.work_dir, ec)) {
        const std::string name = path_utf8(entry.path().filename());
        if (name.starts_with(kNotePrefix) && name.ends_with(".json")) notes.push_back(entry.path());
    }
    return notes;
}

std::vector<fs::path> left_over_test_starts(const Seams& given) {
    std::vector<fs::path> bins;
    for (const fs::path& file : all_notes(with_defaults(given))) {
        const std::optional<Note> note = read_note(file);
        if (note && !belongs_to_another_editor(*note)) bins.push_back(note->bin);
    }
    return bins;
}

Problem end_left_over_test_starts(const Seams& given) {
    const Seams seams = with_defaults(given);
    Problem first;
    for (const fs::path& note : all_notes(seams)) {
        if (Problem kept = put_back(note, seams); first.ok()) first = std::move(kept);
    }
    return first;
}

}  // namespace echo::evr
