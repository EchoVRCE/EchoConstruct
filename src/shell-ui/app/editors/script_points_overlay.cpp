#include "script_component_editor.hpp"
#include <ui/script_points_overlay.hpp>

#include <ui/inspect.hpp>

#include <echo/persistence/minted_name.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/worker_pool.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/script_const.hpp>
#include <ui/app_jobs.hpp>
#include <ui/quest_value_reach.hpp>
#include <echo/persistence/stock_scripts.hpp>
#include <echo/scripting/data_edges.hpp>
#include <echo/scripting/graph.hpp>
#include <echo/scripting/lift_stop.hpp>
#include <echo/scripting/script_module.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>

#include <ui/object_ref.hpp>
#include <ui/object_names.hpp>
#include "../kit_imgui.hpp"

namespace echo::ui {
namespace {

constexpr u32 kFreeColour     = 0xFF40C0FFu;
constexpr u32 kTiedColour     = 0xFF60E060u;
constexpr u32 kReadOnlyColour = 0xFF808080u;

struct Loaded {
    std::shared_ptr<const StockScriptPoints> script;
    std::string                              why_not;
};

struct OverlayState {
    std::mutex                    mutex;
    std::filesystem::path         corpus;
    bool                          visible = false;
    ScriptPointsMutant            mutant = ScriptPointsMutant::None;
    std::map<std::string, Loaded> cache;   // "<corpus>|<asset>|<size>|<mtime>"
    // For the corpus that is set. A drop looks here, so it touches no file.
    std::unordered_map<u64, std::shared_ptr<const StockScriptPoints>> ready;   // null: the script does not lift
    std::unordered_set<u64>                                           asked;
};
OverlayState& overlay() {
    static OverlayState s;
    return s;
}

std::filesystem::path current_corpus() {
    std::lock_guard lock(overlay().mutex);
    return overlay().corpus;
}

std::vector<u8> read_all(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return {};
    std::vector<u8> bytes(static_cast<std::size_t>(in.tellg()));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return in ? bytes : std::vector<u8>{};
}

constexpr f32 kReach = 0.011f;   // tie_anchor's tolerance, rounded up

std::filesystem::path script_file(const std::filesystem::path& corpus, u64 asset) {
    return data_file(corpus, "StreamingScriptWin10", {}, asset);
}

std::shared_ptr<const StockScriptPoints> points_of(const std::filesystem::path& corpus, u64 asset) {
    OverlayState& s = overlay();
    {
        std::lock_guard lock(s.mutex);
        if (const auto hit = s.ready.find(asset); hit != s.ready.end() && s.corpus == corpus) return hit->second;
    }
    std::shared_ptr<const StockScriptPoints> made = stock_script_points(corpus, asset);
    std::lock_guard lock(s.mutex);
    if (s.corpus == corpus) s.ready.emplace(asset, made);
    return made;
}

bool is_ready(u64 asset) {
    std::lock_guard lock(overlay().mutex);
    return overlay().ready.contains(asset);
}

// Whether a script that is not lifted yet can hold a point at one of these places: a point's lanes are floats in the
// script's own bytes, so a script without them has no point to carry along.
bool may_hold(std::span<const u8> bytes, std::span<const Vec3> places) {
    struct Lane {
        f32 low, high;
        u32 place, axis;
    };
    std::vector<Lane> lanes;
    std::vector<u8>   seen(places.size(), 0);
    std::vector<bool> worth_a_look(1u << 16);   // by the upper half of a float's bits
    for (u32 i = 0; i < places.size(); ++i) {
        const std::array<f32, 3> at{places[i].x, places[i].y, places[i].z};
        for (u32 axis = 0; axis < 3; ++axis) {
            if (std::abs(at[axis]) <= kReach) {   // a zero is everywhere
                seen[i] |= static_cast<u8>(1u << axis);
                continue;
            }
            const f32 low = at[axis] - kReach, high = at[axis] + kReach;
            lanes.push_back({low, high, i, axis});
            const auto [from, to] = std::minmax({std::bit_cast<u32>(low) >> 16, std::bit_cast<u32>(high) >> 16});
            if (low * high <= 0.f) return true;
            for (u32 h = from; h <= to; ++h) worth_a_look[h] = true;
        }
        if (seen[i] == 7) return true;
    }
    std::ranges::sort(lanes, {}, &Lane::low);
    for (std::size_t at = 0; at + 4 <= bytes.size(); ++at) {
        if (!worth_a_look[static_cast<std::size_t>(bytes[at + 2] | bytes[at + 3] << 8)]) continue;
        f32 value = 0.f;
        std::memcpy(&value, bytes.data() + at, 4);
        const auto end = std::ranges::upper_bound(lanes, value, {}, &Lane::low);
        // Every lane is about as wide, so the ones that can still reach the value lie just before `end`.
        for (auto it = end; it != lanes.begin();) {
            --it;
            if (it->low < value - 4.f * kReach) break;
            if (value <= it->high && (seen[it->place] |= static_cast<u8>(1u << it->axis)) == 7) return true;
        }
    }
    return false;
}

std::string lane_key(u64 asset, std::string_view node, std::string_view port) {
    return script::hex64(asset) + "|" + std::string(node) + "|" + std::string(port);
}

f32 lane_value(u32 bits) { return std::bit_cast<f32>(bits); }

// Parentless actors only: a child's transform is in its parent's frame, not the world the script reads.
struct Candidates {
    std::vector<Vec3>    positions;
    std::vector<ActorId> ids;
};
Candidates tie_candidates(const model::Document& doc, std::span<const inspect::ActorMove> moved_from) {
    Candidates c;
    std::unordered_map<u32, Vec3> before;
    for (const inspect::ActorMove& m : moved_from) before.emplace(static_cast<u32>(m.id), m.before.pos);
    for (const model::Actor& a : doc.actors) {
        if (a.parent) continue;
        const auto moved = before.find(static_cast<u32>(a.id));
        c.positions.push_back(moved != before.end() ? moved->second : a.transform.pos);
        c.ids.push_back(a.id);
    }
    return c;
}

const model::Actor* actor_by_id(const model::Document& doc, ActorId id) {
    for (const model::Actor& a : doc.actors)
        if (a.id == id) return &a;
    return nullptr;
}

std::string actor_label(const model::Document& doc, ActorId id) {
    if (const ObjectRefIndex& refs = object_refs(); refs.describes(doc)) {
        if (const ObjectRef* ref = refs.by_actor(id)) return ref->label;
    }
    const model::Actor* a = actor_by_id(doc, id);
    return a == nullptr ? std::string("an object that is gone") : ui::shown_object_name(*a);
}

// An offset port is relative to the actor it attaches to, so it is drawn and dragged in that actor's frame.
bool is_local_offset(std::string_view port) { return port.size() >= 6 && port.substr(port.size() - 6) == "offset"; }

Vec3 to_world(const Trs& frame, Vec3 local) { return script::follow_point(local, Trs{}, frame); }
Vec3 to_local(const Trs& frame, Vec3 world) { return script::follow_point(world, frame, Trs{}); }

// With `moved_from`, only the points tied to a moved object, without their labels.
std::vector<ScriptPointView> collect(const model::Document& doc, std::span<const inspect::ActorMove> moved_from) {
    std::vector<ScriptPointView> out;
    const bool        carrying = !moved_from.empty();
    std::vector<Vec3> left;
    for (const inspect::ActorMove& m : moved_from) left.push_back(m.before.pos);
    const auto beside_moved = [&left](const Vec3& p) {
        return std::ranges::any_of(left, [&p](const Vec3& at) { return std::abs(at.x - p.x) <= kReach && std::abs(at.y - p.y) <= kReach && std::abs(at.z - p.z) <= kReach; });
    };
    const std::filesystem::path corpus = current_corpus();
    if (corpus.empty()) return out;

    std::vector<u64> assets;
    std::unordered_map<u64, ActorId> host_of;   // the first actor running each script
    for (const persist::ScriptRow& row : persist::script_rows(doc))
        if (row.on) {
            assets.push_back(row.asset);
            host_of.emplace(row.asset, row.actor);
        }
    std::sort(assets.begin(), assets.end());
    assets.erase(std::unique(assets.begin(), assets.end()), assets.end());

    std::unordered_map<std::string, u32> edited;
    std::unordered_set<u64>              edited_scripts;
    for (const model::ScriptConstEdit& e : doc.script_const_edits) {
        edited.emplace(lane_key(e.asset, e.node, e.port), static_cast<u32>(e.new_bits));
        edited_scripts.insert(e.asset);
    }

    const Candidates candidates = tie_candidates(doc, moved_from);
    bool skip_next = overlay().mutant == ScriptPointsMutant::SkipFirstScript;
    for (const u64 asset : assets) {
        if (carrying && !is_ready(asset) && !edited_scripts.contains(asset) && !may_hold(read_all(script_file(corpus, asset)), left)) continue;
        std::shared_ptr<const StockScriptPoints> script = points_of(corpus, asset);
        if (!script || script->points.empty()) continue;
        if (skip_next) {
            skip_next = false;
            continue;
        }
        for (const script::ScriptPoint& stock : script->points) {
            if (!script::is_location_point(script->facts, stock) && overlay().mutant != ScriptPointsMutant::KeepRotations)
                continue;
            ScriptPointView v;
            v.asset = asset;
            v.script = script;
            v.point = stock;
            static constexpr const char* kLanes[3] = {".x", ".y", ".z"};
            for (int lane = 0; lane < 3; ++lane)
                if (const auto it = edited.find(lane_key(asset, stock.node, stock.port + kLanes[lane])); it != edited.end())
                    v.point.bits[lane] = it->second;
            v.point.value = {lane_value(v.point.bits[0]), lane_value(v.point.bits[1]), lane_value(v.point.bits[2])};
            if (carrying && (is_local_offset(stock.port) || !beside_moved(v.point.value))) continue;
            std::string why_not = stock.why_not;
            if (is_local_offset(stock.port)) {
                v.host = host_of.at(asset);
                if (const model::Actor* host = actor_by_id(doc, *v.host)) v.frame = host->transform;
                else if (why_not.empty()) why_not = "its host actor is not in the level";
            }
            v.world = to_world(v.frame, v.point.value);
            v.editable = why_not.empty();
            // A local offset already moves with its host; tying it to whatever sits on it would fight that.
            if (!v.host)
                if (const auto anchor = script::tie_anchor(v.point.value, candidates.positions)) v.tie = candidates.ids[*anchor];
            if (carrying) {
                if (v.editable && v.tie) out.push_back(std::move(v));
                continue;
            }
            v.label = (v.host ? script_name_on(doc, *v.host, asset) : script_display_name(doc, asset)) + " " + stock.node + "." + stock.port + ": ";
            if (!v.editable) v.label += "read-only (" + why_not + ")";
            else if (v.host) v.label += "follows " + actor_label(doc, *v.host) + " (offset in its frame)";
            else if (v.tie) v.label += "tied to " + actor_label(doc, *v.tie);
            else v.label += "untied";
            out.push_back(std::move(v));
        }
    }
    return out;
}

script::PointEditMutant edit_mutant() {
    return overlay().mutant == ScriptPointsMutant::EveryLane ? script::PointEditMutant::EveryLane : script::PointEditMutant::None;
}

// The commands that move `v` to `next`; empty when nothing changes or a lane refuses.
std::vector<persist::AuthoredCommand> point_commands(const model::Document& doc, const ScriptPointView& v, Vec3 next,
                                                     const std::string& label) {
    std::vector<persist::AuthoredCommand> commands;
    auto edits = script::script_point_edits(v.script->facts, v.asset, v.point, next, edit_mutant());
    if (!edits.ok()) return commands;
    for (model::ScriptConstEdit& edit : edits.value()) {
        auto command = persist::author_set_script_const(doc, std::move(edit), label);
        if (!command.ok()) return {};
        commands.push_back(std::move(command.value()));
    }
    return commands;
}

u32 handle_id(const ScriptPointView& v) {
    u32 hash = 2166136261u;
    const auto mix = [&](std::string_view s) {
        for (const char ch : s) hash = (hash ^ static_cast<u8>(ch)) * 16777619u;
    };
    mix(script::hex64(v.asset));
    mix(v.point.node);
    mix(v.point.port);
    return hash;
}

bool in_imgui_frame() {
    const ImGuiContext* context = ImGui::GetCurrentContext();
    return context && context->WithinFrameScope;
}

void draw_points(inspect::OverlayHandleContext& ctx) {
    const model::Document& doc = ctx.document();
    for (const ScriptPointView& v : script_point_views(doc)) {
        Vec3 world = v.world;
        inspect::HandleStyle style;
        style.colour_rgba = !v.editable ? kReadOnlyColour : v.tie ? kTiedColour : kFreeColour;
        style.label = v.label;
        style.locked = !v.editable;
        style.owner = v.tie ? *v.tie : v.host.value_or(ActorId{});
        const inspect::HandleState state = ctx.point(handle_id(v), world, style);
        if ((state == inspect::HandleState::Hover || state == inspect::HandleState::Dragging) && in_imgui_frame()) {
            const QuestValueReach quest = v.editable ? quest_value_reach(current_corpus(), v.asset, v.point.node, v.point.port + ".x") : QuestValueReach{};
            const char*           mark = quest.reach == QuestReach::PcOnly ? "\nPC only. " : quest.why.empty() ? "" : "\n";
            ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%s%s%s", v.label.c_str(), mark, quest.why.c_str()));
        }
        if (state != inspect::HandleState::Released || !v.editable) continue;
        const std::string label = "Move script point " + v.point.node + "." + v.point.port;
        std::vector<persist::AuthoredCommand> commands = point_commands(doc, v, to_local(v.frame, world), label);
        if (commands.empty()) continue;
        if (commands.size() == 1) {
            (void)ctx.submit(std::move(commands.front()), label);
            continue;
        }
        if (auto compound = persist::author_compound(std::move(commands), label); compound.ok())
            (void)ctx.submit(std::move(compound.value()), label);
    }
}

void follow_ties(const model::Document& doc, std::span<const inspect::ActorMove> moves,
                 std::vector<persist::AuthoredCommand>& extra) {
    if (overlay().mutant == ScriptPointsMutant::NoTieHook || moves.empty()) return;
    for (const ScriptPointView& v : collect(doc, moves)) {
        for (const inspect::ActorMove& m : moves) {
            if (m.id != *v.tie) continue;
            const Vec3 next = script::follow_point(v.point.value, m.before, m.after);
            for (persist::AuthoredCommand& command : point_commands(doc, v, next, "Follow script point"))
                extra.push_back(std::move(command));
        }
    }
}

bool overlay_enabled() { return script_points_visible(); }

const inspect::HandleOverlayRegistration      kOverlay{{"Script points", overlay_enabled, draw_points}};
const inspect::TransformDependentRegistration kFollow(follow_ties);

}  // namespace

std::shared_ptr<const StockScriptPoints> stock_script_points(const std::filesystem::path& corpus, u64 asset,
                                                             std::string* why_not) {
    const std::filesystem::path path = script_file(corpus, asset);
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    const auto stamp = ec ? 0 : std::filesystem::last_write_time(path, ec).time_since_epoch().count();
    const std::string key = echo::path_utf8(path) + "|" + std::to_string(ec ? 0 : size) + "|" + std::to_string(stamp);

    OverlayState& s = overlay();
    {
        std::lock_guard lock(s.mutex);
        if (const auto hit = s.cache.find(key); hit != s.cache.end()) {
            if (why_not) *why_not = hit->second.why_not;
            return hit->second.script;
        }
    }
    Loaded loaded;
    // An unreadable file opens as an empty container, which ScriptModule refuses by name.
    auto module = script::ScriptModule::open(read_all(path), script::hex64(asset));
    if (!module.ok()) {
        loaded.why_not = module.diagnostics().empty() ? "the script does not open" : module.diagnostics().front().message;
    } else {
        auto made = std::make_shared<StockScriptPoints>();
        made->asset = asset;
        made->facts = script::lift_constants(module.value());
        made->points = script::script_points(made->facts, module.value().dll());
        loaded.script = std::move(made);
    }
    std::lock_guard lock(s.mutex);
    const auto& stored = s.cache.emplace(key, std::move(loaded)).first->second;
    if (why_not) *why_not = stored.why_not;
    return stored.script;
}

std::vector<ScriptPointView> script_point_views(const model::Document& doc) { return collect(doc, {}); }
u32 script_point_handle_id(const ScriptPointView& v) { return handle_id(v); }

void prepare_script_points(const model::Document& doc) {
    std::vector<u64>      assets;
    std::filesystem::path corpus;
    {
        OverlayState& s = overlay();
        const std::vector<persist::ScriptRow> rows = persist::script_rows(doc);
        std::lock_guard lock(s.mutex);
        corpus = s.corpus;
        if (corpus.empty()) return;
        for (const persist::ScriptRow& row : rows)
            if (row.on && s.asked.insert(row.asset).second) assets.push_back(row.asset);
    }
    struct Work {
        std::vector<u64>         assets;
        std::atomic<std::size_t> next{};
    };
    const auto work = std::make_shared<Work>();
    work->assets = std::move(assets);
    for (std::size_t i = 0; i < std::min<std::size_t>(work->assets.size(), 3); ++i) {
        app_detach([work, corpus] {
            const BelowNormalPriority    quiet;
            const script::ScopedLiftStop stoppable(app_closing);
            try {
                for (std::size_t at = work->next++; at < work->assets.size() && !app_closing && current_corpus() == corpus; at = work->next++) (void)points_of(corpus, work->assets[at]);
            } catch (const script::LiftStopped&) {   // the editor closes
            }
        });
    }
}

void set_script_points_corpus(std::filesystem::path corpus) {
    std::lock_guard lock(overlay().mutex);
    overlay().corpus = std::move(corpus);
    overlay().ready.clear();
    overlay().asked.clear();
}
void set_script_points_visible(bool on) { overlay().visible = on; }
bool script_points_visible() { return overlay().visible; }
void set_script_points_mutant(ScriptPointsMutant mutant) { overlay().mutant = mutant; }

}  // namespace echo::ui
