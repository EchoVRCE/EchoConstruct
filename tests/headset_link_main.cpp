// headset_link_tests <scratch>
// A map put on, a second one, taking it off and the copy to this PC against a stand-in adb, unplugged at every command;
// which exports may go on a headset.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <echo/distribution/engine_mount.hpp>
#include <echo/distribution/play.hpp>
#include <echo/quest/combat_layer.hpp>
#include <echo/quest/headset_link.hpp>
#include <echo/quest/quest_content_pack.hpp>
#include <echo/quest/quest_pack_writer.hpp>
#include <ui/headset_export.hpp>

#include "scratch_guard.hpp"

using namespace echo;
namespace fs = std::filesystem;

namespace {

std::atomic<int> g_failed = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failed;
}

template <class T>
std::string code_of(const T& s) { return s.diagnostics().empty() ? std::string("ok") : s.diagnostics().front().code; }

fs::path g_scratch;

void write_file(const fs::path& to, const std::string& text) {
    fs::create_directories(to.parent_path());
    std::ofstream(to, std::ios::binary) << text;
}
std::string read_file(const fs::path& from) {
    std::ifstream in(from, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
std::string sha256(const std::string& text) { return dist::digest_hex(dist::Digest::Sha256, {reinterpret_cast<const u8*>(text.data()), text.size()}); }

const std::string kId = "48037dc70b0ecab2", kOtherId = "2b47aab238f60515";
const std::string kMedia = "/sdcard/Android/media/com.readyatdawn.r15/files", kEvr = kMedia + "/EVR", kCdn = kEvr + "/cdn/cdn.json", kConfig = kEvr + "/config.json";
const std::string kData = kMedia + "/_data/5932408047/rad15/android", kLive = kData + "/manifests/" + kId, kPart = kData + "/packages/" + kId + "_";

// A whole headset manifest with one row, `row`: a manifest that does not unpack counts as damaged.
std::string manifest_with(const std::string& row, u64 type = 0x1111) {
    dist::ManifestPayload p;
    p.variant = dist::ManifestVariant::Boot;
    p.manifest.package_count = 1;
    p.manifest.block_size = 0x80000;
    p.manifest.resources = {{type,static_cast<u64>(rad_hash(row)), 0, 0, 8, 16}};
    p.manifest.frames = {{0, 0, 40, 24}, {0, 40, 0, 0}, {0, 0, 0, 0}};
    const std::vector<u8> payload = dist::write_manifest_payload(p), frame = dist::zstd_raw_frame(payload);
    const u32             align = 16;
    const u64             sizes[]{payload.size(), frame.size()};
    std::string           file = "ZSTD";
    file.append(reinterpret_cast<const char*>(&align), sizeof align);
    file.append(reinterpret_cast<const char*>(sizes), sizeof sizes);
    return file.append(reinterpret_cast<const char*>(frame.data()), frame.size());
}
const std::string kStock = manifest_with("stock"), kUpdated = manifest_with("updated");

using Files = std::map<std::string, std::string>;

// The game and EVR-Runtime, never online yet.
Files new_headset() {
    return {{kLive, kStock}, {kPart + "0", "stock part 0"}, {kPart + "1", "stock part 1"},
            {kData + "/manifests/" + kOtherId, "other manifest"}, {kData + "/packages/" + kOtherId + "_0", "other part"},
            {kEvr + "/state.json", R"({"installed":"1.0.1","skipped":null,"pending":null})"}};
}
// One in use: official packs, the player's own settings, and what only a newer runtime knows.
const std::string kOfficial(64, 'a');
Files used_headset() {
    Files f = new_headset();
    f[kConfig] = "\xEF\xBB\xBF{ \"cdn_kbps\":4096,\r\n\t\"password\" : \"p\\u00e4ss\", \"odd\":1.50 }";
    f[kCdn] = R"({"wanted":{"quest/dev/content-xmas.zip":")" + kOfficial + R"("},"packs":{"quest/dev/content-xmas.zip":")" + kOfficial +
              R"("},"in_use":[{"sha256":")" + kOfficial + R"(","pack_json_sha256":"b"}],"seen":{"u":{"tag":"t"}},"newer":[1,2.50,{"deep":null}]})";
    f[kEvr + "/cdn/packs/" + kOfficial + "/pack.json"] = "{}";
    f[kEvr + "/cdn/packs/" + kOfficial + "/data/file"] = "official";
    f[kEvr + "/cdn/" + std::string(64, 'c') + ".part"] = "a download";
    return f;
}

class FakeAdb final : public quest::Adb {
public:
    explicit FakeAdb(Files on_headset) : files(std::move(on_headset)) {}

    Files                    files;
    std::string              devices = "1WMHH000000000\tdevice\r\n";
    std::string              space = "104857600";   // KiB
    bool                     running = false;
    int                      unplug_at = -1;   // the command during which the cable comes out
    int                      commands = 0;
    std::vector<std::string> strange;          // commands no headset step should send

    quest::AdbResult run(std::span<const std::string> a, std::chrono::milliseconds) override {
        const int  at = commands++;
        const bool out = unplug_at >= 0 && at >= unplug_at;
        if (a.size() == 1 && a[0] == "devices") return answer("List of devices attached\r\n" + (out ? std::string() : devices));
        if (a.size() < 4 || a[0] != "-s") return refuse("adb");
        if (out && at > unplug_at) return {true, false, 1, "error: device '" + a[1] + "' not found\n"};
        const quest::AdbResult result = a[2] == "shell" ? shell(a[3], out) : copy(a, out);
        return out ? quest::AdbResult{true, false, 1, "error: closed\n"} : result;
    }

private:
    static quest::AdbResult answer(std::string text) { return {true, false, 0, std::move(text)}; }
    quest::AdbResult        refuse(const std::string& command) {
        strange.push_back(command);
        return {true, false, 1, "not a command: " + command};
    }
    static quest::AdbResult missing(const std::string& path) { return {true, false, 1, path + ": No such file or directory\n"}; }
    static std::string      cut(const std::string& text, bool half) { return half ? text.substr(0, text.size() / 2) : text; }

    quest::AdbResult copy(std::span<const std::string> a, bool half) {
        if (a.size() != 5) return refuse(a[2]);
        if (a[2] == "push") {
            files[a[4]] = cut(read_file(path_from_utf8(a[3])), half);
        } else if (a[2] == "pull") {
            if (!files.contains(a[3])) return missing(a[3]);
            write_file(path_from_utf8(a[4]), cut(files[a[3]], half));
        } else {
            return refuse(a[2]);
        }
        return answer("1 file\n");
    }

    std::vector<std::string> below(const std::string& folder) const {
        std::vector<std::string> out;
        for (auto at = files.lower_bound(folder + "/"); at != files.end() && at->first.starts_with(folder + "/"); ++at) out.push_back(at->first);
        return out;
    }
    bool        is_folder(const std::string& path) const { return !below(path).empty(); }
    std::string names_in(const std::string& folder) const {
        std::string out, last;
        for (const std::string& path : below(folder)) {
            const std::string name = path.substr(folder.size() + 1, path.find('/', folder.size() + 1) - folder.size() - 1);
            if (name != last) out += name + "\r\n";
            last = name;
        }
        return out;
    }

    quest::AdbResult shell(const std::string& command, bool half) {
        std::vector<std::string> words;   // split at spaces outside quotes
        std::vector<bool>        quoted;
        for (std::size_t i = 0; i < command.size();) {
            if (command[i] == ' ') {
                ++i;
                continue;
            }
            const bool        in_quotes = command[i] == '\'';
            const std::size_t begin = in_quotes ? i + 1 : i;
            const std::size_t end = (std::min)(command.find(in_quotes ? '\'' : ' ', begin), command.size());
            words.push_back(command.substr(begin, end - begin));
            quoted.push_back(in_quotes);
            i = in_quotes ? end + 1 : end;
        }
        const std::string last = words.back();
        const auto        is = [&](std::string_view start, std::size_t count) { return command.starts_with(start) && words.size() == count && quoted.back(); };

        if (command == "sync") return answer("");
        if (command == "getprop ro.product.manufacturer") return answer("Oculus\n");
        if (command == "pidof com.readyatdawn.r15 com.readyatdawn.afk") return running ? answer("4242\n") : quest::AdbResult{true, false, 1, ""};
        if (command == "logcat -d -v time -s EVR:V") return answer("I/EVR: [EVR] ready\n");
        if (command == "ls -d /sdcard/readyatdawn/files/_data/*/rad15/android") {
            const std::string old = "/sdcard/readyatdawn/files/_data/5868485946556947/rad15/android";
            return is_folder(old) ? answer(old + "\r\n") : missing("ls");
        }
        if (command == "find /sdcard/ -type d -name manifests") {
            std::string found;
            for (const auto& [path, text] : files) {
                const std::size_t at = path.find("/manifests/");
                if (at != std::string::npos && found.empty()) found = "/sdcard//" + path.substr(8, at - 8) + "/manifests\n";
            }
            return answer(found);
        }
        if (command.starts_with("grep -lF '\"echoconstruct\":' /sdcard/") && command.ends_with("/cdn/packs/*/pack.json")) {
            std::string found;
            for (const std::string& path : below(last.substr(0, last.find("/*/"))))
                if (path.ends_with("/pack.json") && files[path].find("\"echoconstruct\":") != std::string::npos) found += path + "\n";
            return found.empty() ? quest::AdbResult{true, false, 1, ""} : answer(found);
        }
        if (command == "ls /sdcard/Android/obb/com.readyatdawn.r15") return answer(names_in(last));
        if (is("ls -1 '", 3)) return is_folder(last) ? answer(names_in(last)) : missing(last);
        if (is("ls -d '", 4)) {
            std::string out;
            for (std::size_t i = 2; i < 4; ++i)
                if (is_folder(words[i])) out += words[i] + "\n";
            return answer(out);
        }
        if (is("df -k '", 3)) return answer("Filesystem 1K-blocks Used Available Use% Mounted on\n/dev/fuse 118757376 1000 " + space + " 1% /storage\n");
        if (is("du -sk '", 3)) {
            std::size_t bytes = 0;
            for (const std::string& path : below(last)) bytes += files[path].size();
            return is_folder(last) ? answer(std::to_string(bytes / 1024) + "\t" + last + "\n") : missing(last);
        }
        if (is("mkdir -p '", 3)) return answer("");
        if (is("rmdir '", 2)) return is_folder(last) ? quest::AdbResult{true, false, 1, "rmdir: Directory not empty"} : answer("");
        if (is("rm -f '", 3)) {
            files.erase(last);
            return answer("");
        }
        if (is("rm -rf '", 3) && last.find("/EVR/cdn/packs/") != std::string::npos) {
            std::vector<std::string> gone = below(last);
            if (half) gone.resize((gone.size() + 1) / 2);
            for (const std::string& path : gone) files.erase(path);
            return answer("");
        }
        const std::string from = is("mv -f '", 4) ? words[2] : is("cp '", 3) ? words[1] : last;
        if (is("mv -f '", 4) && is_folder(from)) {
            if (is_folder(last)) return refuse(command);   // the real one would move it inside
            for (const std::string& path : below(from)) {
                files[last + path.substr(from.size())] = files[path];
                files.erase(path);
            }
            return answer("");
        }
        if (!files.contains(from)) return missing(from);
        if (is("sha256sum '", 2)) return answer(sha256(files[last]) + "  " + last + "\n");
        if (is("stat -c %s '", 4)) return answer(std::to_string(files[last].size()) + "\n");
        if (is("cat '", 2)) return answer(files[last]);
        if (is("cp '", 3)) {
            files[last] = cut(files[from], half);
            return answer("");
        }
        if (is("mv -f '", 4)) {
            files[last] = files[from];
            files.erase(from);
            return answer("");
        }
        return refuse(command);
    }
};

struct Pack {
    fs::path    zip;
    std::string sha, path;
    Files       files;   // where they belong on the headset
};

std::span<const u8> bytes_of(const std::string& text) { return {reinterpret_cast<const u8*>(text.data()), text.size()}; }

Pack make_pack(const std::string& name, u32 parts, const std::string& stock) {
    const u64                           id = 0x48037dc70b0ecab2;
    const std::string                   manifest = manifest_with(name), library = name + " script";
    std::vector<std::string>            texts;
    std::vector<quest::ContentMember>   members{{quest::manifest_member(id), bytes_of(manifest)}, {quest::library_member(0x1234), bytes_of(library)}};
    for (u32 i = 0; i < parts; ++i) texts.push_back(name + " part " + std::to_string(i));
    for (u32 i = 0; i < parts; ++i) members.push_back({quest::package_member(id, i + 2), bytes_of(texts[i])});
    quest::ContentPack pack;
    pack.id = name;
    pack.version = "1";
    pack.base_manifests[kId] = sha256(stock);
    Pack out{g_scratch / name / quest::content_pack_file_name(name), {}, "quest/echoconstruct/" + quest::content_pack_file_name(name), {}};
    check(quest::write_content_pack(out.zip, pack, members).ok(), "the pack " + name + " is written");
    out.sha = script::sha256_of_file(out.zip).value();
    const std::string folder = kEvr + "/cdn/packs/" + out.sha + "/";
    (void)quest::unpack_content_pack(out.zip, g_scratch / name / "open");
    out.files[folder + "pack.json"] = read_file(g_scratch / name / "open/pack.json");
    for (const quest::ContentMember& m : members) out.files[folder + m.name].assign(reinterpret_cast<const char*>(m.bytes.data()), m.bytes.size());
    return out;
}

bool holds(const Files& files, const Files& wanted) {
    return std::ranges::all_of(wanted, [&](const auto& file) {
        const auto found = files.find(file.first);
        return found != files.end() && found->second == file.second;
    });
}
std::string text_at(const Files& files, const std::string& path) {
    const auto found = files.find(path);
    return found == files.end() ? std::string() : found->second;
}
// What the game would load: the pack whole, with the list and the settings that keep it there; or nothing of it.
bool loads(const Files& f, const Pack& p) {
    const std::string line = "\"" + p.path + "\": \"" + p.sha + "\"", cdn = text_at(f, kCdn);
    const std::size_t first = cdn.find(line);
    return first != std::string::npos && cdn.find(line, first + 1) != std::string::npos &&
           cdn.find("\"pack_json_sha256\": \"" + sha256(text_at(p.files, kEvr + "/cdn/packs/" + p.sha + "/pack.json")) + "\"") != std::string::npos &&
           text_at(f, kConfig).find("\"cdn_manifest\": \"http://127.0.0.1:9/echoconstruct\"") != std::string::npos && holds(f, p.files);
}
bool lists_none(const Files& f) { return text_at(f, kCdn).find("quest/echoconstruct/") == std::string::npos; }

fs::path pc_copies() { return g_scratch / "pc copies"; }
Status   put_on(quest::Adb& adb, const Pack& pack, const fs::path& copies = pc_copies()) {
    quest::HeadsetProgress progress;
    return quest::put_on_headset(adb, pack.zip, copies, progress);
}
Status take_off(quest::Adb& adb, const fs::path& copies = pc_copies()) {
    quest::HeadsetProgress progress;
    return quest::take_off_headset(adb, copies, progress);
}

// The player's two files are on this PC before the headset changes, and gone once the map is off.
void check_pc_copy(const Pack& arena, const Pack& lobby) {
    const Files    used = used_headset();
    const fs::path mine = pc_copies() / "1WMHH000000000";
    const auto     kept = [&] { return read_file(mine / "config.json") == used.at(kConfig) && read_file(mine / "cdn.json") == used.at(kCdn); };
    FakeAdb        adb(used);
    const bool     first = put_on(adb, arena).ok() && kept(), second = put_on(adb, lobby).ok() && kept();
    const bool     off = take_off(adb).ok() && !fs::exists(mine);
    check(first && second && off, "this PC holds the player's own files while a map is on, also after a second map, and not after Take it off");

    // A file open without delete sharing keeps Windows from moving its folder away.
    FakeAdb again(used);
    check(put_on(again, arena).ok() && kept(), "a copy is there again");
    const HANDLE open = CreateFileW((mine / "config.json").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    const Status not_moved = put_on(again, lobby);
    CloseHandle(open);
    check(code_of(not_moved) == "QUEST.HEADSET.PC_WRITE" && kept(), "a copy that can't be replaced stays whole (" + code_of(not_moved) + ")");
    fs::rename(mine, pc_copies() / "1WMHH000000000.old");
    check(put_on(again, lobby).ok() && kept() && !fs::exists(pc_copies() / "1WMHH000000000.old"), "a copy left aside by an editor that ended is taken back");

    fs::remove_all(pc_copies());
    write_file(pc_copies(), "a file where the folder should be");
    FakeAdb      blocked(used);
    const Status said = put_on(blocked, arena);
    check(code_of(said) == "QUEST.HEADSET.PC_WRITE" && blocked.files == used, "without a copy on this PC nothing on the headset changes (" + code_of(said) + ")");
    fs::remove(pc_copies());
}

// A pack that fails its check never takes the place of an older one.
void check_failed_check(const Pack& arena) {
    const fs::path     folder = g_scratch / "arena", steps = folder / "INSTALL.txt";
    const std::string  zip = read_file(arena.zip), text = read_file(steps), bytes = "other";
    quest::ContentPack pack;
    pack.id = "arena";
    pack.version = "2";
    pack.base_manifests[kId] = sha256(kStock);
    const quest::ContentMember members[]{{quest::manifest_member(0x48037dc70b0ecab2), bytes_of(bytes)}, {quest::package_member(0x48037dc70b0ecab2, 2), bytes_of(bytes)}};
    bool         looked = false;
    const Status said = quest::write_content_pack(arena.zip, pack, members, [&](const fs::path& file) {
        looked = fs::is_regular_file(file) && file != arena.zip;
        return Status(std::vector{Diagnostic{Severity::Blocking, "TEST", "no", {}, {}}});
    });
    check(looked && code_of(said) == "TEST" && read_file(arena.zip) == zip && read_file(steps) == text && !fs::exists(fs::path(arena.zip).concat(L".partial")),
          "a pack that fails its check is thrown away, and the older zip and its INSTALL.txt stay (" + code_of(said) + ")");
}

using Job = std::function<Status(quest::Adb&, const fs::path& copies)>;
using Holds = std::function<bool(const Files&)>;

Files files_in(const fs::path& folder) {
    Files           out;
    std::error_code ec;
    for (const fs::directory_entry& e : fs::recursive_directory_iterator(folder, ec)) out[path_utf8(e.path())] = e.is_regular_file() ? read_file(e.path()) : "";
    return out;
}

// Runs `job` unplugged at each of its commands. Each time the game must load something whole, a second try must finish,
// and taking the map off instead must bring back `original`, byte for byte. `copies` is this check's own folder.
void check_unplugged(const std::string& name, const fs::path& copies, const Files& before, const Files& original, const Job& job, const Holds& loads_whole, const Holds& finished) {
    FakeAdb      whole(before);
    const Status ran = job(whole, copies);
    check(ran.ok() && finished(whole.files) && whole.strange.empty(),
          name + ": it finishes (" + code_of(ran) + ", " + std::to_string(whole.commands) + " commands)" + (whole.strange.empty() ? "" : " sent: " + whole.strange[0]));
    std::string broken;
    Files       left, left_on_pc;   // by the last unplug that was tried again
    int         tried = 0;
    for (int at = 0; at < whole.commands && broken.empty(); ++at) {
        const std::string where = "command " + std::to_string(at);
        FakeAdb           adb(before);
        adb.unplug_at = at;
        if (job(adb, copies).ok()) broken = where + " was not reported";
        else if (!loads_whole(adb.files)) broken = where + " leaves half a map";
        Files on_pc = files_in(copies);
        if (broken.empty() && at > 0 && adb.files == left && on_pc == left_on_pc) continue;   // most commands only read: the same start again
        ++tried;
        left = adb.files;
        left_on_pc = std::move(on_pc);
        adb.unplug_at = -1;
        FakeAdb      instead(adb.files);
        const Status off = take_off(instead, copies);
        if (broken.empty() && (!off.ok() || instead.files != original)) broken = "taking it off after " + where + ", " + code_of(off);
        const Status again = job(adb, copies);
        if (broken.empty() && (!again.ok() || !finished(adb.files))) broken = "the try after " + where + ", " + code_of(again);
    }
    check(broken.empty(), name + ": unplugged at any command the game loads its own data or a whole map, trying again finishes, and taking it off brings back every byte (" +
                              (broken.empty() ? std::to_string(tried) + " different states left behind" : broken) + ")");
}

// The real runner, with Windows' own programs in adb's place.
void check_runner() {
    wchar_t        folder[MAX_PATH]{};
    const fs::path system(std::wstring(folder, GetSystemDirectoryW(folder, MAX_PATH)));
    const auto     cmd = quest::make_adb(system / "cmd.exe", nullptr)->run(std::vector<std::string>{"/c", "echo", "said"}, std::chrono::seconds(20));
    check(cmd.ok() && cmd.output.starts_with("said"), "the runner returns what a program prints");
    const auto slow = quest::make_adb(system / "ping.exe", nullptr)->run(std::vector<std::string>{"-n", "30", "127.0.0.1"}, std::chrono::milliseconds(300));
    check(slow.started && slow.timed_out && !slow.ok(), "the runner ends a program that takes too long");
    check(!quest::make_adb(g_scratch / "absent.exe", nullptr)->run({}, std::chrono::seconds(1)).started, "a missing program is reported as not started");
}

// Only the pack of an export that finished goes on the headset, and an export that lost a level writes none.
void check_export_choice() {
    using Stage = ui::JobStage;
    using Target = ui::TargetStatus;
    const fs::path folder = g_scratch / "export", pack = folder / "quest" / "map_lowspec" / "content-map.zip";
    write_file(pack, "a pack");   // left on disk by an export that then failed
    const auto chosen = [&](Stage stage, Target quest, const fs::path& written) {
        ui::ExportOutcome outcome{stage, {}};
        outcome.quest.status = quest;
        outcome.quest.pack = written;
        return ui::headset_pack(outcome, folder);
    };
    BuilderState                   builder;
    const codecs::ResourceEmitter& info = codecs::level_info_emitter();
    builder.add(info.type, static_cast<ResourceNameHash>(static_cast<u64>(rad_hash("map"))), info.layout, std::vector<u8>(64, 0xCD));
    Result<Package>                     rows = seal_package(builder);
    std::vector<quest::QuestEmitOutput> levels;
    if (rows.has_value()) levels.push_back(quest::QuestEmitOutput{std::move(rows.value()), {}, {}, {}});
    const quest::LevelLeftOut left_out[]{{"map_lobby", "its build failed: no compiler"}};
    const std::vector<u8>     stock(kStock.begin(), kStock.end());
    quest::QuestPackRequest   request;
    request.out_file = g_scratch / "short.zip";
    request.pack_id = "map";
    request.version = "1";
    request.levels = levels;
    request.stock_manifest = stock;
    request.stock_manifest_id = 0x2b47aab238f60515;
    request.left_out = left_out;
    const Status      said = quest::write_quest_pack(request);
    const std::string message = said.ok() ? std::string() : said.diagnostics().front().message;
    check(chosen(Stage::Finished, Target::Written, pack) == pack && chosen(Stage::Failed, Target::Written, pack).empty() &&
              chosen(Stage::Finished, Target::Failed, {}).empty() && chosen(Stage::Finished, Target::Written, g_scratch / "elsewhere/content-map.zip").empty() &&
              code_of(said) == "QUEST.PACK.LEVELS_LEFT_OUT" && message.find("map_lobby (its build failed: no compiler)") != std::string::npos &&
              !fs::exists(request.out_file),
          "only a finished export's own pack is installed, and a map that lost a level gets none (" + code_of(said) + ": " + message + ")");
}

void check_script_name() {
    const u64       name = static_cast<u64>(rad_hash("my_arena"));
    std::vector<u8> names_map(256, 0x90), names_none(256, 0x90);   // the compiler splits the name over two instructions
    std::memcpy(names_map.data() + 40, &name, 4);
    std::memcpy(names_map.data() + 51, reinterpret_cast<const char*>(&name) + 4, 4);
    const auto refused = [](std::string_view map, std::span<const u8> dll) {
        const ui::ScriptModule script[]{{"round flow", dll}};
        return ui::replace_script_refusal(map, "mpl_arena_a_lowspec", script);
    };
    const std::optional<Diagnostic> said = refused("my_arena", names_map), unread = refused("my_arena", {});
    check(said && said->message.find("'round flow' loads this map by its own name") != std::string::npos && said->message.find("Its own level") != std::string::npos &&
              unread && unread->message.find("could not be read") != std::string::npos && !refused("my_arena", names_none) && !refused("mpl_arena_a", names_map),
          "a map whose script asks for it by name cannot replace a stock level (" + (said ? said->message : std::string("not refused")) + ")");
}

// A map EchoConstruct 0.3 put into the game's own data.
Files with_old_pack(Files f) {
    const std::string old = manifest_with("old map");
    f[kLive] = old;
    f[kLive + ".stock"] = kStock;
    f[kLive + ".stock.echoconstruct"] = sha256(kStock) + ":" + std::to_string(kStock.size()) + "\n";
    f[kLive + ".echoconstruct"] = sha256(old) + "\n";
    f[kPart + "2"] = "old part 2";
    f[kPart + "2.echoconstruct"] = "EchoConstruct\n";
    return f;
}

void check_changed_meanwhile(const Pack& arena) {
    FakeAdb on(used_headset());
    (void)put_on(on, arena);
    const auto swap = [](std::string& in, const std::string& from, const std::string& to) { in.replace(in.find(from), from.size(), to); };
    swap(on.files[kCdn], "\"newer\"", "\"fetched meanwhile\"");
    swap(on.files[kConfig], "4096", "512");
    FakeAdb      changed(on.files);
    const Status off = take_off(changed);
    const std::string cdn = text_at(changed.files, kCdn), config = text_at(changed.files, kConfig);
    check(off.ok() && lists_none(changed.files) && cdn.find("fetched meanwhile") != std::string::npos && cdn.find(kOfficial) != std::string::npos &&
              cdn.find("2.50") != std::string::npos && config.find("512") != std::string::npos && config.find("password") != std::string::npos &&
              config.find("cdn_manifest") == std::string::npos && !changed.files.contains(kCdn + ".echoconstruct") && !changed.files.contains(kConfig + ".echoconstruct"),
          "what changed while the map was on stays when it comes off (" + code_of(off) + ")");

    Files replaced = on.files;   // CHANGE CONFIG in the game: the runtime then cleans our pack away by itself
    replaced[kConfig] = R"({"cdn_manifest":"https://example.org/mine.json"})";
    replaced[kCdn] = used_headset()[kCdn];
    for (const auto& [path, text] : arena.files) replaced.erase(path);
    FakeAdb      cleaned(replaced);
    const Status nothing = take_off(cleaned);
    check(nothing.ok() && text_at(cleaned.files, kConfig) == replaced[kConfig] && text_at(cleaned.files, kCdn) == replaced[kCdn] &&
              !cleaned.files.contains(kConfig + ".echoconstruct"),
          "a config.json the player replaced is left alone (" + code_of(nothing) + ")");

    FakeAdb failed_starts(on.files);
    std::string& list = failed_starts.files[kCdn];
    const std::size_t entry = list.find("{", list.find("\"in_use\""));
    list.erase(entry, list.find("},", entry) + 2 - entry);
    const Status again = put_on(failed_starts, arena);
    check(again.ok() && code_of(again) == "QUEST.HEADSET.WAS_OFF" && loads(failed_starts.files, arena), "a map the runtime had switched off is on again, and it says so (" + code_of(again) + ")");
}

const std::string kCombat(64, 'd'), kCombatFolder = kEvr + "/cdn/packs/" + kCombat + "/", kCombatPart = "data/rad15/android/packages/" + kId + "_1";
// A headset in use whose combat pack holds `level`.
Files with_combat(const std::string& version, const std::string& level) {
    const Files members{{"data/rad15/android/manifests/" + kId, manifest_with(level, 0x30F7FDE530F8CEA0)}, {kCombatPart, "part of " + level},
                        {"lib/arm64-v8a/lib190ed14fe3da5ed1.so", "a script"}, {"lib/arm64-v8a/libvrapi.so", "effects"}, {"afk/decals.bin", "decals"}};
    Files       f = used_headset();
    std::string index = R"({"format":1,"id":"combat","version":")" + version + R"(","order":10,"season":null,"base_manifest_sha256":{")" + kId + "\":\"" + sha256(kStock) + "\"},\"files\":{";
    for (const auto& [name, text] : members) {
        index += (index.ends_with('{') ? "\"" : ",\"") + name + "\":{\"sha256\":\"" + sha256(text) + "\",\"size\":" + std::to_string(text.size()) + "}";
        f[kCombatFolder + name] = text;
    }
    f[kCombatFolder + "pack.json"] = index += "}}";
    f[kCdn] = R"({"wanted":{},"packs":{"quest/prod/content-combat.zip":")" + kCombat + R"("},"in_use":[{"sha256":")" + kCombat + R"(","pack_json_sha256":")" + sha256(index) + "\"}]}";
    return f;
}

// The combat pack comes along with the game data. Whatever is wrong with it, the game data arrives and an earlier copy stays.
void check_combat_pack() {
    const fs::path root = g_scratch / "with combat", place = root / "combat";
    const Files    good = with_combat("1", "mpl_combat_dyson_lowspec");
    const auto     copy = [&](FakeAdb& adb) {
        quest::HeadsetProgress progress;
        return quest::copy_game_data(adb, root, progress);
    };
    FakeAdb                          headset(good);
    const Result<fs::path>           copied = copy(headset);
    const Result<quest::CombatLayer> layer = quest::open_combat_layer(place);
    const std::string                contents = read_file(root / "combat-contents.txt");
    check(copied.has_value() && copied.diagnostics().empty() && layer.has_value() && layer.value().version == "1" &&
              layer.value().scripts == std::vector<u64>{0x190ED14FE3DA5ED1} && layer.value().base_manifests.at(kId) == sha256(kStock) &&
              read_file(place / kCombatPart) == good.at(kCombatFolder + kCombatPart) && !fs::exists(place / "lib") && !fs::exists(place / "afk") &&
              contents.find("1 levels") != std::string::npos && contents.find("  CGameLevelInfoResource\n") != std::string::npos &&
              contents.find("1 scripts") != std::string::npos && headset.files == good && headset.strange.empty(),
          "the combat pack comes along with the game data, without its libraries (" + code_of(copied) + ")");

    const std::string in_use = "\"in_use\":[{";
    const auto        noted = [&](const std::string& code, const std::string& what, const std::function<void(Files&)>& change) {
        FakeAdb adb(with_combat("2", "mpl_combat_gauss_lowspec"));
        change(adb.files);
        const Result<fs::path>           came = copy(adb);
        const Result<quest::CombatLayer> kept = quest::open_combat_layer(place);
        check(came.has_value() && came.ok() && read_file(came.value() / "manifests" / kId) == kStock && code_of(came) == code && kept.has_value() &&
                  kept.value().version == "1" && !fs::exists(root / "combat.copying"),
              what + ": the game data arrives, and it says (" + (came.diagnostics().empty() ? code_of(came) : came.diagnostics().front().message) + ")");
    };
    noted("QUEST.COMBAT.NONE", "no combat pack", [](Files& f) { f[kCdn] = used_headset()[kCdn]; });
    noted("QUEST.COMBAT.NONE", "no EVR-Runtime", [](Files& f) { std::erase_if(f, [](const auto& file) { return file.first.starts_with(kEvr); }); });
    noted("QUEST.COMBAT.NONE", "combat switched off", [](Files& f) { f[kConfig] = R"({"combat":false})"; });
    noted("QUEST.COMBAT.NONE", "combat only for the snow", [&](Files& f) { f[kCdn].insert(f[kCdn].find(in_use) + in_use.size(), R"("only":["libvrapi.so"],)"); });
    noted("QUEST.COMBAT.DAMAGED", "a damaged part", [](Files& f) { f[kCombatFolder + kCombatPart][0] ^= 1; });
    noted("QUEST.COMBAT.DAMAGED", "a damaged library", [](Files& f) { f[kCombatFolder + "lib/arm64-v8a/lib190ed14fe3da5ed1.so"] = "a scr"; });
    noted("QUEST.COMBAT.DAMAGED", "a list that names a file outside", [](Files& f) {
        std::string& index = f[kCombatFolder + "pack.json"];
        const std::string old = sha256(index);
        index.replace(index.find("afk/decals.bin"), 14, "afk/../../../x");
        f[kCdn].replace(f[kCdn].find(old), old.size(), sha256(index));
    });
    noted("QUEST.COMBAT.HALF_COPIED", "a half-copied pack", [](Files& f) {
        std::erase_if(f, [](const auto& file) { return file.first.starts_with(kCombatFolder); });
        f[kEvr + "/cdn/packs/" + kCombat + ".tmp/pack.json"] = "{}";
    });

    FakeAdb                newer(with_combat("2", "mpl_combat_gauss_lowspec"));
    quest::HeadsetProgress progress;
    std::string& list = newer.files[kCdn];
    list.insert(list.find(in_use) + in_use.size(), R"("only":["lib190ed14fe3da5ed1.so"],"part":"no_lobby",)");
    const bool                       came = quest::copy_combat_pack(newer, root, progress).empty();
    const Result<quest::CombatLayer> now = quest::open_combat_layer(place);
    const int                        first = newer.commands;
    const bool                       again = quest::copy_combat_pack(newer, root, progress).empty();
    check(came && now.has_value() && now.value().version == "2" && again && newer.commands - first < first && !fs::exists(root / "combat.old"),
          "an updated pack takes the old copy's place, also without the lobby's section, and is copied once");

    std::string wrong;
    for (int at = 0; at < first && wrong.empty(); ++at) {
        FakeAdb adb(good);
        adb.unplug_at = at;
        const std::vector<Diagnostic>    notes = quest::copy_combat_pack(adb, root, progress);
        const Result<quest::CombatLayer> kept = quest::open_combat_layer(place);
        if (notes.empty() || !kept.has_value() || kept.value().version != "2") wrong = "command " + std::to_string(at);
    }
    check(wrong.empty(), "unplugged at any command the earlier copy stays whole " + wrong);
    fs::remove(place / kCombatPart);
    check(code_of(quest::open_combat_layer(place)) == "QUEST.COMBAT.NONE", "a copy that lost a file on this PC is not used");
}

void run_checks() {
    check_runner();
    check_combat_pack();
    const Pack arena = make_pack("arena", 2, kStock), lobby = make_pack("lobby", 1, kStock);
    const Files fresh = new_headset(), used = used_headset();
    const auto  arena_on = [&](const Files& f) { return loads(f, arena) && holds(f, {{kLive, kStock}, {kPart + "0", "stock part 0"}}); };
    const auto  none_or = [](const Pack& p) { return [&p](const Files& f) { return lists_none(f) || loads(f, p); }; };

    FakeAdb with_arena(used);
    (void)put_on(with_arena, arena);
    {
        // Each has its own zip and copies, so they run side by side.
        std::vector<std::jthread> checks;
        const auto                unplugged = [&](const std::string& name, const Pack* pack, const Files& before, const Files& original, const Holds& whole, const Holds& finished) {
            checks.emplace_back([=] {
                const fs::path own = g_scratch / "unplugged" / name, copies = own / "pc copies";
                fs::create_directories(own);
                Pack mine = pack ? *pack : Pack{};
                if (pack) fs::copy_file(pack->zip, mine.zip = own / pack->zip.filename());
                const Job job = [&](quest::Adb& a, const fs::path& to) { return pack ? put_on(a, mine, to) : take_off(a, to); };
                check_unplugged(name, copies, before, original, job, whole, finished);
            });
        };
        unplugged("put on, a new headset", &arena, fresh, fresh, none_or(arena), arena_on);
        unplugged("put on, a headset in use", &arena, used, used, none_or(arena),
                  [&](const Files& f) { return arena_on(f) && holds(f, {{kCdn + ".echoconstruct", used.at(kCdn)}, {kConfig + ".echoconstruct", used.at(kConfig)}}); });
        unplugged("a second map", &lobby, with_arena.files, used, [&](const Files& f) { return lists_none(f) || loads(f, arena) || loads(f, lobby); },
                  [&](const Files& f) { return loads(f, lobby) && std::ranges::none_of(arena.files, [&](const auto& file) { return f.contains(file.first); }); });
        unplugged("take off", nullptr, with_arena.files, used, none_or(arena), [&](const Files& f) { return f == used; });
    }

    const Files  old = with_old_pack(used);
    FakeAdb      over_old(old), old_off(old);
    const Status put = put_on(over_old, arena), off = take_off(old_off);
    check(put.ok() && arena_on(over_old.files) && !over_old.files.contains(kPart + "2") && !over_old.files.contains(kLive + ".stock") && off.ok() && old_off.files == used,
          "a map of an earlier version in the game's data goes, by putting one on and by taking it off (" + code_of(put) + ", " + code_of(off) + ")");
    check_changed_meanwhile(arena);
    check_pc_copy(arena, lobby);
    check_failed_check(arena);

    const std::string by_hand = read_file(arena.zip.parent_path() / "INSTALL.txt"), cdn = text_at(with_arena.files, kCdn);
    const std::string line = "\"" + arena.path + "\": \"" + arena.sha + "\"", index = sha256(arena.files.at(kEvr + "/cdn/packs/" + arena.sha + "/pack.json"));
    check(by_hand.find(kEvr) != std::string::npos && by_hand.find("cdn/packs/" + arena.sha + "\n") != std::string::npos && by_hand.find(line) != std::string::npos &&
              by_hand.find("{\"sha256\": \"" + arena.sha + "\", \"pack_json_sha256\": \"" + index + "\"}") != std::string::npos &&
              by_hand.find("\"cdn_manifest\": \"http://127.0.0.1:9/echoconstruct\"") != std::string::npos && loads(with_arena.files, arena),
          "INSTALL.txt names the folder and the lines the button writes");

    check_export_choice();
    check_script_name();

    quest::HeadsetProgress progress;
    FakeAdb                copied_from(old);
    const Result<fs::path> copied = quest::copy_game_data(copied_from, g_scratch / "quest data", progress);
    check(copied.has_value() && read_file(copied.value() / "manifests" / kId) == kStock && fs::is_regular_file(copied.value() / "packages" / (kId + "_1")) &&
              !fs::exists(copied.value() / "packages" / (kId + "_2")) && !fs::exists(g_scratch / "quest data/copying"),
          "the game data copied over an old map is the original game's (" + code_of(copied) + ")");
    FakeAdb updated(used);
    updated.files[kLive] = kUpdated;
    if (copied.has_value()) {
        const Result<bool> same = quest::game_data_matches(with_arena, copied.value()), older = quest::game_data_matches(updated, copied.value());
        check(same.has_value() && same.value() && older.has_value() && !older.value(), "the copy matches this headset, and no longer after an update");
    }
    check(quest::save_headset_log(with_arena, g_scratch / "log" / "headset.txt", progress).ok() && read_file(g_scratch / "log/headset.txt") == "I/EVR: [EVR] ready\n",
          "the runtime's log is saved");

    const auto refused = [&](const std::string& code, const std::string& what, const std::function<void(FakeAdb&)>& arrange) {
        FakeAdb adb(used);
        arrange(adb);
        const Files  before = adb.files;
        const Status said = put_on(adb, arena);
        check(code_of(said) == code && adb.files == before && adb.strange.empty(), what + " is said before anything is written (" + code_of(said) + ")");
    };
    refused("QUEST.HEADSET.NONE", "no headset", [](FakeAdb& a) { a.devices.clear(); });
    refused("QUEST.HEADSET.UNAUTHORISED", "a headset that has not allowed this PC", [](FakeAdb& a) { a.devices = "1WMHH\tunauthorized\n"; });
    refused("QUEST.HEADSET.SEVERAL", "a second headset", [](FakeAdb& a) { a.devices = "1WMHH\tdevice\n2WMHH\tdevice\n"; });
    refused("QUEST.HEADSET.FULL", "a full headset", [](FakeAdb& a) { a.space = "1024"; });
    refused("QUEST.HEADSET.RUNNING", "the game running", [](FakeAdb& a) { a.running = true; });
    refused("QUEST.HEADSET.UPDATED", "another version of the game", [](FakeAdb& a) { a.files[kLive] = kUpdated; });
    refused("QUEST.HEADSET.NO_RUNTIME", "a headset without EVR-Runtime", [](FakeAdb& a) { std::erase_if(a.files, [](const auto& f) { return f.first.starts_with(kEvr); }); });
    refused("QUEST.HEADSET.RUNTIME_OFF", "an EVR-Runtime that is too old", [](FakeAdb& a) { a.files[kEvr + "/state.json"] = R"({"installed":"0.11.14","pending":null})"; });
    refused("QUEST.HEADSET.RUNTIME_OFF", "a runtime switched off by a file", [](FakeAdb& a) { a.files[kEvr + "/evr-off-cdn"] = ""; });
    refused("QUEST.HEADSET.RUNTIME_OFF", "a runtime switched off in its settings", [](FakeAdb& a) { a.files[kConfig] = R"({"cdn":false})"; });
    refused("QUEST.HEADSET.RUNTIME_OFF", "a config.json that can't be read", [](FakeAdb& a) { a.files[kConfig] = "{\"cdn_kbps\":"; });

    Files moved;
    for (const auto& [path, text] : used)
        moved["/sdcard/Android/media/com.readyatdawn.afk/files" + path.substr(kMedia.size())] = text;
    FakeAdb      older_app(moved);
    const Status there = put_on(older_app, arena), back = take_off(older_app);
    check(there.ok() && back.ok() && older_app.files == moved, "the older app's folder is found (" + code_of(there) + ", " + code_of(back) + ")");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::printf("usage: headset_link_tests <scratch>\n");
        return 2;
    }
    g_scratch = fs::absolute(argv[1]);
    if (!test::claim_scratch(g_scratch)) return 1;
    run_checks();
    test::release_scratch(g_scratch);
    std::printf("%s\n", g_failed ? "headset_link: FAILED" : "headset_link: all passed");
    return g_failed ? 1 : 0;
}
