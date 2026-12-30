#include "vis_cells.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <queue>

namespace echo::visbuild {
namespace {

using codecs::VisibilityCategory;
using codecs::VisibilityGrid;
using codecs::VisibilityResource;

constexpr double kPad = 0.001;          // pieces overlap by this, so rounding opens no seam between them
constexpr double kHoldSlack = 0.005;
constexpr double kMeetSlack = -0.004;   // zones that only share a face do not stand in each other
constexpr double kThinnest = 0.004;
constexpr double kHalveDownTo = 1.0;    // metres
constexpr double kGoodEnough = 0.002;   // of what the first cells draw too much
constexpr double kReportedLoss = 0.25;
constexpr double kWallReach = 0.5;       // metres a drawn zone may reach into its walls

constexpr u32 VisibilityGrid::*kGridAxis[3] = {&VisibilityGrid::x, &VisibilityGrid::y, &VisibilityGrid::z};

bool has(const std::vector<u32>& sorted, u32 v) { return std::binary_search(sorted.begin(), sorted.end(), v); }

bool override_is(const VisPlan& p, u32 from, u32 to, bool see) {
    const std::size_t i = std::size_t(from) * p.rule_zones + to;
    return p.sees_source[i] == SeesSource::Override && (p.sees[i] != 0) == see;
}
bool hides_all(const VisPlan& p, u32 from, const std::vector<u32>& to) {
    return !to.empty() && std::ranges::all_of(to, [&](u32 y) { return override_is(p, from, y, false); });
}
bool sees_any(const VisPlan& p, u32 from, const std::vector<u32>& to) {
    return std::ranges::any_of(to, [&](u32 y) { return override_is(p, from, y, true); });
}

// The object's box without the margin of its bounds.
Box drawn_box(const PlanObject& o) {
    Box b = box_of(o.obj.bounds);
    for (double& half : b.half) half = std::max(0.0, half - o.obj.bounds_margin);
    set_extent(b);
    return b;
}

// Whether `b` lies at a face of `room` that `from` reaches past.
bool at_face_towards(const Box& room, const Box& from, const Box& b) {
    for (int k = 0; k < 3; ++k) {
        const auto span = [&](const Box& box) {
            double reach = 0;
            for (int i = 0; i < 3; ++i) reach += box.half[i] * std::fabs(dot(box.axis[i], room.axis[k]));
            const double middle = dot(box.c - room.c, room.axis[k]);
            return std::pair{middle - reach, middle + reach};
        };
        const auto [from_lo, from_hi] = span(from);
        const auto [lo, hi] = span(b);
        const double half = room.half[k];
        if (from_hi > half + kWallReach && hi > half - kWallReach) return true;
        if (from_lo < -half - kWallReach && lo < kWallReach - half) return true;
    }
    return false;
}

// The object may be the wall by which a player in zone `a` sees the rooms it stands in from outside.
bool faces(const VisPlan& p, u32 a, const PlanObject& o) {
    const Box from = box_of(p.zones[a].box), drawn = drawn_box(o);
    bool      at_wall = false;
    for (const u32 y : o.rooms) {
        const Box  room = box_of(p.zones[y].box);
        const bool here = at_face_towards(room, from, drawn);
        if (!here && contains(room, drawn, kHoldSlack)) return false;
        at_wall |= here;
    }
    return at_wall;
}

// ORs `n` bits of `src` from bit `sbit` into `dst` from bit `dbit`, up to 32 bits per step.
void copy_bits(u32* dst, u64 dbit, const u32* src, u64 sbit, u64 n) {
    while (n > 0) {
        const u64 take = std::min<u64>(32 - dbit % 32, n);
        u64 window = src[sbit / 32];
        if (sbit % 32 + take > 32) window |= static_cast<u64>(src[sbit / 32 + 1]) << 32;
        const u64 bits = (window >> (sbit % 32)) & ((1ull << take) - 1);
        dst[dbit / 32] |= static_cast<u32>(bits << (dbit % 32));
        dbit += take;
        sbit += take;
        n -= take;
    }
}

bool share_a_row(const Words& a, const Words& b) {
    for (std::size_t w = 0; w < a.size(); ++w)
        if (a[w] & b[w]) return true;
    return false;
}

PlanPiece piece_of(const VisPlan& p, u32 zone, const codecs::VisibilityBox& box, const VisibilityGrid& from, const VisibilityGrid& dims) {
    PlanPiece piece{box, dims, from, 0, {}, {}};
    const Box space = box_of(box);
    for (u32 a = 0; a < p.rule_zones; ++a) {
        if (a != zone && p.zones[a].kind != ZoneKind::User) continue;
        const Box around = box_of(p.zones[a].box);
        if (a == zone || boxes_meet(around, space, kMeetSlack)) piece.meets.push_back(a);
        if (a == zone || contains(around, space, kHoldSlack)) piece.held_by.push_back(a);
    }
    return piece;
}

u64 source_cell(const VisibilityGrid& dims, const VisibilityGrid& from, u32 x, u32 y, u32 z) {
    return from.x + x + u64{dims.x} * (from.y + y + u64{dims.y} * (from.z + z));
}

// Best first: the piece that draws most too much is cut next, so a small budget goes where it counts.
class Cutter {
public:
    Cutter(VisPlan& plan, std::size_t room) : p_(plan), strings_(plan), room_(room) {
        for (u32 a = 0; a < p_.rule_zones; ++a) around_.push_back(box_of(p_.zones[a].box));
    }

    void run() {
        if (!strings_.anything_said()) return;
        const auto less = [&](int a, int b) { return nodes_[a].wasted < nodes_[b].wasted; };
        std::priority_queue<int, std::vector<int>, decltype(less)> open(less);
        std::vector<int> roots;
        double           left = 0;
        for (u32 z = 0; z < p_.zones.size(); ++z) {
            if (p_.zones[z].pieces.empty() || p_.zones[z].kind == ZoneKind::Slab) continue;
            Node root{z, {0, 0, 0}, p_.zones[z].dims, box_of(p_.zones[z].box)};
            for (u32 a = 0; a < p_.rule_zones; ++a)
                if (a != z && p_.zones[a].kind == ZoneKind::User) root.near.push_back(a);
            weigh(root);
            left += root.wasted;
            roots.push_back(add(std::move(root)));
            if (nodes_.back().wasted > 0) open.push(roots.back());
        }
        const double enough = left * kGoodEnough;
        for (std::size_t added = 0; !open.empty() && added < room_ && left > enough;) {
            const int at = open.top();
            open.pop();
            std::optional<std::array<Node, 2>> halves = best_split(nodes_[at]);
            if (!halves) continue;
            left -= nodes_[at].wasted;
            for (int side = 0; side < 2; ++side) {
                const double wasted = (*halves)[side].wasted;
                left += wasted;
                const int child = add(std::move((*halves)[side]));
                nodes_[at].child[side] = child;
                if (wasted > 0) open.push(child);
            }
            ++added;
        }
        for (std::size_t i = nodes_.size(); i-- > 0;) join_again(nodes_[i]);

        Shares shares{std::vector<double>(p_.rule_zones), std::vector<double>(p_.rule_zones)};
        for (const int root : roots) {
            PlanZone& zone = p_.zones[nodes_[root].zone];
            if (leaf(nodes_[root])) {
                weigh(nodes_[root], &shares);
                continue;
            }
            zone.pieces.clear();
            finish(root, zone, shares);
        }
        report(shares);
    }

private:
    struct Node {
        u32              zone{};
        VisibilityGrid   from{}, dims{1, 1, 1};   // the cells of the uncut zone it holds, or lies in
        Box              box{};
        std::vector<u32> near{};                  // the user's zones it meets
        double           wasted{};
        int              child[2] = {-1, -1};
    };
    struct Shares {
        std::vector<double> lost, wanted;   // per rule zone
    };
    struct Split {
        double wasted{}, saved{};   // rows
    };

    static bool leaf(const Node& n) { return n.child[0] < 0; }

    int add(Node n) {
        nodes_.push_back(std::move(n));
        return static_cast<int>(nodes_.size()) - 1;
    }

    // A cut that saved nothing in the end is undone.
    void join_again(Node& n) const {
        if (leaf(n) || !leaf(nodes_[n.child[0]]) || !leaf(nodes_[n.child[1]])) return;
        const double apart = nodes_[n.child[0]].wasted + nodes_[n.child[1]].wasted;
        if (n.wasted <= apart + 1e-6 * (1 + apart)) n.child[0] = n.child[1] = -1;
    }

    void finish(int at, PlanZone& zone, Shares& shares) {
        Node& n = nodes_[at];
        if (!leaf(n)) {
            finish(n.child[0], zone, shares);
            finish(n.child[1], zone, shares);
            return;
        }
        weigh(n, &shares);
        const auto half = [&](int k) { return static_cast<f32>(n.box.half[k] + kPad); };
        const codecs::VisibilityBox box{{f32(n.box.c.x), f32(n.box.c.y), f32(n.box.c.z)}, zone.box.rotation, {half(0), half(1), half(2)}};
        zone.pieces.push_back(piece_of(p_, n.zone, box, n.from, n.dims));
    }

    // Where a zone begins and ends along one axis of a box, from the box's centre.
    std::array<double, 2> faces_along(const Box& box, u32 a, int k) const {
        const Box&   zone = around_[a];
        const double middle = dot(zone.c - box.c, box.axis[k]);
        double       reach = 0;
        for (int i = 0; i < 3; ++i) reach += zone.half[i] * std::fabs(dot(zone.axis[i], box.axis[k]));
        return {middle - reach, middle + reach};
    }

    // The middle and the width of every sample step along one axis: between the faces of the zones and of the cells,
    // so the sums are exact for zones parallel to the box.
    std::vector<std::pair<double, double>> steps_along(const Node& n, int k) const {
        const double        half = n.box.half[k];
        const u32           cells = n.dims.*kGridAxis[k];
        std::vector<double> marks{-half, half};
        for (u32 i = 1; i < cells; ++i) marks.push_back(half * (2.0 * i / cells - 1));
        for (const u32 a : n.near)
            for (const double m : faces_along(n.box, a, k))
                if (std::fabs(m) < half) marks.push_back(m);
        std::ranges::sort(marks);
        const int each = std::max(1, 4 / static_cast<int>(marks.size() - 1));
        std::vector<std::pair<double, double>> out;
        for (std::size_t i = 1; i < marks.size(); ++i) {
            const double wide = (marks[i] - marks[i - 1]) / each;
            if (wide <= 1e-9) continue;
            for (int s = 0; s < each; ++s) out.emplace_back(marks[i - 1] + wide * (s + 0.5), wide);
        }
        return out;
    }

    // Sets n.wasted: rows times cubic metres drawn in the node although the zones around the player there hide them.
    void weigh(Node& n, Shares* shares = nullptr) {
        n.wasted = 0;
        std::erase_if(n.near, [&](u32 a) { return !boxes_meet(around_[a], n.box, kMeetSlack); });
        if (n.near.empty() || n.near.size() > 64) return;   // more rooms in one spot than a mask holds: it stays whole
        const std::vector<u32> own = n.zone < p_.rule_zones ? std::vector<u32>{n.zone} : std::vector<u32>{};
        bool                   hides = !own.empty() && strings_.says(n.zone).hides_any, shows = false;
        for (const u32 a : n.near) {
            hides |= strings_.says(a).hides_any;
            shows |= strings_.says(a).shows_any;
        }
        if (!hides && !shows) return;

        std::vector<u32> held_by = own, meets = own;
        for (const u32 a : n.near) {
            meets.push_back(a);
            if (contains(around_[a], n.box, kHoldSlack)) held_by.push_back(a);
        }
        Words hidden, shown;
        strings_.around(held_by, meets, hidden, shown);

        const VisibilityGrid& whole = p_.zones[n.zone].dims;
        std::vector<Words>    base;
        bool                  matters = shows;
        for (u32 z = 0; z < n.dims.z; ++z)
            for (u32 y = 0; y < n.dims.y; ++y)
                for (u32 x = 0; x < n.dims.x; ++x) {
                    strings_.base(n.zone, source_cell(whole, n.from, x, y, z), base.emplace_back());
                    for (const u32 a : n.near) matters |= share_a_row(strings_.says(a).hides, base.back());
                    if (!own.empty()) matters |= share_a_row(strings_.says(n.zone).hides, base.back());
                }
        if (!matters) return;

        const auto split_at = [&](u64 cell, u64 inside) {
            std::vector<u32> here = own;
            for (std::size_t i = 0; i < n.near.size(); ++i)
                if (inside >> i & 1) here.push_back(n.near[i]);
            Words hidden_here, shown_here;
            strings_.around(here, here, hidden_here, shown_here);
            Split        out;
            const Words& b = base[static_cast<std::size_t>(cell)];
            for (std::size_t w = 0; w < b.size(); ++w) {
                const u32 drawn = (b[w] & ~hidden[w]) | shown[w], asked = (b[w] & ~hidden_here[w]) | shown_here[w];
                out.wasted += std::popcount(drawn & ~asked);
                out.saved += std::popcount(b[w] & ~drawn);
            }
            return out;
        };
        const std::array                       steps{steps_along(n, 0), steps_along(n, 1), steps_along(n, 2)};
        std::map<std::pair<u64, u64>, Split>   known;   // by cell and by the zones around the player
        const auto cell_along = [&](int k, double at) {
            const u32 many = n.dims.*kGridAxis[k];
            return u64{std::min(many - 1, static_cast<u32>((at / n.box.half[k] + 1) / 2 * many))};
        };
        for (const auto& [x, wide_x] : steps[0])
            for (const auto& [y, wide_y] : steps[1])
                for (const auto& [z, wide_z] : steps[2]) {
                    const D3 at = n.box.c + n.box.axis[0] * x + n.box.axis[1] * y + n.box.axis[2] * z;
                    u64      inside = 0;
                    for (std::size_t i = 0; i < n.near.size(); ++i) inside |= u64{contains(around_[n.near[i]], at)} << i;
                    const u64  cell = cell_along(0, x) + n.dims.x * (cell_along(1, y) + n.dims.y * cell_along(2, z));
                    const auto [found, fresh] = known.try_emplace({cell, inside});
                    if (fresh) found->second = split_at(cell, inside);
                    const Split&  rows = found->second;
                    const double  volume = wide_x * wide_y * wide_z;
                    n.wasted += rows.wasted * volume;
                    if (shares == nullptr) continue;
                    const auto count = [&](u32 a) {
                        shares->lost[a] += rows.wasted * volume;
                        shares->wanted[a] += (rows.wasted + rows.saved) * volume;
                    };
                    if (!own.empty()) count(n.zone);
                    for (std::size_t i = 0; i < n.near.size(); ++i)
                        if (inside >> i & 1) count(n.near[i]);
                }
    }

    static std::array<Node, 2> split(const Node& n, int k, double at) {
        std::array<Node, 2> out{n, n};
        const double        half = n.box.half[k];
        for (int side = 0; side < 2; ++side) {
            const double lo = side ? at : -half, hi = side ? half : at;
            out[side].box.c = n.box.c + n.box.axis[k] * ((lo + hi) / 2);
            out[side].box.half[k] = (hi - lo) / 2;
            set_extent(out[side].box);
        }
        const auto axis = kGridAxis[k];
        if (n.dims.*axis > 1) {
            const u32 first = static_cast<u32>(std::lround((at / half + 1) / 2 * (n.dims.*axis)));
            out[0].dims.*axis = first;
            out[1].dims.*axis -= first;
            out[1].from.*axis += first;
        }
        return out;
    }

    // Where a node may be cut along one axis: at the zones' faces and in the middle, between cells while it has several.
    std::vector<double> places_along(const Node& n, int k) const {
        const double        half = n.box.half[k];
        const u32           cells = n.dims.*kGridAxis[k];
        std::vector<double> out;
        const auto          between_cells = [&](double i) { out.push_back(half * (2 * std::clamp(i, 1.0, cells - 1.0) / cells - 1)); };
        for (const u32 a : n.near)
            for (const double m : faces_along(n.box, a, k)) {
                if (cells > 1 && std::fabs(m) < half) {
                    const double i = (m / half + 1) / 2 * cells;
                    between_cells(std::floor(i));
                    between_cells(std::ceil(i));
                } else if (grid_cells(n.dims) == 1 && std::fabs(m) < half - kThinnest) {
                    out.push_back(m);
                }
            }
        if (cells > 1) between_cells(cells / 2);
        else if (grid_cells(n.dims) == 1 && half >= kHalveDownTo) out.push_back(0);
        std::ranges::sort(out);
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

    std::optional<std::array<Node, 2>> best_split(const Node& n) {
        std::optional<std::array<Node, 2>> best;
        double                             best_score = 0;
        const auto   volume = [](const Node& a) { return a.box.half[0] * a.box.half[1] * a.box.half[2]; };
        const double sides = n.box.half[0] + n.box.half[1] + n.box.half[2];
        for (int k = 0; k < 3; ++k) {
            for (const double at : places_along(n, k)) {
                std::array<Node, 2> halves = split(n, k, at);
                // Between equals, the longest side is cut in the middle.
                double score = -1e-3 * (n.box.half[k] - std::fabs(at)) / sides;
                for (Node& h : halves) {
                    weigh(h);
                    score += h.wasted / n.wasted + (h.wasted > 0 ? volume(h) / volume(n) : 0);
                }
                if (best && score >= best_score) continue;
                best = std::move(halves);
                best_score = score;
            }
        }
        return best;
    }

    void report(const Shares& shares) {
        for (u32 a = 0; a < p_.rule_zones; ++a) {
            const PlanZone& z = p_.zones[a];
            if (z.kind != ZoneKind::User || !strings_.says(a).hides_any || shares.lost[a] <= kReportedLoss * shares.wanted[a]) continue;
            const long share = std::lround(100 * (1 - shares.lost[a] / shares.wanted[a]));
            p_.findings.push_back({"VIS.ZONE_COARSE", Severity::Warning,
                                   "'" + z.name + "' hides only about " + std::to_string(share)
                                       + "% of what you chose, because it lies at an angle to the level's own zones or is small next to them. "
                                         "Nothing goes missing. To hide more, make the zone larger or draw fewer zones.",
                                   {}, {z.id}});
        }
    }

    VisPlan&         p_;
    CellStrings      strings_;
    std::size_t      room_;
    std::vector<Box> around_;   // per rule zone
    std::deque<Node> nodes_;    // a child comes after its parent
};

}  // namespace

Relayout::Relayout(const Categories& f, const Categories& t, u32 fw, u32 tw) : from(f), to(t), from_words(fw), to_words(tw), same(fw == tw) {
    for (std::size_t k = 0; k < f.size() && same; ++k) same = f[k].offset == t[k].offset && f[k].count == t[k].count;
}

void Relayout::operator()(u32* dst, const u32* src) const {
    if (same) {
        std::memcpy(dst, src, std::size_t(to_words) * 4);
        return;
    }
    for (std::size_t k = 0; k < from.size(); ++k) copy_bits(dst, to[k].offset, src, from[k].offset, std::min(from[k].count, to[k].count));
}

Words carried_union(const VisibilityResource& baked, u32 volume, u64 first_cell) {
    Words u(baked.string_words, 0u);
    const u64 n = grid_cells(baked.grids[volume]);
    for (u64 c = 0; c < n; ++c) {
        const u32* s = &baked.bits[std::size_t((first_cell + c) * baked.string_words)];
        for (u32 w = 0; w < baked.string_words; ++w) u[w] |= s[w];
    }
    return u;
}

bool hides_room(const VisPlan& p, u32 from, u32 to) { return p.zones[to].kind == ZoneKind::User && override_is(p, from, to, false); }

bool zone_hides(const VisPlan& p, u32 a, const PlanObject& o) {
    if (o.rule == Resolved::Zones) return hides_all(p, a, o.tie);
    if (hides_all(p, a, o.rooms)) return !faces(p, a, o);
    // Between the level's own zones: what stands in hidden ones alone.
    return o.rule == Resolved::Baked && !o.obj.dynamic && !o.sticks_out && baked_carried(p.zones[a]) && !build_faults().hide_override_ignored
           && std::ranges::all_of(o.located, [&](u32 y) { return p.zones[y].kind != ZoneKind::User; }) && hides_all(p, a, o.located);
}

bool zone_shows(const VisPlan& p, u32 a, const PlanObject& o) {
    if (o.rule == Resolved::Zones) return sees_any(p, a, o.tie);
    return sees_any(p, a, o.centre_in) || sees_any(p, a, o.rooms);
}

bool zone_keeps(const VisPlan& p, u32 a, const PlanObject& o) {
    const PlanZone& z = p.zones[a];
    if (sees_all(z) || zone_shows(p, a, o)) return true;
    if (z.kind != ZoneKind::User) return false;
    const auto sees = [&](u32 y) { return p.sees[std::size_t(a) * p.rule_zones + y] != 0; };
    if (o.rule == Resolved::Zones) return std::ranges::any_of(o.tie, sees);
    if (boxes_meet(box_of(z.box), box_of(o.obj.bounds), 0.0) || faces(p, a, o)) return true;
    return std::ranges::any_of(o.located, [&](u32 y) { return p.zones[y].kind == ZoneKind::User && sees(y); });
}

CellStrings::CellStrings(const VisPlan& p)
    : p_(p), words_(0), relayout_(p.baked.categories, p.categories, p.baked.string_words, p.string_words), says_(p.rule_zones), bases_(p.zones.size()) {
    const Categories& cat = p.categories;
    const Categories& carried = p.baked.categories;
    u32               total = 0;
    for (const VisibilityCategory& c : cat) total += c.count;
    words_ = std::max(p.string_words, (total + 31) / 32);   // strings may hold 0 words when there are no cells
    for (Words* w : {&valid_, &trailing_, &baked_rows_, &always_, &unlocated_, &carried_lights_, &new_lights_, &lights_elsewhere_,
                     &region_carried_, &region_new_, &region_all_})
        w->assign(words_, 0u);
    for (u32 bit = 0; bit < words_ * 32; ++bit) set_bit(bit < total ? valid_ : trailing_, bit);
    for (std::size_t k : {codecs::kLightCategory, codecs::kVolumeLightCategory, std::size_t(5)}) {
        for (u32 i = 0; i < cat[k].count; ++i) {
            const u32 bit = cat[k].offset + i;
            set_bit(i < carried[k].count ? carried_lights_ : new_lights_, bit);
            if (k == 5 || !build_faults().light_closed_nonbaked) set_bit(lights_elsewhere_, bit);
        }
    }
    const VisibilityCategory region = cat[codecs::kRegionCategory];
    for (u32 i = 0; i < region.count; ++i) {
        set_bit(region_all_, region.offset + i);
        set_bit(i < carried[codecs::kRegionCategory].count ? region_carried_ : region_new_, region.offset + i);
    }

    located_.resize(p.rule_zones);
    tied_.resize(p.rule_zones);
    unions_.resize(p.rule_zones);
    const auto put = [&](Words& w, u32 bit) {
        if (w.empty()) w.assign(words_, 0u);
        set_bit(w, bit);
    };
    for (std::size_t i = 0; i < p.objects.size(); ++i) {
        const PlanObject&       o = p.objects[i];
        const u32               bit = cat[o.obj.category].offset + o.obj.index;
        const std::pair<u8, u32> row{o.obj.category, o.obj.index};
        if (i > 0 && std::pair{p.objects[i - 1].obj.category, p.objects[i - 1].obj.index} == row && (shared_.empty() || shared_.back() != row))
            shared_.push_back(row);
        if (o.rule == Resolved::Always) {
            set_bit(always_, bit);
        } else if (o.rule == Resolved::Zones) {
            for (u32 y : o.tie) put(tied_[y], bit);
        } else {
            set_bit(baked_rows_, bit);
            if ((o.located.empty() || o.obj.dynamic || o.sticks_out) && !build_faults().rules_ignores_unlocated) set_bit(unlocated_, bit);
            for (u32 y : o.located) put(located_[y], bit);
        }
    }
    for (u32 y = 0; y < p.rule_zones; ++y) {
        if (p.zones[y].kind != ZoneKind::Stock) continue;
        const Words u = carried_union(p.baked, p.zones[y].stock_volume, p.zones[y].stock_first_cell);
        unions_[y].assign(words_, 0u);
        relayout_(unions_[y].data(), u.data());
    }

    for (u32 a = 0; a < p.rule_zones; ++a) {
        Says& s = says_[a];
        for (Words* w : {&s.hides, &s.keeps, &s.shows}) w->assign(words_, 0u);
        for (const PlanObject& o : p.objects) {
            const u32 bit = cat[o.obj.category].offset + o.obj.index;
            if (zone_hides(p, a, o)) {
                set_bit(s.hides, bit);
                s.hides_any = true;
            }
            if (zone_shows(p, a, o)) {
                set_bit(s.shows, bit);
                s.shows_any = true;
            }
            if (zone_keeps(p, a, o)) set_bit(s.keeps, bit);
        }
        anything_said_ |= s.hides_any || s.shows_any;
    }
}

const CellStrings::ZoneBase& CellStrings::zone_base(u32 zi) {
    std::optional<ZoneBase>& kept = bases_[zi];
    if (kept) return *kept;
    ZoneBase&       out = kept.emplace();
    const PlanZone& z = p_.zones[zi];
    const u32       R = p_.rule_zones;
    if (sees_all(z)) {
        out.add = valid_;
        return out;
    }
    out.add = always_;
    for (u32 y = 0; y < R; ++y)
        if (p_.sees[std::size_t(zi) * R + y] && !tied_[y].empty()) or_into(out.add, tied_[y]);
    if (baked_carried(z)) {
        const bool region_stock_bits = p_.regions == RegionPolicy::Stock || build_faults().regions_stock_bits;
        out.carried = true;
        out.keep = baked_rows_;
        or_into(out.keep, carried_lights_);
        or_into(out.keep, trailing_);
        if (region_stock_bits) or_into(out.keep, region_carried_);
        or_into(out.add, new_lights_);
        or_into(out.add, region_stock_bits ? region_new_ : region_all_);
        return out;
    }
    Words reach = unlocated_;
    for (u32 y = 0; y < R; ++y) {
        const bool sees = p_.sees[std::size_t(zi) * R + y] != 0;
        if ((sees || hides_room(p_, zi, y)) && !located_[y].empty()) or_into(reach, located_[y]);
        if (sees && p_.zones[y].kind == ZoneKind::Stock && p_.zones[y].geometry_as_carried) or_into(reach, unions_[y]);
    }
    if (z.kind == ZoneKind::Stock && z.mode == VisZoneMode::Baked && !build_faults().baked_edited_drops_union) or_into(reach, unions_[zi]);
    or_into(out.add, lights_elsewhere_);
    or_into(out.add, region_all_);
    for (u32 w = 0; w < words_; ++w) out.add[w] |= baked_rows_[w] & reach[w];
    return out;
}

void CellStrings::base(u32 zone, u64 source, Words& out) {
    const ZoneBase& b = zone_base(zone);
    if (!b.carried) {
        out = b.add;
        return;
    }
    out.assign(words_, 0u);
    relayout_(out.data(), &p_.baked.bits[std::size_t((p_.zones[zone].stock_first_cell + source) * p_.baked.string_words)]);
    for (u32 w = 0; w < words_; ++w) out[w] = (out[w] & b.keep[w]) | b.add[w];
}

void CellStrings::around(const std::vector<u32>& held_by, const std::vector<u32>& meets, Words& hidden, Words& shown) const {
    hidden.assign(words_, 0u);
    shown.assign(words_, 0u);
    for (u32 a : held_by)
        if (says_[a].hides_any) or_into(hidden, says_[a].hides);
    for (u32 a : meets) {
        for (u32 w = 0; w < words_; ++w) hidden[w] &= ~says_[a].keeps[w];
        if (says_[a].shows_any) or_into(shown, says_[a].shows);
    }
}

PieceCell piece_at(const PlanZone& z, u64 cell) noexcept {
    const PlanPiece& piece = *(std::ranges::upper_bound(z.pieces, cell, {}, &PlanPiece::first) - 1);
    const u64        local = cell - piece.first;
    const u32        x = static_cast<u32>(local % piece.dims.x), y = static_cast<u32>(local / piece.dims.x % piece.dims.y);
    return {&piece, source_cell(z.dims, piece.from, x, y, static_cast<u32>(local / piece.dims.x / piece.dims.y))};
}

PlanPiece whole_zone(const VisPlan& p, u32 zone) { return piece_of(p, zone, p.zones[zone].box, {0, 0, 0}, p.zones[zone].dims); }

void cut_cells(VisPlan& p, std::size_t room) { Cutter(p, room).run(); }

}  // namespace echo::visbuild
