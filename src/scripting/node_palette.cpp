#include <echo/scripting/node_palette.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <fstream>
#include <map>
#include <sstream>
#include <unordered_map>

namespace echo::script {
namespace {

namespace fs = std::filesystem;
using detail::PaletteMutant;

std::atomic<PaletteMutant> g_list_mutant{PaletteMutant::None};

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

// Rows of a tab-separated file, `#` comments and blank lines skipped.
std::vector<std::vector<std::string>> read_tsv(const fs::path& path) {
    std::vector<std::vector<std::string>> rows;
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> cells;
        std::stringstream ss(line);
        for (std::string cell; std::getline(ss, cell, '\t');) cells.push_back(cell);
        rows.push_back(std::move(cells));
    }
    return rows;
}

bool takes_exec(const NodeTypeInfo& e) {
    return !(e.is_flow || e.is_expression || e.role == NodeRole::Operator || e.role == NodeRole::GetVariable);
}

bool is_value(const NodeTypeInfo& e) {
    return e.is_expression || e.role == NodeRole::Operator || e.role == NodeRole::GetVariable;
}


// The one-word type a search names (`in:real`); pin_type_name is the friendly, possibly spaced, label.
std::string_view type_token(PinType t) {
    switch (t) {
    case PinType::Int: return "int";
    case PinType::Real: return "real";
    case PinType::Symbol: return "symbol";
    case PinType::SoundSymbol: return "sound";
    case PinType::Bool: return "bool";
    case PinType::Text:
    case PinType::FixedText: return "text";
    case PinType::Actor: return "actor";
    case PinType::Vector: return "vector";
    case PinType::Real2: return "real2";
    }
    return "value";
}

// Ports whose value a wire cannot set: On Event / Send Event take their event, component and limit from the node.
bool wireable_input(const NodeTypeInfo& e, const CatalogPort& p) {
    if (p.output) return false;
    if (e.role != NodeRole::OnEvent && e.role != NodeRole::SendEvent) return true;
    return !(p.name.starts_with("event") || p.name.starts_with("component") || p.name.starts_with("limit") || p.name.starts_with("once"));
}

bool on_wire_side(const NodeTypeInfo& e, const CatalogPort& p, const DragPin& pin) {
    if (pin.kind == DragPin::Kind::DataIn) return p.output;
    return wireable_input(e, p) && vector_input_of(e, p.name) == nullptr;
}

}  // namespace

bool port_takes_pin(const NodeTypeInfo& e, const CatalogPort& p, const DragPin& pin) {
    if (pin.kind != DragPin::Kind::DataOut && pin.kind != DragPin::Kind::DataIn) return false;
    if (!on_wire_side(e, p, pin)) return false;
    const bool want_input = pin.kind == DragPin::Kind::DataOut;
    if (!(want_input ? wire_types_fit(pin.type, p.type) : wire_types_fit(p.type, pin.type))) return false;
    return p.type != PinType::Vector || static_cast<int>(vector_port_axes(e, p.name, p.output).size()) == pin.numbers;
}

std::optional<std::string> first_compatible_port(const NodeTypeInfo& e, const DragPin& pin, PaletteMutant mutant) {
    if (pin.kind != DragPin::Kind::DataOut && pin.kind != DragPin::Kind::DataIn) return std::nullopt;
    // A Get/Set Variable's value takes its variable's type, which a new node has not picked yet.
    if (e.role == NodeRole::GetVariable || e.role == NodeRole::SetVariable) return std::nullopt;
    for (const CatalogPort& p : e.ports) {
        if (!on_wire_side(e, p, pin)) continue;
        if (mutant == PaletteMutant::CompatibleIgnoresType || port_takes_pin(e, p, pin)) return p.name;
    }
    return std::nullopt;
}

NodePalette NodePalette::build(const NodeCatalog& c, const ProofLedger& ledger, const fs::path& scripts_dir,
                               PaletteMutant mutant, std::shared_ptr<const NodeDocs> docs) {
    std::unordered_map<std::string, u32> uses;
    for (const auto& row : read_tsv(scripts_dir / "palette.tsv")) {
        if (row.size() >= 2 && row[0] != "type") uses[row[0]] = static_cast<u32>(std::strtoul(row[1].c_str(), nullptr, 10));
    }
    std::unordered_map<std::string, std::pair<std::string, u32>> family;   // type -> family, row order
    u32 order = 0;
    for (const auto& row : read_tsv(scripts_dir / "f9_families.tsv")) {
        if (row.size() >= 2 && row[0] != "family") family.try_emplace(row[1], row[0], order++);
    }
    if (!docs) docs = std::make_shared<const NodeDocs>(NodeDocs::load(scripts_dir, c));

    NodePalette p;
    p.mutant_ = mutant;
    p.docs_   = docs;
    p.badged_generation_ = ledger.generation();
    std::vector<u32> family_order;
    for (const NodeTypeInfo& e : c.entries()) {
        PaletteEntry row;
        row.info = &e;
        row.doc      = docs->find(e.name);
        row.category = row.doc->category;
        if (mutant == PaletteMutant::NetFirst && e.category.empty() && (e.name.starts_with("R15") || e.name.starts_with("Net"))) {
            row.category = "Multiplayer";
        }
        row.summary  = row.doc->summary;
        const auto fam = family.find(e.name);
        if (fam != family.end()) row.family = fam->second.first;
        family_order.push_back(fam != family.end() ? fam->second.second : ~0u);
        if (const auto u = uses.find(e.name); u != uses.end()) row.stock_uses = u->second;
        row.badge = node_type_proof(e, ledger);
        row.words = lower(e.friendly) + ' ';
        p.name_at_.push_back(static_cast<u32>(row.words.size()));
        row.words += lower(e.name) + ' ' + lower(e.bind_class) + ' ' + lower(row.category) + ' ' + lower(row.family) + ' ' +
                     lower(row.summary) + ' ' + lower(row.doc->use);
        for (const CatalogPort& port : e.ports) {
            const std::string_view token = type_token(port.type);
            row.words += (port.output ? " out:" : " in:") + std::string(token) + ' ' + lower(pin_type_name(port.type)) + ' ' +
                         lower(port.name);
        }
        p.entries_.push_back(std::move(row));
    }

    std::vector<u32> idx(p.entries_.size());
    for (u32 i = 0; i < idx.size(); ++i) idx[i] = i;
    std::stable_sort(idx.begin(), idx.end(), [&](u32 a, u32 b) {
        const PaletteEntry& x = p.entries_[a];
        const PaletteEntry& y = p.entries_[b];
        if (family_order[a] != family_order[b]) return family_order[a] < family_order[b];
        if (x.category != y.category) return x.category < y.category;
        if (x.stock_uses != y.stock_uses) return x.stock_uses > y.stock_uses;
        return x.info->friendly < y.info->friendly;
    });
    std::vector<PaletteEntry> sorted;
    std::vector<u32>          name_at;
    sorted.reserve(idx.size());
    for (u32 i : idx) {
        sorted.push_back(std::move(p.entries_[i]));
        name_at.push_back(p.name_at_[i]);
    }
    p.entries_ = std::move(sorted);
    p.name_at_ = std::move(name_at);
    p.by_name_.resize(p.entries_.size());
    for (u32 i = 0; i < p.by_name_.size(); ++i) p.by_name_[i] = i;
    std::sort(p.by_name_.begin(), p.by_name_.end(),
              [&](u32 a, u32 b) { return p.entries_[a].info->name < p.entries_[b].info->name; });
    return p;
}

const PaletteEntry* NodePalette::find(std::string_view type) const noexcept {
    const auto it = std::lower_bound(by_name_.begin(), by_name_.end(), type,
                                     [&](u32 i, std::string_view t) { return entries_[i].info->name < t; });
    return it != by_name_.end() && entries_[*it].info->name == type ? &entries_[*it] : nullptr;
}

void NodePalette::rebadge(const ProofLedger& ledger) {
    for (PaletteEntry& e : entries_) e.badge = node_type_proof(*e.info, ledger);
    badged_generation_ = ledger.generation();
    ++rebadges_;
}

bool NodePalette::follow(const ProofLedger& ledger) {
    if (mutant_ == detail::PaletteMutant::FollowNeverRebadges) return false;
    if (ledger.generation() == badged_generation_ && mutant_ != detail::PaletteMutant::FollowAlwaysRebadges) return false;
    rebadge(ledger);
    return true;
}

void detail::set_node_list_mutant(PaletteMutant m) { g_list_mutant.store(m, std::memory_order_relaxed); }

PaletteQuery node_list_query(std::string_view text, const NodeListFilters& user) {
    PaletteQuery q{.text = text, .proven_only = user.proven_only, .show_unavailable = user.show_unavailable, .kind = user.kind};
    if (g_list_mutant.load(std::memory_order_relaxed) == PaletteMutant::HideUnavailable) q.show_unavailable = false;
    return q;
}

std::string_view proof_reason(Proof p) {
    switch (p) {
    case Proof::Proven: return "Has a proven form: placed that way, its code equals the game's own compiled code.";
    case Proof::Unchecked:
        return "Unchecked: compiles and passes the load check, but no form of it was compared with the game's scripts. Play-test it.";
    case Proof::EngineRead: return "Engine-read: never used by the game's scripts.";
    case Proof::Unavailable:
        return "Unavailable: this editor cannot compile it yet. You can place it; the map refuses to export until it can.";
    }
    return {};
}

std::string_view entry_note(const PaletteEntry& e) {
    if (!e.summary.empty()) return e.summary;
    return e.stock_uses == 0 ? kUnusedNote : std::string_view{};
}

std::string_view category_parent(std::string_view category) { return category.substr(0, category.find('/')); }

void NodeRecents::note(std::string_view type) {
    if (type.empty()) return;
    const auto old = std::find(types_.begin(), types_.end(), type);
    if (old != types_.end()) types_.erase(old);
    types_.insert(types_.begin(), std::string(type));
    if (types_.size() > kMax) types_.resize(kMax);
}

std::string NodeRecents::save() const {
    std::string out;
    for (const std::string& t : types_) {
        if (!out.empty()) out += ',';
        out += t;
    }
    return out;
}

NodeRecents NodeRecents::load(std::string_view saved) {
    std::vector<std::string_view> listed;
    while (!saved.empty()) {
        const std::size_t comma = saved.find(',');
        listed.push_back(saved.substr(0, comma));
        saved = comma == std::string_view::npos ? std::string_view{} : saved.substr(comma + 1);
    }
    NodeRecents r;
    for (auto it = listed.rbegin(); it != listed.rend(); ++it) r.note(*it);   // oldest first, so the first stays first
    return r;
}

bool NodePalette::accepts(const PaletteEntry& e, const PaletteQuery& q) const {
    if (e.badge == Proof::Unavailable && !q.show_unavailable) return false;
    if (q.proven_only && e.badge != Proof::Proven) return false;
    switch (q.kind) {
    case PaletteKind::All: return true;
    case PaletteKind::Flow: return e.info->is_flow;
    case PaletteKind::Values: return is_value(*e.info);
    case PaletteKind::Steps: return !e.info->is_flow && !is_value(*e.info);
    }
    return true;
}

bool NodePalette::reaches(const PaletteEntry& e, const DragPin& pin) const {
    switch (pin.kind) {
    case DragPin::Kind::ExecOut: return takes_exec(*e.info);
    case DragPin::Kind::ExecIn: return !e.info->exits.empty();
    default: return first_compatible_port(*e.info, pin, mutant_).has_value();
    }
}

namespace {

// The query lowercased into `buf` and split on spaces; words past the buffer are dropped.
std::size_t query_words(std::string_view text, std::array<char, 128>& buf, std::array<std::string_view, 16>& words) {
    const std::size_t n = std::min(text.size(), buf.size());
    for (std::size_t i = 0; i < n; ++i) buf[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(text[i])));
    std::size_t count = 0;
    std::size_t i = 0;
    while (i < n && count < words.size()) {
        while (i < n && std::isspace(static_cast<unsigned char>(buf[i]))) ++i;
        const std::size_t start = i;
        while (i < n && !std::isspace(static_cast<unsigned char>(buf[i]))) ++i;
        if (i > start) words[count++] = std::string_view(buf.data() + start, i - start);
    }
    return count;
}

}  // namespace

void NodePalette::search(const PaletteQuery& q, std::vector<u32>& out) const { collect(nullptr, q, out); }

void NodePalette::compatible(const DragPin& pin, const PaletteQuery& q, std::vector<u32>& out) const {
    collect(&pin, q, out);
}

void NodePalette::collect(const DragPin* pin, const PaletteQuery& q, std::vector<u32>& out) const {
    out.clear();
    std::array<char, 128>             buf{};
    std::array<std::string_view, 16> words{};
    const std::size_t count = query_words(q.text, buf, words);
    const auto matches = [&](u32 i) {
        const PaletteEntry& e = entries_[i];
        if (!accepts(e, q) || (pin != nullptr && !reaches(e, *pin))) return false;
        for (std::size_t w = 0; w < count; ++w) {
            if (e.words.find(words[w]) == std::string::npos) return false;
        }
        return true;
    };
    const auto prefix = [&](u32 i) {
        if (count == 0) return false;
        const std::string_view text = entries_[i].words;
        return text.starts_with(words[0]) || text.substr(name_at_[i]).starts_with(words[0]);
    };
    std::size_t prefixed = 0;
    for (u32 i = 0; i < entries_.size(); ++i) {
        if (!matches(i)) continue;
        out.push_back(i);
        // in place, so no scratch buffer: prefix matches are few and each rotate moves only the plain ones after them
        if (prefix(i)) std::rotate(out.begin() + static_cast<std::ptrdiff_t>(prefixed++), out.end() - 1, out.end());
    }
}

Edit add_connected(const AuthoredGraph& g, const NodeCatalog& c, std::string_view type, float x, float y,
                   const DragPin& pin, PaletteMutant mutant) {
    Edit added = add_node(g, c, type, x, y);
    if (!added.graph) return added;
    const u32 id = added.graph->nodes.back().id;
    const NodeTypeInfo& e = *c.find(type);
    switch (pin.kind) {
    case DragPin::Kind::ExecOut: return connect_exec(*added.graph, c, pin.node, pin.exit, id);
    case DragPin::Kind::ExecIn:
        if (e.exits.empty()) return {{}, e.friendly + " has no exit to run this node."};
        return connect_exec(*added.graph, c, id, e.exits.front().ordinal, pin.node);
    case DragPin::Kind::DataOut:
    case DragPin::Kind::DataIn: {
        const auto port = first_compatible_port(e, pin, mutant);
        if (!port) return {{}, e.friendly + " has no port that takes " + std::string(pin_type_name(pin.type)) + "."};
        return pin.kind == DragPin::Kind::DataOut ? connect_data(*added.graph, c, pin.node, pin.port, id, *port)
                                                  : connect_data(*added.graph, c, id, *port, pin.node, pin.port);
    }
    }
    return added;
}

Proof placement_badge(const GraphNode& n, const NodeCatalog& c, const std::vector<u32>* gap_nodes,
                      const ProofLedger& ledger, PaletteMutant mutant) {
    const NodeTypeInfo* e = c.find(n.type);
    if (e == nullptr || !e->unsupported.empty()) return Proof::Unavailable;
    if (mutant == PaletteMutant::BadgeFromType) return node_type_proof(*e, ledger);
    if (gap_nodes == nullptr) return Proof::Unchecked;
    return std::binary_search(gap_nodes->begin(), gap_nodes->end(), n.id) ? Proof::Unchecked : Proof::Proven;
}

}  // namespace echo::script
