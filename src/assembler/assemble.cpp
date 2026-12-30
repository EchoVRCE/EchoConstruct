#include <echo/assembler/stages.hpp>

#include <echo/codecs/scene_graph.hpp>
#include <echo/codecs/cr_ownership.hpp>

#include <echo/assembler/bake_stage.hpp>
#include <echo/assembler/carried_stage.hpp>

#include <echo/assembler/mesh_stage.hpp>
#include <echo/assembler/collision_stage.hpp>
#include <echo/assembler/material_stage.hpp>
#include <echo/assembler/particle_edit_stage.hpp>
#include <echo/assembler/texture_stage.hpp>

#include "game_level_stage.hpp"
#include "package_image.hpp"
#include "placement_stage.hpp"
#include "visibility_stage.hpp"

#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace echo {
namespace {

using codecs::ActorAlias;
using codecs::ActorRow;
using codecs::ActorTable;
using codecs::ComponentRecord;
using codecs::ComponentSpace;
using codecs::CrTable;
using codecs::TableSlotMeta;

// ── Reading the Document's modelled table state ─────────────────────────────────────────────────
// A CR table's descriptor state (LAW D1's `capacity`, the grow chunk, the alignment request) lives
// in an Opaque resource named after the type. It is model state because recomputing it changes the
// emitted `size` field and corrupts the file.
const model::OpaqueBody* table_state(const model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) {
            return std::get_if<model::OpaqueBody>(&res.body);
        }
    }
    return nullptr;
}

// A level with no static object ships no CStaticInstanceModelCR table and does not declare its system,
// as stock fission, the tutorial and the menus do. An empty table crashes the game (MOVABLE1: the
// system's init returns early on 0 rows and Render reads what it never stored); an absent one loads.
// Other empty tables stay: the templates' empty ResourceLoader table must still be declared.
// ECHO_BAKE_MUTANT=empty-table restores the empty table and its declaration for the must-fail.
CsNameHash static_instance_system() {
    static const CsNameHash system = codecs::system_of_type("CStaticInstanceModelCRWin10");
    return system;
}

bool empty_table_mutant() {
    static const bool planted = [] {
        char* value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_BAKE_MUTANT") != 0 || !value) return false;
        const bool named = std::string_view(value) == "empty-table";
        std::free(value);
        return named;
    }();
    return planted;
}

// ECHO_BAKE_MUTANT=unpaired-records: the export skips the record pairing check (movable_import_tests' must-fail).
bool unpaired_records_mutant() {
    static const bool planted = [] {
        char* value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_BAKE_MUTANT") != 0 || !value) return false;
        const bool named = std::string_view(value) == "unpaired-records";
        std::free(value);
        return named;
    }();
    return planted;
}

Diagnostic missing(std::string_view type_name, std::string reason) {
    return {Severity::Blocking, "ASM.STATE.MISSING", std::move(reason), std::string(type_name), {}};
}

// The name behind an artifact's type hash, for a diagnostic's subject. Every artifact the stages
// emit comes from one of these emitters; a hash matching none of them is reported as the hash
// rather than guessed at, because a diagnostic that names the wrong type is worse than a bare hash.
std::string artifact_type_name(ResourceTypeHash type) {
    if (const codecs::CrEmitter* emitter = codecs::cr_emitter_for_type(type)) {
        return std::string(emitter->type_name);
    }
    for (const codecs::ResourceEmitter* emitter :
         {&codecs::actor_table_emitter(), &codecs::component_space_emitter(),
          &codecs::level_info_emitter()}) {
        if (emitter->type == type) return std::string(emitter->type_name);
    }
    if (type == codecs::post_process_emitter().type) {
        return std::string(codecs::post_process_emitter().type_name);
    }
    std::string hex = "0x";
    for (int shift = 60; shift >= 0; shift -= 4) {
        hex += "0123456789ABCDEF"[(static_cast<u64>(type) >> shift) & 0xFull];
    }
    return hex;
}

// ── The per-actor columns of CActorDataResource ─────────────────────────────────────────────────
// model::Actor is frozen with name/nodeid/parent/transform/visible and nothing else, so the stock
// actor table's remaining columns need a seat. They ride on a synthetic component instance whose
// ids and name are declared ONCE, in codecs (design defect D-17, WAVE1_REPORT.md §Defects).
const model::ComponentInstance* actor_extras(const model::Actor& actor) {
    return model::find_component(actor, codecs::actor_extras_system(),
                                 codecs::actor_extras_instance_name());
}

std::optional<model::FieldValue> field_of(const model::ComponentInstance& comp, FieldId id) {
    for (const auto& entry : comp.fields) {
        if (entry.first == id) return entry.second;
    }
    return std::nullopt;
}

u32 field_u32_or(const model::ComponentInstance& comp, FieldId id, u32 fallback) {
    const auto value = field_of(comp, id);
    if (!value) return fallback;
    const auto* p = std::get_if<u32>(&value->v);
    return p != nullptr ? *p : fallback;
}

Symbol64 field_sym_or(const model::ComponentInstance& comp, FieldId id, Symbol64 fallback) {
    const auto value = field_of(comp, id);
    if (!value) return fallback;
    const auto* p = std::get_if<Symbol64>(&value->v);
    return p != nullptr ? *p : fallback;
}

// ── Stage 1: the level shell ────────────────────────────────────────────────────────────────────
class EmitLevelShell final : public AssemblerStage {
public:
    std::string_view name() const override { return "EmitLevelShell"; }
    std::span<const ResourceTypeHash> emits() const override { return {&emits_, 1}; }
    bool writes_identity() const override { return true; }

    void emit(AssembleCtx& ctx) const override {
        const codecs::ResourceEmitter& emitter = codecs::level_info_emitter();
        const std::vector<u8> bytes = codecs::author_level_info();
        ctx.pkg().add(emitter.type, kSelfNamed, emitter.layout, bytes);
        ctx.pkg().write_identity(emitter.type, kSelfNamed, codecs::kLevelInfoParentOffset,
                                 ctx.doc().identity.parent);
        ctx.pkg().write_identity(emitter.type, kSelfNamed, kIdentityNameSlot, ctx.doc().identity.self);
    }

private:
    ResourceTypeHash emits_{codecs::level_info_emitter().type};
};

// ── Stage 2: the component-space declaration ────────────────────────────────────────────────────
class DeriveComponentSpace final : public AssemblerStage {
public:
    std::string_view name() const override { return "DeriveComponentSpace"; }
    std::span<const ResourceTypeHash> emits() const override { return {&emits_, 1}; }
    bool writes_identity() const override { return true; }

    void emit(AssembleCtx& ctx) const override {
        const model::Document& doc = ctx.doc();
        const codecs::ResourceEmitter& emitter = codecs::component_space_emitter();
        const model::OpaqueBody* body = table_state(doc, emitter.type_name);
        if (body == nullptr) {
            ctx.report(missing(emitter.type_name,
                               "the document declares no component space, and the derivation cannot "
                               "supply one until SPIKE-G3 resolves the CS name table"));
            return;
        }
        Result<ComponentSpace> loaded = codecs::exported_component_space(doc);
        for (const Diagnostic& d : loaded.diagnostics()) ctx.report(d);
        if (!loaded.has_value()) return;
        ComponentSpace space = loaded.value();

        // The closure check (07 §2.2): every CR system the actors use must be declared under its
        // component-space key, or the engine never creates the system and the table is dead weight.
        std::vector<std::string> undeclared;
        std::vector<std::string> unkeyed;
        std::vector<u64>         checked;
        for (const model::Actor& actor : doc.actors) {
            for (const model::ComponentInstance& comp : actor.components) {
                const codecs::CrEmitter* cr = codecs::cr_emitter_for_system(comp.system);
                const u64 system = static_cast<u64>(comp.system);
                if (cr == nullptr || std::find(checked.begin(), checked.end(), system) != checked.end()) continue;
                checked.push_back(system);
                const codecs::ComponentSpaceKey* key = codecs::component_space_key(comp.system);
                if (key == nullptr) {
                    unkeyed.emplace_back(cr->type_name);
                } else if (std::find(space.systems.begin(), space.systems.end(), static_cast<Symbol64>(key->key))
                           == space.systems.end()) {
                    undeclared.emplace_back(cr->type_name);
                }
            }
        }
        // EmitComponentCRs leaves out an empty static-instance table; its declaration goes with it.
        const CsNameHash static_instance = static_instance_system();
        const codecs::ComponentSpaceKey* static_key = codecs::component_space_key(static_instance);
        if (static_key != nullptr && !empty_table_mutant()
            && std::find(checked.begin(), checked.end(), static_cast<u64>(static_instance)) == checked.end()) {
            std::erase(space.systems, static_cast<Symbol64>(static_key->key));
        }
        // A level with no reward item table of its own gets a fresh one for the map's copies (emit_carried).
        const codecs::ComponentSpaceKey* reward_key =
            codecs::component_space_key(static_cast<CsNameHash>(static_cast<u64>(rad_hash("CR15NetRewardItemCRWin10"))));
        if (reward_key != nullptr && ships_reward_copies(doc)
            && std::find(space.systems.begin(), space.systems.end(), static_cast<Symbol64>(reward_key->key)) == space.systems.end()) {
            space.systems.push_back(static_cast<Symbol64>(reward_key->key));
            space.meta.capacity = std::max<u64>(space.meta.capacity, space.systems.size());
        }
        const auto joined = [](const std::vector<std::string>& names) {
            std::string out;
            for (const std::string& n : names) out += (out.empty() ? "" : ", ") + n;
            return out;
        };
        if (!undeclared.empty()) {
            ctx.report({Severity::Blocking, "ASM.CLOSURE.UNDECLARED",
                        "The level's component space does not declare " + joined(undeclared)
                            + ", so the engine would never create that system for the actors that use it.",
                        std::string(emitter.type_name), std::string("SR-G2-CSKEY")});
        }
        if (!unkeyed.empty()) {
            ctx.report({Severity::Blocking, "ASM.CLOSURE.UNKEYED",
                        "No component-space key is known for " + joined(unkeyed)
                            + "; no stock level ships that table, so its declaration cannot be derived.",
                        std::string(emitter.type_name), std::string("SR-G2-CSKEY")});
        }

        std::vector<u32> identity_slots;
        Result<std::vector<u8>> bytes = codecs::author_component_space(space, identity_slots);
        for (const Diagnostic& d : bytes.diagnostics()) ctx.report(d);
        if (!bytes.has_value()) return;

        ctx.pkg().add(emitter.type, kSelfNamed, emitter.layout, bytes.value());
        for (u32 offset : identity_slots) {
            ctx.pkg().write_identity(emitter.type, kSelfNamed, offset, ctx.doc().identity.self);
        }
        ctx.pkg().write_identity(emitter.type, kSelfNamed, kIdentityNameSlot, ctx.doc().identity.self);
    }

private:
    ResourceTypeHash emits_{codecs::component_space_emitter().type};
};

// ── Stage 3: the actor table ────────────────────────────────────────────────────────────────────
class EmitActorTable final : public AssemblerStage {
public:
    std::string_view name() const override { return "EmitActorTable"; }
    std::span<const ResourceTypeHash> emits() const override { return {&emits_, 1}; }
    bool writes_identity() const override { return true; }

    void emit(AssembleCtx& ctx) const override {
        const model::Document& doc = ctx.doc();
        const codecs::ResourceEmitter& emitter = codecs::actor_table_emitter();
        const model::OpaqueBody* body = table_state(doc, emitter.type_name);
        if (body == nullptr) {
            ctx.report(missing(emitter.type_name, "the document declares no actor table"));
            return;
        }
        Result<ActorTable> loaded = codecs::actor_table_state_from_body(*body);
        for (const Diagnostic& d : loaded.diagnostics()) ctx.report(d);
        if (!loaded.has_value()) return;
        ActorTable table = std::move(loaded.value());

        // Actors are emitted in the order their slot field states, which is CONTENT: every u16
        // reference in the file — a parent link, a prefab group's index list — points at it.
        Result<std::vector<const model::Actor*>> table_order = codecs::actor_table_order(doc);
        for (const Diagnostic& d : table_order.diagnostics()) ctx.report(d);
        if (!table_order.has_value()) return;
        const std::vector<const model::Actor*>& ordered = table_order.value();

        std::unordered_map<u32, u32> row_of;   // ActorId -> emitted row
        row_of.reserve(ordered.size());
        for (u32 i = 0; i < ordered.size(); ++i) row_of.emplace(static_cast<u32>(ordered[i]->id), i);

        for (const model::Actor* actor : ordered) {
            ActorRow row;
            row.nodeid = static_cast<Symbol64>(static_cast<u64>(actor->nodeid));
            row.rot = actor->transform.rot;
            row.pos = actor->transform.pos;
            row.scale = actor->transform.scale;
            row.parent = 0xFFFFu;
            row.name = static_cast<Symbol64>(codecs::kUnsetSymbol);
            row.prefabid = static_cast<Symbol64>(codecs::kUnsetSymbol);
            row.numpooled = 0xFFFFu;
            if (actor->parent.has_value()) {
                const auto it = row_of.find(static_cast<u32>(*actor->parent));
                if (it == row_of.end()) {
                    ctx.report({Severity::Blocking, "ASM.ACTOR.PARENT",
                                "an actor's parent is not in the emitted actor set", actor->name, {}});
                    return;
                }
                row.parent = it->second;
            }
            if (const model::ComponentInstance* extras = actor_extras(*actor)) {
                using codecs::ActorExtra;
                const auto id = [](ActorExtra which) { return codecs::actor_extra_field(which); };
                row.name = field_sym_or(*extras, id(ActorExtra::NameSymbol), row.name);
                row.prefabid = field_sym_or(*extras, id(ActorExtra::PrefabId), row.prefabid);
                row.numpooled = field_u32_or(*extras, id(ActorExtra::NumPooled), row.numpooled);
                row.xf_pad0 = field_u32_or(*extras, id(ActorExtra::XfPad0), 0);
                row.xf_pad1 = field_u32_or(*extras, id(ActorExtra::XfPad1), 0);
                for (u32 b = 0; b < 5; ++b) {
                    const auto bit = static_cast<ActorExtra>(static_cast<u32>(ActorExtra::Bit0) + b);
                    row.bits[b] = field_u32_or(*extras, id(bit), 0) != 0;
                }
            }
            table.rows.push_back(row);
        }

        Result<std::vector<u8>> bytes = codecs::author_actor_table(table);
        for (const Diagnostic& d : bytes.diagnostics()) ctx.report(d);
        if (!bytes.has_value()) return;
        ctx.pkg().add(emitter.type, kSelfNamed, emitter.layout, bytes.value());
        ctx.pkg().write_identity(emitter.type, kSelfNamed, kIdentityNameSlot, ctx.doc().identity.self);
    }

private:
    ResourceTypeHash emits_{codecs::actor_table_emitter().type};
};

// Editors up to 0.2.1 left a gap in a table's row numbers when one of an object's scripts was removed, and projects hold it.
// Rows that share a number stay as they are, for author_cr_table to refuse.
void close_slot_gaps(std::vector<ComponentRecord>& records) {
    std::vector<ComponentRecord*> by_slot;
    by_slot.reserve(records.size());
    for (ComponentRecord& record : records) by_slot.push_back(&record);
    std::ranges::sort(by_slot, {}, &ComponentRecord::slot);
    if (std::ranges::adjacent_find(by_slot, {}, &ComponentRecord::slot) != by_slot.end()) return;
    for (std::size_t i = 0; i < by_slot.size(); ++i) by_slot[i]->slot = static_cast<u32>(i);
}

// ── Stage 4: every component's CR table ─────────────────────────────────────────────────────────
class EmitComponentCRs final : public AssemblerStage {
public:
    EmitComponentCRs() {
        for (const codecs::CrEmitter& emitter : codecs::cr_emitters()) emits_.push_back(emitter.type);
    }

    std::string_view name() const override { return "EmitComponentCRs"; }
    std::span<const ResourceTypeHash> emits() const override { return emits_; }
    bool writes_identity() const override { return true; }

    void emit(AssembleCtx& ctx) const override {
        const model::Document& doc = ctx.doc();
        const std::vector<const model::Actor*> actors = model::actors_in_canonical_order(doc);
        const PlacementPoses placement(doc);
        for (const codecs::CrEmitter& emitter : codecs::cr_emitters()) {
            std::vector<const model::ComponentInstance*> instances;
            std::vector<const model::Actor*> owners;
            for (const model::Actor* actor : actors) {
                for (const model::ComponentInstance* comp : model::components_in_canonical_order(*actor)) {
                    if (comp->system != emitter.system) continue;
                    instances.push_back(comp);
                    owners.push_back(actor);
                }
            }
            // A table-state resource declares the table and the actors carry its records. An empty
            // static-instance table is left out (see empty_table_mutant).
            if (instances.empty() && emitter.system == static_instance_system() && !empty_table_mutant()) continue;
            const model::OpaqueBody* body = table_state(doc, emitter.type_name);
            if (body == nullptr) {
                if (!instances.empty()) {
                    ctx.report(missing(emitter.type_name,
                                       "components of this type are present but the table's "
                                       "descriptor state was never modelled"));
                }
                continue;
            }
            std::vector<codecs::RowFields> rows;
            rows.reserve(instances.size());
            for (const model::ComponentInstance* comp : instances) {
                rows.push_back(comp->fields);
                codecs::repair_zero_transform_references(emitter, rows.back());
            }
            const auto build = [&](const model::OpaqueBody& state) -> std::optional<CrTable> {
                Result<CrTable> table = codecs::table_meta_from_body(emitter, state);
                for (const Diagnostic& d : table.diagnostics()) ctx.report(d);
                if (!table.has_value()) return std::nullopt;
                CrTable& out = table.value();
                for (std::size_t i = 0; i < rows.size(); ++i) {
                    ComponentRecord record;
                    record.owner = owners[i]->nodeid;
                    record.instance_name = instances[i]->instance_name;
                    for (const auto& entry : rows[i]) {
                        const auto* p = std::get_if<u32>(&entry.second.v);
                        if (entry.first == codecs::slot_field()) {
                            record.slot = p != nullptr ? *p : 0;
                        } else if (entry.first == codecs::bitmap_bit_field()) {
                            record.bitmap_bit = p != nullptr && *p != 0;
                        } else {
                            record.fields.push_back(entry);
                        }
                    }
                    placement.derive_record(emitter.system, *owners[i], record.fields);
                    out.records.push_back(std::move(record));
                }
                return std::move(out);
            };
            std::optional<CrTable> table = build(*body);
            if (!table) continue;
            // A row's pooled index (a placed model's index into the table's model list) is only right for the value it
            // was derived from. When any row's index lands elsewhere (its model changed since), the list and every index
            // are re-derived from each row's current values; a table whose indices all land right ships as stored.
            if (!codecs::pooled_indices(emitter).empty()) {
                Result<std::vector<codecs::MisplacedIndex>> misplaced = codecs::misplaced_pooled_indices(emitter, *table);
                if (misplaced.has_value() && !misplaced.value().empty()) {
                    std::vector<codecs::RowFields*> row_ptrs;
                    for (codecs::RowFields& row : rows) row_ptrs.push_back(&row);
                    Result<model::OpaqueBody> repooled = codecs::repool(emitter, *body, row_ptrs);
                    for (const Diagnostic& d : repooled.diagnostics()) ctx.report(d);
                    if (!repooled.has_value()) continue;
                    table = build(repooled.value());
                    if (!table) continue;
                }
            }

            CrTable& built = *table;
            if (emitter.system != static_instance_system()) close_slot_gaps(built.records);   // drawn models are placed by row number
            codecs::grow_capacity_to_rows(emitter, built);
            codecs::settle_primary_checkpoint(emitter, built);
            Result<std::vector<u8>> bytes = codecs::author_cr_table(emitter, built);
            for (const Diagnostic& d : bytes.diagnostics()) ctx.report(d);
            if (!bytes.has_value()) continue;
            ctx.pkg().add(emitter.type, kSelfNamed, emitter.layout, bytes.value());
            ctx.pkg().write_identity(emitter.type, kSelfNamed, kIdentityNameSlot,
                                     ctx.doc().identity.self);
        }
    }

private:
    std::vector<ResourceTypeHash> emits_;
};

// ★★ THE LEVEL'S LOOK, INTO THE PACKAGE. Without this the look is decodable, editable and
//    saveable, and reaches nothing a game would load -- "editable but discarded at export", which
//    is the worst outcome this project recognises. The Document carries it as raw bytes
//    (PostProcessBody); this hands those bytes to the builder unchanged.
//
// ★ IT REFUSES RATHER THAN DROPPING. If the roster cannot name the layout, the artifact does
//   not quietly go missing -- the stage reports a BLOCKING diagnostic naming the spec it wanted.
//   That is the same rule `Integrity` applies downstream, asserted at the source so the failure
//   names the CAUSE instead of an empty subject.
class EmitPostProcess final : public AssemblerStage {
public:
    EmitPostProcess() : emits_(codecs::post_process_emitter().type) {}

    std::string_view name() const override { return "EmitPostProcess"; }
    std::span<const ResourceTypeHash> emits() const override { return {&emits_, 1}; }
    // ★ TRUE NOW THAT THE ARTIFACT IS NAMED. The name IS the level identity, and `write_identity`
    //   declares the range it occupies, so `identity-isolation` can see it move under a second
    //   token. It returned false while the stage wrote no identity at all — which was the defect.
    bool writes_identity() const override { return true; }

    void emit(AssembleCtx& ctx) const override {
        const model::PostProcessBody* look = nullptr;
        for (const model::Resource& r : ctx.doc().resources) {
            if (r.kind != model::ResourceKind::PostProcessSettings) continue;
            look = std::get_if<model::PostProcessBody>(&r.body);
        }
        if (look == nullptr) return;   // the level ships no look; nothing to emit, nothing to say

        const codecs::ResourceEmitter& emitter = codecs::post_process_emitter();
        if (emitter.layout == codecs::kNoSpec) {
            ctx.report({Severity::Blocking, "ASM.POSTPROCESS.NOSPEC",
                        "this level carries a look but its layout spec is not a row in "
                          "this build's roster, so the artifact cannot "
                              "be emitted. Refusing rather than dropping it: an export that "
                              "silently omits the look is the failure this stage exists to stop.",
                        std::string(codecs::post_process_emitter().type_name), {}});
            return;
        }
        ctx.pkg().add(emitter.type, kSelfNamed, emitter.layout, look->raw);
        // ★★ THE NAME. This stage was the ONLY one that added an artifact and never asked the
        //    builder to name it, so the look shipped with a name of 0x0000000000000000 and
        //    `ASM.INTEGRITY.UNNAMED` was red on stock content — invisible only because every
        //    caller of `assemble()` gated on has_value() and threw the status away.
        ctx.pkg().write_identity(emitter.type, kSelfNamed, kIdentityNameSlot,
                                 ctx.doc().identity.self);
    }

private:
    ResourceTypeHash emits_;
};

// ── Stage 25: integrity, which runs ALWAYS ──────────────────────────────────────────────
class Integrity final : public AssemblerStage {
public:
    std::string_view name() const override { return "Integrity"; }
    std::span<const ResourceTypeHash> emits() const override { return {}; }
    bool writes_identity() const override { return false; }

    void emit(AssembleCtx& ctx) const override {
        const BuilderState& builder = static_cast<const BuilderState&>(ctx.pkg());

        for (const BuilderState::Artifact& artifact : builder.artifacts) {
            // package-artifacts-locked, asserted in the PRODUCT and not only in CI (04 §6). An
            // artifact whose spec resolves to NOTHING is split out from one that resolves to an
            // unlocked row: both were reported with an empty subject before, and "not LOCKED" for a
            // spec that does not exist sends the reader to the roster's state column instead of to
            // the missing row.
            if (codecs::spec_display_name(artifact.layout).empty()) {
                ctx.report({Severity::Blocking, "ASM.INTEGRITY.NOSPEC",
                            "this artifact names no layout spec in this build's roster, so nothing "
                            "in the program can say what its bytes are shaped like",
                            artifact_type_name(artifact.type), {}});
            } else if (!codecs::spec_is_locked(artifact.layout)) {
                ctx.report({Severity::Blocking, "ASM.INTEGRITY.UNLOCKED",
                            "an emitted artifact's layout spec is not LOCKED",
                            std::string(codecs::spec_display_name(artifact.layout)), {}});
            }
            if (artifact.name == kSelfNamed) {
                ctx.report({Severity::Blocking, "ASM.INTEGRITY.UNNAMED",
                            "an emitted artifact was never given the level's identity as its name",
                            std::string(codecs::spec_display_name(artifact.layout)), {}});
            }
            // export-selfinverse (04 §6): decoding what we just authored and re-authoring it must
            // reproduce the same bytes. It composes OUR encoder with OUR decoder — it detects
            // encoder/decoder DRIFT, never a wrong spec, and no acceptance claim may cite it.
            const codecs::CrEmitter* emitter = codecs::cr_emitter_for_type(artifact.type);
            if (emitter == nullptr) continue;
            Result<CrTable> decoded = codecs::decode_cr_table(*emitter, artifact.bytes);
            if (!decoded.has_value()) {
                ctx.report({Severity::Blocking, "ASM.SELFINVERSE.DECODE",
                            "an emitted artifact does not decode with the codec that authored it",
                            std::string(emitter->type_name), {}});
                continue;
            }
            Result<std::vector<u8>> again = codecs::author_cr_table(*emitter, decoded.value());
            if (!again.has_value() || again.value() != artifact.bytes) {
                ctx.report({Severity::Blocking, "ASM.SELFINVERSE.BYTES",
                            "decode(author(f)) != f for an emitted artifact",
                            std::string(emitter->type_name), {}});
            }
        }
    }
};

std::vector<std::unique_ptr<AssemblerStage>> build_stages() {
    std::vector<std::unique_ptr<AssemblerStage>> stages;
    stages.push_back(std::make_unique<EmitLevelShell>());
    stages.push_back(std::make_unique<DeriveComponentSpace>());
    stages.push_back(std::make_unique<EmitActorTable>());
    stages.push_back(std::make_unique<EmitComponentCRs>());
    stages.push_back(make_placement_stage());
    stages.push_back(make_visibility_stage());
    // Every ResourceKind::Mesh in the Document becomes the CGInstancedModelResource pair the
    // engine loads. It emits nothing for a Document that holds no mesh resource, which is why a
    // stock level's export is unmoved by its presence.
    stages.push_back(make_mesh_stage());
    // Every ResourceKind::Texture becomes the cgtextureresourceWin10 pair. Like the mesh stage it
    // emits nothing for a Document that holds no texture, so a stock level's export is unmoved.
    stages.push_back(make_texture_stage());
    // Every ResourceKind::Material becomes the CGMaterialResource the mesh's material table names.
    // Nothing for a Document without one, so a stock level's export is unmoved.
    stages.push_back(make_material_stage());
    // Each effect fork a placed emitter plays; nothing for a Document without one.
    stages.push_back(make_particle_edit_stage());
    // Collision. Like the two stages above it emits nothing for a Document that declares none, so
    // a stock level's export is unmoved by its presence -- which matters more here than anywhere
    // else, because a stock level ships megabytes of solver bodies this tree does not import and
    // an unconditional emit would have written an empty file over them.
    stages.push_back(make_collision_stage());
    stages.push_back(std::make_unique<EmitPostProcess>());
    stages.push_back(std::make_unique<Integrity>());
    return stages;
}

}  // namespace

std::span<const std::unique_ptr<AssemblerStage>> wave1_stages() {
    static const std::vector<std::unique_ptr<AssemblerStage>> stages = build_stages();
    return stages;
}

// ★ THE ONE EXPORT ENTRY. The Document and the level's carried files are the only inputs: no library
//   parameter, no ambient read, no origin field to branch on, and one path for every Document
//   regardless of how it was built.
namespace {
// The engine's level-load precondition, on the bytes this export wrote: every component record's
// owner is in the written actor table. A level that breaks it fails to load in game, so it is
// Blocking here rather than discovered by a launch.
// The source level's actors this document no longer holds, by its scene's import table; 0 when that
// table cannot be read, as nothing is then known to be deleted.
// Ascending.
std::vector<u64> deleted_source_actors(const model::Document& doc) {
    std::vector<u64> deleted;
    const std::optional<std::unordered_map<u64, Trs>> imported = codecs::import_pose_map(doc);
    if (!imported) return deleted;
    std::unordered_set<u64> held;
    for (const model::Actor& actor : doc.actors) held.insert(static_cast<u64>(actor.nodeid));
    for (const auto& [nodeid, pose] : *imported) {
        if (!held.contains(nodeid)) deleted.push_back(nodeid);
    }
    std::sort(deleted.begin(), deleted.end());
    return deleted;
}

const BuilderState::Artifact* written(const BuilderState& builder, ResourceTypeHash type) {
    const auto it = std::find_if(builder.artifacts.begin(), builder.artifacts.end(),
                                 [&](const BuilderState::Artifact& a) { return a.type == type; });
    return it == builder.artifacts.end() ? nullptr : &*it;
}

// The CR type an artifact is written as: an emitter's, else a carried *CRWin10 file's; empty otherwise.
std::string cr_type_name(const BuilderState::Artifact& a, std::span<const model::CarriedBlob> carried) {
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        if (e.type == a.type) return std::string(e.type_name);
    }
    for (const model::CarriedBlob& blob : carried) {
        if (blob.file->type == a.type && blob.file->type_name.ends_with("CRWin10")) return blob.file->type_name;
    }
    return {};
}

// Before the checks: the records the game could not load (owner gone, a page showing a deleted object,
// an occlusion cull with nothing to pair with) are left out and references to deleted objects become
// None, each with an Info, so the checks below refuse only what the export could not repair.
void heal_written_level(AssembleCtx& ctx, BuilderState& builder, std::span<const model::CarriedBlob> carried) {
    const BuilderState::Artifact* actors = written(builder, codecs::actor_table_emitter().type);
    if (actors == nullptr) return;
    const Result<codecs::ActorTable> table = codecs::decode_actor_table(actors->bytes);
    if (!table.has_value()) return;   // check_component_owners reports the unreadable table
    std::vector<u64> nodeids;
    nodeids.reserve(table.value().rows.size());
    for (const codecs::ActorRow& row : table.value().rows) nodeids.push_back(static_cast<u64>(row.nodeid));
    std::sort(nodeids.begin(), nodeids.end());

    std::vector<codecs::HealableCr> files;
    for (BuilderState::Artifact& a : builder.artifacts) {
        std::string type_name = cr_type_name(a, carried);
        if (!type_name.empty()) files.push_back({a.type, std::move(type_name), &a.bytes});
    }
    const std::vector<u64> deleted = deleted_source_actors(ctx.doc());
    for (Diagnostic& d : codecs::heal_written_records(files, nodeids, deleted, !unpaired_records_mutant())) ctx.report(std::move(d));

    // An identity word recorded in a pruned file moved with its record, or left with it.
    for (const codecs::HealableCr& f : files) {
        if (f.prunes.empty()) continue;
        const auto artifact = std::ranges::find_if(builder.artifacts, [&](const BuilderState::Artifact& a) { return &a.bytes == f.bytes; });
        std::vector<IdentityRange> ranges;
        ranges.reserve(builder.identity_ranges.size());
        for (const IdentityRange& r : builder.identity_ranges) {
            if (r.type != artifact->type || r.name != artifact->name || r.offset == kIdentityNameSlot) {
                ranges.push_back(r);
                continue;
            }
            std::vector<u32> at{r.offset};
            for (const std::vector<codecs::MovedSpan>& moved : f.prunes) {
                std::vector<u32> next;
                for (u32 offset : at)
                    for (u32 to : codecs::moved_offsets(moved, offset)) next.push_back(to);
                at = std::move(next);
            }
            for (u32 offset : at) ranges.push_back({r.type, r.name, offset, r.length});
        }
        builder.identity_ranges = std::move(ranges);
    }
}

// The engine's load rules on the bytes written, after the carried files are in: every declared table
// ships, every shipped table is declared, every record's owner is in the actor table, and no file
// names an actor the document deleted. `whole_level` false: the carried files were left out on purpose,
// so the tables the space declares are not all written.
void check_written_level(AssembleCtx& ctx, const BuilderState& builder, std::span<const model::CarriedBlob> carried,
                         bool whole_level) {
    const BuilderState::Artifact* actors = written(builder, codecs::actor_table_emitter().type);
    if (actors == nullptr) return;   // EmitActorTable already reported why

    std::vector<codecs::WrittenCr> files;
    std::vector<codecs::WrittenCr> others;
    for (const BuilderState::Artifact& a : builder.artifacts) {
        std::string type_name = cr_type_name(a, carried);
        if (!type_name.empty()) {
            files.push_back({a.type, std::move(type_name), a.bytes});
        } else if (&a != actors) {
            others.push_back({a.type, std::string(artifact_type_name(a.type)), a.bytes});
        }
    }
    const std::vector<u64> deleted = deleted_source_actors(ctx.doc());
    for (Diagnostic& d : codecs::check_component_owners(files, actors->bytes, deleted.size())) ctx.report(std::move(d));
    if (!unpaired_records_mutant())
        for (Diagnostic& d : codecs::check_component_dependencies(files)) ctx.report(std::move(d));
    // Every written file, not only the CR registry's: some declared tables (the occluder table) ship
    // from other stages.
    others.insert(others.end(), files.begin(), files.end());
    const BuilderState::Artifact* space = written(builder, codecs::component_space_emitter().type);
    if (whole_level && space != nullptr) {
        for (Diagnostic& d : codecs::check_component_space(space->bytes, others)) ctx.report(std::move(d));
    }
    for (Diagnostic& d : codecs::check_deleted_actor_references(others, deleted)) ctx.report(std::move(d));

    const BuilderState::Artifact* scene = written(builder, codecs::scene_emitter().type);
    const BuilderState::Artifact* level = written(builder, static_cast<ResourceTypeHash>(rad_hash("CGameLevelResourceWin10")));
    if (scene == nullptr || level == nullptr) return;   // their stages reported why
    const Status graph = codecs::check_exported_scene(ctx.doc(), scene->bytes, level->bytes);
    for (const Diagnostic& d : graph.diagnostics()) {
        ctx.report(Diagnostic{Severity::Blocking, d.code,
                              "The level was not exported because its scene would not load correctly in game: " + d.message
                                  + ". Undo the last edit that touched this object, or delete it and place it again.",
                              d.subject});
    }
}

Result<Package> assemble_with_carried(const model::Document&, std::span<const model::CarriedBlob>,
                                      const BakeStageInput*, bool whole_level = true, const StockFileFetch* stock = nullptr,
                                      std::span<const std::array<Vec3, 3>> deleted_backdrop = {},
                                      std::span<const std::string_view> skipped_stages = {}, const ActorLabeler& label = {},
                                      const ScriptReach* scripts = nullptr);
Result<Package> refuse_unless_ledgered(Result<Package> built);
}  // namespace

std::span<const std::string_view> known_open_blockers() noexcept {
    return {};
}

Result<Package> assemble_document_only(const model::Document& doc) {
    return refuse_unless_ledgered(assemble_with_carried(doc, {}, nullptr, false));
}

Result<Package> assemble_or_refuse(const model::Document& doc,
                                   std::span<const model::CarriedBlob> carried, const StockFileFetch* stock,
                                   std::span<const std::array<Vec3, 3>> deleted_backdrop, const ActorLabeler& label, const ScriptReach* scripts) {
    return refuse_unless_ledgered(assemble_with_carried(doc, carried, nullptr, true, stock, deleted_backdrop, {}, label, scripts));
}

Result<Package> assemble_or_refuse(const model::Document& doc, std::span<const model::CarriedBlob> carried,
                                   const BakeStageInput& bake, const StockFileFetch* stock,
                                   std::span<const std::array<Vec3, 3>> deleted_backdrop, const ActorLabeler& label, const ScriptReach* scripts) {
    return refuse_unless_ledgered(assemble_with_carried(doc, carried, &bake, true, stock, deleted_backdrop, {}, label, scripts));
}

namespace {
Result<Package> refuse_unless_ledgered(Result<Package> built) {
    std::vector<Diagnostic> diagnostics(built.diagnostics().begin(), built.diagnostics().end());

    bool refused = false;
    for (const Diagnostic& d : diagnostics) {
        if (d.severity != Severity::Blocking) continue;
        bool known = false;
        for (std::string_view code : known_open_blockers()) {
            if (d.code == code) known = true;
        }
        if (!known) refused = true;
    }
    if (refused || !built.has_value()) return Result<Package>(std::move(diagnostics));

    Result<Package> out(std::move(built.value()));
    for (Diagnostic& d : diagnostics) out.add(std::move(d));
    return out;
}
}  // namespace

Result<Package> assemble(const model::Document& doc) {
    return assemble_with_carried(doc, {}, nullptr);
}

Result<Package> assemble_without_stages(const model::Document& doc, std::span<const std::string_view> skipped) {
    return assemble_with_carried(doc, {}, nullptr, true, nullptr, {}, skipped);
}

namespace {
// The bake's tables replace the level's own, and a blank map's bake makes one probe where its source level had many.
std::optional<ExportProbes> shipped_probes(std::span<const model::CarriedBlob> carried, const BakeStageInput* bake) {
    const auto probe_type = static_cast<ResourceTypeHash>(rad_hash("CGReflectionProbeResourceWin10"));
    std::optional<codecs::ReflectionProbeResource> own;
    std::optional<codecs::ReflectionProbeResource> baked;
    for (const model::CarriedBlob& blob : carried) {
        if (blob.file->type != probe_type) continue;
        if (Result<codecs::ReflectionProbeResource> read = codecs::decode_probe_resource(blob.bytes); read.has_value()) own = std::move(read.value());
        break;
    }
    if (bake != nullptr && bake->bake.probes) {
        for (const bakes::ArtifactFile& file : bake->bake.probes->files) {
            if (file.type != probe_type) continue;
            if (Result<codecs::ReflectionProbeResource> read = codecs::decode_probe_resource(file.bytes); read.has_value()) baked = std::move(read.value());
        }
    }
    if (!own && !baked) return std::nullopt;

    const codecs::ReflectionProbeResource& ships = baked ? *baked : *own;
    ExportProbes out{ships.points, static_cast<u32>(ships.boundingboxes.size()), {}};
    if (own) {
        out.own.resize(own->boundingboxes.size());
        for (std::size_t i = 0; i < out.own.size() && i < ships.boundingboxes.size(); ++i) {
            const Vec3 was = own->boundingboxes[i].probepos, is = ships.boundingboxes[i].probepos;
            out.own[i] = was.x == is.x && was.y == is.y && was.z == is.z;
        }
    }
    return out;
}

Result<Package> assemble_with_carried(const model::Document& doc, std::span<const model::CarriedBlob> carried,
                                      const BakeStageInput* bake, bool whole_level, const StockFileFetch* stock,
                                      std::span<const std::array<Vec3, 3>> deleted_backdrop,
                                      std::span<const std::string_view> skipped_stages, const ActorLabeler& label, const ScriptReach* scripts) {
    BuilderState builder;
    CtxState ctx(doc, builder);
    ctx.deleted_backdrop = deleted_backdrop;
    ctx.actor_label = label;
    ctx.script_reach = scripts;
    ctx.bake = bake;
    ctx.stock = stock;
    ctx.probes = shipped_probes(carried, bake);

    const Status document_status = model::validate(doc);
    for (const Diagnostic& d : document_status.diagnostics()) ctx.diagnostics.push_back(d);
    const Status layout_status = codecs::validate_layouts();
    for (const Diagnostic& d : layout_status.diagnostics()) ctx.diagnostics.push_back(d);

    for (const std::unique_ptr<AssemblerStage>& stage : wave1_stages()) {
        if (std::find(skipped_stages.begin(), skipped_stages.end(), stage->name()) != skipped_stages.end()) continue;
        stage->emit(ctx);
    }
    // GLR: emit_game_level_shapes is the CGameLevelResource's only writer; its carried copy is the input.
    std::vector<ResourceTypeHash> replaced = emit_game_level(carried, ctx);
    if (bake == nullptr) {
        // After Integrity: its spec and self-inverse checks are for what the model authored, and a
        // carried file is stock bytes with no layout spec (kNoSpec) by design.
        emit_carried(carried, ctx, replaced, {});
    } else {
        make_bake_stage(*bake)->emit(ctx);
        // A level file the bake wrote replaces the carried stock copy, and takes its identity words.
        const std::vector<ResourceTypeHash> replaceable = bake_replaced_level_files(*bake);
        for (const model::CarriedBlob& blob : carried) {
            const model::CarriedFile& file = *blob.file;
            if (file.name != 0 || !std::binary_search(replaceable.begin(), replaceable.end(), file.type)) continue;
            // Emitting a level file names it after the level (the identity name slot), so look by type.
            const bool written = std::any_of(builder.artifacts.begin(), builder.artifacts.end(),
                                             [&](const BuilderState::Artifact& a) { return a.type == file.type; });
            if (!written) continue;
            replaced.push_back(file.type);
            for (u32 offset : file.identity_offsets) ctx.pkg().write_identity(file.type, kSelfNamed, offset, doc.identity.self);
            for (u32 offset : file.parent_offsets) ctx.pkg().write_identity(file.type, kSelfNamed, offset, doc.identity.parent);
        }
        Result<std::vector<std::pair<u64, u64>>> stale = stale_baked_files(doc, carried, *bake);
        for (const Diagnostic& d : stale.diagnostics()) ctx.diagnostics.push_back(d);
        emit_carried(carried, ctx, replaced, stale.has_value() ? std::span<const std::pair<u64, u64>>(stale.value())
                                                                : std::span<const std::pair<u64, u64>>{});
    }

    heal_written_level(ctx, builder, carried);
    check_written_level(ctx, builder, carried, whole_level);

    Result<Package> sealed = seal_package(builder);
    for (const Diagnostic& d : builder.diagnostics) sealed.add(d);
    for (const Diagnostic& d : ctx.diagnostics) sealed.add(d);
    return sealed;
}
}  // namespace

// The ONLY function that writes package bytes. The container is OUR format, not the engine's
// `.kfclvl`: 07 §4's ZSTD block layout needs a vendored zstd and a decoded ResourceIndexEntry, and
// neither exists yet (WAVE1_REPORT.md §6). The index is signed-ascending by (type_hash, name_hash),
// which is the property 07 §4 pins.
//
// ★★★ THE SHIPPED BYTES ARE A FUNCTION OF THE DOCUMENT AND OF NOTHING ELSE. Two field-identical
//     Documents must emit byte-identical packages regardless of history, and version 1 broke that
//     law: it wrote each entry's layout as `static_cast<u32>(entry.layout)`, and a SpecId is the
//     ROSTER ROW'S ORDINAL. Inserting a CR type renumbers the roster, so the same Document exported
//     from two builds of this tree produced DIFFERENT INDEX BYTES — the shipped file recording which
//     build made it rather than what the map contains. That is the provenance fork that killed the
//     previous editor, re-formed as infrastructure.
//
// ★★ SO THE ENTRY CARRIES THE SPEC'S NAME. The SR- name is the roster's own primary key, unique by
//    construction, fixed for the life of the type and legible in a hex dump beside the two opaque
//    hashes — the same repair `4e266e8` made to the project file, for the same reason. A name this
//    build cannot resolve is REFUSED, never numbered: `kNoSpec` and a roster miss both arrive here
//    as an empty name, and writing a package that misdescribes its own artifacts is the one thing a
//    codec may not do.
//
// ★ AND THE ENGINE DOES NOT READ THIS FIELD, which is why the name may replace the u32 at all.
//   Determined three ways, not assumed: nothing in this repo reads `ECHOPKG1` back (the magic
//   appears at exactly one site, this one); the engine's manifest is a "ZSTD"-wrapped payload of
//   three table descriptors whose `ResourceIndexEntry` spends +0x10..+0x1F on frame_index/offset/
//   size/package_index, none of which this container has ever held; and the loader mounts
//   `<dataroot>/<platform>/manifests/%016llx` and refuses when that engine-format file is missing,
//   so a `.echopkg` never reaches `AddManifestPackage`. Version 2 is therefore a change to a format
//   with exactly one writer and no reader.
//
// ★★ AND THE IMAGE IS DEFINED IN ONE PLACE, `package_image::walk`, WHICH `Package::content_hash`
//    ALSO WALKS. It has to be: content_hash used to fold a SUBSET of this image -- it omitted the
//    layout column -- and every determinism check in the project compares content_hash or something
//    derived from it, so all of them were blind to exactly the column this defect moved. Sharing the
//    walk is what stops a field entering the file without entering the hash.
Status write_package(const Package& package, const std::filesystem::path& path) {
    const std::span<const u8> payload = package.bytes();
    const std::span<const Package::IndexEntry> index = package.index();

    // Checked for every entry BEFORE a byte is written, so a package with one unnameable artifact
    // leaves no half-written file behind.
    for (const Package::IndexEntry& entry : index) {
        if (codecs::spec_display_name(entry.layout).empty()) {
            return Status({Diagnostic{
                Severity::Blocking, "DIST.WRITE.UNNAMED_SPEC",
                "this artifact's layout spec is not a row in this build's roster, so there is no "
                "stable name to write beside its bytes. Writing the bare id instead would produce a "
                "package that describes itself by a number valid only in the build that wrote it.",
                artifact_type_name(entry.type), {}}});
        }
    }

    std::vector<u8> file;
    package_image::walk(index, payload, [&file](const u8* p, std::size_t n) {
        file.insert(file.end(), p, p + n);
    });
    return fs_bytes::write_all_bytes(path, file);
}

}  // namespace echo
