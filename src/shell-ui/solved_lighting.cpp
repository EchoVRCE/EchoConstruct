#include <ui/solved_lighting.hpp>
#include <ui/finding_text.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iterator>
#include <ostream>
#include <set>
#include <unordered_map>

#include <windows.h>

#include <echo/codecs/scene_resource.hpp>
#include <echo/persistence/journal_lights.hpp>
#include <ui/derived_lighting.hpp>
#include <ui/light_defaults.hpp>
#include <echo/foundation/hex_key.hpp>

namespace echo::ui {
namespace {

constexpr std::string_view kFormat = "solved_lighting\t1";

struct LightKey {
    u64 engine_id;
    u32 ordinal;
};

std::vector<LightKey> light_keys(const model::Document& doc) {
    std::unordered_map<u64, u32> seen;
    std::vector<LightKey> keys;
    keys.reserve(doc.lights.size());
    for (const model::SceneLight& light : doc.lights) {
        const u64 id = model::light_engine_id(light);
        keys.push_back({id, seen[id]++});
    }
    return keys;
}

const char* use_name(model::LightUse use) {
    switch (use) {
        case model::LightUse::Both:        return "both";
        case model::LightUse::RuntimeOnly: return "runtime";
        case model::LightUse::BakedOnly:   return "baked";
    }
    return "?";
}

std::optional<model::LightUse> use_named(std::string_view name) {
    if (name == "both") return model::LightUse::Both;
    if (name == "runtime") return model::LightUse::RuntimeOnly;
    if (name == "baked") return model::LightUse::BakedOnly;
    return std::nullopt;
}

void put(std::ostream& out, f32 v) {
    char buf[32];
    const auto end = std::to_chars(buf, buf + sizeof buf, v).ptr;   // shortest text that reads back to the same bits
    out << '\t';
    out.write(buf, end - buf);
}
void put(std::ostream& out, u64 v) { out << '\t' << v; }

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> cells;
    std::size_t start = 0;
    for (std::size_t tab; (tab = line.find('\t', start)) != std::string_view::npos; start = tab + 1)
        cells.push_back(line.substr(start, tab - start));
    cells.push_back(line.substr(start));
    return cells;
}

template <class T>
bool read(std::string_view cell, T& value, int base = 10) {
    std::from_chars_result r;
    if constexpr (std::is_floating_point_v<T>) r = std::from_chars(cell.data(), cell.data() + cell.size(), value);
    else r = std::from_chars(cell.data(), cell.data() + cell.size(), value, base);
    return r.ec == std::errc{} && r.ptr == cell.data() + cell.size();
}

bool same_sky(const model::SkySettings& a, const model::SkySettings& b) {
    return a.colour_linear.x == b.colour_linear.x && a.colour_linear.y == b.colour_linear.y && a.colour_linear.z == b.colour_linear.z
           && a.intensity == b.intensity;
}

Diagnostic refusal(std::string why) { return {Severity::Blocking, "SOLVED.LIGHTING", std::move(why), "solved lighting", {}}; }

Result<model::SceneLight> build_derived_light(const std::string& level, const SolvedDerivedLight& d) {
    Result<model::SceneLight> made =
        new_scene_light(d.fields.kind, model::LightUse::BakedOnly, false, d.name, model::mint_light_engine_id(level, d.name));
    if (!made.has_value()) return made;
    model::SceneLight& light = made.value();
    if (const Status written = model::write_fields(light, d.fields); !written.ok())
        return Result<model::SceneLight>(std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end()));
    if (d.fields.kind == LightKind::Spot) {
        // The prototype fades in over the first metres of its axis; a derived spot lights what stands right beside it.
        constexpr f32 kFadeIn = 0.01f;
        std::memcpy(light.row.data() + offsetof(codecs::SceneLight, offset_dist), &kFadeIn, sizeof kFadeIn);
    }
    light.pose.pos = d.position;
    light.pose.rot = d.rotation;
    return made;
}

bool same_pose(const Transform& a, const Transform& b) {
    return a.pos.x == b.pos.x && a.pos.y == b.pos.y && a.pos.z == b.pos.z && a.rot.x == b.rot.x && a.rot.y == b.rot.y && a.rot.z == b.rot.z
           && a.rot.w == b.rot.w;
}

// The document's row also holds the light's place in the level, a second copy of its pose.
bool same_row_but_pose(model::SceneLight a, const model::SceneLight& b) {
    using Row = codecs::SceneLight;
    const auto take_from_b = [&](std::size_t at, std::size_t bytes) { std::memcpy(a.row.data() + at, b.row.data() + at, bytes); };
    take_from_b(offsetof(Row, position), sizeof(Row::position));
    take_from_b(offsetof(Row, orientation), sizeof(Row::orientation));
    take_from_b(offsetof(Row, direction), sizeof(Row::direction));
    return a.row == b.row;
}

std::optional<SolvedLighting> read_solved_lighting(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::nullopt;
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    Result<SolvedLighting> s = parse_solved_lighting(text);
    return s.has_value() ? std::optional(std::move(s.value())) : std::nullopt;
}

}  // namespace

std::filesystem::path shipped_solved_lighting_dir() {
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) return {};
    const std::filesystem::path dir = std::filesystem::path(exe).parent_path();
    std::error_code ec;
    if (std::filesystem::is_directory(dir / "bake" / "solved_lighting", ec)) return dir / "bake" / "solved_lighting";
    std::filesystem::path up = dir;
    for (int level = 0; level < 6 && up.has_relative_path(); ++level, up = up.parent_path())
        if (std::filesystem::is_directory(up / "data" / "solved_lighting", ec)) return up / "data" / "solved_lighting";
    return {};
}

std::string solved_lighting_from(const model::Document& stock, const model::Document& fitted, std::string_view level,
                                 SolvedLighting& out, const DerivedLightTags* tags) {
    if (stock.lights.size() > fitted.lights.size())
        return "the stock import has " + std::to_string(stock.lights.size()) + " lights; the fitted project has "
               + std::to_string(fitted.lights.size());
    const std::vector<LightKey> keys = light_keys(stock);
    std::vector<LightKey> fitted_keys = light_keys(fitted);
    out = {};
    out.level = std::string(level);
    out.baker = kFitBaker;
    out.law = fitted.level.law;
    if (out.law.find_first_of("\t\r\n") != std::string::npos) return "the fitted law row holds a tab or line break";
    if (!same_sky(stock.level.sky, fitted.level.sky)) out.sky = fitted.level.sky;
    out.light_count = static_cast<u32>(stock.lights.size());
    for (std::size_t i = 0; i < stock.lights.size(); ++i) {
        if (keys[i].engine_id != fitted_keys[i].engine_id || keys[i].ordinal != fitted_keys[i].ordinal)
            return "light " + std::to_string(i) + " has another engine id in the fitted project";
        const model::SceneLight& was = stock.lights[i];
        const model::SceneLight& now = fitted.lights[i];
        if (was.row == now.row && was.baked == now.baked) continue;
        out.lights.push_back({keys[i].engine_id, keys[i].ordinal, model::use_of(now), model::read_fields(now)});
    }
    std::vector<u64> derived_ids;
    for (std::size_t i = stock.lights.size(); i < fitted.lights.size(); ++i) {
        const model::SceneLight& light = fitted.lights[i];
        const model::LightFields fields = model::read_fields(light);
        if (light.attached_to || fields.kind == LightKind::Directional || model::use_of(light) != model::LightUse::BakedOnly)
            return "light " + std::to_string(i) + " (" + light.name + ") past the stock lights is not an unattached Baked-only point or spot";
        if (light.name.empty() || light.name.find_first_of("\t\r\n") != std::string::npos)
            return "light " + std::to_string(i) + "'s name is empty or holds a tab or line break";
        SolvedDerivedLight d{light.name, light.pose.pos, light.pose.rot, fields, 0.f, 0.f, std::nullopt};
        const u64 id = model::light_engine_id(light);
        if (tags)
            for (const DerivedLightTag& t : tags->tags)
                if (t.engine_id == id) d.ev_before = t.region_ev_before, d.ev_after = t.region_ev_after;
        out.derived.push_back(d);
        derived_ids.push_back(id);
    }
    if (tags)
        for (std::size_t i = 0; i < out.derived.size(); ++i)
            for (const DerivedLightTag& t : tags->tags)
                if (t.engine_id == derived_ids[i] && t.pair_engine_id)
                    for (std::size_t j = 0; j < derived_ids.size(); ++j)
                        if (derived_ids[j] == *t.pair_engine_id) out.derived[i].pair = static_cast<u32>(j);
    return {};
}

void serialise_solved_lighting(std::ostream& out, const SolvedLighting& s) {
    out << "# The light solver's fitted values for " + s.level + ". A stock import applies them.\n";
    out << "# light: engine id, order among equal ids, use, kind, colour rgb, intensity, range, fade range, cone outer, cone inner,\n";
    out << "# spot falloff, atten exponent, offset start, baked shadow, live shadow, sun, light mask\n";
    const auto is_spot = [](const SolvedDerivedLight& d) { return d.fields.kind == LightKind::Spot; };
    if (std::ranges::any_of(s.derived, is_spot))
        out << "# derived_spot: name, position xyz, rotation xyzw, colour rgb, intensity, range, fade range, cone outer, cone inner,\n"
               "# spot falloff, atten exponent, offset start\n";
    if (!std::ranges::all_of(s.derived, is_spot))
        out << "# derived: name, position xyz, colour rgb, intensity, range, fade range, atten exponent, EV before, EV after, pair\n";
    out << kFormat;
    out << "\nlevel\t" + s.level;
    if (s.baker != 0) out << "\nbaker\t" + std::to_string(s.baker);
    out << "\nlights\t" + std::to_string(s.light_count) + "\nlaw\t" + s.law + "\n";
    if (s.sky) {
        out << "sky";
        put(out, s.sky->colour_linear.x);
        put(out, s.sky->colour_linear.y);
        put(out, s.sky->colour_linear.z);
        put(out, s.sky->intensity);
        out << '\n';
    }
    for (const SolvedLight& l : s.lights) {
        const model::LightFields& f = l.fields;
        out << "light\t" << foundation::HexKey(l.engine_id);
        put(out, u64{l.ordinal});
        out << '\t';
        out << use_name(l.use);
        put(out, u64{static_cast<u32>(f.kind)});
        for (f32 v : {f.colour_linear.r, f.colour_linear.g, f.colour_linear.b, f.intensity, f.range, f.fade_range, f.cone_outer_deg,
                      f.cone_inner_deg, f.spot_falloff})
            put(out, v);
        put(out, u64{f.atten_exponent});
        put(out, f.offset_start);
        put(out, u64{f.baked_shadow});
        put(out, u64{f.live_shadow});
        put(out, u64{f.sun});
        put(out, u64{f.light_mask});
        out << '\n';
    }
    for (const SolvedDerivedLight& d : s.derived) {
        const model::LightFields& f = d.fields;
        if (is_spot(d)) {
            out << "derived_spot\t" + d.name;
            for (f32 v : {d.position.x, d.position.y, d.position.z, d.rotation.x, d.rotation.y, d.rotation.z, d.rotation.w, f.colour_linear.r,
                          f.colour_linear.g, f.colour_linear.b, f.intensity, f.range, f.fade_range, f.cone_outer_deg, f.cone_inner_deg,
                          f.spot_falloff})
                put(out, v);
            put(out, u64{f.atten_exponent});
            put(out, f.offset_start);
            out << '\n';
            continue;
        }
        out << "derived\t" + d.name;
        for (f32 v : {d.position.x, d.position.y, d.position.z, f.colour_linear.r, f.colour_linear.g, f.colour_linear.b, f.intensity, f.range,
                      f.fade_range})
            put(out, v);
        put(out, u64{f.atten_exponent});
        put(out, d.ev_before);
        put(out, d.ev_after);
        if (d.pair) out << '\t' << *d.pair;
        else out << "\t-";
        out << '\n';
    }
}

Result<SolvedLighting> parse_solved_lighting(std::string_view text) {
    SolvedLighting s;
    bool versioned = false, counted = false;
    u32 line_no = 0;
    while (!text.empty()) {
        const std::size_t eol = text.find('\n');
        std::string_view line = text.substr(0, eol);
        text = eol == std::string_view::npos ? std::string_view{} : text.substr(eol + 1);
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        const auto bad = [&](std::string why) {
            return Result<SolvedLighting>(std::vector{refusal("line " + std::to_string(line_no) + ": " + std::move(why))});
        };
        if (!versioned) {
            if (line != kFormat) return bad("not a solved lighting file of this version");
            versioned = true;
            continue;
        }
        const std::vector<std::string_view> c = split_tabs(line);
        if (c[0] == "level" && c.size() == 2) {
            s.level = std::string(c[1]);
        } else if (c[0] == "baker" && c.size() == 2) {
            if (!read(c[1], s.baker)) return bad("baker version");
        } else if (c[0] == "lights" && c.size() == 2) {
            if (!read(c[1], s.light_count)) return bad("light count");
            counted = true;
        } else if (c[0] == "law" && c.size() == 2) {
            s.law = std::string(c[1]);
        } else if (c[0] == "sky" && c.size() == 5) {
            model::SkySettings sky;
            if (!read(c[1], sky.colour_linear.x) || !read(c[2], sky.colour_linear.y) || !read(c[3], sky.colour_linear.z)
                || !read(c[4], sky.intensity))
                return bad("sky values");
            s.sky = sky;
        } else if (c[0] == "light" && c.size() == 20) {
            SolvedLight l;
            model::LightFields& f = l.fields;
            u32 kind = 0, baked_shadow = 0, live_shadow = 0, sun = 0;
            const std::optional<model::LightUse> use = use_named(c[3]);
            const bool ok = read(c[1], l.engine_id, 16) && read(c[2], l.ordinal) && use && read(c[4], kind)
                            && read(c[5], f.colour_linear.r) && read(c[6], f.colour_linear.g) && read(c[7], f.colour_linear.b)
                            && read(c[8], f.intensity) && read(c[9], f.range) && read(c[10], f.fade_range)
                            && read(c[11], f.cone_outer_deg) && read(c[12], f.cone_inner_deg) && read(c[13], f.spot_falloff)
                            && read(c[14], f.atten_exponent) && read(c[15], f.offset_start) && read(c[16], baked_shadow)
                            && read(c[17], live_shadow) && read(c[18], sun) && read(c[19], f.light_mask)
                            && kind <= static_cast<u32>(LightKind::Directional);
            if (!ok) return bad("light values");
            l.use = *use;
            f.kind = static_cast<LightKind>(kind);
            f.baked_shadow = baked_shadow != 0;
            f.live_shadow = live_shadow != 0;
            f.sun = sun != 0;
            s.lights.push_back(l);
        } else if (c[0] == "derived" && c.size() == 15) {
            SolvedDerivedLight d;
            d.name = std::string(c[1]);
            model::LightFields& f = d.fields;
            const bool ok = !d.name.empty() && read(c[2], d.position.x) && read(c[3], d.position.y) && read(c[4], d.position.z)
                            && read(c[5], f.colour_linear.r) && read(c[6], f.colour_linear.g) && read(c[7], f.colour_linear.b)
                            && read(c[8], f.intensity) && read(c[9], f.range) && read(c[10], f.fade_range) && read(c[11], f.atten_exponent)
                            && read(c[12], d.ev_before) && read(c[13], d.ev_after);
            if (!ok) return bad("derived light values");
            if (c[14] != "-") {
                u32 pair = 0;
                if (!read(c[14], pair)) return bad("derived light pair");
                d.pair = pair;
            }
            s.derived.push_back(std::move(d));
        } else if (c[0] == "derived_spot" && c.size() == 20) {
            SolvedDerivedLight d;
            d.name = std::string(c[1]);
            model::LightFields& f = d.fields;
            f.kind = LightKind::Spot;
            const bool ok = !d.name.empty() && read(c[2], d.position.x) && read(c[3], d.position.y) && read(c[4], d.position.z)
                            && read(c[5], d.rotation.x) && read(c[6], d.rotation.y) && read(c[7], d.rotation.z) && read(c[8], d.rotation.w)
                            && read(c[9], f.colour_linear.r) && read(c[10], f.colour_linear.g) && read(c[11], f.colour_linear.b)
                            && read(c[12], f.intensity) && read(c[13], f.range) && read(c[14], f.fade_range)
                            && read(c[15], f.cone_outer_deg) && read(c[16], f.cone_inner_deg) && read(c[17], f.spot_falloff)
                            && read(c[18], f.atten_exponent) && read(c[19], f.offset_start);
            if (!ok) return bad("derived spot values");
            s.derived.push_back(std::move(d));
        } else {
            return bad("unknown row '" + std::string(c[0]) + "'");
        }
    }
    for (const SolvedDerivedLight& d : s.derived)
        if (d.pair && *d.pair >= s.derived.size()) return Result<SolvedLighting>(std::vector{refusal("a derived light's pair is out of range")});
    if (!versioned || !counted || s.level.empty() || s.law.empty())
        return Result<SolvedLighting>(std::vector{refusal("the file lacks its version, level, light count or law")});
    return Result<SolvedLighting>(std::move(s));
}

std::string stale_solved_lighting(const SolvedLighting& s) {
    if (s.baker != kFitBaker)
        return (s.baker == 0 ? std::string("fitted for an unknown light baker") : "fitted for light baker " + std::to_string(s.baker))
               + ", this one needs values fitted for " + std::to_string(kFitBaker);
    const Result<bakes::LightAssignment> row = bakes::parse_assignment(s.law);
    const Result<bakes::LightAssignment> law = global_light_law();
    if (!row.has_value()) return "its law row can't be read";
    if (law.has_value() && std::abs(row.value().emissive_scale - law.value().emissive_scale) > 1e-4f)
        return "fitted with glow strength x" + std::to_string(row.value().emissive_scale) + ", the law now has x"
               + std::to_string(law.value().emissive_scale);
    return {};
}

std::vector<SolvedLighting> solved_lighting_ever_shipped(const std::filesystem::path& file) {
    std::vector<SolvedLighting> out;
    for (const std::filesystem::path& path : {file, file.parent_path() / "older" / file.filename()})
        if (std::optional<SolvedLighting> s = read_solved_lighting(path)) out.push_back(std::move(*s));
    return out;
}

std::filesystem::path solved_lighting_dir_for_template(const std::filesystem::path& dir, const std::string& level) {
    const std::optional<SolvedLighting> s = read_solved_lighting(dir / (level + ".tsv"));
    return s && !s->derived.empty() ? dir / "older" : dir;
}

std::filesystem::path solved_lighting_dir_of(const std::filesystem::path& dir, const std::string& level, const model::Document& doc) {
    const std::optional<SolvedLighting> s = read_solved_lighting(dir / (level + ".tsv"));
    if (!s || s->derived.empty() || doc.level.law == s->law) return dir;
    std::set<std::string> names;
    for (const model::SceneLight& light : doc.lights) names.insert(light.name);
    return std::ranges::any_of(s->derived, [&](const SolvedDerivedLight& d) { return names.contains(d.name); }) ? dir : dir / "older";
}

std::vector<std::pair<u32, u32>> lights_holding_solved_values(const model::Document& current, const model::Document& stock,
                                                              const SolvedLighting& s) {
    const auto by_engine_id = [](const model::Document& doc) {
        std::unordered_map<u64, std::vector<u32>> by_id;
        for (u32 i = 0; i < doc.lights.size(); ++i) by_id[model::light_engine_id(doc.lights[i])].push_back(i);
        return by_id;
    };
    const auto current_ids = by_engine_id(current);
    const auto stock_ids = by_engine_id(stock);
    std::vector<std::pair<u32, u32>> held;
    for (const SolvedLight& l : s.lights) {
        const auto at = current_ids.find(l.engine_id);
        const auto from = stock_ids.find(l.engine_id);
        if (at == current_ids.end() || from == stock_ids.end() || l.ordinal >= at->second.size() || l.ordinal >= from->second.size())
            continue;
        const model::SceneLight& original = stock.lights[from->second[l.ordinal]];
        model::SceneLight solved = original;
        Status written;
        if (model::use_of(solved) != l.use) written = model::set_use(solved, l.use);
        if (written.ok()) written = model::write_fields(solved, l.fields);
        const model::SceneLight& light = current.lights[at->second[l.ordinal]];
        if (written.ok() && light.row == solved.row && light.row != original.row) held.emplace_back(at->second[l.ordinal], from->second[l.ordinal]);
    }
    return held;
}

std::vector<u32> untouched_derived_lights(const model::Document& current, const SolvedLighting& s) {
    std::vector<u32> untouched;
    for (const SolvedDerivedLight& d : s.derived) {
        const auto at = std::ranges::find(current.lights, d.name, &model::SceneLight::name);
        if (at == current.lights.end()) continue;
        const Result<model::SceneLight> added = build_derived_light(s.level, d);
        if (added.has_value() && !at->attached_to && same_row_but_pose(added.value(), *at) && at->baked == added.value().baked
            && same_pose(at->pose, added.value().pose))
            untouched.push_back(static_cast<u32>(at - current.lights.begin()));
    }
    std::ranges::sort(untouched);
    return untouched;
}

Result<std::size_t> apply_solved_lighting(model::DocumentEditor& editor, const model::Document& doc, const SolvedLighting& s,
                                          std::vector<DerivedLightTag>* derived) {
    std::set<std::string> names;
    for (const model::SceneLight& light : doc.lights) names.insert(light.name);
    std::size_t derived_present = 0;
    for (const SolvedDerivedLight& d : s.derived) derived_present += names.contains(d.name);
    if (doc.lights.size() != s.light_count + derived_present)
        return Result<std::size_t>(std::vector{refusal("the level has " + std::to_string(doc.lights.size()) + " lights; the solved values are for "
                                                       + std::to_string(s.light_count))});
    std::unordered_map<u64, std::vector<u32>> by_id;
    for (u32 i = 0; i < doc.lights.size(); ++i) by_id[model::light_engine_id(doc.lights[i])].push_back(i);

    // Every row is built and checked before the first write, so a refused file leaves the level as imported.
    std::vector<std::pair<u32, model::SceneLight>> writes;
    for (const SolvedLight& l : s.lights) {
        const auto found = by_id.find(l.engine_id);
        if (found == by_id.end() || l.ordinal >= found->second.size()) {
            return Result<std::size_t>(std::vector{refusal("no light " + shown_symbol(l.engine_id, &doc) + " (light number " + std::to_string(l.ordinal) + " of that id)")});
        }
        const u32 index = found->second[l.ordinal];
        model::SceneLight next = doc.lights[index];
        Status written;
        if (model::use_of(next) != l.use) written = model::set_use(next, l.use);
        if (written.ok()) written = model::write_fields(next, l.fields);
        if (!written.ok()) return Result<std::size_t>(std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end()));
        if (next.row != doc.lights[index].row || next.baked != doc.lights[index].baked) writes.emplace_back(index, std::move(next));
    }
    std::size_t count = 0;
    for (const auto& [index, next] : writes) {
        const model::SceneLight& light = doc.lights[index];
        const LightId id = light.id;
        if (next.row != light.row) {
            editor.set_light_row(id, next.row);
            ++count;
        }
        if (next.baked != light.baked) {
            editor.set_light_baked(id, next.baked);
            ++count;
        }
    }
    // Derived lights: each built and checked before the first is added.
    std::vector<model::SceneLight> adds;
    for (const SolvedDerivedLight& d : s.derived) {
        if (names.contains(d.name)) continue;
        Result<model::SceneLight> made = build_derived_light(s.level, d);
        if (!made.has_value()) return Result<std::size_t>(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
        adds.push_back(std::move(made.value()));
    }
    for (std::size_t i = 0; i < adds.size(); ++i) {
        const model::SceneLight& light = adds[i];
        persist::NewLight add{{light.name, light.pose, light.baked, light.row}, std::nullopt, std::nullopt};
        Result<persist::AuthoredCommand> authored = persist::author_add_light(doc, add, "Derived lighting");
        if (!authored.has_value()) return Result<std::size_t>(std::vector<Diagnostic>(authored.diagnostics().begin(), authored.diagnostics().end()));
        authored.value().command->apply(editor);
        ++count;
        if (!derived) continue;
        const auto found = std::find_if(s.derived.begin(), s.derived.end(), [&](const SolvedDerivedLight& d) { return d.name == light.name; });
        DerivedLightTag tag;
        tag.engine_id = model::light_engine_id(light);
        tag.set_key = "solved|" + s.level;
        tag.region_ev_before = found->ev_before;
        tag.region_ev_after = found->ev_after;
        tag.region_label = light.name;
        if (found->pair) tag.pair_engine_id = model::mint_light_engine_id(s.level, s.derived[*found->pair].name);
        derived->push_back(tag);
    }
    model::LevelFacts facts = doc.level;
    bool facts_changed = facts.law != s.law;
    facts.law = s.law;
    if (s.sky && !same_sky(facts.sky, *s.sky)) {
        facts.sky = *s.sky;
        facts_changed = true;
    }
    if (facts_changed) {
        editor.set_level_facts(std::move(facts));
        ++count;
    }
    return Result<std::size_t>(count);
}

}  // namespace echo::ui
