#include <echo/codecs/cr_ownership.hpp>

#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/cr_table.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/foundation/work_counters.hpp>

#include <codec_bytes/rad_table.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_set>

namespace echo::codecs {

namespace {

using codec_bytes::align_up;
using codec_bytes::desc_is_plausible;
using codec_bytes::entry_size_of;
using codec_bytes::payload_align;
using codec_bytes::RadTableDesc;

constexpr u32 kDescSize = 56;
constexpr u32 kCountOffset = 48;
constexpr u32 kOwnerOffset = 8;
constexpr u32 kRowAlign = 8;

struct TableShape;
struct NestedSlot {
    u32               offset;   // of the nested table's descriptor inside the row
    const TableShape* element;
};
struct TableShape {
    std::span<const NestedSlot> nested;
    // The row's nested data is not a table walk (LegacyCameraData's +128 element heads a
    // self-relative blob of 2^k bytes); a one-record file still has one owner and one span.
    bool opaque_single_record{};
};

// The carried types whose rows hold nested tables. Every other carried type is read as a closed
// array, which the exact-EOF check confirms or refuses. Offsets are every row offset holding a
// plausible table descriptor in every stock row, and each shape tiles all its stock files to the
// byte; ComponentLOD's second level (+64 in each 120-byte LOD row) was measured: all 19 stock
// files tile only with it.
constexpr TableShape kLeaf{};
constexpr NestedSlot kComponentLodRowSlots[] = {{64, &kLeaf}};
constexpr TableShape kComponentLodRow{kComponentLodRowSlots};
constexpr NestedSlot kComponentLodSlots[] = {{40, &kComponentLodRow}};
constexpr NestedSlot kAt32[] = {{32, &kLeaf}};
constexpr NestedSlot kAt40[] = {{40, &kLeaf}};
constexpr NestedSlot kAt72[] = {{72, &kLeaf}};
constexpr NestedSlot kAt96[] = {{96, &kLeaf}};
constexpr NestedSlot kAt32_88[] = {{32, &kLeaf}, {88, &kLeaf}};
constexpr NestedSlot kAt32_88_144[] = {{32, &kLeaf}, {88, &kLeaf}, {144, &kLeaf}};
constexpr NestedSlot kUiPageSlots[] = {{32, &kLeaf}, {88, &kLeaf}, {152, &kLeaf}, {208, &kLeaf}};
// CR15UIPage2CR (328-byte rows): the slots every stock row holds. lobby_b2's file tiles with them to the byte;
// the mnu_master files do not (their +32 elements, 472 bytes, nest tables of their own), so they still refuse.
constexpr NestedSlot kUiPage2Slots[] = {{32, &kLeaf}, {88, &kLeaf}, {144, &kLeaf}, {200, &kLeaf}, {272, &kLeaf}};
constexpr NestedSlot kDialoguePoiSlots[] = {{176, &kLeaf}, {232, &kLeaf}, {296, &kLeaf}, {352, &kLeaf}, {408, &kLeaf}};
constexpr NestedSlot kListSlots[] = {{48, &kLeaf}, {104, &kLeaf}, {160, &kLeaf}, {216, &kLeaf}, {272, &kLeaf}, {328, &kLeaf}, {384, &kLeaf}};
constexpr NestedSlot kBlackboardSlots[] = {{32, &kLeaf},  {88, &kLeaf},  {144, &kLeaf}, {200, &kLeaf}, {256, &kLeaf},
                                           {312, &kLeaf}, {368, &kLeaf}, {424, &kLeaf}, {480, &kLeaf}, {536, &kLeaf}};
// NetVoipBroadcaster (88-byte rows, +32) and NetPunch (96-byte rows, +40) hold a CTableXT<SInputActionData>
// (88 bytes: CTableXT<SInputBindingData> at +0, action symbol +56, settings +64..+84) of 16-byte bindings
// (two input symbols). The game's fixup inspector and component init read exactly
// these; no field past the owner names an actor.
constexpr NestedSlot kAt0[] = {{0, &kLeaf}};
constexpr TableShape kHeadedElement{kAt0};
constexpr NestedSlot kNetVoipSlots[] = {{32, &kHeadedElement}};
constexpr NestedSlot kNetPunchSlots[] = {{40, &kHeadedElement}};
constexpr NestedSlot kScriptSlots[] = {{48, &kLeaf},  {104, &kLeaf}, {160, &kLeaf}, {216, &kLeaf}, {272, &kLeaf}, {328, &kLeaf},
                                       {384, &kLeaf}, {440, &kLeaf}, {496, &kLeaf}, {552, &kLeaf}, {608, &kLeaf}, {664, &kLeaf}};

struct NamedShape {
    std::string_view type_name;
    TableShape       shape;
};
constexpr NamedShape kNestedShapes[] = {
    {"CComponentLODCRWin10", TableShape{kComponentLodSlots}},
    {"CR15NetCustomizationCRWin10", TableShape{kAt72}},
    {"CComponentRegionLODCRWin10", TableShape{kAt32}},
    {"CR15NetBalanceSettingsCRWin10", TableShape{kAt32}},
    {"CR15NetCaptureVolumeCRWin10", TableShape{kAt32}},
    {"CR15NetGhostLODCRWin10", TableShape{kAt32}},
    {"CR15UIPage2ElementCRWin10", TableShape{kAt32}},
    {"CR15NetAIWaypointCRWin10", TableShape{kAt40}},
    {"CR15UILayoutCRWin10", TableShape{kAt40}},
    {"CParticleEffectCRWin10", TableShape{kAt96}},
    {"CActorJugglerCRWin10", TableShape{kAt32_88}},
    {"CComponentLODZoneCRWin10", TableShape{kAt32_88}},
    {"CLODRegionCRWin10", TableShape{kAt32_88_144}},
    {"CR15UIPageCRWin10", TableShape{kUiPageSlots}},
    {"CR15UIPage2CRWin10", TableShape{kUiPage2Slots}},
    {"CR15DialoguePOICRWin10", TableShape{kDialoguePoiSlots}},
    {"CListCRWin10", TableShape{kListSlots}},
    {"CBlackboardCRWin10", TableShape{kBlackboardSlots}},
    {"CScriptCRWin10", TableShape{kScriptSlots}},
    {"CR15NetVoipBroadcasterCRWin10", TableShape{kNetVoipSlots}},
    {"CR15NetPunchCRWin10", TableShape{kNetPunchSlots}},
    {"CLegacyCameraDataCRWin10", TableShape{{}, true}},
    {"CR15MenuPlayerCRWin10", TableShape{{}, true}},
    {"CR15NetSpectatorCameraCRWin10", TableShape{{}, true}},
    {"CRxAICRWin10", TableShape{{}, true}},
};

const TableShape& shape_of(std::string_view type_name) {
    for (const NamedShape& s : kNestedShapes) {
        if (s.type_name == type_name) return s.shape;
    }
    return kLeaf;
}

struct Walk {
    std::span<const u8> bytes;
    bool                movable{true};
};

bool read_desc(const Walk& w, std::size_t at, RadTableDesc& d) {
    if (at > w.bytes.size() || w.bytes.size() - at < kDescSize) return false;
    const u8* p = w.bytes.data() + at;
    std::memcpy(&d.p_data, p + 0, 8);
    std::memcpy(&d.size, p + 8, 8);
    std::memcpy(&d.p_allocator, p + 16, 8);
    std::memcpy(&d.alignment, p + 24, 4);
    std::memcpy(&d.flags, p + 28, 4);
    std::memcpy(&d.grow_chunk, p + 32, 8);
    std::memcpy(&d.capacity, p + 40, 8);
    std::memcpy(&d.count, p + 48, 8);
    return desc_is_plausible(d);
}

// The table's descriptor and row stride, and where its rows start once `cursor` is aligned.
bool open_table(Walk& w, std::size_t desc_at, const TableShape& shape, std::size_t& cursor, RadTableDesc& d, u64& stride) {
    if (!read_desc(w, desc_at, d)) return false;
    stride = 0;
    if (d.count == 0) return true;
    if (!entry_size_of(d, stride) || stride == 0) return false;
    for (const NestedSlot& slot : shape.nested) {
        if (slot.offset + kDescSize > stride) return false;
    }
    if (d.alignment > kRowAlign || stride % kRowAlign != 0) w.movable = false;
    cursor = align_up(cursor, payload_align(d, kRowAlign));
    return cursor <= w.bytes.size() && d.count <= (w.bytes.size() - cursor) / stride;
}

// Advances `cursor` past one nested table: its rows, then element-major each row's own nested tables.
bool skip_table(Walk& w, std::size_t desc_at, const TableShape& shape, std::size_t& cursor) {
    RadTableDesc d;
    u64          stride = 0;
    if (!open_table(w, desc_at, shape, cursor, d, stride)) return false;
    const std::size_t rows_at = cursor;
    cursor += d.count * stride;
    for (u64 i = 0; i < d.count; ++i) {
        for (const NestedSlot& slot : shape.nested) {
            if (!skip_table(w, rows_at + i * stride + slot.offset, *slot.element, cursor)) return false;
        }
    }
    return true;
}

std::string hex64(u64 v) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%016llX", static_cast<unsigned long long>(v));
    return text;
}

std::optional<std::vector<u64>> owners_of(const WrittenCr& file) {
    if (const registry::CrLayout* layout = registry::cr_layout_for_type(file.type)) {
        if (Result<CrTable> table = decode_cr_table(*layout, file.bytes); table.has_value()) {
            std::vector<u64> owners;
            owners.reserve(table.value().records.size());
            for (const ComponentRecord& r : table.value().records) owners.push_back(static_cast<u64>(r.owner));
            return owners;
        }
    }
    return carried_cr_owners(file.type_name, file.bytes);
}

}  // namespace

std::optional<CrRecordSpans> decode_record_spans(std::string_view type_name, std::span<const u8> bytes) {
    const TableShape& shape = shape_of(type_name);
    Walk              w{bytes};
    RadTableDesc      d;
    u64               stride = 0;
    std::size_t       cursor = kDescSize;
    if (!open_table(w, 0, shape, cursor, d, stride)) return std::nullopt;
    if (d.count != 0 && stride < kOwnerOffset + 8) return std::nullopt;

    CrRecordSpans out;
    out.rows_at = static_cast<u32>(cursor);
    out.owners.reserve(d.count);
    out.rows.reserve(d.count);
    out.nested.reserve(d.count);
    cursor += d.count * stride;
    for (u64 i = 0; i < d.count; ++i) {
        const std::size_t row = out.rows_at + i * stride;
        u64               owner{};
        std::memcpy(&owner, bytes.data() + row + kOwnerOffset, 8);
        out.owners.push_back(owner);
        out.rows.emplace_back(static_cast<u32>(row), static_cast<u32>(row + stride));
        const std::size_t nested_at = cursor;
        if (shape.opaque_single_record) {
            if (d.count != 1) return std::nullopt;
            cursor = bytes.size();
        }
        for (const NestedSlot& slot : shape.nested) {
            if (!skip_table(w, row + slot.offset, *slot.element, cursor)) return std::nullopt;
        }
        out.nested.emplace_back(static_cast<u32>(nested_at), static_cast<u32>(cursor));
    }
    if (cursor != bytes.size()) return std::nullopt;
    out.movable = w.movable && out.rows_at == kDescSize;
    return out;
}

PrunedCr assemble_pruned(std::span<const u8> bytes, const CrRecordSpans& spans, const std::vector<bool>& kept) {
    PrunedCr out;
    out.bytes.reserve(bytes.size());
    const auto append = [&](u32 begin, u32 end) {
        if (begin == end) return;
        out.moved.push_back({begin, end - begin, static_cast<u32>(out.bytes.size())});
        out.bytes.insert(out.bytes.end(), bytes.begin() + begin, bytes.begin() + end);
    };
    append(0, spans.rows_at);
    for (std::size_t i = 0; i < spans.rows.size(); ++i) {
        if (kept[i]) append(spans.rows[i].first, spans.rows[i].second);
    }
    for (std::size_t i = 0; i < spans.nested.size(); ++i) {
        if (kept[i]) append(spans.nested[i].first, spans.nested[i].second);
    }
    out.kept = static_cast<std::size_t>(std::count(kept.begin(), kept.end(), true));
    out.removed = kept.size() - out.kept;
    const u64 count = out.kept;
    std::memcpy(out.bytes.data() + kCountOffset, &count, 8);
    return out;
}

std::optional<std::vector<u64>> carried_cr_owners(std::string_view type_name, std::span<const u8> bytes) {
    std::optional<CrRecordSpans> spans = decode_record_spans(type_name, bytes);
    if (!spans) return std::nullopt;
    return std::move(spans->owners);
}

std::optional<u32> moved_offset(std::span<const MovedSpan> moved, u32 from) {
    for (const MovedSpan& m : moved) {
        if (from >= m.from && from - m.from < m.size) return m.to + (from - m.from);
    }
    return std::nullopt;
}

std::vector<u32> moved_offsets(std::span<const MovedSpan> moved, u32 from) {
    std::vector<u32> out;
    for (const MovedSpan& m : moved) {
        if (from >= m.from && from - m.from < m.size) out.push_back(m.to + (from - m.from));
    }
    return out;
}

std::optional<PrunedCr> reshape_carried_cr(std::string_view type_name, std::span<const u8> bytes,
                                           const std::function<bool(u64)>& keep, std::span<const CarriedCopy> copies) {
    std::optional<CrRecordSpans> spans = decode_record_spans(type_name, bytes);
    if (!spans || !spans->movable) return std::nullopt;
    struct Emitted {
        std::size_t record;
        u64         owner;
    };
    std::vector<Emitted> emitted;
    for (std::size_t i = 0; i < spans->owners.size(); ++i)
        if (keep(spans->owners[i])) emitted.push_back({i, spans->owners[i]});
    const std::size_t kept = emitted.size();
    for (std::size_t i = 0; i < spans->owners.size(); ++i)
        for (const CarriedCopy& c : copies)
            if (c.source == spans->owners[i]) emitted.push_back({i, c.copy});

    PrunedCr out;
    out.bytes.reserve(bytes.size() + (emitted.size() - kept) * 128);
    const auto append = [&](std::pair<u32, u32> span, std::optional<u64> source, u64 owner) {
        if (span.first == span.second) return;
        const u32 to = static_cast<u32>(out.bytes.size());
        out.moved.push_back({span.first, span.second - span.first, to});
        out.bytes.insert(out.bytes.end(), bytes.begin() + span.first, bytes.begin() + span.second);
        if (!source) return;
        for (u32 at = to; at + 8 <= out.bytes.size(); at += 8) {
            u64 word{};
            std::memcpy(&word, out.bytes.data() + at, 8);
            if (word == *source) std::memcpy(out.bytes.data() + at, &owner, 8);
        }
    };
    const auto source_of = [&](const Emitted& e) { return e.owner == spans->owners[e.record] ? std::nullopt : std::optional<u64>(spans->owners[e.record]); };
    append({0, spans->rows_at}, std::nullopt, 0);
    for (const Emitted& e : emitted) append(spans->rows[e.record], source_of(e), e.owner);
    for (const Emitted& e : emitted) append(spans->nested[e.record], source_of(e), e.owner);

    const u64 count = emitted.size();
    u64 size{}, capacity{};
    std::memcpy(&size, out.bytes.data() + 8, 8);
    std::memcpy(&capacity, out.bytes.data() + 40, 8);
    if (count > capacity) {
        const u64 stride = spans->rows.empty() ? 0 : spans->rows.front().second - spans->rows.front().first;
        size = count * stride;
        capacity = count;
        std::memcpy(out.bytes.data() + 8, &size, 8);
        std::memcpy(out.bytes.data() + 40, &capacity, 8);
    }
    std::memcpy(out.bytes.data() + kCountOffset, &count, 8);
    out.kept = kept;
    out.removed = spans->owners.size() - kept;
    out.copied = emitted.size() - kept;

    const std::optional<CrRecordSpans> again = decode_record_spans(type_name, out.bytes);
    if (!again || again->owners.size() != emitted.size()) return std::nullopt;
    // A moved nested table whose alignment padding changed would decode with other bounds.
    const auto length = [](std::pair<u32, u32> span) { return span.second - span.first; };
    for (std::size_t i = 0; i < emitted.size(); ++i)
        if (again->owners[i] != emitted[i].owner || length(again->rows[i]) != length(spans->rows[emitted[i].record])
            || length(again->nested[i]) != length(spans->nested[emitted[i].record]))
            return std::nullopt;
    return out;
}

bool carried_cr_round_trips(std::string_view type_name, std::span<const u8> bytes) {
    std::optional<CrRecordSpans> spans = decode_record_spans(type_name, bytes);
    if (!spans) return false;
    const PrunedCr again = assemble_pruned(bytes, *spans, std::vector<bool>(spans->owners.size(), true));
    return again.removed == 0 && std::ranges::equal(again.bytes, bytes);
}

std::string friendly_cr_name(std::string_view type_name) {
    std::string_view core = type_name;
    if (core.ends_with("Win10")) core.remove_suffix(5);
    if (core.ends_with("CR")) core.remove_suffix(2);
    if (core.starts_with("CR15") || core.starts_with("CR14")) {
        core.remove_prefix(4);
    } else if (core.size() > 1 && core[0] == 'C' && core[1] >= 'A' && core[1] <= 'Z') {
        core.remove_prefix(1);
    }
    std::string out;
    for (std::size_t i = 0; i < core.size(); ++i) {
        const bool upper = core[i] >= 'A' && core[i] <= 'Z';
        const bool after_lower = i > 0 && core[i - 1] >= 'a' && core[i - 1] <= 'z';
        if (upper && after_lower) out += ' ';
        out += core[i];
    }
    return out.empty() ? std::string(type_name) : out;
}

std::vector<Diagnostic> check_component_owners(std::span<const WrittenCr> files, std::span<const u8> actor_table,
                                               std::size_t deleted_actors) {
    std::vector<Diagnostic> out;
    Result<ActorTable> actors = decode_actor_table(actor_table);
    if (!actors.has_value()) {
        out.push_back({Severity::Blocking, "EXP.CR.NO_ACTORS",
                       "The export could not read the map's own object list back, so it cannot confirm that every "
                       "component belongs to an object in the map.",
                       "CActorDataResourceWin10", {}});
        return out;
    }
    std::vector<u64> nodeids;
    nodeids.reserve(actors.value().rows.size());
    for (const ActorRow& row : actors.value().rows) nodeids.push_back(static_cast<u64>(row.nodeid));
    std::sort(nodeids.begin(), nodeids.end());

    for (const WrittenCr& file : files) {
        const std::string name = file.type_name.empty() ? hex64(static_cast<u64>(file.type)) : file.type_name;
        const std::optional<std::vector<u64>> owners = owners_of(file);
        if (!owners && deleted_actors > 0) {
            out.push_back({Severity::Blocking, "EXP.CR.UNCHECKED",
                           "The game may refuse to load this map: " + std::to_string(deleted_actors)
                               + " objects of the original level were deleted, and the export cannot read which objects own the "
                               + friendly_cr_name(name) + " components (" + name
                               + "), so it cannot remove the ones that belonged to a deleted object. The game stops loading a "
                                 "level when any component belongs to a missing object. Undo the deletions to export this map.",
                           name, {}});
            continue;
        }
        if (!owners) {
            out.push_back({Severity::Warning, "EXP.CR.UNCHECKED",
                           "The export could not read which objects own the " + friendly_cr_name(name) + " components ("
                               + name + "), so it cannot confirm that the game will load this map.",
                           name, {}});
            continue;
        }
        std::size_t missing = 0;
        u64         first = 0;
        for (u64 owner : *owners) {
            if (std::binary_search(nodeids.begin(), nodeids.end(), owner)) continue;
            if (missing++ == 0) first = owner;
        }
        if (missing == 0) continue;
        out.push_back({Severity::Blocking, "EXP.CR.ORPHAN_OWNER",
                       "The game would refuse to load this map: " + std::to_string(missing) + " of its "
                           + std::to_string(owners->size()) + " " + friendly_cr_name(name) + " components (" + name
                           + ") belong to an object that is not in the map (the first is object " + hex64(first)
                           + "). The game stops loading a level when any component belongs to a missing object.",
                       name, {}});
    }
    return out;
}

std::span<const RecordDependency> record_dependencies() noexcept {
    static constexpr RecordDependency kDependencies[] = {
        {"COcclusionCullCRWin10", "CBoundingSphereCRWin10", "CLevelAABBCRWin10", "cocclusioncullcs.cpp:101"},
    };
    return kDependencies;
}

namespace {

struct Pairing {
    std::vector<ComponentRecord> dependents;
    std::vector<bool>            paired;   // per dependent, in file order
};

// Whether each `dep.dependent` record in `files` has its partner on its actor; nullopt when a table
// involved does not decode (check_component_owners reports it).
std::optional<Pairing> pairing_of(std::span<const WrittenCr> files, const RecordDependency& dep) {
    const auto records_of = [&](std::string_view type_name) -> std::optional<std::vector<ComponentRecord>> {
        for (const WrittenCr& file : files) {
            if (file.type_name != type_name) continue;
            const registry::CrLayout* layout = registry::cr_layout_for_type(file.type);
            if (layout == nullptr) return std::nullopt;
            Result<CrTable> table = decode_cr_table(*layout, file.bytes);
            if (!table.has_value()) return std::nullopt;
            return std::move(table.value().records);
        }
        return std::vector<ComponentRecord>{};
    };
    const auto own_name = [](std::string_view type_name) -> u64 {
        for (const ComponentSpaceKey& k : component_space_keys())
            if (k.type_name == type_name) return k.key;
        return 0;
    };
    std::optional<std::vector<ComponentRecord>> dependents = records_of(dep.dependent);
    if (!dependents) return std::nullopt;
    const u64 dependent_own = own_name(dep.dependent);
    std::vector<std::pair<u64, u64>> held;   // (owner, partner name), sorted; a partner under its own name also as 0
    for (std::string_view partner : {dep.required, dep.alternative}) {
        if (partner.empty()) continue;
        const std::optional<std::vector<ComponentRecord>> partners = records_of(partner);
        if (!partners) return std::nullopt;
        const u64 partner_own = own_name(partner);
        for (const ComponentRecord& r : *partners) {
            const u64 name = static_cast<u64>(r.instance_name);
            held.emplace_back(static_cast<u64>(r.owner), name);
            if (partner_own != 0 && name == partner_own) held.emplace_back(static_cast<u64>(r.owner), 0);
        }
    }
    std::sort(held.begin(), held.end());
    const auto holds = [&](u64 owner, u64 name) { return std::binary_search(held.begin(), held.end(), std::pair{owner, name}); };
    Pairing out;
    out.paired.reserve(dependents->size());
    for (const ComponentRecord& r : *dependents) {
        const u64 owner = static_cast<u64>(r.owner);
        const u64 name  = static_cast<u64>(r.instance_name);
        out.paired.push_back(holds(owner, name) || (dependent_own != 0 && name == dependent_own && holds(owner, 0)));
    }
    out.dependents = std::move(*dependents);
    return out;
}

}  // namespace

std::vector<Diagnostic> check_component_dependencies(std::span<const WrittenCr> files) {
    std::vector<Diagnostic> out;
    for (const RecordDependency& dep : record_dependencies()) {
        const std::optional<Pairing> pairing = pairing_of(files, dep);
        if (!pairing || pairing->dependents.empty()) continue;
        std::size_t missing = 0;
        const ComponentRecord* first = nullptr;
        for (std::size_t i = 0; i < pairing->dependents.size(); ++i) {
            if (pairing->paired[i]) continue;
            if (missing++ == 0) first = &pairing->dependents[i];
        }
        if (missing == 0) continue;
        out.push_back({Severity::Blocking, "EXP.CR.UNPAIRED",
                       "The game would refuse to load this map: " + std::to_string(missing) + " " + friendly_cr_name(dep.dependent)
                           + " component(s) have no " + friendly_cr_name(dep.required)
                           + (dep.alternative.empty() ? std::string() : " or " + friendly_cr_name(dep.alternative))
                           + " on the same object to pair with (the first is "
                           + friendly_cr_name(dep.dependent) + " " + hex64(static_cast<u64>(first->instance_name)) + " on object "
                           + hex64(static_cast<u64>(first->owner)) + "). The engine looks it up under the same name, or under its own name when both carry theirs (" + std::string(dep.evidence)
                           + "). Select the object and use Make it move, Allow scripts to move it (prefab.apply movable) to rebuild a moving model's set, or undo "
                             "the edit that left it.",
                       std::string(dep.dependent), {}});
    }
    return out;
}

std::vector<Diagnostic> check_component_space(std::span<const u8> space_bytes, std::span<const WrittenCr> files) {
    std::vector<Diagnostic> out;
    const Result<ComponentSpace> space = decode_component_space(space_bytes);
    if (!space.has_value()) {
        out.push_back({Severity::Blocking, "EXP.CS.UNREADABLE",
                       "The written component space does not decode, so the tables it declares cannot be checked.",
                       "CComponentSpaceResourceWin10", {}});
        return out;
    }
    std::unordered_set<u64> shipped;
    for (const WrittenCr& f : files) shipped.insert(static_cast<u64>(f.type));
    std::unordered_set<u64> declared;
    for (const Symbol64 entry : space.value().systems) {
        const u64 key = static_cast<u64>(entry);
        declared.insert(key);
        const auto known = std::find_if(component_space_keys().begin(), component_space_keys().end(),
                                        [&](const ComponentSpaceKey& k) { return k.key == key; });
        if (known != component_space_keys().end() && shipped.contains(known->system)) continue;
        char hex[24];
        std::snprintf(hex, sizeof hex, "%016llX", static_cast<unsigned long long>(key));
        const std::string type = known != component_space_keys().end() ? std::string(known->type_name)
                                                                        : "the table with key " + std::string(hex);
        out.push_back({Severity::Blocking, "EXP.CS.UNBACKED",
                       "The level declares " + type + " but the export does not ship it, so the game would stop "
                       "loading the level with \"Cannot find resource\" for it.",
                       type, {}});
    }
    for (const WrittenCr& f : files) {
        if (!f.type_name.ends_with("CRWin10")) continue;
        const ComponentSpaceKey* key = component_space_key(static_cast<CsNameHash>(static_cast<u64>(f.type)));
        if (key != nullptr && declared.contains(key->key)) continue;
        out.push_back({Severity::Blocking, "EXP.CS.UNDECLARED",
                       "The export ships " + f.type_name + " but the level's component space does not declare it, "
                       "so the game never creates that system.",
                       f.type_name, {}});
    }
    for (const SystemRequirement& r : system_requirements()) {
        if (!declared.contains(r.dependent) || declared.contains(r.required)) continue;
        const std::string required(r.required_name);
        out.push_back({Severity::Blocking, "EXP.CS.UNMET_REQUIREMENT",
                       "The level declares " + std::string(r.dependent_name) + ", which needs " + required
                           + " when it starts, but does not declare " + required + ", so the game would stop loading the "
                           "level with \"" + required + " not found in gamespace\".",
                       required, {}});
    }
    return out;
}

namespace {

bool missing_actor_fails(std::string_view type_name) {
    return std::ranges::find(kConnectedActorTables, type_name) != std::end(kConnectedActorTables);
}

}  // namespace

std::vector<Diagnostic> check_deleted_actor_references(std::span<const WrittenCr> files, std::span<const u64> deleted) {
    std::vector<Diagnostic> out;
    if (deleted.empty()) return out;
    for (const WrittenCr& f : files) {
        std::size_t hits = 0;
        u64         first = 0;
        for (std::size_t at = 0; at + 8 <= f.bytes.size(); at += 8) {
            u64 word;
            std::memcpy(&word, f.bytes.data() + at, 8);
            if (!std::binary_search(deleted.begin(), deleted.end(), word)) continue;
            if (hits++ == 0) first = word;
        }
        if (hits == 0) continue;
        char hex[24];
        std::snprintf(hex, sizeof hex, "%016llX", static_cast<unsigned long long>(first));
        const bool fails = missing_actor_fails(f.type_name);
        out.push_back({fails ? Severity::Blocking : Severity::Warning,
                       fails ? "EXP.REF.DELETED_ACTOR" : "EXP.REF.DELETED_ACTOR_LOGGED",
                       f.type_name + " names " + std::to_string(hits) + " deleted actor reference(s), first "
                           + hex + (fails ? "; the game fails that component (\"Could not find connected actor\")."
                                          : "; the game logs each one as missing."),
                       f.type_name, {}});
    }
    return out;
}

namespace {

bool names_any(std::span<const u8> bytes, std::pair<u32, u32> span, u64 owner, std::span<const u64> sorted) {
    for (u32 at = (span.first + 7u) & ~7u; at + 8 <= span.second && at + 8 <= bytes.size(); at += 8) {
        u64 word;
        std::memcpy(&word, bytes.data() + at, 8);
        if (word != owner && std::binary_search(sorted.begin(), sorted.end(), word)) return true;
    }
    return false;
}

// Replaces `file`'s bytes with only the `kept` records, once the result reads back with that many.
bool prune_in_place(HealableCr& file, const CrRecordSpans& spans, const std::vector<bool>& kept) {
    PrunedCr pruned = assemble_pruned(*file.bytes, spans, kept);
    const std::optional<CrRecordSpans> again = decode_record_spans(file.type_name, pruned.bytes);
    if (!again || again->owners.size() != pruned.kept) return false;
    *file.bytes = std::move(pruned.bytes);
    file.prunes.push_back(std::move(pruned.moved));
    return true;
}

std::string components_of(std::size_t n, const std::string& type_name) {
    return std::to_string(n) + " " + friendly_cr_name(type_name) + " component" + (n == 1 ? "" : "s") + " (" + type_name + ")";
}

}  // namespace

std::vector<Diagnostic> heal_written_records(std::span<HealableCr> files, std::span<const u64> actors,
                                             std::span<const u64> deleted, bool drop_unpaired) {
    std::vector<Diagnostic> out;
    if (perf::mutant("export-no-heal")) return out;
    for (HealableCr& file : files) {
        const std::optional<CrRecordSpans> spans = decode_record_spans(file.type_name, *file.bytes);
        if (!spans || !spans->movable) continue;
        std::vector<u8>& bytes = *file.bytes;
        const bool connected = missing_actor_fails(file.type_name);
        std::vector<bool> kept(spans->owners.size(), true);
        std::size_t orphans = 0, pages = 0;
        for (std::size_t i = 0; i < kept.size(); ++i) {
            const u64 owner = spans->owners[i];
            if (!std::binary_search(actors.begin(), actors.end(), owner)) {
                kept[i] = false;
                ++orphans;
            } else if (connected) {
                if (names_any(bytes, spans->rows[i], owner, deleted) || names_any(bytes, spans->nested[i], owner, deleted)) {
                    kept[i] = false;
                    ++pages;
                }
            }
        }
        if (orphans + pages == 0 || !prune_in_place(file, *spans, kept)) continue;
        if (orphans != 0) {
            out.push_back({Severity::Info, "EXP.CR.ORPHAN_DROPPED",
                           components_of(orphans, file.type_name)
                               + " belonged to an object that is not in the map; the export left them out, since the game "
                                 "cannot load a component without its object.",
                           file.type_name, {}});
        }
        if (pages != 0) {
            out.push_back({Severity::Info, "EXP.REF.DELETED_ACTOR_DROPPED",
                           components_of(pages, file.type_name)
                               + " showed an object you deleted; the export left them out, since the game cannot set up "
                                 "such a page without that object.",
                           file.type_name, {}});
        }
    }
    if (!drop_unpaired) return out;
    for (const RecordDependency& dep : record_dependencies()) {
        const auto target = std::ranges::find(files, dep.dependent, &HealableCr::type_name);
        if (target == files.end()) continue;
        std::vector<WrittenCr> views;
        views.reserve(files.size());
        for (const HealableCr& f : files) views.push_back({f.type, f.type_name, *f.bytes});
        const std::optional<Pairing> pairing = pairing_of(views, dep);
        if (!pairing) continue;
        const std::size_t unpaired = static_cast<std::size_t>(std::ranges::count(pairing->paired, false));
        if (unpaired == 0) continue;
        const std::optional<CrRecordSpans> spans = decode_record_spans(target->type_name, *target->bytes);
        if (!spans || !spans->movable || spans->owners.size() != pairing->paired.size()) continue;
        if (!prune_in_place(*target, *spans, pairing->paired)) continue;
        out.push_back({Severity::Info, "EXP.CR.UNPAIRED_DROPPED",
                       components_of(unpaired, target->type_name) + " had no " + friendly_cr_name(dep.required)
                           + (dep.alternative.empty() ? std::string() : " or " + friendly_cr_name(dep.alternative))
                           + " on the same object to pair with; the export left them out, so those objects are drawn "
                             "without occlusion culling.",
                       target->type_name, {}});
    }
    return out;
}

void collect_record_references(std::string_view type_name, std::span<const u8> bytes,
                               std::unordered_map<u64, std::vector<u64>>& by_owner) {
    const std::optional<CrRecordSpans> spans = decode_record_spans(type_name, bytes);
    if (!spans) return;
    for (std::size_t i = 0; i < spans->owners.size(); ++i) {
        const u64 owner = spans->owners[i];
        std::vector<u64>& refs = by_owner[owner];
        for (const std::vector<std::pair<u32, u32>>* list : {&spans->rows, &spans->nested}) {
            if (i >= list->size()) continue;
            const auto [begin, end] = (*list)[i];
            for (u32 at = (begin + 7u) & ~7u; at + 8 <= end && at + 8 <= bytes.size(); at += 8) {
                u64 word;
                std::memcpy(&word, bytes.data() + at, 8);
                if (word != owner) refs.push_back(word);
            }
        }
    }
}

}  // namespace echo::codecs
