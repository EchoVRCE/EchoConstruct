// LS0 stub bodies; packet DS replaces them (BAKE_LIGHTS_AUTHORING §4.6, §5.10). The tags' text, tag_visible,
// should_auto_apply and next_derived_light_name are built: the light solver's derived lights use them (DERIVE_FIT).
#include <ui/derived_light_set.hpp>
#include <echo/foundation/hex_key.hpp>

#include <echo/document-model/scene_lights.hpp>

#include <charconv>
#include <cstdio>
#include <ostream>
#include <set>

namespace echo::ui {
namespace {
template <class T>
Result<T> not_built(const char* what) {
    return Result<T>(std::vector<Diagnostic>{
        {Severity::Blocking, "LS0.NOT_BUILT", std::string(what) + " is not built yet (packet DS)", what, {}}});
}

std::string cell(std::string_view text) {
    std::string out(text);
    for (char& ch : out)
        if (ch == '\t' || ch == '\n' || ch == '\r') ch = ' ';
    return out;
}
std::string num(f32 v) {
    char buf[32];
    const auto end = std::to_chars(buf, buf + sizeof buf, v).ptr;
    return std::string(buf, end);
}
template <class T>
bool read(std::string_view text, T& value, int base = 10) {
    std::from_chars_result r;
    if constexpr (std::is_floating_point_v<T>) r = std::from_chars(text.data(), text.data() + text.size(), value);
    else r = std::from_chars(text.data(), text.data() + text.size(), value, base);
    return r.ec == std::errc{} && r.ptr == text.data() + text.size();
}
std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> cells;
    std::size_t start = 0;
    for (std::size_t tab; (tab = line.find('\t', start)) != std::string_view::npos; start = tab + 1) cells.push_back(line.substr(start, tab - start));
    cells.push_back(line.substr(start));
    return cells;
}

}  // namespace

void write_derived_light_tags(std::ostream& out, const DerivedLightTags& t) {
    for (const DerivedLightTag& tag : t.tags) {
        out << "light_tag=" << foundation::HexKey(tag.engine_id) << '\t' << cell(tag.set_key) << '\t' << cell(tag.fitted_sha256) << '\t'
            << num(tag.region_ev_before) << '\t' << num(tag.region_ev_after) << '\t' << cell(tag.region_label) << '\t';
        if (tag.pair_engine_id) out << foundation::HexKey(*tag.pair_engine_id);
        out << '\n';
    }
    for (const DerivedRejection& r : t.rejected)
        out << "light_reject=" << num(r.centroid.x) << '\t' << num(r.centroid.y) << '\t' << num(r.centroid.z) << '\t' << cell(r.reason) << '\t'
            << cell(r.detail) << '\t' << num(r.ev) << '\n';
}

Result<DerivedLightTags> parse_derived_light_tags(std::string_view record) {
    DerivedLightTags out;
    u32 line_no = 0;
    while (!record.empty()) {
        const std::size_t eol = record.find('\n');
        std::string_view line = record.substr(0, eol);
        record = eol == std::string_view::npos ? std::string_view{} : record.substr(eol + 1);
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const auto bad = [&](const char* what) {
            return Result<DerivedLightTags>(std::vector<Diagnostic>{{Severity::Warning, "UI.LIGHT_TAG.MALFORMED",
                                                                     "Derived light tag line " + std::to_string(line_no) + ": " + what, "lighting record", {}}});
        };
        if (line.starts_with("light_tag=")) {
            const std::vector<std::string_view> c = split_tabs(line.substr(10));
            DerivedLightTag tag;
            if (c.size() != 7 || !read(c[0], tag.engine_id, 16) || !read(c[3], tag.region_ev_before) || !read(c[4], tag.region_ev_after))
                return bad("light_tag values");
            tag.set_key = c[1];
            tag.fitted_sha256 = c[2];
            tag.region_label = c[5];
            if (!c[6].empty()) {
                u64 pair = 0;
                if (!read(c[6], pair, 16)) return bad("light_tag pair");
                tag.pair_engine_id = pair;
            }
            out.tags.push_back(std::move(tag));
        } else if (line.starts_with("light_reject=")) {
            const std::vector<std::string_view> c = split_tabs(line.substr(13));
            DerivedRejection r;
            if (c.size() != 6 || !read(c[0], r.centroid.x) || !read(c[1], r.centroid.y) || !read(c[2], r.centroid.z) || !read(c[5], r.ev))
                return bad("light_reject values");
            r.reason = c[3];
            r.detail = c[4];
            out.rejected.push_back(std::move(r));
        }
    }
    return Result<DerivedLightTags>(std::move(out));
}

bool tag_visible(const DerivedLightTag& tag, const model::Document& doc) {
    for (const model::SceneLight& light : doc.lights)
        if (model::light_engine_id(light) == tag.engine_id) return true;
    return false;
}
bool should_auto_apply(const DerivedLightTags& t) noexcept { return t.tags.empty() && t.rejected.empty(); }
std::string light_row_sha256(const std::array<u8, model::kSceneLightRowBytes>&) { return {}; }
bool derived_light_edited(const DerivedLightTag&, const model::SceneLight&) { return false; }
std::string next_derived_light_name(const model::Document& doc) {
    std::set<std::string> names;
    for (const model::SceneLight& light : doc.lights) names.insert(light.name);
    for (u32 n = 1;; ++n)
        if (std::string name = "Derived light " + std::to_string(n); !names.contains(name)) return name;
}
std::string light_set_key(const std::string&, const bakes::LightAssignment&) { return {}; }
std::string light_set_text(const DerivedLightSet&) { return {}; }
Result<DerivedLightSet> parse_light_set(std::string_view) { return not_built<DerivedLightSet>("parse_light_set"); }
bool light_set_is_current(const DerivedLightSet&, const std::string&, const bakes::LightAssignment&) { return false; }
std::optional<DerivedLightSet> find_light_set(const std::string&, const bakes::LightAssignment&) { return std::nullopt; }
bool store_cached_light_set(const DerivedLightSet&) { return false; }

}  // namespace echo::ui
