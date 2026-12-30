// save_safety_tests <scratch> [--kills <n>] [--picked-wav: that case alone]: what a user made is never gone without him having said so. One case per way
// SAVE-AUDIT found to lose work: what the autosave carries, two maps in one folder, files another program holds, a save that
// can't finish or is killed, kept autosaves, a second editor, versions, the older original, linked folders, and autosaves a
// crash left.
#include "test_paths.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <echo/foundation/app_data.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/distribution/play.hpp>
#include <echo/persistence/level_data.hpp>
#include <echo/persistence/project.hpp>
#include <echo/persistence/versions.hpp>
#include <ui/agent_keys_sidecar.hpp>
#include <ui/controller.hpp>
#include <ui/custom_sounds.hpp>
#include <ui/map_files.hpp>
#include <ui/project_parts.hpp>
#include <ui/project_sidecars.hpp>
#include <ui/prop_favourites.hpp>
#include <ui/rulers.hpp>
#include <ui/scene_groups.hpp>
#include <ui/sound_banks.hpp>
#include <ui/user_templates.hpp>
#include <ui/v02_copy.hpp>

#include "scratch_guard.hpp"

namespace fs = std::filesystem;
using namespace echo;

namespace {

int g_failed = 0;

bool check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failed;
    return ok;
}

bool done(const Status& status, const std::string& what) {
    if (!status.ok())
        for (const Diagnostic& d : status.diagnostics()) std::printf("     %s %s\n", d.code.c_str(), d.message.c_str());
    return check(status.ok(), what);
}

std::string text_of(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_text(const fs::path& file, std::string_view text) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
}

fs::path part(const fs::path& project, std::string_view suffix) { return fs::path(project) += suffix; }

fs::path fresh(const fs::path& scratch, const char* name) {
    std::error_code ec;
    fs::remove_all(scratch / name, ec);
    fs::create_directories(scratch / name, ec);
    return scratch / name;
}

// Another program that holds a file: nobody else may read, write or replace it.
class Holder {
public:
    explicit Holder(const fs::path& file) : handle_(::CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr)) {}
    ~Holder() { ::CloseHandle(handle_); }
    Holder(const Holder&) = delete;
    Holder& operator=(const Holder&) = delete;

private:
    HANDLE handle_;
};

ui::CustomSoundSet one_sound(const char* name) {
    ui::CustomSoundSet set;
    set.bank_seed = "map_sounds";
    set.bank_id = 7;
    set.bank_name = 9;
    ui::CustomSound sound;
    sound.name = name;
    sound.file = std::string("sounds/") + name + ".wav";
    sound.ids = {11, 12, 13, 14, 15};
    set.sounds.push_back(std::move(sound));
    return set;
}

bool set_mode_name(ui::EditorController& c, const std::string& name, u32 team_size = 5) {
    model::mode::ModeSpec mode = c.session().mode_spec();
    mode.name = name;
    mode.team_size = team_size;
    return c.set_mode(std::move(mode), std::nullopt, "Game mode").ok();
}

bool make_map(const fs::path& project) {
    ui::EditorController c;
    return c.new_project("emk2_save_test", "").ok() && c.save_project(project).ok();
}

// A saved map with every part a save writes that can be made without the game's data.
bool make_full_map(const fs::path& project) {
    if (!make_map(project)) return false;
    ui::ImportSource model;
    model.name = "chair";
    model.origin.file = project.parent_path() / "chair.obj";
    model.meshes = {21};
    write_text(project.parent_path() / "sounds" / "horn.wav", "horn of this map");
    const bool written = ui::write_project_labels(project, {{0x1234, "Red door"}}) && ui::write_custom_sounds(project, one_sound("horn"))
                         && ui::write_import_sources(project, {model})
                         && ui::write_file_edits(ui::session_sidecar_path(project, ".files"), {{31, {"a/b.json", "{}"}}})
                         && ui::write_material_ledger(project, {{41, 42, "Old gold", true}});
    ui::EditorController c;
    return written && c.open_project(project).ok() && set_mode_name(c, "capture_the_disc") && c.save_project(project).ok();
}

std::set<std::string> parts_beside(const fs::path& project) {
    std::set<std::string> found;
    std::error_code       ec;
    for (const ui::ProjectPart& p : ui::project_parts())
        if (p.place == ui::PartPlace::Beside && p.with_save && fs::exists(part(project, p.name), ec)) found.emplace(p.name);
    return found;
}

std::string different_parts(const fs::path& a, const fs::path& b) {
    std::string out;
    for (const ui::ProjectPart& p : ui::project_parts())
        if (p.place == ui::PartPlace::Beside && p.with_save && text_of(part(a, p.name)) != text_of(part(b, p.name))) out += std::string(p.name) + " ";
    return out;
}

// Files an earlier save may have left there. Whatever writes a map deals with every part: a part it forgets stays stale.
void leave_stale_parts(const fs::path& project) {
    for (const ui::ProjectPart& p : ui::project_parts())
        if (p.place == ui::PartPlace::Beside && p.with_save) write_text(part(project, p.name), "stale");
}

std::string stale_parts(const fs::path& project) {
    std::string out;
    for (const ui::ProjectPart& p : ui::project_parts())
        if (p.place == ui::PartPlace::Beside && p.with_save && text_of(part(project, p.name)) == "stale") out += std::string(p.name) + " ";
    return out;
}

// 1: Save, autosave, Save as and recovery carry the same parts. A never-saved map's rulers come back too.
void every_way_carries_every_part(const fs::path& scratch) {
    ui::install_agent_keys_sidecar({[](const ui::EditorController&) { return std::string("keys"); }, nullptr});
    const fs::path dir = fresh(scratch, "parts"), map = dir / "arena.emk2", copy = dir / "copy" / "copy.emk2";
    if (!check(make_full_map(map), "1 a map with all its parts is saved")) return;
    const std::set<std::string> saved = parts_beside(map);
    check(saved.size() == 7, "1 the map has its mode, files, sounds, models, material list, names and agent keys beside it (" + std::to_string(saved.size()) + ")");
    const fs::path autosave = persist::autosave_path_for(map);
    {
        ui::EditorController c;
        done(c.open_project(map), "1 it opens");
        c.session().set_map_name("edited");
        leave_stale_parts(autosave);
        leave_stale_parts(copy);
        done(c.autosave(), "1 it autosaves");
        check(stale_parts(autosave).empty(), "1 the autosave deals with every part; forgotten: " + stale_parts(autosave));
        check(different_parts(map, autosave).empty(), "1 the autosave holds what the save holds; different: " + different_parts(map, autosave));
        done(c.save_project(copy), "1 Save as");
        check(stale_parts(copy).empty(), "1 Save as deals with every part; forgotten: " + stale_parts(copy));
        check(different_parts(map, copy).empty(), "1 Save as holds it too; different: " + different_parts(map, copy));
        check(!fs::exists(autosave) || text_of(map) != text_of(copy), "1 Save as leaves the first map alone");
    }
    const fs::path before = dir / "before";
    fs::create_directories(before);
    for (const std::string& p : saved) fs::copy_file(part(map, p), before / ("arena.emk2" + p));
    {
        ui::EditorController c;
        c.new_project("emk2_save_test", "");
        c.save_project(dir / "other" / "other.emk2");
        done(c.recover_autosave(autosave, map), "1 after a crash the autosave opens");
        set_mode_name(c, "changed after the crash");
        c.undo();
        check(c.session().dirty(), "1 undoing what was done since then leaves it unsaved, so the autosave stays");
        done(c.save_project(map), "1 and is saved");
    }
    check(different_parts(before / "arena.emk2", map).empty(), "1 nothing of the map is lost; different: " + different_parts(before / "arena.emk2", map));

    const fs::path untitled = dir / "never_saved.emk2";
    ui::EditorController c;
    c.new_project("emk2_save_test", "");
    ui::keep_ruler(c, {0, 0, 0}, {1, 0, 0}, "Goal width");
    done(c.autosave(untitled), "1 a never-saved map autosaves");
    c.close();
    done(c.recover_autosave(persist::autosave_path_for(untitled), {}), "1 and opens again");
    check(ui::rulers(c).rulers.size() == 1, "1 with its ruler");
    ui::install_agent_keys_sidecar({});
}

void let_sounds_import(ui::EditorController& c) {
    ui::SoundEvent hum;
    hum.id = 0x0da43843u;
    hum.name = "mp_lobby_hum";
    hum.bank = "mp_lobby";
    if (Result<ui::SoundEventCatalog> stock = ui::SoundEventCatalog::from_events({hum}); stock.has_value()) ui::install_sound_events(stock.value());
    c.session().set_corpus(test::corpus_dir());
}

std::vector<u8> short_wav() {
    std::vector<u8> pcm(44 + 200);
    const auto      put = [&pcm](std::size_t at, u32 v, int n) { for (int i = 0; i < n; ++i) pcm[at + static_cast<std::size_t>(i)] = static_cast<u8>(v >> (8 * i)); };
    std::ranges::copy(std::string_view("RIFF    WAVEfmt "), pcm.begin());
    std::ranges::copy(std::string_view("data"), pcm.begin() + 36);
    put(4, 236, 4), put(16, 16, 4), put(20, 1, 2), put(22, 1, 2), put(24, 22050, 4), put(28, 44100, 4), put(32, 2, 2), put(34, 16, 2), put(40, 200, 4);
    return pcm;
}

// 2 and 3: a sound two maps share survives being deleted in one, and an import never replaces the other's of that name.
void maps_of_one_folder_keep_their_sounds(const fs::path& scratch) {
    const fs::path dir = fresh(scratch, "one_folder"), first = dir / "arena.emk2", second = dir / "dyson.emk2", wav = dir / "sounds" / "horn.wav";
    if (!check(make_full_map(first) && make_full_map(second), "2 two maps in one folder use the same sound")) return;
    ui::EditorController c;
    done(c.open_project(second), "2 the second opens");
    check(c.delete_custom_sound("horn").has_value() && c.save_project(second).ok(), "2 the sound is deleted there and saved");
    check(text_of(wav) == "horn of this map", "2 the first map still has its sound");

    let_sounds_import(c);
    const std::vector<u8> pcm = short_wav();
    const fs::path mine = dir / "new" / "horn.wav";
    fs::create_directories(mine.parent_path());
    (void)fs_bytes::write_all_bytes(mine, pcm);
    const Result<const ui::CustomSound*> imported = c.import_custom_sound(mine, "horn");
    if (!imported.has_value()) std::printf("     %s\n", imported.diagnostics().front().message.c_str());
    check(imported.has_value() && text_of(wav) == "horn of this map", "3 importing another horn leaves the first map's as it is");
    check(imported.has_value() && fs::file_size(c.session().custom_sounds().wav_path(*imported.value())) == pcm.size(), "3 and the new one is there under a name of its own");
}

// 3b: a WAV picked from the map's own sounds folder stays the user's; deleting the sound removes only the editor's copy.
void a_picked_wav_stays_the_users(const fs::path& scratch) {
    const fs::path dir = fresh(scratch, "picked_wav"), map = dir / "arena.emk2", original = dir / "sounds" / "boom.wav";
    if (!check(make_map(map), "3b a map is saved")) return;
    fs::create_directories(original.parent_path());
    (void)fs_bytes::write_all_bytes(original, short_wav());
    ui::EditorController c;
    done(c.open_project(map), "3b it opens");
    let_sounds_import(c);
    const auto import_as_boom = [&c](const fs::path& wav) {
        const Result<const ui::CustomSound*> imported = c.import_custom_sound(wav, "boom");
        if (!imported.has_value()) std::printf("     %s\n", imported.diagnostics().front().message.c_str());
        return imported.has_value() ? c.session().custom_sounds().wav_path(*imported.value()) : fs::path{};
    };
    const fs::path copy = import_as_boom(dir / "SOUNDS" / "Boom.WAV");
    if (!check(fs::exists(copy), "3b the user's WAV in the sounds folder is imported")) return;
    check(c.delete_custom_sound("boom").has_value() && import_as_boom(copy) == copy, "3b a deleted sound's copy is taken back before the save");
    check(c.delete_custom_sound("boom").has_value() && c.save_project(map).ok(), "3b the sound is deleted and the map saved");
    check(fs::exists(original), "3b the user's WAV is still there");
    check(!fs::exists(copy), "3b the editor's copy is gone");
}

// 4: a part another program holds is not an empty part.
void a_held_part_is_not_an_empty_one(const fs::path& scratch) {
    const fs::path map = fresh(scratch, "held") / "arena.emk2";
    if (!check(make_full_map(map), "4 a map is saved")) return;
    const std::string names = text_of(part(map, ".labels"));
    ui::EditorController c;
    bool                 opened = false;
    {
        const Holder holder(part(map, ".labels"));
        opened = c.open_project(map).ok();
    }
    if (opened) {
        c.session().set_map_name("edited");
        (void)c.save_project(map);
    }
    check(!names.empty() && text_of(part(map, ".labels")) == names, "4 its names are still there after another program held them during the opening");
    done(c.open_project(map), "4 it opens once the file is free");
}

// 5: a save that can't write every part is no save. A path too long for them is refused before anything is written.
void a_save_counts_when_all_is_written(const fs::path& scratch) {
    const fs::path dir = fresh(scratch, "all_or_nothing"), map = dir / "arena.emk2";
    if (!check(make_full_map(map), "5 a map is saved")) return;
    ui::EditorController c;
    (void)c.open_project(map);
    set_mode_name(c, "capture_the_disc", 3);
    c.session().set_map_name("edited");
    done(c.autosave(), "5 it is edited and autosaved");
    const std::string before = text_of(map);
    {
        const Holder holder(part(map, ".mode"));
        check(!c.save_project(map).ok(), "5 a save that can't replace the game mode says so");
        check(c.session().dirty() && fs::exists(persist::autosave_path_for(map)), "5 the map stays unsaved and keeps its autosave");
        check(text_of(map) == before, "5 and the last save is still whole");
    }
    done(c.save_project(map), "5 the next save works");
    check(!c.session().dirty() && !fs::exists(persist::autosave_path_for(map)), "5 and ends the autosave");
    const fs::path deep = dir / std::string(255 - dir.wstring().size() - 60, 'd') / (std::string(50, 'n') + ".emk2");
    check(!c.save_project(deep).ok() && !fs::exists(deep.parent_path()), "5 a place whose path is too long for the parts is refused, and nothing is left there");

    const fs::path     unlisted = fresh(scratch, "unlisted") / "map.emk2";
    const std::wstring folder = L"icacls \"" + unlisted.parent_path().wstring() + L"\" ";
    if (!check(make_map(unlisted) && c.open_project(unlisted).ok() && set_mode_name(c, "Changed"), "5 a map is open and changed")) return;
    const std::string saved = text_of(unlisted);
    check(_wsystem((folder + L"/deny *S-1-1-0:(RD) >nul").c_str()) == 0, "5 its folder no longer lets anybody list its files");
    check(!c.save_project(unlisted).ok() && c.session().dirty(), "5 a save there says it failed, and the map stays unsaved");
    check(!c.save_project(unlisted.parent_path() / "other.emk2").ok() && c.session().dirty(), "5 Save as there too");
    check(_wsystem((folder + L"/remove:d *S-1-1-0 >nul").c_str()) == 0, "5 the folder can be listed again");
    const bool left_over = std::ranges::any_of(fs::directory_iterator(unlisted.parent_path()), [](const fs::directory_entry& e) {
        return path_utf8(e.path().filename()).find(".saving") != std::string::npos;
    });
    check(text_of(unlisted) == saved && !left_over, "5 the last save is still whole and nothing is left over");
}

std::string child_command(const std::string& args) {
    wchar_t exe[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return "\"" + path_utf8(fs::path(exe)) + "\" save_safety_tests " + args;
}

class Child {
public:
    explicit Child(const std::string& args) {
        STARTUPINFOW si{};
        si.cb = sizeof si;
        std::wstring line = path_from_utf8(child_command(args)).wstring();
        ok_ = ::CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi_) != 0;
    }
    ~Child() {
        if (!ok_) return;
        (void)kill();
        ::CloseHandle(pi_.hThread);
        ::CloseHandle(pi_.hProcess);
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    // True once the program has really ended: on a busy PC a killed one goes on holding its map for seconds.
    bool kill() const {
        ::TerminateProcess(pi_.hProcess, 9);
        return ::WaitForSingleObject(pi_.hProcess, 60'000) == WAIT_OBJECT_0;
    }
    HANDLE process() const { return pi_.hProcess; }
    // The child writes `file` when it is ready. Says when that took long, or how the child ended without it.
    bool ready(const fs::path& file) const {
        using namespace std::chrono;
        const auto waited = [this] { return static_cast<long long>(duration_cast<milliseconds>(steady_clock::now() - started_).count()); };
        while (ok_ && waited() < 60'000) {
            const bool ended = ::WaitForSingleObject(pi_.hProcess, 10) == WAIT_OBJECT_0;
            if (fs::exists(file)) {
                if (waited() > 1000) std::printf("     the second program was ready after %lld ms\n", waited());
                return true;
            }
            if (!ended) continue;
            DWORD code = 0;
            ::GetExitCodeProcess(pi_.hProcess, &code);
            std::printf("     the second program ended after %lld ms with exit code %lu\n", waited(), code);
            return false;
        }
        std::printf("     the second program %s\n", ok_ ? "runs, but was not ready within 60 s" : "did not start");
        return false;
    }

private:
    std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
    PROCESS_INFORMATION pi_{};
    bool                ok_{};
};

// Copies of all the handles a program has. Killed, it then leaves everything taken, as it does while Windows is still ending it.
class HeldBy {
public:
    explicit HeldBy(HANDLE process) {
        for (std::uintptr_t value = 4; value < 0x10000; value += 4) {
            HANDLE copy = nullptr;
            if (::DuplicateHandle(process, reinterpret_cast<HANDLE>(value), ::GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) copies_.push_back(copy);
        }
    }
    ~HeldBy() { for (const HANDLE copy : copies_) ::CloseHandle(copy); }
    HeldBy(const HeldBy&) = delete;
    HeldBy& operator=(const HeldBy&) = delete;

private:
    std::vector<HANDLE> copies_;
};

// 6 and 7: a kept unsaved map never shares its place with a new one, and a running editor's map is its own.
void autosaves_belong_to_one_editor(const fs::path& scratch) {
    const fs::path dir = fresh(scratch, "recovery");
    write_text(dir / "my_map.emk2.autosave", "kept work");
    std::shared_ptr<const ui::MapMark> mark;
    check(ui::free_autosave_base(dir, "my_map", mark) == dir / "my_map_2.emk2" && mark, "6 a new map takes another name than the kept one");

    const fs::path map = dir / "arena.emk2", ready = dir / "ready";
    if (!check(make_map(map), "7 a map is saved")) return;
    ui::EditorController c;
    {
        const Child child("--child-open \"" + path_utf8(map) + "\" \"" + path_utf8(ready) + "\"");
        check(child.ready(ready), "7 another editor has it open");
        check(ui::map_open_elsewhere(map), "7 which shows, so its autosave is not offered here");
        check(!c.open_project(map).ok(), "7 and it does not open twice");

        const std::string before = text_of(map);
        const auto        files = [&dir] { return std::distance(fs::directory_iterator(dir), fs::directory_iterator()); };
        const auto        count = files();
        const HeldBy      still_ending(child.process());
        if (!check(child.kill(), "7 the killed editor has ended within 60 s")) return;
        const Status      refused = c.open_project(map);
        const std::string message = refused.ok() ? "it opened" : refused.diagnostics().front().message;
        check(message.find("If EchoConstruct has just crashed, wait a few seconds") != std::string::npos, "7 while what it held is still taken the map is refused, and the message says to wait: " + message);
        check(text_of(map) == before && files() == count, "7 and nothing of it is changed");
    }
    check(!ui::map_open_elsewhere(map) && c.open_project(map).ok(), "7 once that editor is gone, even killed, it opens");
}

// 8: a map whose ending is in capitals is a map.
void a_folder_with_a_map_is_taken(const fs::path& scratch) {
    const fs::path dir = fresh(scratch, "capitals");
    write_text(dir / "arena" / "ARENA.EMK2", "somebody's map");
    const fs::path place = ui::own_folder_file(dir / "arena.emk2");
    check(!fs::exists(place) && place.parent_path() != dir / "arena", "8 a new map called arena goes elsewhere: " + path_utf8(place));
}

// 9: exporting one map never removes the versions of another in the folder, and neither lists the other's.
void versions_belong_to_a_map(const fs::path& scratch) {
    const fs::path dir = fresh(scratch, "versions"), arena = dir / "arena.emk2", dyson = dir / "dyson.emk2";
    write_text(arena, "arena");
    write_text(dyson, "dyson");
    const auto writer = [](const std::string& text) {
        return [text](const fs::path& to) {
            write_text(to, text);
            return Status{};
        };
    };
    check(persist::save_export_version(arena, writer("arena 0")).ok(), "9 arena is exported");
    for (int i = 0; i < 22; ++i) (void)persist::save_export_version(dyson, writer("dyson " + std::to_string(i)));
    const std::vector<persist::VersionInfo> of_arena = persist::list_versions(arena), of_dyson = persist::list_versions(dyson);
    check(of_arena.size() == 1 && text_of(of_arena.front().file) == "arena 0", "9 its version survives 22 exports of the other map");
    check(of_dyson.size() == persist::kKeptExportVersions && std::ranges::none_of(of_dyson, [](const persist::VersionInfo& v) { return text_of(v.file).starts_with("arena"); }),
          "9 which lists only its own");
    write_text(dir / ".versions" / "20260101-000000-export.emk2", "from before");
    check(persist::list_versions(arena).size() == 2, "9 a version from before is still listed");
}

// CARRY: material layers as 0.2.1 wrote them (edge wear over a slot without a picture), and a file nobody can read.
void older_material_layers_stay(const fs::path& scratch) {
    const std::string layers = "echo-materials\t1\nL\t9703bc354b5fdb1c\t0f1a9cf23c0e7268=da7b02770ba91391\t0f1a9cf23c0e7268=default=\t"
                               "edge_wear,4,0,0,1,0,0.8,0.8,0.82,1,0,0,0,1,0,0,4,1,0.6,0,0\n";
    for (const std::string& text : {layers, std::string("echo-materials\t9\nnot for this version\n")}) {
        const fs::path map = fresh(scratch, "older_layers") / "arena.emk2";
        if (!check(make_map(map), "CARRY a map is saved")) return;
        write_text(part(map, ".materials"), text);
        ui::EditorController c;
        check(c.open_project(map).ok() && c.save_project(map).ok() && text_of(part(map, ".materials")) == text,
              "CARRY open and save keep the material layers: " + text.substr(0, 16));
    }
}

// CARRY: 0.2 reads the list of own materials from .materials and one publish.tsv per folder.
void copy_for_02_has_its_file_names(const fs::path& scratch) {
    const fs::path map = fresh(scratch, "for_02") / "arena.emk2", to = fresh(scratch, "for_02_copy");
    if (!check(make_full_map(map), "CARRY a map with all its parts is saved")) return;
    write_text(part(map, ".publish.tsv"), "title\tMy map\n");
    ui::EditorController c;
    ui::V02CopyReport report;
    check(c.open_project(map).ok() && ui::save_v02_copy(c, to, false, false, &report).ok(), "CARRY a copy for 0.2 is saved");
    const std::string list = text_of(part(map, ".material_list"));
    check(!list.empty() && text_of(part(to / "arena.emk2", ".materials")) == list, "CARRY the copy has its own materials where 0.2 looks");
    check(text_of(to / "publish.tsv").find("My map") != std::string::npos, "CARRY the copy has its map info where 0.2 looks");
    check(report.left_out.size() == 1 && report.left_out[0].find("'horn'") != std::string::npos, "CARRY the own sound is named as left out");
    write_text(to / "publish.tsv", "title\tAnother map\n");
    check(ui::save_v02_copy(c, to, true, true, &report).ok() && report.left_out.size() == 2, "CARRY another map's info is named before saving");
    check(ui::save_v02_copy(c, to, false, true, &report).ok() && text_of(to / "publish.tsv") == "title\tAnother map\n", "CARRY another map's info stays");
    const fs::path pictures = fresh(scratch, "for_02_pictures");
    write_text(pictures / "thumbnail.png", "a picture of the user's");
    check(ui::save_v02_copy(c, pictures, false, false, nullptr).ok() && text_of(pictures / "thumbnail.png") == "a picture of the user's", "CARRY a picture in the folder stays");
}

// 10: a copy cut short is not the kept original.
void a_stump_is_not_a_copy(const fs::path& scratch) {
    const fs::path map = fresh(scratch, "older") / "arena.emk2";
    write_text(map, std::string(4000, 'x'));
    write_text(part(map, ".labels"), "names");
    write_text(map.parent_path() / "arena (older version).emk2", std::string(40, 'x'));
    const Result<fs::path> kept = ui::keep_older_copy(map);
    check(kept.has_value() && text_of(kept.value()) == text_of(map) && text_of(part(kept.value(), ".labels")) == "names", "10 the older original is kept whole beside a stump");
    const Result<fs::path> again = ui::keep_older_copy(map);
    check(again.has_value() && kept.has_value() && again.value() == kept.value(), "10 and only once");
}

// 11: what another window saved meanwhile is kept before this one saves over it.
void a_changed_map_is_kept(const fs::path& scratch) {
    const fs::path map = fresh(scratch, "two_windows") / "arena.emk2";
    if (!check(make_map(map), "11 a map is saved")) return;
    ui::EditorController one, two;
    check(one.open_project(map).ok() && two.open_project(map).ok(), "11 two windows have it open");
    one.session().set_map_name("from_one");
    two.session().set_map_name("from_two");
    check(one.save_project(map).ok(), "11 the first saves");
    const std::string first = text_of(map);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    check(two.save_project(map).ok(), "11 the second saves");
    check(std::ranges::any_of(persist::list_versions(map), [&](const persist::VersionInfo& v) { return text_of(v.file) == first; }), "11 the first one's work is among the versions");
}

// 12 and 13: a Quest map's own level files change with the map file or not at all, and never through a link.
void level_files_go_with_the_map(const fs::path& scratch) {
    const fs::path dir = fresh(scratch, "level_data"), stage = dir / "stage", map = dir / "maps" / "old.emk2", old_file = part(map, ".level_data") / "old.bin";
    write_text(stage / "new.bin", "new");
    write_text(map, "old map");
    write_text(old_file, "old");
    {
        const Holder  holder(map);
        ui::StagedSave staged(map);
        (void)persist::copy_level_data(stage, staged.base());
        write_text(staged.base(), "new map");
        check(!staged.commit().ok(), "12 a save over a held map fails");
    }
    check(text_of(old_file) == "old" && text_of(map) == "old map", "12 and leaves the old map its level files");
    ui::StagedSave staged(map);
    check(persist::copy_level_data(stage, staged.base()).has_value(), "12 the next one");
    write_text(staged.base(), "new map");
    done(staged.commit(), "12 goes through");
    check(!fs::exists(old_file) && text_of(part(map, ".level_data") / "new.bin") == "new" && text_of(map) == "new map", "12 and swaps both");

    const fs::path photos = dir / "photos", linked = dir / "linked.emk2";
    write_text(photos / "photos.txt", "mine");
    const std::wstring junction = L"cmd /c mklink /J \"" + part(linked, ".level_data").wstring() + L"\" \"" + photos.wstring() + L"\" >nul";
    check(_wsystem(junction.c_str()) == 0, "13 the level files of a map are a link");
    (void)persist::copy_level_data(stage, linked);
    check(text_of(photos / "photos.txt") == "mine" && !fs::exists(photos / "new.bin"), "13 files behind it are not touched");
    ui::StagedSave over(linked);
    write_text(over.base(), "map");
    over.replaces_whole_map();
    done(over.commit(), "13 a save over that map");
    check(text_of(photos / "photos.txt") == "mine", "13 removes the link, not what it leads to");
}

// 14: Play clears its test folder of its own copies only; anybody else's map moves aside, and one map is left to test.
void play_keeps_other_maps(const fs::path& scratch) {
    const fs::path maps = fresh(scratch, "play") / "maps", test = maps / ".testmap", aside = maps.parent_path() / "Moved by EchoConstruct", built = maps.parent_path() / "built";
    write_text(test / "my_lobby.kfclvl", "the user's lobby");
    write_text(test / "OTHER.KFCLVL", "another");
    write_text(aside / "my_lobby.kfclvl", "moved earlier");
    write_text(built / "arena.kfclvl", "first build");
    const auto staged = [&] {
        std::string names;
        for (const fs::directory_entry& e : fs::directory_iterator(test))
            if (_wcsicmp(e.path().extension().c_str(), L".kfclvl") == 0) names += path_utf8(e.path().filename()) + " ";
        return names;
    };
    const auto play = [&] {
        const Result<fs::path> placed = dist::install_test_map_file(built / "arena.kfclvl", maps);
        if (!placed.has_value()) std::printf("     %s\n", placed.diagnostics().front().message.c_str());
        return placed.has_value();
    };
    check(play() && staged() == "arena.kfclvl ", "14 a test launch sees its one map");
    check(text_of(aside / "my_lobby_2.kfclvl") == "the user's lobby" && text_of(aside / "OTHER.KFCLVL") == "another" && text_of(aside / "my_lobby.kfclvl") == "moved earlier",
          "14 the maps that lay there are beside the maps folder, each whole");
    write_text(built / "arena.kfclvl", "second build");
    check(play() && staged() == "arena.kfclvl " && !fs::exists(aside / "arena.kfclvl"), "14 Play's own copy is replaced, not collected");
    write_text(test / "arena.kfclvl", "the user's arena");
    check(play() && text_of(aside / "arena.kfclvl") == "the user's arena" && text_of(test / "arena.kfclvl") == "second build", "14 a map put over Play's copy is kept too");
}

// Beside a saved map called "saved", the autosave an editor left that was killed with the map called `name`.
fs::path crash_with(const fs::path& map, const std::string& name) {
    const fs::path autosave = persist::autosave_path_for(map);
    {
        ui::EditorController c;
        if (!fs::exists(map)) {
            (void)make_full_map(map);
            (void)c.open_project(map);
            c.session().set_map_name("saved");
            (void)c.save_project(map);
        }
        (void)c.open_project(map);
        c.session().set_map_name(name);
        (void)c.autosave();
    }
    fs::last_write_time(autosave, fs::file_time_type::clock::now() + std::chrono::seconds(2));   // no longer as this process left it
    return autosave;
}

// The names of the maps in the folder, autosaves too: what somebody can still get back.
std::set<std::string> maps_to_get_back(const fs::path& dir) {
    std::set<std::string> names;
    std::vector<fs::path> files;
    for (const fs::directory_entry& e : fs::directory_iterator(dir)) files.push_back(e.path());
    for (const fs::path& file : files) {
        ui::EditorController c;
        const bool autosave = file.extension() == ".autosave";
        if ((autosave ? c.recover_autosave(file, {}) : ui::is_map_file(file) ? c.open_project(file) : Status{}).ok() && c.session().is_open()) names.insert(c.session().map_name());
    }
    return names;
}

// 15: whatever happens to a map after a crash, by whichever way it is reached, the autosave's work can still be opened.
void a_crashed_autosave_is_never_lost(const fs::path& scratch) {
    struct Way {
        const char*                                                name;
        std::function<Status(ui::EditorController&, const fs::path& map)> go;
    };
    const auto edited = [](ui::EditorController& c, const fs::path& as) {
        const Status opened = c.open_project(as);
        c.session().set_map_name("later");
        return opened;
    };
    const auto spelled = [](const fs::path& map) { return map.parent_path() / "ARENA.EMK2"; };
    const Way  ways[] = {
        {"opened and autosaved", [&](auto& c, const fs::path& map) { return edited(c, map).ok() ? c.autosave() : Status{}; }},
        {"opened and saved", [&](auto& c, const fs::path& map) { return edited(c, map).ok() ? c.save_project(map) : Status{}; }},
        {"opened with other capitals and autosaved", [&](auto& c, const fs::path& map) { return edited(c, spelled(map)).ok() ? c.autosave() : Status{}; }},
        {"opened over a relative path and autosaved", [&](auto& c, const fs::path& map) { return edited(c, fs::relative(map)).ok() ? c.autosave() : Status{}; }},
        {"replaced by Save as", [&](auto& c, const fs::path& map) { c.new_project("emk2_save_test", ""), c.session().set_map_name("later"); return c.save_project(map); }},
        {"opened and saved without the editor", [&](auto& c, const fs::path& map) { return edited(c, map).ok() ? c.session().save_project(map) : Status{}; }},
        {"recovered and saved", [&](auto& c, const fs::path& map) { return c.recover_autosave(persist::autosave_path_for(map), map).ok() ? c.save_project(map) : Status{}; }},
    };
    for (const Way& way : ways) {
        const fs::path dir = fresh(scratch, "crashed"), map = dir / "Arena.emk2";
        (void)crash_with(map, "lost_work");
        {
            ui::EditorController c;
            if (!check(ui::undecided_autosave(map), std::string("15 a crash left an autosave: ") + way.name)) continue;
            done(way.go(c, map), std::string("15 the map is ") + way.name);
        }
        check(maps_to_get_back(dir).contains("lost_work"), std::string("15 and the autosave's work is still there: ") + way.name);
    }

    const fs::path dir = fresh(scratch, "crashed"), map = dir / "Arena.emk2", autosave = crash_with(map, "first_crash");
    ui::write_project_labels(autosave, {{0x1234, "Blue door"}});
    write_text(part(map, ".rulers"), "rulers");
    const Result<fs::path> kept = ui::keep_undecided_autosave(spelled(map));
    check(kept.has_value() && kept.value().filename() == "ARENA (unsaved changes).emk2" && text_of(part(kept.value(), ".labels")).find("Blue door") != std::string::npos
              && text_of(part(kept.value(), ".rulers")) == "rulers" && !fs::exists(autosave), "15 kept, it is a map with its names and rulers, and the autosave is gone");
    (void)crash_with(map, "second_crash");
    {
        const Holder         holder(part(autosave, ".mode"));
        ui::EditorController c;
        check(edited(c, map).ok() && !c.autosave().ok() && !c.save_project(map).ok(), "15 while it can't be kept, nothing is autosaved or saved over it");
        check(fs::exists(autosave) && !fs::exists(dir / "Arena (unsaved changes 2).emk2"), "15 and it stays whole");
    }
    // The next autosave was cut short: only the finished copy beside it holds the work.
    for (const char* tail : {"", ".mode", ".labels"})
        if (fs::exists(part(autosave, tail))) fs::rename(part(autosave, tail), part(autosave, std::string(".saving") + tail));
    write_text(part(autosave, ".saving.ready"), "");
    {
        ui::EditorController c;
        check(edited(c, map).ok() && c.autosave().ok() && c.save_project(map).ok(), "15 a second crash, this one while the autosave was written");
    }
    const std::set<std::string> names = maps_to_get_back(dir);
    check(names.contains("first_crash") && names.contains("second_crash") && names.contains("later"), "15 both crashes' work and the later save are there");

    // 16: a save cut short is finished under any spelling.
    write_text(part(map, ".saving"), text_of(kept.value()));
    write_text(part(map, ".saving.ready"), "");
    ui::EditorController c;
    check(c.open_project(spelled(map)).ok() && c.session().map_name() == "first_crash" && !fs::exists(part(map, ".saving")), "16 a save cut short is finished when the map is opened with other capitals");
}

// The editor ends at any moment of Save and Save as: both maps open, each with all its parts from one save.
void kills_leave_whole_maps(const fs::path& scratch, int kills) {
    const fs::path dir = fresh(scratch, "kills"), a = dir / "a.emk2", b = dir / "b" / "b.emk2";
    int            mixed = 0, closed = 0, saves = 0;
    if (!check(make_map(a), "kills: a map is saved")) return;
    for (int k = 0; k < kills; ++k) {
        const fs::path ready = dir / ("ready" + std::to_string(k));
        {
            const Child child("--child-save \"" + path_utf8(dir) + "\" \"" + path_utf8(ready) + "\" " + std::to_string(k * 1000));
            if (!child.ready(ready)) return (void)check(false, "kills: the child saves");
            std::this_thread::sleep_for(std::chrono::milliseconds(20 + (k * 37) % 190));
            if (!child.kill()) return (void)check(false, "kills: the killed child has ended within 60 s");
        }
        for (const fs::path& map : {a, b}) {
            if (!fs::exists(map) && !fs::exists(part(map, ".saving.ready"))) continue;
            ui::EditorController c;
            if (const Status opened = c.open_project(map); !opened.ok()) {
                ++closed;
                for (const Diagnostic& d : opened.diagnostics()) std::printf("     kill %d: %s: %s %s\n", k, map.filename().string().c_str(), d.code.c_str(), d.message.c_str());
                // A failure either way; one that never opens is lost work.
                int seconds = 0;
                while (seconds < 60 && !c.open_project(map).ok()) std::this_thread::sleep_for(std::chrono::seconds(1)), ++seconds;
                std::printf("     kill %d: %s %s\n", k, map.filename().string().c_str(), seconds < 60 ? ("opens after about " + std::to_string(seconds) + " s").c_str() : "DOES NOT OPEN within 60 s");
                continue;
            }
            const std::string name = c.session().map_name();
            if (name != c.session().mode_spec().name) ++mixed, std::printf("     kill %d: map %s, game mode %s\n", k, name.c_str(), c.session().mode_spec().name.c_str());
            if (map == a && name != "m0") ++saves;
        }
    }
    check(closed == 0 && mixed == 0 && saves > 0, "kills: after " + std::to_string(kills) + " kills every map opens with parts of one save (" + std::to_string(closed) + " closed, "
                                                       + std::to_string(mixed) + " mixed)");
}

int child_open(const fs::path& map, const fs::path& ready) {
    ui::EditorController c;
    if (!c.open_project(map).ok()) return 1;
    write_text(ready, "ready");
    std::this_thread::sleep_for(std::chrono::seconds(60));
    return 0;
}

int child_save(const fs::path& dir, const fs::path& ready, int from) {
    ui::EditorController c;
    if (!c.open_project(dir / "a.emk2").ok()) return 1;
    write_text(ready, "ready");
    for (int i = from + 1; i < from + 900; ++i) {
        const std::string name = "m" + std::to_string(i);
        c.session().set_map_name(name);
        set_mode_name(c, name);
        (void)c.save_project(i % 2 == 0 ? dir / "a.emk2" : dir / "b" / "b.emk2");
    }
    return 0;
}

// Milliseconds for a save in place of `map`, the median of five.
void time_saves(const fs::path& scratch, const fs::path& map) {
    if (const auto roster = persist::read_level_roster(fs::path(ECHO_SOURCE_DIR) / "registry" / "level_roster.tsv"); roster.has_value())
        persist::install_level_roster(roster.value());
    const fs::path copy = fresh(scratch, "timing") / "map.emk2";
    fs::copy_file(map, copy);
    ui::EditorController c;
    if (!done(c.open_project(copy), "timing: the map opens")) return;
    std::vector<double> ms;
    for (int i = 0; i < 5; ++i) {
        c.session().set_map_name("t" + std::to_string(i));
        const auto start = std::chrono::steady_clock::now();
        if (!c.save_project(copy).ok()) return (void)check(false, "timing: the map saves");
        ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
    std::ranges::sort(ms);
    std::printf("time a save of %.0f MB: %.0f ms (%.0f to %.0f)\n", static_cast<double>(fs::file_size(copy)) / 1e6, ms[2], ms.front(), ms.back());
}

// The sections of a map file by their number; their order in the file differs between versions.
std::map<u32, std::string_view> sections_of(std::string_view file) {
    std::map<u32, std::string_view> out;
    const auto                      read = [&](std::size_t at, auto value) { return std::memcpy(&value, file.data() + at, sizeof value), value; };
    for (std::size_t at = 16, end = 16 + 20 * std::size_t{read(12, u32{})}; at < end; at += 20) out[read(at, u32{})] = file.substr(read(at + 4, u64{}), read(at + 12, u64{}));
    return out;
}

// PARITY, only with --old-map <file>: a map 0.2.1 wrote, with the lists it kept beside it. An object there was in a group and in several sets.
void a_021_map_keeps_everything(const fs::path& scratch, const fs::path& old_map) {
    const fs::path dir = fresh(scratch, "old_map"), map = dir / old_map.filename(), copy = dir / "copy" / "copy.emk2";
    for (const fs::directory_entry& file : fs::directory_iterator(old_map.parent_path()))
        if (file.path().filename().string().starts_with(old_map.filename().string())) fs::copy(file.path(), dir / file.path().filename(), fs::copy_options::recursive);

    std::array<std::string, 3> node;
    {
        ui::EditorController c;
        c.session().set_corpus(test::corpus_dir());
        if (!done(c.open_project(map), "021 the map opens")) return;
        for (std::size_t i = 0; i < node.size(); ++i) node[i] = std::format("{:016x}", static_cast<u64>(c.document().actors[i * 7].nodeid));
    }
    write_text(part(map, ".scene"), "# EchoConstruct groups and camera bookmarks. Editor-side: never exported.\ngroup\tGoal\t" + node[0] + "\nset\tBlue side\tblue\t" + node[0]
                                        + "," + node[1] + "\nset\tCover\tred\t" + node[0] + "," + node[2] + "\nbookmark\t1\tView 1\t1\t2\t3\t0.5\t0.25\t8\n");
    write_text(part(map, ".rulers"), "rulers\t1\nshown\t1\nruler\t1\t0\t0\t0\t1\t0\t0\tGoal width\n");
    write_text(part(map, ".library.tsv"), "# EchoConstruct Library lists: kind, prop key, name\nfavourite\tmpl_arena_a/" + node[0] + "/" + node[1] + "\tCrate\n");
    std::map<std::string, std::string> before;
    for (const fs::directory_entry& file : fs::directory_iterator(dir))
        if (file.is_regular_file()) before[file.path().filename().string()] = text_of(file.path());

    const auto in_all_three = [&](ui::EditorController& c, const std::string& when) {
        const auto has = [&](std::string_view folder, const std::string& id) {
            return std::ranges::any_of(ui::set_members(c, folder), [&](ActorId member) { return std::format("{:016x}", static_cast<u64>(model::find_actor(c.document(), member)->nodeid)) == id; });
        };
        check(has("Goal", node[0]) && has("Blue side", node[0]) && has("Blue side", node[1]) && has("Cover", node[0]) && has("Cover", node[2]),
              "021 the object is in its group and both sets " + when);
        check(ui::scene_data(c).bookmarks[0].set && ui::rulers(c).rulers.size() == 1 && ui::library_lists(map).favourites().size() == 1, "021 camera place, ruler and favourite are there " + when);
    };
    {
        ui::EditorController c;
        c.session().set_corpus(test::corpus_dir());
        const Status opened = c.open_project(map);
        done(opened, "021 it opens with its lists");
        in_all_three(c, "after opening");
        for (const Diagnostic& d : opened.diagnostics()) std::printf("     %s %s\n", d.code.c_str(), d.message.c_str());
        while (c.undo_label().find("Repair") != std::string::npos) c.undo();   // the announced repairs of sounds and triggers
        done(c.save_project(map), "021 it is saved");
        for (const auto& [name, text] : before) {
            const std::string now = text_of(dir / name);
            if (name.ends_with(".agentkeys.json")) continue;   // gains a field
            if (now == text) {
                check(true, "021 the same after opening and saving: " + name);
                continue;
            }
            if (!check(name == map.filename().string(), "021 no other file changes: " + name)) continue;
            std::map<u32, std::string_view> saved = sections_of(now);
            for (const auto& [kind, was] : sections_of(text)) {
                const std::string_view is = saved[kind];
                const auto             front = std::ranges::mismatch(was, is).in1 - was.begin();
                const std::string_view rest = was.substr(front), is_rest = is.substr(std::min<std::size_t>(front, is.size()));
                const auto             back = std::mismatch(rest.rbegin(), rest.rend(), is_rest.rbegin(), is_rest.rend()).first - rest.rbegin();
                const auto             changed = std::ssize(rest) - back;
                check(was == is, "021 section " + std::to_string(kind) + " of the map: " + std::to_string(changed) + " of " + std::to_string(was.size()) + " bytes changed");
            }
        }
        done(c.save_project(copy), "021 it is saved as another map");
        done(ui::rename_set(c, "Cover", "Cover 1"), "021 a folder gets another name");
        done(ui::rename_set(c, "Cover 1", "Cover"), "021 and its old one again");
    }
    ui::EditorController c;
    c.session().set_corpus(test::corpus_dir());
    done(c.open_project(copy), "021 the copy opens");
    in_all_three(c, "in the copy, written by this version");
}

}  // namespace

int main(int argc, char** argv) {
    if (!chosen_app_data().is_absolute()) return std::printf("Set ECHO_APP_DATA to a scratch folder first: this suite must not write into the user's own.\n"), 2;
    std::vector<std::string> args(argv + 1, argv + argc);
    if (!args.empty() && args.front() == "save_safety_tests") args.erase(args.begin());
    if (args.size() == 3 && args[0] == "--child-open") return child_open(path_from_utf8(args[1]), path_from_utf8(args[2]));
    if (args.size() == 4 && args[0] == "--child-save") return child_save(path_from_utf8(args[1]), path_from_utf8(args[2]), std::atoi(args[3].c_str()));
    if (args.empty()) return std::printf("usage: save_safety_tests <scratch> [--kills <n>] [--time <map>]\n"), 2;
    const fs::path scratch = path_from_utf8(args[0]);
    if (!echo::test::claim_scratch(scratch)) return 2;
    const auto     value = [&](const char* flag, std::string fallback) {
        const auto at = std::ranges::find(args, flag);
        return at == args.end() || at + 1 == args.end() ? fallback : *(at + 1);
    };
    if (const std::string map = value("--time", ""); !map.empty()) time_saves(scratch, path_from_utf8(map));
    if (std::ranges::find(args, "--picked-wav") != args.end()) {
        a_picked_wav_stays_the_users(scratch);
        std::printf("%d failure(s)\n", g_failed);
        return g_failed == 0 ? 0 : 1;
    }
    if (const std::string old_map = value("--old-map", ""); !old_map.empty()) {
        if (auto roster = persist::read_level_roster(path_from_utf8(value("--roster", "registry/level_roster.tsv"))); roster.has_value())
            persist::install_level_roster(std::move(roster.value()));
        a_021_map_keeps_everything(scratch, path_from_utf8(old_map));
        std::printf("%d failure(s)\n", g_failed);
        return g_failed == 0 ? 0 : 1;
    }
    every_way_carries_every_part(scratch);
    maps_of_one_folder_keep_their_sounds(scratch);
    a_picked_wav_stays_the_users(scratch);
    a_held_part_is_not_an_empty_one(scratch);
    a_save_counts_when_all_is_written(scratch);
    autosaves_belong_to_one_editor(scratch);
    a_folder_with_a_map_is_taken(scratch);
    versions_belong_to_a_map(scratch);
    older_material_layers_stay(scratch);
    copy_for_02_has_its_file_names(scratch);
    a_stump_is_not_a_copy(scratch);
    a_changed_map_is_kept(scratch);
    level_files_go_with_the_map(scratch);
    play_keeps_other_maps(scratch);
    a_crashed_autosave_is_never_lost(scratch);
    kills_leave_whole_maps(scratch, std::atoi(value("--kills", "10").c_str()));
    std::printf("%d failure(s)\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
