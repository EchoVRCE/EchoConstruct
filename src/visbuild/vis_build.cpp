#include <echo/visbuild/vis_build.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <tuple>

#include "vis_cells.hpp"

namespace echo::visbuild {
namespace {

using codecs::VisibilityBox;
using codecs::VisibilityCategory;
using codecs::VisibilityResource;

BuildFaults g_faults;

constexpr f32 kMinHalf = 0.05f;
constexpr f32 kMaxHalf = 5.0e4f;
constexpr double kAdjacentSlack = 0.01;   // 5.4 row 4: boxes within 1 cm are adjacent

bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
bool finite(const VisibilityBox& b) {
    return finite(b.centre) && finite(b.half) && std::isfinite(b.rotation.x) && std::isfinite(b.rotation.y)
           && std::isfinite(b.rotation.z) && std::isfinite(b.rotation.w);
}
bool half_in_range(Vec3 h, f32 lo) {
    return h.x >= lo && h.y >= lo && h.z >= lo && h.x <= kMaxHalf && h.y <= kMaxHalf && h.z <= kMaxHalf;
}

VisibilityBox vis_box(const Obb& o) { return {o.pos, o.rot, o.half}; }
bool is_object_category(std::size_t k) {
    return k == codecs::kMeshCategory || k == codecs::kActorCategory || k == codecs::kStaticInstanceCategory;
}
template <class T>
Result<T> refusal(std::string code, Severity severity, std::string message) {
    return Result<T>(std::vector<Diagnostic>{Diagnostic{severity, std::move(code), std::move(message), "visbuild", std::nullopt}});
}
template <class T>
Result<T> all_visible_because(std::string why) { return refusal<T>("VIS.ALL_VISIBLE", Severity::Info, std::move(why)); }

bool same_categories(const Categories& a, const Categories& b) { return std::memcmp(a.data(), b.data(), sizeof(Categories)) == 0; }

u32 total_objects(const Categories& c) {
    u32 n = 0;
    for (const VisibilityCategory& k : c) n += k.count;
    return n;
}

// Per-cell strings of `per_cell` rows each (shadow lights or cascade rows), OR'd over every cell, row by row.
Words row_unions(const std::vector<u32>& strings, u64 per_cell, u32 words) {
    Words out(std::size_t(per_cell * words), 0u);
    if (out.empty()) return out;
    for (std::size_t w = 0; w < strings.size(); ++w) out[w % out.size()] |= strings[w];
    return out;
}

u64 cascades_per_cell(const VisibilityResource& v) {
    const u64 cells = v.cell_count();
    return cells == 0 || v.string_words == 0 ? 0 : v.cascade_bits.size() / v.string_words / cells;
}

// The carried cells a remap opens: every cell when open_every_cell, else each cell that listed a vacated row in its
// main string or any shadow or cascade string (codecs remap_visibility applies the same test).
std::vector<u64> opened_cells(const VisibilityResource& stock, const codecs::VisibilityRemap& remap) {
    std::vector<u64> out;
    const u64 cells = stock.cell_count();
    const u32 words = stock.string_words;
    const u64 lights = stock.shadow_lights, cascades = cascades_per_cell(stock);
    for (u64 cell = 0; cell < cells; ++cell) {
        bool opened = remap.open_every_cell;
        for (std::size_t i = 0; i < remap.vacated.size() && !opened; ++i) {
            const codecs::VisibilityObject& o = remap.vacated[i];
            if (o.category >= codecs::kVisibilityCategories || o.index >= stock.categories[o.category].count) continue;
            const u32 bit = stock.categories[o.category].offset + o.index;
            opened = get_bit(&stock.bits[std::size_t(cell * words)], bit);
            for (u64 l = 0; l < lights && !opened; ++l) opened = get_bit(&stock.shadow_bits[std::size_t((cell * lights + l) * words)], bit);
            for (u64 l = 0; l < cascades && !opened; ++l) opened = get_bit(&stock.cascade_bits[std::size_t((cell * cascades + l) * words)], bit);
        }
        if (opened) out.push_back(cell);
    }
    return out;
}

bool object_less(const BuildObject& a, const BuildObject& b) {
    const auto key = [](const BuildObject& o) {
        return std::make_tuple(o.category, o.index, static_cast<u64>(o.actor), static_cast<u8>(o.origin), o.dynamic, o.open,
                               o.stock_index.has_value(), o.stock_index.value_or(0));
    };
    if (key(a) != key(b)) return key(a) < key(b);
    return std::memcmp(&a.bounds, &b.bounds, sizeof(Obb)) < 0;
}

bool carried_bit(const VisPlan& p, u64 carried_cell, std::size_t category, u32 index) {
    const VisibilityCategory& c = p.baked.categories[category];
    if (index >= c.count) return true;   // a row the carried layer never had is open
    return get_bit(&p.baked.bits[std::size_t(carried_cell * p.baked.string_words)], c.offset + index);
}
bool union_bit(const VisPlan& p, const PlanZone& y, std::size_t category, u32 index) {
    const u64 n = grid_cells(p.baked.grids[y.stock_volume]);
    for (u64 c = 0; c < n; ++c) {
        if (carried_bit(p, y.stock_first_cell + c, category, index)) return true;
    }
    return false;
}

}  // namespace

void set_build_faults(const BuildFaults& faults) { g_faults = faults; }
const BuildFaults& build_faults() noexcept { return g_faults; }

std::string_view sees_source_name(SeesSource s) noexcept {
    switch (s) {
    case SeesSource::Self: return "Self";
    case SeesSource::Override: return "Override";
    case SeesSource::StockBits: return "StockBits";
    case SeesSource::Adjacent: return "Adjacent";
    case SeesSource::Default: return "Default";
    case SeesSource::Computed: return "Computed";
    }
    return "?";
}

codecs::VisibilityRemap identity_remap(const VisibilityResource& carried) {
    codecs::VisibilityRemap r;
    const u32 n = carried.categories[codecs::kStaticInstanceCategory].count;
    r.instance_source.reserve(n);
    for (u32 i = 0; i < n; ++i) r.instance_source.push_back(i);
    return r;
}

namespace {

constexpr u32 kSlabs = 6;

constexpr double kReportedOpening = 0.1;   // of the zones' volume

std::string last_drawn_zones(const VisPlan& plan) {
    std::string names;
    for (std::size_t z = plan.zones.size(), named = 0; z-- > 0 && named < 5;) {
        if (plan.zones[z].kind != ZoneKind::User) continue;
        names += (names.empty() ? "'" : ", '") + plan.zones[z].name + "'";
        ++named;
    }
    return names;
}

// Empty when the file has room for every zone and for the filler around them.
std::string too_many_zones(const VisPlan& plan, std::size_t volumes, const BuildOptions& opt) {
    const std::size_t most = opt.max_volumes - kSlabs - std::min(opt.cover.max_fill, opt.max_volumes / 8);
    if (volumes <= most) return {};
    return "the map has " + std::to_string(volumes) + " visibility zones and there is room for " + std::to_string(most) + ". Delete "
           + std::to_string(volumes - most) + " of them, for example " + last_drawn_zones(plan) + ". Until then no zone hides anything";
}

std::string no_room_around(const VisPlan& plan) {
    const std::string names = last_drawn_zones(plan);
    return "the space around the visibility zones would take more zones than fit"
           + (names.empty() ? std::string() : ". Delete some of yours or join them, for example " + names + ". Until then no zone hides anything");
}

void note_useless_hides(VisPlan& plan) {
    for (u32 a = 0; a < plan.rule_zones; ++a) {
        for (u32 b = 0; b < plan.rule_zones; ++b) {
            const std::size_t i = std::size_t(a) * plan.rule_zones + b;
            const PlanZone &  from = plan.zones[a], &to = plan.zones[b];
            if (plan.sees_source[i] != SeesSource::Override || plan.sees[i] != 0 || from.kind != ZoneKind::User || to.kind != ZoneKind::User) continue;
            if (contains(box_of(from.box), box_of(to.box), 0.0)) {
                plan.findings.push_back({"VIS.HIDE_INSIDE", Severity::Warning,
                                         "'" + to.name + "' lies inside '" + from.name + "', so hiding it there does nothing: players always see the zone they stand in.",
                                         {}, {from.id, to.id}});
                continue;
            }
            for (u32 c = 0; c < plan.rule_zones; ++c) {
                const PlanZone& around = plan.zones[c];
                if (c == a || around.kind != ZoneKind::User || plan.sees[std::size_t(c) * plan.rule_zones + b] == 0
                    || !contains(box_of(around.box), box_of(from.box), 0.0)) {
                    continue;
                }
                plan.findings.push_back({"VIS.HIDE_OVERRULED", Severity::Warning,
                                         "'" + from.name + "' hides '" + to.name + "', but it lies inside '" + around.name + "', which sees it, so nothing is hidden. Hide '"
                                             + to.name + "' from '" + around.name + "' too.",
                                         {}, {around.id, to.id}});
                break;
            }
        }
    }
}

}  // namespace

Result<VisPlan> plan_visibility(const BuildInputs& in, const BuildOptions& opt) {
    if (in.zones == nullptr) return all_visible_because<VisPlan>("no zone model");
    const bool stock_reshaped = std::ranges::any_of(in.zones->stock, [](const VisStockZoneEdit& e) { return e.deleted || e.box.has_value(); });
    const bool reach_as_stock = in.reach_as_stock && !stock_reshaped;
    VisPlan plan;
    plan.regions = reach_as_stock && in.regions_as_stock ? RegionPolicy::Stock : opt.regions;
    plan.exported = in.counts;
    if (in.stock != nullptr) {
        plan.baked = codecs::remap_visibility(*in.stock, in.remap);
        plan.vacated_cells = opened_cells(*in.stock, in.remap);
    }
    const VisibilityResource& baked = plan.baked;

    // 5.3 zone order: stock in carried order, user by id, fill, slabs.
    std::vector<VisStockZoneEdit> edits = in.zones->stock;
    std::sort(edits.begin(), edits.end(), [](const auto& a, const auto& b) { return a.volume < b.volume; });
    u64 carried_cell = 0;
    for (u32 v = 0; v < baked.volumes.size(); ++v) {
        const auto e = std::lower_bound(edits.begin(), edits.end(), v, [](const auto& x, u32 vol) { return x.volume < vol; });
        const VisStockZoneEdit* edit = e != edits.end() && e->volume == v ? &*e : nullptr;
        const u64 cells = grid_cells(baked.grids[v]);
        if (edit == nullptr || !edit->deleted) {
            PlanZone z;
            z.id = kVisStockZoneBit | v;
            z.kind = ZoneKind::Stock;
            z.mode = edit != nullptr ? edit->mode : VisZoneMode::Baked;
            if (in.foreign_world && z.mode == VisZoneMode::Baked) z.mode = VisZoneMode::Rules;
            z.geometry_as_carried = edit == nullptr || !edit->box.has_value();
            z.box = z.geometry_as_carried ? baked.volumes[v] : vis_box(*edit->box);
            if (!z.geometry_as_carried && (!finite(z.box) || !half_in_range(z.box.half, kMinHalf))) {
                return all_visible_because<VisPlan>("C2: stock zone " + std::to_string(v) + " has a non-finite box or a half outside [0.05, 5e4] m");
            }
            if (baked_carried(z)) z.dims = baked.grids[v];
            z.stock_volume = v;
            z.stock_first_cell = carried_cell;
            z.name = edit != nullptr && !edit->name.empty() ? edit->name : "Stock zone " + std::to_string(v);
            plan.zones.push_back(std::move(z));
        }
        carried_cell += cells;
    }
    std::vector<VisUserZone> users = in.zones->user;
    std::sort(users.begin(), users.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
    for (const VisUserZone& u : users) {
        PlanZone z;
        z.id = u.id;
        z.kind = ZoneKind::User;
        z.mode = u.mode;
        z.box = vis_box(u.box);
        z.name = u.name;
        if (u.mode == VisZoneMode::Baked || !finite(z.box) || !half_in_range(z.box.half, kMinHalf)) {
            return all_visible_because<VisPlan>("C2: user zone '" + u.name + "' is Baked or has a non-finite box or a half outside [0.05, 5e4] m");
        }
        plan.zones.push_back(std::move(z));
    }
    const u32 drawn = static_cast<u32>(plan.zones.size());
    std::vector<VisibilityBox> rule_boxes;
    for (const PlanZone& z : plan.zones) rule_boxes.push_back(z.box);
    std::vector<std::pair<VisZoneId, u32>> by_id;
    for (u32 i = 0; i < drawn; ++i) by_id.emplace_back(plan.zones[i].id, i);
    std::sort(by_id.begin(), by_id.end());
    const auto zone_index = [&](VisZoneId id) -> std::optional<u32> {
        const auto it = std::lower_bound(by_id.begin(), by_id.end(), std::make_pair(id, 0u));
        if (it == by_id.end() || it->first != id) return std::nullopt;
        return it->second;
    };

    // Among the level's own zones a user's zone gets no volume: the level's cells are cut along it and go on deciding.
    std::vector<bool> has_volume(drawn, true);
    if (!in.automatic) {
        for (u32 u = 0; u < drawn; ++u) {
            const PlanZone& z = plan.zones[u];
            if (z.kind != ZoneKind::User || z.mode != VisZoneMode::Rules) continue;
            has_volume[u] = std::none_of(plan.zones.begin(), plan.zones.end(), [&](const PlanZone& s) {
                return baked_carried(s) && boxes_meet(box_of(s.box), box_of(z.box), 0.0);
            });
        }
    }
    std::vector<VisibilityBox> filled_around;
    for (u32 z = 0; z < drawn; ++z)
        if (has_volume[z]) filled_around.push_back(plan.zones[z].box);
    if (const std::string refused = too_many_zones(plan, filled_around.size(), opt); !refused.empty()) return all_visible_because<VisPlan>(refused);

    plan.covered = opt.coverage && !reach_as_stock;
    const std::vector<WallPlane> planes = in.automatic ? wall_planes(in.walls) : std::vector<WallPlane>{};
    Coverage cover;
    u32 R = drawn;
    if (plan.covered) {
        CoverageSettings settings = opt.cover;
        settings.max_fill = std::min<u32>(settings.max_fill, opt.max_volumes - kSlabs - static_cast<u32>(filled_around.size()));
        Result<Coverage> built = build_coverage(filled_around, in.reachable, settings);
        if (!built.ok()) {
            const bool refused = std::ranges::any_of(built.diagnostics(), [](const Diagnostic& d) { return d.severity == Severity::Blocking; });
            if (!refused) return all_visible_because<VisPlan>(no_room_around(plan));
            return Result<VisPlan>(std::vector<Diagnostic>(built.diagnostics().begin(), built.diagnostics().end()));
        }
        cover = std::move(built.value());
        if (in.automatic) {
            SplitZones split = split_at_walls(cover.fill, planes, {.max_zones = opt.max_auto_zones});
            for (const VisibilityBox& box : split.zones) {
                PlanZone z;
                z.kind = ZoneKind::Fill;
                z.mode = VisZoneMode::Rules;
                z.box = box;
                z.name = "Automatic zone " + std::to_string(++R - drawn);
                plan.zones.push_back(std::move(z));
                rule_boxes.push_back(box);
            }
            cover.fill = std::move(split.left);
        }
        for (std::size_t i = 0; i < cover.fill.size(); ++i) {
            PlanZone z;
            z.kind = ZoneKind::Fill;
            z.mode = VisZoneMode::AllVisible;
            z.box = cover.fill[i];
            z.name = "Fill " + std::to_string(i);
            plan.zones.push_back(std::move(z));
        }
        for (std::size_t i = 0; i < cover.slabs.size(); ++i) {
            PlanZone z;
            z.kind = ZoneKind::Slab;
            z.mode = VisZoneMode::AllVisible;
            z.box = cover.slabs[i];
            z.name = "Slab " + std::to_string(i);
            plan.zones.push_back(std::move(z));
        }
    }
    plan.rule_zones = R;
    std::vector<Box> boxes;
    for (const PlanZone& z : plan.zones) boxes.push_back(box_of(z.box));
    // 5.8 counts: max(carried, exported) for 0, 1, 2, 4, 6, grown to every listed object; cat 3 = carried + 1.
    std::vector<BuildObject> objects = in.objects;
    std::sort(objects.begin(), objects.end(), object_less);
    Categories& cat = plan.categories;
    for (std::size_t k = 0; k < cat.size(); ++k) cat[k].count = baked.categories[k].count;
    cat[codecs::kMeshCategory].count = std::max(cat[codecs::kMeshCategory].count, in.counts.mesh_rows.value_or(0));
    cat[codecs::kLightCategory].count = std::max(cat[codecs::kLightCategory].count, in.counts.light_rows.value_or(0));
    cat[codecs::kVolumeLightCategory].count = std::max(cat[codecs::kVolumeLightCategory].count, in.counts.volume_rows.value_or(0));
    cat[codecs::kActorCategory].count = std::max(cat[codecs::kActorCategory].count, in.counts.actors);
    cat[codecs::kStaticInstanceCategory].count = std::max(cat[codecs::kStaticInstanceCategory].count, in.counts.static_instances.value_or(0));
    for (const BuildObject& o : objects) {
        if (!is_object_category(o.category)) {
            return all_visible_because<VisPlan>("C1: object of category " + std::to_string(o.category) + " (only 0, 4 and 6 are objects)");
        }
        cat[o.category].count = std::max(cat[o.category].count, o.index + 1);
    }
    if (plan.regions == RegionPolicy::AllOnesWithCatchAll && !g_faults.no_catchall_region) ++cat[codecs::kRegionCategory].count;
    u64 rows = 0;
    for (const VisibilityCategory& c : cat) rows += c.count;
    // Each row gets a plan object and a bit in every string; a runaway index would exhaust memory before encode's cap.
    if (rows > opt.max_bytes * 8) {
        return all_visible_because<VisPlan>("C2: " + std::to_string(rows) + " object rows cannot fit one string within max_bytes");
    }
    u32 next = 0;
    for (VisibilityCategory& c : cat) {
        c.offset = next;
        next += c.count;
    }
    // With no cells (coverage off and no carried volumes) no string is written, so the carried file's word count
    // stands (S2); remap_visibility would have grown it.
    const bool no_cells = plan.zones.empty() && same_categories(cat, baked.categories);
    plan.string_words = no_cells && in.stock != nullptr ? in.stock->string_words : std::max(baked.string_words, (next + 31) / 32);
    plan.shadow_lights = baked.shadow_lights;

    // 5.5 rule resolution, with every category 0/4/6 row given an object (an unlisted row is a carried row with
    // no known bounds, or an exported row the carried layer never had).
    std::vector<VisObjectRule> rules(in.rules.begin(), in.rules.end());
    std::stable_sort(rules.begin(), rules.end(), [](const auto& a, const auto& b) { return a.actor < b.actor; });
    const auto rule_of = [&](ActorNameHash actor) -> const VisObjectRule* {
        if (actor == ActorNameHash{}) return nullptr;
        const auto it = std::lower_bound(rules.begin(), rules.end(), actor, [](const auto& r, ActorNameHash a) { return r.actor < a; });
        return it != rules.end() && it->actor == actor ? &*it : nullptr;
    };
    Box reach{};
    {
        const f32 m = opt.cover.margin;
        const Aabb& roam = in.roam ? *in.roam : in.reachable;
        const Vec3 lo{roam.lo.x - m, roam.lo.y - m, roam.lo.z - m};
        const Vec3 hi{roam.hi.x + m, roam.hi.y + m, roam.hi.z + m};
        reach = box_of({(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2}, {}, {(hi.x - lo.x) / 2, (hi.y - lo.y) / 2, (hi.z - lo.z) / 2});
    }
    const auto finding = [&](std::string code, Severity s, std::string text, ActorNameHash actor, std::vector<VisZoneId> zones) {
        Finding f{std::move(code), s, std::move(text), {}, std::move(zones)};
        if (actor != ActorNameHash{}) f.actors.push_back(actor);
        plan.findings.push_back(std::move(f));
    };
    const auto resolve = [&](const BuildObject& o, std::vector<u32>& tie) -> Resolved {
        const VisObjectRule* rule = rule_of(o.actor);
        const bool in_carried = o.index < baked.categories[o.category].count;
        if (o.open && !opt.open_as_baked) {
            if (rule != nullptr && rule->kind == VisRuleKind::Zones) {
                finding("VIS.RULE_IGNORED", Severity::Info, "the actor's rows cannot be placed, so it stays always visible", o.actor, rule->zones);
            }
            return Resolved::Always;
        }
        if (rule != nullptr && rule->kind == VisRuleKind::Always) return Resolved::Always;
        if (rule != nullptr && rule->kind == VisRuleKind::Zones) {
            if (g_faults.tie_ignored) return Resolved::Always;
            for (VisZoneId id : rule->zones) {
                if (const auto z = zone_index(id)) tie.push_back(*z);
            }
            std::sort(tie.begin(), tie.end());
            tie.erase(std::unique(tie.begin(), tie.end()), tie.end());
            if (tie.empty() && !g_faults.dangling_tie_hides) {
                finding("VIS.TIE_DANGLING", Severity::Info, "every zone the actor is tied to is gone, so it is always visible", o.actor, rule->zones);
                return Resolved::Always;
            }
            if (o.dynamic) {
                std::vector<VisibilityBox> tied;
                for (u32 z : tie) tied.push_back(plan.zones[z].box);
                const Aabb area{{f32(reach.c.x - reach.half[0]), f32(reach.c.y - reach.half[1]), f32(reach.c.z - reach.half[2])},
                                {f32(reach.c.x + reach.half[0]), f32(reach.c.y + reach.half[1]), f32(reach.c.z + reach.half[2])}};
                if (!box_inside_union(area, tied)) {
                    finding("VIS.DYNAMIC_ESCAPES", Severity::Warning, "a moving actor is tied to zones that do not hold everywhere it can go", o.actor, rule->zones);
                }
            }
            return Resolved::Zones;
        }
        if (!in_carried) return Resolved::Always;
        if (o.dynamic && !reach_as_stock && !opt.dynamic_auto_baked && !g_faults.dynamic_baked) return Resolved::Always;
        const bool proven = (o.origin == ObjectOrigin::Stock || (o.origin == ObjectOrigin::Added && g_faults.custom_baked))
                            && !in.remap.open_every_cell;
        if (!proven) return Resolved::Always;
        if (in.foreign_world && o.category == codecs::kMeshCategory) return Resolved::Always;
        return Resolved::Baked;
    };

    // Automatic culling hides an object only by the zones it stands in, so all of it must stand in them.
    const auto place_automatically = [&](PlanObject& po, const Box& b) {
        const BuildObject& o = po.obj;
        const bool held = o.still && !po.located.empty()
                          && std::none_of(boxes.begin() + R, boxes.end(), [&](const Box& open) { return boxes_meet(open, b, 0.0); });
        if (po.rule == Resolved::Baked && !held) po.located.clear();
        if (!held || rule_of(o.actor) != nullptr || o.origin != ObjectOrigin::Added || o.dynamic || o.open) return;
        // The walls of a stock level are not read, so an object in one of its zones stays visible.
        if (std::any_of(po.located.begin(), po.located.end(), [&](u32 z) { return plan.zones[z].kind == ZoneKind::Stock; })) return;
        po.rule = Resolved::Zones;
        po.tie = po.located;
    };

    // A still object without the margin of its bounds, and a hair less: standing on a zone's floor is standing in the zone.
    const auto as_drawn = [](const BuildObject& o) {
        Box b = box_of(o.bounds);
        if (!o.still || o.bounds_margin <= 0) return b;
        for (double& half : b.half) half = std::max(0.0, half - o.bounds_margin - 0.005);
        set_extent(b);
        return b;
    };

    const auto held_by = [&](const Box& b, const std::vector<u32>& zones) {
        std::vector<VisibilityBox> around;
        for (u32 z : zones) around.push_back(plan.zones[z].box);
        const D3 lo = b.c - b.extent, hi = b.c + b.extent;
        return box_inside_union({{f32(lo.x), f32(lo.y), f32(lo.z)}, {f32(hi.x), f32(hi.y), f32(hi.z)}}, around);
    };
    const auto rooms_of = [&](const PlanObject& po, const Box& b) {
        std::vector<u32> rooms;
        if (!po.obj.still || po.obj.open || po.obj.dynamic || rule_of(po.obj.actor) != nullptr) return rooms;
        std::ranges::copy_if(po.located, std::back_inserter(rooms), [&](u32 z) { return plan.zones[z].kind == ZoneKind::User; });
        if (!rooms.empty() && !held_by(b, rooms)) rooms.clear();
        return rooms;
    };
    const bool hides_stock = std::ranges::any_of(in.zones->sees, [](const VisSeesOverride& s) { return s.state == VisSees::Hide && (s.to & kVisStockZoneBit) != 0; });

    std::size_t listed = 0;
    for (std::size_t k : {codecs::kMeshCategory, codecs::kActorCategory, codecs::kStaticInstanceCategory}) {
        for (u32 index = 0; index < cat[k].count; ++index) {
            const bool any = listed < objects.size() && objects[listed].category == k && objects[listed].index == index;
            if (!any) {
                PlanObject po;
                po.obj.category = static_cast<u8>(k);
                po.obj.index = index;
                const bool in_carried = index < baked.categories[k].count;
                po.obj.origin = in_carried ? ObjectOrigin::Stock : ObjectOrigin::Added;
                if (in_carried) po.obj.stock_index = index;
                po.rule = resolve(po.obj, po.tie);
                plan.objects.push_back(std::move(po));
                continue;
            }
            for (; listed < objects.size() && objects[listed].category == k && objects[listed].index == index; ++listed) {
                PlanObject po;
                po.obj = objects[listed];
                po.rule = resolve(po.obj, po.tie);
                const Box b = box_of(po.obj.bounds);
                const Box tight = as_drawn(po.obj);
                for (u32 z = 0; z < R; ++z) {
                    if (!boxes_meet(boxes[z], plan.zones[z].kind == ZoneKind::User ? tight : b, 0.0)) continue;
                    po.located.push_back(z);
                    if (contains(boxes[z], b.c)) po.centre_in.push_back(z);
                }
                if (in.automatic) place_automatically(po, b);
                po.rooms = rooms_of(po, tight);
                po.sticks_out = hides_stock && !held_by(tight, po.located);
                plan.objects.push_back(std::move(po));
            }
        }
    }

    // 5.4 sees, first match wins.
    std::vector<u8> overrides(std::size_t(R) * R, 0);
    for (const VisSeesOverride& s : in.zones->sees) {
        const auto from = zone_index(s.from), to = zone_index(s.to);
        if (from && to && *from != *to) overrides[std::size_t(*from) * R + *to] = static_cast<u8>(s.state);
    }
    const auto stock_evidence = [&](u32 z) { return !in.foreign_world && plan.zones[z].kind == ZoneKind::Stock && plan.zones[z].geometry_as_carried; };
    std::vector<Words> unions(R), centred(R);
    for (u32 z = 0; z < R; ++z) {
        if (!stock_evidence(z)) continue;
        unions[z] = carried_union(baked, plan.zones[z].stock_volume, plan.zones[z].stock_first_cell);
    }
    for (const PlanObject& o : plan.objects) {
        if (o.rule != Resolved::Baked) continue;
        for (u32 z : o.centre_in) {
            if (!stock_evidence(z)) continue;
            if (centred[z].empty()) centred[z].assign(baked.string_words, 0u);
            set_bit(centred[z], baked.categories[o.obj.category].offset + o.obj.index);
        }
    }
    const std::vector<u8> computed = in.automatic ? compute_sees(rule_boxes, in.walls, planes) : std::vector<u8>{};
    plan.sees.assign(std::size_t(R) * R, 0);
    plan.sees_source.assign(std::size_t(R) * R, SeesSource::Default);
    for (u32 a = 0; a < R; ++a) {
        for (u32 b = 0; b < R; ++b) {
            const std::size_t i = std::size_t(a) * R + b;
            bool see = true;
            SeesSource source = SeesSource::Default;
            const bool stockbits = stock_evidence(a) && stock_evidence(b) && !centred[b].empty();
            const bool adjacent = a != b && boxes_meet(boxes[a], boxes[b], kAdjacentSlack);
            const auto stock_says = [&] {
                bool listed_any = false;
                for (u32 w = 0; w < baked.string_words && !listed_any; ++w) listed_any = (unions[a][w] & centred[b][w]) != 0;
                return listed_any != g_faults.stockbits_inverted;
            };
            if (a == b) source = SeesSource::Self;
            else if (overrides[i] != 0) {
                source = SeesSource::Override;
                see = overrides[i] == static_cast<u8>(VisSees::See);
            } else if (g_faults.adjacent_overrides_stockbits && adjacent) source = SeesSource::Adjacent;
            else if (stockbits) {
                source = SeesSource::StockBits;
                see = stock_says();
            } else if (!computed.empty() && computed[i] == 0) {
                source = SeesSource::Computed;
                see = false;
            } else if (adjacent) source = SeesSource::Adjacent;
            else see = !g_faults.sees_default_hidden;
            plan.sees[i] = see ? 1 : 0;
            plan.sees_source[i] = source;
        }
    }

    for (u32 z = 0; z < plan.zones.size(); ++z)
        if (z >= drawn || has_volume[z]) plan.zones[z].pieces.push_back(whole_zone(plan, z));
    std::size_t volumes = 0;
    for (const PlanZone& z : plan.zones) volumes += z.pieces.size();
    cut_cells(plan, std::min<std::size_t>(opt.max_cuts, opt.max_volumes - std::min<std::size_t>(volumes, opt.max_volumes)));
    u64 first = 0;
    for (PlanZone& z : plan.zones) {
        z.first_cell = first;
        for (PlanPiece& piece : z.pieces) {
            piece.first = z.cells;
            z.cells += grid_cells(piece.dims);
        }
        first += z.cells;
    }
    note_useless_hides(plan);

    u32 stock_zones = 0;
    for (const PlanZone& z : plan.zones) stock_zones += z.kind == ZoneKind::Stock;
    const double opened = cover.zone_union_volume > 0 ? cover.zone_volume_overlapped / cover.zone_union_volume : 0.0;
    if (opened > kReportedOpening)
        finding("VIS.FILL_OPENS", Severity::Warning,
                "In about " + std::to_string(std::lround(100 * opened))
                    + "% of the level's space everything is drawn, because objects were added, moved or removed and the zones here lie at too many angles to fill the space between them exactly. Nothing goes missing. Check the frame rate, on the headset too.",
                ActorNameHash{}, {});
    char share[32];
    std::snprintf(share, sizeof share, "%.1f%%", 100 * opened);
    finding("VIS.BUILT", Severity::Info,
            std::to_string(stock_zones) + " stock zones, " + std::to_string(drawn - stock_zones) + " user zones, " + std::to_string(R - drawn) + " automatic zones, " + std::to_string(cover.fill.size())
                + " fill boxes at fill_min " + std::to_string(cover.fill_min_used) + " m; " + share + " of zone volume lost to fill",
            ActorNameHash{}, {});
    return plan;
}

bool zones_adjacent(const Obb& a, const Obb& b) noexcept {
    return boxes_meet(box_of(a.pos, a.rot, a.half), box_of(b.pos, b.rot, b.half), kAdjacentSlack);
}

bool decide(const VisPlan& p, u32 zone, u64 cell_in_zone, u32 object) noexcept {
    const PlanZone& z = p.zones[zone];
    const PlanObject& o = p.objects[object];
    const PieceCell at = piece_at(z, cell_in_zone);
    if (std::ranges::any_of(at.piece->meets, [&](u32 a) { return zone_shows(p, a, o); })) return true;
    const bool kept = std::ranges::any_of(at.piece->meets, [&](u32 a) { return zone_keeps(p, a, o); });
    if (!kept && std::ranges::any_of(at.piece->held_by, [&](u32 a) { return zone_hides(p, a, o); })) return false;
    if (sees_all(z) || o.rule == Resolved::Always) return true;
    const auto sees = [&](u32 y) { return p.sees[std::size_t(zone) * p.rule_zones + y] != 0; };
    if (o.rule == Resolved::Zones) return std::any_of(o.tie.begin(), o.tie.end(), sees);
    const std::size_t k = o.obj.category;
    const u32 index = o.obj.index;
    if (baked_carried(z)) return carried_bit(p, z.stock_first_cell + at.source, k, index);
    if (z.kind == ZoneKind::Stock && z.mode == VisZoneMode::Baked && !g_faults.baked_edited_drops_union && union_bit(p, z, k, index)) return true;
    if ((o.located.empty() || o.obj.dynamic || o.sticks_out) && !g_faults.rules_ignores_unlocated) return true;
    if (std::ranges::any_of(o.located, [&](u32 y) { return sees(y) || hides_room(p, zone, y); })) return true;
    for (u32 y = 0; y < p.rule_zones; ++y) {
        const PlanZone& yz = p.zones[y];
        if (sees(y) && yz.kind == ZoneKind::Stock && yz.geometry_as_carried && union_bit(p, yz, k, index)) return true;
    }
    return false;
}

bool decide_row(const VisPlan& p, u32 zone, u64 cell_in_zone, std::size_t category, u32 index) noexcept {
    const PlanZone& z = p.zones[zone];
    if (is_object_category(category)) {
        const auto lo = std::lower_bound(p.objects.begin(), p.objects.end(), std::make_pair(category, index), [](const PlanObject& o, auto key) {
            return std::make_pair(std::size_t(o.obj.category), o.obj.index) < key;
        });
        bool any = false;
        for (auto it = lo; it != p.objects.end() && it->obj.category == category && it->obj.index == index; ++it) {
            if (decide(p, zone, cell_in_zone, static_cast<u32>(it - p.objects.begin()))) return true;
            any = true;
        }
        return !any;
    }
    if (sees_all(z)) return true;
    const bool carried_cell = baked_carried(z);
    if (category == codecs::kRegionCategory) {
        const bool stock_bits = p.regions == RegionPolicy::Stock || g_faults.regions_stock_bits;
        return !(stock_bits && carried_cell) || carried_bit(p, z.stock_first_cell + piece_at(z, cell_in_zone).source, category, index);
    }
    if (carried_cell) return carried_bit(p, z.stock_first_cell + piece_at(z, cell_in_zone).source, category, index);
    return category == 5 || !g_faults.light_closed_nonbaked;
}

namespace {

u64 encoded_bytes(u64 cells, u32 words, u64 shadow_lights, u64 cascades, u64 volumes, u64 regions, u64 cascade_rows) {
    return 7 * 4 + 4 * words * cells * (1 + shadow_lights + cascades) + volumes * (sizeof(codecs::VisibilityGrid) + sizeof(VisibilityBox))
           + regions * sizeof(VisibilityBox) + cascade_rows * sizeof(codecs::VisibilityGrid) + sizeof(Categories) + 8;
}

std::string caps_exceeded(const BuildOptions& opt, u64 cells, u64 volumes, u64 regions, u64 bytes) {
    if (cells > opt.max_cells) return "C2: " + std::to_string(cells) + " cells exceed max_cells " + std::to_string(opt.max_cells);
    if (volumes > opt.max_volumes) return "C2: " + std::to_string(volumes) + " volumes exceed max_volumes " + std::to_string(opt.max_volumes);
    if (regions > opt.max_regions) return "C2: " + std::to_string(regions) + " regions exceed max_regions " + std::to_string(opt.max_regions);
    if (bytes > opt.max_bytes) return "C2: " + std::to_string(bytes) + " bytes exceed max_bytes " + std::to_string(opt.max_bytes);
    return {};
}

bool same_box(const VisibilityBox& a, const VisibilityBox& b) { return std::memcmp(&a, &b, sizeof a) == 0; }

template <class T>
bool same_rows(const std::vector<T>& a, const std::vector<T>& b) {
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(T)) == 0);
}

// Deterministic points for C3: the corners of every non-slab volume 1 cm outside and inside, seeded points in their
// AABB, and points near the far bound in every direction.
// visibility_cells_at(res, p) is non-empty: the codec's float test, first hit wins, with a bounding-sphere reject
// that is conservative by a margin far above float error.
bool in_some_cell(const VisibilityResource& res, Vec3 p) {
    for (std::size_t i = 0; i < res.volumes.size(); ++i) {
        const VisibilityBox& b = res.volumes[i];
        const codecs::VisibilityGrid& g = res.grids[i];
        if (g.x == 0 || g.y == 0 || g.z == 0) continue;
        const double dx = double(p.x) - b.centre.x, dy = double(p.y) - b.centre.y, dz = double(p.z) - b.centre.z;
        const double r = std::sqrt(double(b.half.x) * b.half.x + double(b.half.y) * b.half.y + double(b.half.z) * b.half.z) * 1.001 + 1e-3;
        if (dx * dx + dy * dy + dz * dz > r * r) continue;
        const Quat q{-b.rotation.x, -b.rotation.y, -b.rotation.z, b.rotation.w};
        const Vec3 v{p.x - b.centre.x, p.y - b.centre.y, p.z - b.centre.z};
        const Vec3 t{2.f * (q.y * v.z - q.z * v.y), 2.f * (q.z * v.x - q.x * v.z), 2.f * (q.x * v.y - q.y * v.x)};
        const Vec3 c{q.y * t.z - q.z * t.y, q.z * t.x - q.x * t.z, q.x * t.y - q.y * t.x};
        const Vec3 local{v.x + q.w * t.x + c.x, v.y + q.w * t.y + c.y, v.z + q.w * t.z + c.z};
        if (std::fabs(local.x) <= b.half.x && std::fabs(local.y) <= b.half.y && std::fabs(local.z) <= b.half.z) return true;
    }
    return false;
}

std::vector<const PlanZone*> zone_of_volumes(const VisPlan& p) {
    std::vector<const PlanZone*> out;
    for (const PlanZone& z : p.zones) out.insert(out.end(), z.pieces.size(), &z);
    return out;
}

std::vector<Vec3> coverage_probes(const VisPlan& p, const VisibilityResource& res, f32 far) {
    std::vector<Vec3> points;
    const std::vector<const PlanZone*> zone_of = zone_of_volumes(p);
    D3 lo{1e300, 1e300, 1e300}, hi{-1e300, -1e300, -1e300};
    for (std::size_t i = 0; i < res.volumes.size(); ++i) {
        if (zone_of[i]->kind == ZoneKind::Slab) continue;
        const Box b = box_of(res.volumes[i]);
        lo = {std::min(lo.x, b.c.x - b.extent.x), std::min(lo.y, b.c.y - b.extent.y), std::min(lo.z, b.c.z - b.extent.z)};
        hi = {std::max(hi.x, b.c.x + b.extent.x), std::max(hi.y, b.c.y + b.extent.y), std::max(hi.z, b.c.z + b.extent.z)};
        for (int corner = 0; corner < 8; ++corner) {
            for (double push : {0.01, -0.01}) {
                D3 q = b.c;
                for (int a = 0; a < 3; ++a) {
                    const double sign = (corner >> a & 1) ? 1.0 : -1.0;
                    q = q + b.axis[a] * (sign * (b.half[a] + push));
                }
                points.push_back({f32(q.x), f32(q.y), f32(q.z)});
            }
        }
    }
    if (lo.x <= hi.x) {
        std::mt19937 rng(0x5eed);
        const auto unit = [&] { return double(rng()) / 4294967296.0; };
        for (int i = 0; i < 4096; ++i) {
            points.push_back({f32(lo.x + unit() * (hi.x - lo.x)), f32(lo.y + unit() * (hi.y - lo.y)), f32(lo.z + unit() * (hi.z - lo.z))});
        }
    }
    const double golden = 3.14159265358979323846 * (3.0 - std::sqrt(5.0));
    for (int i = 0; i < 64; ++i) {
        const double y = 1.0 - (i + 0.5) / 32.0, r = std::sqrt(1.0 - y * y), t = golden * i;
        const double d = 0.9 * far;
        points.push_back({f32(r * std::cos(t) * d), f32(y * d), f32(r * std::sin(t) * d)});
    }
    return points;
}

}  // namespace

std::string self_check(const VisPlan& p, const BuildOptions& opt, const VisibilityResource& res) {
    // C1: layout.
    const u32 total = total_objects(res.categories);
    u32 next = 0;
    for (std::size_t k = 0; k < res.categories.size(); ++k) {
        if (res.categories[k].offset != next || res.categories[k].count != p.categories[k].count) return "C1: category " + std::to_string(k) + " offset or count is off the plan's cumulative layout";
        next += res.categories[k].count;
    }
    const auto at_least = [&](std::size_t k, std::optional<u32> n) { return !n || res.categories[k].count >= *n; };
    if (res.categories[codecs::kActorCategory].count < p.exported.actors || !at_least(codecs::kLightCategory, p.exported.light_rows)
        || !at_least(codecs::kStaticInstanceCategory, p.exported.static_instances) || !at_least(codecs::kMeshCategory, p.exported.mesh_rows)
        || !at_least(codecs::kVolumeLightCategory, p.exported.volume_rows)) {
        return "C1: a category holds fewer rows than the export";
    }
    for (const PlanObject& o : p.objects) {
        if (o.obj.index >= res.categories[o.obj.category].count) return "C1: object row past its category";
    }
    const std::vector<const PlanZone*> zone_of = zone_of_volumes(p);
    const u64 cells = res.cell_count();
    const u64 cascades = res.cascade_rows.empty() ? 0 : cascades_per_cell(p.baked);
    const bool words_short = res.string_words < (total + 31) / 32 && (cells != 0 || !same_categories(res.categories, p.baked.categories));
    if (res.string_words != p.string_words || words_short || res.shadow_lights != p.shadow_lights
        || res.grids.size() != res.volumes.size() || res.volumes.size() != zone_of.size() || res.bits.size() != cells * res.string_words
        || res.shadow_bits.size() != cells * res.shadow_lights * res.string_words || res.cascade_bits.size() != cells * cascades * res.string_words) {
        return "C1: string words or table sizes disagree with the cell count";
    }

    // C2: boxes and caps.
    // Production plans always add the catch-all, so its absence means a dropped region, not a carried layout.
    const bool catch_all_required = (p.regions == RegionPolicy::AllOnesWithCatchAll && !g_faults.catch_all_only_when_grown)
                                    || p.categories[codecs::kRegionCategory].count > p.baked.categories[codecs::kRegionCategory].count;
    for (std::size_t i = 0; i < res.volumes.size(); ++i) {
        const ZoneKind kind = zone_of[i]->kind;
        const bool     sliver = kind == ZoneKind::Fill || zone_of[i]->pieces.size() > 1;
        if (!finite(res.volumes[i])) return "C2: volume " + std::to_string(i) + " is not finite";
        // Slabs reach the far bound; fill and cut pieces can be thin slivers, so only their upper bound holds.
        if (kind != ZoneKind::Slab && !half_in_range(res.volumes[i].half, sliver ? 0.f : kMinHalf)) {
            return "C2: volume " + std::to_string(i) + " has a half outside [0.05, 5e4] m";
        }
    }
    for (std::size_t i = 0; i < res.regions.size(); ++i) {
        if (!finite(res.regions[i])) return "C2: region " + std::to_string(i) + " is not finite";
    }
    const std::string caps = caps_exceeded(opt, cells, res.volumes.size(), res.regions.size(),
                                           encoded_bytes(cells, res.string_words, res.shadow_lights, cascades, res.volumes.size(), res.regions.size(), res.cascade_rows.size()));
    if (!caps.empty()) return caps;

    // C3: coverage.
    if (p.covered) {
        for (const Vec3& q : coverage_probes(p, res, opt.cover.far)) {
            if (!in_some_cell(res, q)) {
                char at[96];
                std::snprintf(at, sizeof at, "C3: (%.2f, %.2f, %.2f) lies in no cell", q.x, q.y, q.z);
                return at;
            }
        }
    }

    // C4: never-hide invariants.
    const u32 W = res.string_words;
    const VisibilityCategory regions = res.categories[codecs::kRegionCategory];
    if (catch_all_required) {
        if (std::none_of(res.regions.begin(), res.regions.end(), [](const auto& r) { return same_box(r, codecs::catch_all_region()); })) {
            return "C4: the catch-all region is missing";
        }
        if (regions.count != res.regions.size()) return "C4: category 3 does not count every region";
    }
    const u32 mask_words = std::max(W, (total + 31) / 32);   // strings may hold 0 words when there are no cells
    Words must_one(mask_words, 0u);
    for (const PlanObject& o : p.objects) {
        if (o.rule == Resolved::Always) set_bit(must_one, res.categories[o.obj.category].offset + o.obj.index);
    }
    if (p.regions == RegionPolicy::AllOnesWithCatchAll) {
        for (u32 i = 0; i < regions.count; ++i) set_bit(must_one, regions.offset + i);
    }
    const CellStrings strings(p);
    Words hidden, shown;
    for (const auto& [category, index] : strings.shared_rows()) {
        const u32 bit = res.categories[category].offset + index;
        must_one[bit / 32] &= ~(1u << (bit % 32));
    }
    const auto lacks = [&](u64 cell, const Words& must) {
        const u32* s = &res.bits[std::size_t(cell * W)];
        for (u32 w = 0; w < W; ++w)
            if (const u32 asked = must[w] & ~hidden[w]; (s[w] & asked) != asked) return true;
        return false;
    };
    for (u32 zi = 0; zi < p.zones.size(); ++zi) {
        const PlanZone& z = p.zones[zi];
        const bool carried = baked_carried(z);
        Words opened(mask_words, 0u);
        if (carried) {
            for (u32 bit = 0; bit < total; ++bit) set_bit(opened, bit);
            if (p.regions == RegionPolicy::Stock) {
                for (u32 i = 0; i < regions.count; ++i) opened[(regions.offset + i) / 32] &= ~(1u << ((regions.offset + i) % 32));
            }
            for (const PlanObject& o : p.objects) {
                const u32 bit = res.categories[o.obj.category].offset + o.obj.index;
                if (o.rule == Resolved::Zones || (o.rule == Resolved::Baked && zone_hides(p, zi, o))) opened[bit / 32] &= ~(1u << (bit % 32));
            }
        }
        for (const PlanPiece& piece : z.pieces) {
            strings.around(piece.held_by, piece.meets, hidden, shown);
            for (u64 c = piece.first; c < piece.first + grid_cells(piece.dims); ++c) {
                const std::string cell = "C4: cell " + std::to_string(z.first_cell + c);
                if (lacks(z.first_cell + c, must_one)) return cell + " hides an always-visible object or a region";
                if (carried && std::binary_search(p.vacated_cells.begin(), p.vacated_cells.end(), z.stock_first_cell + piece_at(z, c).source)
                    && lacks(z.first_cell + c, opened)) {
                    return cell + " listed a vacated row but is not all visible";
                }
            }
        }
    }

    // C5: round trip.
    const Result<VisibilityResource> back = codecs::decode_visibility_resource(codecs::encode_visibility_resource(res));
    if (!back.has_value()) return "C5: the encoded PVS does not decode";
    const VisibilityResource& b = back.value();
    if (!same_rows(b.bits, res.bits) || !same_rows(b.grids, res.grids) || !same_rows(b.volumes, res.volumes) || !same_rows(b.regions, res.regions)
        || !same_rows(b.shadow_bits, res.shadow_bits) || !same_rows(b.cascade_bits, res.cascade_bits) || !same_rows(b.cascade_rows, res.cascade_rows)
        || std::memcmp(&b.categories, &res.categories, sizeof(Categories)) != 0 || b.string_words != res.string_words || b.shadow_lights != res.shadow_lights) {
        return "C5: decode(encode(pvs)) differs from the PVS";
    }
    return {};
}

Result<VisibilityResource> encode_plan(const VisPlan& p, const BuildOptions& opt) {
    const VisibilityResource& bk = p.baked;
    const u32 W = p.string_words, Wb = bk.string_words;
    const u64 L = p.shadow_lights, C = cascades_per_cell(bk);
    u64 cells = 0;
    u64 volumes = 0;
    for (const PlanZone& z : p.zones) {
        cells += z.cells;
        volumes += z.pieces.size();
    }
    const bool catch_all = p.categories[codecs::kRegionCategory].count > bk.categories[codecs::kRegionCategory].count;
    const u64 regions = bk.regions.size() + (catch_all ? 1 : 0);
    // The byte cap guards the allocation below, so it holds even when the self-check is skipped.
    const u64 bytes = encoded_bytes(cells, W, L, C, volumes, regions, bk.cascade_rows.size());
    if (bytes > opt.max_bytes) {
        return all_visible_because<VisibilityResource>("self-check C2: " + std::to_string(bytes) + " bytes exceed max_bytes " + std::to_string(opt.max_bytes));
    }

    const Categories& cat = p.categories;
    const u32 total = total_objects(cat);
    const Relayout relayout(bk.categories, cat, Wb, W);
    const u32 mask_words = std::max(W, (total + 31) / 32);   // strings may hold 0 words when there are no cells
    Words casters(mask_words, 0u);
    for (const PlanObject& o : p.objects)
        if (o.rule != Resolved::Baked) set_bit(casters, cat[o.obj.category].offset + o.obj.index);

    // Shadow and cascade rows outside Baked cells: each row's union over the carried cells plus every non-Baked caster.
    const auto elsewhere_rows = [&](const std::vector<u32>& strings, u64 per_cell) {
        Words out(std::size_t(per_cell * W), 0u);
        if (g_faults.shadow_zero_nonbaked) return out;
        const Words u = row_unions(strings, per_cell, Wb);
        for (u64 l = 0; l < per_cell; ++l) {
            relayout(&out[std::size_t(l * W)], &u[std::size_t(l * Wb)]);
            for (u32 w = 0; w < W; ++w) out[std::size_t(l * W + w)] |= casters[w];
        }
        return out;
    };
    const Words shadow_elsewhere = elsewhere_rows(bk.shadow_bits, L);
    const Words cascade_elsewhere = elsewhere_rows(bk.cascade_bits, C);

    VisibilityResource res;
    res.categories = cat;
    res.string_words = W;
    res.shadow_lights = p.shadow_lights;
    res.cascade_rows = bk.cascade_rows;
    res.regions = bk.regions;
    if (catch_all) res.regions.push_back(codecs::catch_all_region());
    res.bits.assign(std::size_t(cells * W), 0u);
    res.shadow_bits.assign(std::size_t(cells * L * W), 0u);
    res.cascade_bits.assign(std::size_t(cells * C * W), 0u);

    CellStrings strings(p);
    Words row, hidden, shown;
    for (u32 zi = 0; zi < p.zones.size(); ++zi) {
        const PlanZone& z = p.zones[zi];
        const bool carried = baked_carried(z);
        for (const PlanPiece& piece : z.pieces) {
            res.grids.push_back(piece.dims);
            res.volumes.push_back(piece.box);
            strings.around(piece.held_by, piece.meets, hidden, shown);
            for (u64 c = piece.first; c < piece.first + grid_cells(piece.dims); ++c) {
                const u64 source = piece_at(z, c).source, from = z.stock_first_cell + source, to = z.first_cell + c;
                strings.base(zi, source, row);
                for (u32 w = 0; w < W; ++w) row[w] = (row[w] & ~hidden[w]) | shown[w];
                for (const auto& [category, index] : strings.shared_rows()) {
                    const u32 bit = cat[category].offset + index, on = decide_row(p, zi, c, category, index);
                    row[bit / 32] = (row[bit / 32] & ~(1u << (bit % 32))) | on << (bit % 32);
                }
                std::copy_n(row.begin(), W, res.bits.begin() + std::ptrdiff_t(to * W));
                if (!carried) {
                    std::ranges::copy(shadow_elsewhere, res.shadow_bits.begin() + std::ptrdiff_t(to * L * W));
                    std::ranges::copy(cascade_elsewhere, res.cascade_bits.begin() + std::ptrdiff_t(to * C * W));
                    continue;
                }
                for (u64 l = 0; l < L; ++l) relayout(&res.shadow_bits[std::size_t((to * L + l) * W)], &bk.shadow_bits[std::size_t((from * L + l) * Wb)]);
                for (u64 l = 0; l < C; ++l) relayout(&res.cascade_bits[std::size_t((to * C + l) * W)], &bk.cascade_bits[std::size_t((from * C + l) * Wb)]);
            }
        }
    }

    if (!g_faults.skip_selfcheck) {
        if (const std::string failed = self_check(p, opt, res); !failed.empty()) return all_visible_because<VisibilityResource>("self-check " + failed);
    }
    return res;
}

std::vector<u32> zones_at(const VisPlan& p, Vec3 point) {
    std::vector<u32> out;
    for (u32 i = 0; i < p.zones.size(); ++i) {
        if (contains(box_of(p.zones[i].box), of(point))) out.push_back(i);
    }
    return out;
}

}  // namespace echo::visbuild
