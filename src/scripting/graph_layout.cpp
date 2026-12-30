#include <echo/scripting/graph_layout.hpp>

#include <echo/scripting/script_schema.hpp>

#include <algorithm>
#include <cfloat>
#include <climits>
#include <cmath>
#include <iterator>
#include <map>
#include <numeric>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace echo::script {
namespace {

constexpr float kHeader = 34.0f;        // the title row, with the node's padding
constexpr float kRowHeight = 26.0f;     // a pin row with its value widget
constexpr float kFooter = 10.0f;
constexpr float kMinWidth = 150.0f;
constexpr float kMaxWidth = 420.0f;
constexpr float kGlyph = 7.5f;
constexpr float kValueWidget = 150.0f;  // an input's value editor beside its name
constexpr float kColumnGap = 80.0f;     // a column's right edge to the value nodes feeding the next column
constexpr float kDataGap = 40.0f;       // a value node's right edge to the node it feeds
constexpr float kRowGap = 24.0f;
constexpr float kStackGap = 16.0f;
constexpr float kFramePad = 32.0f;
constexpr float kFrameTitle = 40.0f;    // a comment's title line above its group area
constexpr float kFrameGap = 64.0f;
constexpr std::size_t kCollapseAbove = 40;
constexpr int kSweepRounds = 4;
constexpr int kTransposePasses = 6;
constexpr std::size_t kTransposeMax = 64;
constexpr u32 kNone = ~u32{0};

struct Shape {
    float w = kMinWidth;
    float h = 0;
    u32   rows = 0;                                   // pin rows under the title
    u32   plays_row = 0;                              // a Play Timeline's first "plays" row
    std::vector<std::pair<u32, u32>>         exits;   // exit ordinal -> row
    std::vector<std::pair<std::string, u32>> ports;   // port wire name -> row
    bool  open = false;   // no catalogue entry: a pin first seen on a wire takes the next row
    bool  pure = false;   // no exec pin: the data pass places it beside what it feeds
};

struct Wire {
    u32  from{}, to{};
    u32  out_row{}, in_row{};
    bool exec{};
};

float pin_y(const Shape& s, u32 row) {
    const float y = row == 0 ? kHeader * 0.5f : kHeader + (static_cast<float>(row) - 0.5f) * kRowHeight;
    return std::min(y, std::max(kHeader * 0.5f, s.h - kRowHeight * 0.5f));
}

void widen(Shape& s, std::size_t glyphs, float extra) {
    s.w = std::max(s.w, kGlyph * static_cast<float>(glyphs) + extra);
}

u32 exit_row(Shape& s, u32 ordinal) {
    for (const auto& [o, row] : s.exits) {
        if (o == ordinal) return row;
    }
    if (!s.open) return 0;
    s.exits.emplace_back(ordinal, ++s.rows);
    return s.rows;
}

u32 port_row(Shape& s, std::string_view name) {
    for (const auto& [port, row] : s.ports) {
        if (port == name) return row;
    }
    if (!s.open || name.empty()) return 0;
    s.ports.emplace_back(std::string(name), ++s.rows);
    widen(s, name.size(), kValueWidget);
    return s.rows;
}

bool value_only(const NodeTypeInfo& e) {
    return !e.is_flow && (e.is_expression || e.role == NodeRole::Operator || e.role == NodeRole::GetVariable);
}

Shape typed_shape(const AuthoredGraph& g, const NodeCatalog& cat, const NodeTypeInfo& e, const GraphNode& n, u32 plays) {
    Shape s;
    const bool binds_variable = e.role == NodeRole::GetVariable || e.role == NodeRole::SetVariable;
    widen(s, binds_variable ? 4 + (n.variable.empty() ? 23 : n.variable.size()) : e.friendly.size(), 60.0f);
    if (!n.clip) {
        for (const CatalogExit& x : node_exits(n, e)) s.exits.emplace_back(x.ordinal, ++s.rows);
    }
    s.plays_row = s.rows + 1;
    s.rows += plays;
    if (e.role == NodeRole::Switch) s.rows += static_cast<u32>(s.exits.size());
    if (e.role == NodeRole::OnEvent) s.rows += static_cast<u32>(event_count(n) - 1);
    if (e.role == NodeRole::SetVariable || (e.role == NodeRole::Bind && !e.exits.empty())) ++s.rows;
    if (n.clip) s.rows += 2 + static_cast<u32>(n.clip->curves.size());
    const auto add = [&](const std::vector<CatalogPort>& ports) {
        for (const CatalogPort& p : ports) {
            s.ports.emplace_back(p.name, ++s.rows);
            widen(s, p.name.size(), p.output ? 40.0f : kValueWidget);
        }
    };
    if (binds_variable || e.role == NodeRole::CallExternal) {
        add(node_ports(g, cat, n.id));
    } else {
        add(e.ports);
    }
    return s;
}

Shape raw_shape(const RawNodeRecord& r) {
    Shape s;
    widen(s, r.node.type_class.empty() ? 30 : r.node.type_class.size(), 40.0f);
    for (const ExecutionEdge& x : r.exits) s.exits.emplace_back(x.pin.ordinal, ++s.rows);
    for (const auto& lit : r.literals) {
        s.ports.emplace_back(lit.dst.port, ++s.rows);
        widen(s, lit.dst.port.size(), kValueWidget);
    }
    for (const auto& root : r.expr_roots) {
        s.ports.emplace_back(root.dst.port, ++s.rows);
        widen(s, root.dst.port.size(), 260.0f);
    }
    return s;
}

Shape free_shape(const GraphNode& n) {
    Shape s;
    s.open = true;
    widen(s, n.type.size(), 60.0f);
    for (const CatalogExit& x : n.exits) s.exits.emplace_back(x.ordinal, ++s.rows);
    for (const auto& [port, lit] : n.literals) port_row(s, port);
    return s;
}

// The layout's view of a graph: each node's shape and every wire between two nodes, exec and data, typed and raw.
struct LayoutGraph {
    const AuthoredGraph&         g;
    std::vector<Shape>           shapes;
    std::vector<Wire>            wires;
    std::unordered_map<u32, u32> by_id;
    std::unordered_map<u64, u32> by_raw;

    u32 index(u32 id) const {
        const auto it = by_id.find(id);
        return it == by_id.end() ? kNone : it->second;
    }
    u32 resolve(u64 lifted) const {
        if (const auto it = by_raw.find(lifted); it != by_raw.end()) return it->second;
        return index(static_cast<u32>(lifted));
    }
};

LayoutGraph build(const AuthoredGraph& g, const NodeCatalog* cat, const std::unordered_map<u32, NodeExtent>* measured) {
    LayoutGraph v{g, {}, {}, {}, {}};
    const std::size_t count = g.nodes.size();
    v.by_id.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        v.by_id.emplace(g.nodes[i].id, i);
        if (g.nodes[i].raw) v.by_raw.emplace(g.nodes[i].raw->node.id.raw, i);
    }
    std::vector<u32> plays(count);
    for (const PlayLink& p : g.plays) {
        if (const u32 a = v.index(p.from); a != kNone) ++plays[a];
    }
    std::vector<const NodeTypeInfo*> entry(count);
    v.shapes.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        const GraphNode& n = g.nodes[i];
        entry[i] = cat != nullptr && !n.raw ? cat->find(n.type) : nullptr;
        v.shapes.push_back(n.raw ? raw_shape(*n.raw) : entry[i] ? typed_shape(g, *cat, *entry[i], n, plays[i]) : free_shape(n));
    }

    std::vector<Wire>& wires = v.wires;
    wires.reserve(g.links.size() + g.plays.size() + g.data.size() + g.raw_edges.size());
    const auto exec = [&](u32 a, u32 b, u32 ordinal) {
        if (a != kNone && b != kNone && a != b) wires.push_back({a, b, exit_row(v.shapes[a], ordinal), 0, true});
    };
    const auto data = [&](u32 a, std::string_view out, u32 b, std::string_view in) {
        if (a != kNone && b != kNone && a != b) wires.push_back({a, b, port_row(v.shapes[a], out), port_row(v.shapes[b], in), false});
    };
    for (const ExecLink& l : g.links) exec(v.index(l.from), v.index(l.to), l.exit);
    std::vector<u32> slot(count);
    for (const PlayLink& p : g.plays) {
        const u32 a = v.index(p.from), b = v.index(p.to);
        if (a != kNone && b != kNone && a != b) wires.push_back({a, b, v.shapes[a].plays_row + slot[a]++, 0, true});
    }
    for (u32 i = 0; i < count; ++i) {
        if (!g.nodes[i].raw) continue;
        for (const ExecutionEdge& x : g.nodes[i].raw->exits) exec(i, v.resolve(x.to.raw), x.pin.ordinal);
    }
    for (const RawEdge& e : g.raw_edges) exec(v.resolve(e.t.from.raw), v.resolve(e.t.to.raw), e.t.pin.ordinal);
    for (const DataLink& l : g.data) data(v.index(l.from), l.out_port, v.index(l.to), l.in_port);
    for (u32 i = 0; i < count; ++i) {
        if (!g.nodes[i].raw) continue;
        for (const DataEdge& d : g.nodes[i].raw->data_in) data(v.resolve(d.src.node.raw), d.src.port, i, d.dst.port);
    }

    std::vector<u8> has_exec(count), feeds(count);
    for (const Wire& w : wires) {
        if (w.exec) {
            has_exec[w.from] = has_exec[w.to] = 1;
        } else {
            feeds[w.from] = 1;
        }
    }
    for (u32 i = 0; i < count; ++i) {
        Shape& s = v.shapes[i];
        s.pure = !has_exec[i] && (entry[i] ? value_only(*entry[i]) : feeds[i] != 0);
        s.h = kHeader + static_cast<float>(s.rows) * kRowHeight + kFooter;
        s.w = std::clamp(s.w, kMinWidth, kMaxWidth);
        if (measured == nullptr) continue;
        if (const auto it = measured->find(g.nodes[i].id); it != measured->end() && it->second.w > 0 && it->second.h > 0) {
            s.w = it->second.w;
            s.h = it->second.h;
        }
    }
    return v;
}

u64 inversions(std::vector<double>& v, std::vector<double>& tmp) {
    tmp.resize(v.size());
    u64 count = 0;
    for (std::size_t width = 1; width < v.size(); width *= 2) {
        for (std::size_t lo = 0; lo + width < v.size(); lo += 2 * width) {
            const std::size_t mid = lo + width, hi = std::min(lo + 2 * width, v.size());
            std::size_t i = lo, j = mid, o = lo;
            while (i < mid && j < hi) {
                if (v[j] < v[i]) {
                    count += mid - i;
                    tmp[o++] = v[j++];
                } else {
                    tmp[o++] = v[i++];
                }
            }
            while (i < mid) tmp[o++] = v[i++];
            while (j < hi) tmp[o++] = v[j++];
            std::copy(tmp.begin() + static_cast<std::ptrdiff_t>(lo), tmp.begin() + static_cast<std::ptrdiff_t>(hi),
                      v.begin() + static_cast<std::ptrdiff_t>(lo));
        }
    }
    return count;
}

struct Box {
    float x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX;
    void add(float x, float y, float w, float h) {
        x0 = std::min(x0, x);
        y0 = std::min(y0, y);
        x1 = std::max(x1, x + w);
        y1 = std::max(y1, y + h);
    }
};

struct Lane {
    std::string      title;
    std::vector<u32> skeleton;   // the nodes the lane layers, in the order it reached them
    std::size_t      members = 0;
    float            dx = 0, dy = 0;
};

struct Arrange {
    const LayoutGraph&   v;
    const LayoutOptions& opt;
    std::size_t          count;
    std::vector<u8>      scope;
    std::vector<u32>     out_begin, out_list, in_begin, in_list;   // wire indices by node, in pin order
    std::vector<u32>     lane_of;
    std::vector<u32>     anchor_out, anchor_in;                    // a value node's wire into the node it sits beside
    std::vector<std::vector<u32>> kids;                            // the value nodes beside a node, in its pin order
    std::vector<float>   x, y;
    std::vector<u32>     local;
    std::size_t          dummy_budget;

    Arrange(const LayoutGraph& graph, const LayoutOptions& o) : v(graph), opt(o), count(graph.shapes.size()) {
        scope.assign(count, o.only.empty() ? 1 : 0);
        for (const u32 id : o.only) {
            if (const u32 i = v.index(id); i != kNone) scope[i] = 1;
        }
        const auto csr = [&](std::vector<u32>& begin, std::vector<u32>& list, bool outgoing) {
            begin.assign(count + 1, 0);
            for (const Wire& w : v.wires) ++begin[(outgoing ? w.from : w.to) + 1];
            std::partial_sum(begin.begin(), begin.end(), begin.begin());
            list.resize(v.wires.size());
            std::vector<u32> at(begin.begin(), begin.end() - 1);
            for (u32 k = 0; k < v.wires.size(); ++k) list[at[outgoing ? v.wires[k].from : v.wires[k].to]++] = k;
            for (std::size_t i = 0; i < count; ++i) {
                std::sort(list.begin() + begin[i], list.begin() + begin[i + 1], [&](u32 a, u32 b) {
                    const Wire& p = v.wires[a];
                    const Wire& q = v.wires[b];
                    const u32 pr = outgoing ? p.out_row : p.in_row, qr = outgoing ? q.out_row : q.in_row;
                    if (pr != qr) return pr < qr;
                    const u32 po = v.g.nodes[outgoing ? p.to : p.from].id, qo = v.g.nodes[outgoing ? q.to : q.from].id;
                    return po != qo ? po < qo : a < b;
                });
            }
        };
        csr(out_begin, out_list, true);
        csr(in_begin, in_list, false);
        lane_of.assign(count, kNone);
        anchor_out.assign(count, 0);
        anchor_in.assign(count, 0);
        kids.assign(count, {});
        x.assign(count, 0.0f);
        y.assign(count, 0.0f);
        local.assign(count, kNone);
        dummy_budget = 4 * count;
    }

    bool exec_node(u32 i) const { return scope[i] && !v.shapes[i].pure; }

    // Breadth first along exec wires from `root`, taking every exec node no lane holds yet.
    void grow(std::vector<Lane>& lanes, u32 lane, u32 root) {
        if (lane_of[root] != kNone) return;
        lane_of[root] = lane;
        std::vector<u32>& skeleton = lanes[lane].skeleton;
        std::size_t head = skeleton.size();
        skeleton.push_back(root);
        for (; head < skeleton.size(); ++head) {
            const u32 u = skeleton[head];
            for (u32 p = out_begin[u]; p < out_begin[u + 1]; ++p) {
                const Wire& w = v.wires[out_list[p]];
                if (!w.exec || !exec_node(w.to) || lane_of[w.to] != kNone) continue;
                lane_of[w.to] = lane;
                skeleton.push_back(w.to);
            }
        }
    }

    // The value nodes feeding `consumer` that no node has taken yet sit beside it, and theirs beside them.
    void take_values(u32 lane, u32 consumer) {
        std::vector<u32> todo{consumer};
        while (!todo.empty()) {
            const u32 u = todo.back();
            todo.pop_back();
            for (u32 p = in_begin[u]; p < in_begin[u + 1]; ++p) {
                const Wire& w = v.wires[in_list[p]];
                const u32 a = w.from;
                if (w.exec || !scope[a] || !v.shapes[a].pure || lane_of[a] != kNone) continue;
                lane_of[a] = lane;
                anchor_out[a] = w.out_row;
                anchor_in[a] = w.in_row;
                kids[u].push_back(a);
                todo.push_back(a);
            }
        }
    }

    // Places the value nodes beside `root` relative to its top-left: one column per depth, right-aligned
    // kDataGap left of the column it feeds, each stacked under the last at or below its wire's pin.
    void place_values(u32 root, float& width, float& height, std::vector<std::pair<u32, u32>>& placed, u32 root_slot) {
        width = height = 0;
        if (kids[root].empty()) return;
        std::vector<float> column_w;
        std::vector<u32> level = kids[root], next;
        while (!level.empty()) {
            float w = 0;
            next.clear();
            for (const u32 p : level) {
                w = std::max(w, v.shapes[p].w);
                next.insert(next.end(), kids[p].begin(), kids[p].end());
            }
            column_w.push_back(w);
            level.swap(next);
        }
        std::vector<float> right(column_w.size()), cursor(column_w.size(), 0.0f);
        float edge = -kDataGap;
        for (std::size_t d = 0; d < column_w.size(); ++d) {
            right[d] = edge;
            edge -= column_w[d] + kDataGap;
        }
        width = -(edge + kDataGap);
        x[root] = y[root] = 0.0f;
        level.assign(1, root);
        for (std::size_t d = 0; !level.empty(); ++d) {
            next.clear();
            for (const u32 parent : level) {
                for (const u32 p : kids[parent]) {
                    const float want = y[parent] + pin_y(v.shapes[parent], anchor_in[p]) - pin_y(v.shapes[p], anchor_out[p]);
                    y[p] = std::max(want, cursor[d]);
                    x[p] = right[d] - v.shapes[p].w;
                    cursor[d] = y[p] + v.shapes[p].h + kStackGap;
                    height = std::max(height, y[p] + v.shapes[p].h);
                    placed.emplace_back(root_slot, p);
                    next.push_back(p);
                }
            }
            level.swap(next);
        }
    }

    Box lay_out(const std::vector<u32>& sk);
};

struct Seg {
    u32   a{}, b{};
    float out_frac{}, in_frac{};
};

Box Arrange::lay_out(const std::vector<u32>& sk) {
    const u32 k = static_cast<u32>(sk.size());
    for (u32 i = 0; i < k; ++i) local[sk[i]] = i;
    struct Edge {
        u32  to{}, out_row{}, in_row{};
        bool back{};
    };
    std::vector<std::vector<Edge>> out(k);
    for (u32 i = 0; i < k; ++i) {
        const u32 u = sk[i];
        for (u32 p = out_begin[u]; p < out_begin[u + 1]; ++p) {
            const Wire& w = v.wires[out_list[p]];
            const u32 j = local[w.to];
            if (j == kNone || (!w.exec && !v.shapes[u].pure && !v.shapes[w.to].pure)) continue;
            out[i].push_back({j, w.out_row, w.in_row, false});
        }
    }
    for (const u32 u : sk) local[u] = kNone;

    // A depth-first walk from the lane's first node: an edge back into the walk's own path closes a loop and is cut.
    std::vector<u8> state(k, 0);
    std::vector<u32> post;
    post.reserve(k);
    std::vector<std::pair<u32, u32>> stack;
    for (u32 r = 0; r < k; ++r) {
        if (state[r] != 0) continue;
        state[r] = 1;
        stack.push_back({r, 0});
        while (!stack.empty()) {
            const u32 u = stack.back().first;
            const u32 at = stack.back().second;
            if (at < out[u].size()) {
                ++stack.back().second;
                Edge& e = out[u][at];
                if (state[e.to] == 1) {
                    e.back = true;
                } else if (state[e.to] == 0) {
                    state[e.to] = 1;
                    stack.push_back({e.to, 0});
                }
            } else {
                state[u] = 2;
                post.push_back(u);
                stack.pop_back();
            }
        }
    }
    // Longest path, then a source moves right to just before its nearest successor. Post order lists a node after all
    // of its successors, so walking it backwards is topological.
    std::vector<int> layer(k, 0);
    std::vector<u32> fed(k, 0);
    for (auto it = post.rbegin(); it != post.rend(); ++it) {
        for (const Edge& e : out[*it]) {
            if (e.back) continue;
            layer[e.to] = std::max(layer[e.to], layer[*it] + 1);
            ++fed[e.to];
        }
    }
    for (const u32 u : post) {
        if (fed[u] != 0) continue;
        int pull = INT_MAX;
        for (const Edge& e : out[u]) {
            if (!e.back) pull = std::min(pull, layer[e.to] - 1);
        }
        if (pull != INT_MAX) layer[u] = std::max(layer[u], pull);
    }
    const int layers_n = k == 0 ? 0 : 1 + *std::max_element(layer.begin(), layer.end());

    // The proper layered graph: an edge over several layers runs through one dummy per layer it crosses.
    std::vector<int> vlayer(layer.begin(), layer.end());
    std::vector<std::vector<u32>> vout(k), vin(k);
    std::vector<Seg> segs;
    const auto frac = [&](u32 vn, u32 row) {
        return vn < k ? (static_cast<float>(row) + 1.0f) / (static_cast<float>(v.shapes[sk[vn]].rows) + 2.0f) : 0.5f;
    };
    const auto add_seg = [&](u32 a, u32 b, float fa, float fb) {
        vout[a].push_back(static_cast<u32>(segs.size()));
        vin[b].push_back(static_cast<u32>(segs.size()));
        segs.push_back({a, b, fa, fb});
    };
    for (u32 u = 0; u < k; ++u) {
        for (const Edge& e : out[u]) {
            if (e.back) continue;
            const int span = layer[e.to] - layer[u];
            const float fa = frac(u, e.out_row), fb = frac(e.to, e.in_row);
            if (span == 1) {
                add_seg(u, e.to, fa, fb);
            } else if (span > 1 && dummy_budget >= static_cast<std::size_t>(span - 1)) {
                dummy_budget -= static_cast<std::size_t>(span - 1);
                u32 prev = u;
                float f = fa;
                for (int l = layer[u] + 1; l < layer[e.to]; ++l) {
                    const u32 d = static_cast<u32>(vlayer.size());
                    vlayer.push_back(l);
                    vout.emplace_back();
                    vin.emplace_back();
                    add_seg(prev, d, f, 0.5f);
                    prev = d;
                    f = 0.5f;
                }
                add_seg(prev, e.to, 0.5f, fb);
            }
        }
    }
    const u32 nv = static_cast<u32>(vlayer.size());

    // First order: depth first from the lane's first node, each node's exits in pin order, so exit 0 runs on top.
    std::vector<std::vector<u32>> layers(static_cast<std::size_t>(layers_n));
    {
        std::vector<u8> seen(nv, 0);
        std::vector<u32> todo;
        for (u32 r = 0; r < k; ++r) {
            todo.push_back(r);
            while (!todo.empty()) {
                const u32 u = todo.back();
                todo.pop_back();
                if (seen[u]) continue;
                seen[u] = 1;
                layers[static_cast<std::size_t>(vlayer[u])].push_back(u);
                for (auto it = vout[u].rbegin(); it != vout[u].rend(); ++it) {
                    if (!seen[segs[*it].b]) todo.push_back(segs[*it].b);
                }
            }
        }
    }
    if (!opt.reduce_crossings) {   // no ordering at all: each layer by node id, a dummy by its wire's source
        std::vector<u32> source(nv);
        for (u32 u = 0; u < k; ++u) source[u] = u;
        for (const Seg& s : segs) {
            if (s.b >= k) source[s.b] = source[s.a];
        }
        for (std::vector<u32>& row : layers) {
            std::sort(row.begin(), row.end(), [&](u32 p, u32 q) {
                const u32 a = v.g.nodes[sk[source[p]]].id, b = v.g.nodes[sk[source[q]]].id;
                return a != b ? a < b : p < q;
            });
        }
    }
    std::vector<u32> pos(nv);
    const auto index = [&](std::size_t l) {
        for (u32 i = 0; i < layers[l].size(); ++i) pos[layers[l][i]] = i;
    };
    for (std::size_t l = 0; l < layers.size(); ++l) index(l);

    std::vector<std::pair<double, double>> pairs;
    std::vector<double> lows, tmp;
    const auto crossings = [&] {
        u64 total = 0;
        for (std::size_t l = 0; l + 1 < layers.size(); ++l) {
            pairs.clear();
            for (const u32 a : layers[l]) {
                for (const u32 s : vout[a]) pairs.push_back({pos[a] + segs[s].out_frac, pos[segs[s].b] + segs[s].in_frac});
            }
            std::sort(pairs.begin(), pairs.end());
            lows.clear();
            for (const auto& p : pairs) lows.push_back(p.second);
            total += inversions(lows, tmp);
        }
        return total;
    };
    std::vector<double> key(nv);
    const auto sort_layer = [&](std::size_t l, bool down) {
        std::vector<u32>& row = layers[l];
        for (const u32 vn : row) {
            double sum = 0;
            u32 n = 0;
            for (const u32 s : down ? vin[vn] : vout[vn]) {
                sum += down ? pos[segs[s].a] + segs[s].out_frac : pos[segs[s].b] + segs[s].in_frac;
                ++n;
            }
            key[vn] = n != 0 ? sum / n : static_cast<double>(pos[vn]);
        }
        std::stable_sort(row.begin(), row.end(), [&](u32 a, u32 b) { return key[a] != key[b] ? key[a] < key[b] : pos[a] < pos[b]; });
        index(l);
    };
    // A pair's crossings with u above w, over both their incoming and their outgoing segments.
    const auto pair_crossings = [&](u32 u, u32 w) {
        u64 c = 0;
        for (const u32 s : vin[u]) {
            for (const u32 t : vin[w]) {
                if (pos[segs[s].a] + segs[s].out_frac > pos[segs[t].a] + segs[t].out_frac) ++c;
            }
        }
        for (const u32 s : vout[u]) {
            for (const u32 t : vout[w]) {
                if (pos[segs[s].b] + segs[s].in_frac > pos[segs[t].b] + segs[t].in_frac) ++c;
            }
        }
        return c;
    };
    if (opt.reduce_crossings && layers.size() > 1) {
        u64 best = crossings();
        std::vector<std::vector<u32>> kept = layers;
        for (int round = 0; round < kSweepRounds && best > 0; ++round) {
            for (std::size_t l = 1; l < layers.size(); ++l) sort_layer(l, true);
            if (const u64 now = crossings(); now < best) {
                best = now;
                kept = layers;
            }
            for (std::size_t l = layers.size() - 1; l-- > 0;) sort_layer(l, false);
            if (const u64 now = crossings(); now < best) {
                best = now;
                kept = layers;
            }
        }
        layers = std::move(kept);
        for (std::size_t l = 0; l < layers.size(); ++l) index(l);
        for (int pass = 0; pass < kTransposePasses; ++pass) {
            bool improved = false;
            for (std::vector<u32>& row : layers) {
                if (row.size() < 2 || row.size() > kTransposeMax) continue;
                for (u32 i = 0; i + 1 < row.size(); ++i) {
                    const u32 u = row[i], w = row[i + 1];
                    if (pair_crossings(w, u) >= pair_crossings(u, w)) continue;
                    std::swap(row[i], row[i + 1]);
                    pos[w] = i;
                    pos[u] = i + 1;
                    improved = true;
                }
            }
            if (!improved) break;
        }
    }

    // Coordinates. Each node's value nodes go first, so a column's gap can make room for them; then rows top to
    // bottom per layer, each node level with the pin that runs it unless the node above pushes it down.
    std::vector<float> block_w(k), block_h(k);
    std::vector<std::pair<u32, u32>> placed;
    for (u32 i = 0; i < k; ++i) place_values(sk[i], block_w[i], block_h[i], placed, i);
    struct Feed {
        u32 from{}, out_row{}, in_row{};
    };
    std::vector<std::vector<Feed>> into(k);
    for (u32 u = 0; u < k; ++u) {
        for (const Edge& e : out[u]) {
            if (!e.back) into[e.to].push_back({u, e.out_row, e.in_row});
        }
    }
    std::vector<float> top(k, 0.0f), column_w(layers.size(), 0.0f), column_block(layers.size(), 0.0f);
    for (std::size_t l = 0; l < layers.size(); ++l) {
        float bottom = -kRowGap;
        for (const u32 vn : layers[l]) {
            if (vn >= k) continue;
            const Shape& s = v.shapes[sk[vn]];
            float want = 0;
            bool level = false;
            for (const Feed& f : into[vn]) {
                const float at = top[f.from] + pin_y(v.shapes[sk[f.from]], f.out_row) - pin_y(s, f.in_row);
                if (!level || at < want) want = at;
                level = true;
            }
            top[vn] = std::max(want, bottom + kRowGap);
            bottom = top[vn] + std::max(s.h, block_h[vn]);
            column_w[l] = std::max(column_w[l], s.w);
            column_block[l] = std::max(column_block[l], block_w[vn]);
        }
    }
    std::vector<float> column_x(layers.size(), 0.0f);
    float at = 0;
    for (std::size_t l = 0; l < layers.size(); ++l) {
        at += column_block[l];
        column_x[l] = at;
        at += column_w[l] + kColumnGap;
    }
    Box box;
    for (u32 i = 0; i < k; ++i) {
        const u32 n = sk[i];
        x[n] = column_x[static_cast<std::size_t>(layer[i])];
        y[n] = top[i];
        box.add(x[n], y[n], v.shapes[n].w, v.shapes[n].h);
    }
    for (const auto& [slot, p] : placed) {
        x[p] += x[sk[slot]];
        y[p] += y[sk[slot]];
        box.add(x[p], y[p], v.shapes[p].w, v.shapes[p].h);
    }
    return box;
}

int entry_rank(const GraphNode& n) {
    if (n.raw) return -1;
    if (n.type == kOnStartType) return 0;
    if (n.type == kOnInitializeType) return 1;
    if (n.type == kOnEventType) return 2;
    if (n.type == kFunctionEntryType) return 3;
    return -1;
}

std::string lane_title(const AuthoredGraph& g, const GraphNode& n) {
    if (n.raw) {
        const std::string& kind = n.raw->node.type_class;
        if (kind == "FLOW_AUTORUN") return "On Start";
        return "On " + (kind.empty() ? hex64(n.raw->node.id.raw) : kind);
    }
    if (n.type == kOnStartType) return "On Start";
    if (n.type == kOnInitializeType) return "On Initialize";
    if (n.type == kFunctionEntryType) {
        const auto f = std::find_if(g.functions.begin(), g.functions.end(), [&](const GraphFunction& fn) { return fn.entry == n.id; });
        return f == g.functions.end() ? std::string("Function") : "Function " + f->name;
    }
    if (n.type == kOnEventType) {
        const auto lit = n.literals.find("event");
        std::string title = "On " + (lit != n.literals.end() && lit->second.bits != 0 ? display_name(lit->second.bits) : std::string("(no event)"));
        if (const std::size_t events = event_count(n); events > 1) title += " (+" + std::to_string(events - 1) + " more)";
        return title;
    }
    return "From " + n.type;
}

}  // namespace

std::vector<NodeExtent> node_extents(const AuthoredGraph& g, const NodeCatalog* cat) {
    const LayoutGraph v = build(g, cat, nullptr);
    std::vector<NodeExtent> out;
    out.reserve(v.shapes.size());
    for (const Shape& s : v.shapes) out.push_back({s.w, s.h});
    return out;
}

NodeExtent node_extent(const AuthoredGraph& g, const NodeCatalog* cat, const GraphNode& n) {
    const LayoutGraph v = build(g, cat, nullptr);
    const u32 i = v.index(n.id);
    return i == kNone ? NodeExtent{} : NodeExtent{v.shapes[i].w, v.shapes[i].h};
}

AuthoredGraph auto_layout(const AuthoredGraph& g, const LayoutOptions& opt) {
    const LayoutGraph v = build(g, opt.catalog, opt.measured);
    Arrange a(v, opt);
    const std::size_t count = a.count;
    std::vector<u32> by_id(count);
    std::iota(by_id.begin(), by_id.end(), 0u);
    std::sort(by_id.begin(), by_id.end(), [&](u32 p, u32 q) { return g.nodes[p].id < g.nodes[q].id; });
    const bool whole = opt.only.empty();

    std::vector<Lane> lanes;
    if (whole) {
        std::vector<u32> heads;
        std::vector<u8> is_head(count);
        const auto head = [&](u32 i) {
            if (i == kNone || !a.exec_node(i) || is_head[i]) return;
            is_head[i] = 1;
            heads.push_back(i);
        };
        if (g.entry_order) {
            for (const u64 lifted : *g.entry_order) head(v.resolve(lifted));
        }
        std::vector<u32> typed;
        for (const u32 i : by_id) {
            if (entry_rank(g.nodes[i]) >= 0) typed.push_back(i);
        }
        std::stable_sort(typed.begin(), typed.end(), [&](u32 p, u32 q) { return entry_rank(g.nodes[p]) < entry_rank(g.nodes[q]); });
        for (const u32 i : typed) head(i);
        for (const u32 h : heads) {
            if (a.lane_of[h] != kNone) continue;
            lanes.push_back({lane_title(g, g.nodes[h]), {}});
            a.grow(lanes, static_cast<u32>(lanes.size() - 1), h);
        }
        for (u32 l = 0; l < lanes.size(); ++l) {
            for (std::size_t i = 0; i < lanes[l].skeleton.size(); ++i) a.take_values(l, lanes[l].skeleton[i]);
        }
    }
    // Whatever no entry reaches (or the selection): exec nodes from their sources, then the value nodes nothing
    // placed, each one that feeds none of the others heading its own inputs.
    const u32 rest = static_cast<u32>(lanes.size());
    lanes.push_back({whole ? "Not reached from any entry" : "", {}});
    std::vector<u8> fed(count);
    for (const Wire& w : v.wires) {
        if (w.exec && a.exec_node(w.from)) fed[w.to] = 1;
    }
    for (const u32 i : by_id) {
        if (a.exec_node(i) && !fed[i]) a.grow(lanes, rest, i);
    }
    for (const u32 i : by_id) {
        if (a.exec_node(i)) a.grow(lanes, rest, i);
    }
    for (std::size_t i = 0; i < lanes[rest].skeleton.size(); ++i) a.take_values(rest, lanes[rest].skeleton[i]);
    const auto loose = [&](u32 i) { return a.scope[i] && a.lane_of[i] == kNone; };
    for (const u32 i : by_id) {
        if (!loose(i)) continue;
        bool feeds_loose = false;
        for (u32 p = a.out_begin[i]; p < a.out_begin[i + 1] && !feeds_loose; ++p) feeds_loose = loose(v.wires[a.out_list[p]].to);
        if (feeds_loose) continue;
        a.lane_of[i] = rest;
        lanes[rest].skeleton.push_back(i);
        a.take_values(rest, i);
    }
    for (const u32 i : by_id) {
        if (!loose(i)) continue;
        a.lane_of[i] = rest;
        lanes[rest].skeleton.push_back(i);
        a.take_values(rest, i);
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (a.lane_of[i] != kNone) ++lanes[a.lane_of[i]].members;
    }

    AuthoredGraph out = g;
    if (!whole) {
        float x0 = FLT_MAX, y0 = FLT_MAX;
        for (std::size_t i = 0; i < count; ++i) {
            if (!a.scope[i]) continue;
            x0 = std::min(x0, g.nodes[i].x);
            y0 = std::min(y0, g.nodes[i].y);
        }
        if (lanes[rest].skeleton.empty()) return out;
        const Box box = a.lay_out(lanes[rest].skeleton);
        for (std::size_t i = 0; i < count; ++i) {
            if (a.lane_of[i] != rest) continue;
            out.nodes[i].x = a.x[i] - box.x0 + x0;
            out.nodes[i].y = a.y[i] - box.y0 + y0;
        }
        return out;
    }

    std::map<std::string, bool> was_collapsed;
    std::vector<GraphComment> comments;
    std::set<u32> used;
    for (const GraphNode& n : g.nodes) used.insert(n.id);
    for (const GraphComment& c : g.comments) {
        if (c.lane) {
            was_collapsed.emplace(c.text, c.collapsed);
        } else {
            comments.push_back(c);
            used.insert(c.id);
        }
    }
    u32 fresh = used.empty() ? 1 : *used.rbegin() + 1;
    const auto fresh_id = [&] {
        while (fresh == 0 || used.count(fresh)) ++fresh;
        used.insert(fresh);
        return fresh;
    };
    float cursor = 0;
    for (Lane& lane : lanes) {
        if (lane.skeleton.empty()) continue;
        const Box box = a.lay_out(lane.skeleton);
        const float w = box.x1 - box.x0, h = box.y1 - box.y0;
        lane.dx = kFramePad - box.x0;
        lane.dy = cursor + kFrameTitle + kFramePad - box.y0;
        GraphComment frame{fresh_id(), lane.title, 0.0f, cursor, w + 2 * kFramePad, h + 2 * kFramePad};
        frame.lane = true;
        const auto before = was_collapsed.find(lane.title);
        frame.collapsed = before != was_collapsed.end() ? before->second : opt.collapse_large_lanes && lane.members > kCollapseAbove;
        comments.push_back(std::move(frame));
        cursor += h + kFrameTitle + 2 * kFramePad + kFrameGap;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const Lane& lane = lanes[a.lane_of[i]];
        out.nodes[i].x = a.x[i] + lane.dx;
        out.nodes[i].y = a.y[i] + lane.dy;
    }
    out.comments = std::move(comments);
    return out;
}

bool needs_layout(const AuthoredGraph& g) {
    std::set<std::pair<float, float>> spots;
    for (const GraphNode& n : g.nodes) {
        if (!spots.emplace(n.x, n.y).second) return true;
    }
    return false;
}

std::size_t wire_crossings(const AuthoredGraph& g, const NodeCatalog* cat) {
    const LayoutGraph v = build(g, cat, nullptr);
    struct Segment {
        double x0, y0, x1, y1;
    };
    std::vector<Segment> segs;
    segs.reserve(v.wires.size());
    for (const Wire& w : v.wires) {
        const GraphNode& a = g.nodes[w.from];
        const GraphNode& b = g.nodes[w.to];
        Segment s{a.x + v.shapes[w.from].w, a.y + pin_y(v.shapes[w.from], w.out_row), b.x, b.y + pin_y(v.shapes[w.to], w.in_row)};
        if (s.x1 < s.x0) s = {s.x1, s.y1, s.x0, s.y0};
        segs.push_back(s);
    }
    std::sort(segs.begin(), segs.end(), [](const Segment& p, const Segment& q) { return p.x0 < q.x0; });
    const auto side = [](double ax, double ay, double bx, double by, double cx, double cy) {
        const double t = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
        return t > 1e-6 ? 1 : t < -1e-6 ? -1 : 0;
    };
    std::size_t crossings = 0;
    for (std::size_t i = 0; i < segs.size(); ++i) {
        const Segment& p = segs[i];
        for (std::size_t j = i + 1; j < segs.size() && segs[j].x0 <= p.x1; ++j) {
            const Segment& q = segs[j];
            if (side(p.x0, p.y0, p.x1, p.y1, q.x0, q.y0) * side(p.x0, p.y0, p.x1, p.y1, q.x1, q.y1) < 0 &&
                side(q.x0, q.y0, q.x1, q.y1, p.x0, p.y0) * side(q.x0, q.y0, q.x1, q.y1, p.x1, p.y1) < 0) {
                ++crossings;
            }
        }
    }
    return crossings;
}

std::size_t node_overlaps(const AuthoredGraph& g, const NodeCatalog* cat) {
    const std::vector<NodeExtent> size = node_extents(g, cat);
    std::vector<u32> order(g.nodes.size());
    std::iota(order.begin(), order.end(), 0u);
    std::sort(order.begin(), order.end(), [&](u32 p, u32 q) { return g.nodes[p].x < g.nodes[q].x; });
    std::size_t overlaps = 0;
    constexpr float kTouch = 0.5f;
    for (std::size_t i = 0; i < order.size(); ++i) {
        const GraphNode& p = g.nodes[order[i]];
        for (std::size_t j = i + 1; j < order.size(); ++j) {
            const GraphNode& q = g.nodes[order[j]];
            if (q.x >= p.x + size[order[i]].w - kTouch) break;
            if (q.y < p.y + size[order[i]].h - kTouch && p.y < q.y + size[order[j]].h - kTouch) ++overlaps;
        }
    }
    return overlaps;
}

namespace {

constexpr float kRouteMargin = 14.0f;   // how far a routed wire keeps from a box

// A maximal run of boxes whose margin-widened x ranges overlap. The gap between two columns holds no box at any
// height, so a vertical jog there is always clear; a horizontal run across a column is clear at a free height.
struct RouteColumn {
    float                               lo{}, hi{};
    std::vector<std::pair<float, float>> blocked;   // the members' widened y ranges, merged and sorted
};

bool strictly_inside(const std::vector<std::pair<float, float>>& blocked, float y) {
    const auto it = std::upper_bound(blocked.begin(), blocked.end(), y, [](float v, const auto& b) { return v < b.first; });
    return it != blocked.begin() && std::prev(it)->first < y && y < std::prev(it)->second;
}

// The free height nearest `y` (y itself when free); a tie goes the way of `toward`.
float nearest_free(const std::vector<std::pair<float, float>>& blocked, float y, float toward) {
    const auto it = std::upper_bound(blocked.begin(), blocked.end(), y, [](float v, const auto& b) { return v < b.first; });
    if (it == blocked.begin()) return y;
    const auto& b = *std::prev(it);
    if (!(b.first < y && y < b.second)) return y;
    const float up = y - b.first, down = b.second - y;
    if (up != down) return up < down ? b.first : b.second;
    return toward < y ? b.first : b.second;
}

// Drop repeated points and the middle of three on one line.
void drop_straight_points(std::vector<Vec2>& pts) {
    std::size_t n = 0;
    for (const Vec2& v : pts) {
        if (n > 0 && pts[n - 1] == v) continue;
        if (n >= 2) {
            const Vec2& u = pts[n - 2];
            const Vec2& w = pts[n - 1];
            if ((u.x == w.x && w.x == v.x) || (u.y == w.y && w.y == v.y)) {
                pts[n - 1] = v;
                continue;
            }
        }
        pts[n++] = v;
    }
    pts.resize(n);
}

// Does the axis-aligned segment a-b pass through the box's interior?
bool cuts(const RouteBox& r, Vec2 a, Vec2 b) {
    return std::min(a.x, b.x) < r.x1 && std::max(a.x, b.x) > r.x0 && std::min(a.y, b.y) < r.y1 && std::max(a.y, b.y) > r.y0;
}

// The shortest path, few bends preferred, that leaves `start` rightwards, stays within heights [y_lo, y_hi] and cuts
// no box of `in`: to the line x = goal_x at the height nearest `toward`, or, given `end` (on that line), into `end` from
// its left. Empty when there is none. Grid lines run between the boxes' edges, so every gap, however narrow, has one.
std::vector<Vec2> clear_path(const std::vector<RouteBox>& in, Vec2 start, float goal_x, float toward, std::optional<Vec2> end,
                             float y_lo, float y_hi) {
    if (!(goal_x > start.x)) return {};
    std::vector<RouteBox> obstacles;
    std::vector<float> ex{start.x, goal_x}, ey{y_lo, y_hi, start.y, toward};
    for (const RouteBox& r : in) {
        if (r.x1 <= start.x || r.x0 >= goal_x || r.y1 <= y_lo || r.y0 >= y_hi) continue;
        obstacles.push_back(r);
        ex.insert(ex.end(), {r.x0, r.x1});
        if (r.y0 > y_lo) ey.push_back(r.y0);
        if (r.y1 < y_hi) ey.push_back(r.y1);
    }
    const auto sort_unique = [](std::vector<float>& v) {
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
    };
    sort_unique(ex);
    sort_unique(ey);
    std::vector<float> xs{start.x};
    for (std::size_t i = 1; i < ex.size(); ++i) {
        if (ex[i - 1] >= start.x && ex[i] <= goal_x) xs.push_back((ex[i - 1] + ex[i]) * 0.5f);
    }
    xs.push_back(goal_x);
    // The window's own edges are lines too, so a box reaching past the window still has a line inside it.
    std::vector<float> ys{y_lo, y_hi, start.y, toward};
    if (end) ys.push_back(end->y);
    for (std::size_t i = 1; i < ey.size(); ++i) ys.push_back((ey[i - 1] + ey[i]) * 0.5f);
    for (const RouteBox& r : obstacles) {
        if (r.y0 - kRouteMargin > y_lo) ys.push_back(r.y0 - kRouteMargin);
        if (r.y1 + kRouteMargin < y_hi) ys.push_back(r.y1 + kRouteMargin);
    }
    sort_unique(ys);

    const std::size_t nx = xs.size(), ny = ys.size();
    constexpr std::size_t kMaxGrid = std::size_t{1} << 16;   // ~5 ms of search; a denser tangle keeps its straight run
    if (nx * ny > kMaxGrid) return {};
    // Some grid line runs strictly inside each box's x span and each box's y span, so no box fits between neighbouring
    // grid points: a step between them cuts a box exactly when one of its ends lies inside that box.
    std::vector<char> inside(nx * ny, 0);
    for (const RouteBox& r : obstacles) {
        const std::size_t first_col = static_cast<std::size_t>(std::upper_bound(xs.begin(), xs.end(), r.x0) - xs.begin());
        const std::size_t col_stop = static_cast<std::size_t>(std::lower_bound(xs.begin(), xs.end(), r.x1) - xs.begin());
        const std::size_t first_row = static_cast<std::size_t>(std::upper_bound(ys.begin(), ys.end(), r.y0) - ys.begin());
        const std::size_t row_stop = static_cast<std::size_t>(std::lower_bound(ys.begin(), ys.end(), r.y1) - ys.begin());
        for (std::size_t row = first_row; row < row_stop; ++row) {
            for (std::size_t col = first_col; col < col_stop; ++col) inside[row * nx + col] = 1;
        }
    }
    const auto row_of = [&](float y) { return static_cast<std::size_t>(std::lower_bound(ys.begin(), ys.end(), y) - ys.begin()); };
    const std::size_t start_row = row_of(start.y), end_row = end ? row_of(end->y) : 0;
    if (inside[start_row * nx]) return {};
    // A state is a grid point and the direction it was reached in (0 horizontal, 1 vertical), so a bend can cost.
    const auto state = [&](std::size_t ix, std::size_t iy, u32 dir) { return static_cast<u32>((iy * nx + ix) * 2 + dir); };
    const float bend = 2.0f * kRouteMargin;
    std::vector<float> cost(nx * ny * 2, FLT_MAX);
    std::vector<u32> came_from(nx * ny * 2, kNone);
    using Item = std::pair<float, u32>;
    std::priority_queue<Item, std::vector<Item>, std::greater<>> open;
    const u32 first = state(0, start_row, 0);
    cost[first] = 0.0f;
    open.push({0.0f, first});
    float best = FLT_MAX;
    u32   best_state = kNone;
    while (!open.empty()) {
        const auto [c, s] = open.top();
        open.pop();
        if (c > cost[s]) continue;
        if (c >= best) break;
        const u32 dir = s % 2;
        const std::size_t ix = (s / 2) % nx, iy = (s / 2) / nx;
        if (ix + 1 == nx) {
            const float total = end ? (iy == end_row ? c : FLT_MAX) : c + std::abs(ys[iy] - toward);
            if (total < best) {
                best = total;
                best_state = s;
            }
            continue;
        }
        const auto step = [&](std::size_t jx, std::size_t jy, u32 to_dir) {
            if (inside[jy * nx + jx]) return;
            const float next = c + std::abs(xs[jx] - xs[ix]) + std::abs(ys[jy] - ys[iy]) + (to_dir != dir ? bend : 0.0f);
            const u32 t = state(jx, jy, to_dir);
            if (next < cost[t]) {
                cost[t] = next;
                came_from[t] = s;
                open.push({next, t});
            }
        };
        step(ix + 1, iy, 0);
        if (ix == 0) continue;   // x = start.x is the start box's own edge
        step(ix - 1, iy, 0);
        if (iy + 1 < ny) step(ix, iy + 1, 1);
        if (iy > 0) step(ix, iy - 1, 1);
    }
    if (best_state == kNone) return {};
    std::vector<Vec2> pts;
    for (u32 s = best_state; s != kNone; s = came_from[s]) pts.push_back({xs[(s / 2) % nx], ys[(s / 2) / nx]});
    std::reverse(pts.begin(), pts.end());
    drop_straight_points(pts);
    return pts;
}

std::vector<RouteBox> mirrored(std::vector<RouteBox> in) {
    for (RouteBox& r : in) r = {-r.x1, r.y0, -r.x0, r.y1, r.lane};
    return in;
}

std::vector<Vec2> unmirrored(std::vector<Vec2> pts) {
    for (Vec2& v : pts) v.x = -v.x;
    std::reverse(pts.begin(), pts.end());
    return pts;
}

// clear_path within heights [lo, hi], trying small windows around the ends first, so a dense column costs only near
// the stub.
std::vector<Vec2> clear_path_near(const std::vector<RouteBox>& in, float lo, float hi, Vec2 start, float goal_x, float toward,
                                  std::optional<Vec2> end) {
    const float y_a = end ? std::min(start.y, end->y) : start.y, y_b = end ? std::max(start.y, end->y) : start.y;
    for (float reach = 8.0f * kRouteMargin;; reach *= 4.0f) {
        const float w_lo = std::max(lo, y_a - reach), w_hi = std::min(hi, y_b + reach);
        std::vector<Vec2> pts = clear_path(in, start, goal_x, std::clamp(toward, w_lo, w_hi), end, w_lo, w_hi);
        if (!pts.empty() || (w_lo <= lo && w_hi >= hi)) return pts;
    }
}

struct Router {
    std::span<const RouteBox>     boxes;
    std::vector<RouteColumn>      cols;
    std::vector<u32>              col_of;    // per box
    std::vector<std::vector<u32>> members;   // per column

    explicit Router(std::span<const RouteBox> b) : boxes(b), col_of(b.size(), 0) {
        std::vector<u32> order(b.size());
        std::iota(order.begin(), order.end(), 0u);
        std::sort(order.begin(), order.end(), [&](u32 p, u32 q) { return b[p].x0 != b[q].x0 ? b[p].x0 < b[q].x0 : p < q; });
        for (const u32 i : order) {
            const float lo = b[i].x0 - kRouteMargin, hi = b[i].x1 + kRouteMargin;
            if (cols.empty() || lo >= cols.back().hi) {
                cols.push_back({lo, hi, {}});
                members.emplace_back();
            } else {
                cols.back().hi = std::max(cols.back().hi, hi);
            }
            members.back().push_back(i);
            col_of[i] = static_cast<u32>(cols.size() - 1);
        }
        for (std::size_t k = 0; k < cols.size(); ++k) {
            auto& blocked = cols[k].blocked;
            for (const u32 i : members[k]) blocked.emplace_back(b[i].y0 - kRouteMargin, b[i].y1 + kRouteMargin);
            std::sort(blocked.begin(), blocked.end());
            std::size_t out = 0;
            for (const auto& r : blocked) {
                if (out > 0 && r.first <= blocked[out - 1].second) blocked[out - 1].second = std::max(blocked[out - 1].second, r.second);
                else blocked[out++] = r;
            }
            blocked.resize(out);
        }
    }

    // The clear vertical channel right of column k (k = -1: left of the first).
    float channel(int k) const {
        if (cols.empty()) return 0.0f;
        if (k < 0) return cols.front().lo - kRouteMargin;
        if (static_cast<std::size_t>(k) + 1 >= cols.size()) return cols.back().hi + kRouteMargin;
        return (cols[k].hi + cols[k + 1].lo) * 0.5f;
    }

    struct End {
        int  col;      // the column the end sits in, or the last column left of it
        bool inside;   // the end lies within that column's x range
    };
    End locate(Vec2 p, u32 box) const {
        if (box != kNoRouteBox && box < boxes.size()) return {static_cast<int>(col_of[box]), true};
        const auto it = std::upper_bound(cols.begin(), cols.end(), p.x, [](float x, const RouteColumn& c) { return x < c.lo; });
        const int k = static_cast<int>(it - cols.begin()) - 1;
        return {k, k >= 0 && p.x <= cols[k].hi};
    }

    // The boxes of column k between the free heights around y_a and y_b, and those heights. A free height runs clear
    // across the whole column, so a path between y_a and y_b never needs to pass the boxes beyond them.
    struct Cluster {
        std::vector<RouteBox> boxes;
        float                 lo{}, hi{};
    };
    Cluster cluster(int k, float y_a, float y_b) const {
        const auto& blocked = cols[static_cast<std::size_t>(k)].blocked;
        const auto span = [&](float y) {
            const auto it = std::upper_bound(blocked.begin(), blocked.end(), y, [](float v, const auto& b) { return v < b.first; });
            if (it != blocked.begin() && std::prev(it)->first < y && y < std::prev(it)->second) return *std::prev(it);
            return std::pair<float, float>{y, y};
        };
        const auto a = span(y_a), b = span(y_b);
        Cluster out{{}, std::min(a.first, b.first), std::max(a.second, b.second)};
        for (const u32 i : members[static_cast<std::size_t>(k)]) {
            if (boxes[i].y1 > out.lo && boxes[i].y0 < out.hi) out.boxes.push_back(boxes[i]);
        }
        return out;
    }

    bool column_cuts(int k, const std::vector<Vec2>& pts) const {
        for (std::size_t s = 1; s < pts.size(); ++s) {
            for (const u32 i : members[static_cast<std::size_t>(k)]) {
                if (cuts(boxes[i], pts[s - 1], pts[s])) return true;
            }
        }
        return false;
    }

    // Boxes of one column can sit closer than the margin, so a pin's straight run to the column's channel can pass
    // through a neighbour; it then threads the gaps instead. From `p` out to the line x = x_out, ending around `toward`.
    std::vector<Vec2> leave(int k, Vec2 p, float x_out, float toward) const {
        std::vector<Vec2> straight{p, {x_out, p.y}};
        if (!column_cuts(k, straight)) return straight;
        const Cluster around = cluster(k, p.y, p.y);
        std::vector<Vec2> threaded = clear_path_near(around.boxes, around.lo, around.hi, p, x_out, toward, std::nullopt);
        return threaded.empty() ? straight : threaded;
    }

    // From the line x = x_in, starting around `from_y`, into `q` through column k.
    std::vector<Vec2> enter(int k, float x_in, Vec2 q, float from_y) const {
        std::vector<Vec2> straight{{x_in, q.y}, q};
        if (!column_cuts(k, straight)) return straight;
        const Cluster around = cluster(k, q.y, q.y);
        const std::vector<Vec2> threaded = clear_path_near(mirrored(around.boxes), around.lo, around.hi, {-q.x, q.y}, -x_in, from_y, std::nullopt);
        return threaded.empty() ? straight : unmirrored(threaded);
    }

    float pick(const RouteColumn& c, float y, float target) const {
        if (!strictly_inside(c.blocked, target)) return target;
        if (!strictly_inside(c.blocked, y)) return y;
        return nearest_free(c.blocked, y, target);
    }

    u32 lane_of(const RouteRequest& r) const {
        if (r.from_box < boxes.size()) return boxes[r.from_box].lane;
        if (r.to_box < boxes.size()) return boxes[r.to_box].lane;
        return kAnyLane;
    }

    // Below every box of the lane under [lo, hi], then below any other box that would sit on that line.
    float floor_under(float lo, float hi, float start, u32 lane) const {
        float floor = start;
        std::vector<u32> under;
        for (u32 i = 0; i < boxes.size(); ++i) {
            const RouteBox& b = boxes[i];
            if (b.x1 <= lo || b.x0 >= hi) continue;
            under.push_back(i);
            if (lane == kAnyLane || b.lane == lane) floor = std::max(floor, b.y1 + kRouteMargin);
        }
        std::sort(under.begin(), under.end(), [&](u32 p, u32 q) { return boxes[p].y0 != boxes[q].y0 ? boxes[p].y0 < boxes[q].y0 : p < q; });
        for (const u32 i : under) {
            if (boxes[i].y0 - kRouteMargin < floor && boxes[i].y1 + kRouteMargin > floor) floor = boxes[i].y1 + kRouteMargin;
        }
        return floor;
    }

    RoutedPiece route(const RouteRequest& r) const {
        const Vec2 p = r.from, q = r.to;
        const End  a = locate(p, r.from_box), b = locate(q, r.to_box);
        RoutedPiece out;
        std::vector<Vec2>& pts = out.points;
        pts.push_back(p);
        // The channel right of column k; in the gap that holds `to`, short of it.
        const auto right_of = [&](int k) {
            return !b.inside && k == b.col ? std::min(channel(k), (cols[k].hi + q.x) * 0.5f) : channel(k);
        };
        const float x_out = a.inside ? right_of(a.col) : p.x;
        const float x_in = b.inside ? channel(b.col - 1) : q.x;
        const int   first = a.col + 1;
        const int   last = b.inside ? b.col - 1 : b.col;
        // Out of the start's column to the line x = x_out, and from the line x = x_in into the end's column.
        const auto out_to = [&](float x_line, float toward) {
            if (!a.inside) {
                pts.push_back({x_line, p.y});
                return;
            }
            const std::vector<Vec2> run = leave(a.col, p, x_line, toward);
            pts.insert(pts.end(), run.begin() + 1, run.end());
        };
        const auto in_from = [&](float x_line, float from_y) {
            if (!b.inside) {
                pts.push_back({x_line, q.y});
                return;
            }
            const std::vector<Vec2> run = enter(b.col, x_line, q, from_y);
            pts.insert(pts.end(), run.begin(), run.end() - 1);
        };
        if (p.x < q.x && first <= last + 1) {
            out_to(x_out, q.y);
            float x = x_out, y = pts.back().y;
            for (int k = first; k <= last; ++k) {
                const float yk = pick(cols[k], y, q.y);
                pts.push_back({x, yk});
                x = right_of(k);
                y = yk;
                pts.push_back({x, y});
            }
            in_from(x, y);
        } else if (a.inside && b.inside && a.col == b.col &&
                   (q.x > p.x + 2.0f * kRouteMargin || ((r.from_box == kNoRouteBox || r.to_box == kNoRouteBox) && q.x >= p.x))) {
            const float mid = (p.x + q.x) * 0.5f;
            std::vector<Vec2> jog{p, {mid, p.y}, {mid, q.y}, q};
            if (column_cuts(a.col, jog)) {
                const Cluster around = cluster(a.col, p.y, q.y);
                std::vector<Vec2> threaded = clear_path_near(around.boxes, around.lo, around.hi, p, q.x, q.y, q);
                if (!threaded.empty()) jog = std::move(threaded);
            }
            pts.insert(pts.end(), jog.begin() + 1, jog.end() - 1);
        } else {
            out.back_edge = true;
            float right = x_out, left = x_in;
            if (!a.inside) {
                right = p.x + kRouteMargin;
                if (static_cast<std::size_t>(a.col + 1) < cols.size()) right = std::min(right, (p.x + cols[a.col + 1].lo) * 0.5f);
            }
            if (!b.inside) {
                left = q.x - kRouteMargin;
                if (b.col >= 0) left = std::max(left, (q.x + cols[b.col].hi) * 0.5f);
            }
            const float floor = floor_under(std::min(left, right), std::max(left, right), std::max(p.y, q.y) + kRouteMargin, lane_of(r));
            out_to(right, floor);
            pts.push_back({right, floor});
            pts.push_back({left, floor});
            in_from(left, floor);
        }
        pts.push_back(q);
        drop_straight_points(pts);
        return out;
    }
};

bool inside_box(const GraphComment& c, float x, float y) { return x >= c.x && x <= c.x + c.w && y >= c.y && y <= c.y + c.h; }

}  // namespace

std::vector<RoutedPiece> route_pieces(std::span<const RouteBox> boxes, std::span<const RouteRequest> requests, const RouteOptions& opt) {
    std::vector<RoutedPiece> out;
    out.reserve(requests.size());
    if (!opt.avoid_boxes) {
        for (const RouteRequest& r : requests) out.push_back({{r.from, r.to}, r.to.x < r.from.x});
        return out;
    }
    // Stacked lanes share x ranges, so one set of columns over the whole graph merges them and leaves no clear
    // channel. Each lane routes among the boxes of its band instead: every box whose margin-widened y range meets
    // the band, the band grown until no further box meets it. The router only places points at heights inside its
    // boxes' widened ranges, so it crosses no box left out, and a band's edges cross no box at all.
    std::vector<u32> band_of(boxes.size(), kNone);
    std::vector<std::vector<RouteBox>> band_boxes;
    std::vector<std::vector<u32>> local;   // per band: global box index -> index among the band's boxes
    std::vector<float> band_lo, band_hi;
    std::unordered_map<u32, u32> band_of_lane;
    float trunk = FLT_MAX;
    for (u32 i = 0; i < boxes.size(); ++i) {
        trunk = std::min(trunk, boxes[i].x0);
        const u32 lane = boxes[i].lane;
        if (lane == kAnyLane || band_of_lane.count(lane)) continue;
        float lo = FLT_MAX, hi = -FLT_MAX;
        for (const RouteBox& b : boxes) {
            if (b.lane != lane) continue;
            lo = std::min(lo, b.y0 - kRouteMargin);
            hi = std::max(hi, b.y1 + kRouteMargin);
        }
        std::vector<u32> members;
        for (bool grew = true; grew;) {
            grew = false;
            members.clear();
            for (u32 k = 0; k < boxes.size(); ++k) {
                const float y0 = boxes[k].y0 - kRouteMargin, y1 = boxes[k].y1 + kRouteMargin;
                if (y1 <= lo || y0 >= hi) continue;
                members.push_back(k);
                if (y0 < lo || y1 > hi) {
                    lo = std::min(lo, y0);
                    hi = std::max(hi, y1);
                    grew = true;
                }
            }
        }
        band_of_lane.emplace(lane, static_cast<u32>(band_boxes.size()));
        band_lo.push_back(lo);
        band_hi.push_back(hi);
        std::vector<RouteBox>& own = band_boxes.emplace_back();
        std::vector<u32>& index = local.emplace_back(boxes.size(), kNoRouteBox);
        for (const u32 k : members) {
            index[k] = static_cast<u32>(own.size());
            own.push_back(boxes[k]);
        }
    }
    trunk -= 2.0f * kRouteMargin;   // left of every box, so a vertical run there is always clear
    for (u32 i = 0; i < boxes.size(); ++i) {
        if (boxes[i].lane != kAnyLane) band_of[i] = band_of_lane.at(boxes[i].lane);
    }
    const Router whole(boxes);
    std::vector<Router> bands;
    bands.reserve(band_boxes.size());
    for (const std::vector<RouteBox>& own : band_boxes) bands.emplace_back(own);
    for (const RouteRequest& r : requests) {
        const u32 from_band = r.from_box < boxes.size() ? band_of[r.from_box] : kNone;
        const u32 to_band = r.to_box < boxes.size() ? band_of[r.to_box] : kNone;
        if (from_band == kNone || to_band == kNone) {
            out.push_back(whole.route(r));
            continue;
        }
        const u32 from_local = local[from_band][r.from_box], to_local = local[to_band][r.to_box];
        if (from_band == to_band) {
            out.push_back(bands[from_band].route({r.from, r.to, from_local, to_local}));
            continue;
        }
        // Out of the first band through the channel beside its box to the band's edge, along that edge to the
        // trunk, along the trunk to the second band's edge, and in from the left. A wire running right to left
        // leaves by the bottom edge, below its lane, like every back edge.
        const bool down = r.to.y > r.from.y, back = r.to.x < r.from.x;
        const float leave_y = down || back ? band_hi[from_band] : band_lo[from_band];
        const float enter_y = down ? band_lo[to_band] : band_hi[to_band];
        const Router& first = bands[from_band];
        const Vec2 exit{first.channel(static_cast<int>(first.col_of[from_local])), leave_y};
        RoutedPiece piece = first.route({r.from, exit, from_local, kNoRouteBox});
        const RoutedPiece last = bands[to_band].route({{trunk, enter_y}, r.to, kNoRouteBox, to_local});
        piece.points.push_back({trunk, leave_y});
        piece.points.insert(piece.points.end(), last.points.begin(), last.points.end());
        drop_straight_points(piece.points);
        piece.back_edge = back;
        out.push_back(std::move(piece));
    }
    return out;
}

std::vector<WirePath> route_wires(const AuthoredGraph& g, std::span<const NodeExtent> extents, const RouteOptions& opt) {
    LayoutGraph v = build(g, opt.catalog, nullptr);
    const std::size_t count = g.nodes.size();
    std::vector<RouteBox> boxes(count);
    for (std::size_t i = 0; i < count; ++i) {
        Shape& s = v.shapes[i];
        if (i < extents.size() && extents[i].w > 0 && extents[i].h > 0) {
            s.w = extents[i].w;
            s.h = extents[i].h;
        }
        const GraphNode& n = g.nodes[i];
        boxes[i] = {n.x, n.y, n.x + s.w, n.y + s.h, kAnyLane};
        // The lane: the smallest frame holding the node's centre.
        float best = FLT_MAX;
        for (u32 k = 0; k < g.comments.size(); ++k) {
            const GraphComment& c = g.comments[k];
            const float area = c.w * c.h;
            if (area < best && inside_box(c, n.x + s.w * 0.5f, n.y + s.h * 0.5f)) {
                best = area;
                boxes[i].lane = k;
            }
        }
    }

    struct Routed {
        u32 a, b;
        u16 out_pin, in_pin;
        u32 out_row, in_row;
        const std::vector<u32>* bends;
    };
    std::vector<Routed> wires;
    std::vector<std::vector<u32>> exec_bends(g.links.size()), data_bends(g.data.size());
    for (u32 k = 0; k < g.reroutes.size(); ++k) {
        const GraphReroute& r = g.reroutes[k];
        if (r.in_port.empty()) {
            for (u32 l = 0; l < g.links.size(); ++l) {
                if (g.links[l].from == r.from && g.links[l].exit == r.exit && g.links[l].to == r.to) {
                    exec_bends[l].push_back(k);
                    break;
                }
            }
        } else {
            for (u32 l = 0; l < g.data.size(); ++l) {
                if (g.data[l].to == r.to && g.data[l].in_port == r.in_port && g.data[l].from == r.from) {
                    data_bends[l].push_back(k);
                    break;
                }
            }
        }
    }
    static const std::vector<u32> kNoBends;
    const auto exec = [&](u32 a, u32 b, u32 ordinal, const std::vector<u32>& bends) {
        if (a == kNone || b == kNone) return;
        wires.push_back({a, b, static_cast<u16>(ordinal), 0, exit_row(v.shapes[a], ordinal), 0, &bends});
    };
    for (u32 l = 0; l < g.links.size(); ++l) exec(v.index(g.links[l].from), v.index(g.links[l].to), g.links[l].exit, exec_bends[l]);
    std::vector<u32> slot(count);
    for (const PlayLink& p : g.plays) {
        const u32 a = v.index(p.from), b = v.index(p.to);
        if (a == kNone || b == kNone) continue;
        const u32 k = slot[a]++;
        wires.push_back({a, b, static_cast<u16>(k), 0, v.shapes[a].plays_row + k, 0, &kNoBends});
    }
    for (u32 i = 0; i < count; ++i) {
        if (!g.nodes[i].raw) continue;
        for (const ExecutionEdge& x : g.nodes[i].raw->exits) exec(i, v.resolve(x.to.raw), x.pin.ordinal, kNoBends);
    }
    for (const RawEdge& e : g.raw_edges) exec(v.resolve(e.t.from.raw), v.resolve(e.t.to.raw), e.t.pin.ordinal, kNoBends);
    const auto data = [&](u32 a, std::string_view out, u32 b, std::string_view in, const std::vector<u32>& bends) {
        if (a == kNone || b == kNone || a == b) return;
        const u32 out_row = port_row(v.shapes[a], out), in_row = port_row(v.shapes[b], in);
        wires.push_back({a, b, static_cast<u16>(out_row), static_cast<u16>(in_row), out_row, in_row, &bends});
    };
    for (u32 l = 0; l < g.data.size(); ++l) data(v.index(g.data[l].from), g.data[l].out_port, v.index(g.data[l].to), g.data[l].in_port, data_bends[l]);
    for (u32 i = 0; i < count; ++i) {
        if (!g.nodes[i].raw) continue;
        for (const DataEdge& d : g.nodes[i].raw->data_in) data(v.resolve(d.src.node.raw), d.src.port, i, d.dst.port, kNoBends);
    }

    std::vector<RouteRequest> requests;
    std::vector<std::pair<u32, u32>> pieces_of;   // per wire: its first request and how many
    requests.reserve(wires.size());
    for (const Routed& w : wires) {
        const Vec2 from{boxes[w.a].x1, boxes[w.a].y0 + pin_y(v.shapes[w.a], w.out_row)};
        const Vec2 to{boxes[w.b].x0, boxes[w.b].y0 + pin_y(v.shapes[w.b], w.in_row)};
        const u32  start = static_cast<u32>(requests.size());
        Vec2 at = from;
        u32  at_box = w.a;
        for (const u32 k : *w.bends) {
            const Vec2 bend{g.reroutes[k].x, g.reroutes[k].y};
            requests.push_back({at, bend, at_box, kNoRouteBox});
            at = bend;
            at_box = kNoRouteBox;
        }
        requests.push_back({at, to, at_box, w.b});
        pieces_of.emplace_back(start, static_cast<u32>(requests.size()) - start);
    }
    const std::vector<RoutedPiece> pieces = route_pieces(boxes, requests, opt);
    std::vector<WirePath> out;
    out.reserve(wires.size());
    for (std::size_t k = 0; k < wires.size(); ++k) {
        const Routed& w = wires[k];
        WirePath path{g.nodes[w.a].id, g.nodes[w.b].id, w.out_pin, w.in_pin, {}, false};
        for (u32 p = pieces_of[k].first; p < pieces_of[k].first + pieces_of[k].second; ++p) {
            const RoutedPiece& piece = pieces[p];
            const std::size_t skip = path.points.empty() ? 0 : 1;   // a piece starts where the last one ended
            path.points.insert(path.points.end(), piece.points.begin() + static_cast<std::ptrdiff_t>(std::min(skip, piece.points.size())), piece.points.end());
            path.back_edge = path.back_edge || piece.back_edge;
        }
        out.push_back(std::move(path));
    }
    return out;
}

}  // namespace echo::script
