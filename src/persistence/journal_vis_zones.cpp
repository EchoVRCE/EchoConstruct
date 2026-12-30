// VISZONES: the vis-zone and vis-rule commands and the byte layout the snapshot's vis sections share.
#include <echo/persistence/vis_zones.hpp>

#include <echo/codecs/visibility_resource.hpp>
#include <echo/document-model/commands.hpp>
#include <echo/persistence/edit_ops.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "journal_entry.hpp"

namespace echo::persist {
namespace {

using model::kVisStockZoneBit;
using model::VisRuleKind;
using model::VisSees;
using model::VisSeesOverride;
using model::VisStockZoneEdit;
using model::VisZoneId;
using model::VisZoneMode;

constexpr std::string_view kSetVisZones = "SetVisZones";
constexpr std::string_view kSetVisRules = "SetVisRules";
constexpr int              kIdDraws = 64;
// Stands where the stock edit count is, and is no possible count: `automatic` and then the count follow it.
constexpr u32              kAutomaticMark = 0xFFFFFFFFu;

Result<AuthoredCommand> refuse(std::string code, std::string message) {
    return Result<AuthoredCommand>(
        std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

std::optional<u32> stock_volume(VisZoneId id) {
    if ((id & kVisStockZoneBit) == 0) return std::nullopt;
    const u64 volume = id & ~kVisStockZoneBit;
    if (volume > std::numeric_limits<u32>::max()) return std::nullopt;
    return static_cast<u32>(volume);
}

const VisStockZoneEdit* find_stock(const VisZoneModel& m, u32 volume) {
    const auto it = std::lower_bound(m.stock.begin(), m.stock.end(), volume,
                                     [](const VisStockZoneEdit& e, u32 v) { return e.volume < v; });
    return it != m.stock.end() && it->volume == volume ? &*it : nullptr;
}

bool has_user(const VisZoneModel& m, VisZoneId id) {
    const auto it = std::lower_bound(m.user.begin(), m.user.end(), id,
                                     [](const VisUserZone& z, VisZoneId v) { return z.id < v; });
    return it != m.user.end() && it->id == id;
}

// `carried_volumes` is the carried PVS's volume count when the caller knows it; the shape check passes none.
bool zone_exists(const VisZoneModel& m, VisZoneId id, std::optional<std::size_t> carried_volumes) {
    if (const std::optional<u32> volume = stock_volume(id)) {
        if (carried_volumes && *volume >= *carried_volumes) return false;
        const VisStockZoneEdit* edit = find_stock(m, *volume);
        return edit == nullptr || !edit->deleted;
    }
    return (id & kVisStockZoneBit) == 0 && has_user(m, id);
}

std::string box_problem(const Obb& box) {
    const std::array<f32, 10> values{box.pos.x, box.pos.y, box.pos.z, box.rot.x, box.rot.y,
                                     box.rot.z, box.rot.w, box.half.x, box.half.y, box.half.z};
    for (const f32 v : values) {
        if (!std::isfinite(v)) return "a box value is not finite";
    }
    const f32 norm2 = box.rot.x * box.rot.x + box.rot.y * box.rot.y + box.rot.z * box.rot.z + box.rot.w * box.rot.w;
    if (std::fabs(norm2 - 1.f) > 1e-3f) return "a box rotation is not a unit quaternion";
    for (const f32 h : {box.half.x, box.half.y, box.half.z}) {
        if (!(h >= kVisMinHalf && h <= kVisMaxHalf)) return "a box half extent is outside [0.05, 50000] m";
    }
    return {};
}

bool valid_mode(VisZoneMode mode) { return static_cast<u8>(mode) <= static_cast<u8>(VisZoneMode::AllVisible); }

std::string rule_problem(const VisObjectRule& rule) {
    if (rule.kind == VisRuleKind::Always) {
        return rule.zones.empty() ? std::string{} : "an Always rule names zones";
    }
    if (rule.kind != VisRuleKind::Zones) return "a rule kind is neither Always nor Zones";
    if (rule.zones.empty()) return "a Zones rule names no zone";
    for (std::size_t i = 1; i < rule.zones.size(); ++i) {
        if (!(rule.zones[i - 1] < rule.zones[i])) return "a rule's zones are not sorted and unique";
    }
    return {};
}

std::optional<std::vector<Obb>> carried_volumes(const model::Document& doc) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::visibility_emitter().type_name)));
    for (const model::Resource& res : doc.resources) {
        if (res.kind != model::ResourceKind::Opaque || res.name != name) continue;
        const auto* body = std::get_if<model::OpaqueBody>(&res.body);
        if (body == nullptr) return std::nullopt;
        Result<std::vector<u8>> bytes = codecs::visibility_model_from_body(*body);
        if (!bytes.has_value()) return std::nullopt;
        Result<codecs::VisibilityResource> pvs = codecs::decode_visibility_resource(bytes.value());
        if (!pvs.has_value()) return std::nullopt;
        std::vector<Obb> boxes;
        boxes.reserve(pvs.value().volumes.size());
        for (const codecs::VisibilityBox& v : pvs.value().volumes) boxes.push_back(Obb{v.centre, v.rotation, v.half});
        return boxes;
    }
    return std::nullopt;
}

class SetVisZonesCommand final : public model::Command {
public:
    SetVisZonesCommand(VisZoneModel next, VisZoneModel previous, std::string label)
        : next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}
    void        apply(model::DocumentEditor& e) override { e.set_vis_zones(next_); }
    void        revert(model::DocumentEditor& e) override { e.set_vis_zones(previous_); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override { return sizeof(*this) + bytes_of(next_) + bytes_of(previous_) + label_.size(); }

private:
    static std::size_t bytes_of(const VisZoneModel& m) {
        std::size_t n = m.stock.size() * sizeof(VisStockZoneEdit) + m.user.size() * sizeof(VisUserZone) +
                        m.sees.size() * sizeof(VisSeesOverride);
        for (const VisStockZoneEdit& e : m.stock) n += e.name.size();
        for (const VisUserZone& z : m.user) n += z.name.size();
        return n;
    }
    VisZoneModel next_;
    VisZoneModel previous_;
    std::string  label_;
};

struct RuleRow {
    ActorNameHash                actor{};
    std::optional<VisObjectRule> next;
    std::optional<VisObjectRule> previous;
};

struct RuleSide {
    std::vector<VisObjectRule> upserts;
    std::vector<ActorNameHash> removals;
};

class SetVisRulesCommand final : public model::Command {
public:
    SetVisRulesCommand(RuleSide next, RuleSide previous, std::size_t payload_bytes, std::string label)
        : next_(std::move(next)), previous_(std::move(previous)), payload_bytes_(payload_bytes), label_(std::move(label)) {}
    void        apply(model::DocumentEditor& e) override { e.set_vis_rules_delta(next_.upserts, next_.removals); }
    void        revert(model::DocumentEditor& e) override { e.set_vis_rules_delta(previous_.upserts, previous_.removals); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override { return sizeof(*this) + 2 * payload_bytes_ + label_.size(); }

private:
    RuleSide    next_;
    RuleSide    previous_;
    std::size_t payload_bytes_;
    std::string label_;
};

void write_box(ByteWriter& w, const Obb& b) {
    for (const f32 v : {b.pos.x, b.pos.y, b.pos.z, b.rot.x, b.rot.y, b.rot.z, b.rot.w, b.half.x, b.half.y, b.half.z})
        w.f32v(v);
}

Obb read_box(ByteReader& r) {
    Obb b;
    b.pos = {r.f32v(), r.f32v(), r.f32v()};
    b.rot = {r.f32v(), r.f32v(), r.f32v(), r.f32v()};
    b.half = {r.f32v(), r.f32v(), r.f32v()};
    return b;
}

void write_rule_body(ByteWriter& w, const VisObjectRule& rule) {
    w.u8v(static_cast<u8>(rule.kind));
    w.u32v(static_cast<u32>(rule.zones.size()));
    for (const VisZoneId z : rule.zones) w.u64v(z);
}

bool read_rule_body(ByteReader& r, ActorNameHash actor, VisObjectRule& rule) {
    rule.actor = actor;
    rule.kind = static_cast<VisRuleKind>(r.u8v());
    const u32 count = r.u32v();
    if (!r.plausible(count, 8)) return false;
    rule.zones.resize(count);
    for (VisZoneId& z : rule.zones) z = r.u64v();
    return r.ok() && rule_problem(rule).empty();
}

void write_optional_rule(ByteWriter& w, const std::optional<VisObjectRule>& rule) {
    w.boolv(rule.has_value());
    if (rule) write_rule_body(w, *rule);
}

bool read_optional_rule(ByteReader& r, ActorNameHash actor, std::optional<VisObjectRule>& rule) {
    rule.reset();
    if (!r.boolv()) return r.ok();
    VisObjectRule body;
    if (!read_rule_body(r, actor, body)) return false;
    rule = std::move(body);
    return true;
}

AuthoredCommand make_zone_step(VisZoneModel next, VisZoneModel previous, std::string label) {
    ByteWriter w;
    journal::write_vis_zones(w, next);
    journal::write_vis_zones(w, previous);
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(kSetVisZones);
    out.entry.payload = w.take();
    out.command = std::make_unique<SetVisZonesCommand>(std::move(next), std::move(previous), std::move(label));
    return out;
}

// `rows` sorted by actor, unique.
AuthoredCommand make_rule_step(const std::vector<RuleRow>& rows, std::string label) {
    ByteWriter w;
    w.u32v(static_cast<u32>(rows.size()));
    RuleSide next, previous;
    for (const RuleRow& row : rows) {
        w.u64v(static_cast<u64>(row.actor));
        write_optional_rule(w, row.next);
        write_optional_rule(w, row.previous);
        if (row.next) next.upserts.push_back(*row.next);
        else next.removals.push_back(row.actor);
        if (row.previous) previous.upserts.push_back(*row.previous);
        else previous.removals.push_back(row.actor);
    }
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(kSetVisRules);
    out.entry.payload = w.take();
    out.command = std::make_unique<SetVisRulesCommand>(std::move(next), std::move(previous), out.entry.payload.size(),
                                                       std::move(label));
    return out;
}

AuthoredCommand read_zone_step(ByteReader& r, const model::Document*, bool*) {
    VisZoneModel next, previous;
    if (!journal::read_vis_zones(r, next) || !journal::read_vis_zones(r, previous)) return {};
    std::string label = r.str();
    if (!r.ok()) return {};
    return make_zone_step(std::move(next), std::move(previous), std::move(label));
}

AuthoredCommand read_rule_step(ByteReader& r, const model::Document*, bool*) {
    const u32 count = r.u32v();
    if (!r.plausible(count, 10)) return {};
    std::vector<RuleRow> rows(count);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        rows[i].actor = ActorNameHash{r.u64v()};
        if (i > 0 && !(rows[i - 1].actor < rows[i].actor)) return {};
        if (!read_optional_rule(r, rows[i].actor, rows[i].next) || !read_optional_rule(r, rows[i].actor, rows[i].previous))
            return {};
    }
    std::string label = r.str();
    if (!r.ok()) return {};
    return make_rule_step(rows, std::move(label));
}

constexpr VisZoneId kSampleUserZone = 0x0123456789ABCDEFull;

AuthoredCommand sample_zone_step() {
    VisZoneModel next;
    next.stock.push_back(VisStockZoneEdit{2, false, std::nullopt, VisZoneMode::AllVisible, "Disc room"});
    next.user.push_back(VisUserZone{kSampleUserZone, "Annex", Obb{{1.f, 2.f, 3.f}, {}, {4.f, 5.f, 6.f}}, VisZoneMode::Rules});
    next.sees.push_back(VisSeesOverride{kVisStockZoneBit | 2, kSampleUserZone, VisSees::Hide});
    return make_zone_step(std::move(next), {}, "Add visibility zone");
}

AuthoredCommand sample_rule_step() {
    const ActorNameHash actor{0x1122334455667788ull};
    std::vector<RuleRow> rows{{actor, VisObjectRule{actor, VisRuleKind::Zones, {kSampleUserZone}},
                               VisObjectRule{actor, VisRuleKind::Always, {}}}};
    return make_rule_step(rows, "Tie to zone");
}

u64 random_user_id() {
    thread_local std::mt19937_64 rng = [] {
        std::random_device rd;
        return std::mt19937_64((static_cast<u64>(rd()) << 32) ^ rd());
    }();
    return rng() & kVisUserIdMask;
}

std::size_t volume_count_or_zero(const std::optional<std::vector<Obb>>& carried) {
    return carried ? carried->size() : 0;
}

}  // namespace

std::optional<std::vector<Obb>> vis_carried_volumes(const model::Document& doc) { return carried_volumes(doc); }

namespace journal {

void write_vis_zones(ByteWriter& w, const VisZoneModel& m) {
    if (m.automatic) {
        w.u32v(kAutomaticMark);
        w.boolv(*m.automatic);
    }
    w.u32v(static_cast<u32>(m.stock.size()));
    for (const VisStockZoneEdit& e : m.stock) {
        w.u32v(e.volume);
        w.boolv(e.deleted);
        w.boolv(e.box.has_value());
        if (e.box) write_box(w, *e.box);
        w.u8v(static_cast<u8>(e.mode));
        w.str(e.name);
    }
    w.u32v(static_cast<u32>(m.user.size()));
    for (const VisUserZone& z : m.user) {
        w.u64v(z.id);
        w.str(z.name);
        write_box(w, z.box);
        w.u8v(static_cast<u8>(z.mode));
    }
    w.u32v(static_cast<u32>(m.sees.size()));
    for (const VisSeesOverride& s : m.sees) {
        w.u64v(s.from);
        w.u64v(s.to);
        w.u8v(static_cast<u8>(s.state));
    }
}

bool read_vis_zones(ByteReader& r, VisZoneModel& m) {
    m = {};
    u32 stock = r.u32v();
    if (stock == kAutomaticMark) {
        r.boolv();
        m.automatic = false;   // zones worked out from walls hid nothing, so a map that asked for them opens without
        stock = r.u32v();
    }
    if (!r.plausible(stock, 11)) return false;
    m.stock.resize(stock);
    for (VisStockZoneEdit& e : m.stock) {
        e.volume = r.u32v();
        e.deleted = r.boolv();
        if (r.boolv()) e.box = read_box(r);
        e.mode = static_cast<VisZoneMode>(r.u8v());
        e.name = r.str();
    }
    const u32 user = r.u32v();
    if (!r.plausible(user, 53)) return false;
    m.user.resize(user);
    for (VisUserZone& z : m.user) {
        z.id = r.u64v();
        z.name = r.str();
        z.box = read_box(r);
        z.mode = static_cast<VisZoneMode>(r.u8v());
    }
    const u32 sees = r.u32v();
    if (!r.plausible(sees, 17)) return false;
    m.sees.resize(sees);
    for (VisSeesOverride& s : m.sees) {
        s.from = r.u64v();
        s.to = r.u64v();
        s.state = static_cast<VisSees>(r.u8v());
    }
    return r.ok() && vis_zone_model_problem(m).empty();
}

void write_vis_rules(ByteWriter& w, const std::vector<VisObjectRule>& rules) {
    w.u32v(static_cast<u32>(rules.size()));
    for (const VisObjectRule& rule : rules) {
        w.u64v(static_cast<u64>(rule.actor));
        write_rule_body(w, rule);
    }
}

bool read_vis_rules(ByteReader& r, std::vector<VisObjectRule>& rules) {
    const u32 count = r.u32v();
    if (!r.plausible(count, 13)) return false;
    rules.assign(count, {});
    for (std::size_t i = 0; i < rules.size(); ++i) {
        const ActorNameHash actor{r.u64v()};
        if (i > 0 && !(rules[i - 1].actor < actor)) return false;
        if (!read_rule_body(r, actor, rules[i])) return false;
    }
    return r.ok();
}

std::span<const Entry> vis_zone_journal_entries() noexcept {
    static const std::array<Entry, 2> kEntries{{{kSetVisZones, &read_zone_step, &sample_zone_step},
                                                {kSetVisRules, &read_rule_step, &sample_rule_step}}};
    return kEntries;
}

}  // namespace journal

std::string vis_zone_model_problem(const VisZoneModel& m) {
    if (m.user.size() > kVisMaxUserZones) return "more than 256 user zones";
    if (m.sees.size() > kVisMaxSeesOverrides) return "more than 4096 sees overrides";
    for (std::size_t i = 0; i < m.stock.size(); ++i) {
        const VisStockZoneEdit& e = m.stock[i];
        if (i > 0 && !(m.stock[i - 1].volume < e.volume)) return "stock zone edits are not sorted by volume and unique";
        if (!valid_mode(e.mode)) return "a stock zone's mode is not Baked, Rules or AllVisible";
        if (e.box) {
            if (std::string why = box_problem(*e.box); !why.empty()) return "stock zone " + std::to_string(e.volume) + ": " + why;
        }
        if (e == VisStockZoneEdit{e.volume}) return "stock zone " + std::to_string(e.volume) + " holds an edit equal to the default";
    }
    for (std::size_t i = 0; i < m.user.size(); ++i) {
        const VisUserZone& z = m.user[i];
        if (z.id == 0 || z.id > kVisUserIdMask) return "a user zone id is outside 1 .. 2^62-1";
        if (i > 0 && !(m.user[i - 1].id < z.id)) return "user zones are not sorted by id and unique";
        if (z.mode != VisZoneMode::Rules && z.mode != VisZoneMode::AllVisible) return "user zone \"" + z.name + "\" is not Rules or AllVisible";
        if (std::string why = box_problem(z.box); !why.empty()) return "user zone \"" + z.name + "\": " + why;
    }
    for (std::size_t i = 0; i < m.sees.size(); ++i) {
        const VisSeesOverride& s = m.sees[i];
        if (i > 0 && !(std::pair(m.sees[i - 1].from, m.sees[i - 1].to) < std::pair(s.from, s.to)))
            return "sees overrides are not sorted by (from, to) and unique";
        if (s.from == s.to) return "a sees override names one zone on both sides";
        if (s.state != VisSees::See && s.state != VisSees::Hide) return "a sees override is neither See nor Hide";
        if (!zone_exists(m, s.from, std::nullopt) || !zone_exists(m, s.to, std::nullopt))
            return "a sees override names a zone the model lacks";
    }
    return {};
}

Result<AuthoredCommand> author_set_vis_zones(const model::Document& doc, VisZoneModel next, std::string label) {
    const auto by_volume = [](const VisStockZoneEdit& a, const VisStockZoneEdit& b) { return a.volume < b.volume; };
    std::stable_sort(next.stock.begin(), next.stock.end(), by_volume);
    std::stable_sort(next.user.begin(), next.user.end(), [](const VisUserZone& a, const VisUserZone& b) { return a.id < b.id; });
    std::stable_sort(next.sees.begin(), next.sees.end(), [](const VisSeesOverride& a, const VisSeesOverride& b) {
        return std::pair(a.from, a.to) < std::pair(b.from, b.to);
    });
    const std::optional<std::vector<Obb>> carried = next.stock.empty() && std::none_of(next.sees.begin(), next.sees.end(),
        [](const VisSeesOverride& s) { return stock_volume(s.from) || stock_volume(s.to); })
        ? std::nullopt : carried_volumes(doc);
    const std::size_t volumes = volume_count_or_zero(carried);
    for (VisStockZoneEdit& e : next.stock) {
        if (e.volume >= volumes)
            return refuse("VIS.MODEL.NO_VOLUME", "stock zone " + std::to_string(e.volume) + " is not a volume of the level's carried PVS");
        if (e.box && model::vis_bits_equal(*e.box, (*carried)[e.volume])) e.box.reset();
    }
    std::erase_if(next.stock, [](const VisStockZoneEdit& e) { return e == VisStockZoneEdit{e.volume}; });
    if (std::string why = vis_zone_model_problem(next); !why.empty()) return refuse("VIS.MODEL.INVALID", why);
    for (const VisSeesOverride& s : next.sees) {
        if (!zone_exists(next, s.from, volumes) || !zone_exists(next, s.to, volumes))
            return refuse("VIS.MODEL.MISSING_ZONE", "a sees override names a stock zone the carried PVS lacks");
    }
    return Result<AuthoredCommand>(make_zone_step(std::move(next), doc.vis_zones, std::move(label)));
}

Result<AuthoredCommand> author_add_vis_zone(const model::Document& doc, VisUserZone zone, std::string label,
                                            const VisIdSource& ids) {
    if (zone.mode == VisZoneMode::Baked) return refuse("VIS.MODEL.INVALID", "a user zone cannot be Baked");
    if (doc.vis_zones.user.size() >= kVisMaxUserZones) return refuse("VIS.MODEL.INVALID", "more than 256 user zones");
    zone.id = 0;
    for (int draw = 0; draw < kIdDraws && zone.id == 0; ++draw) {
        const u64 candidate = ids ? ids() : random_user_id();
        if (candidate != 0 && candidate <= kVisUserIdMask && !has_user(doc.vis_zones, candidate)) zone.id = candidate;
    }
    if (zone.id == 0) return refuse("VIS.MODEL.NO_ID", "the id source gave no unused user zone id in 64 draws");
    VisZoneModel next = doc.vis_zones;
    const auto at = std::lower_bound(next.user.begin(), next.user.end(), zone.id,
                                     [](const VisUserZone& z, VisZoneId v) { return z.id < v; });
    next.user.insert(at, std::move(zone));
    return author_set_vis_zones(doc, std::move(next), std::move(label));
}

Result<AuthoredCommand> author_set_vis_rules(const model::Document& doc, std::span<const VisRuleChange> changes,
                                             std::string label) {
    std::optional<std::size_t> volumes;
    std::vector<RuleRow> rows;
    rows.reserve(changes.size());
    for (const VisRuleChange& change : changes) {
        RuleRow row{change.actor, change.next, std::nullopt};
        if (row.next) {
            VisObjectRule& rule = *row.next;
            if (rule.actor != change.actor) return refuse("VIS.RULE.INVALID", "a rule's actor differs from its change's");
            std::sort(rule.zones.begin(), rule.zones.end());
            rule.zones.erase(std::unique(rule.zones.begin(), rule.zones.end()), rule.zones.end());
            if (std::string why = rule_problem(rule); !why.empty()) return refuse("VIS.RULE.INVALID", why);
            for (const VisZoneId z : rule.zones) {
                if (stock_volume(z) && !volumes) volumes = volume_count_or_zero(carried_volumes(doc));
                if (!zone_exists(doc.vis_zones, z, volumes))
                    return refuse("VIS.RULE.MISSING_ZONE", "a rule names a visibility zone the level does not have");
            }
        }
        const auto it = std::lower_bound(doc.vis_rules.begin(), doc.vis_rules.end(), change.actor,
                                         [](const VisObjectRule& r, ActorNameHash a) { return r.actor < a; });
        if (it != doc.vis_rules.end() && it->actor == change.actor) row.previous = *it;
        rows.push_back(std::move(row));
    }
    std::sort(rows.begin(), rows.end(), [](const RuleRow& a, const RuleRow& b) { return a.actor < b.actor; });
    for (std::size_t i = 1; i < rows.size(); ++i) {
        if (rows[i - 1].actor == rows[i].actor) return refuse("VIS.RULE.INVALID", "one actor is named twice in a rule change");
    }
    return Result<AuthoredCommand>(make_rule_step(rows, std::move(label)));
}

Result<AuthoredCommand> author_delete_vis_zone(const model::Document& doc, VisZoneId id, std::string label) {
    const std::optional<u32> volume = stock_volume(id);
    const std::optional<std::size_t> volumes =
        volume ? std::optional<std::size_t>(volume_count_or_zero(carried_volumes(doc))) : std::nullopt;
    if (!zone_exists(doc.vis_zones, id, volumes))
        return refuse("VIS.MODEL.MISSING_ZONE", "the visibility zone to delete does not exist");
    VisZoneModel next = doc.vis_zones;
    if (volume) {
        const auto at = std::lower_bound(next.stock.begin(), next.stock.end(), *volume,
                                         [](const VisStockZoneEdit& e, u32 v) { return e.volume < v; });
        if (at != next.stock.end() && at->volume == *volume) at->deleted = true;
        else next.stock.insert(at, VisStockZoneEdit{*volume, true});
    } else {
        std::erase_if(next.user, [id](const VisUserZone& z) { return z.id == id; });
    }
    std::erase_if(next.sees, [id](const VisSeesOverride& s) { return s.from == id || s.to == id; });
    AuthoredCommand zone_step = make_zone_step(std::move(next), doc.vis_zones, label);

    std::vector<RuleRow> rows;
    for (const VisObjectRule& rule : doc.vis_rules) {
        if (rule.kind != VisRuleKind::Zones || !std::binary_search(rule.zones.begin(), rule.zones.end(), id)) continue;
        VisObjectRule dropped = rule;
        std::erase(dropped.zones, id);
        if (dropped.zones.empty()) dropped.kind = VisRuleKind::Always;
        rows.push_back(RuleRow{rule.actor, std::move(dropped), rule});
    }
    if (rows.empty()) return Result<AuthoredCommand>(std::move(zone_step));
    std::vector<AuthoredCommand> parts;
    parts.push_back(std::move(zone_step));
    parts.push_back(make_rule_step(rows, label));
    return author_compound(std::move(parts), std::move(label));
}

}  // namespace echo::persist
