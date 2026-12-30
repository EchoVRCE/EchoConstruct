// The level-facts, export-name and parent command kinds and the level-settings compound
//.
#include <echo/persistence/level_settings.hpp>

#include <echo/document-model/commands.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/edit_ops.hpp>

#include <array>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "journal_entry.hpp"
#include "level_facts_codec.hpp"

namespace echo::persist {
namespace {

constexpr std::string_view kSetLevelFacts = "SetLevelFacts";
constexpr std::string_view kSetExportName = "SetExportName";
constexpr std::string_view kSetParentLevel = "SetParentLevel";
constexpr std::string_view kCompoundKind = "Compound";   // project.cpp's compound_entry layout

// A facts edit writes only the fields it changed, so it composes with another edit's fields inside a kit
// compound and with the shell's fold of a fitted lighting row, which is not an undo step.
enum FactsField : u8 { kMode = 1, kLimits = 2, kLaw = 4, kSky = 8, kKits = 16, kGametype = 32, kPostEffects = 64, kAllFields = 127 };
// Set in a stored mask when both facts carry the gametype (schema 3.7); older entries read with none.
constexpr u8 kGametypeLayout = 0x80;

bool same_trs(const Trs& a, const Trs& b) noexcept {
    return a.pos.x == b.pos.x && a.pos.y == b.pos.y && a.pos.z == b.pos.z && a.rot.x == b.rot.x && a.rot.y == b.rot.y &&
           a.rot.z == b.rot.z && a.rot.w == b.rot.w && a.scale.x == b.scale.x && a.scale.y == b.scale.y &&
           a.scale.z == b.scale.z;
}

u8 changed_fields(const model::LevelFacts& a, const model::LevelFacts& b) noexcept {
    u8 mask = 0;
    if (a.mode != b.mode) mask |= kMode;
    if (a.gametype != b.gametype) mask |= kGametype;
    if (a.own_post_effects != b.own_post_effects) mask |= kPostEffects;
    if (a.engine_limits.thread_scratch_mb != b.engine_limits.thread_scratch_mb ||
        a.engine_limits.physics_zone_stack_mb != b.engine_limits.physics_zone_stack_mb ||
        a.engine_limits.stack_max_allocs != b.engine_limits.stack_max_allocs)
        mask |= kLimits;
    if (a.law != b.law) mask |= kLaw;
    if (a.sky.colour_linear.x != b.sky.colour_linear.x || a.sky.colour_linear.y != b.sky.colour_linear.y ||
        a.sky.colour_linear.z != b.sky.colour_linear.z || a.sky.intensity != b.sky.intensity)
        mask |= kSky;
    bool kits_same = a.kits.size() == b.kits.size();
    for (std::size_t i = 0; kits_same && i < a.kits.size(); ++i)
        kits_same = a.kits[i].key == b.kits[i].key && a.kits[i].counter == b.kits[i].counter && same_trs(a.kits[i].at, b.kits[i].at);
    if (!kits_same) mask |= kKits;
    return mask;
}

model::LevelFacts overlay(model::LevelFacts base, const model::LevelFacts& from, u8 mask) {
    if (mask & kMode) base.mode = from.mode;
    if (mask & kGametype) base.gametype = from.gametype;
    if (mask & kPostEffects) base.own_post_effects = from.own_post_effects;
    if (mask & kLimits) base.engine_limits = from.engine_limits;
    if (mask & kLaw) base.law = from.law;
    if (mask & kSky) base.sky = from.sky;
    if (mask & kKits) base.kits = from.kits;
    return base;
}

CommandId label_key(std::string_view kind, const std::string& label) {
    return static_cast<CommandId>(static_cast<u64>(rad_hash(std::string(kind) + '|' + label)) | 1u);
}

class SetLevelFactsCommand final : public model::Command {
public:
    SetLevelFactsCommand(model::LevelFacts next, model::LevelFacts previous, u8 mask, std::string label)
        : next_(std::move(next)), previous_(std::move(previous)), mask_(mask), label_(std::move(label)) {}
    void apply(model::DocumentEditor& e) override { e.set_level_facts(overlay(e.level_facts(), next_, mask_)); }
    void revert(model::DocumentEditor& e) override { e.set_level_facts(overlay(e.level_facts(), previous_, mask_)); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return label_key(kSetLevelFacts, label_); }
    std::size_t approx_bytes() const override {
        return sizeof(*this) + next_.law.size() + previous_.law.size() +
               (next_.kits.size() + previous_.kits.size()) * sizeof(model::KitInstance);
    }

private:
    model::LevelFacts next_;
    model::LevelFacts previous_;
    u8                mask_;
    std::string       label_;
};

class SetExportNameCommand final : public model::Command {
public:
    SetExportNameCommand(std::string next, std::string previous, std::string label)
        : next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}
    void apply(model::DocumentEditor& e) override { e.set_export_name(next_); }
    void revert(model::DocumentEditor& e) override { e.set_export_name(previous_); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return label_key(kSetExportName, label_); }
    std::size_t approx_bytes() const override { return sizeof(*this) + next_.size() + previous_.size(); }

private:
    std::string next_;
    std::string previous_;
    std::string label_;
};

model::LevelToken parent_token(const std::string& name) {
    return name.empty() ? IdentityFactory::null_token() : IdentityFactory::mint(name);
}

// The parent is identity (D-26): the step carries the NAME, which re-mints deterministically on replay.
class SetParentLevelCommand final : public model::Command {
public:
    SetParentLevelCommand(std::string next, std::string previous, std::string label)
        : next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}
    void apply(model::DocumentEditor& e) override { e.set_parent_token(parent_token(next_)); }
    void revert(model::DocumentEditor& e) override { e.set_parent_token(parent_token(previous_)); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return label_key(kSetParentLevel, label_); }
    std::size_t approx_bytes() const override { return sizeof(*this) + next_.size() + previous_.size(); }

private:
    std::string next_;
    std::string previous_;
    std::string label_;
};

}  // namespace

void write_level_facts(ByteWriter& w, const model::LevelFacts& f, bool with_post_effects) {
    w.u8v(static_cast<u8>(f.mode));
    w.u32v(f.engine_limits.thread_scratch_mb);
    w.u32v(f.engine_limits.physics_zone_stack_mb);
    w.u32v(f.engine_limits.stack_max_allocs);
    w.str(f.law);
    w.f32v(f.sky.colour_linear.x);
    w.f32v(f.sky.colour_linear.y);
    w.f32v(f.sky.colour_linear.z);
    w.f32v(f.sky.intensity);
    w.u32v(static_cast<u32>(f.kits.size()));
    for (const model::KitInstance& k : f.kits) {
        w.str(k.key);
        for (f32 v : {k.at.rot.x, k.at.rot.y, k.at.rot.z, k.at.rot.w, k.at.pos.x, k.at.pos.y, k.at.pos.z, k.at.scale.x,
                      k.at.scale.y, k.at.scale.z})
            w.f32v(v);
        w.u32v(k.counter);
    }
    w.str(f.gametype);
    if (with_post_effects) w.u8v(f.own_post_effects ? 1 : 0);
}

bool read_level_facts(ByteReader& r, model::LevelFacts& f, bool with_gametype, bool with_post_effects) {
    const u8 mode = r.u8v();
    if (mode > static_cast<u8>(model::StoredMode::Social)) return false;
    f.mode = static_cast<model::StoredMode>(mode);
    f.engine_limits.thread_scratch_mb = r.u32v();
    f.engine_limits.physics_zone_stack_mb = r.u32v();
    f.engine_limits.stack_max_allocs = r.u32v();
    f.law = r.str();
    f.sky.colour_linear.x = r.f32v();
    f.sky.colour_linear.y = r.f32v();
    f.sky.colour_linear.z = r.f32v();
    f.sky.intensity = r.f32v();
    const u32 count = r.u32v();
    if (!r.plausible(count, 4 + 40 + 4)) return false;
    f.kits.resize(count);
    for (model::KitInstance& k : f.kits) {
        k.key = r.str();
        for (f32* v : {&k.at.rot.x, &k.at.rot.y, &k.at.rot.z, &k.at.rot.w, &k.at.pos.x, &k.at.pos.y, &k.at.pos.z,
                       &k.at.scale.x, &k.at.scale.y, &k.at.scale.z})
            *v = r.f32v();
        k.counter = r.u32v();
    }
    if (with_gametype) f.gametype = r.str();
    if (with_post_effects) {
        const u8 own = r.u8v();
        if (own > 1) return false;
        f.own_post_effects = own == 1;
    }
    return r.ok();
}

bool level_facts_saved(const std::filesystem::path& project) {
    return saved_schema_at_least(project, kFirstSchemaWithLevelFacts);
}

namespace {

AuthoredCommand make_set_level_facts(model::LevelFacts next, model::LevelFacts previous, u8 mask, std::string label) {
    ByteWriter w;
    w.u8v(mask | kGametypeLayout);
    // The post-effects byte rides only in entries that change it, so a 3.7 entry reads unchanged.
    const bool with_post_effects = (mask & kPostEffects) != 0;
    write_level_facts(w, next, with_post_effects);
    write_level_facts(w, previous, with_post_effects);
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(kSetLevelFacts);
    out.entry.payload = w.take();
    out.command = std::make_unique<SetLevelFactsCommand>(std::move(next), std::move(previous), mask, std::move(label));
    return out;
}

template <class C>
AuthoredCommand make_name_step(std::string_view kind, std::string next, std::string previous, std::string label) {
    ByteWriter w;
    w.str(next);
    w.str(previous);
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(kind);
    out.entry.payload = w.take();
    out.command = std::make_unique<C>(std::move(next), std::move(previous), std::move(label));
    return out;
}

AuthoredCommand read_set_level_facts(ByteReader& r, const model::Document*, bool*) {
    const u8          stored = r.u8v();
    const bool        with_gametype = (stored & kGametypeLayout) != 0;
    const u8          mask = stored & ~kGametypeLayout;
    model::LevelFacts next;
    model::LevelFacts previous;
    const bool        with_post_effects = (mask & kPostEffects) != 0;
    if (mask == 0 || (mask & ~kAllFields) != 0 || !read_level_facts(r, next, with_gametype, with_post_effects) ||
        !read_level_facts(r, previous, with_gametype, with_post_effects))
        return {};
    std::string label = r.str();
    if (!r.ok()) return {};
    return make_set_level_facts(std::move(next), std::move(previous), mask, std::move(label));
}

template <class C, const std::string_view& Kind>
AuthoredCommand read_name_step(ByteReader& r, const model::Document*, bool*) {
    std::string next = r.str();
    std::string previous = r.str();
    std::string label = r.str();
    const auto usable = [](const std::string& name) { return name.empty() || is_plain_file_name(name); };   // it becomes part of a path
    if (!r.ok() || !usable(next) || !usable(previous)) return {};
    return make_name_step<C>(Kind, std::move(next), std::move(previous), std::move(label));
}

AuthoredCommand sample_level_facts() {
    model::LevelFacts previous;
    model::LevelFacts next;
    next.mode = model::StoredMode::Combat;
    next.engine_limits = {256, 64, 4096};
    next.law = "version=1;bounces=1";
    next.sky = {{0.25f, 0.5f, 0.75f}, 2.f};
    model::KitInstance kit;
    kit.key = "arena_match";
    kit.at.pos = {1.f, 2.f, 3.f};
    kit.counter = 1;
    next.kits.push_back(kit);
    next.gametype = "echo_arena_private";
    return make_set_level_facts(next, previous, changed_fields(next, previous), "Level settings");
}

AuthoredCommand sample_export_name() {
    return make_name_step<SetExportNameCommand>(kSetExportName, "my_map", "", "Map name");
}

AuthoredCommand sample_parent_level() {
    return make_name_step<SetParentLevelCommand>(kSetParentLevel, "mpl_arena_a", "", "Parent level");
}

// Every parent step in `entry`, in application order, compounds flattened.
void collect_parent_steps(const JournaledCommand& entry, std::vector<std::pair<std::string, std::string>>& out) {
    ByteReader r(entry.payload);
    if (entry.kind == kSetParentLevel) {
        std::string next = r.str();
        std::string previous = r.str();
        if (r.ok()) out.emplace_back(std::move(previous), std::move(next));
        return;
    }
    if (entry.kind != kCompoundKind) return;
    r.str();
    const u32 count = r.u32v();
    if (!r.plausible(count, 8)) return;
    for (u32 i = 0; i < count; ++i) {
        JournaledCommand part;
        part.kind = r.str();
        part.payload = r.blob();
        if (!r.ok()) return;
        collect_parent_steps(part, out);
    }
}

}  // namespace

Result<AuthoredCommand> author_set_level_facts(const model::LevelFacts& next, const model::LevelFacts& previous,
                                               std::string label) {
    return Result<AuthoredCommand>(make_set_level_facts(next, previous, changed_fields(next, previous), std::move(label)));
}

Result<AuthoredCommand> author_set_map_name(std::string next, std::string previous, std::string label) {
    return Result<AuthoredCommand>(
        make_name_step<SetExportNameCommand>(kSetExportName, std::move(next), std::move(previous), std::move(label)));
}

Result<AuthoredCommand> author_set_level_settings(const LevelSettings& next, const LevelSettings& previous,
                                                  std::string label) {
    std::vector<AuthoredCommand> parts;
    if (next.map_name != previous.map_name)
        parts.push_back(make_name_step<SetExportNameCommand>(kSetExportName, next.map_name, previous.map_name, label));
    if (next.parent_level != previous.parent_level)
        parts.push_back(make_name_step<SetParentLevelCommand>(kSetParentLevel, next.parent_level, previous.parent_level, label));
    if (const u8 mask = changed_fields(next.facts, previous.facts); mask != 0)
        parts.push_back(make_set_level_facts(next.facts, previous.facts, mask, label));
    // One changed part stands alone so that retyping the same field coalesces like any labelled edit.
    if (parts.size() == 1) return Result<AuthoredCommand>(std::move(parts.front()));
    return author_compound(std::move(parts), std::move(label));
}

std::optional<std::optional<std::string>> parent_level_after(std::span<const JournaledCommand> entries, bool undone) {
    std::vector<std::pair<std::string, std::string>> steps;
    for (const JournaledCommand& entry : entries) collect_parent_steps(entry, steps);
    if (steps.empty()) return std::nullopt;
    const std::string& name = undone ? steps.front().first : steps.back().second;
    return name.empty() ? std::optional<std::string>{} : std::optional<std::string>(name);
}

std::string_view level_mode_token(model::StoredMode mode) noexcept {
    switch (mode) {
        case model::StoredMode::Arena: return "arena";
        case model::StoredMode::Combat: return "combat";
        case model::StoredMode::Social: return "social";
        case model::StoredMode::Unset: return "";
    }
    return "";
}

std::optional<model::StoredMode> level_mode_of(std::string_view token) noexcept {
    if (token.empty()) return model::StoredMode::Unset;
    if (token == "arena") return model::StoredMode::Arena;
    if (token == "combat") return model::StoredMode::Combat;
    if (token == "social") return model::StoredMode::Social;
    return std::nullopt;
}

namespace journal {
std::span<const Entry> level_journal_entries() noexcept {
    static const std::array<Entry, 3> kEntries{{
        {kSetLevelFacts, &read_set_level_facts, &sample_level_facts},
        {kSetExportName, &read_name_step<SetExportNameCommand, kSetExportName>, &sample_export_name},
        {kSetParentLevel, &read_name_step<SetParentLevelCommand, kSetParentLevel>, &sample_parent_level},
    }};
    return kEntries;
}
}  // namespace journal

}  // namespace echo::persist
