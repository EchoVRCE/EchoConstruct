#include <ui/cosmetic_display.hpp>
#include <ui/controller.hpp>
#include <ui/names.hpp>
#include <ui/session.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/spec-registry/registry.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/planted_text.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/persistence/project.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/finding_producers.hpp>
#include <ui/object_needs.hpp>

#include <cctype>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <charconv>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <span>

namespace echo::ui {
namespace {

constexpr std::string_view kCustomizationType = "CR15NetCustomizationCRWin10";
constexpr std::string_view kHeraldryType = "CR15HeraldryCRWin10";
constexpr std::string_view kDisplaySection = "Cosmetic display";
constexpr std::string_view kHeraldrySection = "Heraldry";

bool g_drop_slots = false;

std::string why_of(std::span<const Diagnostic> diags) {
    return diags.empty() ? std::string("did not decode") : diags.front().code + " " + diags.front().message;
}

std::string symbol_text(u64 v, const SymbolNamer& name_of) {
    if (v == codecs::kNoSymbol) return "none";
    static const NameTable no_names;
    return name_of ? name_of(v) : display_symbol(no_names, v);
}

std::string number(u64 v) { return std::to_string(v); }

std::vector<Diagnostic> refusal(std::string code, std::string message) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}};
}

std::string pool_text(u16 numpooled) { return numpooled == 0xFFFF ? std::string("not pooled") : number(numpooled); }

}  // namespace

namespace detail {
bool g_cos_mutant_refuse_unchanged = false;   // must-fail (--mattex6-mutant cos-unchanged): picking the value already there is refused
}

namespace {

// The author functions make no command for a value that is already there; to the user that pick is simply done.
bool changes_nothing(const Result<persist::AuthoredCommand>& command, std::string_view unchanged_code) {
    const std::span<const Diagnostic> why = command.diagnostics();
    return !detail::g_cos_mutant_refuse_unchanged && !command.has_value() && why.size() == 1 && why.front().code == unchanged_code;
}

}  // namespace

CosmeticDisplays read_cosmetic_displays(const model::CarriedSet& carried, const std::filesystem::path& corpus) {
    CosmeticDisplays out;
    for (const model::CarriedFile& file : carried.files) {
        const bool customization = file.type_name == kCustomizationType;
        if (!customization && file.type_name != kHeraldryType) continue;
        std::ifstream         in(corpus / file.locator, std::ios::binary);
        const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (!in.good() && !in.eof()) {
            out.unread.push_back(file.locator + ": the file could not be read");
            continue;
        }
        if (customization) {
            Result<codecs::CustomizationFile> decoded = codecs::decode_customization_cr(bytes);
            if (!decoded.has_value()) {
                out.unread.push_back(file.locator + ": " + why_of(decoded.diagnostics()));
                continue;
            }
            for (codecs::CustomizationRow& row : decoded.value().rows) out.customization.push_back(std::move(row));
        } else {
            Result<codecs::HeraldryFile> decoded = codecs::decode_heraldry_cr(bytes);
            if (!decoded.has_value()) {
                out.unread.push_back(file.locator + ": " + why_of(decoded.diagnostics()));
                continue;
            }
            out.heraldry.insert(out.heraldry.end(), decoded.value().rows.begin(), decoded.value().rows.end());
        }
    }
    return out;
}

std::vector<CosmeticDisplayLine> cosmetic_display_lines(const CosmeticDisplays& displays, u64 nodeid, const SymbolNamer& name_of) {
    std::vector<CosmeticDisplayLine> lines;
    auto add = [&lines](std::string_view section, std::string label, std::string value) {
        lines.push_back({std::string(section), std::move(label), std::move(value)});
    };
    for (const codecs::CustomizationRow& row : displays.customization) {
        if (row.head.actornodeid != nodeid) continue;
        add(kDisplaySection, "Component flags", number(row.head.component_flags));
        add(kDisplaySection, "Pool size", pool_text(row.head.numpooled));
        add(kDisplaySection, "Body model", symbol_text(row.body_model, name_of));
        add(kDisplaySection, "Left bracer model", symbol_text(row.left_bracer_model, name_of));
        add(kDisplaySection, "Right bracer model", symbol_text(row.right_bracer_model, name_of));
        add(kDisplaySection, "Backpack model", symbol_text(row.backpack_model, name_of));
        add(kDisplaySection, "Priority", std::to_string(row.priority));
        char value[32];
        std::snprintf(value, sizeof value, "%g", row.model_load_time);
        add(kDisplaySection, "Model load time (s)", value);
        if (g_drop_slots) continue;
        for (const codecs::CosmeticSlot& slot : row.slots) {
            add(kDisplaySection, "Slot " + symbol_text(slot.slot, name_of), "default " + symbol_text(slot.default_item, name_of));
        }
    }
    for (const codecs::HeraldryRow& row : displays.heraldry) {
        if (row.head.actornodeid != nodeid) continue;
        add(kHeraldrySection, "Component flags", number(row.head.component_flags));
        add(kHeraldrySection, "Pool size", pool_text(row.head.numpooled));
        add(kHeraldrySection, "Value at +32 (role open)", symbol_text(row.value_20, name_of));
        add(kHeraldrySection, "Value at +40 (role open)", std::to_string(row.value_28));
        for (std::size_t p = 0; p < codecs::kHeraldryParts; ++p) {
            add(kHeraldrySection, std::string(codecs::heraldry_part_label(p)), symbol_text(row.parts[p], name_of));
        }
    }
    return lines;
}

std::string slot_item_prefix(std::string_view slot_kind_name) {
    const std::string_view word = slot_kind_name.substr(0, slot_kind_name.find('_'));
    return word.empty() ? std::string() : "rwd_" + std::string(word) + "_";
}

// The stock displays ship the game's plain defaults (pattern_default, decal_default, tint_blue_a_default...),
// which are not reward items: they head the list so a pick can go back to them.
std::vector<u64> slot_item_choices(const NameTable& names, u64 slot_kind) {
    const std::string prefix = slot_item_prefix(names.lookup(slot_kind));
    if (prefix.empty()) return {};
    const std::vector<u64> rewards = names.with_prefix(prefix);
    if (rewards.empty()) return {};
    std::vector<u64> choices;
    for (u64 id : names.with_prefix(std::string_view(prefix).substr(std::string_view("rwd_").size())))
        if (names.lookup(id).ends_with("_default")) choices.push_back(id);
    choices.insert(choices.end(), rewards.begin(), rewards.end());
    if (perf::mutant("cosmetics-wrong-family"))
        for (u64 id : names.with_prefix("rwd_"))
            if (!names.lookup(id).starts_with(prefix)) {
                choices.push_back(id);
                break;
            }
    return choices;
}

std::vector<codecs::SlotDefaultEdit> slot_edits_of(const model::Actor& actor) {
    for (const model::ComponentInstance& comp : actor.components)
        for (const auto& [id, value] : comp.fields) {
            if (id != codecs::cosmetic_slots_field()) continue;
            const auto* bytes = std::get_if<std::vector<u8>>(&value.v);
            if (!bytes) return {};
            return codecs::decode_slot_default_edits(*bytes).value_or(std::vector<codecs::SlotDefaultEdit>{});
        }
    return {};
}

std::vector<codecs::SlotDefaultEdit> with_slot_pick(std::vector<codecs::SlotDefaultEdit> edits, u64 slot, u64 item,
                                                    u64 stock_default) {
    std::erase_if(edits, [slot](const codecs::SlotDefaultEdit& e) { return e.slot == slot; });
    if (item != stock_default) edits.push_back({slot, item});
    return edits;
}

CosmeticDisplays displays_with_picks(const CosmeticDisplays& displays, u64 nodeid, std::span<const codecs::SlotDefaultEdit> picks,
                                     std::span<const codecs::CustomizationEdit> fields) {
    CosmeticDisplays out;
    for (const codecs::CustomizationRow& row : displays.customization)
        if (row.head.actornodeid == nodeid) out.customization.push_back(row);
    for (const codecs::HeraldryRow& row : displays.heraldry)
        if (row.head.actornodeid == nodeid) out.heraldry.push_back(row);
    if (!picks.empty()) {
        codecs::CustomizationFile file;
        file.rows = std::move(out.customization);
        codecs::apply_slot_default_edits(file, {{nodeid, std::vector<codecs::SlotDefaultEdit>(picks.begin(), picks.end())}});
        out.customization = std::move(file.rows);
    }
    if (!fields.empty()) {
        codecs::CustomizationFile file;
        file.rows = std::move(out.customization);
        codecs::apply_customization_edits(file, {{nodeid, std::vector<codecs::CustomizationEdit>(fields.begin(), fields.end())}});
        out.customization = std::move(file.rows);
    }
    return out;
}

std::string item_label(const NameTable&, const model::Document*, u64 item);

Result<persist::AuthoredCommand> author_display_slot(const model::Actor& actor, const CosmeticDisplays& displays,
                                                     const NameTable& names, u64 slot, u64 item, const model::Document* doc,
                                                     const CosmeticCatalog* catalog) {
    const auto refuse = [](std::string code, std::string message) { return Result<persist::AuthoredCommand>(refusal(std::move(code), std::move(message))); };
    const codecs::CosmeticSlot* stock = nullptr;
    for (const codecs::CustomizationRow& row : displays.customization) {
        if (row.head.actornodeid != static_cast<u64>(actor.nodeid)) continue;
        for (const codecs::CosmeticSlot& s : row.slots)
            if (s.slot == slot) stock = &s;
    }
    if (stock == nullptr) return refuse("COS.SLOT.NONE", "this object is not a cosmetic display with a " + display_symbol(names, slot) + " slot");
    const std::vector<u64> choices = doc != nullptr && catalog != nullptr ? slot_item_choices(names, slot, *doc, *catalog)
                                                                          : slot_item_choices(names, slot);
    if (std::ranges::find(choices, item) == choices.end())
        return refuse("COS.ITEM.NOT_OFFERED", item_label(names, doc, item) + " is not one of the game's items for a " + display_symbol(names, slot) + " slot");
    const model::ComponentInstance* extras = nullptr;
    for (const model::ComponentInstance& comp : actor.components)
        if (comp.system == codecs::actor_extras_system() && comp.instance_name == codecs::actor_extras_instance_name()) extras = &comp;
    if (extras == nullptr) return refuse("COS.SLOT.NO_ROW", "this object has no actor-table row to keep the pick on");

    model::FieldValue previous;
    previous.kind = registry::ValueKind::Bytes;
    previous.v = std::vector<u8>{};
    for (const auto& [id, value] : extras->fields)
        if (id == codecs::cosmetic_slots_field()) previous = value;
    model::FieldValue next;
    next.kind = registry::ValueKind::Bytes;
    next.v = codecs::encode_slot_default_edits(with_slot_pick(slot_edits_of(actor), slot, item, stock->default_item));
    if (std::get_if<std::vector<u8>>(&previous.v) != nullptr && *std::get_if<std::vector<u8>>(&previous.v) == std::get<std::vector<u8>>(next.v))
        return refuse("COS.SLOT.UNCHANGED", "the display already shows " + item_label(names, doc, item));
    return persist::author_set_field(actor.id, actor.nodeid, extras->system, extras->instance_name, codecs::cosmetic_slots_field(),
                                     std::move(next), std::move(previous), "Display " + display_symbol(names, slot));
}

Status set_display_slot(EditorController& controller, ActorId id, u64 slot, u64 item) {
    const EditorSession& session = controller.session();
    const model::Actor*  actor = model::find_actor(controller.document(), id);
    if (actor == nullptr) return Status(refusal("COS.SLOT.NONE", "the object is gone"));
    Result<persist::AuthoredCommand> command =
        author_display_slot(*actor, read_cosmetic_displays(session.carried(), session.corpus()), session.names(), slot, item,
                            &controller.document(), &cosmetic_catalog(session.corpus()));
    if (changes_nothing(command, "COS.SLOT.UNCHANGED")) return {};
    if (!command.ok()) return Status(std::vector<Diagnostic>(command.diagnostics().begin(), command.diagnostics().end()));
    const std::string label = "Display " + display_symbol(session.names(), slot);
    Status status = controller.submit_command(std::move(command.value()), label);
    // Every slot shares one editor-only field, so without a seal a pick in another slot would join this undo step.
    controller.session().seal_history();
    return status;
}

std::vector<codecs::CustomizationEdit> customization_edits_of(const model::Actor& actor) {
    for (const model::ComponentInstance& comp : actor.components)
        for (const auto& [id, value] : comp.fields) {
            if (id != codecs::customization_edits_field()) continue;
            const auto* bytes = std::get_if<std::vector<u8>>(&value.v);
            if (!bytes) return {};
            return codecs::decode_customization_edits(*bytes).value_or(std::vector<codecs::CustomizationEdit>{});
        }
    return {};
}

std::vector<u64> customization_model_choices(const model::Actor& owner, u64 stock) {
    static const CsNameHash model_system = [] {
        const auto layout = std::ranges::find(registry::cr_layouts(), "CModelCRWin10", &registry::CrLayout::type_name);
        return layout == registry::cr_layouts().end() ? CsNameHash{} : registry::system_key_of(*layout);
    }();
    std::vector<u64> choices{codecs::kNoSymbol};
    for (const model::ComponentInstance& comp : owner.components) {
        const u64 name = static_cast<u64>(comp.instance_name);
        if (comp.system == model_system && std::ranges::find(choices, name) == choices.end()) choices.push_back(name);
    }
    if (std::ranges::find(choices, stock) == choices.end()) choices.push_back(stock);
    return choices;
}

std::optional<codecs::CustomizationField> customization_field_named(std::string_view name) noexcept {
    for (u32 f = 0; f < codecs::kCustomizationFieldCount; ++f) {
        const auto field = static_cast<codecs::CustomizationField>(f);
        if (codecs::customization_field_name(field) == name) return field;
    }
    return std::nullopt;
}

Result<persist::AuthoredCommand> author_customization_field(const model::Actor& actor, const CosmeticDisplays& stock,
                                                            codecs::CustomizationField field, u64 bits) {
    const auto refuse = [](std::string code, std::string message) { return Result<persist::AuthoredCommand>(refusal(std::move(code), std::move(message))); };
    const std::string name(codecs::customization_field_name(field));
    const codecs::CustomizationRow* row = nullptr;
    for (const codecs::CustomizationRow& r : stock.customization)
        if (row == nullptr && r.head.actornodeid == static_cast<u64>(actor.nodeid)) row = &r;
    if (row == nullptr) return refuse("COS.CUST.NONE", "this object owns no customization row");
    if (codecs::customization_field_is_model(field)) {
        const std::vector<u64> choices = customization_model_choices(actor, codecs::customization_field_bits(*row, field));
        if (std::ranges::find(choices, bits) == choices.end())
            return refuse("COS.CUST.NOT_OFFERED", name + " names none, one of this object's model components or its stock model");
    } else if (field == codecs::CustomizationField::Priority) {
        const i32 priority = static_cast<i32>(static_cast<u32>(bits));
        if (bits > 0xFFFFFFFFull || priority < codecs::kCustomizationPriorityMin || priority > codecs::kCustomizationPriorityMax)
            return refuse("COS.CUST.RANGE", "priority takes a whole number from " + std::to_string(codecs::kCustomizationPriorityMin) + " to " +
                                                std::to_string(codecs::kCustomizationPriorityMax));
    } else {
        const f32 seconds = std::bit_cast<f32>(static_cast<u32>(bits));
        if (bits > 0xFFFFFFFFull || !(seconds >= 0.0f && seconds <= codecs::kCustomizationLoadTimeMax))
            return refuse("COS.CUST.RANGE", "modelloadtime takes seconds from 0 to 60");
    }
    const model::ComponentInstance* extras = nullptr;
    for (const model::ComponentInstance& comp : actor.components)
        if (comp.system == codecs::actor_extras_system() && comp.instance_name == codecs::actor_extras_instance_name()) extras = &comp;
    if (extras == nullptr) return refuse("COS.CUST.NO_ROW", "this object has no actor-table row to keep the change on");
    model::FieldValue previous;
    previous.kind = registry::ValueKind::Bytes;
    previous.v = std::vector<u8>{};
    for (const auto& [id, value] : extras->fields)
        if (id == codecs::customization_edits_field()) previous = value;
    std::vector<codecs::CustomizationEdit> edits = customization_edits_of(actor);
    std::erase_if(edits, [field](const codecs::CustomizationEdit& e) { return e.field == field; });
    if (bits != codecs::customization_field_bits(*row, field)) edits.push_back({field, bits});
    std::ranges::sort(edits, {}, &codecs::CustomizationEdit::field);
    model::FieldValue next;
    next.kind = registry::ValueKind::Bytes;
    next.v = codecs::encode_customization_edits(edits);
    const auto* before = std::get_if<std::vector<u8>>(&previous.v);
    const bool  same = before != nullptr && (*before == std::get<std::vector<u8>>(next.v) || (before->empty() && edits.empty()));
    if (same) return refuse("COS.CUST.UNCHANGED", name + " already has that value");
    return persist::author_set_field(actor.id, actor.nodeid, extras->system, extras->instance_name, codecs::customization_edits_field(),
                                     std::move(next), std::move(previous), "Customization " + name);
}

Status set_customization_field(EditorController& controller, ActorId id, codecs::CustomizationField field, u64 bits) {
    const EditorSession& session = controller.session();
    const model::Actor*  actor = model::find_actor(controller.document(), id);
    if (actor == nullptr) return Status(refusal("COS.CUST.NONE", "the object is gone"));
    Result<persist::AuthoredCommand> command =
        author_customization_field(*actor, read_cosmetic_displays(session.carried(), session.corpus()), field, bits);
    if (changes_nothing(command, "COS.CUST.UNCHANGED")) return {};
    if (!command.ok()) return Status(std::vector<Diagnostic>(command.diagnostics().begin(), command.diagnostics().end()));
    Status status = controller.submit_command(std::move(command.value()), "Customization " + std::string(codecs::customization_field_name(field)));
    // All six fields share one editor-only field, so without a seal the next field's edit would join this undo step.
    controller.session().seal_history();
    return status;
}

void set_cosmetic_lines_drop_slots_for_test(bool on) noexcept { g_drop_slots = on; }

}  // namespace echo::ui

namespace echo::ui {
namespace {

constexpr std::string_view kCopyGate = feature_keys::kCosmeticsCopy;
constexpr std::string_view kCopyCategory = "fw_cosmetics/";
constexpr std::string_view kRootLevel = "r14_glb_global_root";
constexpr FieldId          kCopyRowField{};   // a copy's one field: its reward row, as the game's table encodes it

std::string lowered(std::string_view s) {
    std::string out(s);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool holds_any_case(std::string_view text, std::string_view lowered_needle) {
    if (lowered_needle.empty()) return true;
    const auto lower = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
    return !std::ranges::search(text, lowered_needle, {}, lower).empty();
}

std::string family_of_name(std::string_view id_text) {
    if (!id_text.starts_with("rwd_")) return {};
    id_text.remove_prefix(4);
    return std::string(id_text.substr(0, id_text.find('_')));
}

std::vector<Diagnostic> display_too_long() {
    return refusal("COS.COPY.DISPLAY_LONG", "A copy's display name holds at most " + std::to_string(codecs::kRewardTextLength - 1)
                                               + " letters, as the game's list does. Give it a shorter one.");
}

// Callers refuse a text that does not fit (COS.COPY.NAME_LONG, COS.COPY.DISPLAY_LONG), so nothing is cut here.
void set_text(std::array<char, codecs::kRewardTextLength>& field, std::string_view text) {
    field.fill('\0');
    std::ranges::copy(text.substr(0, field.size() - 1), field.begin());
}

std::optional<std::vector<u8>> copy_body_bytes(codecs::CrTableState rows_table, const codecs::RewardItem& row) {
    codecs::RewardItemFile file;
    rows_table.capacity = 1;
    file.rows_table = rows_table;
    file.items.push_back(row);
    Result<std::vector<u8>> encoded = codecs::encode_reward_items(file);
    if (!encoded.has_value()) return std::nullopt;
    return std::move(encoded.value());
}

model::OpaqueBody copy_body(std::vector<u8> bytes) {
    model::OpaqueBody body;
    body.layout = codecs::kNoSpec;
    body.fields.push_back({kCopyRowField, registry::ValueKind::Bytes, std::move(bytes)});
    return body;
}

u64 next_copy_number(const model::Document& doc) {
    u64 last = 0;
    for (const RewardCopy& c : reward_copies(doc)) {
        const std::size_t at = c.name.rfind(kCopyCategory);
        if (at == std::string::npos) continue;
        const std::string_view digits = std::string_view(c.name).substr(at + kCopyCategory.size());
        u64 n = 0;
        std::from_chars(digits.data(), digits.data() + digits.size(), n);
        last = std::max(last, n);
    }
    return last + 1;
}

// The next copy key no display still picks: a pick left by a copy removed outside "Remove copy" never starts naming
// a different item.
Result<keys::MapScopedKey> fresh_copy_key(const model::Document& doc, std::string_view map_name) {
    std::unordered_set<u64> picked;
    for (const model::Actor& actor : doc.actors)
        for (const codecs::SlotDefaultEdit& e : slot_edits_of(actor)) picked.insert(e.item);
    for (u64 n = next_copy_number(doc);; ++n) {
        Result<keys::MapScopedKey> key = keys::map_scoped(map_name, std::string(kCopyCategory) + std::to_string(n));
        if (!key.has_value() || !picked.contains(static_cast<u64>(key.value().hash))) return key;
    }
}

const model::Resource* copy_resource(const model::Document& doc, u64 key) {
    const auto at = std::ranges::find_if(doc.resources, [&](const model::Resource& r) {
        return static_cast<u64>(r.name) == key && reward_copy_of(r).has_value();
    });
    return at != doc.resources.end() ? &*at : nullptr;
}

const model::FeatureOrigin* copy_record(const model::Document& doc, u64 key) {
    const auto at = std::ranges::find_if(doc.feature_origins, [&](const model::FeatureOrigin& r) {
        return r.subject == model::FeatureOrigin::Subject::Resource && r.key == key && r.gate == kCopyGate;
    });
    return at != doc.feature_origins.end() ? &*at : nullptr;
}

const model::ComponentInstance* extras_of(const model::Actor& actor) {
    for (const model::ComponentInstance& comp : actor.components)
        if (comp.system == codecs::actor_extras_system() && comp.instance_name == codecs::actor_extras_instance_name()) return &comp;
    return nullptr;
}

Status submitted(EditorController& controller, Result<persist::AuthoredCommand> command, const std::string& label) {
    if (!command.ok()) return Status(std::vector<Diagnostic>(command.diagnostics().begin(), command.diagnostics().end()));
    Status status = controller.submit_command(std::move(command.value()), label);
    controller.session().seal_history();
    return status;
}

std::string copy_key_name(const model::Document& doc, u64 key) {
    if (perf::mutant("cosmetics-copy-unnamed")) return {};
    if (const model::Resource* res = copy_resource(doc, key))
        if (const std::optional<RewardCopy> copy = reward_copy_of(*res)) return copy->display + " (" + copy->name + ")";
    return {};
}
const MapKeyNamerRegistration kCopyKeyNames{copy_key_name};

// FWR-67 (audit M4): a display pick resolves when the slot's picker offers it as the game's (a cosmetics-list item
// or a game name the slot lists, such as a stock _default) or it names one of this map's copies.
needs::HeldKeys slot_pick_keys(const needs::NeedContext& ctx, const model::Actor& actor) {
    needs::HeldKeys held;
    const std::vector<codecs::SlotDefaultEdit> picks = slot_edits_of(actor);
    if (picks.empty()) return held;
    if (ctx.names == nullptr) {
        held.unknown = "the game's names did not load, so its display picks cannot be checked";
        return held;
    }
    const CosmeticCatalog& catalog = cosmetic_catalog(ctx.session.corpus);
    if (!catalog.unread.empty()) {
        held.unknown = "the game's cosmetics list did not load (" + catalog.unread + "), so its display picks cannot be checked";
        return held;
    }
    const bool unchecked    = perf::mutant("cosmetics-pick-unchecked");
    const bool catalog_only = perf::mutant("cosmetics-pick-catalog-only");
    for (const codecs::SlotDefaultEdit& pick : picks) {
        bool game = unchecked || catalog.item(pick.item) != nullptr;
        if (!game && !catalog_only) {
            const std::vector<u64> offered = slot_item_choices(*ctx.names, pick.slot);
            game = std::ranges::find(offered, pick.item) != offered.end();
        }
        held.keys.push_back({pick.item, game ? needs::KeyOwner::Game : needs::KeyOwner::Map});
    }
    return held;
}
const needs::ResourceKeyFieldRegistration kSlotPickKeys{"cosmetic-slot-picks", "display slot picks", slot_pick_keys};

void produce_cosmetic_findings(const ProducerInput& in, std::vector<PreflightFinding>& add) {
    if (std::optional<PreflightFinding> f = cosmetics_no_owner_finding(in.doc)) add.push_back(std::move(*f));
}
const FindingProducerRegistration kCosmeticFindings{"cosmetics", produce_cosmetic_findings};

}  // namespace

std::string item_label(const NameTable& names, const model::Document* doc, u64 item) { return display_symbol(names, doc, item); }

SlotListing slot_listing(const NameTable& names, const model::Document& doc, const CosmeticCatalog& catalog, const codecs::CosmeticSlot& slot) {
    SlotListing listing;
    listing.shows   = perf::mutant("cosmetics-listing-hex") ? foundation::planted_text("cosmetics-listing-hex", {.value = slot.default_item})
                                                            : item_label(names, &doc, slot.default_item);
    listing.choices = slot_item_choices(names, slot.slot, doc, catalog);
    listing.labels.reserve(listing.choices.size());
    for (u64 choice : listing.choices) listing.labels.push_back(item_label(names, &doc, choice));
    return listing;
}

std::optional<PreflightFinding> cosmetics_no_owner_finding(const model::Document& doc) {
    if (!doc.actors.empty() || perf::mutant("cosmetics-no-owner-silent")) return std::nullopt;
    const std::vector<RewardCopy> copies = reward_copies(doc);
    if (copies.empty()) return std::nullopt;
    PreflightFinding f;
    f.severity = Severity::Blocking;
    f.code     = "ASM.COSMETIC.NO_OWNER";
    f.message  = copies.size() == 1 ? std::string("This map's copied cosmetic item needs an object to belong to, and the map has none")
                                    : "This map's " + std::to_string(copies.size()) + " copied cosmetic items need an object to belong to, and the map has none";
    f.hint     = "Place any object in the map, or remove the copies in Map settings > Players.";
    f.go_to    = "Content";
    for (const RewardCopy& c : copies) f.details.push_back(c.display + " (" + c.name + ")");
    return f;
}

const codecs::RewardItem* CosmeticCatalog::row(u64 id) const noexcept {
    const auto at = index.find(id);
    return at != index.end() ? &file.items[at->second] : nullptr;
}

const CatalogItem* CosmeticCatalog::item(u64 id) const noexcept {
    const auto at = index.find(id);
    return at != index.end() ? &items[at->second] : nullptr;
}

CosmeticCatalog read_cosmetic_catalog(const std::filesystem::path& corpus) {
    CosmeticCatalog out;
    out.corpus = corpus;
    const std::filesystem::path path = corpus / kRewardItemType / (std::string(kRootLevel) + ".bin");
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        out.unread = "The game's cosmetics list was not found in the game files the editor reads (" + echo::path_utf8(path) + ").";
        return out;
    }
    const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Result<codecs::RewardItemFile> decoded = codecs::decode_reward_items(bytes);
    if (!decoded.has_value()) {
        out.unread = "The game's cosmetics list did not read: " + why_of(decoded.diagnostics());
        return out;
    }
    out.file = std::move(decoded.value());
    out.items.reserve(out.file.items.size());
    for (const codecs::RewardItem& item : out.file.items) {
        CatalogItem c;
        c.id = item.head.id;
        c.name = std::string(codecs::reward_text(item.head.id_text));
        c.family = family_of_name(c.name);
        if (c.family.empty()) c.family = "other";
        c.display = std::string(codecs::reward_text(item.head.displayname));
        out.families.push_back(c.family);
        out.index.emplace(c.id, out.items.size());
        out.items.push_back(std::move(c));
    }
    std::ranges::sort(out.families);
    out.families.erase(std::unique(out.families.begin(), out.families.end()), out.families.end());
    return out;
}

// The needs check reads it from the Problems producer as well as the panels. An entry is never replaced, so a returned
// reference stays valid while another corpus loads.
const CosmeticCatalog& cosmetic_catalog(const std::filesystem::path& corpus) {
    static std::mutex                                                        guard;
    static std::map<std::filesystem::path, std::unique_ptr<CosmeticCatalog>> by_corpus;
    const std::lock_guard lock(guard);
    std::unique_ptr<CosmeticCatalog>& cached = by_corpus[corpus];
    if (!cached) cached = std::make_unique<CosmeticCatalog>(read_cosmetic_catalog(corpus));
    return *cached;
}

std::vector<std::size_t> filter_catalog(const CosmeticCatalog& catalog, std::string_view family, std::string_view search) {
    const std::string        needle = lowered(search);
    std::vector<std::size_t> out;
    for (std::size_t i = 0; i < catalog.items.size(); ++i) {
        const CatalogItem& c = catalog.items[i];
        if (!family.empty() && c.family != family) continue;
        if (holds_any_case(c.name, needle) || holds_any_case(c.display, needle)) out.push_back(i);
    }
    return out;
}

std::string family_of_type(const CosmeticCatalog& catalog, u64 type) {
    for (std::size_t i = 0; i < catalog.file.items.size(); ++i)
        if (catalog.file.items[i].head.type == type) return catalog.items[i].family;
    return {};
}

std::string default_copy_display(const CatalogItem& item) {
    std::string name = (item.display.empty() ? item.name : item.display) + " (copy)";
    if (name.size() >= codecs::kRewardTextLength) name.resize(codecs::kRewardTextLength - 1);
    return name;
}

std::vector<u64> slot_item_choices(const NameTable& names, u64 slot_kind, const model::Document& doc, const CosmeticCatalog& catalog) {
    std::vector<u64>  choices = slot_item_choices(names, slot_kind);
    const std::string family = family_of_name(slot_item_prefix(names.lookup(slot_kind)));
    if (family.empty() || choices.empty()) return choices;
    for (const RewardCopy& copy : reward_copies(doc))
        if (family_of_type(catalog, copy.row.head.type) == family) choices.push_back(copy.key);
    return choices;
}

std::optional<RewardCopy> reward_copy_of(const model::Resource& res) {
    if (res.kind != model::ResourceKind::Opaque) return std::nullopt;
    const auto* body = std::get_if<model::OpaqueBody>(&res.body);
    if (body == nullptr || body->layout != codecs::kNoSpec || body->fields.size() != 1 || body->fields[0].id != kCopyRowField)
        return std::nullopt;
    Result<codecs::RewardItemFile> decoded = codecs::decode_reward_items(body->fields[0].bytes);
    if (!decoded.has_value() || decoded.value().items.size() != 1) return std::nullopt;
    if (decoded.value().items[0].head.id != static_cast<u64>(res.name)) return std::nullopt;
    RewardCopy copy;
    copy.id = res.id;
    copy.key = static_cast<u64>(res.name);
    copy.rows_table = decoded.value().rows_table;
    copy.row = std::move(decoded.value().items[0]);
    copy.name = std::string(codecs::reward_text(copy.row.head.id_text));
    copy.display = std::string(codecs::reward_text(copy.row.head.displayname));
    return copy;
}

std::vector<RewardCopy> reward_copies(const model::Document& doc) {
    std::vector<RewardCopy> out;
    for (const model::Resource& res : doc.resources)
        if (std::optional<RewardCopy> copy = reward_copy_of(res)) out.push_back(std::move(*copy));
    return out;
}

bool reward_item_writable(const model::Document& doc, u64 item) {
    if (perf::mutant("cosmetics-stock-writable")) return true;
    return copy_resource(doc, item) != nullptr;
}

Result<persist::AuthoredCommand> author_reward_copy(const model::Document& doc, std::string_view map_name, const CosmeticCatalog& catalog,
                                                    u64 stock_item, std::string_view display_name) {
    using Authored = Result<persist::AuthoredCommand>;
    if (!evidence::feature_offered(kCopyGate))
        return Authored(refusal("COS.COPY.NOT_OFFERED", "Make a copy is off: " + evidence::not_offered_why(kCopyGate)));
    const codecs::RewardItem* stock = catalog.row(stock_item);
    if (stock == nullptr)
        return Authored(refusal("COS.COPY.UNKNOWN", catalog.unread.empty() ? "That item is not one of the game's cosmetics." : catalog.unread));
    if (display_name.empty()) return Authored(refusal("COS.COPY.NAME_EMPTY", "Give the copy a display name."));
    if (display_name.size() >= codecs::kRewardTextLength) return Authored(display_too_long());
    Result<keys::MapScopedKey> key = fresh_copy_key(doc, map_name);
    if (!key.has_value()) return Authored(std::vector<Diagnostic>(key.diagnostics().begin(), key.diagnostics().end()));
    if (key.value().name.size() >= codecs::kRewardTextLength)
        return Authored(refusal("COS.COPY.NAME_LONG", "The copy's item name '" + key.value().name + "' is longer than the game's "
                                                          + std::to_string(codecs::kRewardTextLength - 1)
                                                          + " letters. Give the map a shorter name, then make the copy."));
    const u64          id = static_cast<u64>(key.value().hash);
    codecs::RewardItem row = *stock;
    row.head.row.name = id;
    row.head.id = id;
    set_text(row.head.id_text, key.value().name);
    set_text(row.head.displayname, display_name);
    set_text(row.head.description, {});
    row.head.title = {};
    for (codecs::RewardList& list : row.lists) list.fill(codecs::kNoSymbol);   // the lists name the game's rewards
    std::optional<std::vector<u8>> bytes = copy_body_bytes(catalog.file.rows_table, row);
    if (!bytes)
        return Authored(refusal("COS.COPY.UNWRITTEN", "The copy could not be written: the game's cosmetics table did not encode it. "
                                                       "Your map is unchanged; copy details and report it."));
    const std::string label = "Make a copy of " + std::string(codecs::reward_text(stock->head.id_text));
    std::vector<persist::AuthoredCommand> steps;
    Authored added = persist::author_resource_add(doc, model::ResourceKind::Opaque, static_cast<ResourceNameHash>(id),
                                                  model::ModelFragment(copy_body(std::move(*bytes))), label);
    if (!added.ok()) return added;
    steps.push_back(std::move(added.value()));
    model::FeatureOrigin record;
    record.subject = model::FeatureOrigin::Subject::Resource;
    record.key = id;
    record.gate = std::string(kCopyGate);
    record.carry = evidence::carries(record.gate);
    if (std::optional<persist::AuthoredCommand> recorded = persist::author_set_feature_origins(doc, std::span(&record, 1), {}, label))
        steps.push_back(std::move(*recorded));
    return persist::author_compound(std::move(steps), label);
}

Result<persist::AuthoredCommand> author_remove_reward_copy(const model::Document& doc, u64 key) {
    using Authored = Result<persist::AuthoredCommand>;
    const model::Resource* res = copy_resource(doc, key);
    if (res == nullptr) return Authored(refusal("COS.COPY.NONE", "That is not one of this map's copied items."));
    const std::string label = "Remove copy " + reward_copy_of(*res)->display;
    std::vector<persist::AuthoredCommand> steps;
    for (const model::Actor& actor : doc.actors) {
        if (perf::mutant("cosmetics-remover-keeps-pick")) break;
        std::vector<codecs::SlotDefaultEdit> edits = slot_edits_of(actor);
        if (std::erase_if(edits, [&](const codecs::SlotDefaultEdit& e) { return e.item == key; }) == 0) continue;
        const model::ComponentInstance* extras = extras_of(actor);
        if (extras == nullptr) continue;
        model::FieldValue previous;
        previous.kind = registry::ValueKind::Bytes;
        previous.v = std::vector<u8>{};
        for (const auto& [id, value] : extras->fields)
            if (id == codecs::cosmetic_slots_field()) previous = value;
        model::FieldValue next;
        next.kind = registry::ValueKind::Bytes;
        next.v = codecs::encode_slot_default_edits(edits);
        Authored unpicked = persist::author_set_field(actor.id, actor.nodeid, extras->system, extras->instance_name,
                                                      codecs::cosmetic_slots_field(), std::move(next), std::move(previous), label);
        if (!unpicked.ok()) return unpicked;
        steps.push_back(std::move(unpicked.value()));
    }
    const persist::ResourceChange removal{res->id, std::nullopt};
    Authored removed = persist::author_resource_set(doc, std::span(&removal, 1), label);
    if (!removed.ok()) return removed;
    steps.push_back(std::move(removed.value()));
    if (const model::FeatureOrigin* record = copy_record(doc, key))
        if (std::optional<persist::AuthoredCommand> pruned = persist::author_set_feature_origins(doc, {}, std::span(record, 1), label))
            steps.push_back(std::move(*pruned));
    return persist::author_compound(std::move(steps), label);
}

Result<persist::AuthoredCommand> author_reward_copy_display(const model::Document& doc, u64 key, std::string_view display_name) {
    using Authored = Result<persist::AuthoredCommand>;
    const model::Resource* res = reward_item_writable(doc, key) ? copy_resource(doc, key) : nullptr;
    if (res == nullptr) return Authored(refusal("COS.COPY.STOCK", "The game's own items are read only. Make a copy, then edit the copy."));
    if (display_name.empty()) return Authored(refusal("COS.COPY.NAME_EMPTY", "Give the copy a display name."));
    if (display_name.size() >= codecs::kRewardTextLength) return Authored(display_too_long());
    RewardCopy copy = *reward_copy_of(*res);
    set_text(copy.row.head.displayname, display_name);
    std::optional<std::vector<u8>> bytes = copy_body_bytes(copy.rows_table, copy.row);
    if (!bytes) return Authored(refusal("COS.COPY.UNWRITTEN", "The copy could not be written. Your map is unchanged; copy details and report it."));
    const persist::ResourceChange change{res->id, model::ModelFragment(copy_body(std::move(*bytes)))};
    return persist::author_resource_set(doc, std::span(&change, 1), "Rename copy " + copy.display);
}

Result<u64> make_reward_copy(EditorController& controller, u64 stock_item, std::string display_name) {
    const CosmeticCatalog& catalog = cosmetic_catalog(controller.session().corpus());
    if (display_name.empty())
        if (const CatalogItem* item = catalog.item(stock_item)) display_name = default_copy_display(*item);
    std::unordered_set<u64> before;
    for (const RewardCopy& copy : reward_copies(controller.document())) before.insert(copy.key);
    Result<persist::AuthoredCommand> command =
        author_reward_copy(controller.document(), controller.session().export_map_name(), catalog, stock_item, display_name);
    const std::string label = "Make a copy";
    const Status status = submitted(controller, std::move(command), label);
    if (!status.ok()) return Result<u64>(std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end()));
    for (const RewardCopy& copy : reward_copies(controller.document()))
        if (!before.contains(copy.key)) return Result<u64>(copy.key);
    return Result<u64>(refusal("COS.COPY.UNWRITTEN", "The copy was not added. Your map is unchanged; copy details and report it."));
}

Status remove_reward_copy(EditorController& controller, u64 key) {
    return submitted(controller, author_remove_reward_copy(controller.document(), key), "Remove copy");
}

Status set_reward_copy_display(EditorController& controller, u64 key, std::string_view display_name) {
    return submitted(controller, author_reward_copy_display(controller.document(), key, display_name), "Rename copy");
}

}  // namespace echo::ui
