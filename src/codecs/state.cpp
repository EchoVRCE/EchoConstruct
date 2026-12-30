// The one place the Document's Opaque table-state resources are packed and unpacked. It exists
// because the importer, the assembler and any from-scratch authoring path all touch the same
// mapping, and three copies of a field-numbering scheme is three chances to disagree silently.

#include <echo/codecs/tables.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>

namespace echo::codecs {
namespace {

// Model bookkeeping ids, dense from 0 — they are not on-disk offsets.
constexpr u32 kActorHeaderSlotBase = 0;      // 13 slots x {capacity, grow, alignment, flags}
constexpr u32 kActorScalarBase = 52;         // the header's two unattributed u64 scalars
constexpr u32 kActorGroupTemplateBase = 54;  // the prefab groups' shared {grow, alignment, flags}
constexpr u32 kActorAliasBase = 64;          // pairs of {alias symbol, target nodeid}
constexpr u32 kSpaceMetaBase = 0;            // capacity, grow, alignment, flags
constexpr u32 kSpaceSystemBase = 4;          // one field per declared component system

// Actor-extra ids start above the table-state block so the two schemes cannot collide even though
// they live on different objects.
constexpr u32 kActorExtraBase = 16;

constexpr std::size_t kActorHeaderSlots = 13;

void put_u64(model::OpaqueBody& body, u32 id, u64 value) {
    model::OpaqueRawField field;
    field.id = FieldId{id};
    field.kind = registry::ValueKind::U64;
    field.bytes.resize(8);
    std::memcpy(field.bytes.data(), &value, 8);
    body.fields.push_back(std::move(field));
}

std::optional<u64> get_u64(const model::OpaqueBody& body, u32 id) {
    for (const model::OpaqueRawField& field : body.fields) {
        if (field.id == FieldId{id} && field.bytes.size() == 8) {
            u64 value = 0;
            std::memcpy(&value, field.bytes.data(), 8);
            return value;
        }
    }
    return std::nullopt;
}

void put_meta(model::OpaqueBody& body, u32 base, const TableSlotMeta& meta) {
    put_u64(body, base + 0, meta.capacity);
    put_u64(body, base + 1, meta.grow_chunk);
    put_u64(body, base + 2, meta.alignment);
    put_u64(body, base + 3, meta.flags);
}

bool get_meta(const model::OpaqueBody& body, u32 base, TableSlotMeta& meta) {
    const auto cap = get_u64(body, base + 0);
    const auto grow = get_u64(body, base + 1);
    const auto align = get_u64(body, base + 2);
    const auto flags = get_u64(body, base + 3);
    if (!cap || !grow || !align || !flags) return false;
    meta = {*cap, *grow, static_cast<u32>(*align), static_cast<u32>(*flags)};
    return true;
}

Diagnostic incomplete(const char* what) {
    return {Severity::Blocking, "FMT.STATE.INCOMPLETE",
            std::string("the modelled table state for ") + what + " is incomplete", what, {}};
}

}  // namespace

model::OpaqueBody actor_table_state_body(const ActorTable& table, SpecId layout) {
    model::OpaqueBody body;
    body.layout = layout;
    for (std::size_t i = 0; i < table.header_slots.size(); ++i) {
        put_meta(body, kActorHeaderSlotBase + static_cast<u32>(i) * 4, table.header_slots[i]);
    }
    put_u64(body, kActorScalarBase + 0, table.scalar56);
    put_u64(body, kActorScalarBase + 1, table.scalar120);
    put_u64(body, kActorGroupTemplateBase + 0, table.group_template.grow_chunk);
    put_u64(body, kActorGroupTemplateBase + 1, table.group_template.alignment);
    put_u64(body, kActorGroupTemplateBase + 2, table.group_template.flags);
    for (std::size_t i = 0; i < table.aliases.size(); ++i) {
        put_u64(body, kActorAliasBase + static_cast<u32>(i) * 2,
                static_cast<u64>(table.aliases[i].alias));
        put_u64(body, kActorAliasBase + static_cast<u32>(i) * 2 + 1,
                static_cast<u64>(table.aliases[i].target));
    }
    return body;
}

Result<ActorTable> actor_table_state_from_body(const model::OpaqueBody& body) {
    ActorTable table;
    for (u32 i = 0; i < kActorHeaderSlots; ++i) {
        TableSlotMeta meta;
        if (!get_meta(body, kActorHeaderSlotBase + i * 4, meta)) {
            return Result<ActorTable>(
                std::vector<Diagnostic>{incomplete("CActorDataResourceWin10")});
        }
        table.header_slots.push_back(meta);
    }
    table.scalar56 = get_u64(body, kActorScalarBase + 0).value_or(0);
    table.scalar120 = get_u64(body, kActorScalarBase + 1).value_or(0);
    table.group_template.grow_chunk = get_u64(body, kActorGroupTemplateBase + 0).value_or(0);
    table.group_template.alignment =
        static_cast<u32>(get_u64(body, kActorGroupTemplateBase + 1).value_or(0));
    table.group_template.flags =
        static_cast<u32>(get_u64(body, kActorGroupTemplateBase + 2).value_or(1));
    for (u32 index = 0;; index += 2) {
        const auto alias = get_u64(body, kActorAliasBase + index);
        const auto target = get_u64(body, kActorAliasBase + index + 1);
        if (!alias || !target) break;
        table.aliases.push_back({static_cast<Symbol64>(*alias), static_cast<Symbol64>(*target)});
    }
    return Result<ActorTable>(std::move(table));
}

model::OpaqueBody component_space_state_body(const ComponentSpace& space, SpecId layout) {
    model::OpaqueBody body;
    body.layout = layout;
    put_meta(body, kSpaceMetaBase, space.meta);
    for (std::size_t i = 0; i < space.systems.size(); ++i) {
        put_u64(body, kSpaceSystemBase + static_cast<u32>(i), static_cast<u64>(space.systems[i]));
    }
    return body;
}

Result<ComponentSpace> component_space_state_from_body(const model::OpaqueBody& body) {
    ComponentSpace space;
    if (!get_meta(body, kSpaceMetaBase, space.meta)) {
        return Result<ComponentSpace>(
            std::vector<Diagnostic>{incomplete("CComponentSpaceResourceWin10")});
    }
    for (u32 index = 0;; ++index) {
        const auto value = get_u64(body, kSpaceSystemBase + index);
        if (!value) break;
        space.systems.push_back(static_cast<Symbol64>(*value));
    }
    return Result<ComponentSpace>(std::move(space));
}

FieldId actor_extra_field(ActorExtra which) noexcept {
    return FieldId{kActorExtraBase + static_cast<u32>(which)};
}

// Asked for every row of every actor by the passes that walk a map, so each is hashed once.
Symbol64 actor_extras_instance_name() noexcept {
    static const Symbol64 name = rad_hash("#actordata");
    return name;
}

CsNameHash actor_extras_system() noexcept {
    static const auto system = static_cast<CsNameHash>(static_cast<u64>(rad_hash("CActorDataResourceWin10")));
    return system;
}

namespace {

constexpr std::size_t kActorFixedFields = kActorHeaderSlots * 4 + 2 + 3;   // header slots, scalars, group template

u64 word_of(const model::OpaqueRawField& field) {
    u64 value = 0;
    std::memcpy(&value, field.bytes.data(), 8);
    return value;
}

// The alias count of a body in exactly actor_table_state_body's form: ids 0..56 then 64.., all U64 words,
// and every word the decode narrows to u32 already inside u32.
std::optional<std::size_t> canonical_actor_aliases(const model::OpaqueBody& body) {
    if (body.fields.size() < kActorFixedFields || (body.fields.size() - kActorFixedFields) % 2 != 0) return std::nullopt;
    for (std::size_t i = 0; i < body.fields.size(); ++i) {
        const model::OpaqueRawField& field = body.fields[i];
        const std::size_t id = i < kActorFixedFields ? i : kActorAliasBase + (i - kActorFixedFields);
        if (static_cast<u32>(field.id) != id || field.kind != registry::ValueKind::U64 || field.bytes.size() != 8) {
            return std::nullopt;
        }
        const bool narrowed = (i < kActorScalarBase && (i % 4 == 2 || i % 4 == 3))
                              || i == kActorGroupTemplateBase + 1 || i == kActorGroupTemplateBase + 2;
        if (narrowed && word_of(field) > 0xFFFFFFFFull) return std::nullopt;
    }
    return (body.fields.size() - kActorFixedFields) / 2;
}

model::OpaqueRawField word_field(u32 id, u64 value) {
    model::OpaqueRawField field;
    field.id = FieldId{id};
    field.kind = registry::ValueKind::U64;
    field.bytes.resize(8);
    std::memcpy(field.bytes.data(), &value, 8);
    return field;
}

void splice_word(model::BodyPatch& patch, u32 id, u64 before, u64 after) {
    model::FieldSplice splice;
    splice.field_id = id;
    splice.erased = word_field(id, before).bytes;
    splice.inserted = word_field(id, after).bytes;
    patch.field_splices.push_back(std::move(splice));
    patch.sizes_before.push_back({id, 8});
}

ProducerResult actor_state_result(model::BodyPatch patch) {
    ProducerResult out;
    if (patch.field_ops.empty() && patch.field_splices.empty()) return out;
    patch.kind = model::ResourceKind::Opaque;
    patch.name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(actor_table_emitter().type_name)));
    patch.native = true;
    out.patches.push_back(std::move(patch));
    return out;
}

ProducerResult actor_fallback(std::string reason) {
    ProducerResult out;
    out.fallback = std::move(reason);
    return out;
}

}  // namespace

ProducerResult actor_capacity_edit(const model::OpaqueBody* state, u64 actors_after) {
    if (state == nullptr) return {};
    const std::optional<std::size_t> aliases = canonical_actor_aliases(*state);
    if (!aliases) return actor_fallback("actor_state_noncanonical");
    ActorTable table;
    for (std::size_t i = 0; i < kActorHeaderSlots; ++i) {
        const u32 base = kActorHeaderSlotBase + static_cast<u32>(i) * 4;
        table.header_slots.push_back({word_of(state->fields[base]), word_of(state->fields[base + 1]),
                                      static_cast<u32>(word_of(state->fields[base + 2])),
                                      static_cast<u32>(word_of(state->fields[base + 3]))});
    }
    table.aliases.resize(*aliases);
    if (!grow_actor_table_capacity(table, actors_after)) return {};
    model::BodyPatch patch;
    for (std::size_t i = 0; i < kActorHeaderSlots; ++i) {
        const u32 id = kActorHeaderSlotBase + static_cast<u32>(i) * 4;
        const u64 before = word_of(state->fields[id]);
        if (table.header_slots[i].capacity != before) splice_word(patch, id, before, table.header_slots[i].capacity);
    }
    return actor_state_result(std::move(patch));
}

ProducerResult alias_edits(const model::OpaqueBody* state, std::span<const std::pair<u64, u64>> adding,
                           const std::unordered_set<u64>& leaving) {
    if (state == nullptr) return adding.empty() ? ProducerResult{} : actor_fallback("alias_no_table");
    if (adding.empty() && leaving.empty()) return {};
    const std::optional<std::size_t> held = canonical_actor_aliases(*state);
    if (!held) return actor_fallback("actor_state_noncanonical");

    const auto alias_at = [&](std::size_t i) {
        return std::pair<u64, u64>{word_of(state->fields[kActorFixedFields + 2 * i]),
                                   word_of(state->fields[kActorFixedFields + 2 * i + 1])};
    };
    std::vector<std::pair<u64, u64>> before;
    before.reserve(*held);
    for (std::size_t i = 0; i < *held; ++i) before.push_back(alias_at(i));
    std::vector<std::pair<u64, u64>> after;
    after.reserve(before.size() + adding.size());
    for (const auto& pair : before) {
        if (!leaving.contains(pair.second)) after.push_back(pair);
    }
    for (const auto& [alias, target] : adding) {
        const auto same = std::ranges::find(after, alias, &std::pair<u64, u64>::first);
        if (same == after.end()) after.push_back({alias, target});
        else if (same->second != target) return actor_fallback("alias_taken");
    }

    model::BodyPatch patch;
    const auto field_id = [](std::size_t i, std::size_t half) { return static_cast<u32>(kActorAliasBase + 2 * i + half); };
    const auto field_index = [](std::size_t i, std::size_t half) { return static_cast<u32>(kActorFixedFields + 2 * i + half); };
    const auto erase_pair = [&](std::size_t index_of_pair, std::size_t pair) {
        for (std::size_t half = 2; half-- > 0;) {
            model::FieldOp op;
            op.kind = model::FieldOp::Kind::Erase;
            op.index = field_index(index_of_pair, half);
            op.field = state->fields[field_index(pair, half)];
            patch.field_ops.push_back(std::move(op));
        }
    };
    if (perf::mutant("alias_erase_in_place") && after.size() < before.size()) {
        for (std::size_t i = before.size(); i-- > 0;) {
            if (leaving.contains(before[i].second)) erase_pair(i, i);
        }
        return actor_state_result(std::move(patch));
    }
    // Ids are positional (64 + 2i), so a removal rewrites the pairs after it and drops the last ones;
    // field ops go first, so the erased tail's ids never meet a splice.
    for (std::size_t i = before.size(); i-- > after.size();) erase_pair(i, i);
    for (std::size_t i = before.size(); i < after.size(); ++i) {
        for (std::size_t half = 0; half < 2; ++half) {
            model::FieldOp op;
            op.kind = model::FieldOp::Kind::Insert;
            op.index = field_index(i, half);
            op.field = word_field(field_id(i, half), half == 0 ? after[i].first : after[i].second);
            patch.field_ops.push_back(std::move(op));
        }
    }
    for (std::size_t i = 0; i < std::min(before.size(), after.size()); ++i) {
        if (before[i].first != after[i].first) splice_word(patch, field_id(i, 0), before[i].first, after[i].first);
        if (before[i].second != after[i].second) splice_word(patch, field_id(i, 1), before[i].second, after[i].second);
    }
    return actor_state_result(std::move(patch));
}

}  // namespace echo::codecs
