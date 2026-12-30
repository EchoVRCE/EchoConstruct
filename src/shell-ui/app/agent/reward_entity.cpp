// The `reward_item` entity (FW-COSMETICS 3.6): the game's cosmetics catalog and the map's own copies, by real name
// (ids reward:<item name>). Only a copy's display name takes edits; the game's rows are read only. create's
// `reward_copy` source is the Cosmetics panel's "Make a copy".
#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <ui/controller.hpp>
#include <ui/cosmetic_display.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/session.hpp>

#include "agent/entity_registry.hpp"
#include "agent/json_util.hpp"
#include "agent/op_registry.hpp"

namespace echo::agent {
namespace {

constexpr std::string_view kPrefix = "reward:";
constexpr std::string_view kStockReadonly =
    "E_FIELD_READONLY: the game's own items are read only; make a copy with create {from:{reward_copy:{item}}} and edit the copy";

struct Item {
    u64         key{};
    std::string name, family, display;
    bool        copy{};
};

std::optional<Item> item_where(const ui::EditorController& c, auto&& matches) {
    const ui::CosmeticCatalog& catalog = ui::cosmetic_catalog(c.session().corpus());
    for (const ui::RewardCopy& copy : ui::reward_copies(c.document()))
        if (matches(copy.key, copy.name)) return Item{copy.key, copy.name, ui::family_of_type(catalog, copy.row.head.type), copy.display, true};
    for (const ui::CatalogItem& i : catalog.items)
        if (matches(i.id, i.name)) return Item{i.id, i.name, i.family, i.display, false};
    return std::nullopt;
}

std::optional<Item> item_named(const ui::EditorController& c, std::string_view name) {
    if (name.starts_with(kPrefix)) name.remove_prefix(kPrefix.size());
    return item_where(c, [&](u64, const std::string& n) { return n == name; });
}

std::optional<Item> item_keyed(const ui::EditorController& c, u64 key) {
    if (const ui::CatalogItem* i = ui::cosmetic_catalog(c.session().corpus()).item(key)) return Item{i->id, i->name, i->family, i->display, false};
    return item_where(c, [&](u64 k, const std::string&) { return k == key; });
}

Entity entity_of(const Item& item) {
    Entity e;
    e.id = std::string(kPrefix) + item.name;
    e.key[0] = item.key;
    return e;
}

FieldDescriptor field(std::string label, FieldType type, bool editable, std::string why_readonly = {}) {
    FieldDescriptor d;
    d.label = std::move(label);
    d.type = type;
    d.editable = editable;
    d.why_readonly = std::move(why_readonly);
    return d;
}

class RewardItemAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "reward_item"; }
    std::string_view summary() const override {
        return "The game's cosmetics (ids reward:<item name>, Map settings > Players' list) and this map's own copies of them. "
               "The game's items are read only. Make a copy with create {from:{reward_copy:{item:\"<item name>\"}}}; rename a "
               "copy with set_fields {id, kind:\"reward_item\", fields:{display_name}}; remove one with cosmetics.remove_copy; "
               "show one on a display with display.set_slot.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        FieldDescriptor display = field("display_name", FieldType::Text, true);
        display.aliases = {"display name"};
        return {field("name", FieldType::Text, false, "E_FIELD_READONLY: an item's name is its id in the game's table"),
                std::move(display),
                field("family", FieldType::Text, false, "E_FIELD_READONLY: the family follows from the item's type"),
                field("copy", FieldType::Bool, false, "E_FIELD_READONLY: create {from:{reward_copy}} and cosmetics.remove_copy change it")};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr || !scope.unscoped) return;   // items have no place in the level
        for (const ui::RewardCopy& copy : ui::reward_copies(scope.shell->document()))
            if (!emit(entity_of(Item{copy.key, copy.name, {}, copy.display, true}))) return;
        for (const ui::CatalogItem& i : ui::cosmetic_catalog(scope.shell->session().corpus()).items)
            if (!emit(entity_of(Item{i.id, i.name, i.family, i.display, false}))) return;
    }
    std::optional<Entity> resolve(const EntityScope& scope, std::string_view id, std::string_view sub) const override {
        if (scope.shell == nullptr || !sub.empty() || !id.starts_with(kPrefix)) return std::nullopt;
        const std::optional<Item> item = item_named(*scope.shell, id);
        return item ? std::optional<Entity>(entity_of(*item)) : std::nullopt;
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        FieldRead out;
        const std::optional<Item> item = scope.shell == nullptr ? std::nullopt : item_keyed(*scope.shell, e.key[0]);
        if (!item) return out;
        if (d.label == "name") out.value = Json(item->name);
        else if (d.label == "display_name") out.value = Json(item->display);
        else if (d.label == "family") out.value = Json(item->family);
        else if (d.label == "copy") out.value = Json(item->copy);
        return out;
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        Status      status;
        std::string display;
        const auto  bad = [&](std::string code, std::string message) { status.add(agent_error(std::move(code), std::move(message), {})); };
        for (std::size_t i = 0; fields.is_object() && i < fields.keys().size(); ++i) {
            const std::string& label = fields.keys()[i];
            const Json&        value = fields.items()[i];
            if (label == "display_name" || label == "display name") {
                if (value.is_string() && !value.as_string().empty()) display = value.as_string();
                else bad("E_FIELD_TYPE", "reward_item: display_name is the copy's name as players see it, not empty text");
            } else if (label == "name" || label == "family" || label == "copy") {
                bad("E_FIELD_READONLY", "reward_item: " + label + " is read only");
            } else {
                bad("E_FIELD_UNKNOWN", "reward_item: no field " + label + "; the field you can set is display_name");
            }
        }
        if (!ui::reward_item_writable(ctx.shell.document(), e.key[0])) bad("E_FIELD_READONLY", std::string(kStockReadonly));
        if (!status.ok() || ctx.dry_run || display.empty()) return status;
        for (const Diagnostic& d : ui::set_reward_copy_display(ctx.shell, e.key[0], display).diagnostics()) status.add(d);
        return status;
    }
    std::vector<std::string_view> written_labels() const override { return {"display_name"}; }
};

// The stock item `from` names, or the refusal.
Result<u64> stock_item_of(const OpContext& ctx, const Json& from) {
    const auto refused = [](std::string code, std::string message) {
        return Result<u64>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message), {})});
    };
    if (!from.is_object() || !from["item"].is_string()) return refused("E_ARGS", R"(create: a copy is {"reward_copy":{"item":"<item name>","name":"<display name>"}})");
    if (from.find("name") && !from["name"].is_string()) return refused("E_ARGS", "create: a copy's name is text");
    if (!ui::evidence::feature_offered(ui::feature_keys::kCosmeticsCopy))
        return refused("E_NOT_OFFERED", "create: Make a copy is off: " + ui::evidence::not_offered_why(ui::feature_keys::kCosmeticsCopy));
    const std::optional<Item> item = item_named(ctx.shell, from["item"].as_string());
    if (!item) return refused("E_TARGET_UNKNOWN", "create: \"" + from["item"].as_string() + "\" is none of the game's cosmetics; find {kinds:[\"reward_item\"]} lists them");
    if (item->copy) return refused("E_ARGS", "create: " + item->name + " is already this map's copy; copy one of the game's items");
    return Result<u64>(item->key);
}

Status check_reward_copy(const OpContext& ctx, const Json& from) {
    const Result<u64> stock = stock_item_of(ctx, from);
    return stock.ok() ? Status{} : Status(std::vector<Diagnostic>(stock.diagnostics().begin(), stock.diagnostics().end()));
}

Result<OpResult> run_reward_copy(OpContext& ctx, const Json& from, const Trs&) {
    const Result<u64> stock = stock_item_of(ctx, from);
    if (!stock.ok()) return failed_from(stock);
    if (ctx.dry_run) return OpResult{};
    const Result<u64> made = ui::make_reward_copy(ctx.shell, stock.value(), from["name"].is_string() ? from["name"].as_string() : std::string());
    if (!made.ok()) return failed_from(made);
    OpResult result;
    if (const std::optional<Item> copy = item_keyed(ctx.shell, made.value())) result.added = {entity_of(*copy).id};
    return result;
}

const bool registered = [] {
    register_entity_adapter(std::make_unique<RewardItemAdapter>());
    CreateSource copy;
    copy.key       = "reward_copy";
    copy.signature = R"(create {from:{reward_copy:{item:"<item name>", name?}}})";
    copy.summary   = "Map settings > Players, Make a copy (gated cosmetics.copy): this map's own copy of one of the game's cosmetics, "
                     "with your display name (default \"<display name> (copy)\"). It ships in the map's reward item table and "
                     "holds no game text. The game keeps every cosmetic in its shared data and none in a level, so it may ignore the "
                     "copy; not tested in game yet. Returns its id (reward:<copy name>).";
    copy.examples  = {R"({"op":"create","from":{"reward_copy":{"item":"rwd_decal_default","name":"Team crest"}}})"};
    copy.check     = check_reward_copy;
    copy.run       = run_reward_copy;
    register_create_source(std::move(copy));
    return true;
}();

}  // namespace
}  // namespace echo::agent
