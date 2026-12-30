#include <ui/scripts_by_others.hpp>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <unordered_map>
#include <vector>

#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <ui/session.hpp>

namespace echo::ui {
namespace {

namespace fs = std::filesystem;

std::string id_of(std::span<const u8> bytes) {
    const Result<model::Sha256> digest = persist::sha256(bytes);
    return digest.has_value() ? persist::sha256_hex(digest.value()) : std::string();
}
std::string id_of(std::string_view text) { return id_of({reinterpret_cast<const u8*>(text.data()), text.size()}); }

// The scripts of the game on this computer, straight from its files: a map's own files laid over them never count.
class GameScripts {
public:
    explicit GameScripts(const fs::path& corpus) {
        std::error_code ec;
        for (fs::directory_iterator at(corpus / "StreamingScriptWin10", ec), end; !ec && at != end; at.increment(ec)) {
            std::ifstream in(at->path(), std::ios::binary);
            std::string   start(kDllAt + kStartBytes, '\0');
            if (in.read(start.data(), static_cast<std::streamsize>(start.size()))) by_start_.emplace(start.substr(kDllAt), at->path());
        }
    }

    // Byte for byte one of them, but for the level's name where the script compares it: an export under a new name
    // writes that name there (script_rekey.hpp).
    bool holds(std::span<const u8> dll, u64 level, const NameTable& names) const {
        if (dll.size() < kStartBytes) return false;
        const auto [first, last] = by_start_.equal_range(std::string(reinterpret_cast<const char*>(dll.data()), kStartBytes));
        return std::any_of(first, last, [&](const auto& game) { return same_script(dll, game.second, level, names); });
    }

private:
    static constexpr std::size_t kDllAt = 20;        // id, size, then the DLL
    static constexpr std::size_t kStartBytes = 512;  // headers, with the time it was built: tells scripts apart

    static bool same_script(std::span<const u8> dll, const fs::path& file, u64 level, const NameTable& names) {
        Result<std::vector<u8>> container = fs_bytes::read_all_bytes(file);
        if (!container.has_value()) return false;
        const Result<script::ScriptModule> module = script::ScriptModule::open(std::move(container.value()), {});
        if (!module.has_value()) return false;
        const std::span<const u8> game = module.value().dll();
        if (game.size() != dll.size()) return false;
        const Result<script::LevelHashScan> scan = script::scan_level_hash(dll, level, {});
        if (!scan.has_value()) return false;
        std::vector<u8> as_shipped(dll.begin(), dll.end());
        for (const std::size_t at : scan.value().immediates) {
            u64 was = 0;
            std::memcpy(&was, game.data() + at, sizeof was);
            if (names.in_roster(was)) std::memcpy(as_shipped.data() + at, &was, sizeof was);
        }
        return std::ranges::equal(as_shipped, game);
    }

    std::unordered_multimap<std::string, fs::path> by_start_;
};

bool same_folder_name(const fs::path& path, const wchar_t* name) { return _wcsicmp(path.filename().c_str(), name) == 0; }

// The compiled scripts among an opened map's own files that are not the game's: their sha256, empty for one that can't
// be read. They hold no steps, so this map's graphs say nothing about them.
std::vector<std::string> compiled_by_others(const EditorSession& session) {
    const fs::path& files = session.quest_stage();
    if (files.empty()) return {};
    std::vector<std::string> ids;
    std::vector<fs::path>    dlls, containers;
    const auto list = [&ids](const fs::path& folder, std::vector<fs::path>& into) {
        std::error_code ec;
        for (fs::directory_iterator at(folder, ec), end; !ec && at != end; at.increment(ec)) into.push_back(at->path());
        if (ec) ids.emplace_back();
    };
    std::vector<fs::path> folders;
    list(files, folders);
    for (const fs::path& folder : folders) {
        if (same_folder_name(folder, L"scripts")) {
            list(folder, dlls);
            // Beside them lie programs, which can't run anything but the game's own steps.
            std::erase_if(dlls, [](const fs::path& file) { return _wcsicmp(file.extension().c_str(), L".dll") != 0; });
        }
        else if (same_folder_name(folder, L"StreamingScriptWin10") || data_name_key(path_utf8(folder.filename())) == script::kStreamingScriptType)
            list(folder, containers);
    }
    for (const model::CarriedFile& file : session.carried().files)
        if (static_cast<u64>(file.type) == script::kStreamingScriptType && path_from_utf8(file.locator).is_absolute()) containers.push_back(path_from_utf8(file.locator));
    if (dlls.empty() && containers.empty()) return ids;

    const GameScripts game(session.corpus());
    const u64         level = static_cast<u64>(rad_hash(session.settings().level_name));
    const auto        judge = [&](std::span<const u8> file, std::span<const u8> dll) {
        if (game.holds(dll, level, session.names())) return;
        if (std::string id = id_of(file); id.empty() || !is_known_script(id)) ids.push_back(std::move(id));
    };
    for (const fs::path& file : dlls) {
        if (const Result<std::vector<u8>> dll = fs_bytes::read_all_bytes(file); dll.has_value()) judge(dll.value(), dll.value());
        else ids.emplace_back();
    }
    for (const fs::path& file : containers) {
        const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
        if (!bytes.has_value()) {
            ids.emplace_back();
            continue;
        }
        const Result<script::ScriptModule> module = script::ScriptModule::open(bytes.value(), {});
        judge(bytes.value(), module.has_value() ? module.value().dll() : std::span<const u8>(bytes.value()));
    }
    return ids;
}

struct Waiting {
    std::size_t own{};    // scripts of the map
    std::size_t game{};   // changed scripts of the game
};

// Those the editor holds as steps, and builds.
Waiting steps_waiting_in(const EditorSession& session) {
    if (!session.graphs()) return {};
    const script::GraphStore& store = *session.graphs();
    std::set<u64>             changed;
    for (const model::ScriptConstEdit& e : session.document().script_const_edits) changed.insert(e.asset);
    for (const model::StockGraphEdits& e : session.document().stock_graph_edits) changed.insert(e.asset);
    return {store.count_by_others(), static_cast<std::size_t>(std::ranges::count_if(changed, [&](u64 asset) { return store.game_script_by_others(asset); }))};
}

Waiting waiting_in(const EditorSession& session) {
    Waiting waiting = steps_waiting_in(session);
    waiting.own += compiled_by_others(session).size();
    return waiting;
}

// "has 2 scripts by somebody else and changes 3 of the game's own scripts"
std::string what_waits(const Waiting& w) {
    const std::string own = w.own == 0 ? "" : "has " + (w.own == 1 ? std::string("1 script") : std::to_string(w.own) + " scripts") + " by somebody else";
    if (w.game == 0) return own;
    const std::string game = std::to_string(w.game) + " of the game's own scripts";
    return own.empty() ? "has changes by somebody else to " + game : own + " and changes " + game;
}

}  // namespace

std::string script_id(const persist::ScriptGraphText& script) { return id_of(script.text); }

std::map<u64, std::string> game_script_ids(const model::Document& doc) {
    std::map<u64, std::string> ids;
    // Each text goes with its length, so no two sets of changes read the same.
    const auto put = [](std::string& to, std::string_view text) { to.append(std::to_string(text.size())).append(":").append(text); };
    const auto text_of = [&](u64 asset) -> std::string& { return ids.try_emplace(asset, "game script " + std::to_string(asset)).first->second; };
    for (const model::ScriptConstEdit& e : doc.script_const_edits) {
        std::string& text = text_of(e.asset);
        text += "\nvalue " + std::to_string(e.new_bits) + " ";
        put(text, e.node);
        put(text, e.port);
        put(text, {reinterpret_cast<const char*>(e.site.data()), e.site.size()});
    }
    for (const model::StockGraphEdits& row : doc.stock_graph_edits) {
        std::string& text = text_of(row.asset);
        for (const model::StockGraphEdit& op : row.ops)
            text += "\nstep " + std::to_string(op.kind) + " " + std::to_string(op.node) + " " + std::to_string(op.pin_key) + " " + std::to_string(op.to);
    }
    for (auto& [asset, text] : ids) text = id_of(text);
    return ids;
}

void note_own_scripts(const script::GraphStore& store, std::span<const persist::ScriptGraphText> scripts) {
    std::vector<std::string> own;
    for (const persist::ScriptGraphText& script : scripts) {
        if (store.by_others(script.name)) continue;
        if (std::string id = script_id(script); !id.empty()) own.push_back(std::move(id));
    }
    note_known_scripts(own);
}

void note_own_game_scripts(const script::GraphStore& store, const model::Document& doc) {
    std::vector<std::string> own;
    for (auto& [asset, id] : game_script_ids(doc))
        if (!id.empty() && !store.game_script_by_others(asset)) own.push_back(std::move(id));
    note_known_scripts(own);
}

void mark_game_scripts_by_others(script::GraphStore& store, const model::Document& doc) {
    for (auto& [asset, id] : game_script_ids(doc))
        if (!is_known_script(id)) store.mark_game_script_by_others(asset, std::move(id));
}

void mark_own_copy(script::GraphStore& store, u64 asset, const std::string& graph) {
    // Its text as it is now is noted when the user allows it.
    if (store.game_script_by_others(asset)) store.mark_by_others(graph, {});
}

bool scripts_wait_for_the_user(const EditorSession& session) {
    const Waiting waiting = steps_waiting_in(session);
    return waiting.own + waiting.game != 0;
}

std::string scripts_by_others_text(const EditorSession& session) {
    const Waiting waiting = waiting_in(session);
    if (waiting.own + waiting.game == 0) return {};
    return "This map " + what_waits(waiting) + (waiting.own + waiting.game == 1 && waiting.own == 1 ? ". It runs" : ". They run")
           + " in your game. Only play maps from people you trust.";
}

std::string opened_scripts_text(const EditorSession& session) {
    const Waiting waiting = waiting_in(session);
    if (waiting.own + waiting.game == 0) return {};
    return "This map " + what_waits(waiting) + ". You are asked before they run.";
}

Status refuse_scripts_by_others(const EditorSession& session) {
    const std::string waiting = scripts_by_others_text(session);
    if (waiting.empty()) return {};
    return Status({{Severity::Blocking, "PLAY.SCRIPTS_BY_OTHERS",
                    waiting + " The user decides that once per map: ask them to press Play or Export in the editor.", {}, {}}});
}

void allow_scripts_by_others(const EditorSession& session) {
    std::vector<std::string> compiled = compiled_by_others(session);
    std::erase(compiled, std::string());
    note_known_scripts(compiled);
    if (!session.graphs()) return;
    script::GraphStore& store = *session.graphs();
    std::vector<std::string> came_as = store.allow_by_others();
    std::erase(came_as, std::string());
    note_known_scripts(came_as);
    note_own_scripts(store, session.live_graph_texts());
    note_own_game_scripts(store, session.document());
}

}  // namespace echo::ui
