#include <ui/graph_literals.hpp>
#include <echo/foundation/planted_text.hpp>

#include <ui/finding_producers.hpp>
#include <ui/script_export.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/stock_scripts.hpp>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace echo::ui::literals {
namespace {

namespace fs = std::filesystem;
using script::AuthoredGraph;
using script::GraphNode;
using script::Literal;
using script::PinType;

constexpr u32 kNone = std::numeric_limits<u32>::max();

// fw_literals_tests' must-fail arms (FEATURES_MASTER_DESIGN 6.3), read once from ECHO_LITERALS_MUTANT.
enum class Mutant { None, RuntimeListed, WrongPosition, HexName, Unregistered };

Mutant mutant() {
    static const Mutant armed = [] {
        char*       value = nullptr;
        std::size_t size = 0;
        Mutant      out = Mutant::None;
        if (_dupenv_s(&value, &size, "ECHO_LITERALS_MUTANT") == 0 && value != nullptr) {
            const std::string_view name = value;
            if (name == "literals-runtime-listed") out = Mutant::RuntimeListed;
            else if (name == "literals-wrong-position") out = Mutant::WrongPosition;
            else if (name == "literals-hex-name") out = Mutant::HexName;
            else if (name == "literals-unregistered") out = Mutant::Unregistered;
            std::free(value);
        }
        return out;
    }();
    return armed;
}

bool names_actor(const Literal& lit) {
    return lit.type == PinType::Actor && !lit.game_none && lit.bits != 0 && lit.bits != script::kMissingActor;
}

bool is_none_symbol(const Literal& lit) { return lit.bits == 0 || lit.bits == ~u64{0}; }

// The node inputs a data wire or a variable read feeds. A wire into "position" also feeds "position.x".
class WiredInputs {
public:
    explicit WiredInputs(const AuthoredGraph& g) {
        inputs_.reserve(g.data.size() + g.reads.size());
        for (const script::DataLink& d : g.data) inputs_.emplace_back(d.to, d.in_port);
        for (const script::VariableRead& r : g.reads) inputs_.emplace_back(r.node, r.port);
        std::sort(inputs_.begin(), inputs_.end());
    }
    bool covers(u32 node, std::string_view port) const {
        if (has(node, port)) return true;
        const std::size_t dot = port.find('.');
        return dot != std::string_view::npos && has(node, port.substr(0, dot));
    }

private:
    bool has(u32 node, std::string_view port) const {
        return std::binary_search(inputs_.begin(), inputs_.end(), std::pair<u32, std::string_view>{node, port});
    }
    std::vector<std::pair<u32, std::string_view>> inputs_;
};

enum class Step { Other, Delay, SetParent, SetPosition, SetRotation };

Step step_of(std::string_view type) {
    if (type == "DelayNode") return Step::Delay;
    if (type == "TransformSetParentNode") return Step::SetParent;
    if (type == "TransformSetPositionNode") return Step::SetPosition;
    if (type == "TransformSetRotationNode") return Step::SetRotation;
    return Step::Other;
}

// The node.literals map is keyed by std::string, so the ports are strings made once.
const std::string kActor = "actor";
const std::string kActorName = "actorname";
const std::string kTargetActorName = "targetactorname";
const std::string kJointName = "jointname";
const std::string kRefPointName = "refpointname";
const std::string kParentType = "parenttype";
const std::string kJointOffsetType = "jointoffsettype";
const std::string kRefPointOffsetType = "refpointoffsettype";
const std::string kTransformOffsetType = "transformoffsettype";
const std::string kAttachOffset[3] = {"attachoffset.x", "attachoffset.y", "attachoffset.z"};
const std::string kAttachRotation[4] = {"attachrotation.x", "attachrotation.y", "attachrotation.z", "attachrotation.w"};
const std::string kSpace = "space";
const std::string kTransform = "transform";
const std::string kPosition[3] = {"position.x", "position.y", "position.z"};
const std::string kLooseAxes[3] = {"x", "y", "z"};

const Literal* literal_of(const GraphNode& node, const std::string& port, PinType type) {
    const auto it = node.literals.find(port);
    return it != node.literals.end() && it->second.type == type ? &it->second : nullptr;
}

bool zero_int(const GraphNode& node, const std::string& port) {
    const Literal* lit = literal_of(node, port, PinType::Int);
    return lit != nullptr && lit->bits == 0;
}

bool none_symbol(const GraphNode& node, const std::string& port) {
    const Literal* lit = literal_of(node, port, PinType::Symbol);
    return lit != nullptr && is_none_symbol(*lit);
}

bool read_reals(const GraphNode& node, std::span<const std::string> ports, std::span<f32> out) {
    for (std::size_t i = 0; i < ports.size(); ++i) {
        const Literal* lit = literal_of(node, ports[i], PinType::Real);
        if (lit == nullptr) return false;
        out[i] = std::bit_cast<f32>(static_cast<u32>(lit->bits));
    }
    return true;
}

struct ChildState {
    u32              chain = kNone;
    bool             parented = false;
    bool             dropped = false;
    LiteralPlacement placement;
};

class PlacementReader {
public:
    explicit PlacementReader(const AuthoredGraph& g) : g_(g), wired_ports_(g) {
        const std::size_t n = g.nodes.size();
        index_.reserve(n);
        for (u32 i = 0; i < n; ++i) index_.emplace(g.nodes[i].id, i);
        exits_.assign(n, 0);
        next_.assign(n, kNone);
        for (const script::ExecLink& link : g.links) {
            const u32 from = at(link.from), to = at(link.to);
            if (from == kNone || to == kNone) continue;
            ++exits_[from];
            next_[from] = to;
        }
        wired_.assign(n, 0);
        for (const script::DataLink& d : g.data)
            if (const u32 to = at(d.to); to != kNone) wired_[to] = 1;
        for (const script::VariableRead& r : g.reads)
            if (const u32 to = at(r.node); to != kNone) wired_[to] = 1;
        chain_of_.assign(n, kNone);
    }

    std::vector<LiteralPlacement> read() {
        walk_start_chains();
        drop_children_moved_elsewhere();
        std::vector<LiteralPlacement> out;
        if (unknown_mover_) return out;
        for (const u64 child : order_) {
            const ChildState& c = children_.at(child);
            if (c.parented && !c.dropped && !poisoned_[c.chain]) out.push_back(c.placement);
        }
        return out;
    }

private:
    u32 at(u32 id) const {
        const auto it = index_.find(id);
        return it == index_.end() ? kNone : it->second;
    }

    // Each start chain is followed while every node on it has exactly one exec link out; a fork, a node that is
    // not a delay or a transform step, or a node already run (a cycle, or another chain's) ends it.
    void walk_start_chains() {
        for (u32 start = 0; start < g_.nodes.size(); ++start) {
            if (g_.nodes[start].type != "OnStart" || chain_of_[start] != kNone) continue;
            const u32 chain = static_cast<u32>(poisoned_.size());
            poisoned_.push_back(0);
            chain_of_[start] = chain;
            for (u32 node = start; exits_[node] == 1;) {
                const u32 to = next_[node];
                if (chain_of_[to] != kNone) break;
                const Step step = step_of(g_.nodes[to].type);
                if (step == Step::Other) break;
                chain_of_[to] = chain;
                if (step != Step::Delay) apply(step, to, chain);
                node = to;
            }
        }
    }

    ChildState& touch(u64 child, u32 chain) {
        auto [it, fresh] = children_.try_emplace(child);
        ChildState& c = it->second;
        if (fresh) {
            c.chain = chain;
            c.placement.child = child;
            order_.push_back(child);
        } else if (c.chain != chain) {
            c.dropped = true;   // two start chains run in an order the graph does not fix
        }
        return c;
    }

    // The child a transform step moves, or 0 when its actor input is wired or names no actor: such a step could
    // move any child in the graph.
    u64 named_child(u32 index, Step step) const {
        const GraphNode&   node = g_.nodes[index];
        const std::string& port = step == Step::SetParent ? kActorName : kActor;
        const Literal*     actor = literal_of(node, port, PinType::Actor);
        return actor != nullptr && names_actor(*actor) && !wired_ports_.covers(node.id, port) ? actor->bits : 0;
    }

    // A step with any other run-time input (a data wire, a variable read, a clip curve) lists nothing on its chain.
    void apply(Step step, u32 index, u32 chain) {
        const GraphNode& node = g_.nodes[index];
        const u64        child = named_child(index, step);
        if (child == 0) {
            unknown_mover_ = true;
            return;
        }
        if ((wired_[index] != 0 || node.clip.has_value()) && mutant() != Mutant::RuntimeListed) {
            poisoned_[chain] = 1;
            return;
        }
        ChildState& c = touch(child, chain);
        if (step == Step::SetParent) set_parent(node, c);
        else if (step == Step::SetPosition) set_position(node, c);
        else c.dropped = true;   // the rotation node's mode encoding is not decoded
    }

    // The one parenting shape decoded from a stock graph (78a2b7d015ce6086): a named parent, no joint, no reference
    // point, every offset type 0, so the attach offset is the child's local transform under the parent. A "no object"
    // or empty parent is not read as the world: no stock graph shows what the game does with it.
    static void set_parent(const GraphNode& node, ChildState& c) {
        const Literal* parent = literal_of(node, kTargetActorName, PinType::Actor);
        f32            offset[3]{}, rotation[4]{};
        const bool decoded = parent != nullptr && names_actor(*parent) && none_symbol(node, kJointName) &&
                             none_symbol(node, kRefPointName) && zero_int(node, kParentType) && zero_int(node, kJointOffsetType) &&
                             zero_int(node, kRefPointOffsetType) && zero_int(node, kTransformOffsetType) &&
                             read_reals(node, kAttachOffset, offset) && read_reals(node, kAttachRotation, rotation);
        if (!decoded) {
            c.dropped = true;
            return;
        }
        c.parented = true;
        c.placement.parent = parent->bits;
        c.placement.local_position = {offset[0], offset[1], offset[2]};
        c.placement.local_rotation = Quat{rotation[0], rotation[1], rotation[2], rotation[3]};
    }

    // Space 0 with no transform component sets the position under the parent the chain gave it. Before a parent is
    // set, the position is under the level file's parent, which a graph alone cannot name.
    static void set_position(const GraphNode& node, ChildState& c) {
        f32  position[3]{};
        bool decoded = c.parented && zero_int(node, kSpace) && none_symbol(node, kTransform) && read_reals(node, kPosition, position);
        for (const std::string& axis : kLooseAxes) decoded = decoded && !node.literals.contains(axis);
        if (!decoded) {
            c.dropped = true;
            return;
        }
        if (mutant() != Mutant::WrongPosition) c.placement.local_position = {position[0], position[1], position[2]};
    }

    // A transform node no start chain ran (after a branch, or under another entry) may move its child at run time,
    // or any child when its actor is not a literal name.
    void drop_children_moved_elsewhere() {
        for (u32 i = 0; i < g_.nodes.size(); ++i) {
            if (chain_of_[i] != kNone) continue;
            const Step step = step_of(g_.nodes[i].type);
            if (step == Step::Other || step == Step::Delay) continue;
            const u64 child = named_child(i, step);
            if (child == 0) {
                unknown_mover_ = true;
                return;
            }
            if (const auto it = children_.find(child); it != children_.end()) it->second.dropped = true;
        }
    }

    const AuthoredGraph&                  g_;
    const WiredInputs                     wired_ports_;
    bool                                  unknown_mover_ = false;
    std::unordered_map<u32, u32>          index_;
    std::vector<u32>                      exits_, next_, chain_of_;
    std::vector<u8>                       wired_, poisoned_;
    std::unordered_map<u64, ChildState>   children_;
    std::vector<u64>                      order_;
};

std::unordered_set<u64> read_equivalent_assets(const fs::path& census) {
    std::unordered_set<u64> out;
    std::ifstream           in(census);
    for (std::string line; std::getline(in, line);) {
        if (line.empty() || line.front() == '#') continue;
        const std::size_t tab = line.find('\t');
        if (tab == std::string::npos) continue;
        const std::string_view rest = std::string_view(line).substr(tab + 1);
        if (rest.substr(0, rest.find_first_of("\t\r")) != "equivalent") continue;
        u64 asset = 0;
        if (const auto [end, ec] = std::from_chars(line.data(), line.data() + tab, asset, 16); ec == std::errc{} && end == line.data() + tab)
            out.insert(asset);
    }
    return out;
}

const std::unordered_set<u64>& equivalent_assets() {
    static const std::unordered_set<u64> assets = [] {
        const std::optional<ScriptCatalogFiles> files = find_script_catalog_files();
        return files && !files->census.empty() ? read_equivalent_assets(files->census) : std::unordered_set<u64>{};
    }();
    return assets;
}

// A corpus change gives new keys, and a lift of one container is the same until the editor restarts
// (stock_lift_version), so an entry never goes stale. Refusals are kept too: lifts_ready then reports them arrived.
struct GraphCache {
    std::mutex mutex;
    std::unordered_map<fs::path::string_type, std::unordered_map<u64, std::shared_ptr<const AuthoredGraph>>> by_corpus;
    // LIT.LIFT.UNPARSED records for the Problems producer: by corpus, then asset, the reason its lift did not parse.
    std::unordered_map<fs::path::string_type, std::map<u64, std::string>> unparsed_by_corpus;
    u64 unparsed_count = 0;   // the producer's inputs generation: moves whenever a record is added
};

GraphCache& graph_cache() {
    static GraphCache cache;
    return cache;
}

}  // namespace

std::string unparsed_lift_line(u64 asset, std::string_view why) {
    const std::string name = mutant() == Mutant::HexName ? foundation::planted_text("literals-hex-name", {.value = asset}) : script_display_name(asset);
    return std::format("LIT.LIFT.UNPARSED {}: the lifted graph text does not parse: {}", name, why);
}

void note_unparsed_lift(const fs::path& corpus, u64 asset, std::string_view why) {
    GraphCache& cache = graph_cache();
    {
        const std::lock_guard lock(cache.mutex);
        if (!cache.unparsed_by_corpus[corpus.native()].try_emplace(asset, why).second) return;
        ++cache.unparsed_count;
    }
    std::fprintf(stderr, "%s\n", unparsed_lift_line(asset, why).c_str());
}

namespace {

u64 unparsed_inputs(const ProducerContext&) {
    GraphCache&           cache = graph_cache();
    const std::lock_guard lock(cache.mutex);
    return cache.unparsed_count;
}

void unparsed_findings(const ProducerInput& in, std::vector<PreflightFinding>& add) {
    // Must-fail literals-unregistered stands for the registration removed: the arm is read after static
    // registration has run, so the producer answers nothing instead.
    if (mutant() == Mutant::Unregistered || in.context.corpus.empty()) return;
    std::vector<std::pair<u64, std::string>> unparsed;
    {
        GraphCache&           cache = graph_cache();
        const std::lock_guard lock(cache.mutex);
        const auto            found = cache.unparsed_by_corpus.find(in.context.corpus.native());
        if (found == cache.unparsed_by_corpus.end()) return;
        unparsed.assign(found->second.begin(), found->second.end());
    }
    for (const auto& [asset, why] : unparsed) {
        PreflightFinding f;
        f.severity = Severity::Info;
        f.code     = "LIT.LIFT.UNPARSED";
        f.message  = unparsed_lift_line(asset, why);
        f.hint     = "Placements this game script sets are not read from it. Restarting the editor reads it again.";
        add.push_back(std::move(f));
    }
}

// FWR-28: the line reaches Problems as well as stderr. Only this TU's equivalent_stock_graph adds a record, so the
// TU, and with it this registration, is linked wherever there can be one.
const FindingProducerRegistration g_unparsed_producer{"literals.unparsed", unparsed_findings, unparsed_inputs};

}  // namespace

std::vector<LiteralActorRef> literal_actor_refs(const AuthoredGraph& g) {
    const WiredInputs            wired(g);
    std::vector<LiteralActorRef> out;
    for (const GraphNode& node : g.nodes)
        for (const auto& [port, lit] : node.literals)
            if (names_actor(lit) && !wired.covers(node.id, port)) out.push_back({node.id, port, lit.bits});
    return out;
}

std::vector<LiteralPlacement> literal_placements(const AuthoredGraph& g) { return PlacementReader(g).read(); }

std::shared_ptr<const AuthoredGraph> equivalent_stock_graph(const fs::path& corpus, u64 asset, std::stop_token stop) {
    if (corpus.empty() || !equivalent_assets().contains(asset)) return nullptr;
    GraphCache& cache = graph_cache();
    {
        const std::lock_guard lock(cache.mutex);
        if (const auto c = cache.by_corpus.find(corpus.native()); c != cache.by_corpus.end())
            if (const auto hit = c->second.find(asset); hit != c->second.end()) return hit->second;
    }
    const script::StockLift lift = lift_stock_script_now(corpus, asset, stop);
    if (stop.stop_requested() && !lift.complete()) return nullptr;
    std::shared_ptr<const AuthoredGraph> graph;
    if (lift.complete()) {
        Result<AuthoredGraph> parsed = script::parse_graph(lift.graph);
        if (parsed.ok()) {
            graph = std::make_shared<const AuthoredGraph>(std::move(parsed.value()));
        } else {
            const auto diags = parsed.diagnostics();
            note_unparsed_lift(corpus, asset, diags.empty() ? std::string_view("no reason given") : std::string_view(diags.front().message));
        }
    }
    const std::lock_guard lock(cache.mutex);
    return cache.by_corpus[corpus.native()].try_emplace(asset, std::move(graph)).first->second;
}

bool lifts_ready(const fs::path& corpus, std::span<const u64> assets) {
    if (corpus.empty()) return true;   // equivalent_stock_graph answers nullptr at once: nothing to wait for
    const std::unordered_set<u64>& equivalent = equivalent_assets();
    GraphCache&                    cache = graph_cache();
    const std::lock_guard          lock(cache.mutex);
    const auto                     lifted = cache.by_corpus.find(corpus.native());
    for (const u64 asset : assets) {
        if (!equivalent.contains(asset)) continue;
        if (lifted == cache.by_corpus.end() || !lifted->second.contains(asset)) return false;
    }
    return true;
}

}  // namespace echo::ui::literals
