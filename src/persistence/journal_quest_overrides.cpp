// QO1: the Quest override layer's command and byte layout, which the snapshot's Quest section shares.
#include <echo/persistence/quest_overrides.hpp>

#include <echo/document-model/commands.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "journal_entry.hpp"

namespace echo::persist {
namespace {

using Kind = model::QuestActorOverride::Kind;

constexpr std::string_view kSetQuestOverrides = "SetQuestOverrides";
constexpr u8 kLayoutVersion = 1;
// Adds the KeepSeparate kind and a trailing keep_full_size byte; written only for a layer that uses one of them.
constexpr u8 kLayoutVersionMerge = 2;

class SetQuestOverridesCommand final : public model::Command {
public:
    SetQuestOverridesCommand(model::QuestOverrides next, model::QuestOverrides previous, std::string label)
        : next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}
    void        apply(model::DocumentEditor& e) override { e.set_quest_overrides(next_); }
    void        revert(model::DocumentEditor& e) override { e.set_quest_overrides(previous_); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }   // every change is its own undo step
    std::size_t approx_bytes() const override {
        std::size_t bytes = sizeof(*this) + label_.size();
        for (const model::QuestOverrides* layer : {&next_, &previous_}) {
            bytes += layer->actors.size() * sizeof(model::QuestActorOverride);
            for (const model::QuestTextureSetting& t : layer->textures) bytes += sizeof t + t.texture.size() + t.footprint.size();
        }
        return bytes;
    }

private:
    model::QuestOverrides next_;
    model::QuestOverrides previous_;
    std::string           label_;
};

AuthoredCommand make_step(model::QuestOverrides next, model::QuestOverrides previous, std::string label) {
    normalize_quest_overrides(next);
    ByteWriter w;
    journal::write_quest_overrides(w, next);
    journal::write_quest_overrides(w, previous);
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(kSetQuestOverrides);
    out.entry.payload = w.take();
    out.command = std::make_unique<SetQuestOverridesCommand>(std::move(next), std::move(previous), std::move(label));
    return out;
}

AuthoredCommand read_step(ByteReader& r, const model::Document*, bool*) {
    model::QuestOverrides next, previous;
    if (!journal::read_quest_overrides(r, next) || !journal::read_quest_overrides(r, previous)) return {};
    std::string label = r.str();
    if (!r.ok()) return {};
    return make_step(std::move(next), std::move(previous), std::move(label));
}

AuthoredCommand sample_step() {
    model::QuestOverrides next;
    next.texture_max_dim = 1024;
    next.world = model::QuestWorld::Lowspec;
    next.fit_budget = true;
    next.actors = {{ActorNameHash{0x1122334455667788ull}, Kind::Hide, 0, 0},
                   {ActorNameHash{0x2233445566778899ull}, Kind::ReplaceAsset, 0xABCDEF0123456789ull, 0},
                   {ActorNameHash{0x2233445566778899ull}, Kind::LodBias, 0, -2}};
    next.textures = {{"rock_d", "6x6", 0}, {"sky_d", "raw", 512}};
    return make_step(std::move(next), {}, "Quest override");
}

bool actor_less(const model::QuestActorOverride& a, const model::QuestActorOverride& b) noexcept {
    return a.actor != b.actor ? a.actor < b.actor : a.kind < b.kind;
}

bool valid_actor_override(const model::QuestActorOverride& o) noexcept {
    switch (o.kind) {
        case Kind::Hide: return o.asset == 0 && o.lod_bias == 0;
        case Kind::ReplaceAsset: return o.asset != 0 && o.lod_bias == 0;
        case Kind::LodBias: return o.asset == 0 && (o.lod_bias == -1 || o.lod_bias == -2);
        case Kind::KeepSeparate: return o.asset == 0 && o.lod_bias == 0;
    }
    return false;
}

std::string hex64(u64 v) {
    char text[19];
    std::snprintf(text, sizeof text, "0x%016llx", static_cast<unsigned long long>(v));
    return text;
}

std::optional<u64> parse_u64(std::string_view text, int base) {
    if (base == 16 && (text.starts_with("0x") || text.starts_with("0X"))) text.remove_prefix(2);
    u64 v = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v, base);
    if (text.empty() || ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return v;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    return s;
}

template <typename Fn>
bool for_each_part(std::string_view text, char separator, Fn&& fn) {
    while (!text.empty()) {
        const std::size_t cut = text.find(separator);
        if (!fn(trim(text.substr(0, cut)))) return false;
        if (cut == std::string_view::npos) break;
        text.remove_prefix(cut + 1);
    }
    return true;
}

}  // namespace

namespace journal {

// A flag bit of the world byte: a layer without "Keep all lights" saves byte-identically to layout 1.
constexpr u8 kKeepAllLightsBit = 0x80;

bool quest_overrides_need_newer_editor(const model::QuestOverrides& layer) noexcept {
    return layer.keep_full_size || std::ranges::any_of(layer.actors, [](const model::QuestActorOverride& o) { return o.kind == Kind::KeepSeparate; });
}

void write_quest_overrides(ByteWriter& w, const model::QuestOverrides& layer) {
    const bool merge_layout = quest_overrides_need_newer_editor(layer);
    w.u8v(merge_layout ? kLayoutVersionMerge : kLayoutVersion);
    w.boolv(layer.texture_max_dim.has_value());
    w.u32v(layer.texture_max_dim.value_or(0));
    w.u8v(static_cast<u8>(static_cast<u8>(layer.world) | (layer.keep_all_lights ? kKeepAllLightsBit : 0)));
    w.boolv(layer.fit_budget);
    w.u32v(static_cast<u32>(layer.actors.size()));
    for (const model::QuestActorOverride& o : layer.actors) {
        w.u64v(static_cast<u64>(o.actor));
        w.u8v(static_cast<u8>(o.kind));
        w.u64v(o.asset);
        w.u8v(static_cast<u8>(o.lod_bias));
    }
    w.u32v(static_cast<u32>(layer.textures.size()));
    for (const model::QuestTextureSetting& t : layer.textures) {
        w.str(t.texture);
        w.str(t.footprint);
        w.u32v(t.max_size);
    }
    if (merge_layout) w.boolv(layer.keep_full_size);
}

// Refuses any layer that is not in the form normalize_quest_overrides gives, the only form the Document holds.
bool read_quest_overrides(ByteReader& r, model::QuestOverrides& layer) {
    layer = {};
    const u8 version = r.u8v();
    if (version != kLayoutVersion && version != kLayoutVersionMerge) return false;
    const Kind last_kind = version == kLayoutVersionMerge ? Kind::KeepSeparate : Kind::LodBias;
    const bool has_cap = r.boolv();
    const u32  cap = r.u32v();
    const u8   world_byte = r.u8v();
    const u8   world = world_byte & static_cast<u8>(~kKeepAllLightsBit);
    layer.keep_all_lights = (world_byte & kKeepAllLightsBit) != 0;
    layer.fit_budget = r.boolv();
    if (!r.ok() || world > static_cast<u8>(model::QuestWorld::Lowspec) || (has_cap && cap == 0) || (!has_cap && cap != 0)) return false;
    if (has_cap) layer.texture_max_dim = cap;
    layer.world = static_cast<model::QuestWorld>(world);
    const u32 actors = r.u32v();
    if (!r.plausible(actors, 18)) return false;
    layer.actors.reserve(actors);
    for (u32 i = 0; i < actors; ++i) {
        model::QuestActorOverride o;
        o.actor = ActorNameHash{r.u64v()};
        const u8 kind = r.u8v();
        o.asset = r.u64v();
        o.lod_bias = static_cast<std::int8_t>(r.u8v());
        if (!r.ok() || kind > static_cast<u8>(last_kind)) return false;
        o.kind = static_cast<Kind>(kind);
        if (!valid_actor_override(o)) return false;
        layer.actors.push_back(o);
    }
    const u32 textures = r.u32v();
    if (!r.plausible(textures, 12)) return false;
    layer.textures.reserve(textures);
    for (u32 i = 0; i < textures; ++i) {
        model::QuestTextureSetting t;
        t.texture = r.str();
        t.footprint = r.str();
        t.max_size = r.u32v();
        if (!r.ok() || t.texture.empty() || !valid_quest_footprint(t.footprint)) return false;
        layer.textures.push_back(std::move(t));
    }
    if (version == kLayoutVersionMerge) layer.keep_full_size = r.boolv();
    model::QuestOverrides canonical = layer;
    normalize_quest_overrides(canonical);
    return r.ok() && canonical == layer;
}

std::span<const Entry> quest_override_journal_entries() noexcept {
    static const std::array<Entry, 1> kEntries{{{kSetQuestOverrides, &read_step, &sample_step}}};
    return kEntries;
}

}  // namespace journal

void normalize_quest_overrides(model::QuestOverrides& layer) {
    std::vector<model::QuestActorOverride>& actors = layer.actors;
    std::stable_sort(actors.begin(), actors.end(), actor_less);
    std::vector<model::QuestActorOverride> kept;
    kept.reserve(actors.size());
    for (std::size_t i = 0; i < actors.size(); ++i) {
        const bool superseded = i + 1 < actors.size() && !actor_less(actors[i], actors[i + 1]);
        if (!superseded) kept.push_back(actors[i]);
    }
    std::erase_if(kept, [&kept](const model::QuestActorOverride& o) {
        return o.kind != Kind::Hide && std::ranges::any_of(kept, [&o](const model::QuestActorOverride& h) {
                   return h.actor == o.actor && h.kind == Kind::Hide;
               });
    });
    actors = std::move(kept);

    std::vector<model::QuestTextureSetting>& textures = layer.textures;
    std::stable_sort(textures.begin(), textures.end(),
                     [](const model::QuestTextureSetting& a, const model::QuestTextureSetting& b) { return a.texture < b.texture; });
    std::vector<model::QuestTextureSetting> rows;
    rows.reserve(textures.size());
    for (std::size_t i = 0; i < textures.size(); ++i) {
        const bool superseded = i + 1 < textures.size() && textures[i + 1].texture == textures[i].texture;
        if (!superseded && (!textures[i].footprint.empty() || textures[i].max_size != 0)) rows.push_back(std::move(textures[i]));
    }
    textures = std::move(rows);
}

AuthoredCommand author_set_quest_overrides(const model::Document& doc, model::QuestOverrides next, std::string label) {
    return make_step(std::move(next), doc.quest_overrides, std::move(label));
}

model::QuestOverrides with_actor_overrides(model::QuestOverrides layer, ActorNameHash actor,
                                           std::vector<model::QuestActorOverride> wanted) {
    std::erase_if(layer.actors, [actor](const model::QuestActorOverride& o) { return o.actor == actor; });
    for (model::QuestActorOverride& o : wanted) {
        o.actor = actor;
        layer.actors.push_back(o);
    }
    normalize_quest_overrides(layer);
    return layer;
}

std::string quest_actor_text(const model::QuestOverrides& layer, ActorNameHash actor) {
    std::string out;
    for (const model::QuestActorOverride& o : layer.actors) {
        if (o.actor != actor) continue;
        if (!out.empty()) out += ',';
        switch (o.kind) {
            case Kind::Hide: out += "hide"; break;
            case Kind::ReplaceAsset: out += "asset:" + hex64(o.asset); break;
            case Kind::LodBias: out += "lod" + std::to_string(o.lod_bias); break;
            case Kind::KeepSeparate: out += "separate"; break;
        }
    }
    return out.empty() ? "auto" : out;
}

std::optional<std::vector<model::QuestActorOverride>> parse_quest_actor_text(std::string_view text, ActorNameHash actor) {
    std::vector<model::QuestActorOverride> out;
    if (trim(text) == "auto") return out;
    const bool parsed = for_each_part(text, ',', [&](std::string_view part) {
        model::QuestActorOverride o{actor, Kind::Hide, 0, 0};
        if (part == "lod-1" || part == "lod-2") {
            o.kind = Kind::LodBias;
            o.lod_bias = part == "lod-1" ? std::int8_t{-1} : std::int8_t{-2};
        } else if (part.starts_with("asset:")) {
            const std::optional<u64> asset = parse_u64(part.substr(6), 16);
            if (!asset || *asset == 0) return false;
            o.kind = Kind::ReplaceAsset;
            o.asset = *asset;
        } else if (part == "separate") {
            o.kind = Kind::KeepSeparate;
        } else if (part != "hide") {
            return false;
        }
        const bool repeated = std::ranges::any_of(out, [&o](const model::QuestActorOverride& p) { return p.kind == o.kind; });
        out.push_back(o);
        return !repeated;
    });
    const bool hide_alone = out.size() <= 1 || std::ranges::none_of(out, [](const model::QuestActorOverride& o) { return o.kind == Kind::Hide; });
    if (!parsed || out.empty() || !hide_alone) return std::nullopt;
    return out;
}

std::string quest_textures_text(const model::QuestOverrides& layer) {
    std::string out;
    for (const model::QuestTextureSetting& t : layer.textures) {
        if (!out.empty()) out += ';';
        out += t.texture + '=' + t.footprint;
        if (t.max_size != 0) out += '@' + std::to_string(t.max_size);
    }
    return out;
}

std::optional<std::vector<model::QuestTextureSetting>> parse_quest_textures_text(std::string_view text) {
    std::vector<model::QuestTextureSetting> out;
    const bool parsed = for_each_part(text, ';', [&](std::string_view part) {
        if (part.empty()) return true;
        const std::size_t eq = part.find('=');
        if (eq == std::string_view::npos) return false;
        model::QuestTextureSetting t;
        t.texture = std::string(trim(part.substr(0, eq)));
        std::string_view spec = trim(part.substr(eq + 1));
        if (const std::size_t at = spec.find('@'); at != std::string_view::npos) {
            const std::optional<u64> size = parse_u64(spec.substr(at + 1), 10);
            if (!size || *size == 0 || *size > 0xFFFFFFFFull) return false;
            t.max_size = static_cast<u32>(*size);
            spec = spec.substr(0, at);
        }
        t.footprint = std::string(spec);
        if (t.texture.empty() || !valid_quest_footprint(t.footprint) || (t.footprint.empty() && t.max_size == 0)) return false;
        out.push_back(std::move(t));
        return true;
    });
    if (!parsed) return std::nullopt;
    return out;
}

bool valid_quest_footprint(std::string_view f) noexcept {
    static constexpr std::string_view kAstcBlocks[] = {"4x4", "5x4", "5x5", "6x5", "6x6", "8x5", "8x6", "8x8",
                                                       "10x5", "10x6", "10x8", "10x10", "12x10", "12x12"};
    return f.empty() || f == "raw" || std::ranges::find(kAstcBlocks, f) != std::end(kAstcBlocks);
}

}  // namespace echo::persist
