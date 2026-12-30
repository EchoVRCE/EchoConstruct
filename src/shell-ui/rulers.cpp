#include <ui/rulers.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <utility>

#include <echo/document-model/document.hpp>
#include <ui/play_start.hpp>

namespace echo::ui {
namespace {

constexpr u32 kRulersVersion = 1;

std::string g_mutant;

struct Store {
    RulerSet              set;
    std::filesystem::path project;
    u64                   document{};   // EditorController::document_generation(): changes when another level opens
    bool                  bound{};
    bool                  newer{};   // the sidecar is a newer editor's: never written over
    std::string           unsaved;   // why the sidecar is not written; empty when it is
    std::string           notice;
    ActorId               last_eyes{};
};
Store g_store;

bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

std::string clean_name(std::string_view name) {
    std::string out;
    for (const char ch : name.substr(0, kMaxRulerName)) out.push_back(static_cast<unsigned char>(ch) < 0x20 ? ' ' : ch);
    const std::size_t first = out.find_first_not_of(' ');
    if (first == std::string::npos) return {};
    return out.substr(first, out.find_last_not_of(' ') - first + 1);
}

void relabel(Ruler& r) { r.label = r.name + ": " + distance_text(r.from, r.to); }

Ruler* find_in(RulerSet& set, u32 id) {
    const auto at = std::ranges::find(set.rulers, id, &Ruler::id);
    return at == set.rulers.end() ? nullptr : &*at;
}

std::string_view next_field(std::string_view& line) {
    const std::size_t      tab = line.find('\t');
    const std::string_view field = line.substr(0, tab);
    line = tab == std::string_view::npos ? std::string_view() : line.substr(tab + 1);
    return field;
}

template <class T>
bool number(std::string_view text, T& out) {
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
    return ec == std::errc() && end == text.data() + text.size();
}

void save(Store& s) {
    if (s.project.empty() || s.newer) return;
    const std::filesystem::path path = rulers_path(s.project);
    // Written aside and renamed over, so a failed write leaves the previous file intact.
    std::filesystem::path temp = path;
    temp += ".tmp";
    std::error_code ec;
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << format_rulers(s.set);
        if (!out.flush()) ec = std::make_error_code(std::errc::io_error);
    }
    if (!ec) std::filesystem::rename(temp, path, ec);
    std::string why = ec ? "The rulers could not be saved beside the project (" + ec.message() + "). They stay until the editor closes." : std::string();
    if (why != s.unsaved && !why.empty()) s.notice = why;
    s.unsaved = std::move(why);
}

void load(Store& s) {
    s.unsaved.clear();
    s.newer = false;
    std::ifstream     in(rulers_path(s.project), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::error_code   ec;
    if (!in.is_open() && std::filesystem::exists(rulers_path(s.project), ec)) {
        s.newer = true;   // never written over
        s.unsaved = "Another program held this map's rulers when it was opened, so they are not shown, and rulers kept now are not saved. "
                    "Open the map again.";
        s.notice = s.unsaved;
        return;
    }
    if (text.empty()) return;
    RulerSet read;
    switch (parse_rulers(text, read)) {
        case RulersRead::Ok: s.set = std::move(read); break;
        case RulersRead::Newer:
            s.newer = true;
            s.unsaved = "These rulers were saved by a newer EchoConstruct, so they are not shown here, and rulers kept now are not saved. "
                        "Update EchoConstruct to see them.";
            s.notice = s.unsaved;
            break;
        case RulersRead::NotRulers: break;   // not ours to read; the next change writes a good file
    }
}

Store& bound(const EditorController& c) {
    Store&                       s = g_store;
    const EditorSession&         session = c.session();
    const bool                   open = session.is_open();
    const u64                    document = c.document_generation();
    const std::filesystem::path& project = session.project_path();
    if (s.bound == open && (!open || (s.document == document && s.project.native() == project.native()))) return s;

    // The same document under a new path is this level being saved: its rulers go with it.
    const bool saved = open && s.bound && s.document == document;
    s.bound = open;
    s.document = document;
    s.project = open ? project : std::filesystem::path();
    s.newer = false;
    s.unsaved.clear();
    if (saved) {
        if (!s.set.rulers.empty() || !s.set.shown) save(s);
        return s;
    }
    s.set = {};
    s.last_eyes = ActorId{};
    if (open && !project.empty()) load(s);
    return s;
}

void write_beside(const Store& s, const std::filesystem::path& autosave) {
    Store beside;
    beside.set = s.set;
    beside.project = autosave;
    if (!s.set.rulers.empty()) save(beside);
}

RulerChange refused(std::string why) { return {0, std::move(why)}; }

std::string ends_refusal(Vec3 from, Vec3 to) {
    if (!finite(from) || !finite(to)) return "A ruler's ends are positions in metres; one of these is not a number.";
    if (from.x == to.x && from.y == to.y && from.z == to.z) return "A ruler needs two different points; these are the same point.";
    return {};
}

}  // namespace

void set_view_tools_mutant(std::string_view arm) { g_mutant = arm; }

std::string distance_text(Vec3 a, Vec3 b) {
    const f32 dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
    char text[96];
    std::snprintf(text, sizeof text, "%.2f m (across %.2f m, height %+.2f m)", std::sqrt(dx * dx + dy * dy + dz * dz),
                  std::sqrt(dx * dx + dz * dz), dy);
    return text;
}

f32 ruler_length(const Ruler& r) noexcept {
    const f32 dx = r.to.x - r.from.x, dy = r.to.y - r.from.y, dz = r.to.z - r.from.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

std::filesystem::path rulers_path(const std::filesystem::path& project) {
    std::filesystem::path path = project;
    path += ".rulers";
    return path;
}

std::string format_rulers(const RulerSet& set) {
    std::string out = "rulers\t" + std::to_string(kRulersVersion) + "\n";
    out += std::string("shown\t") + (set.shown ? "1" : "0") + "\n";
    if (g_mutant == "ruler-lost-on-reload") return out;
    char line[256];
    for (const Ruler& r : set.rulers) {
        std::snprintf(line, sizeof line, "ruler\t%u\t%.9g\t%.9g\t%.9g\t%.9g\t%.9g\t%.9g\t", r.id, r.from.x, r.from.y, r.from.z, r.to.x, r.to.y, r.to.z);
        out += line;
        out += r.name;
        out += '\n';
    }
    return out;
}

RulersRead parse_rulers(std::string_view text, RulerSet& out) {
    RulerSet read;
    bool     headed = false;
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        std::string_view  line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view() : text.substr(nl + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const std::string_view what = next_field(line);
        if (!headed) {
            u32 version = 0;
            if (what != "rulers" || !number(next_field(line), version) || version == 0) return RulersRead::NotRulers;
            if (version > kRulersVersion && g_mutant != "newer-sidecar-read") return RulersRead::Newer;
            headed = true;
        } else if (what == "shown") {
            read.shown = next_field(line) != "0";
        } else if (what == "ruler" && read.rulers.size() < kMaxRulers) {
            Ruler r;
            f32*  coords[] = {&r.from.x, &r.from.y, &r.from.z, &r.to.x, &r.to.y, &r.to.z};
            bool  good = number(next_field(line), r.id) && r.id != 0 && find_in(read, r.id) == nullptr;
            for (f32* coord : coords) good = number(next_field(line), *coord) && good;
            if (!good || !ends_refusal(r.from, r.to).empty()) continue;
            r.name = clean_name(line);
            if (r.name.empty()) r.name = "Ruler " + std::to_string(r.id);
            relabel(r);
            read.next_id = std::max(read.next_id, r.id + 1);
            read.rulers.push_back(std::move(r));
        }
    }
    if (!headed) return RulersRead::NotRulers;
    out = std::move(read);
    return RulersRead::Ok;
}

void write_rulers_beside(const EditorController& c, const std::filesystem::path& autosave) { write_beside(bound(c), autosave); }

void read_rulers_beside(const EditorController& c, const std::filesystem::path& autosave) {
    Store&                      s = bound(c);
    const std::filesystem::path project = std::exchange(s.project, autosave);
    load(s);
    s.project = project;
}

const RulerSet& rulers(const EditorController& c) { return bound(c).set; }

const Ruler* find_ruler(const EditorController& c, u32 id) { return find_in(bound(c).set, id); }

RulerChange keep_ruler(const EditorController& c, Vec3 from, Vec3 to, std::string_view name) {
    Store& s = bound(c);
    if (!s.bound) return refused("Open a level first.");
    if (std::string why = ends_refusal(from, to); !why.empty()) return refused(std::move(why));
    if (s.set.rulers.size() >= kMaxRulers) {
        return refused("This level already keeps " + std::to_string(kMaxRulers) + " rulers. Remove one you no longer need first.");
    }
    Ruler r;
    r.id = s.set.next_id++;
    r.name = clean_name(name);
    if (r.name.empty()) r.name = "Ruler " + std::to_string(r.id);
    r.from = from;
    r.to = to;
    relabel(r);
    s.set.rulers.push_back(std::move(r));
    save(s);
    return {s.set.rulers.back().id, {}};
}

RulerChange edit_ruler(const EditorController& c, u32 id, const RulerEdit& edit) {
    Store& s = bound(c);
    Ruler* r = find_in(s.set, id);
    if (r == nullptr) return refused("That ruler is no longer kept.");
    const Vec3 from = edit.from.value_or(r->from), to = edit.to.value_or(r->to);
    if (std::string why = ends_refusal(from, to); !why.empty()) return refused(std::move(why));
    if (edit.name) {
        std::string name = clean_name(*edit.name);
        if (name.empty()) return refused("A ruler's name cannot be empty.");
        r->name = std::move(name);
    }
    r->from = from;
    r->to = to;
    relabel(*r);
    save(s);
    return {id, {}};
}

bool remove_ruler(const EditorController& c, u32 id) {
    Store& s = bound(c);
    if (std::erase_if(s.set.rulers, [id](const Ruler& r) { return r.id == id; }) == 0) return false;
    save(s);
    return true;
}

void show_rulers(const EditorController& c, bool shown) {
    Store& s = bound(c);
    if (!s.bound || s.set.shown == shown) return;
    s.set.shown = shown;
    save(s);
}

std::string_view rulers_unsaved_reason(const EditorController& c) { return bound(c).unsaved; }

std::string take_rulers_notice() { return std::exchange(g_store.notice, {}); }

PlayerEyes player_eyes(ActorId spawn, const Trs& pose) noexcept {
    const Quat& q = pose.rot;
    // The spawn's +Z turned by its rotation, flattened: a headset view has no roll and starts level.
    const f32  forward_x = 2.f * (q.x * q.z + q.w * q.y), forward_z = 1.f - 2.f * (q.x * q.x + q.y * q.y);
    PlayerEyes eyes;
    eyes.spawn = spawn;
    eyes.eye = {pose.pos.x, pose.pos.y + (g_mutant == "eyes-at-feet" ? 0.f : kPlayerEyeHeight), pose.pos.z};
    eyes.yaw = forward_x == 0.f && forward_z == 0.f ? 0.f : std::atan2(forward_x, forward_z);
    return eyes;
}

PlayerEyesChoice player_eyes_at(const EditorController& c, std::optional<ActorId> chosen, bool visit) {
    if (!c.session().is_open()) return {std::nullopt, "Open a level first."};
    Store&                         s = bound(c);
    const std::vector<SpawnChoice> spawns = play_start_spawns(c.document());
    if (spawns.empty()) return {std::nullopt, "This level has no spawn points yet. Add one from the Gamemode setup, then look through its eyes."};
    ActorId spawn{};
    if (chosen) {
        if (std::ranges::find(spawns, *chosen, &SpawnChoice::actor) == spawns.end()) {
            return {std::nullopt, "That object is not a spawn point. Select a spawn point, or choose none to visit them in turn."};
        }
        spawn = *chosen;
    } else {
        const auto last = std::ranges::find(spawns, s.last_eyes, &SpawnChoice::actor);
        spawn = last == spawns.end() || std::next(last) == spawns.end() ? spawns.front().actor : std::next(last)->actor;
    }
    const model::Actor* actor = model::find_actor(c.document(), spawn);
    if (actor == nullptr) return {std::nullopt, "That spawn point is no longer in the level."};
    if (visit) s.last_eyes = spawn;
    PlayerEyes eyes = player_eyes(spawn, actor->transform);
    eyes.team = std::ranges::find(spawns, spawn, &SpawnChoice::actor)->team_name;
    return {eyes, {}};
}

namespace {
std::optional<PlayerEyesRequest> g_eyes_request;
}

void request_player_eyes(const PlayerEyesRequest& request) { g_eyes_request = request; }
std::optional<PlayerEyesRequest> take_player_eyes_request() { return std::exchange(g_eyes_request, std::nullopt); }

bool clip_in_front(Vec3 eye, Vec3 forward, f32 near_distance, WireSegment& line) noexcept {
    const auto depth = [&](Vec3 p) { return (p.x - eye.x) * forward.x + (p.y - eye.y) * forward.y + (p.z - eye.z) * forward.z - near_distance; };
    const f32 a = depth(line.a), b = depth(line.b);
    if (a < 0.f && b < 0.f) return false;
    if (a >= 0.f && b >= 0.f) return true;
    const f32  t = a / (a - b);
    const Vec3 cut{line.a.x + (line.b.x - line.a.x) * t, line.a.y + (line.b.y - line.a.y) * t, line.a.z + (line.b.z - line.a.z) * t};
    (a < 0.f ? line.a : line.b) = cut;
    return true;
}

std::array<WireSegment, kGhostSegments> player_ghost_wire(Vec3 feet) noexcept {
    constexpr f32 kTau = 6.2831853f;
    constexpr f32 r = kPlayerRadius;
    std::array<WireSegment, kGhostSegments> wire;
    std::size_t                             n = 0;
    const auto point = [feet](f32 x, f32 y, f32 z) { return Vec3{feet.x + x, feet.y + y, feet.z + z}; };
    const auto ring = [&](f32 height) {
        for (std::size_t i = 0; i < kGhostRingSteps; ++i) {
            const f32 a = kTau * static_cast<f32>(i) / kGhostRingSteps, b = kTau * static_cast<f32>(i + 1) / kGhostRingSteps;
            wire[n++] = {point(r * std::cos(a), height, r * std::sin(a)), point(r * std::cos(b), height, r * std::sin(b))};
        }
    };
    ring(r);
    ring(kPlayerHeight - r);
    ring(kPlayerEyeHeight);
    for (const auto [x, z] : {std::pair{r, 0.f}, std::pair{-r, 0.f}, std::pair{0.f, r}, std::pair{0.f, -r}}) {
        wire[n++] = {point(x, r, z), point(x, kPlayerHeight - r, z)};
    }
    // Half circles over the head and under the feet, one in each upright plane.
    constexpr std::size_t half = kGhostRingSteps / 2;
    for (const bool head : {true, false}) {
        const f32 centre = head ? kPlayerHeight - r : r, up = head ? 1.f : -1.f;
        for (const bool along_x : {true, false}) {
            for (std::size_t i = 0; i < half; ++i) {
                const f32 a = kTau * 0.5f * static_cast<f32>(i) / half, b = kTau * 0.5f * static_cast<f32>(i + 1) / half;
                const f32 ha = r * std::cos(a), hb = r * std::cos(b);
                wire[n++] = {point(along_x ? ha : 0.f, centre + up * r * std::sin(a), along_x ? 0.f : ha),
                             point(along_x ? hb : 0.f, centre + up * r * std::sin(b), along_x ? 0.f : hb)};
            }
        }
    }
    return wire;
}

}  // namespace echo::ui
