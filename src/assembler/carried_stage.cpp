#include <echo/assembler/carried_stage.hpp>

#include <echo/codecs/cosmetic_displays.hpp>
#include <echo/codecs/cr_ownership.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/reward_items.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <optional>
#include <unordered_map>
#include <vector>

namespace echo {

namespace {

// A carried component-record file keeps only the records whose owner the export ships: the engine
// refuses a level when any record names a missing actor (ccomponentresource.h:179). A duplicate gets a
// copy of each of its source's records, since the model authors only the types it decodes and the game
// fails a level whose canvas actor lacks, say, its CR15PointerMeshCR. nullopt when nothing changed or
// the file's shape is unknown (check_component_owners then reports it).
std::optional<codecs::PrunedCr> reshape_carried(const model::CarriedFile& file, std::span<const u8> bytes,
                                                const std::vector<u64>& shipped, std::span<const codecs::CarriedCopy> copies,
                                                AssembleCtx& ctx) {
    if (!file.type_name.ends_with("CRWin10")) return std::nullopt;
    const auto keep = [&](u64 owner) { return std::binary_search(shipped.begin(), shipped.end(), owner); };
    std::optional<codecs::PrunedCr> reshaped = codecs::reshape_carried_cr(file.type_name, bytes, keep, copies);
    if (!reshaped) {
        const std::optional<std::vector<u64>> owners = codecs::carried_cr_owners(file.type_name, bytes);
        const bool copied = owners && std::ranges::any_of(copies, [&](const codecs::CarriedCopy& c) { return std::ranges::find(*owners, c.source) != owners->end(); });
        if (copied)
            ctx.report({Severity::Warning, "ASM.CARRIED.COPY",
                        "a duplicated object's source has a row in this stock table that cannot be copied, so the duplicate "
                        "ships without it",
                        file.type_name, {}});
        std::optional<codecs::PrunedCr> pruned = codecs::prune_carried_cr(file.type_name, bytes, keep);
        if (!pruned || pruned->removed == 0) return std::nullopt;
        return pruned;
    }
    if (reshaped->removed == 0 && reshaped->copied == 0) return std::nullopt;
    return reshaped;
}

// Each copy of a level object, with the object its copy chain started from (the field the copy
// commands record, codecs::copied_from_field). A chain that leaves the level stops at the nodeid it
// last named: that object's stock rows are still in the carried files.
std::vector<codecs::CarriedCopy> carried_copies(const model::Document& doc) {
    std::unordered_map<u64, u64> copied_from;
    for (const model::Actor& actor : doc.actors)
        for (const model::ComponentInstance& comp : actor.components)
            for (const auto& [id, value] : comp.fields)
                if (const u64* source = id == codecs::copied_from_field() ? std::get_if<u64>(&value.v) : nullptr)
                    copied_from.try_emplace(static_cast<u64>(actor.nodeid), *source);
    std::vector<codecs::CarriedCopy> copies;
    for (const auto& [copy, first] : copied_from) {
        u64 root = first;
        for (std::size_t hops = 0; hops < copied_from.size(); ++hops) {
            const auto next = copied_from.find(root);
            if (next == copied_from.end() || next->second == copy) break;
            root = next->second;
        }
        if (root != copy) copies.push_back({root, copy});
    }
    std::ranges::sort(copies, {}, &codecs::CarriedCopy::copy);
    return copies;
}

// The slot defaults map authors picked for cosmetic displays, by owner (codecs::cosmetic_slots_field).
codecs::SlotDefaultEdits slot_default_edits(const model::Document& doc) {
    codecs::SlotDefaultEdits edits;
    for (const model::Actor& actor : doc.actors)
        for (const model::ComponentInstance& comp : actor.components)
            for (const auto& [id, value] : comp.fields) {
                const auto* bytes = id == codecs::cosmetic_slots_field() ? std::get_if<std::vector<u8>>(&value.v) : nullptr;
                if (!bytes) continue;
                std::optional<std::vector<codecs::SlotDefaultEdit>> decoded = codecs::decode_slot_default_edits(*bytes);
                if (decoded && !decoded->empty()) edits[static_cast<u64>(actor.nodeid)] = std::move(*decoded);
            }
    return edits;
}

// The customization fields map authors changed on cosmetic displays, by owner (codecs::customization_edits_field).
codecs::CustomizationEdits customization_edits(const model::Document& doc) {
    codecs::CustomizationEdits edits;
    for (const model::Actor& actor : doc.actors)
        for (const model::ComponentInstance& comp : actor.components)
            for (const auto& [id, value] : comp.fields) {
                const auto* bytes = id == codecs::customization_edits_field() ? std::get_if<std::vector<u8>>(&value.v) : nullptr;
                if (!bytes) continue;
                std::optional<std::vector<codecs::CustomizationEdit>> decoded = codecs::decode_customization_edits(*bytes);
                if (decoded && !decoded->empty()) edits[static_cast<u64>(actor.nodeid)] = std::move(*decoded);
            }
    return edits;
}

// The customization file with the picked defaults and changed fields written in. Only default items change, so every offset the
// identity writes use stays where it was. nullopt when no owner in the file has a pick.
std::optional<std::vector<u8>> with_slot_defaults(const model::CarriedFile& file, std::span<const u8> bytes,
                                                  const codecs::SlotDefaultEdits& edits, const codecs::CustomizationEdits& fields,
                                                  AssembleCtx& ctx) {
    if ((edits.empty() && fields.empty()) || file.type_name != "CR15NetCustomizationCRWin10") return std::nullopt;
    Result<codecs::CustomizationFile> decoded = codecs::decode_customization_cr(bytes);
    if (!decoded.has_value()) {
        ctx.report({Severity::Warning, "ASM.COSMETIC.UNAPPLIED",
                    "a display's picked slot defaults could not be written: its stock customization table did not decode",
                    file.type_name, {}});
        return std::nullopt;
    }
    std::size_t applied = 0;
    codecs::apply_slot_default_edits(decoded.value(), edits, &applied);
    std::size_t fields_applied = 0;
    codecs::apply_customization_edits(decoded.value(), fields, &fields_applied);
    applied += fields_applied;
    if (applied == 0) return std::nullopt;
    Result<std::vector<u8>> encoded = codecs::encode_customization_cr(decoded.value());
    if (!encoded.has_value() || encoded.value().size() != bytes.size()) {
        ctx.report({Severity::Warning, "ASM.COSMETIC.UNAPPLIED",
                    "a display's picked slot defaults could not be written: the table did not re-encode at its size",
                    file.type_name, {}});
        return std::nullopt;
    }
    return std::move(encoded.value());
}

// A map saved before these tables had a layout carries its level's rows as a file, and the model holds only the rows of
// screens added since. Both ship in one table.
constexpr std::string_view kJoinedTypes[] = {"CR15PointerInterfaceCRWin10", "CR15PointerMeshCRWin10"};

Result<std::vector<u8>> joined_rows(const codecs::CrEmitter& emitter, std::span<const u8> carried, std::span<const u8> modelled) {
    const auto refused = [](std::span<const Diagnostic> why) { return std::vector<Diagnostic>(why.begin(), why.end()); };
    Result<codecs::CrTable>       joined = codecs::decode_cr_table(emitter, modelled);
    const Result<codecs::CrTable> stock = codecs::decode_cr_table(emitter, carried);
    if (!joined.has_value()) return refused(joined.diagnostics());
    if (!stock.has_value()) return refused(stock.diagnostics());
    std::vector<codecs::ComponentRecord>& records = joined.value().records;
    for (codecs::ComponentRecord& record : records) record.slot += static_cast<u32>(stock.value().records.size());
    records.insert(records.begin(), stock.value().records.begin(), stock.value().records.end());
    codecs::grow_capacity_to_rows(emitter, joined.value());
    return codecs::author_cr_table(emitter, joined.value());
}

constexpr std::string_view kRewardItemType = "CR15NetRewardItemCRWin10";

// The map's copied cosmetic items (FW-COSMETICS 3.6): Opaque resources whose one field holds a single reward row
// whose id is the resource's name. Each is owned by `owner`, an actor the export ships, because the engine refuses a
// record naming an actor the level does not hold (ccomponentresource.h:179).
std::vector<codecs::RewardItem> reward_copies(const model::Document& doc, u64 owner, codecs::CrTableState& rows_table) {
    std::vector<codecs::RewardItem> copies;
    if (perf::mutant("cosmetics-copy-dropped")) return copies;
    for (const model::Resource& res : doc.resources) {
        if (res.kind != model::ResourceKind::Opaque) continue;
        const auto* body = std::get_if<model::OpaqueBody>(&res.body);
        if (body == nullptr || body->layout != codecs::kNoSpec || body->fields.size() != 1 || body->fields[0].id != FieldId{}) continue;
        Result<codecs::RewardItemFile> decoded = codecs::decode_reward_items(body->fields[0].bytes);
        if (!decoded.has_value() || decoded.value().items.size() != 1) continue;
        if (decoded.value().items[0].head.id != static_cast<u64>(res.name)) continue;
        rows_table = decoded.value().rows_table;
        codecs::RewardItem row = std::move(decoded.value().items[0]);
        row.head.row.actornodeid = owner;
        copies.push_back(std::move(row));
    }
    return copies;
}

std::optional<std::vector<u8>> with_reward_copies(codecs::RewardItemFile file, std::span<const codecs::RewardItem> copies, AssembleCtx& ctx) {
    file.items.insert(file.items.end(), copies.begin(), copies.end());
    file.rows_table.capacity = std::max<u64>(file.rows_table.capacity, file.items.size());
    Result<std::vector<u8>> encoded = codecs::encode_reward_items(file);
    if (!encoded.has_value()) {
        ctx.report({Severity::Blocking, "ASM.COSMETIC.COPY_UNWRITTEN",
                    "the map's copied cosmetic items could not be written into its reward item table", std::string(kRewardItemType), {}});
        return std::nullopt;
    }
    return std::move(encoded.value());
}

}  // namespace

bool ships_reward_copies(const model::Document& doc) {
    codecs::CrTableState rows_table;
    return !reward_copies(doc, 0, rows_table).empty();
}

void emit_carried(std::span<const model::CarriedBlob> carried, AssembleCtx& ctx, std::span<const ResourceTypeHash> replaced,
                  std::span<const std::pair<u64, u64>> dropped) {
    BuilderState& builder = static_cast<BuilderState&>(ctx.pkg());
    const model::LevelIdentity& identity = ctx.doc().identity;
    std::vector<u64> shipped;
    for (const model::Actor& actor : ctx.doc().actors) shipped.push_back(static_cast<u64>(actor.nodeid));
    std::sort(shipped.begin(), shipped.end());
    const std::vector<codecs::CarriedCopy> copies = carried_copies(ctx.doc());
    const codecs::SlotDefaultEdits         slot_edits = slot_default_edits(ctx.doc());
    const codecs::CustomizationEdits       field_edits = customization_edits(ctx.doc());
    codecs::CrTableState                   reward_rows_table;
    // `shipped` is the set the carried rows are pruned to, so the copies' owner is an object this export ships.
    const u64 owner = shipped.empty() || perf::mutant("cosmetics-owner-absent") ? 0 : shipped.front();
    const std::vector<codecs::RewardItem>  copied_items = reward_copies(ctx.doc(), owner, reward_rows_table);
    bool                                   copies_shipped = copied_items.empty();

    for (const model::CarriedBlob& blob : carried) {
        const model::CarriedFile& file = *blob.file;
        if (file.name == 0 && std::find(replaced.begin(), replaced.end(), file.type) != replaced.end()) continue;
        if (blob.bytes.size() != file.size) {
            ctx.report({Severity::Blocking, "ASM.CARRIED.SIZE",
                        "a carried file's bytes are not the size recorded at import; resolve it "
                        "through persist::resolve_carried, which checks size and sha256",
                        file.type_name, {}});
            continue;
        }
        if (file.name != 0) {
            if (std::binary_search(dropped.begin(), dropped.end(), std::pair<u64, u64>{static_cast<u64>(file.type), file.name})) continue;
            // A custom map's own file keeps its name. A stage that wrote the same key (a bake minting
            // the level's volume textures again) replaces it.
            const auto name = static_cast<ResourceNameHash>(file.name);
            if (builder.find(file.type, name) != nullptr) continue;
            ctx.pkg().add(file.type, name, codecs::kNoSpec, blob.bytes);
            for (u32 offset : file.identity_offsets) ctx.pkg().write_identity(file.type, name, offset, identity.self);
            for (u32 offset : file.parent_offsets) ctx.pkg().write_identity(file.type, name, offset, identity.parent);
            for (const model::LevelLink& link : blob.links) ctx.pkg().write_identity(file.type, name, link.offset, link.target);
            continue;
        }
        // write_identity finds its artifact by (type, name) while the name is still the placeholder, so a
        // second unnamed artifact of this type would take the other's writes. The stage's file is built from
        // the map, which is newer than the stock copy carried at import, so it wins, as `replaced` makes the
        // model's own files win.
        if (BuilderState::Artifact* modelled = builder.find(file.type, kSelfNamed); modelled != nullptr) {
            if (std::ranges::find(kJoinedTypes, file.type_name) != std::end(kJoinedTypes)) {
                const std::optional<codecs::PrunedCr> kept = reshape_carried(file, blob.bytes, shipped, copies, ctx);
                Result<std::vector<u8>> joined =
                    joined_rows(*codecs::cr_emitter_for_type(file.type), kept ? std::span<const u8>(kept->bytes) : std::span<const u8>(blob.bytes), modelled->bytes);
                for (Diagnostic d : joined.diagnostics()) {
                    d.severity = Severity::Blocking;
                    ctx.report(std::move(d));
                }
                if (joined.has_value()) modelled->bytes = std::move(joined.value());
                continue;
            }
            if (perf::mutant("twin-refuse")) {
                ctx.report({Severity::Blocking, "ASM.CARRIED.UNNAMED_TWIN", "another stage left an unnamed artifact of this carried type",
                            file.type_name, {}});
                continue;
            }
            ctx.report({Severity::Info, "ASM.CARRIED.UNNAMED_TWIN",
                        "The export builds its own " + file.type_name + " from the map, so the stock copy carried at import "
                            "was left out. Nothing to do.",
                        file.type_name, {}});
            continue;
        }

        const std::optional<codecs::PrunedCr> pruned = reshape_carried(file, blob.bytes, shipped, copies, ctx);
        // A table whose records all left still ships, with a count of 0: the component space and the
        // load list keep naming it, and the engine's component-resource load skips an empty table.
        const auto at = [&](u32 offset) -> std::vector<u32> {
            return pruned ? codecs::moved_offsets(pruned->moved, offset) : std::vector<u32>{offset};
        };

        const std::span<const u8>            shipped_bytes = pruned ? std::span<const u8>(pruned->bytes) : std::span<const u8>(blob.bytes);
        std::optional<std::vector<u8>> dressed = with_slot_defaults(file, shipped_bytes, slot_edits, field_edits, ctx);
        if (!copies_shipped && file.type_name == kRewardItemType) {
            Result<codecs::RewardItemFile> stock = codecs::decode_reward_items(dressed ? std::span<const u8>(*dressed) : shipped_bytes);
            if (stock.has_value()) dressed = with_reward_copies(std::move(stock.value()), copied_items, ctx);
            else
                ctx.report({Severity::Blocking, "ASM.COSMETIC.TABLE_UNREAD",
                            "the level's reward item table did not read, so the map's copied cosmetic items cannot be added to it",
                            std::string(kRewardItemType), {}});
            copies_shipped = true;   // never a second table beside the carried one
        }

        const std::size_t index = builder.artifacts.size();
        ctx.pkg().add(file.type, kSelfNamed, codecs::kNoSpec, dressed ? std::span<const u8>(*dressed) : shipped_bytes);
        for (u32 offset : file.identity_offsets) {
            for (u32 to : at(offset)) ctx.pkg().write_identity(file.type, kSelfNamed, to, identity.self);
        }
        for (u32 offset : file.parent_offsets) {
            for (u32 to : at(offset)) ctx.pkg().write_identity(file.type, kSelfNamed, to, identity.parent);
        }
        for (const model::LevelLink& link : blob.links) {
            for (u32 to : at(link.offset)) ctx.pkg().write_identity(file.type, kSelfNamed, to, link.target);
        }
        ctx.pkg().write_identity(file.type, kSelfNamed, kIdentityNameSlot, identity.self);

        const BuilderState::Artifact& added = builder.artifacts[index];
        for (std::size_t i = 0; i < index; ++i) {
            const BuilderState::Artifact& other = builder.artifacts[i];
            if (other.type != added.type || other.name != added.name) continue;
            ctx.report({Severity::Blocking, "ASM.CARRIED.DUPLICATE",
                        "the model already emits this level file, so the carried stock copy would "
                        "be a second file under one key; the import that carried it predates the "
                        "decoder. Re-import the level",
                        file.type_name, {}});
            break;
        }
    }
    if (copies_shipped) return;
    if (owner == 0) {
        ctx.report({Severity::Blocking, "ASM.COSMETIC.NO_OWNER",
                    "the map's copied cosmetic items need an object to belong to, and the map has none", std::string(kRewardItemType), {}});
        return;
    }
    codecs::RewardItemFile fresh;
    fresh.rows_table = reward_rows_table;
    if (const std::optional<std::vector<u8>> bytes = with_reward_copies(std::move(fresh), copied_items, ctx)) {
        const auto type = static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kRewardItemType)));
        ctx.pkg().add(type, kSelfNamed, codecs::kNoSpec, *bytes);
        ctx.pkg().write_identity(type, kSelfNamed, kIdentityNameSlot, identity.self);
    }
}

}  // namespace echo
