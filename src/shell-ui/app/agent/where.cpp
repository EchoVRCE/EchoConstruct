#include "agent/where.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>

#include <ui/views.hpp>

#include "agent/spatial_math.hpp"

namespace echo::agent {

namespace {

constexpr std::string_view kTerms =
    "kind, f2_kind, region, name, tag, within, box, intersects_box, has_mesh, material, uses_material, slot_material, facing, tilted, "
    "team, created_by, id (or ids), in_selection, in_set, children_of, uses, component, inside, not, any";

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

Result<Where> fail(std::string message, std::string_view term) {
    return std::vector{agent_error("E_WHERE", std::move(message) + " (term '" + std::string(term) + "')",
                                   "Use the terms " + std::string(kTerms) + ".")};
}

// A string or an array of strings.
bool strings_of(const Json& j, std::vector<std::string>& out) {
    if (j.is_string()) {
        out.push_back(j.as_string());
        return true;
    }
    if (!j.is_array()) return false;
    for (const Json& item : j.items()) {
        if (!item.is_string()) return false;
        out.push_back(item.as_string());
    }
    return true;
}

std::optional<u64> id_of(std::string_view text) {
    if (text.starts_with("mat:") || text.starts_with("m:")) text.remove_prefix(text.find(':') + 1);
    if (text.starts_with("0x")) text.remove_prefix(2);
    if (text.empty() || text.size() > 16) return std::nullopt;
    char* end = nullptr;
    const std::string s(text);
    const u64 v = std::strtoull(s.c_str(), &end, 16);
    return end && *end == '\0' ? std::optional<u64>(v) : std::nullopt;
}

void add_handle_set(Where& w, std::vector<std::string> handles) {
    std::sort(handles.begin(), handles.end());
    handles.erase(std::unique(handles.begin(), handles.end()), handles.end());
    w.handle_sets.push_back(std::move(handles));
}

// The union of what `lookup` answers for each of `names`; false with `missing` set when one names nothing.
bool handles_of_each(const std::function<WhereLive::Handles(std::string_view)>& lookup, const std::vector<std::string>& names,
                     std::vector<std::string>& out, std::string& missing) {
    for (const std::string& name : names) {
        WhereLive::Handles found = lookup(name);
        if (!found) {
            missing = name;
            return false;
        }
        out.insert(out.end(), std::make_move_iterator(found->begin()), std::make_move_iterator(found->end()));
    }
    return true;
}

std::optional<u32> tag_bit(std::string_view name) {
    for (const RowTagName& t : kRowTagNames)
        if (t.name == name) return t.bit;
    return std::nullopt;
}

}  // namespace

std::string_view row_kind_name(const ActorRow& r) noexcept {
    for (const RowTag role : {kTagSpawn, kTagGoal, kTagTrigger, kTagTeleport, kTagLight})
        if (r.tags & role)
            for (const RowTagName& t : kRowTagNames)
                if (t.bit == role) return t.name;
    return r.kind < ui::kActorKindCount ? ui::actor_kind_key(static_cast<ui::ActorKind>(r.kind)) : "unknown";
}

bool glob_match(std::string_view p, std::string_view text) {
    std::size_t pi = 0, ti = 0, star = std::string_view::npos, mark = 0;
    while (ti < text.size()) {
        const char t = static_cast<char>(std::tolower(static_cast<unsigned char>(text[ti])));
        if (pi < p.size() && (p[pi] == '?' || p[pi] == t)) {
            ++pi, ++ti;
        } else if (pi < p.size() && p[pi] == '*') {
            star = pi++;
            mark = ti;
        } else if (star != std::string_view::npos) {
            pi = star + 1;
            ti = ++mark;
        } else {
            return false;
        }
    }
    while (pi < p.size() && p[pi] == '*') ++pi;
    return pi == p.size();
}

Aabb intersect(const Aabb& a, const Aabb& b) {
    return {{std::max(a.lo.x, b.lo.x), std::max(a.lo.y, b.lo.y), std::max(a.lo.z, b.lo.z)}, {std::min(a.hi.x, b.hi.x), std::min(a.hi.y, b.hi.y), std::min(a.hi.z, b.hi.z)}};
}

Result<Where> parse_where(const Json& j, const WhereLive* live) {
    if (!j.is_object()) return fail("a where must be an object", "where");
    Where w;
    for (const std::string& key : j.keys()) {
        const Json& v = j[key];
        if (key == "kind") {
            if (!strings_of(v, w.kinds)) return fail("expects a string or a list of strings", key);
        } else if (key == "f2_kind") {
            std::vector<std::string> ids;
            if (!strings_of(v, ids)) return fail("expects a hash or a list of hashes", key);
            for (const std::string& id : ids) {
                const auto parsed = id_of(id);
                if (!parsed) return fail("'" + id + "' is not a hex hash", key);
                w.f2_kinds.push_back(*parsed);
            }
        } else if (key == "region") {
            if (!strings_of(v, w.regions)) return fail("expects a region name or a list of them", key);
        } else if (key == "name") {
            std::vector<std::string> names;
            if (!strings_of(v, names)) return fail("expects a glob or a list of globs", key);
            for (std::string& n : names) n = lower(n);
            if (live != nullptr && live->named && !names.empty()) add_handle_set(w, live->named(names));
            else w.names = std::move(names);
        } else if (key == "tag") {
            std::vector<std::string> tags;
            if (!strings_of(v, tags)) return fail("expects a tag or a list of tags", key);
            for (const std::string& t : tags) {
                const auto bit = tag_bit(t);
                if (!bit) return fail("unknown tag '" + t + "'; tags are spawn, goal, trigger, teleport, light, mesh, marker, script, backdrop", key);
                w.tags_all |= *bit;
            }
        } else if (key == "within") {
            Vec3 c;
            if (v["around"].is_string()) {
                if (live == nullptr || !live->bounds_of) return fail("`around` reads the open level; use center", key);
                const std::optional<Aabb> b = live->bounds_of(v["around"].as_string());
                if (!b) return fail("no object or entity \"" + v["around"].as_string() + "\" in the open level (ids as find returns them)", key);
                c = center_of(*b);
            } else if (!read_vec3(v["center"], c)) {
                return fail("expects {center:[x,y,z] | around:\"<id>\", radius:r}", key);
            }
            if (!v["radius"].is_number() || v["radius"].as_number() < 0) return fail("expects {center:[x,y,z] | around:\"<id>\", radius:r}", key);
            w.within = std::pair{c, static_cast<f32>(v["radius"].as_number())};
        } else if (key == "box") {
            Vec3 c, h;
            if (!read_vec3(v["center"], c) || !read_vec3(v["half"], h)) return fail("expects {center:[x,y,z], half:[x,y,z]}", key);
            w.box = w.box ? intersect(*w.box, box_around(c, h)) : box_around(c, h);
        } else if (key == "intersects_box") {
            Vec3 c, h, lo, hi;
            if (read_vec3(v["lo"], lo) && read_vec3(v["hi"], hi)) {
                w.geometry_box = Aabb{{std::min(lo.x, hi.x), std::min(lo.y, hi.y), std::min(lo.z, hi.z)},
                                      {std::max(lo.x, hi.x), std::max(lo.y, hi.y), std::max(lo.z, hi.z)}};
            } else if (read_vec3(v["center"], c) && read_vec3(v["half"], h)) {
                w.geometry_box = box_around(c, h);
            } else {
                return fail("expects {center:[x,y,z], half:[x,y,z]} or {lo:[x,y,z], hi:[x,y,z]}", key);
            }
            if (live != nullptr && live->geometry_in_box) w.geometry_test = live->geometry_in_box;
        } else if (key == "inside") {
            if (!v.is_string()) return fail("expects the id of a zone or object (as find returns it)", key);
            if (live == nullptr || !live->bounds_of) return fail("reads the open level; use box", key);
            const std::optional<Aabb> b = live->bounds_of(v.as_string());
            if (!b) return fail("no zone or object \"" + v.as_string() + "\" in the open level", key);
            w.box = w.box ? intersect(*w.box, *b) : *b;
        } else if (key == "id" || key == "ids") {
            std::vector<std::string> handles;
            if (!strings_of(v, handles)) return fail("expects an object handle or a list of them", key);
            add_handle_set(w, std::move(handles));
        } else if (key == "in_selection") {
            if (!v.is_bool()) return fail("expects true", key);
            if (!v.as_bool()) continue;
            if (live == nullptr || !live->selection) return fail("reads the editor's selection, which this call cannot see", key);
            add_handle_set(w, live->selection());
        } else if (key == "in_set" || key == "children_of") {
            const bool               set = key == "in_set";
            std::vector<std::string> names, handles;
            if (!strings_of(v, names) || names.empty()) return fail(set ? "expects a set's name or a list of them" : "expects an object handle or a list of them", key);
            static const std::function<WhereLive::Handles(std::string_view)> none;
            const auto& lookup = live == nullptr ? none : set ? live->in_set : live->children_of;
            if (!lookup) return fail(set ? "reads the open map's sets, which this call cannot see" : "reads the open level's tree, which this call cannot see", key);
            std::string missing;
            if (!handles_of_each(lookup, names, handles, missing)) {
                return fail(set ? "no set named \"" + missing + "\"; find kind set lists them" : "no object \"" + missing + "\" in the open level (handles as find returns them)", key);
            }
            if (set && g_mutant_where_in_set_ignored) continue;
            add_handle_set(w, std::move(handles));
        } else if (key == "uses") {
            std::vector<std::string> names, handles;
            if (!strings_of(v, names) || names.empty()) return fail("expects a material id (mat:<hex>) or an imported model's name, or a list of one kind", key);
            const auto is_material = [](const std::string& n) { return n.starts_with("mat:") || n.starts_with("m:"); };
            const bool materials = std::ranges::all_of(names, is_material);
            if (!materials && std::ranges::any_of(names, is_material)) return fail("takes materials or imported models, not both; use `any` to combine them", key);
            if (materials) {
                for (const std::string& id : names) {
                    const auto parsed = id_of(id);
                    if (!parsed) return fail("'" + id + "' is not a material id (mat:<hex>)", key);
                    if (!g_mutant_where_uses_ignored) w.materials.push_back(*parsed);
                }
                continue;
            }
            if (live == nullptr || !live->using_model) return fail("reads the open map's imported models, which this call cannot see", key);
            std::string missing;
            if (!handles_of_each(live->using_model, names, handles, missing)) {
                return fail("no imported model named \"" + missing + "\"; find kind import_source lists them", key);
            }
            if (!g_mutant_where_uses_ignored) add_handle_set(w, std::move(handles));
        } else if (key == "component") {
            std::vector<std::string> globs;
            if (!strings_of(v, globs)) return fail("expects a card name glob or a list of them", key);
            if (live == nullptr || !live->carrying_component) return fail("reads the open level's cards, which this call cannot see", key);
            std::vector<std::string> handles;
            for (const std::string& g : globs) {
                std::vector<std::string> found = live->carrying_component(lower(g));
                handles.insert(handles.end(), found.begin(), found.end());
            }
            add_handle_set(w, std::move(handles));
        } else if (key == "has_mesh" || key == "tilted") {
            if (!v.is_bool()) return fail("expects true or false", key);
            (key == "has_mesh" ? w.has_mesh : w.tilted) = v.as_bool();
        } else if (key == "facing") {
            std::vector<std::string> names;
            if (!strings_of(v, names)) return fail("expects vertical, up, down or mixed", key);
            for (const std::string& n : names) {
                u8 f = 0;
                while (f < 4 && facing_name(f) != n) ++f;
                if (f == 4) return fail("'" + n + "' is not vertical, up, down or mixed", key);
                w.facings.push_back(f);
            }
        } else if (key == "team") {
            std::vector<std::string> names;
            if (!strings_of(v, names)) return fail("expects blue, orange or none", key);
            for (const std::string& n : names) {
                if (n == "blue") w.teams.push_back(kTeamBlue);
                else if (n == "orange") w.teams.push_back(kTeamOrange);
                else if (n == "none") w.teams.push_back(kTeamNone);
                else return fail("'" + n + "' is not blue, orange or none", key);
            }
        } else if (key == "created_by") {
            const std::string& s = v.as_string();
            if (s == "agent" || s.starts_with("spec:")) w.created_by = kCreatedByAgent;
            else if (s == "user") w.created_by = kCreatedByUser;
            else return fail("expects agent, user or spec:<id>", key);
        } else if (key == "material" || key == "uses_material") {
            std::vector<std::string> ids;
            if (!strings_of(v, ids)) return fail("expects a material id or a list of them", key);
            for (const std::string& id : ids) {
                const auto parsed = id_of(id);
                if (!parsed) return fail("'" + id + "' is not a material id (mat:<hex>)", key);
                w.materials.push_back(*parsed);
            }
        } else if (key == "slot_material") {
            const auto parsed = id_of(v["material"].as_string());
            if (!v["slot"].is_number() || !parsed) return fail("expects {slot:n, material:\"mat:<hex>\"}", key);
            w.slot_material = std::pair{static_cast<u8>(v["slot"].as_number()), *parsed};
        } else if (key == "not") {
            Result<Where> inner = parse_where(v, live);
            if (!inner.ok()) return inner;
            w.nots.push_back(std::move(inner.value()));
        } else if (key == "any") {
            if (!v.is_array() || v.size() == 0) return fail("expects a non-empty list of wheres", key);
            for (const Json& item : v.items()) {
                Result<Where> inner = parse_where(item, live);
                if (!inner.ok()) return inner;
                w.any.push_back(std::move(inner.value()));
            }
        } else if (key == "key_prefix") {
            return fail("this term reads editor state the snapshot does not carry yet; narrow with kind, name or region", key);
        } else {
            return fail("unknown term", key);
        }
    }
    return w;
}

bool row_matches(const SceneSnapshot& snap, const ActorRow& r, const Where& w) {
    const Vec3 c = center_of(r.bounds);
    if (!w.kinds.empty()) {
        const std::string_view kind_key = r.kind < ui::kActorKindCount ? ui::actor_kind_key(static_cast<ui::ActorKind>(r.kind)) : "";
        const bool hit = std::any_of(w.kinds.begin(), w.kinds.end(), [&](const std::string& k) {
            if (k == kind_key) return true;
            const auto bit = tag_bit(k);
            return bit && (r.tags & *bit);
        });
        if (!hit) return false;
    }
    if (!w.f2_kinds.empty() && std::find(w.f2_kinds.begin(), w.f2_kinds.end(), static_cast<u64>(r.f2_kind)) == w.f2_kinds.end())
        return false;
    if (!w.regions.empty()) {
        const Regions& regions = snap.regions();
        const bool hit = std::any_of(w.regions.begin(), w.regions.end(), [&](const std::string& name) {
            const auto index = regions.find(name);
            return index && regions.list[*index].contains(c);
        });
        if (!hit) return false;
    }
    if (!w.names.empty() && std::none_of(w.names.begin(), w.names.end(), [&](const std::string& g) { return glob_match(g, r.name); }))
        return false;
    if ((r.tags & w.tags_all) != w.tags_all) return false;
    if (w.within && distance_sq_to(r.bounds, w.within->first) > w.within->second * w.within->second) return false;
    if (w.box && !overlaps(r.bounds, *w.box)) return false;
    if (w.geometry_box && (!overlaps(r.bounds, *w.geometry_box) || (w.geometry_test && !w.geometry_test(r, *w.geometry_box)))) return false;
    if (w.has_mesh && ((r.tags & kTagHasMesh) != 0) != *w.has_mesh) return false;
    if (w.tilted && r.tilted != *w.tilted) return false;
    if (!w.facings.empty() && std::find(w.facings.begin(), w.facings.end(), r.facing) == w.facings.end()) return false;
    if (!w.teams.empty() && std::find(w.teams.begin(), w.teams.end(), r.team) == w.teams.end()) return false;
    if (w.created_by && r.created_by != *w.created_by) return false;
    for (const std::vector<std::string>& set : w.handle_sets)
        if (!std::binary_search(set.begin(), set.end(), r.handle)) return false;
    if (!w.materials.empty()) {
        const std::size_t slots = r.mats.size();
        bool     hit = false;
        for (std::size_t s = 0; s < slots && !hit; ++s) hit = std::find(w.materials.begin(), w.materials.end(), r.mats[s]) != w.materials.end();
        if (!hit) return false;
    }
    if (w.slot_material && (w.slot_material->first >= r.mats.size() || r.mats[w.slot_material->first] != w.slot_material->second))
        return false;
    for (const Where& n : w.nots)
        if (row_matches(snap, r, n)) return false;
    if (!w.any.empty() && std::none_of(w.any.begin(), w.any.end(), [&](const Where& a) { return row_matches(snap, r, a); }))
        return false;
    return true;
}

std::vector<u32> match_where(const SceneSnapshot& snap, const Where& w) {
    std::vector<u32> out;
    if (w.within || w.box || w.geometry_box) {
        Aabb query = w.box ? (w.geometry_box ? intersect(*w.box, *w.geometry_box) : *w.box) : w.geometry_box.value_or(Aabb{});
        if (w.within) {
            const Vec3 r{w.within->second, w.within->second, w.within->second};
            const Aabb sphere_box = box_around(w.within->first, r);
            query = w.box || w.geometry_box ? Aabb{{std::max(query.lo.x, sphere_box.lo.x), std::max(query.lo.y, sphere_box.lo.y), std::max(query.lo.z, sphere_box.lo.z)},
                                 {std::min(query.hi.x, sphere_box.hi.x), std::min(query.hi.y, sphere_box.hi.y), std::min(query.hi.z, sphere_box.hi.z)}}
                          : sphere_box;
        }
        std::vector<u32> candidates;
        snap.bvh().overlap(query, candidates);
        std::sort(candidates.begin(), candidates.end());
        for (const u32 i : candidates)
            if (row_matches(snap, snap.row(i), w)) out.push_back(i);
        return out;
    }
    u32 index = 0;
    for (const ActorRow& r : snap.rows()) {
        if (row_matches(snap, r, w)) out.push_back(index);
        ++index;
    }
    return out;
}

std::string where_problem(const SceneSnapshot& snap, const Where& w) {
    for (const std::string& name : w.regions)
        if (!snap.regions().find(name)) return "unknown region '" + name + "'";
    for (const Where& n : w.nots)
        if (std::string p = where_problem(snap, n); !p.empty()) return p;
    for (const Where& a : w.any)
        if (std::string p = where_problem(snap, a); !p.empty()) return p;
    return {};
}

}  // namespace echo::agent
