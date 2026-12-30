// F3 (FW-FILES, design 2.3): read-only viewers for the binary tables a level carries that have no card of their own:
// reward items, heraldry, skeletons and fonts. Symbol values are 16 hex digits here; the panel and the agent name them.
#include <ui/file_formats.hpp>

#include <cstdio>

#include <echo/codecs/cosmetic_displays.hpp>
#include <echo/codecs/reward_items.hpp>
#include <echo/codecs/skeleton_resource.hpp>
#include <echo/codecs/tt_font.hpp>

namespace echo::ui::files {
namespace {

using Kind = FieldRow::Kind;

constexpr std::string_view kNotDecoded = "This table opens read-only: the editor does not write it.";

class Rows {
public:
    Rows(std::string prefix_path, std::string prefix_label) : path_(std::move(prefix_path)), label_(std::move(prefix_label)) {}

    void add(std::string_view path, std::string_view label, Kind kind, std::string value, std::string_view unit = {}) {
        FieldRow row;
        row.path = path_ + std::string(path);
        row.label = label_ + std::string(label);
        row.unit = std::string(unit);
        row.kind = kind;
        row.value = std::move(value);
        row.from_schema = true;
        row.read_only = true;
        row.note = std::string(kNotDecoded);
        out_->push_back(std::move(row));
    }
    void symbol(std::string_view path, std::string_view label, u64 v) {
        add(path, label, Kind::Symbol, {});
        out_->back().symbol = v;
    }
    void integer(std::string_view path, std::string_view label, long long v, std::string_view unit = {}) { add(path, label, Kind::Int, std::to_string(v), unit); }
    void real(std::string_view path, std::string_view label, double v, std::string_view unit = {}) {
        char text[32];
        std::snprintf(text, sizeof text, "%.6g", v);
        add(path, label, Kind::Real, text, unit);
    }
    void bind(std::vector<FieldRow>& out) { out_ = &out; }

private:
    std::string            path_, label_;
    std::vector<FieldRow>* out_{};
};

template <class T>
Result<std::vector<FieldRow>> refused(const Result<T>& decoded, std::string_view file_name, std::string_view what) {
    std::string why = decoded.diagnostics().empty() ? std::string("no reason given") : decoded.diagnostics().front().message;
    return Result<std::vector<FieldRow>>(
        {Diagnostic{Severity::Blocking, "FILE.VIEWER.DECODE", "'" + std::string(file_name) + "' does not read as " + std::string(what) + ": " + why, std::string(file_name), {}}});
}

Result<std::vector<FieldRow>> reward_rows(std::span<const u8> bytes, std::string_view file_name) {
    Result<codecs::RewardItemFile> decoded = codecs::decode_reward_items(bytes);
    if (!decoded.has_value()) return refused(decoded, file_name, "a reward item table");
    std::vector<FieldRow> out;
    for (std::size_t i = 0; i < decoded.value().items.size(); ++i) {
        const codecs::RewardItem&     item = decoded.value().items[i];
        const codecs::RewardItemHead& h = item.head;
        const std::string             id(codecs::reward_text(h.id_text));
        Rows r("items/" + std::to_string(i) + "/", (id.empty() ? "Item " + std::to_string(i + 1) : id) + ": ");
        r.bind(out);
        r.add("id_text", "Id", Kind::Text, id);
        r.add("displayname", "Display name", Kind::Text, std::string(codecs::reward_text(h.displayname)));
        r.add("description", "Description", Kind::Text, std::string(codecs::reward_text(h.description)));
        r.symbol("type", "Type", h.type);
        r.symbol("rarity", "Rarity", h.rarity);
        r.symbol("previewtypeoverride", "Preview type override", h.previewtypeoverride);
        r.symbol("icontexture", "Icon texture", h.icontexture);
        r.symbol("materialscheme", "Material scheme", h.materialscheme);
        r.symbol("basematerialrift", "Base material (Rift)", h.basematerialrift);
        r.symbol("basematerialquest", "Base material (Quest)", h.basematerialquest);
        r.symbol("basematerialquestfp", "Base material (Quest, first person)", h.basematerialquestfp);
        r.integer("fanfare2d", "Fanfare 2D", h.fanfare2d);
        r.integer("fanfare3d", "Fanfare 3D", h.fanfare3d);
        r.integer("alignment", "Alignment", h.alignment);
        r.integer("loopcount", "Loop count", h.loopcount);
        r.integer("fps", "Frame rate", h.fps, "frames per second");
        r.real("rate", "Rate", h.rate);
        r.symbol("texture", "Texture", h.texture);
        for (std::size_t t = 0; t < h.title.size(); ++t) r.symbol("title/" + std::to_string(t), "Title " + std::to_string(t + 1), h.title[t]);
        r.symbol("overridetarget", "Override target", h.overridetarget);
        const std::pair<std::string_view, const codecs::RewardPosition*> positions[] = {
            {"decal", &h.decalposition}, {"nametag", &h.nametagposition}, {"medal", &h.medalposition}, {"title", &h.titleposition}};
        for (const auto& [name, pos] : positions) {
            const std::string key(name);
            r.real(key + "position/x", "Position of the " + key + ", x", pos->x);
            r.real(key + "position/y", "Position of the " + key + ", y", pos->y);
        }
        for (std::size_t t = 0; t < item.textures.size(); ++t) r.symbol("textures/" + std::to_string(t), "Texture list " + std::to_string(t + 1), item.textures[t]);
        for (std::size_t t = 0; t < item.colortargets.size(); ++t) {
            r.symbol("colortargets/" + std::to_string(t) + "/target", "Colour target " + std::to_string(t + 1), item.colortargets[t].target);
            r.real("colortargets/" + std::to_string(t) + "/value", "Colour target " + std::to_string(t + 1) + " value", item.colortargets[t].value);
        }
        for (std::size_t l = 0; l < item.lists.size(); ++l) {
            const std::string list(codecs::reward_list_label(l));
            for (std::size_t e = 0; e < item.lists[l].size(); ++e) {
                r.symbol("lists/" + std::to_string(l) + "/" + std::to_string(e), list + " " + std::to_string(e + 1), item.lists[l][e]);
            }
        }
    }
    return out;
}

Result<std::vector<FieldRow>> heraldry_rows(std::span<const u8> bytes, std::string_view file_name) {
    Result<codecs::HeraldryFile> decoded = codecs::decode_heraldry_cr(bytes);
    if (!decoded.has_value()) return refused(decoded, file_name, "a heraldry table");
    std::vector<FieldRow> out;
    for (std::size_t i = 0; i < decoded.value().rows.size(); ++i) {
        const codecs::HeraldryRow& row = decoded.value().rows[i];
        Rows r("rows/" + std::to_string(i) + "/", "Heraldry " + std::to_string(i + 1) + ": ");
        r.bind(out);
        r.symbol("name", "Name", row.head.name);
        r.symbol("actor", "Owning object", row.head.actornodeid);
        r.symbol("value_1", "Unnamed value 1", row.value_20);
        r.symbol("value_2", "Unnamed value 2", row.value_28);
        for (std::size_t p = 0; p < row.parts.size(); ++p) r.symbol("parts/" + std::to_string(p), codecs::heraldry_part_label(p), row.parts[p]);
    }
    return out;
}

Result<std::vector<FieldRow>> skeleton_rows(std::span<const u8> bytes, std::string_view file_name) {
    Result<codecs::SkeletonResource> decoded = codecs::SkeletonResource::decode(bytes);
    if (!decoded.has_value()) return refused(decoded, file_name, "a skeleton");
    const codecs::SkeletonResource& skeleton = decoded.value();
    std::vector<FieldRow>           out;
    Rows                            whole("", "");
    whole.bind(out);
    whole.integer("joint_count", "Joints", static_cast<long long>(skeleton.joints().size()));
    const auto pose = skeleton.bind_pose();
    for (std::size_t j = 0; j < skeleton.joints().size(); ++j) {
        const codecs::SkeletonJoint& joint = skeleton.joints()[j];
        Rows r("joints/" + std::to_string(j) + "/", "Joint " + std::to_string(j + 1) + ": ");
        r.bind(out);
        r.symbol("name", "Bone", joint.name);
        r.integer("parent", "Parent joint (0: none)", joint.parent + 1);
        if (j < pose.size()) {
            const auto& t = pose[j].translation;
            r.real("bind/x", "Bind position x", t[0], "metres");
            r.real("bind/y", "Bind position y", t[1], "metres");
            r.real("bind/z", "Bind position z", t[2], "metres");
        }
    }
    return out;
}

Result<std::vector<FieldRow>> font_rows(std::span<const u8> bytes, std::string_view file_name) {
    Result<codecs::TtFont> decoded = codecs::decode_tt_font(bytes);
    if (!decoded.has_value()) return refused(decoded, file_name, "a font");
    const codecs::TtFont& font = decoded.value();
    std::vector<FieldRow> out;
    Rows                  whole("", "");
    whole.bind(out);
    whole.integer("atlas_width", "Atlas width", font.atlas_width, "pixels");
    whole.integer("atlas_height", "Atlas height", font.atlas_height, "pixels");
    for (std::size_t i = 0; i < font.sizes.size(); ++i) {
        const codecs::TtSize& size = font.sizes[i];
        const std::string     prefix = "sizes/" + std::to_string(i) + "/";
        Rows                  r(prefix, "Size " + std::to_string(size.pixel_size) + " px: ");
        r.bind(out);
        r.integer("pixel_size", "Pixel size", size.pixel_size, "pixels");
        r.integer("line_height", "Line height", size.line_height, "pixels");
        r.integer("descent", "Descent", size.descent, "pixels");
        r.real("scale", "Scale", size.scale);
        r.symbol("atlas", "Atlas texture", size.atlas);
        r.integer("glyph_count", "Glyphs", static_cast<long long>(size.glyphs.size()));
        for (std::size_t g = 0; g < size.glyphs.size(); ++g) {
            const codecs::TtGlyph& glyph = size.glyphs[g];
            char                   label[48];
            if (glyph.codepoint >= 0x21 && glyph.codepoint < 0x7F) {
                std::snprintf(label, sizeof label, "Glyph '%c' advance", static_cast<char>(glyph.codepoint));
            } else {
                std::snprintf(label, sizeof label, "Glyph %u advance", static_cast<unsigned>(glyph.codepoint));
            }
            r.integer("glyphs/" + std::to_string(g) + "/advance", label, glyph.advance, "pixels");
        }
    }
    return out;
}

template <std::size_t N>
struct TypeName {
    char text[N];
    constexpr TypeName(const char (&s)[N]) {
        for (std::size_t i = 0; i < N; ++i) text[i] = s[i];
    }
};

template <TypeName Name>
bool claims_type(u64 type) {
    static const u64 mine = static_cast<u64>(rad_hash(std::string_view(Name.text)));
    return type == mine;
}

const FormatRegistration kRewardItems{{.id = "reward_items", .title = "Reward items", .access = Access::ReadOnly,
                                       .claims = claims_type<"CR15NetRewardItemCRWin10">, .rows = reward_rows}};
const FormatRegistration kHeraldry{{.id = "heraldry", .title = "Heraldry", .access = Access::ReadOnly,
                                    .claims = claims_type<"CR15HeraldryCRWin10">, .rows = heraldry_rows}};
const FormatRegistration kSkeleton{{.id = "skeleton", .title = "Skeleton", .access = Access::ReadOnly,
                                    .claims = claims_type<"CSkeletonResourceWin10">, .rows = skeleton_rows}};
const FormatRegistration kFont{{.id = "font", .title = "Font", .access = Access::ReadOnly,
                                .claims = claims_type<"CTTFontResourceWin10">, .rows = font_rows}};

}  // namespace

void detail::link_viewers() {}

}  // namespace echo::ui::files
