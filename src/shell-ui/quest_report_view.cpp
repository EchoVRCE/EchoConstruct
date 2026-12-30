#include <ui/quest_report_view.hpp>

#include <algorithm>
#include <ctime>
#include <tuple>

#include <echo/document-model/document.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/quest_overrides.hpp>
#include <echo/quest/rules.hpp>
#include <echo/persistence/minted_name.hpp>
#include <ui/controller.hpp>

namespace echo::ui {
namespace {

using Kind = model::QuestActorOverride::Kind;

QuestReportSnapshot            g_last;
std::optional<QuestFixRequest> g_request;

Diagnostic refusal(std::string code, std::string message, std::string subject = {}) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

template <class T>
Result<T> refused(std::string code, std::string message, std::string subject = {}) {
    return Result<T>(std::vector{refusal(std::move(code), std::move(message), std::move(subject))});
}

std::string local_time_now() {
    char              text[16]{};
    const std::time_t now = std::time(nullptr);
    std::tm           local{};
    if (localtime_s(&local, &now) == 0) std::strftime(text, sizeof text, "%H:%M", &local);
    return text;
}

void fill(std::string& out, std::string_view text, const quest::ConversionEntry& e) {
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t open = text.find('{', at);
        out.append(text.substr(at, open - at));
        if (open == std::string_view::npos) return;
        const std::size_t close = text.find('}', open);
        if (close == std::string_view::npos) {
            out.append(text.substr(open));
            return;
        }
        const std::string_view key = text.substr(open, close - open + 1);
        if (key == "{subject}") out += persistence::shown_actor_name(e.subject);
        else if (key == "{original}") out += e.original;
        else if (key == "{replacement}") out += e.replacement;
        else if (key == "{reason}") out += e.reason.empty() ? std::string("see the report") : e.reason;
        else out += key;
        at = close + 1;
    }
}

void plural(std::string& out, u32 n, std::string_view one, std::string_view many) {
    if (n == 0) return;
    if (!out.empty()) out += " \xC2\xB7 ";   // U+00B7 middle dot
    out += std::to_string(n);
    out += ' ';
    out += n == 1 ? one : many;
}

std::vector<model::QuestActorOverride> overrides_of(const model::QuestOverrides& layer, ActorNameHash actor) {
    std::vector<model::QuestActorOverride> out;
    for (const model::QuestActorOverride& o : layer.actors)
        if (o.actor == actor) out.push_back(o);
    return out;
}

// The texture an entry names, as the project's Quest texture rows spell it; its original is only its format and size.
std::string texture_of(const quest::ConversionEntry& e) { return e.name == 0 ? std::string() : key_spelling(foundation::HexKey(e.name, foundation::k0xHex16)); }

model::QuestOverrides with_texture_format(model::QuestOverrides layer, const std::string& texture, std::string_view format) {
    const auto row = std::ranges::find(layer.textures, texture, &model::QuestTextureSetting::texture);
    if (row == layer.textures.end()) layer.textures.push_back({texture, std::string(format), 0});
    else row->footprint = format;
    return layer;
}

Result<model::QuestOverrides> remove_override(model::QuestOverrides layer, const quest::ConversionEntry& e) {
    const model::QuestOverrides before = layer;
    const ActorNameHash         actor{e.actor};
    const auto drop_kind = [&](Kind kind) {
        std::erase_if(layer.actors, [&](const model::QuestActorOverride& o) { return o.actor == actor && o.kind == kind; });
    };
    const std::string_view rule = e.rule;
    if (rule == "QS.OVERRIDE.HIDE") drop_kind(Kind::Hide);
    else if (rule == "QS.OVERRIDE.REPLACE_ASSET") drop_kind(Kind::ReplaceAsset);
    else if (rule == "QS.OVERRIDE.LOD_BIAS") drop_kind(Kind::LodBias);
    else if (rule == "QS.OVERRIDE.MISSING_ACTOR") std::erase_if(layer.actors, [&](const model::QuestActorOverride& o) { return o.actor == actor; });
    else if (rule == "QS.OVERRIDE.TEXTURE_CAP") layer.texture_max_dim.reset();
    else if (rule == "QS.OVERRIDE.KEEP_SEPARATE") drop_kind(Kind::KeepSeparate);
    else if (rule == "QS.OVERRIDE.KEEP_FULL_SIZE") layer.keep_full_size = false;
    else if (rule == "QS.OVERRIDE.LOWSPEC_WORLD") layer.world = model::QuestWorld::Project;
    else if (rule == "QS.OVERRIDE.TEXTURE") std::erase_if(layer.textures, [&](const model::QuestTextureSetting& t) {
            return t.texture == e.subject || (e.subject_id != 0 && foundation::parse_hex(t.texture, foundation::k0xHex16) == e.subject_id);
        });
    else return refused<model::QuestOverrides>("QUEST.FIX.CHOICE", "Remove this override applies only to your own overrides.", e.rule);
    if (layer == before)
        return refused<model::QuestOverrides>("QUEST.FIX.STALE", "That override is already gone; export to Quest again to refresh the report.", e.subject);
    return layer;
}

std::string journal_label(const QuestFix& fix) {
    std::string label(fix.label);
    if (label.ends_with("...")) label.resize(label.size() - 3);
    return label;
}

}  // namespace

void publish_quest_report(std::shared_ptr<const quest::ConversionReport> report, QuestReportKind kind, std::string level,
                          std::filesystem::path folder) {
    if (!report) return;
    const u64 generation = g_last.generation + 1;
    g_last = {std::move(report), kind, std::move(level), std::move(folder), local_time_now(), generation};
}

const QuestReportSnapshot& last_quest_report() noexcept { return g_last; }

void clear_quest_report() {
    const u64 generation = g_last.generation + 1;
    g_last = {};
    g_last.generation = generation;
    g_request.reset();
}

QuestReportCounts count_quest_report(const quest::ConversionReport& report) {
    QuestReportCounts n;
    for (const quest::ConversionEntry& e : report.entries()) {
        if (e.severity == Severity::Warning) ++n.warnings;
        if (e.rule == "QS.COSMETIC.UNVERIFIED") {
            ++n.cosmetics;
            continue;
        }
        switch (e.step) {
            case quest::Step::Converted: ++n.converted; break;
            case quest::Step::Dropped: ++n.dropped; break;
            case quest::Step::Override: ++n.overrides; break;
            case quest::Step::Same: n.unverified += e.unverified ? 1 : 0; break;
        }
    }
    n.hard_stops = static_cast<u32>(report.hard_stops().size());
    return n;
}

std::string quest_report_summary(const QuestReportCounts& n) {
    std::string out;
    if (n.hard_stops > 0) out = n.hard_stops == 1 ? "Stopped by 1 problem" : "Stopped by " + std::to_string(n.hard_stops) + " problems";
    plural(out, n.dropped, "dropped", "dropped");
    plural(out, n.converted, "converted", "converted");
    plural(out, n.cosmetics, "cosmetic unverified", "cosmetics unverified");
    plural(out, n.unverified, "unverified", "unverified");
    plural(out, n.overrides, "override", "overrides");
    return out.empty() ? std::string("Nothing changes on Quest") : out;
}

QuestReportGroup quest_report_group(const quest::ConversionEntry& e) noexcept {
    switch (e.step) {
        case quest::Step::Dropped: return QuestReportGroup::Dropped;
        case quest::Step::Converted: return QuestReportGroup::Converted;
        case quest::Step::Override: return QuestReportGroup::Override;
        case quest::Step::Same: break;
    }
    return QuestReportGroup::Unverified;
}

std::string_view quest_report_group_title(QuestReportGroup g) noexcept {
    switch (g) {
        case QuestReportGroup::Dropped: return "Dropped on Quest";
        case QuestReportGroup::Converted: return "Stand-ins and conversions";
        case QuestReportGroup::Unverified: return "Carried, not yet tested on a headset";
        case QuestReportGroup::Override: return "Your overrides";
    }
    return {};
}

std::string_view quest_report_group_note(QuestReportGroup g) noexcept {
    switch (g) {
        case QuestReportGroup::Dropped: return "Quest cannot show these, so the Quest level leaves them out. The PC level keeps them.";
        case QuestReportGroup::Converted: return "Quest has no exact match, so the closest Quest version is used.";
        case QuestReportGroup::Unverified: return "Kept as on PC. They are expected to work but no Quest level proves it yet.";
        case QuestReportGroup::Override: return "Changes you asked for, applied to the Quest level only.";
    }
    return {};
}

std::string_view quest_family_title(std::string_view family) {
    const std::optional<quest::Family> f = quest::family_from_name(family);
    if (!f) return {};
    for (const quest::FamilyRules& rules : quest::quest_rules_table())
        if (rules.f == *f) return rules.title;
    return {};
}

std::vector<u32> quest_report_order(const quest::ConversionReport& report) {
    const std::span<const quest::ConversionEntry> entries = report.entries();
    std::vector<std::tuple<QuestReportGroup, int, std::string_view, u32, u32>> keys;
    keys.reserve(entries.size());
    for (u32 i = 0; i < entries.size(); ++i) {
        const quest::ConversionEntry& e = entries[i];
        keys.emplace_back(quest_report_group(e), e.severity == Severity::Warning ? 0 : 1, quest_family_title(e.family), e.id, i);
    }
    std::ranges::sort(keys);
    std::vector<u32> order;
    order.reserve(keys.size());
    for (const auto& key : keys) order.push_back(std::get<4>(key));
    return order;
}

std::span<const QuestFix> quest_fixes_for(std::string_view code) {
    const std::span<const QuestFix> table = quest_fix_table();
    const auto rows = std::ranges::equal_range(table, code, {}, &QuestFix::code);   // sorted: check_quest_fix_table
    return {rows.begin(), rows.end()};
}

const QuestFix* find_quest_fix(std::string_view code, std::string_view fix_key) {
    for (const QuestFix& fix : quest_fixes_for(code))
        if (fix.fix_key == fix_key) return &fix;
    return nullptr;
}

std::string quest_fix_hint(const QuestFix& fix, const quest::ConversionEntry& e) {
    std::string out;
    fill(out, fix.hint, e);
    return out;
}

std::vector<std::string> check_quest_fix_table(std::span<const QuestFix> table) {
    std::vector<std::string> defects;
    for (std::size_t i = 0; i < table.size(); ++i) {
        const QuestFix& row = table[i];
        const std::string where = "fix table: " + std::string(row.code) + " " + std::string(row.fix_key);
        if (i > 0 && table[i - 1].code > row.code) defects.push_back(where + ": out of order");
        if (quest::find_rule_code(row.code) == nullptr) defects.push_back(where + ": not a quest_rule_codes() code");
        if (row.hint.empty()) defects.push_back(where + ": no hint");
        if (row.kind != PreflightFix::None && row.label.empty()) defects.push_back(where + ": a fix without a button label");
        for (std::size_t j = 0; j < i; ++j)
            if (table[j].code == row.code && table[j].fix_key == row.fix_key) defects.push_back(where + ": duplicate row");
    }
    for (const quest::RuleCode& rule : quest::quest_rule_codes()) {
        std::size_t rows = 0, none = 0;
        for (const QuestFix& row : table) {
            if (row.code != rule.code) continue;
            ++rows;
            none += row.kind == PreflightFix::None;
        }
        if (rows == 0) defects.push_back("fix table: no row for " + std::string(rule.code));
        if (none > 0 && rows > 1) defects.push_back("fix table: " + std::string(rule.code) + " has a none row beside a fix");
    }
    return defects;
}

bool quest_fix_needs_choice(PreflightFix kind) noexcept {
    return kind == PreflightFix::QuestReplaceModel || kind == PreflightFix::QuestTextureCap;
}

bool quest_fix_edits_layer(PreflightFix kind) noexcept {
    switch (kind) {
        case PreflightFix::QuestHide:
        case PreflightFix::QuestReplaceModel:
        case PreflightFix::QuestKeepRaw:
        case PreflightFix::QuestTakeSuggestion:
        case PreflightFix::QuestTextureCap:
        case PreflightFix::QuestRemoveOverride: return true;
        default: return false;
    }
}

Result<model::QuestOverrides> quest_fix_layer(const model::QuestOverrides& current, const quest::ConversionEntry& e, const QuestFix& fix,
                                              const QuestFixChoice& choice) {
    using R = model::QuestOverrides;
    if (fix.kind == PreflightFix::None) return refused<R>("QUEST.FIX.NONE", "This change has no one-click fix: " + quest_fix_hint(fix, e), e.rule);
    if (!quest_fix_edits_layer(fix.kind))
        return refused<R>("QUEST.FIX.NOT_LAYER", std::string(fix.label) + " opens a settings page; it changes nothing by itself. " + quest_fix_hint(fix, e), e.rule);
    model::QuestOverrides next = current;
    const ActorNameHash   actor{e.actor};
    switch (fix.kind) {
        case PreflightFix::QuestHide: {
            if (e.actor == 0) return refused<R>("QUEST.FIX.NO_SUBJECT", "This entry names no object to hide.", e.rule);
            const model::QuestActorOverride hide{actor, Kind::Hide, 0, 0};
            next = persist::with_actor_overrides(std::move(next), actor, {hide});
            break;
        }
        case PreflightFix::QuestReplaceModel: {
            if (e.actor == 0) return refused<R>("QUEST.FIX.NO_SUBJECT", "This entry names no object whose model could change.", e.rule);
            if (choice.asset == 0) return refused<R>("QUEST.FIX.CHOICE", "Pick the model the Quest level draws instead.", e.subject);
            std::vector<model::QuestActorOverride> wanted = overrides_of(current, actor);
            std::erase_if(wanted, [](const model::QuestActorOverride& o) { return o.kind == Kind::Hide || o.kind == Kind::ReplaceAsset; });
            wanted.push_back({actor, Kind::ReplaceAsset, choice.asset, 0});
            next = persist::with_actor_overrides(std::move(next), actor, std::move(wanted));
            break;
        }
        case PreflightFix::QuestKeepRaw: {
            const std::string texture = texture_of(e);
            if (texture.empty()) return refused<R>("QUEST.FIX.NO_SUBJECT", "This entry names no texture.", e.rule);
            next = with_texture_format(std::move(next), texture, "raw");
            break;
        }
        case PreflightFix::QuestTakeSuggestion: next.keep_full_size = false; break;
        case PreflightFix::QuestTextureCap:
            if (std::ranges::find(kQuestTextureCaps, choice.texture_cap) == std::end(kQuestTextureCaps))
                return refused<R>("QUEST.FIX.CHOICE", "Pick a Quest texture cap: 2048, 1024, 512 or 256 pixels.", e.subject);
            next.texture_max_dim = choice.texture_cap;
            break;
        case PreflightFix::QuestRemoveOverride: {
            Result<R> removed = remove_override(std::move(next), e);
            if (!removed.has_value()) return removed;
            next = std::move(removed.value());
            break;
        }
        default: break;
    }
    persist::normalize_quest_overrides(next);
    if (next == current)
        return refused<R>("QUEST.FIX.STALE", "Your Quest overrides already say this; export to Quest again to refresh the report.", e.subject);
    return next;
}

model::QuestOverrides with_keep_separate(model::QuestOverrides layer, std::span<const ActorNameHash> objects, bool separate) {
    std::vector<ActorNameHash> chosen(objects.begin(), objects.end());
    std::ranges::sort(chosen);
    std::erase_if(layer.actors, [&](const model::QuestActorOverride& o) { return o.kind == Kind::KeepSeparate && std::ranges::binary_search(chosen, o.actor); });
    if (separate)
        for (const ActorNameHash actor : chosen) layer.actors.push_back({actor, Kind::KeepSeparate, 0, 0});
    persist::normalize_quest_overrides(layer);
    return layer;
}

bool keeps_separate(const model::QuestOverrides& layer, ActorNameHash object) noexcept {
    return std::ranges::any_of(layer.actors, [&](const model::QuestActorOverride& o) { return o.actor == object && o.kind == Kind::KeepSeparate; });
}

Status keep_texture_full_size(EditorController& c, u64 texture) {
    // The finest compression the Quest textures use, set as the user's own choice: the export never reduces such a texture.
    model::QuestOverrides next = with_texture_format(c.document().quest_overrides, key_spelling(foundation::HexKey(texture, foundation::k0xHex16)), "4x4");
    persist::normalize_quest_overrides(next);
    if (next == c.document().quest_overrides) return {};
    const std::string label = "Keep texture full size on Quest";
    return c.submit_command(persist::author_set_quest_overrides(c.document(), std::move(next), label), label);
}

Status set_keep_separate(EditorController& c, std::span<const ActorNameHash> objects, bool separate) {
    model::QuestOverrides next = with_keep_separate(c.document().quest_overrides, objects, separate);
    if (next == c.document().quest_overrides) return {};
    const std::string label = separate ? "Keep separate on Quest" : "Combine on Quest";
    return c.submit_command(persist::author_set_quest_overrides(c.document(), std::move(next), label), label);
}

const char* why_no_quest_model(const model::Actor& actor) {
    return importers::static_model_of(actor)
               ? "An ordinary prop can't use another model on Quest. Choose a simpler Detail on Quest, or turn off Show on Quest."
               : nullptr;
}

Status apply_quest_fix(EditorController& c, const quest::ConversionEntry& e, const QuestFix& fix, const QuestFixChoice& choice) {
    const model::Actor* subject = fix.kind == PreflightFix::QuestReplaceModel ? model::find_actor_by_nodeid(c.document(), ActorNameHash{e.actor}) : nullptr;
    if (const char* why = subject != nullptr ? why_no_quest_model(*subject) : nullptr)
        return Status(std::vector<Diagnostic>{{Severity::Blocking, "QUEST.FIX.ORDINARY_PROP", why, e.subject, {}}});
    Result<model::QuestOverrides> next = quest_fix_layer(c.document().quest_overrides, e, fix, choice);
    if (!next.has_value()) return Status(std::vector<Diagnostic>(next.diagnostics().begin(), next.diagnostics().end()));
    const std::string label = journal_label(fix);
    if (detail::g_quest_fix_two_entries) {
        model::QuestOverrides halfway = next.value();
        halfway.keep_full_size = !halfway.keep_full_size;
        const Status first = c.submit_command(persist::author_set_quest_overrides(c.document(), std::move(halfway), label), label);
        if (!first.ok()) return first;
    }
    return c.submit_command(persist::author_set_quest_overrides(c.document(), std::move(next.value()), label), label);
}

std::vector<PreflightFinding> quest_report_findings(const quest::ConversionReport& report, const model::Document& doc) {
    std::vector<PreflightFinding> out;
    for (const Diagnostic& stop : report.hard_stops()) {
        PreflightFinding f;
        f.severity = Severity::Blocking;
        f.code = stop.code;
        f.message = stop.message;
        f.hint = "The Quest level was not written. Fix this, then export again; the PC level is not affected.";
        out.push_back(std::move(f));
    }
    for (const u32 i : quest_report_order(report)) {
        const quest::ConversionEntry& e = report.entries()[i];
        if (e.severity != Severity::Warning) continue;
        PreflightFinding f;
        f.severity = Severity::Warning;
        f.code = e.rule;
        f.message = quest::render_entry(e);
        f.go_to = e.go_to;
        if (e.actor != 0)
            if (const model::Actor* actor = model::find_actor_by_nodeid(doc, ActorNameHash{e.actor})) f.actors.push_back(actor->id);
        const std::span<const QuestFix> fixes = quest_fixes_for(e.rule);
        if (!fixes.empty()) f.hint = quest_fix_hint(fixes.front(), e);
        for (const QuestFix& fix : fixes) {
            if (fix.kind == PreflightFix::None) continue;
            if (f.fix == PreflightFix::None) {
                f.fix = fix.kind;
                f.fix_label = std::string(fix.label);
            } else if (f.alt_fix == PreflightFix::None) {
                f.alt_fix = fix.kind;
                f.alt_fix_label = std::string(fix.label);
            }
        }
        out.push_back(std::move(f));
    }
    return out;
}

const quest::ConversionEntry* quest_entry_of(const PreflightFinding& f) {
    if (!g_last.report) return nullptr;
    for (const quest::ConversionEntry& e : g_last.report->entries())
        if (e.rule == f.code && quest::render_entry(e) == f.message) return &e;
    return nullptr;
}

Status apply_quest_finding_fix(EditorController& c, const PreflightFinding& f) {
    const quest::ConversionEntry* e = quest_entry_of(f);
    if (e == nullptr)
        return Status(std::vector{refusal("QUEST.FIX.STALE", "The Quest report changed since this was listed; check again.", f.code)});
    const QuestFix* fix = nullptr;
    for (const QuestFix& row : quest_fixes_for(e->rule))
        if (row.kind == f.fix) fix = &row;
    if (fix == nullptr) return Status(std::vector{refusal("PRE.FIX.NONE", "This problem has no one-click fix.", f.code)});
    if (quest_fix_needs_choice(fix->kind) || !quest_fix_edits_layer(fix->kind)) {
        if (fix->kind == PreflightFix::QuestReplaceModel && !f.actors.empty()) c.select(std::span(&f.actors.front(), 1), SelectMode::Replace);
        request_quest_fix_choice({fix->kind, *e});
        return {};
    }
    return apply_quest_fix(c, *e, *fix);
}

void request_quest_fix_choice(QuestFixRequest request) { g_request = std::move(request); }

std::optional<QuestFixRequest> take_quest_fix_request() {
    std::optional<QuestFixRequest> out = std::move(g_request);
    g_request.reset();
    return out;
}

std::span<const model::QuestWorld> quest_world_choices() noexcept {
    static constexpr model::QuestWorld kShipped[] = {model::QuestWorld::Project};
    static constexpr model::QuestWorld kWithLowspec[] = {model::QuestWorld::Project, model::QuestWorld::Lowspec};
    if (detail::g_quest_world_lowspec_shown) return kWithLowspec;
    return kShipped;
}

}  // namespace echo::ui
