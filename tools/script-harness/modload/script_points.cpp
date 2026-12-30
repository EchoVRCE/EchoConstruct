// mod_load --script-points <corpus> <graphs-dir> <roster.tsv | level[,level]> <out.tsv> [--check <committed.tsv>]
//                          [--mutate no-coincide]
// The snap-back census (SCRIPTING_V3 §6.4). For every stock script attached to an actor of a level it
// lists the positions the script moves things to: literal TELEPORTNODE targetpos / TRANSFORMSETPOSITIONNODE
// position (immediates and .rdata floats read from the shipped module), wired positions (a variable or an
// expression: no home in the script), teleport locators (targetactor / targetlocator resolved to a level
// actor) and every R15NETPAYLOADRESETTOSTARTNODE host. A point within 1 cm of an actor's stock pose is a
// home pair; it is an AutoHome tie when that actor is the node's moved actor or the host. Actors are matched
// by nodeid: most stock props are unnamed. An actor variable (variable_actor_<hash>) is bound by the script
// component's actordata row whose `id` or `name` is that hash.
// Before the census runs, a planted fixture (unnamed actors: a point on the moved one with a nearer bystander,
// one 2 cm off, one on a bystander alone) must come out as AutoHome, miss and coincidence, so a matcher that
// cannot find pairs, or pairs by name, fails instead of reporting zero.
// --check fails when the output differs from the committed census.
#include "harness.hpp"

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/project.hpp>
#include <echo/scripting/script_module.hpp>
#include <scr/json.hpp>

#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u32;
using echo::u64;

namespace {

constexpr float kHomeToleranceM = 0.01f;
constexpr u64 kNone = ~u64{0};
constexpr u64 kSelfVariable = 0xC8C33E48297612B6ull;  // rad_hash("self"): the host actor, bound by no actordata row

struct NamedPose {
    std::string name;
    u64 nodeid{};
    echo::Vec3 pos;
};

struct Port {
    std::optional<u64> constant;      // immediate operand
    std::optional<u32> rdata;         // RVA of the operand
    std::string wired;                // variable or expression feeding the port
};

struct Node {
    std::string cls;
    std::map<std::string, Port> ports;
};

using Graph = std::map<std::string, Node>;

std::string hex16(u64 v) {
    char b[20];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

std::string label(const NamedPose& a) { return a.name.empty() ? "#" + hex16(a.nodeid) : a.name; }

// The actor a node moves; no nodeid when a variable is unbound or an expression feeds the port.
struct MovedActor {
    std::optional<u64> nodeid;
    std::string label;
};

std::unordered_map<u64, u64> actor_var_binding(const std::vector<std::optional<u64>>& ids,
                                               const std::vector<std::optional<u64>>& names,
                                               const std::vector<std::optional<u64>>& targets) {
    std::unordered_map<u64, u64> out;
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (!targets[i]) continue;
        if (i < ids.size() && ids[i]) out[*ids[i]] = *targets[i];
        if (i < names.size() && names[i]) out[*names[i]] = *targets[i];
    }
    return out;
}

std::string fmt(float v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.3f", v);
    return b;
}

bool is_point_class(std::string_view cls) {
    return cls == "TELEPORTNODE" || cls == "TRANSFORMSETPOSITIONNODE" || cls == "R15TELEPORTPLAYERNODE"
        || cls == "R15NETPAYLOADRESETTOSTARTNODE";
}

std::optional<Graph> load_graph(const fs::path& file, std::string& why) {
    std::ifstream in(file, std::ios::binary);
    if (!in) { why = "cannot read " + file.string(); return std::nullopt; }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    scr::Json j;
    if (!j.parse(std::move(text), why)) return std::nullopt;
    Graph g;
    const auto field = [&](u32 e, std::string_view k) -> std::string_view {
        const u32 v = j.find(e, k);
        return v == scr::Json::kNone || j.type(v) != scr::JType::String ? std::string_view{} : j.as_string(v);
    };
    for (const char* table : {"constants", "variable_edges", "root_edges", "data_edges"}) {
        const u32 arr = j.find(j.root(), table);
        if (arr == scr::Json::kNone || j.type(arr) != scr::JType::Array) continue;
        for (u32 k = 0; k < j.size(arr); ++k) {
            const u32 e = j.at(arr, k);
            const std::string cls(field(e, "dst_cls"));
            if (!is_point_class(cls)) continue;
            Node& n = g[std::string(field(e, "dst_node"))];
            n.cls = cls;
            Port& p = n.ports[std::string(field(e, "dst_port"))];
            const std::string_view kind = field(e, "kind");
            if (std::strcmp(table, "constants") == 0 && kind == "const") {
                bool ok = false;
                const u64 v = j.as_u64(j.find(e, "value"), ok);
                if (ok) p.constant = v;
            } else if (std::strcmp(table, "constants") == 0 && kind == "rdata") {
                bool ok = false;
                const u64 v = j.as_u64(j.find(e, "rdata"), ok);
                if (ok) p.rdata = static_cast<u32>(v);
            } else if (std::strcmp(table, "variable_edges") == 0) {
                p.wired = std::string(field(e, "var"));
            } else if (std::strcmp(table, "root_edges") == 0) {
                p.wired = std::string(field(e, "expr"));
            } else {
                p.wired = "derived";
            }
        }
    }
    return g;
}

float dist(const echo::Vec3& a, const echo::Vec3& b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}

// Every actor within tolerance, nearest first. Linear: a level holds a few thousand actors and a few
// dozen points.
std::vector<std::pair<float, const NamedPose*>> coincident(const std::vector<NamedPose>& actors, const echo::Vec3& p,
                                                           bool disabled) {
    std::vector<std::pair<float, const NamedPose*>> out;
    if (disabled) return out;
    for (const NamedPose& a : actors) {
        const float d = dist(a.pos, p);
        if (d <= kHomeToleranceM) out.emplace_back(d, &a);
    }
    std::sort(out.begin(), out.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    return out;
}

struct Row {
    std::string level, kind, host, asset, node, cls, port, moved, source, x, y, z, anchor, dist_cm, tie;
    std::string line() const {
        return level + '\t' + kind + '\t' + host + '\t' + asset + '\t' + node + '\t' + cls + '\t' + port + '\t' + moved
             + '\t' + source + '\t' + x + '\t' + y + '\t' + z + '\t' + anchor + '\t' + dist_cm + '\t' + tie;
    }
};

// Fills anchor/dist/tie for a point; returns true when it is a home pair.
bool classify(Row& r, const echo::Vec3& p, const std::vector<NamedPose>& actors, std::optional<u64> moved,
              u64 host, bool disabled) {
    const auto hits = coincident(actors, p, disabled);
    if (hits.empty()) { r.anchor = "-"; r.dist_cm = "-"; r.tie = "-"; return false; }
    const auto tied = [&](const NamedPose* a) { return a->nodeid == host || (moved && a->nodeid == *moved); };
    const NamedPose* anchor = hits.front().second;
    for (const auto& [d, a] : hits) {
        if (tied(a)) { anchor = a; break; }
    }
    r.anchor = label(*anchor);
    r.dist_cm = fmt(dist(anchor->pos, p) * 100.f);
    r.tie = tied(anchor) ? "AutoHome" : "coincidence";
    return true;
}

bool planted_fixture_ok(bool disabled) {
    const std::vector<NamedPose> actors{{"", 1, {12.5f, -3.f, 40.f}}, {"", 2, {12.5f, -2.997f, 40.f}}, {"", 4, {0.f, 0.f, 0.f}}};
    const std::string prop = label(actors[0]);
    Row hit, miss, bystander;
    const bool found = classify(hit, {12.5f, -2.995f, 40.f}, actors, 1, 3, disabled);
    const bool stray = classify(miss, {12.5f, -2.98f, 40.f}, actors, 1, 3, disabled);
    classify(bystander, {0.f, 0.f, 0.005f}, actors, 1, 3, disabled);
    if (!found || hit.tie != "AutoHome" || hit.anchor != prop) {
        std::printf("SCRIPT-POINTS.FAIL planted home pair missed (%s at 0.5 cm came out as '%s' on '%s')\n",
                    prop.c_str(), hit.tie.c_str(), hit.anchor.c_str());
        return false;
    }
    if (stray) {
        std::printf("SCRIPT-POINTS.FAIL a point 2 cm off %s was paired with '%s'\n", prop.c_str(), miss.anchor.c_str());
        return false;
    }
    if (bystander.tie != "coincidence") {
        std::printf("SCRIPT-POINTS.FAIL a point on an unnamed bystander came out as '%s'\n", bystander.tie.c_str());
        return false;
    }
    const auto bound = actor_var_binding({0xAull}, {0xBull}, {7ull});
    if (!bound.contains(0xA) || !bound.contains(0xB) || bound.at(0xA) != 7 || bound.at(0xB) != 7) {
        std::printf("SCRIPT-POINTS.FAIL an actordata row does not bind the variable by both its id and its name\n");
        return false;
    }
    return true;
}

}  // namespace

int run_script_points(int argc, char** argv) {
    if (argc < 6) {
        std::printf("usage: mod_load --script-points <corpus> <graphs-dir> <roster.tsv | level[,level]> <out.tsv>\n"
                    "                [--check <committed.tsv>] [--mutate no-coincide]\n");
        return 64;
    }
    const fs::path corpus = argv[2];
    const fs::path graphs_dir = argv[3];
    const std::string level_arg = argv[4];
    const fs::path out_path = argv[5];
    std::optional<fs::path> check;
    bool no_coincide = false;
    for (int i = 6; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--check" && i + 1 < argc) check = argv[++i];
        else if (a == "--mutate" && i + 1 < argc && std::string(argv[i + 1]) == "no-coincide") { no_coincide = true; ++i; }
        else { std::printf("SCRIPT-POINTS.FAIL unknown argument '%s'\n", a.c_str()); return 64; }
    }
    if (!planted_fixture_ok(no_coincide)) return 1;

    std::vector<std::string> levels;
    if (level_arg.ends_with(".tsv")) {
        const auto roster = echo::persist::read_level_roster(level_arg);
        if (!roster.has_value()) {
            std::printf("SCRIPT-POINTS.FAIL roster: %s\n", roster.diagnostics().front().message.c_str());
            return 1;
        }
        for (const auto& e : roster.value()) levels.push_back(e.name);
    } else {
        std::istringstream in(level_arg);
        for (std::string l; std::getline(in, l, ',');) levels.push_back(l);
    }

    const echo::codecs::CrEmitter* script_cr = nullptr;
    for (const auto& e : echo::codecs::cr_emitters()) if (e.type_name == "CScriptCRWin10") script_cr = &e;
    if (script_cr == nullptr) { std::printf("SCRIPT-POINTS.FAIL no CScriptCRWin10 emitter\n"); return 1; }
    const auto asset_field = echo::codecs::record_field_id(script_cr->system, "scriptasset");
    const auto var_id = echo::model::NestedAccess::resolve(script_cr->system, "actordata", "id");
    const auto var_name = echo::model::NestedAccess::resolve(script_cr->system, "actordata", "name");
    const auto var_actor = echo::model::NestedAccess::resolve(script_cr->system, "actordata", "actor_name");
    if (!asset_field || !var_id.has_value() || !var_name.has_value() || !var_actor.has_value()) {
        std::printf("SCRIPT-POINTS.FAIL CScriptCRWin10 has no scriptasset / actordata.id/name/actor_name\n");
        return 1;
    }
    const auto as_u64 = [](const echo::model::FieldValue& v) -> std::optional<u64> {
        if (const auto* s = std::get_if<echo::Symbol64>(&v.v)) return static_cast<u64>(*s);
        if (const auto* r = std::get_if<u64>(&v.v)) return *r;
        return std::nullopt;
    };

    const auto containers = index_containers(corpus / "StreamingScriptWin10");
    std::unordered_map<u64, std::optional<Graph>> graphs;
    std::unordered_map<u64, std::optional<es::ScriptModule>> modules;

    std::vector<Row> rows;
    std::map<std::string, std::size_t> counts;
    int failed_levels = 0;
    for (const std::string& level : levels) {
        auto loaded = echo::importers::import_level_document(corpus, level, false);
        if (!loaded.has_value()) {
            std::printf("SCRIPT-POINTS level %s: not imported (%s)\n", level.c_str(),
                        loaded.diagnostics().front().message.c_str());
            ++failed_levels;
            continue;
        }
        const echo::model::Document& doc = loaded.value()->doc;
        std::vector<NamedPose> actors;
        std::unordered_map<u64, const NamedPose*> by_nodeid;
        actors.reserve(doc.actors.size());
        for (const auto& a : doc.actors) actors.push_back({a.name, static_cast<u64>(a.nodeid), a.transform.pos});
        for (const auto& a : actors) by_nodeid.emplace(a.nodeid, &a);
        const auto name_of = [&](u64 nodeid) -> std::string {
            const auto it = by_nodeid.find(nodeid);
            return it == by_nodeid.end() ? "?" + hex16(nodeid) : label(*it->second);
        };

        for (const auto& host : doc.actors) {
            for (const auto& c : host.components) {
                if (echo::codecs::cr_emitter_for_system(c.system) != script_cr) continue;
                const auto held = std::find_if(c.fields.begin(), c.fields.end(),
                                               [&](const auto& f) { return f.first == *asset_field; });
                if (held == c.fields.end()) continue;
                const std::optional<u64> asset = as_u64(held->second);
                if (!asset) continue;
                auto [git, fresh] = graphs.try_emplace(*asset);
                if (fresh) {
                    std::string why;
                    const fs::path file = graphs_dir / (hex16(*asset) + ".json");
                    if (fs::exists(file)) git->second = load_graph(file, why);
                    if (!why.empty()) std::printf("SCRIPT-POINTS %s: %s\n", hex16(*asset).c_str(), why.c_str());
                }
                if (!git->second || git->second->empty()) continue;

                const auto column = [&](const echo::model::NestedFieldRef& ref) {
                    std::vector<std::optional<u64>> out;
                    for (const auto* v : echo::model::NestedAccess::read(c, ref))
                        out.push_back(v != nullptr ? as_u64(*v) : std::nullopt);
                    return out;
                };
                const auto var_target =
                    actor_var_binding(column(var_id.value()), column(var_name.value()), column(var_actor.value()));
                const u64 host_id = static_cast<u64>(host.nodeid);
                const std::string host_label = name_of(host_id);
                auto [mit, mfresh] = modules.try_emplace(*asset);
                if (mfresh) {
                    const auto path = containers.find(*asset);
                    if (path != containers.end()) {
                        auto m = es::ScriptModule::open(read_bytes(path->second), hex16(*asset));
                        if (m.has_value()) mit->second = std::move(m.value());
                    }
                }
                const es::ScriptModule* module = mit->second ? &*mit->second : nullptr;

                // An actor port: a const nodeid, ~0 for the host, or a variable bound by an actordata row.
                const auto resolve_actor = [&](const Port* p) -> MovedActor {
                    if (p == nullptr) return {host_id, host_label};
                    if (!p->wired.empty()) {
                        const auto us = p->wired.rfind('_');
                        if (p->wired.starts_with("variable_actor_") && us != std::string::npos) {
                            const u64 var = std::strtoull(p->wired.c_str() + us + 1, nullptr, 16);
                            if (var == kSelfVariable) return {host_id, host_label};
                            const auto t = var_target.find(var);
                            if (t == var_target.end()) return {std::nullopt, "unbound:" + p->wired};
                            return {t->second, name_of(t->second)};
                        }
                        return {std::nullopt, "wired:" + p->wired};
                    }
                    if (p->constant && *p->constant != kNone) return {*p->constant, name_of(*p->constant)};
                    return {host_id, host_label};
                };
                const auto port_of = [](const Node& n, const std::string& k) -> const Port* {
                    const auto it = n.ports.find(k);
                    return it == n.ports.end() ? nullptr : &it->second;
                };

                for (const auto& [node_name, node] : *git->second) {
                    Row r;
                    r.level = level;
                    r.host = host_label;
                    r.asset = hex16(*asset);
                    r.node = node_name;
                    r.cls = node.cls;
                    r.x = r.y = r.z = r.anchor = r.dist_cm = r.tie = "-";
                    const MovedActor moved = resolve_actor(port_of(node, "actor"));
                    r.moved = moved.label;
                    if (!moved.nodeid) ++counts["unbound_actor"];
                    if (node.cls == "R15NETPAYLOADRESETTOSTARTNODE") {
                        r.kind = "reset";
                        r.port = "-";
                        r.source = "engine-start-state";
                        rows.push_back(r);
                        ++counts["reset"];
                        continue;
                    }
                    const std::string pos_port = node.cls == "TELEPORTNODE" ? "targetpos" : "position";
                    r.port = pos_port;
                    std::string source = "literal";
                    if (const Port* mode = port_of(node, "mode"); mode && mode->constant)
                        source += " mode=" + std::to_string(*mode->constant);
                    if (const Port* space = port_of(node, "space"); space && space->constant)
                        source += " space=" + std::to_string(*space->constant);

                    echo::Vec3 p{};
                    std::string wired;
                    bool literal = true;
                    if (const Port* whole = port_of(node, pos_port); whole && !whole->wired.empty()) wired = whole->wired;
                    float* comp[3] = {&p.x, &p.y, &p.z};
                    const char* axis[3] = {".x", ".y", ".z"};
                    for (int k = 0; k < 3 && wired.empty(); ++k) {
                        const Port* cp = port_of(node, pos_port + axis[k]);
                        if (cp == nullptr) { literal = false; break; }
                        if (cp->constant) {
                            *comp[k] = std::bit_cast<float>(static_cast<u32>(*cp->constant));
                        } else if (cp->rdata && module != nullptr) {
                            const auto bits = module->read_u32_at_rva(*cp->rdata);
                            if (!bits) { literal = false; break; }
                            *comp[k] = std::bit_cast<float>(*bits);
                        } else {
                            literal = false;
                            break;
                        }
                    }
                    if (!wired.empty() || !literal) {
                        r.kind = "wired";
                        r.source = wired.empty() ? "unresolved-components" : wired;
                    } else {
                        r.kind = "literal";
                        r.source = source;
                        r.x = fmt(p.x); r.y = fmt(p.y); r.z = fmt(p.z);
                        if (classify(r, p, actors, moved.nodeid, host_id, no_coincide)) ++counts["home:" + r.tie];
                    }
                    ++counts[r.kind];
                    rows.push_back(r);

                    if (node.cls != "TELEPORTNODE") continue;
                    for (const char* lp : {"targetactor", "targetlocator"}) {
                        const Port* port = port_of(node, lp);
                        if (port == nullptr) continue;
                        std::optional<u64> target;
                        Row l = r;
                        l.kind = "locator";
                        l.port = lp;
                        l.x = l.y = l.z = l.anchor = l.dist_cm = l.tie = "-";
                        if (!port->wired.empty()) {
                            const auto us = port->wired.rfind('_');
                            const u64 var = std::strtoull(port->wired.c_str() + us + 1, nullptr, 16);
                            if (var == kSelfVariable) target = host_id;
                            const auto t = var_target.find(var);
                            if (t != var_target.end()) target = t->second;
                            l.source = "var " + port->wired;
                        } else if (port->constant && *port->constant != kNone) {
                            target = *port->constant;
                            l.source = "const";
                        } else if (port->rdata && module != nullptr) {
                            const auto lo = module->read_u32_at_rva(*port->rdata);
                            const auto hi = module->read_u32_at_rva(*port->rdata + 4);
                            if (lo && hi) target = (u64{*hi} << 32) | *lo;
                            l.source = "rdata";
                        } else {
                            continue;
                        }
                        const auto it = target ? by_nodeid.find(*target) : by_nodeid.end();
                        if (it == by_nodeid.end()) {
                            l.anchor = target ? "unresolved:" + hex16(*target) : "unbound";
                            rows.push_back(l);
                            ++counts["locator"];
                            continue;
                        }
                        const NamedPose& loc = *it->second;
                        l.x = fmt(loc.pos.x); l.y = fmt(loc.pos.y); l.z = fmt(loc.pos.z);
                        l.source += " -> " + label(loc);
                        // The approach-locator pattern: the locator sits on the moved actor's stock pose.
                        const auto moved_it = moved.nodeid ? by_nodeid.find(*moved.nodeid) : by_nodeid.end();
                        if (!no_coincide && moved_it != by_nodeid.end()
                            && dist(moved_it->second->pos, loc.pos) <= kHomeToleranceM) {
                            l.anchor = label(*moved_it->second);
                            l.dist_cm = fmt(dist(moved_it->second->pos, loc.pos) * 100.f);
                            l.tie = "AutoHome";
                            ++counts["home:AutoHome"];
                        }
                        rows.push_back(l);
                        ++counts["locator"];
                    }
                }
            }
        }
    }

    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.line() < b.line(); });
    std::string text = "# generated by: mod_load --script-points <corpus> recon/script_data_edges/graphs registry/level_roster.tsv "
                       "<this file> (SCRIPTING_V3 S5a)\n"
                       "# kind: literal = a position compiled into the script; wired = fed by a variable/expression (no home in the "
                       "script); locator = TELEPORTNODE target actor; reset = R15NETPAYLOADRESETTOSTARTNODE (engine start state)\n"
                       "# tie: AutoHome = point within 1 cm of the moved actor's or host's stock pose; coincidence = within 1 cm of "
                       "another actor (veto candidate). Actors are matched by nodeid; an unnamed actor prints as #<nodeid>\n"
                       "level\tkind\thost\tasset\tnode\tcls\tport\tmoved_actor\tsource\tx\ty\tz\tanchor\tdist_cm\ttie\n";
    for (const Row& r : rows) text += r.line() + '\n';
    {
        fs::create_directories(out_path.parent_path().empty() ? fs::path(".") : out_path.parent_path());
        std::ofstream out(out_path, std::ios::binary);
        out << text;
    }
    std::printf("SCRIPT-POINTS levels=%zu failed=%d rows=%zu literal=%zu wired=%zu locator=%zu reset=%zu "
                "home_autohome=%zu home_coincidence=%zu unbound_actor=%zu\n",
                levels.size(), failed_levels, rows.size(), counts["literal"], counts["wired"], counts["locator"],
                counts["reset"], counts["home:AutoHome"], counts["home:coincidence"], counts["unbound_actor"]);
    if (failed_levels > 0) {
        std::printf("SCRIPT-POINTS.FAIL %d level(s) did not import\n", failed_levels);
        return 1;
    }
    if (check) {
        std::ifstream in(*check, std::ios::binary);
        std::string committed((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::erase(committed, '\r');
        if (committed != text) {
            std::istringstream a(committed), b(text);
            std::string la, lb;
            int line = 0;
            while (true) {
                ++line;
                const bool ha = static_cast<bool>(std::getline(a, la));
                const bool hb = static_cast<bool>(std::getline(b, lb));
                if (!ha && !hb) break;
                if (!ha || !hb || la != lb) {
                    std::printf("SCRIPT-POINTS.FAIL %s is stale at line %d: committed '%s', now '%s'\n",
                                check->string().c_str(), line, ha ? la.c_str() : "<end>", hb ? lb.c_str() : "<end>");
                    break;
                }
            }
            return 1;
        }
    }
    std::printf("SCRIPT-POINTS.OK\n");
    return 0;
}
