#include <ui/stock_scripts.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/planted_text.hpp>
#include <echo/foundation/scoped_key_names.hpp>
#include <ui/script_instances.hpp>
#include <ui/script_refs.hpp>
#include <ui/session.hpp>
#include <ui/finding_text.hpp>
#include <ui/controller.hpp>
#include <ui/object_ref.hpp>

#include <echo/foundation/primitives.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/stock_scripts.hpp>
#include <echo/scripting/graph_commands.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <regex>
#include <echo/scripting/script_schema.hpp>
#include <charconv>
#include <fstream>
#include <iterator>
#include <map>

#include <windows.h>

namespace echo::ui {
namespace {
namespace fs = std::filesystem;

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    for (std::size_t at = 0;;) {
        const std::size_t next = s.find(sep, at);
        out.push_back(s.substr(at, next == std::string_view::npos ? std::string_view::npos : next - at));
        if (next == std::string_view::npos) return out;
        at = next + 1;
    }
}

std::optional<u64> parse_hex(std::string_view s) {
    u64 v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (ec != std::errc{} || end != s.data() + s.size() || s.size() != 16) return std::nullopt;
    return v;
}

// Data rows of a TSV as fields, header and '#' lines skipped. nullopt when the file cannot be opened.
std::optional<std::vector<std::vector<std::string>>> read_rows(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::vector<std::vector<std::string>> rows;
    std::string line;
    bool header = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        if (header) {
            header = false;
            continue;
        }
        std::vector<std::string> fields;
        for (std::string_view f : split(line, '\t')) fields.emplace_back(f);
        rows.push_back(std::move(fields));
    }
    return rows;
}

ScriptCategory category_of(std::string_view tier) {
    if (tier == "core") return ScriptCategory::GamemodeLogic;
    if (tier == "weak_gl") return ScriptCategory::GameStateReads;
    if (tier == "presentation") return ScriptCategory::Presentation;
    if (tier == "unlifted") return ScriptCategory::NoRecoveredClasses;
    return ScriptCategory::NotInCensus;
}

}  // namespace

Result<StockScriptCatalog> StockScriptCatalog::load(const fs::path& dir) {
    // stock_scripts.tsv columns: asset tier nodes rows levels vals_per_row ... fn_display(13) ... residue(15)
    const auto facts = read_rows(dir / "stock_scripts.tsv");
    if (!facts) {
        return std::vector{blocking("SCR.STOCK.NO_CENSUS", "The stock script table (stock_scripts.tsv) is not in " + echo::path_utf8(dir) + ".")};
    }
    StockScriptCatalog out;
    for (const auto& row : *facts) {
        const std::optional<u64> asset = row.empty() ? std::nullopt : parse_hex(row[0]);
        if (!asset || row.size() < 16) {
            return std::vector{blocking("SCR.STOCK.BAD_CENSUS", "A row of stock_scripts.tsv is not a script row.", row.empty() ? "" : row[0])};
        }
        StockScriptFacts f;
        f.tier = row[1];
        std::from_chars(row[2].data(), row[2].data() + row[2].size(), f.nodes);
        f.values_per_row = std::atof(row[5].c_str());
        for (std::string_view fn : split(row[13], '|')) {
            if (!fn.empty()) f.functions.emplace_back(fn);
        }
        f.first_refusal = std::string(split(row[15], '|').front());
        out.facts.emplace(*asset, std::move(f));
    }
    if (const auto roles = read_rows(dir / "stock_script_roles.tsv")) {
        for (const auto& row : *roles) {
            if (row.size() >= 2) {
                if (const std::optional<u64> asset = parse_hex(row[0])) out.roles.emplace(*asset, row[1]);
            }
        }
    }
    out.imported_dir = dir / "imported";
    if (const auto status = read_rows(out.imported_dir / "import_status.tsv")) {
        for (const auto& row : *status) {
            const std::optional<u64> asset = row.empty() ? std::nullopt : parse_hex(row[0]);
            if (!asset || row.size() < 3) continue;
            if (row[1] == "imported" && fs::exists(out.imported_dir / (row[0] + ".graph"))) {
                out.importable.insert(*asset);
            } else {
                out.import_refused.emplace(*asset, std::string(row[2]));
            }
        }
    }
    return out;
}

std::optional<fs::path> find_stock_script_data() {
    wchar_t exe[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) != 0) {
        const fs::path beside = fs::path(exe).parent_path() / "script" / "scripts";
        if (fs::exists(beside / "stock_scripts.tsv")) return beside;
    }
    std::error_code ec;
    fs::path dir = fs::current_path(ec);
    for (int up = 0; up < 8 && !dir.empty(); ++up, dir = dir.parent_path()) {
        if (fs::exists(dir / "data" / "scripts" / "stock_scripts.tsv")) return dir / "data" / "scripts";
        if (dir == dir.parent_path()) break;
    }
    return std::nullopt;
}

const StockScriptCatalog* shared_stock_script_catalog() {
    static const std::optional<StockScriptCatalog> catalog = []() -> std::optional<StockScriptCatalog> {
        const std::optional<fs::path> dir = find_stock_script_data();
        if (!dir) return std::nullopt;
        Result<StockScriptCatalog> loaded = StockScriptCatalog::load(*dir);
        if (!loaded.has_value()) return std::nullopt;
        return std::move(loaded.value());
    }();
    return catalog ? &*catalog : nullptr;
}

std::string_view category_label(ScriptCategory c) {
    switch (c) {
        case ScriptCategory::GamemodeLogic:      return "gamemode logic";
        case ScriptCategory::GameStateReads:     return "reads game state";
        case ScriptCategory::Presentation:       return "presentation";
        case ScriptCategory::NoRecoveredClasses: return "no recovered classes";
        case ScriptCategory::NotInCensus:        return "not in the census";
    }
    return "not in the census";
}

ScriptCategory script_category(const StockScriptCatalog& catalog, u64 asset) {
    const auto facts = catalog.facts.find(asset);
    return facts == catalog.facts.end() ? ScriptCategory::NotInCensus : category_of(facts->second.tier);
}

std::string StockScriptsModel::count_line() const {
    return std::to_string(editable) + " of " + std::to_string(running) + " stock scripts on this level are editable as graphs";
}

StockScriptsModel stock_scripts_model(const model::Document& doc, const StockScriptCatalog& catalog, std::span<const u64> authored,
                                      const StockLifts* lifts) {
    std::map<u64, StockScriptEntry> by_asset;
    for (const persist::ScriptRow& row : persist::script_rows(doc)) {
        if (std::find(authored.begin(), authored.end(), row.asset) != authored.end()) continue;
        StockScriptEntry& e = by_asset[row.asset];
        e.asset = row.asset;
        e.rows.push_back(row);
        e.rows_on += row.on;
    }
    StockScriptsModel model;
    for (auto& [asset, e] : by_asset) {
        if (const auto role = catalog.roles.find(asset); role != catalog.roles.end()) e.role = role->second;
        const auto facts = catalog.facts.find(asset);
        if (facts != catalog.facts.end()) {
            e.category = category_of(facts->second.tier);
            e.nodes = facts->second.nodes;
            e.values_per_row = facts->second.values_per_row;
            e.functions = facts->second.functions;
        }
        if (lifts != nullptr) {
            const auto found = lifts->find(asset);
            if (found != lifts->end()) e.lifted = found->second;
            else e.lifting = true;
        }
        // The service hands back a complete lift only for an `identical` recompile verdict (verify_stock_lift).
        const bool verified = e.lifted && e.lifted->complete();
        e.editable_as_graph = verified;
        e.openable = verified;
        if (!verified) {
            const std::string refusal = facts != catalog.facts.end() ? facts->second.first_refusal : std::string{};
            e.not_openable = e.lifted    ? (e.lifted->reason.empty() ? "its lift from your game files is empty" : e.lifted->reason)
                             : e.lifting ? "still being read from your game files"
                                         : "it has not been read from your game files yet";
            e.not_editable = e.lifted || e.lifting || refusal.empty() ? e.not_openable : refusal;
        }
        if (e.on()) {
            ++model.running;
            model.editable += e.editable_as_graph;
        }
        model.scripts.push_back(std::move(e));
    }
    std::stable_sort(model.scripts.begin(), model.scripts.end(), [](const StockScriptEntry& a, const StockScriptEntry& b) {
        if (a.category != b.category) return a.category < b.category;
        if (a.role.empty() != b.role.empty()) return !a.role.empty();
        return a.nodes > b.nodes;
    });
    std::vector<u64> assets;
    assets.reserve(model.scripts.size());
    for (const StockScriptEntry& e : model.scripts) assets.push_back(e.asset);
    std::vector<std::string> titles = script_list_titles(doc, assets);
    for (std::size_t i = 0; i < titles.size(); ++i) model.scripts[i].title = std::move(titles[i]);
    return model;
}

std::string switch_off_warning(const StockScriptEntry& e) {
    if (e.category != ScriptCategory::GamemodeLogic) return {};
    std::string out = "This map will no longer run '" + (e.title.empty() ? script_display_name(e.asset) : e.title) + "'";
    if (!e.role.empty()) out += " (" + e.role + ")";
    if (e.functions.empty()) return out + ".";
    out += ": ";
    for (std::size_t i = 0; i < e.functions.size(); ++i) out += (i ? ", " : "") + e.functions[i];
    return out + ".";
}

namespace {

// The per-row variable tables and the kind each binds; the `name` column holds the variable's hash.
struct BoundTable {
    const char*     table;
    script::VarKind kind;
};
constexpr BoundTable kBoundTables[] = {
    {"actordata", script::VarKind::Actor}, {"realdata", script::VarKind::Real},   {"intdata", script::VarKind::Int},
    {"real4data", script::VarKind::Real4}, {"flagdata", script::VarKind::Flag},   {"symboldata", script::VarKind::Symbol},
};

// The lift keeps only variables some node reads or writes, so a module can declare a variable its
// graph lacks; a per-row value set for it would be orphaned on the graph row. Empty when every value binds.
std::vector<Diagnostic> unread_variables(const model::Document& doc, u64 asset, const script::AuthoredGraph& g) {
    const Result<CsNameHash> system = script::script_component_system();
    if (!system.has_value()) return std::vector<Diagnostic>(system.diagnostics().begin(), system.diagnostics().end());
    std::vector<Diagnostic> out;
    for (const persist::ScriptRow& r : persist::script_rows(doc)) {
        if (r.asset != asset || !r.on) continue;
        const model::Actor* actor = model::find_actor(doc, r.actor);
        const model::ComponentInstance* row = actor ? model::find_component(*actor, system.value(), r.instance) : nullptr;
        if (row == nullptr) continue;
        for (const BoundTable& t : kBoundTables) {
            const Result<model::NestedFieldRef> name = model::NestedAccess::resolve(system.value(), t.table, "name");
            if (!name.has_value()) continue;
            for (const model::FieldValue* v : model::NestedAccess::read(*row, name.value())) {
                const u64* hash = v ? std::get_if<u64>(&v->v) : nullptr;
                if (hash && *hash == ~u64{0}) continue;   // an unnamed value binds nothing in stock either
                const bool declared = hash && std::any_of(g.variables.begin(), g.variables.end(), [&](const script::GraphVariable& var) {
                    const script::VarKind k = var.kind == script::VarKind::Bool ? script::VarKind::Flag : var.kind;
                    return (var.hash != 0 ? var.hash : static_cast<u64>(rad_hash(var.name))) == *hash && k == t.kind;
                });
                if (declared) continue;
                const std::string shipped = hash ? script::display_name(*hash) : std::string{};
                const std::string variable =
                    shipped.empty() || shipped.starts_with("0x") ? "a variable with no shipped name" : "variable '" + friendly_label(shipped) + "'";
                out.push_back(blocking("SCR.IMPORT.UNREAD_VARIABLE",
                                       "Script '" + script_display_name(doc, r.actor, r.instance) + "' sets a " + t.table + " value for " + variable +
                                           ", which no node reads or writes, so its imported graph does not declare it.",
                                       hash ? foundation::id_name(*hash, foundation::IdKind::Field) : std::string("?")));
                return out;
            }
        }
    }
    return out;
}

}  // namespace

Result<persist::AuthoredCommand> open_stock_as_graph(const model::Document& doc, const StockScriptCatalog& catalog,
                                                     std::shared_ptr<script::GraphStore> store, u64 asset,
                                                     std::string_view map, std::string_view graph) {
    if (!catalog.importable.contains(asset)) {
        return std::vector{blocking("SCR.IMPORT.NOT_IMPORTED", "Script '" + script_display_name(doc, asset) + "' has no imported graph to open.")};
    }
    std::ifstream in(catalog.imported_dir / foundation::HexKey(asset, foundation::kGraph16), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return open_stock_graph_text(doc, std::move(store), asset, map, graph, text);
}

namespace {

// The game's script may name an object another level places, or none does. The copy passes the game the same id.
void keep_external_objects(script::AuthoredGraph& g, const model::Document& doc) {
    const auto keep = [&](script::Literal& lit) {
        if (lit.type != script::PinType::Actor || lit.bits == 0 || lit.bits == script::kMissingActor || lit.game_none) return;
        lit.external = model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(lit.bits)) == nullptr;
    };
    for (script::GraphNode& n : g.nodes)
        for (auto& [port, lit] : n.literals) keep(lit);
    for (script::TargetSet& set : g.target_sets)
        for (script::ObjectRow& row : set.rows) keep(row.actor);
}

}  // namespace

Result<persist::AuthoredCommand> open_stock_graph_text(const model::Document& doc, std::shared_ptr<script::GraphStore> store, u64 asset,
                                                       std::string_view map, std::string_view graph, std::string_view text) {
    if (store == nullptr) return std::vector{blocking("SCR.IMPORT.NO_STORE", "Open a level first.")};
    if (store->get(graph) != nullptr) {
        return std::vector{blocking("SCR.IMPORT.NAME_TAKEN", "The level already has a graph named '" + std::string(graph) + "'.")};
    }
    Result<script::AuthoredGraph> parsed = script::parse_graph(text);
    if (!parsed.has_value()) return std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end());
    if (std::vector<Diagnostic> unread = unread_variables(doc, asset, parsed.value()); !unread.empty()) return unread;
    auto rows = persist::author_edit_stock_as_graph(doc, asset, map, graph);
    if (!rows.has_value()) return std::vector<Diagnostic>(rows.diagnostics().begin(), rows.diagnostics().end());
    keep_external_objects(parsed.value(), doc);
    auto imported = std::make_shared<const script::AuthoredGraph>(script::actor_refs_from_nodeids(std::move(parsed.value()), doc));
    std::vector<persist::AuthoredCommand> parts;
    parts.push_back({std::make_unique<script::GraphEditCommand>(std::move(store), std::string(graph), nullptr, std::move(imported),
                                                                "Import " + script_asset_label(doc, asset)),
                     persist::JournaledCommand{std::string(kGraphEditKind), {}}});
    parts.push_back({std::move(rows.value()), persist::JournaledCommand{"script.stock", {}}});
    return persist::author_compound(std::move(parts), "Open " + script_asset_label(doc, asset) + " as a graph");
}

Result<persist::AuthoredCommand> replace_stock_script(const model::Document& doc, u64 asset, std::string_view map,
                                                      std::string_view graph) {
    std::optional<ActorId> owner;
    for (const persist::ScriptRow& row : persist::script_rows(doc)) {
        if (row.asset == asset && row.on) {
            owner = row.actor;
            break;
        }
    }
    if (!owner) return std::vector{blocking("SCR.STOCK.EMPTY", "No object on this level runs '" + script_display_name(doc, asset) + "'.")};
    Result<persist::AuthoredCommand> off = persist::author_set_stock_script(doc, asset, false);
    if (!off.has_value()) return off;
    auto attach = script::ScriptAttachCommand::make(doc, *owner, script::ScriptAttachCommand::Direction::Attach, map, graph);
    if (!attach.has_value()) return std::vector<Diagnostic>(attach.diagnostics().begin(), attach.diagnostics().end());
    std::vector<persist::AuthoredCommand> parts;
    parts.push_back(std::move(off.value()));
    parts.push_back({std::move(attach.value()), persist::JournaledCommand{"script.attach", {}}});
    return persist::author_compound(std::move(parts), "Replace " + script_asset_label(doc, asset) + " with " + graph_display_name(doc, graph));
}

namespace {

// Words the game runs together in the names of values ("isenablevolume"). Each must also be right as a whole word.
// Sorted.
constexpr std::string_view kRunTogether[] = {
    "ability", "abort", "accel", "access", "achieved", "action", "active", "actor", "add", "added", "ai", "aim", "alignment", "alpha", "ambient",
    "amount", "analog", "anchor", "angle", "animation", "announcer", "app", "arena", "arm", "array", "arrow", "art", "asset", "assist", "assists",
    "at", "attach", "attached", "attack", "audio", "author", "auto", "award", "back", "backdrop", "background", "backwards", "banner", "bar",
    "barrier", "base", "battery", "battle", "bckg", "best", "between", "bg", "bike", "black", "blend", "block", "blocked", "blue", "body", "bones",
    "bonus", "bonuses", "boost", "booster", "boosts", "border", "bot", "bots", "bottom", "box", "brake", "bubble", "bullet", "bundle", "bus",
    "button", "by", "camera", "can", "cancel", "canceled", "cancelled", "cannot", "canvas", "capture", "card", "catch", "cell", "center", "centered",
    "change", "changed", "channel", "character", "charge", "chat", "check", "checkpoint", "child", "circuit", "clear", "clip", "clock", "close",
    "closed", "closest", "code", "collided", "color", "combat", "complete", "completed", "config", "confirm", "confirmation", "confirmed", "connect",
    "connected", "context", "continue", "control", "controller", "cooldown", "copy", "cost", "count", "countdown", "counter", "created", "creating",
    "crowd", "currency", "current", "curve", "custom", "customization", "customize", "damage", "damageable", "data", "date", "death", "debug",
    "decal", "decline", "dedicated", "default", "delay", "delete", "delta", "denied", "depth", "desc", "description", "desired", "destination",
    "destroy", "detach", "detail", "details", "device", "dialogue", "died", "difficulty", "dims", "direction", "disable", "disabled", "disc",
    "disconnected", "display", "distance", "divider", "document", "door", "down", "driver", "drop", "dropped", "duration", "dynamic", "each", "early",
    "easy", "echo", "edge", "effect", "elapsed", "element", "emblem", "emissive", "emote", "enable", "enabled", "end", "enemy", "energy", "enter",
    "entered", "entitlement", "entry", "equipped", "error", "estimated", "euler", "event", "everyone", "exact", "execute", "executed", "exit",
    "expanded", "explosion", "expression", "extra", "eye", "face", "fade", "fail", "failed", "failure", "fallback", "fatal", "feature", "field",
    "fill", "filter", "final", "find", "finding", "finger", "first", "flag", "flags", "flash", "flashlight", "flight", "focus", "font", "footer",
    "for", "force", "format", "found", "frame", "free", "friend", "friends", "from", "full", "func", "function", "gained", "game", "gamespace",
    "gate", "gear", "global", "glow", "goal", "grab", "grabbed", "grip", "group", "groups", "hand", "hands", "has", "head", "header", "heading",
    "headset", "health", "heat", "held", "helmet", "hidden", "hide", "high", "highlight", "hit", "hold", "holder", "holster", "host", "hotkey",
    "hotkeys", "hour", "hover", "hovering", "icon", "id", "idle", "idx", "ignore", "image", "in", "inactive", "incomplete", "index", "individual",
    "info", "init", "initial", "inner", "input", "inside", "instance", "intensity", "interact", "interface", "internal", "intersection", "into",
    "invalid", "invisible", "invite", "is", "item", "items", "jersey", "join", "joined", "joining", "joint", "keep", "key", "keyboard", "keys",
    "kick", "kicked", "kill", "killed", "killer", "kind", "label", "landing", "large", "last", "launch", "lava", "layer", "leave", "left", "length",
    "less", "lesson", "level", "life", "lifetime", "light", "lights", "limit", "line", "linear", "link", "lion", "list", "load", "loaded", "loading",
    "loadout", "lobbies", "lobby", "local", "localized", "lock", "lockdown", "locked", "log", "logged", "logging", "logo", "long", "look", "loop",
    "lost", "low", "main", "map", "mark", "marker", "marketing", "marks", "mask", "master", "mat", "match", "matchmaker", "matchmaking", "material",
    "max", "member", "menu", "mesh", "message", "meter", "microphone", "middle", "min", "minimap", "minute", "missing", "mode", "model", "most",
    "motor", "mounted", "mouse", "move", "moved", "movement", "multi", "multiplayer", "multiplier", "music", "mute", "muted", "name", "nearest",
    "net", "network", "new", "next", "no", "node", "normal", "not", "nothing", "notice", "notification", "number", "object", "objective", "oculus",
    "of", "off", "offline", "offset", "ok", "old", "on", "only", "open", "opponent", "option", "options", "orange", "orientation", "oscillate",
    "other", "out", "outline", "output", "outside", "over", "overheat", "overlap", "overlay", "override", "overtime", "own", "owner", "page", "pair",
    "panel", "param", "params", "parent", "part", "particle", "party", "pass", "password", "path", "pattern", "pause", "paused", "payload", "pct",
    "peer", "penalty", "percent", "permission", "person", "personal", "phase", "physics", "pickup", "pin", "ping", "pixel", "place", "placeholder",
    "plaque", "platform", "play", "playback", "played", "player", "players", "playing", "podium", "point", "pointer", "pointers", "points", "pool",
    "pop", "popup", "pos", "position", "positions", "possession", "post", "power", "practice", "premium", "press", "pressed", "pressing", "prev",
    "preview", "previous", "price", "primary", "private", "product", "products", "profile", "progress", "progression", "projected", "projectile",
    "property", "public", "punch", "punched", "punching", "purchase", "purchased", "quality", "queue", "queued", "quit", "radius", "random", "range",
    "rank", "rarity", "rate", "ratio", "ray", "ready", "real", "receive", "received", "recent", "recenter", "red", "refresh", "refreshed", "region",
    "release", "released", "remaining", "remote", "remove", "render", "report", "reports", "request", "required", "reset", "respawn", "restart",
    "restarted", "restore", "result", "resume", "reticle", "return", "reverse", "reward", "rewards", "ribbon", "right", "role", "root", "rot",
    "rotation", "round", "rounds", "row", "rule", "rules", "saturation", "save", "saved", "saves", "scale", "scan", "scene", "score", "scored",
    "scoring", "screen", "script", "scroll", "scrollable", "search", "season", "second", "secondary", "select", "selected", "self", "send", "sensor",
    "sent", "server", "service", "set", "setting", "settings", "sfx", "shadow", "shadows", "shake", "shape", "shared", "sheet", "shield", "shot",
    "shots", "should", "show", "shown", "shutdown", "side", "size", "skip", "slider", "slot", "small", "smooth", "smoothing", "social", "socket",
    "sound", "source", "space", "spawn", "spawned", "special", "spectator", "spectators", "speech", "speed", "splash", "spline", "spot", "sprite",
    "sprites", "square", "stack", "stage", "standard", "star", "start", "started", "starting", "stat", "state", "states", "static", "stats", "status",
    "stay", "steal", "steals", "stick", "stop", "stopped", "storage", "store", "stored", "stream", "string", "stun", "stunned", "stuns", "style",
    "sub", "subtitle", "succeeded", "success", "switch", "switched", "symbol", "symbols", "sync", "system", "tab", "table", "tag", "target", "team",
    "teammate", "teammates", "teams", "teleport", "teleported", "tertiary", "test", "text", "texture", "threshold", "throw", "thrown", "thumb",
    "tier", "tile", "tiles", "time", "timeout", "timer", "times", "timestamp", "tint", "tip", "title", "to", "toggle", "token", "too", "tool", "top",
    "total", "touch", "track", "train", "training", "transform", "transition", "trigger", "tutorial", "two", "txt", "type", "ui", "unavailable",
    "unblock", "unequipped", "unload", "unloaded", "unlock", "unlocked", "unlocks", "unmute", "unmuted", "unpaused", "up", "update", "updated",
    "upper", "upsell", "use", "used", "user", "users", "value", "values", "variable", "vector", "velocity", "verbose", "version", "vertical",
    "victory", "view", "viewport", "visible", "voice", "void", "voip", "volume", "volumes", "vote", "voted", "wait", "waiting", "wall", "warning",
    "warp", "warping", "weapon", "weekly", "weight", "when", "while", "whole", "widget", "width", "win", "window", "winner", "wins", "with", "world",
    "wrist", "write", "yaw", "year", "yes", "zone", "zones",
};
static_assert(std::ranges::is_sorted(kRunTogether));

}  // namespace

// Fewest words win.
std::string known_words_apart(std::string_view run) {
    if (std::ranges::binary_search(kRunTogether, run)) return std::string(run);
    constexpr std::size_t kNoWay = ~std::size_t{0};
    std::vector<std::size_t> words(run.size() + 1, kNoWay), from(run.size() + 1, 0);   // the fewest words up to a letter, and where the last starts
    words[0] = 0;
    for (std::size_t at = 0; at < run.size(); ++at) {
        if (words[at] == kNoWay) continue;
        const auto same_letter = std::ranges::equal_range(kRunTogether, run[at], {}, [](std::string_view word) { return word[0]; });
        for (const std::string_view word : same_letter) {
            const std::size_t end = at + word.size();
            if (end > run.size() || run.substr(at, word.size()) != word || words[end] <= words[at] + 1) continue;
            words[end] = words[at] + 1;
            from[end] = at;
        }
    }
    if (words[run.size()] == kNoWay) return {};
    std::string out;
    for (std::size_t end = run.size(); end != 0; end = from[end]) out = std::string(run.substr(from[end], end - from[end])) + (out.empty() ? "" : " ") + out;
    return out;
}

std::string friendly_label(std::string_view raw) {
    std::string out, word;
    const auto  end_word = [&] {
        const std::string apart = word.size() < 5 ? word : known_words_apart(word);
        out += apart.empty() ? word : apart;
        word.clear();
    };
    bool word_break = false;
    char previous = '\0';
    for (const char c : raw) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (!std::isalnum(u)) {
            word_break = true;
        } else {
            if (std::isupper(u) && std::islower(static_cast<unsigned char>(previous))) word_break = true;
            if (word_break) {
                end_word();
                if (!out.empty()) out += ' ';
            }
            word_break = false;
            word += static_cast<char>(std::tolower(u));
        }
        previous = c;
    }
    end_word();
    if (!out.empty()) out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

namespace {

bool g_hex_script_title = false;

// `named` is false for a script known only by its category, which its host object completes.
struct OwnScriptName {
    std::string text;
    bool        named{};
};

OwnScriptName own_script_name(u64 asset) {
    const StockScriptCatalog* catalog = shared_stock_script_catalog();
    if (catalog) {
        if (const auto role = catalog->roles.find(asset); role != catalog->roles.end() && !role->second.empty()) {
            std::string name = role->second;
            name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
            return {std::move(name), true};
        }
    }
    // A stock script rebuilt under a map's own key (stock_<id> on that map) reads as the stock script it copies.
    if (const std::optional<std::string> local = foundation::map_scoped_local_name(asset))
        if (const std::optional<u64> stock = stock_graph_asset(*local); stock && *stock != asset) return own_script_name(*stock);
    const std::string name = script::display_name(asset);
    if (!name.empty() && !name.starts_with("0x")) return {friendly_label(name), true};
    const ScriptCategory category = catalog ? script_category(*catalog, asset) : ScriptCategory::NotInCensus;
    switch (category) {
        case ScriptCategory::GamemodeLogic:      return {"Gamemode logic script", false};
        case ScriptCategory::GameStateReads:     return {"Game state script", false};
        case ScriptCategory::Presentation:       return {"Presentation script", false};
        case ScriptCategory::NoRecoveredClasses: return {"Stock script", false};
        case ScriptCategory::NotInCensus:        break;
    }
    return {"Script", false};
}

}  // namespace

std::string script_display_name(const model::Document& doc, ActorId host, Symbol64 instance) {
    const std::vector<script::HostedScript> scripts = script::scripts_on(doc, host);
    const auto self = std::find_if(scripts.begin(), scripts.end(), [&](const script::HostedScript& s) { return s.instance == instance; });
    if (self == scripts.end()) return "Unnamed script";
    if (detail::g_raw_script_ids || g_hex_script_title) return script_display_name(self->asset);
    const OwnScriptName name = own_script_name(self->asset);
    if (name.named) return name.text;
    std::size_t place = 0, alike = 0;
    for (const script::HostedScript& s : scripts) {
        const OwnScriptName other = own_script_name(s.asset);
        if (other.named || other.text != name.text) continue;
        ++alike;
        if (s.instance == instance) place = alike;
    }
    std::string title = name.text + " on " + script_host_label(doc, host);
    if (alike > 1) title += " (" + std::to_string(place) + ")";
    return title;
}

std::string script_display_name(const model::Document& doc, u64 asset) {
    if (const std::optional<script::HostedScript> first = script::first_script_of(doc, asset)) {
        return script_display_name(doc, first->host, first->instance);
    }
    return script_display_name(asset);
}

std::string script_display_name(u64 asset) {
    if (detail::g_raw_script_ids) return foundation::planted_text("raw-script-id", {.value = asset});
    const OwnScriptName name = own_script_name(asset);
    if (name.named) return name.text;
    if (g_hex_script_title) return foundation::planted_text("hex-title", {.value = asset});
    return name.text == "Script" ? shown_symbol(asset) : name.text + " (" + shown_symbol(asset) + ")";
}

void plant_hex_script_title_for_test(bool on) { g_hex_script_title = on; }

std::string script_name_on(const model::Document& doc, ActorId host, u64 asset) {
    for (const script::HostedScript& s : script::scripts_on(doc, host)) {
        if (s.asset == asset) return script_display_name(doc, host, s.instance);
    }
    return script_display_name(doc, asset);
}

std::string script_asset_label(const model::Document& doc, u64 asset) {
    std::vector<ActorId> hosts;
    for (const persist::ScriptRow& r : persist::script_rows(doc)) {
        if (r.asset == asset && r.on && std::find(hosts.begin(), hosts.end(), r.actor) == hosts.end()) hosts.push_back(r.actor);
    }
    if (hosts.size() <= 1 || detail::g_raw_script_ids) return hosts.empty() ? script_display_name(doc, asset) : script_name_on(doc, hosts[0], asset);
    const OwnScriptName name = own_script_name(asset);
    const std::string objects = std::to_string(hosts.size()) + " objects";
    return name.named ? name.text + " (on " + objects + ")" : name.text + " on " + objects;
}

namespace {
bool g_doc_free_list_titles = false;
bool g_unnumbered_alike_titles = false;
}  // namespace

void plant_doc_free_list_titles_for_test(bool on) { g_doc_free_list_titles = on; }
void plant_unnumbered_alike_titles_for_test(bool on) { g_unnumbered_alike_titles = on; }

std::unordered_map<u64, std::string> level_script_titles(const model::Document& doc) {
    // A switched-off script has left its object's component list, so its row is what still names the object.
    // Keyed by asset id: the one order alike titles are numbered in, whichever list shows them.
    std::map<u64, persist::ScriptRow> row_of;
    for (const persist::ScriptRow& r : persist::script_rows(doc)) {
        const auto [it, fresh] = row_of.try_emplace(r.asset, r);
        if (!fresh && !it->second.on && r.on) it->second = r;
    }
    struct Titled {
        u64         asset{};
        ActorId     host{};
        bool        named{};
        std::string title;
    };
    std::vector<Titled> titled;
    titled.reserve(row_of.size());
    for (const auto& [asset, row] : row_of) {
        const OwnScriptName own = own_script_name(asset);
        std::string title;
        if (row.on) title = script_name_on(doc, row.actor, asset);
        else if (own.named || detail::g_raw_script_ids) title = script_display_name(asset);
        else title = own.text + " on " + script_host_label(doc, row.actor);
        titled.push_back({asset, row.actor, own.named, std::move(title)});
    }
    const auto alike_counts = [&] {
        std::unordered_map<std::string, std::size_t> counts;
        for (const Titled& t : titled) ++counts[t.title];
        return counts;
    };
    std::unordered_map<std::string, std::size_t> counts = alike_counts();
    for (Titled& t : titled) {
        if (t.named && counts[t.title] > 1) t.title += " on " + script_host_label(doc, t.host);
    }
    counts = alike_counts();
    std::unordered_map<std::string, std::size_t> seen;
    std::unordered_map<u64, std::string> titles;
    titles.reserve(titled.size());
    for (Titled& t : titled) {
        const std::size_t alike = counts[t.title];
        if (alike > 1 && !g_unnumbered_alike_titles) {
            const std::size_t place = ++seen[t.title];
            t.title += " (" + std::to_string(place) + " of " + std::to_string(alike) + ")";
        }
        titles.emplace(t.asset, std::move(t.title));
    }
    return titles;
}

std::vector<std::string> script_list_titles(const model::Document& doc, std::span<const u64> assets) {
    std::vector<std::string> titles;
    titles.reserve(assets.size());
    if (g_doc_free_list_titles) {
        for (const u64 asset : assets) titles.push_back(script_display_name(asset));
        return titles;
    }
    const std::unordered_map<u64, std::string> level = level_script_titles(doc);
    for (const u64 asset : assets) {
        const auto found = level.find(asset);
        titles.push_back(found != level.end() ? found->second : script_display_name(asset));
    }
    return titles;
}

std::string script_level_title(const EditorController& controller, u64 asset) {
    struct Inputs {
        const model::Document* doc{};
        u64                    generation{}, edits{}, labels{}, object_names{};
        bool                   operator==(const Inputs&) const = default;
    };
    thread_local Inputs                                               built;
    thread_local std::optional<std::unordered_map<u64, std::string>> titles;
    const model::Document& doc = controller.document();
    const Inputs now{&doc, controller.document_generation(), controller.edit_revision(), controller.label_revision(), object_refs().generation()};
    if (!titles || !(built == now)) {
        titles = level_script_titles(doc);
        built = now;
    }
    const auto found = titles->find(asset);
    return found != titles->end() ? found->second : script_display_name(asset);
}

std::optional<u64> stock_graph_asset(std::string_view graph) {
    constexpr std::string_view kPrefix = "stock_";
    if (graph.size() != kPrefix.size() + 16 || !graph.starts_with(kPrefix)) return std::nullopt;
    u64 asset = 0;
    const char* first = graph.data() + kPrefix.size();
    const auto [end, error] = std::from_chars(first, graph.data() + graph.size(), asset, 16);
    if (error != std::errc{} || end != graph.data() + graph.size()) return std::nullopt;
    return asset;
}

std::string graph_display_name(std::string_view graph) {
    const std::optional<u64> asset = stock_graph_asset(graph);
    return asset ? script_display_name(*asset) : std::string(graph);
}

std::string graph_display_name(const model::Document& doc, std::string_view graph) {
    const std::optional<u64> asset = stock_graph_asset(graph);
    return asset ? script_display_name(doc, *asset) : std::string(graph);
}

std::string name_scripts_in(std::string text) {
    if (detail::g_raw_script_ids) return text;
    static const std::regex kScriptId(R"(\bstock_([0-9a-fA-F]{16})\b|\b([Ss]cript) (?:0x)?([0-9a-fA-F]{16})\b)");
    std::string out;
    auto last = text.cbegin();
    for (std::sregex_iterator it(text.begin(), text.end(), kScriptId), end; it != end; ++it) {
        const std::smatch& m = *it;
        out.append(last, m[0].first);
        const bool stock_graph = m[1].matched;
        const std::string hex = stock_graph ? m[1].str() : m[3].str();
        const std::string name = script_display_name(std::strtoull(hex.c_str(), nullptr, 16));
        out += stock_graph ? name : m[2].str() + " '" + name + "'";
        last = m[0].second;
    }
    out.append(last, text.cend());
    return out;
}

}  // namespace echo::ui
