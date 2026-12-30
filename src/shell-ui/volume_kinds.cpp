#include <echo/foundation/primitives.hpp>
#include <ui/volume_kinds.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <mutex>
#include <sstream>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/zone_frames.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <ui/controller.hpp>
#include <ui/handle_math.hpp>
#include <ui/place_tools.hpp>

namespace echo::ui::volumes {
namespace {

detail::VolumeMutant g_mutant = detail::VolumeMutant::None;

struct Table {
    std::vector<VolumeKind> kinds;
    bool                    loaded{};
};
Table& table() {
    static Table t;
    return t;
}

Diagnostic refused(std::string code, std::string message) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}};
}

std::vector<std::string_view> split(std::string_view line, char sep) {
    std::vector<std::string_view> out;
    for (std::size_t start = 0;;) {
        const std::size_t end = line.find(sep, start);
        out.push_back(line.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
        if (end == std::string_view::npos) return out;
        start = end + 1;
    }
}

bool valid_key(std::string_view key) {
    return !key.empty() && std::ranges::all_of(key, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; });
}

std::optional<f32> parse_real(std::string_view text) {
    f32 v{};
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
    if (ec != std::errc{} || end != text.data() + text.size() || !std::isfinite(v)) return std::nullopt;
    return v;
}

std::optional<Vec3> parse_half(std::string_view cell) {
    const std::vector<std::string_view> parts = split(cell, ',');
    if (parts.size() != 3) return std::nullopt;
    Vec3 out{};
    f32* axes[] = {&out.x, &out.y, &out.z};
    for (std::size_t i = 0; i < 3; ++i) {
        const std::optional<f32> v = parse_real(parts[i]);
        if (!v || *v <= 0.f) return std::nullopt;
        *axes[i] = *v;
    }
    return out;
}

bool known_route(std::string_view route) {
    constexpr std::string_view kRoutes[] = {"reverb_zone", "culling_zone", "land_zone_arena", "land_zone_combat", "capture_point"};
    return std::ranges::find(kRoutes, route) != std::end(kRoutes);
}

std::string cell(std::string_view c) { return c == "-" ? std::string() : std::string(c); }

// The must-fail lever that misreads the table.
evidence::Evidence as_parsed(std::string_view key, evidence::Evidence e) {
    using enum detail::VolumeMutant;
    if (g_mutant == PlayerGravityReverted && key == "player_gravity") return evidence::Evidence::Assumed;
    return e;
}

std::optional<evidence::Evidence> row_gate(std::string_view row_key) {
    const VolumeKind* kind = volume_kind(row_key);
    if (kind == nullptr) return std::nullopt;
    return kind->evidence;
}
const evidence::RowGateRegistration kVolumeGate{"volume", &row_gate};

std::optional<evidence::StarterKind> starter_kind(std::string_view starter) {
    if (!starter.starts_with("fw_")) return std::nullopt;
    for (const VolumeKind& k : volume_kinds())
        if (k.starter == starter) return evidence::StarterKind{k.key, k.why};
    return std::nullopt;
}
const evidence::StarterKindRegistration kVolumeStarters{&starter_kind};

Vec3 rotate(const Quat& q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const auto cross = [](Vec3 a, Vec3 b) { return Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; };
    const Vec3 t  = cross(u, v);
    const Vec3 t2{2.f * t.x, 2.f * t.y, 2.f * t.z};
    const Vec3 c  = cross(u, t2);
    return {v.x + q.w * t2.x + c.x, v.y + q.w * t2.y + c.y, v.z + q.w * t2.z + c.z};
}

// The rotation whose local axes are the columns x, y, z (orthonormal, right-handed).
Quat from_axes(Vec3 x, Vec3 y, Vec3 z) {
    const f32 trace = x.x + y.y + z.z;
    if (trace > 0.f) {
        const f32 s = std::sqrt(trace + 1.f) * 2.f;
        return {(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25f * s};
    }
    if (x.x > y.y && x.x > z.z) {
        const f32 s = std::sqrt(1.f + x.x - y.y - z.z) * 2.f;
        return {0.25f * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s};
    }
    if (y.y > z.z) {
        const f32 s = std::sqrt(1.f + y.y - x.x - z.z) * 2.f;
        return {(y.x + x.y) / s, 0.25f * s, (z.y + y.z) / s, (z.x - x.z) / s};
    }
    const f32 s = std::sqrt(1.f + z.z - x.x - y.y) * 2.f;
    return {(z.x + x.z) / s, (z.y + y.z) / s, 0.25f * s, (x.y - y.x) / s};
}

Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
f32  length(Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }
Vec3 lerp_half(Vec3 a, Vec3 b) { return {(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, (a.z + b.z) * 0.5f}; }

Vec3 face(const Obb& box, f32 sign) { return [&] { const Vec3 o = rotate(box.rot, Vec3{sign * box.half.x, 0.f, 0.f}); return Vec3{box.pos.x + o.x, box.pos.y + o.y, box.pos.z + o.z}; }(); }

constexpr f32 kFaceMeet = 1e-3f;   // metres: faces closer than this meet

}  // namespace

Result<std::vector<VolumeKind>> parse_volume_kinds(std::string_view tsv) {
    constexpr std::string_view kHeader = "key\tlabel\ticon\tbase\tcomponent\tstarter\tshapes\thalf_size\tdefaults\tevidence\tingame\twhy";
    std::vector<VolumeKind> kinds;
    std::vector<Diagnostic> problems;
    bool                    header = false;
    u32                     line_no = 0;
    for (std::string_view rest = tsv; !rest.empty();) {
        const std::size_t nl = rest.find('\n');
        std::string_view  line = rest.substr(0, nl);
        rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        const std::string at = "volume_kinds.tsv:" + std::to_string(line_no) + ": ";
        if (!header) {
            if (line != kHeader) return std::vector<Diagnostic>{refused("VOLKIND.DATA.HEADER", at + "the header row is not \"" + std::string(kHeader) + "\".")};
            header = true;
            continue;
        }
        const std::vector<std::string_view> c = split(line, '\t');
        if (c.size() != 12) {
            problems.push_back(refused("VOLKIND.DATA.COLUMNS", at + "a row has " + std::to_string(c.size()) + " columns, not 12."));
            continue;
        }
        VolumeKind k;
        k.key = std::string(c[0]);
        if (!valid_key(k.key)) { problems.push_back(refused("VOLKIND.DATA.KEY", at + "the key \"" + k.key + "\" is not [a-z0-9_]+.")); continue; }
        if (std::ranges::any_of(kinds, [&](const VolumeKind& e) { return e.key == k.key; })) {
            problems.push_back(refused("VOLKIND.DATA.DUPLICATE", at + "the key \"" + k.key + "\" is listed twice."));
            continue;
        }
        k.label = std::string(c[1]);
        k.icon  = cell(c[2]);
        if (k.label.empty() || k.label == "-") { problems.push_back(refused("VOLKIND.DATA.LABEL", at + k.key + " has no label.")); continue; }
        if (c[3] == "component") k.base = Base::Component;
        else if (c[3] == "scripted") k.base = Base::Scripted;
        else if (c[3] == "route") k.base = Base::Route;
        else if (c[3] == "path") k.base = Base::Path;
        else { problems.push_back(refused("VOLKIND.DATA.BASE", at + k.key + ": base \"" + std::string(c[3]) + "\" is not component, scripted, route or path.")); continue; }
        k.component = cell(c[4]);
        const std::string starter = cell(c[5]);
        if (k.base == Base::Route) k.route = starter;
        else k.starter = starter;
        if (c[6] == "box") k.shapes = ShapeSet::Box;
        else if (c[6] == "sphere") k.shapes = ShapeSet::Sphere;
        else if (c[6] == "box_or_sphere") k.shapes = ShapeSet::BoxOrSphere;
        else if (c[6] == "none") k.shapes = ShapeSet::None;
        else { problems.push_back(refused("VOLKIND.DATA.SHAPES", at + k.key + ": shapes \"" + std::string(c[6]) + "\" is not box, sphere, box_or_sphere or none.")); continue; }
        const std::optional<Vec3> half = parse_half(c[7]);
        if (!half) { problems.push_back(refused("VOLKIND.DATA.HALF_SIZE", at + k.key + ": half_size is not three positive numbers x,y,z.")); continue; }
        k.half_size = *half;
        if (c[8] != "-") {
            bool bad = false;
            for (const std::string_view pair : split(c[8], ';')) {
                const std::size_t eq = pair.find('=');
                if (eq == 0 || eq == std::string_view::npos || eq + 1 == pair.size()) { bad = true; break; }
                k.defaults.emplace_back(std::string(pair.substr(0, eq)), std::string(pair.substr(eq + 1)));
            }
            if (bad) { problems.push_back(refused("VOLKIND.DATA.DEFAULTS", at + k.key + ": defaults are not field=value;...")); continue; }
        }
        const std::optional<evidence::Evidence> ev = evidence::parse(c[9]);
        if (!ev) { problems.push_back(refused("VOLKIND.DATA.EVIDENCE", at + k.key + ": evidence \"" + std::string(c[9]) + "\" is not V, R or A.")); continue; }
        k.evidence = as_parsed(k.key, *ev);
        k.ingame   = cell(c[10]);
        k.why      = cell(c[11]);
        k.description = k.why;
        const bool needs_component = k.base != Base::Route;
        if (needs_component && k.component.empty()) { problems.push_back(refused("VOLKIND.DATA.COMPONENT", at + k.key + " names no component.")); continue; }
        if (!needs_component && !k.component.empty()) { problems.push_back(refused("VOLKIND.DATA.COMPONENT", at + k.key + ": a route row names no component.")); continue; }
        // An Assumed row is never offered, so it may wait for its starter.
        if ((k.base == Base::Scripted || k.base == Base::Path) && k.starter.empty() && k.evidence != evidence::Evidence::Assumed) {
            problems.push_back(refused("VOLKIND.DATA.STARTER", at + k.key + " names no starter."));
            continue;
        }
        if (k.base == Base::Route && !known_route(k.route)) {
            problems.push_back(refused("VOLKIND.DATA.ROUTE", at + k.key + ": route \"" + k.route + "\" is not one the editor places."));
            continue;
        }
        if (k.evidence != evidence::Evidence::Verified && k.ingame.empty()) {
            problems.push_back(refused("VOLKIND.DATA.INGAME", at + k.key + " is not checked yet, so it names the in-game check that will."));
            continue;
        }
        if (k.evidence != evidence::Evidence::Verified && k.why.empty()) {
            problems.push_back(refused("VOLKIND.DATA.WHY", at + k.key + " is not offered with the switch off, so it says why."));
            continue;
        }
        kinds.push_back(std::move(k));
    }
    if (!header) problems.push_back(refused("VOLKIND.DATA.HEADER", "volume_kinds.tsv: no header row."));
    if (!problems.empty()) return problems;
    return kinds;
}

Status load_volume_kinds(const std::filesystem::path& data_dir) {
    const std::filesystem::path file = data_dir / "objects" / "volume_kinds.tsv";
    std::ifstream in(file, std::ios::binary);
    if (!in) return Status(std::vector<Diagnostic>{refused("VOLKIND.DATA.MISSING", "volume_kinds.tsv is missing beside the editor (" + echo::path_utf8(file.filename()) + "); no volume kind can be placed.")});
    std::ostringstream text;
    text << in.rdbuf();
    Result<std::vector<VolumeKind>> parsed = parse_volume_kinds(text.str());
    Table& t = table();
    t.loaded = true;
    if (!parsed.has_value()) {
        t.kinds.clear();
        return Status(std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end()));
    }
    t.kinds = std::move(parsed.value());
    return {};
}

std::span<const VolumeKind> volume_kinds() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (!table().loaded) (void)load_volume_kinds(EditorController::data_folder_with("objects"));
    });
    return table().kinds;
}

const VolumeKind* volume_kind(std::string_view key) {
    for (const VolumeKind& k : volume_kinds())
        if (k.key == key) return &k;
    return nullptr;
}

std::string gate_of(std::string_view kind_key) { return std::string(kGatePrefix) + std::string(kind_key); }

std::string not_offered_why(const VolumeKind& kind) {
    return kind.offered() ? std::string() : kind.why;
}

Result<model::ComponentInstance> scratch_component(const VolumeKind& kind) {
    const CsNameHash system = codecs::system_of_type(kind.component);
    const codecs::CrEmitter* emitter = system != CsNameHash{} ? codecs::cr_emitter_for_system(system) : nullptr;
    if (emitter == nullptr)
        return std::vector<Diagnostic>{refused("VOLKIND.NO_EMITTER", kind.label + " cannot be made from scratch: this editor build cannot write " + kind.component + ".")};
    Result<model::ComponentInstance> made = [&]() -> Result<model::ComponentInstance> {
        if (kind.component == "CEventCRWin10") return trigger_volume_component();
        model::ComponentInstance init;
        init.system = system;
        init.fields = codecs::default_record_fields(*emitter);
        return init;
    }();
    if (!made.has_value()) return made;
    model::ComponentInstance row = std::move(made.value());
    for (const auto& [name, text] : kind.defaults) {
        const std::optional<FieldId> id = codecs::record_field_id(system, name);
        const auto held = id ? std::ranges::find_if(row.fields, [&](const auto& f) { return f.first == *id; }) : row.fields.end();
        if (held == row.fields.end())
            return std::vector<Diagnostic>{refused("VOLKIND.DATA.DEFAULTS", "volume_kinds.tsv: " + kind.key + " sets " + name + ", which " + kind.component + " does not have.")};
        model::FieldValue& v = held->second;
        const std::optional<f32> number = parse_real(text);
        if (!number) return std::vector<Diagnostic>{refused("VOLKIND.DATA.DEFAULTS", "volume_kinds.tsv: " + kind.key + "'s " + name + " is not a number.")};
        if (auto* f = std::get_if<f32>(&v.v)) *f = *number;
        else if (auto* i = std::get_if<i32>(&v.v)) *i = static_cast<i32>(*number);
        else if (auto* u = std::get_if<u32>(&v.v)) *u = static_cast<u32>(std::max(0.f, *number));
        else return std::vector<Diagnostic>{refused("VOLKIND.DATA.DEFAULTS", "volume_kinds.tsv: " + kind.key + "'s " + name + " is not a number field.")};
    }
    if (kind.shapes == ShapeSet::None || g_mutant == detail::VolumeMutant::ScratchNoShape) return row;
    Result<model::NestedTable> boxes = model::read_nested(row, "boxes");
    if (!boxes.has_value()) return std::vector<Diagnostic>{refused("VOLKIND.NO_SHAPE", kind.component + " has no boxes table to hold the volume's shape.")};
    model::NestedTable table = std::move(boxes.value());
    model::FieldValue centre, orientation, half;
    centre.kind      = registry::ValueKind::Vec3;
    centre.v         = Vec3{0.f, 0.f, 0.f};
    orientation.kind = registry::ValueKind::Quat;
    orientation.v    = Quat{0.f, 0.f, 0.f, 1.f};
    half.kind        = registry::ValueKind::Vec3;
    half.v           = kind.half_size;
    model::NestedRow box;
    box.leaves = {{"Position", centre}, {"Orientation", orientation}, {"HalfSize", half}};
    table.rows.clear();
    table.rows.push_back(std::move(box));
    return model::write_nested(row, table);
}

std::optional<PlacedKind> volume_kind_of(const model::Document& doc, const model::Actor& actor) {
    const u64 key = static_cast<u64>(actor.nodeid);
    const auto& records = doc.feature_origins;   // sorted by (subject, key, gate)
    auto at = std::ranges::lower_bound(records, std::tuple{model::FeatureOrigin::Subject::Actor, key, std::string_view(kGatePrefix)}, std::less<>{},
                                       [](const model::FeatureOrigin& r) { return std::tuple{r.subject, r.key, std::string_view(r.gate)}; });
    std::optional<PlacedKind> first;
    std::vector<std::string>  kinds;
    for (; at != records.end() && at->subject == model::FeatureOrigin::Subject::Actor && at->key == key; ++at) {
        if (!at->gate.starts_with(kGatePrefix)) break;
        PlacedKind placed{at->gate.substr(kGatePrefix.size()), at->graph, at->group, at->index, {}};
        if (at->group != 0) return placed;
        if (std::ranges::find(kinds, placed.key) == kinds.end()) kinds.push_back(placed.key);
        if (!first) first = std::move(placed);
    }
    if (kinds.size() > 1 && g_mutant != detail::VolumeMutant::UnknownAsFirst) return PlacedKind{{}, {}, 0, 0, std::move(kinds)};
    if (first) return first;
    if (g_mutant == detail::VolumeMutant::KindByShape && !actor.components.empty()) {
        static const CsNameHash kEvent = codecs::system_of_type("CEventCRWin10");
        if (std::ranges::any_of(actor.components, [](const model::ComponentInstance& c) { return c.system == kEvent; })) return PlacedKind{"push", {}, 0, 0};
    }
    return std::nullopt;
}

std::string placed_label(const PlacedKind& placed) {
    if (const VolumeKind* kind = volume_kind(placed.key)) return kind->label;
    std::string out = "Volume (kind not known)";
    for (std::size_t i = 0; i < placed.candidates.size(); ++i) {
        out += i == 0 ? ": could be " : i + 1 == placed.candidates.size() ? " or " : ", ";
        const VolumeKind* kind = volume_kind(placed.candidates[i]);
        out += kind != nullptr ? kind->label : placed.candidates[i];
    }
    return out;
}

std::optional<Obb> zone_box(const model::Actor& actor) {
    static const CsNameHash kEvent = codecs::system_of_type("CEventCRWin10");
    const auto row = std::ranges::find(actor.components, kEvent, &model::ComponentInstance::system);
    if (row == actor.components.end()) return std::nullopt;
    Result<model::NestedTable> boxes = model::read_nested(*row, "boxes");
    if (!boxes.has_value() || boxes.value().rows.empty()) return std::nullopt;
    Vec3 local{}, half{};
    Quat turn{0.f, 0.f, 0.f, 1.f};
    for (const auto& [name, value] : boxes.value().rows.front().leaves) {
        if (name == "Position") { if (const Vec3* v = std::get_if<Vec3>(&value.v)) local = *v; }
        else if (name == "HalfSize") { if (const Vec3* v = std::get_if<Vec3>(&value.v)) half = *v; }
        else if (name == "Orientation") { if (const Quat* q = std::get_if<Quat>(&value.v)) turn = *q; }
    }
    // Asked of the maker's own path zones only, which have no import pose.
    return codecs::zone_box_world(codecs::zone_view_reference(nullptr, actor, *row), actor.transform, {local, turn, half});
}

Result<std::vector<Obb>> path_zone_boxes(std::span<const Vec3> points, f32 half_up, f32 half_across) {
    if (points.size() < 2) return std::vector<Diagnostic>{refused("VOLKIND.PATH.SHORT", "A push path needs at least two points.")};
    if (points.size() > kPathMaxPoints)
        return std::vector<Diagnostic>{refused("VOLKIND.PATH.LONG", "A push path takes at most " + std::to_string(kPathMaxPoints) + " points (one script per segment).")};
    std::vector<Obb> out;
    out.reserve(points.size() - 1);
    for (std::size_t n = 0; n + 1 < points.size(); ++n) {
        const Vec3 along = sub(points[n + 1], points[n]);
        const f32  len = length(along);
        if (len < kFaceMeet)
            return std::vector<Diagnostic>{refused("VOLKIND.PATH.SHORT", "Points " + std::to_string(n + 1) + " and " + std::to_string(n + 2) + " of the push path are in the same place.")};
        const Vec3 x{along.x / len, along.y / len, along.z / len};
        // World up is +Y (rulers.hpp:113, the player capsule; FWR-24 erratum to "up kept as +Z"); a vertical
        // segment takes world +Z instead.
        const Vec3 up = std::fabs(x.y) > 0.999f ? Vec3{0.f, 0.f, 1.f} : Vec3{0.f, 1.f, 0.f};
        const f32  d = up.x * x.x + up.y * x.y + up.z * x.z;
        Vec3       y{up.x - d * x.x, up.y - d * x.y, up.z - d * x.z};
        const f32  yl = length(y);
        y = {y.x / yl, y.y / yl, y.z / yl};
        const Vec3 z{x.y * y.z - x.z * y.y, x.z * y.x - x.x * y.z, x.x * y.y - x.y * y.x};
        f32 half_len = len * 0.5f;
        if (g_mutant == detail::VolumeMutant::PathGap) half_len *= 0.95f;
        out.push_back(Obb{lerp_half(points[n], points[n + 1]), from_axes(x, y, z), Vec3{half_len, half_up, half_across}});
    }
    return out;
}

PathPoints path_points_of(std::span<const std::optional<Obb>> zones) {
    PathPoints out;
    if (zones.empty()) return out;
    out.points.reserve(zones.size() + 1);
    for (std::size_t p = 0; p <= zones.size(); ++p) {
        const std::optional<Obb>& before = p > 0 ? zones[p - 1] : std::nullopt;
        const std::optional<Obb>& after  = p < zones.size() ? zones[p] : std::nullopt;
        if (before && after) {
            const Vec3 end = face(*before, 1.f), start = face(*after, -1.f);
            if (length(sub(end, start)) > kFaceMeet) {
                out.gaps.push_back(static_cast<u32>(p));
                out.points.push_back(lerp_half(end, start));
            } else {
                out.points.push_back(end);
            }
        } else if (before || after) {
            out.points.push_back(before ? face(*before, 1.f) : face(*after, -1.f));
            if (p > 0 && p < zones.size()) out.gaps.push_back(static_cast<u32>(p));   // a deleted neighbour
        } else {
            // Two deleted zones in a row: the point is gone; keep the one before so indices stay put.
            out.points.push_back(out.points.empty() ? Vec3{} : out.points.back());
            out.gaps.push_back(static_cast<u32>(p));
        }
    }
    return out;
}

std::optional<PlacedPath> placed_path(const model::Document& doc, u64 group) {
    if (group == 0) return std::nullopt;
    // Records sort by subject and key, not group, so the group's members are found in one pass.
    std::vector<std::pair<u32, u64>> members;   // (index, nodeid)
    for (const model::FeatureOrigin& r : doc.feature_origins)
        if (r.subject == model::FeatureOrigin::Subject::Actor && r.group == group && r.gate.starts_with(kGatePrefix)) members.emplace_back(r.index, r.key);
    if (members.empty()) return std::nullopt;
    std::ranges::sort(members);
    PlacedPath path;
    path.group = group;
    std::vector<std::optional<Obb>> boxes(members.back().first + 1);
    for (const auto& [index, nodeid] : members) {
        const model::Actor* zone = model::find_actor_by_nodeid(doc, ActorNameHash{nodeid});
        if (zone == nullptr) continue;
        path.zones.push_back(zone->id);
        boxes[index] = zone_box(*zone);
    }
    if (path.zones.empty()) return std::nullopt;
    PathPoints points = path_points_of(boxes);
    if (g_mutant != detail::VolumeMutant::PathPointsLost) path.points = std::move(points.points);
    path.gaps = std::move(points.gaps);
    return path;
}

namespace detail {
void         set_volume_mutant(VolumeMutant m) noexcept { g_mutant = m; }
VolumeMutant volume_mutant() noexcept { return g_mutant; }
void set_volume_kinds_for_test(std::vector<VolumeKind> kinds) {
    (void)volume_kinds();   // run the one load first, so it cannot replace the test's table later
    table().kinds  = std::move(kinds);
    table().loaded = true;
}
}  // namespace detail

}  // namespace echo::ui::volumes
