#include <echo/quest/headset_link.hpp>

#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include <echo/distribution/play.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/foundation/stream_sinks.hpp>
#include <echo/quest/combat_layer.hpp>
#include <echo/quest/platform_corpus.hpp>
#include <echo/quest/quest_content_pack.hpp>
#include <echo/scripting/build.hpp>
#include <yyjson.h>

namespace echo::quest {

Result<std::unique_ptr<script::Archive>> open_zip_archive(const std::filesystem::path& zip);   // steps_script.cpp

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

// The app EVR-Runtime's installer makes, then the one from before it.
constexpr std::string_view kGamePackages[] = {"com.readyatdawn.r15", "com.readyatdawn.afk"};
constexpr std::string_view kGameBesideRuntime = "/_data/5932408047/rad15/android";   // the data EVR-Runtime lays packs over
constexpr std::string_view kConfig = "config.json", kState = "cdn.json";
constexpr const char*      kManifestKey = "cdn_manifest";
// Nothing answers there. With a real list of downloads EVR-Runtime would remove every pack that is not on it.
constexpr std::string_view kNoManifest = "http://127.0.0.1:9/echoconstruct";
constexpr std::string_view kOurPacks = "quest/echoconstruct/";   // the runtime reads what follows the second slash
constexpr std::string_view kCombatPack = "/content-combat.zip";   // quest/<channel>/content-combat.zip
constexpr std::string_view kBackup = ".stock";
constexpr std::string_view kBackupRecord = ".stock.echoconstruct";   // "<sha256>:<size>" of the backup, written when it is made
constexpr std::string_view kMarker = ".echoconstruct";
constexpr std::string_view kIncoming = ".echoconstruct-new";   // a file being written; renamed into place when whole
constexpr auto             kQuick = 30s;
constexpr auto             kLong = 30min;   // one package part of up to 2 GB over a slow cable
constexpr const char*      kOldGameFolders = "ls -d /sdcard/readyatdawn/files/_data/*/rad15/android";
constexpr u64              kSpareBytes = 64ull << 20;
constexpr u64              kPcCopyRoom = 1ull << 20;

Status refusal(std::string code, std::string message) {
    return Status(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, std::nullopt}});
}
template <class T>
std::vector<Diagnostic> diagnostics_of(const T& result) { return {result.diagnostics().begin(), result.diagnostics().end()}; }

std::vector<std::string> lines_of(std::string_view text) {
    std::vector<std::string> out;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string_view  line = text.substr(0, end);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
        if (!line.empty()) out.emplace_back(line);
        if (end == std::string_view::npos) break;
        text.remove_prefix(end + 1);
    }
    return out;
}

bool contains(const std::vector<std::string>& in, std::string_view what) { return std::ranges::find(in, what) != in.end(); }

bool is_hex(std::string_view s, std::size_t digits) {
    return s.size() == digits && s.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

std::string with(const std::string& name, std::string_view ending) { return name + std::string(ending); }

// The number of "<id>_<number>", the only form a package part's name takes.
std::optional<u32> part_number(std::string_view name, std::string_view id) {
    if (!name.starts_with(id) || name.size() < id.size() + 2 || name[id.size()] != '_') return std::nullopt;
    u32               number = 0;
    const char* const end = name.data() + name.size();
    const auto [stopped, ec] = std::from_chars(name.data() + id.size() + 1, end, number);
    return ec == std::errc{} && stopped == end ? std::optional(number) : std::nullopt;
}

// ── The runtime's files ─────────────────────────────────────────────────────────────────────────

struct FreeText {
    void operator()(char* p) const { std::free(p); }
};
struct FreeDoc {
    void operator()(yyjson_doc* d) const { yyjson_doc_free(d); }
    void operator()(yyjson_mut_doc* d) const { yyjson_mut_doc_free(d); }
};

// A JSON file of EVR-Runtime's or the player's. Keys and values nobody here knows are kept as they are.
class JsonFile {
public:
    JsonFile() : doc_(yyjson_mut_doc_new(nullptr)) { yyjson_mut_doc_set_root(doc_.get(), yyjson_mut_obj(doc_.get())); }

    static std::optional<JsonFile> read(std::string_view text) {
        if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
        const std::unique_ptr<yyjson_doc, FreeDoc> doc(yyjson_read(text.data(), text.size(), YYJSON_READ_NUMBER_AS_RAW));
        if (!doc || !yyjson_is_obj(yyjson_doc_get_root(doc.get()))) return std::nullopt;
        JsonFile file;
        file.doc_.reset(yyjson_doc_mut_copy(doc.get(), nullptr));
        return file;
    }

    yyjson_mut_val* root() const { return yyjson_mut_doc_get_root(doc_.get()); }
    yyjson_mut_val* get(const char* key) const { return yyjson_mut_obj_get(root(), key); }
    yyjson_mut_val* string(std::string_view text) { return yyjson_mut_strncpy(doc_.get(), text.data(), text.size()); }
    void            put(yyjson_mut_val* object, std::string_view key, yyjson_mut_val* value) { yyjson_mut_obj_put(object, string(key), value); }
    yyjson_mut_val* object() { return yyjson_mut_obj(doc_.get()); }
    yyjson_mut_val* object_at(const char* key) {
        if (!yyjson_mut_is_obj(get(key))) put(root(), key, object());
        return get(key);
    }
    yyjson_mut_val* array_at(const char* key) {
        if (!yyjson_mut_is_arr(get(key))) put(root(), key, yyjson_mut_arr(doc_.get()));
        return get(key);
    }
    std::string text() const {
        std::size_t                           size = 0;
        const std::unique_ptr<char, FreeText> written(yyjson_mut_write(doc_.get(), YYJSON_WRITE_PRETTY_TWO_SPACES, &size));
        return written ? std::string(written.get(), size) + "\n" : std::string();
    }

private:
    std::unique_ptr<yyjson_mut_doc, FreeDoc> doc_;
};

std::string text_of(yyjson_mut_val* v) { return yyjson_mut_is_str(v) ? std::string(yyjson_mut_get_str(v), yyjson_mut_get_len(v)) : std::string(); }

// What a file is without our part of it.
struct Original {
    bool        ours{};    // our part was there
    bool        empty{};   // nothing else is
    std::string text;
};

std::string listed_sha256(yyjson_mut_val* in_use) { return text_of(yyjson_mut_is_obj(in_use) ? yyjson_mut_obj_get(in_use, "sha256") : in_use); }

// The packs cdn.json names: ours by the folder in their path, and everybody else's.
struct ListedPacks {
    std::set<std::string> ours, others, in_use;
};
ListedPacks listed_packs(const JsonFile& cdn) {
    ListedPacks out;
    for (const char* key : {"wanted", "packs"}) {
        std::size_t     i = 0, n = 0;
        yyjson_mut_val *path = nullptr, *sha = nullptr;
        yyjson_mut_val* const paths = cdn.get(key);
        yyjson_mut_obj_foreach(paths, i, n, path, sha) (text_of(path).starts_with(kOurPacks) ? out.ours : out.others).insert(text_of(sha));
    }
    std::size_t           i = 0, n = 0;
    yyjson_mut_val*       one = nullptr;
    yyjson_mut_val* const in_use = cdn.get("in_use");
    yyjson_mut_arr_foreach(in_use, i, n, one) out.in_use.insert(listed_sha256(one));
    return out;
}

Original without_our_pack(JsonFile cdn, const JsonFile*) {
    const ListedPacks listed = listed_packs(cdn);
    Original          out{!listed.ours.empty(), true, {}};
    for (const char* key : {"wanted", "packs"}) {
        yyjson_mut_obj_iter it;
        if (!yyjson_mut_obj_iter_init(cdn.get(key), &it)) continue;
        while (yyjson_mut_val* path = yyjson_mut_obj_iter_next(&it))
            if (text_of(path).starts_with(kOurPacks)) yyjson_mut_obj_iter_remove(&it);
    }
    yyjson_mut_arr_iter it;
    if (yyjson_mut_arr_iter_init(cdn.get("in_use"), &it)) {
        while (yyjson_mut_val* one = yyjson_mut_arr_iter_next(&it)) {
            const std::string sha = listed_sha256(one);
            if (listed.ours.contains(sha) && !listed.others.contains(sha)) yyjson_mut_arr_iter_remove(&it);
        }
    }
    std::size_t     i = 0, n = 0;
    yyjson_mut_val *key = nullptr, *value = nullptr;
    yyjson_mut_val* const root = cdn.root();
    yyjson_mut_obj_foreach(root, i, n, key, value) if (!yyjson_mut_is_ctn(value) || yyjson_mut_get_len(value) > 0) out.empty = false;
    out.text = cdn.text();
    return out;
}

Original with_updates_on(JsonFile config, const JsonFile* backup) {
    Original out;
    out.ours = text_of(config.get(kManifestKey)) == kNoManifest;
    if (out.ours) {
        const std::string before = backup ? text_of(backup->get(kManifestKey)) : std::string();
        if (before.empty()) yyjson_mut_obj_remove_key(config.root(), kManifestKey);
        else config.put(config.root(), kManifestKey, config.string(before));
    }
    out.empty = yyjson_mut_obj_size(config.root()) == 0;
    out.text = config.text();
    return out;
}

std::string with_our_pack(JsonFile cdn, const std::string& path, const std::string& sha256, const std::string& index_sha256) {
    for (const char* key : {"wanted", "packs"}) {
        yyjson_mut_val* const paths = cdn.object_at(key);
        cdn.put(paths, path, cdn.string(sha256));
    }
    yyjson_mut_val* const entry = cdn.object();
    cdn.put(entry, "sha256", cdn.string(sha256));
    cdn.put(entry, "pack_json_sha256", cdn.string(index_sha256));
    yyjson_mut_arr_prepend(cdn.array_at("in_use"), entry);   // the first one that has a script wins
    return cdn.text();
}

std::string with_updates_off(JsonFile config) {
    config.put(config.root(), kManifestKey, config.string(kNoManifest));
    return config.text();
}

// A file on this PC for the time of one copy.
class TempFile {
public:
    TempFile() {
        wchar_t folder[MAX_PATH + 1]{}, name[MAX_PATH + 1]{};
        if (GetTempPathW(MAX_PATH, folder) != 0 && GetTempFileNameW(folder, L"ech", 0, name) != 0) path_ = name;
    }
    ~TempFile() {
        std::error_code ec;
        if (!path_.empty()) fs::remove(path_, ec);
    }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

std::string sha256_of(const fs::path& file) {
    const Result<std::string> sum = script::sha256_of_file(file);
    return sum.has_value() ? sum.value() : std::string();
}
std::string sha256_of_text(const std::string& text) {
    return dist::digest_hex(dist::Digest::Sha256, {reinterpret_cast<const u8*>(text.data()), text.size()});
}
bool is_file(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}

struct PackFile {
    std::string member, sha256;
    u64         size{};
};

// ── The headset ─────────────────────────────────────────────────────────────────────────────────

// One manifest on the headset, by sha256. `ours`: the manifest our last install put there.
struct ManifestState {
    std::string        id, live, backup, ours;
    bool               damaged{};    // the live manifest does not unpack, so the game cannot load it
    bool               recorded{};   // the backup is the one recorded when it was made
    bool               pack_installed() const { return !ours.empty() && live == ours; }
    bool               needs_backup() const { return pack_installed() || damaged; }   // the game's own manifest is the backup
    const std::string& game_sha256() const { return needs_backup() ? backup : live; }
};

// The first failure is kept, and nothing more is sent to the headset after it.
class Headset {
public:
    Headset(Adb& adb, HeadsetProgress* progress) : adb_(adb), progress_(progress) {}

    bool failed() const { return !failure_.message.empty(); }
    void fail(std::string code, std::string message) {
        if (!failed()) failure_ = Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, std::nullopt};
    }
    // What the game on the headset loads now, for the message of a later failure.
    void now_loads(std::string sentence) {
        if (!failed()) loads_ = std::move(sentence);
    }
    Status status() const {
        if (!failed()) return {};
        Diagnostic d = failure_;
        if (!loads_.empty()) d.message += " " + loads_;
        return Status(std::vector<Diagnostic>{std::move(d)});
    }

    void step(std::string text) {
        if (!progress_ || failed()) return;
        ++progress_->step;
        progress_->say(std::move(text));
    }

    void connect() {
        connect_only();
        find_runtime();
    }
    void connect_only() {
        std::vector<std::string> ready;
        std::size_t              unauthorised = 0;
        for (const std::string& line : lines_of(send({"devices"}, kQuick))) {
            const std::size_t tab = line.find('\t');
            if (tab == std::string::npos) continue;
            const std::string state = line.substr(tab + 1);
            if (state == "device") ready.push_back(line.substr(0, tab));
            if (state == "unauthorized") ++unauthorised;
        }
        if (failed()) return;
        if (ready.size() + unauthorised > 1) {   // a phone beside the headset
            std::erase_if(ready, [&](const std::string& serial) {
                serial_ = serial;
                const std::string maker = probe("getprop ro.product.manufacturer");
                return maker.find("Oculus") == std::string::npos && maker.find("Meta") == std::string::npos;
            });
            if (ready.size() > 1 || (ready.empty() && unauthorised == 0))
                return fail("QUEST.HEADSET.SEVERAL", "More than one Android device is connected. Unplug all but the headset.");
        }
        if (ready.empty()) {
            return unauthorised > 0 ? fail_unauthorised()
                                    : fail("QUEST.HEADSET.NONE", "No headset was found. Plug it in with a USB cable, turn it on, and check that "
                                                                 "developer mode is on in the Meta Horizon phone app.");
        }
        serial_ = ready.front();
    }

    void refuse_running_game() {
        if (!lines_of(probe("pidof " + std::string(kGamePackages[0]) + " " + std::string(kGamePackages[1]))).empty())
            fail("QUEST.HEADSET.RUNNING", "Echo VR is running on the headset. Quit it there, then try again.");
    }

    const std::string& serial() const { return serial_; }

    // EVR-Runtime's folder; empty when the headset has none.
    const std::string&    runtime() const { return runtime_; }
    std::string           cdn() const { return runtime_ + "/cdn"; }
    std::string           packs() const { return runtime_ + "/cdn/packs"; }
    std::set<std::string> names(const std::string& folder) { return list(folder); }
    // The packs EchoConstruct made, wherever they came from.
    std::set<std::string> packs_made_here() {
        std::set<std::string> out;
        const std::string     start = packs() + "/";
        for (const std::string& line : lines_of(probe("grep -lF '\"echoconstruct\":' " + start + "*/" + std::string(kContentIndex))))
            if (line.starts_with(start)) out.insert(line.substr(start.size(), line.find('/', start.size()) - start.size()));
        return out;
    }
    bool holds(const std::string& folder, const std::vector<PackFile>& files) {
        return std::ranges::all_of(files, [&](const PackFile& f) { return probe("sha256sum " + quoted(folder + "/" + f.member), kLong).starts_with(f.sha256); });
    }

    // The game data: beside EVR-Runtime when it is there, else wherever the game keeps it.
    void find_game() {
        if (failed()) return;
        const std::string beside = game_beside_runtime();
        if (!beside.empty()) folder_ = beside;
        else find_game_folder();
    }
    void use_game_beside_runtime() {
        if (failed()) return;
        folder_ = game_beside_runtime();
        if (folder_.empty()) fail("QUEST.HEADSET.NO_GAME", "Echo VR's game data was not found beside EVR-Runtime on the headset. Start Echo VR there once, then try again.");
    }
    void use_game_folder(std::string folder) { folder_ = std::move(folder); }
    // The game folders an earlier EchoConstruct put a map into.
    std::vector<std::string> changed_game_folders() {
        std::vector<std::string> folders;
        if (std::string beside = game_beside_runtime(); !beside.empty()) folders.push_back(std::move(beside));
        for (const std::string& line : lines_of(probe(kOldGameFolders)))
            if (std::string folder = game_folder(line); !folder.empty() && !contains(folders, folder)) folders.push_back(std::move(folder));
        if (folders.empty() && runtime_.empty()) {
            find_game_folder();
            if (!failed()) folders.push_back(folder_);
        }
        std::erase_if(folders, [&](const std::string& folder) {
            return std::ranges::none_of(list(folder + "/manifests"), [](const std::string& name) { return name.ends_with(kMarker) || name.ends_with(kBackup); });
        });
        return folders;
    }

    std::string           manifest(const std::string& name) const { return folder_ + "/manifests/" + name; }
    std::string           package(const std::string& name) const { return folder_ + "/packages/" + name; }
    std::set<std::string> packages() { return list(folder_ + "/packages"); }

    std::vector<ManifestState> states() {
        const std::set<std::string> names = list(folder_ + "/manifests");
        std::vector<ManifestState>  out;
        for (const std::string& name : names) {
            if (!is_hex(name, 16)) continue;
            ManifestState m{name, sha256(manifest(name)), {}, {}};
            if (names.contains(with(name, kBackup))) m.backup = sha256(manifest(with(name, kBackup)));
            if (names.contains(with(name, kMarker))) m.ours = shell("cat " + quoted(manifest(with(name, kMarker)))).substr(0, 64);
            if (m.backup.empty()) {
                if (m.pack_installed())
                    fail("QUEST.HEADSET.NO_BACKUP", "The backup of the original game is gone from the headset, so it cannot be put back. Reinstall Echo VR there.");
            } else {
                m.damaged = m.live != m.backup && !m.pack_installed() && !unpacks(manifest(name));
                if (m.needs_backup() || m.live == m.backup) check_backup(m, names.contains(with(name, kBackupRecord)));
            }
            out.push_back(std::move(m));
        }
        if (out.empty()) fail("QUEST.HEADSET.NO_GAME", "The game folder on the headset holds no game data. Start Echo VR there once, then try again.");
        return out;
    }

    std::string sha256(const std::string& path) {
        const std::string sum = shell("sha256sum " + quoted(path), kLong).substr(0, 64);
        if (!is_hex(sum, 64)) fail("QUEST.HEADSET.FAILED", "The headset did not answer as expected while checking a file.");
        return sum;
    }
    u64 size(const std::string& path) { return number(shell("stat -c %s " + quoted(path))); }
    u64 free_bytes(const std::string& folder) {
        // Filesystem, size, used, available, use%, mount point
        const std::vector<std::string> lines = lines_of(shell("df -k " + quoted(folder)));
        std::vector<std::string>       words;
        if (!lines.empty()) {
            std::string spaced = lines.back();
            std::ranges::replace(spaced, ' ', '\n');
            words = lines_of(spaced);
        }
        const auto percent = std::ranges::find_if(words, [](const std::string& w) { return w.ends_with('%'); });
        if (percent == words.begin() || percent == words.end()) {
            fail("QUEST.HEADSET.FAILED", "The headset did not say how much space is free.");
            return 0;
        }
        return number(*std::prev(percent)) * 1024;
    }

    // What a folder holds; 0 when it is not there.
    u64  folder_bytes(const std::string& folder) { return number(probe("du -sk " + quoted(folder))) * 1024; }
    void make_folder(const std::string& folder) { shell("mkdir -p " + quoted(folder)); }
    void remove_folder(const std::string& folder) { shell("rm -rf " + quoted(folder), kLong); }
    void remove_empty_folders() {
        probe("rmdir " + quoted(packs()));   // refuses one that holds something
        probe("rmdir " + quoted(cdn()));
    }
    void remove(const std::string& path) { shell("rm -f " + quoted(path)); }
    void rename(const std::string& from, const std::string& to) { shell("mv -f " + quoted(from) + " " + quoted(to)); }
    // Reads back what the headset holds now.
    void expect(const std::string& path, const std::string& sha) {
        if (sha256(path) != sha) fail("QUEST.HEADSET.FAILED", "The headset did not keep a file as it was written. Try again.");
    }
    // `to` is never seen half written: the bytes arrive beside it, are checked, and are renamed into place.
    void copy(const std::string& from, const std::string& to, const std::string& sha) {
        shell("cp " + quoted(from) + " " + quoted(with(to, kIncoming)), kLong);
        place(to, sha);
    }
    void push(const fs::path& from, const std::string& to, const std::string& sha) {
        send({"-s", serial_, "push", path_utf8(from), with(to, kIncoming)}, kLong);
        place(to, sha);
    }
    std::string read(const std::string& path) {
        const TempFile here;
        pull(path, here.path());
        const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(here.path());
        if (!bytes.has_value()) fail_on_pc();
        return failed() ? std::string() : std::string(bytes.value().begin(), bytes.value().end());
    }
    void write(const std::string& path, const std::string& text) {
        const TempFile here;
        std::ofstream  out(here.path(), std::ios::binary | std::ios::trunc);
        out << text;
        out.close();
        if (!out) fail_on_pc();
        push(here.path(), path, sha256_of(here.path()));
    }
    // What EVR-Runtime wrote down since the headset was started. Only its own lines: others can hold a password.
    std::string log() { return shell("logcat -d -v time -s EVR:V", 2min); }
    void pull(const std::string& from, const fs::path& to) { send({"-s", serial_, "pull", from, path_utf8(to)}, kLong); }
    void flush() { shell("sync", kLong); }

private:
    static std::string quoted(const std::string& path) { return "'" + path + "'"; }   // consider refuses a quote

    static u64 number(std::string_view text) {
        u64 value = 0;
        std::from_chars(text.data(), text.data() + text.size(), value);
        return value;
    }

    void fail_on_pc() { fail("QUEST.HEADSET.PC_WRITE", "Windows did not let the editor write in its temporary folder."); }
    void fail_unauthorised() {
        fail("QUEST.HEADSET.UNAUTHORISED", "Put the headset on and choose Allow in the \"Allow USB debugging\" box, then try again.");
    }

    void place(const std::string& to, const std::string& sha) {
        const std::string incoming = with(to, kIncoming);
        if (sha256(incoming) != sha) fail("QUEST.HEADSET.FAILED", "A file arrived damaged on the headset. Try again, or use another cable.");
        flush();   // a power loss after the rename must not leave an empty file under the new name
        rename(incoming, to);
    }

    // Whether the manifest at `path` unpacks. True when it could not be fetched: that has already failed the job.
    bool unpacks(const std::string& path) {
        const std::string file = read(path);
        return failed() || unwrap_manifest_file({reinterpret_cast<const u8*>(file.data()), file.size()}).has_value();
    }

    void check_backup(ManifestState& m, bool has_record) {
        const std::string backup = manifest(with(m.id, kBackup));
        const std::string text = has_record ? shell("cat " + quoted(manifest(with(m.id, kBackupRecord)))) : std::string();
        const bool        whole_record = text.size() > 65 && text[64] == ':' && is_hex(text.substr(0, 64), 64);
        m.recorded = whole_record && text.starts_with(m.backup) && number(std::string_view(text).substr(65)) == size(backup);
        // Without a usable record, a backup that unpacks is taken as good.
        if (!m.recorded && (whole_record || !unpacks(backup)))
            fail("QUEST.HEADSET.BACKUP_DAMAGED", "The backup of the original game on the headset is damaged, so it was not used. Reinstall Echo VR there.");
    }

    std::set<std::string> list(const std::string& folder) {
        const std::vector<std::string> names = lines_of(shell("ls -1 " + quoted(folder)));
        return {names.begin(), names.end()};
    }

    std::string shell(const std::string& command, std::chrono::milliseconds timeout = kQuick) {
        return send({"-s", serial_, "shell", command}, timeout);
    }
    // For a command whose failure is an answer, such as ls of a folder that may not be there.
    std::string probe(const std::string& command, std::chrono::milliseconds timeout = kQuick) {
        return send({"-s", serial_, "shell", command}, timeout, true);
    }

    std::string send(const std::vector<std::string>& arguments, std::chrono::milliseconds timeout, bool may_fail = false) {
        if (stopped()) return {};
        AdbResult r = adb_.run(arguments, timeout);
        if (stopped()) return {};
        const auto says = [&](std::string_view text) { return r.output.find(text) != std::string::npos; };
        if (!r.started) {
            fail("QUEST.HEADSET.ADB", "Windows could not start adb, the tool that copies files to the headset.");
        } else if (r.timed_out) {
            fail("QUEST.HEADSET.TIMEOUT", "The headset stopped answering. Check the cable, wake the headset, and try again.");
        } else if (!r.ok()) {
            if (says("device unauthorized")) {
                fail_unauthorised();
            } else if (says("error: device") || says("no devices") || says("error: closed") || says("device offline") || says("protocol fault")) {
                fail("QUEST.HEADSET.UNPLUGGED", "The headset was unplugged or stopped answering. Plug it in and try again.");
            } else if (says("No space left")) {
                fail("QUEST.HEADSET.FULL", "The headset is full. Delete something on it and try again.");
            } else if (!may_fail) {
                const std::vector<std::string> lines = lines_of(r.output);
                fail("QUEST.HEADSET.FAILED", "The headset refused a step" + (lines.empty() ? std::string(".") : ": " + lines.back() + "."));
            }
        }
        return failed() ? std::string() : std::move(r.output);
    }

    bool stopped() {
        if (progress_ && progress_->cancel) fail("QUEST.HEADSET.CANCELLED", "Stopped.");
        return failed();
    }

    void find_runtime() {
        if (failed()) return;
        std::string command = "ls -d";
        for (const std::string_view package : kGamePackages) command += " " + quoted(media_folder(package) + "/EVR");
        const std::vector<std::string> there = lines_of(probe(command));
        for (const std::string_view package : kGamePackages)
            if (const std::string folder = media_folder(package) + "/EVR"; runtime_.empty() && contains(there, folder)) runtime_ = folder;
    }
    static std::string media_folder(std::string_view package) { return "/sdcard/Android/media/" + std::string(package) + "/files"; }

    // `folder` when it holds game data; empty when it doesn't.
    std::string game_folder(std::string folder) {
        for (std::size_t at; (at = folder.find("//")) != std::string::npos;) folder.erase(at, 1);
        if (!folder.starts_with('/') || folder.find('\'') != std::string::npos) return {};
        const std::vector<std::string> both = lines_of(probe("ls -d " + quoted(folder + "/manifests") + " " + quoted(folder + "/packages")));
        return contains(both, folder + "/manifests") && contains(both, folder + "/packages") ? folder : std::string();
    }
    std::string game_beside_runtime() {
        return runtime_.empty() ? std::string() : game_folder(runtime_.substr(0, runtime_.rfind('/')) + std::string(kGameBesideRuntime));
    }

    void find_game_folder() {
        std::vector<std::string> found;
        const auto               consider = [&](std::string folder) {
            if (std::string game = game_folder(std::move(folder)); !game.empty() && !contains(found, game)) found.push_back(std::move(game));
        };
        for (const std::string& line : lines_of(probe(kOldGameFolders))) consider(line);
        if (found.empty()) {
            constexpr std::string_view kTail = "/manifests";
            // The last slash: /sdcard is a link, which find does not follow without it.
            for (const std::string& line : lines_of(probe("find /sdcard/ -type d -name manifests", 2min)))
                if (line.ends_with(kTail) && line.find("/files/EVR/") == std::string::npos) consider(line.substr(0, line.size() - kTail.size()));
        }
        if (found.size() == 1) {
            folder_ = found.front();
            return;
        }
        if (found.size() > 1)
            return fail("QUEST.HEADSET.NO_GAME", "The headset holds Echo VR's game data in more than one folder: " + found[0] + " and " + found[1] + ".");
        for (const std::string& line : lines_of(probe("ls /sdcard/Android/obb/" + std::string(kGamePackages[0]))))
            if (line.ends_with(".obb"))
                return fail("QUEST.HEADSET.OBB", "This headset keeps Echo VR's game data in one .obb file, and EchoConstruct can only add a map to "
                                                 "game data kept as folders.");
        fail("QUEST.HEADSET.NO_GAME", "Echo VR's game data was not found on the headset. Install Echo VR there and start it once, then try again.");
    }

    Adb&             adb_;
    HeadsetProgress* progress_;
    std::string      serial_, folder_, runtime_;
    Diagnostic       failure_{};
    std::string      loads_{"Nothing the game loads was changed."};
};

// ── Our pack in EVR-Runtime's folder ────────────────────────────────────────────────────────────

// What of ours is there. The names come from one look; every change follows them.
struct Findings {
    std::set<std::string> root, cdn, packs;   // the names in the folder, in cdn/ and in cdn/packs/
    std::set<std::string> folders;            // our packs, listed or not, whole or half copied
    bool                  switched_off{};     // our pack is listed, but not in use
};

Findings look(Headset& h) {
    Findings out;
    out.root = h.names(h.runtime());
    if (out.root.contains("cdn")) out.cdn = h.names(h.cdn());
    if (out.cdn.contains("packs")) out.packs = h.names(h.packs());
    ListedPacks listed;
    if (out.cdn.contains(std::string(kState))) {
        if (const std::optional<JsonFile> cdn = JsonFile::read(h.read(h.cdn() + "/" + std::string(kState)))) listed = listed_packs(*cdn);
    }
    const std::set<std::string> made_here = out.packs.empty() ? std::set<std::string>() : h.packs_made_here();
    for (const std::string& name : out.packs) {
        const bool half = name.size() == 64 + kMarker.size() && name.ends_with(kMarker) && is_hex(name.substr(0, 64), 64);
        if (half || (is_hex(name, 64) && !listed.others.contains(name) && (listed.ours.contains(name) || made_here.contains(name)))) out.folders.insert(name);
    }
    out.switched_off = std::ranges::any_of(listed.ours, [&](const std::string& sha) { return !listed.in_use.contains(sha); });
    return out;
}

// One of the two files we change: what the headset holds, and what it held before our part went in.
struct ChangedFile {
    std::optional<std::string> live, backup, original;
};

// The backup is the original when nothing else changed since; otherwise only our part goes.
ChangedFile changed_file(Headset& h, const std::string& folder, std::string_view file, const std::set<std::string>& names,
                         Original (*without_ours)(JsonFile, const JsonFile*)) {
    const std::string name(file), live = folder + "/" + name;
    ChangedFile       out;
    if (names.contains(with(name, kMarker))) out.backup = h.read(with(live, kMarker));
    if (names.contains(name)) out.live = h.read(live);
    out.original = out.live;
    if (h.failed()) return out;
    const std::optional<JsonFile> backup = out.backup ? JsonFile::read(*out.backup) : std::nullopt;
    std::optional<JsonFile>       now = out.live ? JsonFile::read(*out.live) : std::nullopt;
    if (!now) {   // gone or damaged
        if (backup) out.original = out.backup;
        return out;
    }
    const Original before = without_ours(std::move(*now), backup ? &*backup : nullptr);
    if (!before.ours) return out;
    const std::optional<JsonFile> kept = JsonFile::read(before.text);
    if (backup && kept && yyjson_mut_equals(kept->root(), backup->root())) out.original = out.backup;
    else if (!out.backup && before.empty) out.original.reset();
    else out.original = before.text;
    return out;
}

void put_file_back(Headset& h, const std::string& folder, std::string_view file, const std::set<std::string>& names,
                   Original (*without_ours)(JsonFile, const JsonFile*)) {
    const std::string name(file), live = folder + "/" + name, saved = with(live, kMarker);
    if (names.contains(with(name, kIncoming))) h.remove(with(live, kIncoming));
    if (names.contains(with(with(name, kMarker), kIncoming))) h.remove(with(saved, kIncoming));
    const ChangedFile now = changed_file(h, folder, file, names, without_ours);
    if (h.failed()) return;
    if (now.backup && now.original == now.backup) return h.rename(saved, live);
    if (now.live && !now.original) h.remove(live);
    else if (now.original != now.live) h.write(live, *now.original);
    if (now.backup) h.remove(saved);
}

fs::path pc_copy_folder(const Headset& h, const fs::path& pc_copies) {
    std::string name = h.serial();   // "192.168.0.5:5555" for a headset without a cable
    std::ranges::replace_if(name, [](char c) { return !std::isalnum(static_cast<unsigned char>(c)) && c != '-'; }, '_');
    return pc_copies / (name.empty() ? "headset" : name);   // never the folder of every headset's copies
}

// Where the last copy waits while a new one takes its place.
fs::path older_pc_copy(const fs::path& folder) { return fs::path(folder).concat(L".old"); }

// The player's two files on this PC, read back and compared before anything on the headset changes.
void keep_pc_copy(Headset& h, const Findings& found, const fs::path& pc_copies) {
    const fs::path  folder = pc_copy_folder(h, pc_copies), incoming = fs::path(folder).concat(L".new"), older = older_pc_copy(folder);
    std::error_code ec, stuck;
    if (!fs::exists(folder, ec) && fs::exists(older, ec)) fs::rename(older, folder, stuck);   // the editor ended between the two renames below
    fs::remove_all(incoming, ec);
    fs::create_directories(incoming, ec);
    bool       kept = !stuck && !ec;
    u64        bytes = 0;
    const auto arrived = [&](const std::optional<std::string>& text, const std::string& path) {
        if (text && h.sha256(path) != sha256_of_text(*text)) h.fail("QUEST.HEADSET.FAILED", "A file did not arrive whole from the headset. Try again.");
    };
    const auto keep = [&](const std::string& from, std::string_view name, const std::set<std::string>& names, Original (*without_ours)(JsonFile, const JsonFile*)) {
        const std::string live = from + "/" + std::string(name);
        const ChangedFile now = changed_file(h, from, name, names, without_ours);
        arrived(now.live, live);
        arrived(now.backup, with(live, kMarker));
        if (h.failed()) return;
        if (!now.original) {   // lost on the headset since our map went on: the older copy is the only one
            if (is_file(folder / name)) kept = fs::copy_file(folder / name, incoming / name, ec) && kept;
            return;
        }
        bytes += now.original->size();
        std::ofstream out(incoming / name, std::ios::binary | std::ios::trunc);
        out << *now.original;
        out.close();
        kept = kept && out && sha256_of(incoming / name) == sha256_of_text(*now.original);
    };
    keep(h.runtime(), kConfig, found.root, with_updates_on);
    keep(h.cdn(), kState, found.cdn, without_our_pack);
    if (kept && !h.failed()) {
        // The older copy can be the only one of a file the headset lost: it goes only when the new one has its place.
        fs::remove_all(older, ec);
        if (!ec && fs::exists(folder, ec)) fs::rename(folder, older, ec);
        if (!ec) fs::rename(incoming, folder, ec);
        if (!ec) {
            fs::remove_all(older, ec);
            return;
        }
        std::error_code back;
        if (!fs::exists(folder, back)) fs::rename(older, folder, back);
    }
    fs::remove_all(incoming, ec);
    const fs::space_info room = fs::space(pc_copies, ec);
    if (!ec && room.available < bytes + kPcCopyRoom)
        h.fail("QUEST.HEADSET.PC_FULL", "This PC has no room for a copy of the headset's settings. Free some space on the drive of " + path_utf8(pc_copies) + ", then try again.");
    else h.fail("QUEST.HEADSET.PC_WRITE", "Windows did not let the editor keep a copy of the headset's settings in " + path_utf8(pc_copies) + ".");
}

// The list goes first, so the game never loads half a pack. `keep`: a pack folder that stays.
void take_our_pack_off(Headset& h, const Findings& found, const std::string& keep = {}) {
    put_file_back(h, h.cdn(), kState, found.cdn, without_our_pack);
    for (const std::string& name : found.folders)
        if (name != keep) h.remove_folder(h.packs() + "/" + name);
    put_file_back(h, h.runtime(), kConfig, found.root, with_updates_on);
    h.flush();
}

// Why EVR-Runtime would not load a map from this folder; empty when it does.
std::string runtime_refusal(Headset& h, const Findings& found) {
    for (const char* name : {"evr-disable", "evr-off-cdn", "evr-look-cdn"})
        if (found.root.contains(name))
            return std::string("EVR-Runtime on the headset is switched off by the file ") + name + " in its folder. Delete that file there, then try again.";
    if (found.root.contains("state.json")) {
        const std::optional<JsonFile> state = JsonFile::read(h.read(h.runtime() + "/state.json"));
        std::string                   version;
        if (state) version = text_of(state->get("pending"));   // the next start of the game runs it
        if (state && version.empty()) version = text_of(state->get("installed"));
        if (!version.empty() && version.starts_with("0."))
            return "The headset has EVR-Runtime " + version + ", which is too old for maps. Update it in the game's UPDATES menu, then try again.";
    }
    if (found.root.contains(std::string(kConfig))) {
        const std::optional<JsonFile> config = JsonFile::read(h.read(h.runtime() + "/" + std::string(kConfig)));
        if (config && yyjson_mut_is_false(config->get("cdn")))
            return "EVR-Runtime's downloads are switched off on the headset (\"cdn\": false in its config.json), and maps come with them. Switch them on, then try again.";
        if (!config && !found.root.contains(with(std::string(kConfig), kMarker)))
            return "EVR-Runtime's config.json on the headset can't be read, so nothing was changed. Repair or delete it, then try again.";
    }
    if (found.cdn.contains(std::string(kState)) && !found.cdn.contains(with(std::string(kState), kMarker)) &&
        !JsonFile::read(h.read(h.cdn() + "/" + std::string(kState))))
        return "EVR-Runtime's list of downloads on the headset can't be read, so nothing was changed. Start Echo VR there once, then try again.";
    return {};
}

// ── EVR-Runtime's combat pack ───────────────────────────────────────────────────────────────────

struct CombatPack {
    std::string sha256, index_sha256;   // its folder in cdn/packs/, and its pack.json
};

// The combat pack the next start of the game uses; nothing when combat is off.
std::optional<CombatPack> combat_in_use(const std::optional<JsonFile>& config, const std::optional<JsonFile>& cdn) {
    if (!cdn || (config && (yyjson_mut_is_false(config->get("combat")) || yyjson_mut_is_false(config->get("cdn"))))) return std::nullopt;
    std::set<std::string> combat;
    std::size_t           i = 0, n = 0;
    for (const char* key : {"wanted", "packs"}) {
        yyjson_mut_val *path = nullptr, *sha = nullptr;
        yyjson_mut_val* const paths = cdn->get(key);
        yyjson_mut_obj_foreach(paths, i, n, path, sha) if (text_of(path).ends_with(kCombatPack)) combat.insert(text_of(sha));
    }
    yyjson_mut_val*       one = nullptr;
    yyjson_mut_val* const in_use = cdn->get("in_use");
    yyjson_mut_arr_foreach(in_use, i, n, one) {
        const std::string sha = listed_sha256(one);
        if (!is_hex(sha, 64) || !combat.contains(sha)) continue;
        // With "only" it is there for the Christmas lobby's snow, unless just the lobby's Combat section was removed.
        if (yyjson_mut_obj_get(one, "only") && text_of(yyjson_mut_obj_get(one, "part")) != "no_lobby") return std::nullopt;
        return CombatPack{sha, text_of(yyjson_mut_obj_get(one, "pack_json_sha256"))};
    }
    return std::nullopt;
}

// Fills `copying` and makes it `root`/combat, unless that already is the headset's pack.
void fetch_combat_pack(Headset& h, const fs::path& root, const fs::path& copying, HeadsetProgress& progress) {
    const Findings found = h.runtime().empty() ? Findings{} : look(h);
    const auto     read = [&](const std::set<std::string>& names, const std::string& folder, std::string_view file) {
        return names.contains(std::string(file)) ? JsonFile::read(h.read(folder + "/" + std::string(file))) : std::nullopt;
    };
    const std::optional<JsonFile>   config = read(found.root, h.runtime(), kConfig), cdn = read(found.cdn, h.cdn(), kState);
    const std::optional<CombatPack> pack = combat_in_use(config, cdn);
    // Our own map keeps the runtime from downloading anything.
    const std::string first = config && text_of(config->get(kManifestKey)) == kNoManifest ? " Take your map off the headset first." : "";
    if (!pack) return h.fail("QUEST.COMBAT.NONE", combat_needed("Combat maps need") + first);

    const fs::path            place = root / "combat";
    const Result<CombatLayer> here = open_combat_layer(place);
    if (here.has_value() && sha256_of(place / kContentIndex) == pack->index_sha256) return;

    if (!found.packs.contains(pack->sha256))
        return h.fail("QUEST.COMBAT.HALF_COPIED", "Echo Combat is only half copied on the headset. Start Echo VR there once with Wi-Fi on, then try again." + first);
    const std::string from = h.packs() + "/" + pack->sha256;
    const auto        damaged = [&] {
        h.fail("QUEST.COMBAT.DAMAGED", "Echo Combat on the headset is damaged. Delete the folder cdn/packs/" + pack->sha256 +
                                           " in EVR-Runtime's folder there, start Echo VR once with Wi-Fi on, then try again." + first);
    };
    if (!h.names(from).contains(std::string(kContentIndex))) return damaged();
    const std::string         index = h.read(from + "/" + std::string(kContentIndex));
    const Result<ContentPack> listed = parse_combat_pack(index);
    if (sha256_of_text(index) != pack->index_sha256 || !listed.has_value()) return damaged();

    std::vector<PackFile> all, data;
    u64                   total = 0;
    for (const auto& [member, file] : listed.value().files) {
        all.push_back({member, file.sha256, file.size});
        if (!is_combat_data(member)) continue;
        data.push_back(all.back());
        total += file.size;
    }
    progress.say("Checking Echo Combat on the headset");
    if (!h.holds(from, all)) return damaged();

    const auto not_written = [&] { h.fail("QUEST.HEADSET.PC_WRITE", "Windows did not let the editor write in " + path_utf8(root) + "."); };
    std::error_code ec;
    fs::create_directories(copying, ec);
    const fs::space_info room = fs::space(copying, ec);
    if (ec) return not_written();
    if (room.available < total + kSpareBytes)
        return h.fail("QUEST.HEADSET.PC_FULL", "Echo Combat needs " + script::megabytes(total) + " on the drive of " + path_utf8(root) + ", which has " +
                                                   script::megabytes(room.available) + " free.");
    progress.steps += static_cast<int>(data.size());
    for (std::size_t i = 0; i < data.size() && !h.failed(); ++i) {
        h.step("Copying Echo Combat to this PC, file " + std::to_string(i + 1) + " of " + std::to_string(data.size()));
        const fs::path to = copying / path_from_utf8(data[i].member);
        fs::create_directories(to.parent_path(), ec);
        h.pull(from + "/" + data[i].member, to);
        if (!h.failed() && sha256_of(to) != data[i].sha256) h.fail("QUEST.HEADSET.FAILED", "A file did not arrive whole from the headset. Try again.");
    }
    if (h.failed()) return;
    std::ofstream out(copying / kContentIndex, std::ios::binary | std::ios::trunc);
    out << index;
    out.close();
    if (!out) return not_written();

    // The older copy goes only when the new one has its place.
    const fs::path older = root / "combat.old";
    fs::remove_all(older, ec);
    if (fs::exists(place, ec)) fs::rename(place, older, ec);
    if (!ec) fs::rename(copying, place, ec);
    if (ec) {
        std::error_code back;
        if (!fs::exists(place, back)) fs::rename(older, place, back);
        return not_written();
    }
    fs::remove_all(older, ec);
}

std::vector<Diagnostic> take_combat_along(Headset& h, const fs::path& root, HeadsetProgress& progress) {
    h.now_loads({});
    progress.say("Looking for Echo Combat on the headset");
    const fs::path copying = root / "combat.copying";
    std::error_code ec;
    fs::remove_all(copying, ec);
    fetch_combat_pack(h, root, copying, progress);
    fs::remove_all(copying, ec);

    std::vector<Diagnostic> notes = diagnostics_of(h.status());
    for (Diagnostic& note : notes) {
        note.severity = Severity::Info;
        if (!note.code.starts_with("QUEST.COMBAT.")) note.message = "Echo Combat was not copied. " + note.message;
    }
    if (!notes.empty()) return notes;
    const fs::path contents = root / "combat-contents.txt";
    if (const Result<CombatLayer> layer = open_combat_layer(root / "combat"); layer.has_value()) {
        const Result<std::string> text = combat_layer_contents(layer.value());
        std::ofstream(contents, std::ios::binary | std::ios::trunc)
            << (text.has_value() ? text.value() : "The pack's manifest does not read: " + text.diagnostics().front().message + "\n");
    }
    return notes;
}

std::string folder_of(const std::string& path) { return path.substr(0, path.rfind('/')); }

// ── A pack of ours from an earlier version, inside the game's own data ──────────────────────────

// Our package parts of manifest `id`: the names that carry a marker.
std::vector<std::string> marked_parts(const std::set<std::string>& packages, const std::string& id) {
    std::vector<std::string> out;
    for (const std::string& name : packages) {
        if (!name.ends_with(kMarker)) continue;
        std::string part = name.substr(0, name.size() - kMarker.size());
        if (part_number(part, id)) out.push_back(std::move(part));
    }
    return out;
}

// The marker goes last, so a part that is left behind is still known as ours.
void remove_part(Headset& h, const std::string& part) {
    h.remove(h.package(with(part, kIncoming)));
    h.remove(h.package(part));
    h.remove(h.package(with(part, kMarker)));
}

// Returns whether the game was updated over an old pack: then nothing says which parts are the game's now, and all stay.
bool remove_old_packs(Headset& h) {
    bool updated = false;
    for (const std::string& folder : h.changed_game_folders()) {
        h.use_game_folder(folder);
        const std::vector<ManifestState> states = h.states();
        const std::set<std::string>      packages = h.packages();
        for (const ManifestState& m : states) {
            if (m.backup.empty()) continue;
            if (!m.needs_backup() && m.live != m.backup) {
                updated = true;
                continue;
            }
            if (m.needs_backup()) {
                h.copy(h.manifest(with(m.id, kBackup)), h.manifest(m.id), m.backup);
                h.flush();
                h.expect(h.manifest(m.id), m.backup);
                h.now_loads("The original game is back on the headset.");
            }
            for (const std::string& part : marked_parts(packages, m.id)) remove_part(h, part);
            h.remove(h.manifest(with(m.id, kMarker)));
            for (const std::string& name : h.names(folder + "/manifests"))   // from before an update of the game
                if (name.starts_with(m.id + std::string(kBackup) + "-")) h.remove(h.manifest(name));
            h.remove(h.manifest(with(m.id, kBackupRecord)));
            h.remove(h.manifest(with(m.id, kBackup)));
        }
    }
    return updated;
}

// ── adb ─────────────────────────────────────────────────────────────────────────────────────────

struct Handle {
    HANDLE h{INVALID_HANDLE_VALUE};
    ~Handle() {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};

class ProcessAdb final : public Adb {
public:
    ProcessAdb(fs::path exe, const std::atomic<bool>* cancel) : exe_(std::move(exe)), cancel_(cancel) {}

    AdbResult run(std::span<const std::string> arguments, std::chrono::milliseconds timeout) override {
        AdbResult out;
        // A file, not a pipe: the adb server the first call starts keeps the handle, and a pipe would never end.
        wchar_t folder[MAX_PATH + 1]{}, name[MAX_PATH + 1]{};
        if (GetTempPathW(MAX_PATH, folder) == 0 || GetTempFileNameW(folder, L"adb", 0, name) == 0) return out;
        SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
        const Handle text{CreateFileW(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inherit,
                                      CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr)};
        const Handle nothing{CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr)};
        if (text.h == INVALID_HANDLE_VALUE || nothing.h == INVALID_HANDLE_VALUE) return out;

        foundation::CommandLine command;
        command.add(exe_);
        for (const std::string& a : arguments) command.add(utf16_from_utf8(a));

        // Only these two handles: the server outlives the editor and must not hold its files open.
        std::array<HANDLE, 2> handed{text.h, nothing.h};
        SIZE_T                bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        std::vector<std::byte> storage(bytes);
        STARTUPINFOEXW         startup{};
        startup.StartupInfo.cb = sizeof startup;
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = nothing.h;
        startup.StartupInfo.hStdOutput = startup.StartupInfo.hStdError = text.h;
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes)) return out;
        PROCESS_INFORMATION started{};
        out.started = UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handed.data(), sizeof handed,
                                                nullptr, nullptr) != FALSE
                   && CreateProcessW(exe_.c_str(), command.for_create_process(), nullptr, nullptr, TRUE,
                                     CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                                     &startup.StartupInfo, &started) != FALSE;
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        if (!out.started) return out;
        const Handle process{started.hProcess}, thread{started.hThread};

        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (WaitForSingleObject(process.h, 50) != WAIT_OBJECT_0) {
            out.timed_out = std::chrono::steady_clock::now() >= deadline;
            if (!out.timed_out && !(cancel_ && *cancel_)) continue;
            TerminateProcess(process.h, 1);
            WaitForSingleObject(process.h, 5000);
            break;
        }
        DWORD code = 1;
        GetExitCodeProcess(process.h, &code);
        out.exit_code = static_cast<int>(code);
        SetFilePointer(text.h, 0, nullptr, FILE_BEGIN);
        char  chunk[4096];
        DWORD got = 0;
        while (ReadFile(text.h, chunk, sizeof chunk, &got, nullptr) && got > 0) out.output.append(chunk, got);
        return out;
    }

private:
    fs::path                 exe_;
    const std::atomic<bool>* cancel_;
};

std::wstring environment(const wchar_t* name) {
    std::wstring value(GetEnvironmentVariableW(name, nullptr, 0), L'\0');
    if (!value.empty()) value.resize(GetEnvironmentVariableW(name, value.data(), static_cast<DWORD>(value.size())));
    return value;
}

std::string today() {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    char text[32];
    std::snprintf(text, sizeof text, "%04u-%02u-%02u", unsigned{now.wYear}, unsigned{now.wMonth}, unsigned{now.wDay});
    return text;
}

constexpr const char* kChosenAdb = "adb_path.txt";   // in the app data folder

std::string our_pack_path(std::string_view id) { return std::string(kOurPacks) + content_pack_file_name(id); }

}  // namespace

std::unique_ptr<Adb> make_adb(fs::path exe, const std::atomic<bool>* cancel) { return std::make_unique<ProcessAdb>(std::move(exe), cancel); }

void HeadsetProgress::say(std::string text) {
    std::lock_guard lock(mutex_);
    text_ = std::move(text);
}
std::string HeadsetProgress::said() const {
    std::lock_guard lock(mutex_);
    return text_;
}

fs::path find_adb() {
    std::vector<fs::path> places;
    if (const fs::path home = app_data_root(); !home.empty()) {
        std::ifstream in(home / kChosenAdb, std::ios::binary);
        if (std::string line; std::getline(in, line) && !line.empty()) places.push_back(path_from_utf8(line));
        places.push_back(home / script::kHeadsetTools.folder / "adb.exe");
    }
    const std::wstring path = environment(L"PATH");
    for (std::size_t at = 0; at < path.size();) {
        const std::size_t end = (std::min)(path.find(L';', at), path.size());
        if (const fs::path folder = path.substr(at, end - at); folder.is_absolute()) places.push_back(folder / "adb.exe");
        at = end + 1;
    }
    for (const auto& [variable, rest] : {std::pair{L"ANDROID_HOME", "platform-tools/adb.exe"}, std::pair{L"ANDROID_SDK_ROOT", "platform-tools/adb.exe"},
                                         std::pair{L"LOCALAPPDATA", "Android/Sdk/platform-tools/adb.exe"},
                                         std::pair{L"APPDATA", "SideQuest/platform-tools/adb.exe"},
                                         std::pair{L"ProgramFiles", "Meta Quest Developer Hub/resources/bin/adb.exe"}})
        if (const std::wstring value = environment(variable); !value.empty()) places.push_back(fs::path(value) / rest);
    // Unity keeps its SDK beside its NDK.
    for (const script::NdkCandidate& ndk : script::computer_ndk_candidates()) places.push_back(ndk.root.parent_path() / "SDK/platform-tools/adb.exe");
    const auto found = std::ranges::find_if(places, is_file);
    return found == places.end() ? fs::path() : *found;
}

Status save_chosen_adb(const fs::path& exe) {
    if (!is_file(exe) || _wcsicmp(exe.filename().c_str(), L"adb.exe") != 0)
        return refusal("QUEST.HEADSET.ADB", "That is not adb.exe. It is in the platform-tools folder of Google's Android platform tools.");
    const fs::path  home = app_data_root();
    std::error_code ec;
    if (!home.empty()) fs::create_directories(home, ec);
    std::ofstream out(home / kChosenAdb, std::ios::binary | std::ios::trunc);
    out << path_utf8(exe) << '\n';
    out.close();
    return out ? Status{} : refusal("QUEST.HEADSET.ADB", "Windows did not let the editor save that choice.");
}

Status install_headset_tools(script::InstallProgress& progress, const script::AndroidToolsSeams& seams) {
    const script::AndroidToolsPackage& package = script::kHeadsetTools;
    const auto     phase = [&](script::InstallPhase p) { progress.phase = static_cast<int>(p); };
    const fs::path home = app_data_root();
    if (home.empty()) return refusal("QUEST.HEADSET.TOOLS", "Windows did not name this account's local app data folder, so there is nowhere to put the tools.");
    const fs::path  tools = home / package.folder, unpacked = home / "platform-tools.new", zip = home / "platform-tools.zip";
    std::error_code ec;
    fs::create_directories(home, ec);
    fs::remove_all(unpacked, ec);
    const Status result = [&]() -> Status {
        phase(script::InstallPhase::Downloading);
        progress.download_size = package.download_bytes;
        const auto download = seams.download ? seams.download : script::download_android_tools;
        if (Status got = download(package, zip, progress); !got.ok()) return got;
        phase(script::InstallPhase::Verifying);
        const Result<script::ArchiveChecksum> sum = script::archive_checksum(package, zip, &progress.cancel);
        if (progress.cancel) return refusal("QUEST.HEADSET.CANCELLED", "The download was cancelled.");
        if (!sum.has_value() || !sum.value().matches() || fs::file_size(zip, ec) != package.download_bytes)
            return refusal("QUEST.HEADSET.TOOLS", "The download is not the file Google published, so it was not unpacked. Try again.");
        phase(script::InstallPhase::Installing);
        Result<std::unique_ptr<script::Archive>> archive = seams.open_archive ? seams.open_archive(zip) : open_zip_archive(zip);
        if (!archive.has_value()) return Status(diagnostics_of(archive));
        const std::vector<script::ArchiveEntry>& entries = archive.value()->entries();
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const Result<fs::path> place = script::archive_entry_path(entries[i].name, package.top_folder);
            if (!place.has_value()) return Status(diagnostics_of(place));
            const fs::path to = unpacked / place.value();
            fs::create_directories(entries[i].folder ? to : to.parent_path(), ec);
            if (entries[i].folder) continue;
            if (Status wrote = archive.value()->extract(i, to); !wrote.ok()) return wrote;
        }
        if (!is_file(unpacked / "adb.exe")) return refusal("QUEST.HEADSET.TOOLS", "The download holds no adb.exe, so it was not installed.");
        fs::remove_all(tools, ec);
        fs::rename(unpacked, tools, ec);
        return ec ? refusal("QUEST.HEADSET.TOOLS", "Windows did not let the editor write " + path_utf8(tools) + ".") : Status{};
    }();
    fs::remove(zip, ec);
    fs::remove_all(unpacked, ec);
    phase(script::InstallPhase::Finished);
    return result;
}

Result<bool> game_data_matches(Adb& adb, const fs::path& game_data) {
    Headset h(adb, nullptr);
    h.connect();
    h.find_game();
    const std::vector<ManifestState> states = h.states();
    if (h.failed()) return diagnostics_of(h.status());
    if (game_data.empty()) return false;
    std::error_code ec;
    for (const fs::path& android : {game_data, game_data / "android", game_data / "rad15" / "android"}) {
        if (!fs::is_directory(android / "manifests", ec)) continue;
        return std::ranges::all_of(states, [&](const ManifestState& m) {
            const Result<std::string> local = script::sha256_of_file(android / "manifests" / m.id);
            return local.has_value() && local.value() == m.game_sha256();
        });
    }
    return false;
}

Result<fs::path> copy_game_data(Adb& adb, const fs::path& root, HeadsetProgress& progress) {
    struct File {
        std::string from;
        fs::path    to;
        u64         bytes{};
    };
    Headset h(adb, &progress);
    progress.say("Looking at the game on the headset");
    h.connect();
    h.find_game();
    const std::vector<ManifestState> states = h.states();
    const std::set<std::string>      packages = h.packages();
    std::vector<File>                files;
    for (const ManifestState& m : states) {
        files.push_back({h.manifest(m.needs_backup() ? with(m.id, kBackup) : m.id), fs::path("manifests") / m.id});
        // After a game update a name we once marked can be one of the game's own.
        const bool marked_is_ours = m.needs_backup() || m.live == m.backup;
        for (const std::string& name : packages) {
            if (!part_number(name, m.id) || (marked_is_ours && packages.contains(with(name, kMarker)))) continue;
            files.push_back({h.package(name), fs::path("packages") / name});
        }
    }
    u64 total = 0;
    for (File& f : files) total += f.bytes = h.size(f.from);
    if (h.failed()) return diagnostics_of(h.status());

    std::error_code ec;
    const fs::path  copying = root / "copying";
    fs::remove_all(copying, ec);
    fs::create_directories(copying / "android" / "manifests", ec);
    fs::create_directories(copying / "android" / "packages", ec);
    const fs::space_info room = fs::space(root, ec);
    if (ec) h.fail("QUEST.HEADSET.PC_WRITE", "Windows did not let the editor write in " + path_utf8(root) + ".");
    else if (room.available < total + kSpareBytes)
        h.fail("QUEST.HEADSET.PC_FULL", "The game data needs " + script::megabytes(total) + " on the drive of " + path_utf8(root) + ", which has " +
                                            script::megabytes(room.available) + " free.");
    progress.steps = static_cast<int>(files.size());
    for (std::size_t i = 0; i < files.size() && !h.failed(); ++i) {
        const File& f = files[i];
        h.step("Copying the game data to this PC, file " + std::to_string(i + 1) + " of " + std::to_string(files.size()));
        const fs::path to = copying / "android" / f.to;
        h.pull(f.from, to);
        if (fs::file_size(to, ec) != f.bytes || ec) h.fail("QUEST.HEADSET.FAILED", "A file did not arrive whole from the headset. Try again.");
    }
    fs::path done = root / today();
    for (int n = 2; fs::exists(done, ec); ++n) done = root / (today() + "-" + std::to_string(n));
    if (!h.failed()) {
        fs::rename(copying, done, ec);
        if (ec) h.fail("QUEST.HEADSET.PC_WRITE", "Windows did not let the editor write " + path_utf8(done) + ".");
    }
    if (h.failed()) {
        fs::remove_all(copying, ec);
        return diagnostics_of(h.status());
    }
    Result<fs::path> copied(done / "android");
    for (Diagnostic& note : take_combat_along(h, root, progress)) copied.add(std::move(note));
    return copied;
}

std::vector<Diagnostic> copy_combat_pack(Adb& adb, const fs::path& root, HeadsetProgress& progress) {
    Headset h(adb, &progress);
    h.connect();
    return take_combat_along(h, root, progress);
}

fs::path headset_copies_folder() { return app_data_root() / "headset-backup"; }

Status put_on_headset(Adb& adb, const fs::path& zip, const fs::path& pc_copies, HeadsetProgress& progress) {
    progress.say("Reading the exported map");
    std::error_code   ec;
    const fs::path    unpacked = fs::path(zip).concat(L".unpacked");
    const std::string sha = sha256_of(zip);
    fs::remove_all(unpacked, ec);
    const Result<ContentPack> read = unpack_content_pack(zip, unpacked);
    if (!read.has_value()) return Status(diagnostics_of(read));
    const Status result = [&]() -> Status {
        const ContentPack&    pack = read.value();
        std::vector<PackFile> files{{std::string(kContentIndex), sha256_of(unpacked / kContentIndex), fs::file_size(unpacked / kContentIndex, ec)}};
        for (const auto& [member, file] : pack.files) files.push_back({member, file.sha256, file.size});
        u64 bytes = kSpareBytes;
        for (const PackFile& f : files) bytes += f.size;

        Headset h(adb, &progress);
        progress.steps = static_cast<int>(files.size()) + 3;
        h.step("Checking the headset");
        h.connect();
        h.refuse_running_game();
        if (h.failed()) return h.status();
        if (h.runtime().empty()) {
            h.fail("QUEST.HEADSET.NO_RUNTIME", "This headset doesn't have EVR-Runtime yet, or Echo VR was never started with it. Get it there, start Echo VR once, then try again.");
            return h.status();
        }
        const Findings found = look(h);
        if (std::string why = runtime_refusal(h, found); !why.empty()) h.fail("QUEST.HEADSET.RUNTIME_OFF", std::move(why));
        h.use_game_beside_runtime();
        const auto& [base, base_sha] = *pack.base_manifests.begin();
        const std::vector<ManifestState> states = h.states();
        const auto                       game = std::ranges::find(states, base, &ManifestState::id);
        if (game == states.end() || game->game_sha256() != base_sha)
            h.fail("QUEST.HEADSET.UPDATED", "Echo VR on the headset is not the version this map was exported for. Get the game data from the headset, then try again.");
        const bool there = found.packs.contains(sha) && h.holds(h.packs() + "/" + sha, files);
        u64        room = h.free_bytes(h.runtime());
        for (const std::string& name : found.folders) room += h.folder_bytes(h.packs() + "/" + name);
        if (!there && room < bytes)
            h.fail("QUEST.HEADSET.FULL", "The map needs " + script::megabytes(bytes) + " on the headset, which has " + script::megabytes(room) + " free.");
        if (h.failed()) return h.status();

        // Until the last step the game loads its own data, so an unplug leaves the original game.
        h.step("Saving the headset's settings");
        keep_pc_copy(h, found, pc_copies);
        h.now_loads("Try again to finish.");
        remove_old_packs(h);
        take_our_pack_off(h, found, there ? sha : std::string());
        h.now_loads("The headset has the original game. Try again to put your map on.");
        const std::string final_folder = h.packs() + "/" + sha, copying = with(final_folder, kMarker);
        if (!there && found.packs.contains(sha)) h.remove_folder(final_folder);
        std::set<std::string> made;
        for (std::size_t i = 0; i < files.size(); ++i) {
            const PackFile& f = files[i];
            h.step("Copying your map to the headset, " + std::to_string(i + 1) + " of " + std::to_string(files.size()) + " (" + script::megabytes(f.size) + ")");
            if (there) continue;
            const std::string to = copying + "/" + f.member;
            if (made.insert(folder_of(to)).second) h.make_folder(folder_of(to));
            h.push(unpacked / path_from_utf8(f.member), to, f.sha256);
        }
        h.flush();
        if (!there) h.rename(copying, final_folder);

        h.step("Finishing");
        const auto change = [&](const std::string& folder, std::string_view name, auto&& edit) {
            const std::string live = folder + "/" + std::string(name);
            JsonFile          file;
            if (h.names(folder).contains(std::string(name))) {
                const std::string       text = h.read(live);
                std::optional<JsonFile> now = JsonFile::read(text);
                if (!now) return h.fail("QUEST.HEADSET.FAILED", "The headset's " + std::string(name) + " could not be read. Try again.");
                h.write(with(live, kMarker), text);
                file = std::move(*now);
            }
            h.write(live, edit(std::move(file)));
        };
        change(h.runtime(), kConfig, with_updates_off);
        change(h.cdn(), kState, [&](JsonFile cdn) { return with_our_pack(std::move(cdn), our_pack_path(pack.id), sha, files.front().sha256); });
        h.flush();
        if (!h.failed() && found.switched_off)
            return Status(std::vector<Diagnostic>{Diagnostic{Severity::Info, "QUEST.HEADSET.WAS_OFF",
                                                             "EVR-Runtime had switched your map off, because two starts of the game with it failed. It is on again.", {}, std::nullopt}});
        return h.status();
    }();
    fs::remove_all(unpacked, ec);
    return result;
}

Status take_off_headset(Adb& adb, const fs::path& pc_copies, HeadsetProgress& progress) {
    Headset h(adb, &progress);
    progress.steps = 2;
    h.step("Checking the headset");
    h.connect();
    h.refuse_running_game();
    if (h.failed()) return h.status();
    h.now_loads("Take it off again to finish.");
    h.step("Putting the original game back");
    if (!h.runtime().empty()) {
        const Findings found = look(h);
        take_our_pack_off(h, found);
        if (!found.cdn.contains(std::string(kState))) h.remove_empty_folders();
    }
    if (remove_old_packs(h))
        h.fail("QUEST.HEADSET.UPDATED", "Echo VR on the headset was updated after a map from an earlier EchoConstruct was put on. That map is no longer loaded, but "
                                        "some of its files are still there. Reinstalling Echo VR on the headset removes them.");
    std::error_code ec;
    if (!h.failed()) {
        const fs::path folder = pc_copy_folder(h, pc_copies);
        fs::remove_all(older_pc_copy(folder), ec);
        fs::remove_all(folder, ec);
    }
    return h.status();
}

Status save_headset_log(Adb& adb, const fs::path& file, HeadsetProgress& progress) {
    Headset h(adb, &progress);
    progress.say("Reading what the game wrote down");
    h.connect_only();
    const std::string text = h.log();
    if (h.failed()) return h.status();
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
    out.close();
    return out ? Status{} : refusal("QUEST.HEADSET.PC_WRITE", "Windows did not let the editor write " + path_utf8(file) + ".");
}

std::string put_on_by_hand(const ContentPack& pack, const std::string& sha256, const std::string& index_sha256) {
    const std::string path = our_pack_path(pack.id);
    std::string       out =
        "PUT THIS MAP ON A QUEST BY HAND\n"
        "\n"
        "EchoConstruct does all of this for you: open the map, then Quest headset, Put on headset.\n"
        "\n"
        "You need EVR-Runtime on the headset, version 1.0.0 or newer: " + std::string(kRuntimePage) + "\n"
        "Quit Echo VR first. All paths are below this folder on the headset:\n"
        "\n"
        "  /sdcard/Android/media/" + std::string(kGamePackages[0]) + "/files/EVR\n"
        "\n"
        "Put it on\n"
        "1. Unpack " + content_pack_file_name(pack.id) + " and copy everything in it to this folder:\n"
        "     cdn/packs/" + sha256 + "\n"
        "2. Copy " + std::string(kConfig) + " and cdn/" + std::string(kState) + " to your PC and keep them. If one is missing, start with a file that holds only {}.\n"
        "3. In " + std::string(kConfig) + ", set this. It stops EVR-Runtime from removing the map. New posters and cosmetics wait meanwhile:\n"
        "     \"" + kManifestKey + "\": \"" + std::string(kNoManifest) + "\"\n"
        "4. In cdn/" + std::string(kState) + ", add this line to \"wanted\" and to \"packs\" (add those if they are missing):\n"
        "     \"" + path + "\": \"" + sha256 + "\"\n"
        "   and this one as the first of the list \"in_use\":\n"
        "     {\"sha256\": \"" + sha256 + "\", \"pack_json_sha256\": \"" + index_sha256 + "\"}\n"
        "   Keep everything else in both files.\n"
        "5. Start Echo VR.\n"
        "\n"
        "Take it off\n"
        "1. Quit Echo VR. Take the three lines out of cdn/" + std::string(kState) + ".\n"
        "2. Delete the folder cdn/packs/" + sha256 + ".\n"
        "3. In " + std::string(kConfig) + ", put back what \"" + kManifestKey + "\" said before, or remove that line.\n";
    return out;
}

}  // namespace echo::quest
