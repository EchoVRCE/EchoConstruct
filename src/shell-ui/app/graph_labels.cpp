// Plain names for nodes and their inputs (data/scripts/node_labels.tsv), and the node search that knows them.
#include "graph_page.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <map>
#include <unordered_map>

#include <echo/foundation/id_name.hpp>
#include <ui/name_rank.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/symbol_choices.hpp>

#include "node_library_panel.hpp"

namespace echo::shell {
namespace {

using script::NodeTypeInfo;

struct Labels {
    std::map<std::string, std::string, std::less<>> nodes;
    std::unordered_map<std::string, std::map<std::string, std::string, std::less<>>> ports;   // by type; "*" is any type
    struct OtherWords {
        std::string text;   // what a map maker may type for a node, in lower case
        std::size_t row;    // a higher row is listed first
    };
    std::unordered_map<std::string, OtherWords> other_words;
};

constexpr std::string_view kOtherWords = "other words";   // not an input's name: those have no spaces

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

const Labels& labels() {
    static const Labels loaded = [] {
        Labels out;
        const std::optional<std::filesystem::path> folder = ui::find_stock_script_data();
        if (!folder) return out;
        std::ifstream in(*folder / "node_labels.tsv");
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const std::size_t first = line.find('\t');
            const std::size_t second = first == std::string::npos ? first : line.find('\t', first + 1);
            if (line.starts_with('#') || second == std::string::npos) continue;
            const std::string type = line.substr(0, first), port = line.substr(first + 1, second - first - 1);
            if (port == kOtherWords) out.other_words.try_emplace(type, lower(line.substr(second + 1)), out.other_words.size());
            else (port.empty() ? out.nodes[type] : out.ports[type][port]) = line.substr(second + 1);
        }
        return out;
    }();
    return loaded;
}

bool is_axis(std::string_view port) {
    return port.size() > 2 && port[port.size() - 2] == '.' && std::string_view("xyzw").find(port.back()) != std::string_view::npos;
}

std::string named_port(const std::string& type, std::string_view port) {
    const auto& all = labels().ports;
    for (const std::string& of : {type, std::string("*")}) {
        const auto rows = all.find(of);
        if (rows == all.end()) continue;
        if (const auto row = rows->second.find(port); row != rows->second.end()) return row->second;
    }
    if (is_axis(port)) {
        return named_port(type, port.substr(0, port.size() - 2)) + ' ' + static_cast<char>(std::toupper(static_cast<unsigned char>(port.back())));
    }
    return ui::friendly_label(port);
}

bool has_every_word(std::string_view folded, std::string_view words) {
    while (!words.empty()) {
        const std::size_t end = std::min(words.find(' '), words.size());
        if (folded.find(words.substr(0, end)) == std::string_view::npos) return false;
        words.remove_prefix(std::min(end + 1, words.size()));
    }
    return true;
}

// "when the player enters" asks for "player enters". A search of nothing but such words keeps them.
std::string asked_words(std::string_view typed) {
    constexpr std::string_view kFillers[] = {"a", "an", "the", "when", "if", "is", "to", "of", "my", "i", "it"};
    std::string out;
    for (std::string_view rest = typed; !rest.empty();) {
        const std::size_t      end = std::min(rest.find(' '), rest.size());
        const std::string_view word = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        if (word.empty() || std::ranges::find(kFillers, word) != std::end(kFillers)) continue;
        if (!out.empty()) out += ' ';
        out += word;
    }
    return out.empty() ? std::string(typed) : out;
}

std::string_view game_name(const NodeTypeInfo& type) {
    std::string_view name = type.friendly;   // "R15 Enable Input": the prefix only says which game it was made for
    for (const std::string_view prefix : {"R15 ", "Net "})
        if (name.starts_with(prefix) && name.size() > prefix.size()) name.remove_prefix(prefix.size());
    return name;
}

}  // namespace

std::string_view node_label(const NodeTypeInfo& type) {
    const auto it = labels().nodes.find(type.name);
    return it != labels().nodes.end() ? std::string_view(it->second) : game_name(type);
}

std::string_view port_label(const NodeTypeInfo& type, std::string_view port) {
    static std::unordered_map<std::string, std::map<std::string, std::string, std::less<>>> made;
    auto& ports = made[type.name];
    if (const auto it = ports.find(port); it != ports.end()) return it->second;
    std::string label = named_port(type.name, port);
    // two inputs that would read the same keep their own names
    for (const script::CatalogPort& other : type.ports) {
        if (other.name != port && named_port(type.name, other.name) == label) {
            label = ui::friendly_label(port);
            break;
        }
    }
    return ports.emplace(std::string(port), std::move(label)).first->second;
}

std::string exit_label(u64 name_hash) {
    std::string name = foundation::deployed_game_name(name_hash).value_or(std::string());
    if (name.empty() || name == "exec_out") return {};
    if (name == "exec_true") return "Yes";
    if (name == "exec_false") return "No";
    if (name == "exec_default") return "Anything else";
    if (name.starts_with("exec_abort")) return "Stopped early";
    if (name.starts_with("exec_")) name.erase(0, 5);
    if (std::ranges::all_of(name, [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; })) return "When it is " + name;
    name = ui::plain_event_name(name);
    name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
    return name;
}

std::string exit_label(const NodeTypeInfo& type, u64 name_hash) {
    const bool loops = type.role == script::NodeRole::ForLoop || type.role == script::NodeRole::Repeat || type.role == script::NodeRole::While;
    return loops && name_hash == script::kWhileBodyHash ? "Each time" : exit_label(name_hash);
}

std::string plain_problem(const script::AuthoredGraph& g, std::string_view message) {
    constexpr std::string_view kNode = " (node ", kTo = " -> ";
    std::string         out;
    const NodeTypeInfo* type = nullptr;   // of the step named last: the inputs quoted after it are its own
    while (!message.empty()) {
        const std::size_t open = message.find('\''), close = open == std::string_view::npos ? open : message.find('\'', open + 1);
        if (close == std::string_view::npos) break;
        const std::string_view quoted = message.substr(open + 1, close - open - 1);
        out += message.substr(0, open + 1);
        message.remove_prefix(close);
        const std::string_view after = message.substr(1);
        if (after.starts_with(kNode)) {
            const std::size_t       end = std::min(after.find(')'), after.size() - 1);
            const script::GraphNode* n = g.node(static_cast<u32>(std::strtoul(std::string(after.substr(kNode.size(), end - kNode.size())).c_str(), nullptr, 10)));
            type = n != nullptr && ui::script_catalog() != nullptr ? ui::script_catalog()->find(n->type) : nullptr;
            out += type != nullptr ? node_label(*type) : quoted;
            out += '\'';
            message.remove_prefix(end + 2);
            if (message.starts_with(kTo)) {
                out += ": ";
                message.remove_prefix(kTo.size());
            }
            continue;
        }
        const bool input = type != nullptr && std::ranges::any_of(type->ports, [&](const script::CatalogPort& p) { return p.name == quoted; });
        out += input ? port_label(*type, quoted) : quoted;
        out += '\'';
        message.remove_prefix(1);
    }
    return out.append(message);
}

void list_nodes(std::string_view text, const script::DragPin* wire, std::vector<u32>& rows) {
    rows.clear();
    const script::NodePalette* palette = editor_palette();
    if (palette == nullptr) return;
    const auto entries = palette->entries();
    static const script::NodePalette* folded_for = nullptr;
    static std::vector<std::string>   folded;   // each entry's plain name in lower case
    if (folded_for != palette) {
        folded_for = palette;
        folded.clear();
        for (const script::PaletteEntry& e : entries) folded.push_back(lower(node_label(*e.info)));
    }
    const auto find = [&](std::string_view typed, std::vector<u32>& out) {
        const script::PaletteQuery query = script::node_list_query(typed);
        if (wire != nullptr) palette->compatible(*wire, query, out);
        else palette->search(query, out);
    };
    const std::string typed = asked_words(lower(text));
    find(typed, rows);
    if (typed.find_first_not_of(' ') != std::string::npos) {
        std::vector<u32> all;
        find({}, all);
        std::vector<char> listed(entries.size());
        const auto& other_words = labels().other_words;
        struct Hit {
            ui::StepRank rank;
            std::size_t  row;   // the nodes with other words come first, in the file's order
            u32          entry;
        };
        std::vector<Hit> hits;
        for (const u32 i : all) {
            const NodeTypeInfo& type = *entries[i].info;
            const auto          other = other_words.find(type.name);
            const bool          known = other != other_words.end();
            const std::string   words = known ? folded[i] + ' ' + other->second.text : folded[i];
            const ui::StepNames names{folded[i], game_name(type), words, labels().nodes.contains(type.name)};
            const ui::StepRank  rank = ui::step_rank(names, text, typed);
            if (rank.name == ui::kOtherMatch && !has_every_word(folded[i], typed)) continue;
            hits.push_back({rank, known ? other->second.row : other_words.size(), i});
            listed[i] = 1;
        }
        std::erase_if(rows, [&](u32 i) { return listed[i] != 0; });
        std::ranges::stable_sort(hits, {}, [](const Hit& h) { return std::tuple(h.rank.raw, h.rank.name, h.row); });
        std::vector<u32> first;
        for (const Hit& h : hits) first.push_back(h.entry);
        rows.insert(rows.begin(), first.begin(), first.end());
    }
    std::stable_partition(rows.begin(), rows.end(), [&](u32 i) { return entries[i].badge != script::Proof::Unavailable; });
}

}  // namespace echo::shell
