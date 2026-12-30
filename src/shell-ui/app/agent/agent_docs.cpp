#include "agent_docs.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <system_error>

#include <echo/foundation/primitives.hpp>
#include <echo/mcp/ec_tools.hpp>
#include <echo/mcp/json.hpp>

#include "op_registry.hpp"

namespace echo::agent {
namespace {

struct EmbeddedPage {
    const char*          name;
    const unsigned char* bytes;
    std::size_t          size;
};
#include "agent_doc_pages.inc"   // kEmbeddedPages, generated from docs/agent/*.md by CMake

constexpr std::string_view kCore =
    "EchoConstruct edits Echo VR maps. You edit the user's OPEN level live; they see every change and can undo it.\n"
    "Calls: ec_status once. Put ALL reads for a step in ONE ec_read (up to 16 entries) and the whole step in ONE ec_edit "
    "(ops + layout + graphs): one ec_edit is one Undo step. Bind results with \"as\":\"$x\" and use them later in the "
    "same call ($x is the first object, $x.added all of them). Add \"guard\" ({\"max_new_errors\":0,\"expect\":{\"added\":\"6\"}}) to roll back when a check fails; the result "
    "carries validation.\n"
    "dry_run only to delete objects you did not create, for more than 50 ops, or when the user wants a preview.\n"
    "Many objects: a selector, not ids: \"ids\":{\"where\":{\"name\":\"*crate*\"},\"max\":200}.\n"
    "Never invent ids, kinds, node types, ports or events: list them with ec_read scene/script. Only stock content exists.\n"
    "Two-team layouts: mirror with mode rotate_180 and swap_team:true.\n"
    "Do not: delete objects you did not create unless asked; start Play or export into the game unless asked (it waits "
    "for the user's Approve click: tell them); change rules the user did not mention. Errors carry \"fix\": retry from it.\n"
    "Docs: ec_docs {} lists topics (read start_here first); ec_docs {\"ops\":[\"place\"]} gives signatures.\n";

struct Profile {
    std::string_view              name, purpose;
    std::vector<std::string_view> topics, ops, reads;   // an op ending in '.' takes every op with that prefix
};
// The cheat sheet names each op under the first profile here that lists it.
const std::vector<Profile>& profiles() {
    static const std::vector<Profile> list = {
        {"layout",
         "make, place, pose, copy, delete objects",
         {"layout", "spatial", "symmetry", "shape", "visibility", "scene_tools"},
         {"create", "place", "pose", "transform", "delete", "reparent", "select", "mirror", "array", "scatter", "key.", "prop.",
          "light.", "display.", "cosmetics.", "volumetric.", "probe.", "track.", "tube.", "backdrop.", "smoothing.", "face.", "zone.", "scene.", "view.",
          "camera.", "select.", "snap.", "blockout.", "surface.", "trigger.", "piece."},
         {"space", "faces", "scene", "visibility", "view", "volume_kinds", "reward_items"}},
        {"find",
         "set any field find shows; Inspector cards",
         {"find", "find_replace", "shape", "particles"},
         {"set_fields", "add_component", "light.", "material.", "screen.", "physics.", "collision.", "bake.", "effect.", "find.", "needs."},
         {"find", "describe", "find.query", "needs", "evidence"}},
        {"scripting",
         "script graphs and events",
         {"scripting", "scripting_forms", "scripting_checks", "doors", "movers", "door_reference", "door_events"},
         {"graph.", "event.", "stock_script.", "stock_graph.", "mover.", "script.", "prefab."},
         {"script", "graph_check"}},
        {"materials",
         "textures, materials, sounds, meshes",
         {"materials_models", "material_layers", "textures", "audio", "assets"},
         {"array", "set_fields", "ambient_sound.", "sound_zone.", "sound.", "sounds.", "material.", "texture.", "component.import_texture", "mesh.", "resource."},
         {"scene"}},
        {"gamemode", "gamemode rules, parts, scoreboards, checks", {"gamemodes", "gamemode_ops", "gamemode_parts", "validation_export"}, {"mode.", "validate.", "create", "mirror"}, {"gamemode", "scene", "values"}},
        {"ui", "screens and their elements", {"screens"}, {"set_fields", "mirror", "screen."}, {"scene", "screens", "screen_elements", "screen_pictures"}},
        {"project",
         "rules, models, level, files, versions, publishing",
         {"project", "project_jobs", "library", "play_post", "runtime"},
         {"rules.", "model.", "level.", "file.", "rename", "remove_component", "runtime.", "version.", "quest.", "library.", "kit.",
          "share.", "play.", "post.", "publish.", "origins."},
         {"find", "describe", "file", "version.list", "problems", "map_cost"}},
    };
    return list;
}

struct PromptDef {
    std::string_view name, topic, description;
};
constexpr PromptDef kPrompts[] = {
    {"block_out_symmetric_arena", "layout", "Block out a two-team arena with a keyed, rotate_180-symmetric layout."},
    {"add_gamemode", "gamemodes", "Make a custom gamemode: base, rules, parts, a scoreboard, Build, validate."},
    {"script_a_rule", "scripting", "Author a match rule as a script graph, attached to the level host."},
    {"material_pass", "materials_models", "Plan a look pass: custom materials, layers, presets, fix-its."},
    {"ui_screen_pass", "screens", "Work on the level's screens and their buttons."},
    {"final_layout_review", "validation_export", "Review a level before hand-over: issues, symmetry, export."},
};

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// The page's first paragraph that is not a heading: its <=200-token summary (MCP_DESIGN 14.2).
std::string summary_of(std::string_view text) {
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t end = text.find("\n\n", pos);
        if (end == std::string_view::npos) end = text.size();
        std::string_view para = text.substr(pos, end - pos);
        while (!para.empty() && para.front() == '\n') para.remove_prefix(1);
        if (!para.empty() && para.front() != '#') return std::string(para);
        pos = end + 2;
    }
    return {};
}

bool op_in(std::string_view op, const std::vector<std::string_view>& list) {
    return std::any_of(list.begin(), list.end(), [op](std::string_view want) {
        return want.ends_with('.') ? op.starts_with(want) : op == want;
    });
}

std::string op_page(const OpDef& op) {
    std::string page = "# " + op.name + "\n\n" + op.summary + "\n\n`" + op.signature + "`\n";
    if (op.name == "create") {
        page += "\nSources:\n";
        for (const CreateSource& s : create_sources()) page += "- `" + s.signature + "`" + (s.summary.empty() ? "" : ": " + s.summary) + "\n";
    }
    for (const std::string& e : op.examples) page += "\nExample: `" + e + "`\n";
    return page;
}

std::string read_page(const ReadKindDef& k) {
    std::string page = "# " + k.kind + " (ec_read)\n\n" + k.summary + "\n\n`" + k.signature + "`\n";
    for (const std::string& e : k.examples) page += "\nExample: `" + e + "`\n";
    return page;
}

// The sheet names op families and read kinds, never signatures: those live on the profile pages and the ops/ and
// reads/ topics, so a new op costs the sheet a word. A family is an unnamespaced op, "light.set", or "ns.*" for two or
// more members; one line per profile: "layout (purpose): create place key.bind display.*".
struct OpFamily {
    std::string              ns;   // "light." for a namespace, the op's name for an unnamespaced op
    std::vector<std::string> members;
};

std::string family_text(const OpFamily& f) {
    if (!f.ns.ends_with('.')) return f.ns;
    return f.members.size() == 1 ? f.ns + f.members.front() : f.ns + "*";
}

std::string make_cheat_sheet() {
    std::vector<std::vector<OpFamily>> families_by_profile(profiles().size());
    for (const OpDef& op : ops()) {
        if (op.name.starts_with("test.")) continue;
        const auto profile = std::find_if(profiles().begin(), profiles().end(), [&](const Profile& p) { return op_in(op.name, p.ops); });
        if (profile == profiles().end()) continue;   // agent_docs_tests names an op no profile lists
        std::vector<OpFamily>& families = families_by_profile[profile - profiles().begin()];
        const std::size_t      dot      = op.name.find('.');
        const std::string      ns       = dot == std::string::npos ? op.name : op.name.substr(0, dot + 1);
        auto family = std::find_if(families.begin(), families.end(), [&](const OpFamily& f) { return f.ns == ns; });
        if (family == families.end()) family = families.insert(families.end(), OpFamily{ns, {}});
        if (dot != std::string::npos) family->members.push_back(op.name.substr(dot + 1));
    }
    std::string sheet = "ec_edit ops by profile; ec_docs {\"profile\":\"layout\"} gives its signatures, {\"ops\":[\"place\"]} one op's:\n";
    for (std::size_t i = 0; i < profiles().size(); ++i) {
        sheet += std::string(profiles()[i].name) + " (" + std::string(profiles()[i].purpose) + "):";
        for (const OpFamily& f : families_by_profile[i]) sheet += " " + family_text(f);
        sheet += "\n";
    }
    sheet += "create from:";
    for (const CreateSource& s : create_sources()) sheet += " " + s.key;
    sheet += "\ngraphs:[{graph,create?,ops:[{op}]}] takes the graph.* ops without \"graph.\"\n";
    sheet += "ec_read kinds; ec_docs {\"reads\":[\"find\"]} gives signatures:";
    for (const ReadKindDef& k : read_kinds()) sheet += " " + k.kind;
    return sheet + "\n";
}

std::uint64_t fnv1a(std::uint64_t h, std::string_view s) {
    for (unsigned char c : s) h = (h ^ c) * 0x100000001b3ull;
    return (h ^ 0xffu) * 0x100000001b3ull;   // separator, so ("ab","c") and ("a","bc") differ
}

Json concise_op(const OpDef& op, bool full) {
    Json o = Json::object();
    o.set("op", op.name);
    o.set("sig", op.signature);
    o.set("summary", op.summary);
    if (op.name == "create") {
        Json sources = Json::array();
        for (const CreateSource& s : create_sources()) sources.push(s.signature);
        o.set("sources", std::move(sources));
    }
    if (full) {
        o.set("schema", Json::parse(op.schema_json).value_or(Json(op.schema_json)));
        Json ex = Json::array();
        for (const std::string& e : op.examples) ex.push(Json::parse(e).value_or(Json(e)));
        o.set("examples", std::move(ex));
    }
    return o;
}

Json concise_read(const ReadKindDef& k, bool full) {
    Json o = Json::object();
    o.set("k", k.kind);
    o.set("sig", k.signature);
    o.set("summary", k.summary);
    if (full) {
        o.set("schema", Json::parse(k.schema_json).value_or(Json(k.schema_json)));
        Json ex = Json::array();
        for (const std::string& e : k.examples) ex.push(Json::parse(e).value_or(Json(e)));
        o.set("examples", std::move(ex));
    }
    return o;
}

bool write_text(const std::filesystem::path& path, std::string_view text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(out);
}

}  // namespace

namespace {

std::vector<DocPage> normalised_pages(std::span<const EmbeddedPage> embedded) {
    std::vector<DocPage> list;
    for (const EmbeddedPage& e : embedded) {
        std::string text;
        text.reserve(e.size);
        for (std::size_t i = 0; i < e.size; ++i) {
            if (e.bytes[i] != '\r') text.push_back(static_cast<char>(e.bytes[i]));
        }
        list.push_back({e.name, std::move(text)});
    }
    std::sort(list.begin(), list.end(), [](const DocPage& a, const DocPage& b) { return a.name < b.name; });
    return list;
}

}  // namespace

std::span<const DocPage> handwritten_pages() {
    static const std::vector<DocPage> pages = normalised_pages(kEmbeddedPages);
    return pages;
}

std::span<const DocPage> guide_pages() {
    static const std::vector<DocPage> pages = normalised_pages(kGuidePages);
    return pages;
}

std::size_t budget_tokens(std::string_view text) {
    return (text.size() * 2 + 6) / 7;
}

// Where an optional argument's default or choices end ("snap?:\"surface\"" -> after the closing quote), or npos to keep
// them: an object value is the argument's shape, not a default.
std::size_t optional_value_end(std::string_view signature, std::size_t from) {
    int depth = 0;
    for (std::size_t j = from; j < signature.size(); ++j) {
        const char c = signature[j];
        if (c == '{') return std::string_view::npos;
        if (depth == 0 && (c == ',' || c == '}' || c == ']')) return j;
        if (c == '[') ++depth;
        if (c == ']') --depth;
    }
    return std::string_view::npos;
}

// The sheet names an optional argument without its default or choices ("snap?", not "snap?:\"surface\""); the op's
// own page and profile keep the full signature.
std::string sheet_signature(std::string_view signature) {
    std::string out;
    out.reserve(signature.size());
    for (std::size_t i = 0; i < signature.size(); ++i) {
        if (signature[i] == ':' && !out.empty() && out.back() == '?') {
            if (const std::size_t end = optional_value_end(signature, i + 1); end != std::string_view::npos) {
                i = end - 1;
                continue;
            }
        }
        const char next = i + 1 < signature.size() ? signature[i + 1] : '\0';
        if (signature[i] == ' ' && !out.empty() && (out.back() == ',' || out.back() == ':' || out.back() == '|' || next == '|')) continue;
        out += signature[i];
    }
    return out;
}

Docs::Docs(std::vector<DocPage> handwritten) {
    for (DocPage& p : handwritten) {
        handwritten_names.push_back(p.name);
        topics[p.name] = std::move(p.text);
    }
    for (const OpDef& op : ops()) {
        if (!op.name.starts_with("test.")) topics["ops/" + op.name] = op_page(op);
    }
    for (const ReadKindDef& k : read_kinds()) topics["reads/" + k.kind] = read_page(k);
    core         = std::string(kCore);
    cheat_sheet  = make_cheat_sheet();
    instructions = core + "Conventions: " + std::string(mcp::conventions()) + "\n" + cheat_sheet;
    for (const Profile& p : profiles()) topics["profiles/" + std::string(p.name)] = *profile(p.name);

    std::uint64_t h = fnv1a(0xcbf29ce484222325ull, instructions);
    for (const auto& [name, text] : topics) h = fnv1a(fnv1a(h, name), text);
    hash = std::to_string(h);   // a version stamp the client compares, not an id
}

std::optional<std::string> Docs::profile(std::string_view name) const {
    const auto it = std::find_if(profiles().begin(), profiles().end(), [name](const Profile& p) { return p.name == name; });
    if (it == profiles().end()) return std::nullopt;
    std::string out = "# Profile: " + std::string(name) + "\n\n";
    for (std::string_view topic : it->topics) {
        if (const auto t = topics.find(topic); t != topics.end()) {
            out += "## " + std::string(topic) + " (ec_docs {\"topics\":[\"" + std::string(topic) + "\"]})\n" + summary_of(t->second) + "\n\n";
        }
    }
    out += "## Ops\n";
    for (const OpDef& op : ops()) {
        if (op_in(op.name, it->ops)) out += op.signature + "\n";
    }
    out += "\n## Reads\n";
    for (const ReadKindDef& k : read_kinds()) {
        if (std::find(it->reads.begin(), it->reads.end(), k.kind) != it->reads.end()) out += k.signature + "\n";
    }
    return out;
}

mcp::ToolResult Docs::call(std::string_view args_json) const {
    const std::optional<Json> parsed = Json::parse(args_json.empty() ? std::string_view("{}") : args_json);
    if (!parsed || !parsed->is_object()) return mcp::tool_error("E_ARGS", "ec_docs arguments are not a JSON object", "Example: {\"topics\":[\"start_here\"]}");
    const Json& args = *parsed;
    const bool  full = args["detail"].as_string() == "full";
    Json        out  = Json::object();
    Json        unknown = Json::array();
    bool        asked = false;

    if (const Json& want = args["topics"]; want.is_array()) {
        asked = true;
        Json list = Json::array();
        for (const Json& name : want.items()) {
            const auto it = topics.find(name.as_string());
            if (it == topics.end()) {
                unknown.push(name);
                continue;
            }
            Json t = Json::object();
            t.set("name", it->first);
            t.set("text", it->second);
            list.push(std::move(t));
        }
        out.set("topics", std::move(list));
    }
    if (const Json& want = args["ops"]; want.is_array()) {
        asked = true;
        Json list = Json::array();
        for (const Json& name : want.items()) {
            const OpDef* op = find_op(name.as_string());
            if (!op) op = find_op("graph." + name.as_string());
            if (op) list.push(concise_op(*op, full));
            else unknown.push(name);
        }
        out.set("ops", std::move(list));
    }
    if (const Json& want = args["reads"]; want.is_array()) {
        asked = true;
        Json list = Json::array();
        for (const Json& name : want.items()) {
            if (const ReadKindDef* k = find_read_kind(name.as_string())) list.push(concise_read(*k, full));
            else unknown.push(name);
        }
        out.set("reads", std::move(list));
    }
    if (const Json& want = args["profile"]; want.is_string()) {
        asked = true;
        if (std::optional<std::string> text = profile(want.as_string())) out.set("profile", *text);
        else unknown.push(want);
    }
    if (const Json& want = args["search"]; want.is_string()) {
        asked = true;
        const std::string needle = lower(want.as_string());
        const std::size_t limit  = static_cast<std::size_t>(std::clamp(args["limit"].as_number(10), 1.0, 50.0));
        // Error text pasted whole rarely appears verbatim (ids and counts differ), so a topic with no exact match
        // still matches on its first line holding every word of the search; exact matches come first.
        std::vector<std::string> words;
        for (std::size_t at = 0; at < needle.size();) {
            const std::size_t end = std::min(needle.find(' ', at), needle.size());
            if (end > at) words.push_back(needle.substr(at, end - at));
            at = end + 1;
        }
        const auto line_at = [](const std::string& text, std::size_t at) {
            const std::size_t line0 = text.rfind('\n', at) == std::string::npos ? 0 : text.rfind('\n', at) + 1;
            const std::size_t line1 = std::min(text.find('\n', at), text.size());
            return text.substr(line0, std::min<std::size_t>(line1 - line0, 160));
        };
        const auto all_words_line = [&words](const std::string& body) -> std::size_t {
            for (std::size_t line0 = 0; line0 < body.size();) {
                const std::size_t      line1 = std::min(body.find('\n', line0), body.size());
                const std::string_view line(body.data() + line0, line1 - line0);
                if (std::ranges::all_of(words, [&](const std::string& w) { return line.find(w) != std::string_view::npos; })) return line0;
                line0 = line1 + 1;
            }
            return std::string::npos;
        };
        Json hits = Json::array(), word_hits = Json::array();
        for (const auto& [name, text] : topics) {
            if (hits.size() >= limit || words.empty()) break;
            const std::string body = lower(text);
            std::size_t       at   = body.find(needle);
            const bool        whole = at != std::string::npos;
            if (!whole && (words.size() < 2 || word_hits.size() >= limit || (at = all_words_line(body)) == std::string::npos)) continue;
            Json hit = Json::array();
            hit.push(name);
            hit.push(line_at(text, at));
            (whole ? hits : word_hits).push(std::move(hit));
        }
        for (const Json& hit : word_hits.items()) {
            if (hits.size() >= limit) break;
            hits.push(hit);
        }
        out.set("search", std::move(hits));
    }
    if (!asked) {
        Json index = Json::array();
        for (const std::string& name : handwritten_names) {
            Json row = Json::array();
            row.push(name);
            row.push(summary_of(topics.find(name)->second));
            index.push(std::move(row));
        }
        out.set("topics", std::move(index));
        Json names = Json::array();
        for (const Profile& p : profiles()) names.push(p.name);
        out.set("profiles", std::move(names));
        out.set("generated", "ops/<op> and reads/<kind> topics; {\"ops\":[...]} or {\"reads\":[...]} for signatures, detail:\"full\" for schemas");
    }
    if (unknown.size()) {
        out.set("unknown", std::move(unknown));
        out.set("fix", "ec_docs {} lists the topics and profiles; op and read names are in the instructions' cheat sheet.");
    }
    out.set("docs_hash", hash);
    return {false, out.dump(), {}};
}

std::optional<mcp::ContentBlock> Docs::resource(std::string_view uri) const {
    if (uri.starts_with(kGuideUriPrefix)) {
        std::string_view name = uri.substr(kGuideUriPrefix.size());
        if (name.ends_with(".md")) name.remove_suffix(3);   // the guide's own relative links name the file
        const std::span<const DocPage> guide = guide_pages();
        const auto page = std::find_if(guide.begin(), guide.end(), [name](const DocPage& p) { return p.name == name; });
        if (page == guide.end()) return std::nullopt;
        return mcp::ContentBlock{mcp::ContentBlock::Text, "text/markdown", page->text};
    }
    std::string topic;
    if (uri.starts_with(kDocsUriPrefix)) topic = std::string(uri.substr(kDocsUriPrefix.size()));
    else if (uri.starts_with(kOpsUriPrefix)) topic = "ops/" + std::string(uri.substr(kOpsUriPrefix.size()));
    else return std::nullopt;
    const auto it = topics.find(topic);
    if (it == topics.end()) return std::nullopt;
    return mcp::ContentBlock{mcp::ContentBlock::Text, "text/markdown", it->second};
}

std::string Docs::resources_json() const {
    Json list = Json::array();
    for (const std::string& name : handwritten_names) {
        Json r = Json::object();
        r.set("uri", std::string(kDocsUriPrefix) + name);
        r.set("name", name);
        r.set("description", summary_of(topics.find(name)->second));
        r.set("mimeType", "text/markdown");
        list.push(std::move(r));
    }
    for (const DocPage& page : guide_pages()) {
        Json r = Json::object();
        r.set("uri", std::string(kGuideUriPrefix) + page.name);
        r.set("name", "guide/" + page.name);
        r.set("description", "User guide: " + summary_of(page.text));
        r.set("mimeType", "text/markdown");
        list.push(std::move(r));
    }
    return list.dump();
}

std::string Docs::resource_templates_json() const {
    Json list = Json::array();
    Json ops_t = Json::object();
    ops_t.set("uriTemplate", std::string(kOpsUriPrefix) + "{op}");
    ops_t.set("name", "op");
    ops_t.set("description", "One ec_edit op: signature, summary, examples.");
    ops_t.set("mimeType", "text/markdown");
    list.push(std::move(ops_t));
    Json docs_t = Json::object();
    docs_t.set("uriTemplate", std::string(kDocsUriPrefix) + "{topic}");
    docs_t.set("name", "topic");
    docs_t.set("description", "A docs topic, including generated ones such as reads/scene and profiles/layout.");
    docs_t.set("mimeType", "text/markdown");
    list.push(std::move(docs_t));
    return list.dump();
}

std::string Docs::prompts_json() const {
    Json list = Json::array();
    for (const PromptDef& p : kPrompts) {
        Json e = Json::object();
        e.set("name", p.name);
        e.set("description", p.description);
        list.push(std::move(e));
    }
    return list.dump();
}

std::optional<std::string> Docs::prompt(std::string_view name, std::string_view) const {
    const PromptDef* def = nullptr;
    for (const PromptDef& p : kPrompts) {
        if (p.name == name) def = &p;
    }
    if (!def) return std::nullopt;
    const auto page = topics.find(def->topic);
    if (page == topics.end()) return std::nullopt;
    Json content = Json::object();
    content.set("type", "text");
    content.set("text", page->second + "\nStart with ec_status, then follow this playbook in as few calls as it shows.\n");
    Json message = Json::object();
    message.set("role", "user");
    message.set("content", std::move(content));
    Json messages = Json::array();
    messages.push(std::move(message));
    Json result = Json::object();
    result.set("description", def->description);
    result.set("messages", std::move(messages));
    return result.dump();
}

std::filesystem::path skill_folder_in(const std::filesystem::path& chosen) {
    if (g_mutant_skill_folder_flat || chosen.filename() == "echoconstruct") return chosen;
    return chosen / "echoconstruct";
}

std::optional<std::string> Docs::export_skill(const std::filesystem::path& folder, std::string_view editor_version) const {
    std::error_code ec;
    std::filesystem::create_directories(folder / "references", ec);
    if (ec) return "could not create " + echo::path_utf8(folder / "references") + ": " + ec.message();
    std::string skill =
        "---\nname: echoconstruct\ndescription: Edit Echo VR maps in EchoConstruct over MCP: layout, objects, spatial placement, "
        "lighting, scripting, gamemodes, validation and export. Use when the EchoConstruct MCP server is connected.\n---\n\n"
        "# EchoConstruct\n\neditor_version: " + std::string(editor_version) + "\ndocs_hash: " + hash +
        "\n\nPass the hash as ec_status {\"skill_hash\":\"" + hash + "\"}; when ec_status answers skill_stale:true, these files are "
        "older than the editor: export the skill again or use ec_docs.\n\nNo ec_* tools? The editor's Settings > Assistant must allow assistants, and the server must be registered: "
        "`claude mcp add -s user echoconstruct -- \"<editor folder>\\echoconstruct-mcp.exe\"` (pasting the JSON into "
        "`claude mcp add-json` fails in Git Bash). Tools load when a session starts: the user restarts Claude Code.\n\n" + instructions + "\n## References\n";
    for (const std::string& name : handwritten_names) {
        skill += "- references/" + name + ".md: " + summary_of(topics.find(name)->second) + "\n";
        if (!write_text(folder / "references" / (name + ".md"), topics.find(name)->second)) return "could not write " + name + ".md";
    }
    std::string op_ref = "# Ops and reads (generated)\n\n";
    for (const auto& [name, text] : topics) {
        if (name.starts_with("ops/") || name.starts_with("reads/")) op_ref += text + "\n";
    }
    if (!write_text(folder / "references" / "ops.md", op_ref)) return "could not write ops.md";
    skill += "- references/ops.md: every op and read signature with examples\n";
    for (const Profile& p : profiles()) {
        const std::string file = "profile_" + std::string(p.name) + ".md";
        if (!write_text(folder / "references" / file, topics.find("profiles/" + std::string(p.name))->second)) return "could not write " + file;
        skill += "- references/" + file + ": the " + std::string(p.name) + " bundle\n";
    }
    if (!write_text(folder / "SKILL.md", skill)) return "could not write SKILL.md";
    return std::nullopt;
}

const Docs& docs() {
    static const Docs built(std::vector<DocPage>(handwritten_pages().begin(), handwritten_pages().end()));
    return built;
}

namespace {

const bool registered = [] {
    ReadKindDef d;
    d.kind      = "docs";
    d.signature = "docs {topics?, ops?, reads?, profile?, search?, detail?}";
    d.summary   = "The ec_docs lookup, riding along with other reads.";
    d.examples  = {R"({"k":"docs","ops":["place","mirror"]})"};
    d.run       = [](const ReadContext&, const Json& args) -> Result<std::string> {
        const mcp::ToolResult r = docs().call(args.dump());
        if (r.is_error) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_ARGS", "docs read arguments are not a JSON object")});
        return Result<std::string>(r.json);
    };
    register_read_kind(std::move(d));
    return true;
}();

}  // namespace
}  // namespace echo::agent
