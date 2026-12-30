#include <echo/codecs/tables.hpp>

#include <codec_bytes/rad_table.hpp>

#include <algorithm>
#include <cstring>
#include <string>

namespace echo::codecs {
namespace {

using codec_bytes::align_up;
using codec_bytes::ByteReader;
using codec_bytes::ByteWriter;
using codec_bytes::desc_is_plausible;
using codec_bytes::entry_size_of;
using codec_bytes::payload_align;
using codec_bytes::RadTableDesc;

// The 13 descriptor offsets of CActorDataResource's 784-byte header, in header order. Recovered by
// scanning every 8-aligned window for a descriptor-shaped 56 bytes; exactly 13 hit, and the stream
// walk they imply closes on 32/32 stock files with two alignment pads.
constexpr u32 kActorDescOffsets[] = {0,   64,  128, 184, 240, 296, 352,
                                     408, 464, 528, 592, 656, 720};
constexpr u32 kActorScalar56 = 56;
constexpr u32 kActorScalar120 = 120;
constexpr u32 kActorBitCountOffsets[] = {520, 584, 648, 712, 776};
constexpr u32 kActorHeaderSize = 784;

// slot index -> (element size, element alignment). Slot 1's elements carry a nested descriptor.
struct ActorSlotShape {
    u32 elem_size;
    u32 elem_align;
};
constexpr ActorSlotShape kActorSlotShapes[] = {
    {16, 8},  // headers: {nodeid, actor_index}
    {64, 8},  // prefabgroups: {prefabid, CTable<u16>}
    {8, 8},   // nodeids
    {8, 8},   // names
    {8, 8},   // prefabids
    {48, 4},  // transforms: quat + pos + scale + 2 pad words; C3Vector's floor is 4, not 8
    {2, 2},   // numpooled
    {2, 2},   // parents
    {8, 8}, {8, 8}, {8, 8}, {8, 8}, {8, 8},  // five bitfield word arrays
};
constexpr std::size_t kActorSlotCount = std::size(kActorDescOffsets);
constexpr std::size_t kFirstBitSlot = 8;

Diagnostic blocking(const char* type_name, const char* code, std::string message) {
    return {Severity::Blocking, code, std::move(message), type_name, {}};
}

TableSlotMeta meta_of(const RadTableDesc& d) {
    return {d.capacity, d.grow_chunk, d.alignment, d.flags};
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// CActorDataResource
// ─────────────────────────────────────────────────────────────────────────────
Result<ActorTable> decode_actor_table(std::span<const u8> bytes) {
    std::vector<Diagnostic> diags;
    const auto fail = [&](const char* code, std::string message) {
        diags.push_back(blocking("CActorDataResourceWin10", code, std::move(message)));
        return Result<ActorTable>(std::move(diags));
    };
    if (bytes.size() < kActorHeaderSize) return fail("FMT.ACTOR.SHORT", "shorter than the header");

    ByteReader head(bytes);
    std::vector<RadTableDesc> descs;
    for (u32 offset : kActorDescOffsets) {
        head.seek(offset);
        descs.push_back(codec_bytes::read_desc(head));
    }
    if (head.failed()) return fail("FMT.ACTOR.HEADER", head.error());
    for (std::size_t i = 0; i < descs.size(); ++i) {
        if (!desc_is_plausible(descs[i])) {
            return fail("FMT.ACTOR.DESC", "descriptor " + std::to_string(i) + " is not a RadTableDesc");
        }
        u64 entry = 0;
        if (descs[i].capacity != 0 && entry_size_of(descs[i], entry)
            && entry != kActorSlotShapes[i].elem_size) {
            return fail("FMT.ACTOR.STRIDE", "descriptor " + std::to_string(i) + " has stride "
                                                + std::to_string(entry));
        }
    }

    const u64 actor_count = descs[2].count;
    for (std::size_t i = 3; i < 8; ++i) {
        if (descs[i].count != actor_count) {
            return fail("FMT.ACTOR.COUNT", "the per-actor columns disagree about the actor count");
        }
    }

    ActorTable table;
    for (const RadTableDesc& d : descs) table.header_slots.push_back(meta_of(d));
    head.seek(kActorScalar56);
    table.scalar56 = head.u64();
    head.seek(kActorScalar120);
    table.scalar120 = head.u64();

    // The stream walk. Padding is emitted only where the alignment rule demands it, so a wrong
    // alignment lands short of EOF rather than producing a plausible-looking model.
    std::size_t cursor = kActorHeaderSize;
    std::vector<std::size_t> payload_at(kActorSlotCount, 0);
    std::vector<std::size_t> group_index_at;
    std::vector<u64> group_counts;

    const auto take = [&](u64 count, u32 elem, u32 align, const RadTableDesc* d) -> bool {
        const std::size_t floor = d != nullptr ? payload_align(*d, align) : (count == 0 ? 1 : align);
        const std::size_t start = align_up(cursor, floor);
        for (std::size_t at = cursor; at < start; ++at) {
            if (bytes[at] != 0) return false;
        }
        cursor = start + static_cast<std::size_t>(count) * elem;
        return cursor <= bytes.size();
    };

    for (std::size_t i = 0; i < kActorSlotCount; ++i) {
        if (!take(descs[i].count, kActorSlotShapes[i].elem_size, kActorSlotShapes[i].elem_align,
                  &descs[i])) {
            return fail("FMT.ACTOR.OVERRUN", "slot " + std::to_string(i) + " runs past the file");
        }
        payload_at[i] = cursor - static_cast<std::size_t>(descs[i].count) * kActorSlotShapes[i].elem_size;
        if (i != 1) continue;
        // The prefab groups' inline u16 index arrays follow the group array, ELEMENT-MAJOR.
        for (u64 g = 0; g < descs[1].count; ++g) {
            ByteReader group(bytes);
            group.seek(payload_at[1] + static_cast<std::size_t>(g) * 64 + 8);
            const RadTableDesc inner = codec_bytes::read_desc(group);
            if (group.failed() || !desc_is_plausible(inner)) {
                return fail("FMT.ACTOR.GROUPDESC", "prefab group " + std::to_string(g)
                                                       + " has no valid inline descriptor");
            }
            if (g == 0) {
                table.group_template = meta_of(inner);
                table.group_template.capacity = 0;   // capacity is per group; the template carries the rest
            } else if (inner.grow_chunk != table.group_template.grow_chunk
                       || inner.alignment != table.group_template.alignment
                       || inner.flags != table.group_template.flags) {
                return fail("FMT.ACTOR.GROUPDESC", "prefab group " + std::to_string(g)
                                                       + " uses a different descriptor shape");
            }
            if (inner.capacity != inner.count) {
                return fail("FMT.ACTOR.GROUPCAP", "prefab group " + std::to_string(g)
                                                      + " has capacity != count, which the derived "
                                                        "emitter cannot reproduce");
            }
            group_counts.push_back(inner.count);
            if (!take(inner.count, 2, 2, &inner)) {
                return fail("FMT.ACTOR.OVERRUN", "prefab group indices run past the file");
            }
            group_index_at.push_back(cursor - static_cast<std::size_t>(inner.count) * 2);
        }
    }
    if (cursor != bytes.size()) {
        return fail("FMT.ACTOR.CLOSURE", "the stream walk ended at " + std::to_string(cursor)
                                             + " but the file is " + std::to_string(bytes.size()));
    }

    for (std::size_t i = 0; i < 5; ++i) {
        ByteReader scalar(bytes);
        scalar.seek(kActorBitCountOffsets[i]);
        if (scalar.u64() != actor_count) {
            return fail("FMT.ACTOR.BITCOUNT", "bitfield " + std::to_string(i)
                                                  + "'s bit_count is not the actor count");
        }
        if (descs[kFirstBitSlot + i].count != (actor_count + 63) / 64) {
            return fail("FMT.ACTOR.BITWORDS", "bitfield " + std::to_string(i)
                                                  + " is not ceil(actor_count / 64) words");
        }
    }

    ByteReader r(bytes);
    table.rows.resize(static_cast<std::size_t>(actor_count));
    for (u64 i = 0; i < actor_count; ++i) {
        ActorRow& row = table.rows[static_cast<std::size_t>(i)];
        r.seek(payload_at[2] + static_cast<std::size_t>(i) * 8);
        row.nodeid = static_cast<Symbol64>(r.u64());
        r.seek(payload_at[3] + static_cast<std::size_t>(i) * 8);
        row.name = static_cast<Symbol64>(r.u64());
        r.seek(payload_at[4] + static_cast<std::size_t>(i) * 8);
        row.prefabid = static_cast<Symbol64>(r.u64());
        r.seek(payload_at[5] + static_cast<std::size_t>(i) * 48);
        row.rot = {r.f32(), r.f32(), r.f32(), r.f32()};
        row.pos = {r.f32(), r.f32(), r.f32()};
        row.scale = {r.f32(), r.f32(), r.f32()};
        row.xf_pad0 = r.u32();
        row.xf_pad1 = r.u32();
        r.seek(payload_at[6] + static_cast<std::size_t>(i) * 2);
        row.numpooled = r.u16();
        r.seek(payload_at[7] + static_cast<std::size_t>(i) * 2);
        row.parent = r.u16();
        for (std::size_t b = 0; b < 5; ++b) {
            r.seek(payload_at[kFirstBitSlot + b] + static_cast<std::size_t>(i / 64) * 8);
            row.bits[b] = ((r.u64() >> (i % 64)) & 1u) != 0;
        }
    }
    if (r.failed()) return fail("FMT.ACTOR.READ", r.error());

    // The prefab groups are the inverted index of `prefabids`. They are DERIVED on author, so what
    // the decoder does with them is check that derivation against the file — a mismatch means our
    // rule is wrong, and it must not be discovered later as a byte diff.
    {
        std::vector<std::pair<Symbol64, std::vector<u16>>> derived;
        for (std::size_t i = 0; i < table.rows.size(); ++i) {
            const Symbol64 prefab = table.rows[i].prefabid;
            if (static_cast<u64>(prefab) == kUnsetSymbol) continue;
            auto it = std::find_if(derived.begin(), derived.end(),
                                   [&](const auto& e) { return e.first == prefab; });
            if (it == derived.end()) {
                derived.push_back({prefab, {static_cast<u16>(i)}});
            } else {
                it->second.push_back(static_cast<u16>(i));
            }
        }
        std::stable_sort(derived.begin(), derived.end(), [](const auto& a, const auto& b) {
            return signed64_less(static_cast<u64>(a.first), static_cast<u64>(b.first));
        });
        if (derived.size() != descs[1].count) {
            return fail("FMT.ACTOR.PREFAB", "the prefab-group derivation yields "
                                                + std::to_string(derived.size()) + " groups, the file has "
                                                + std::to_string(descs[1].count));
        }
        for (std::size_t g = 0; g < derived.size(); ++g) {
            ByteReader group(bytes);
            group.seek(payload_at[1] + g * 64);
            if (static_cast<Symbol64>(group.u64()) != derived[g].first
                || group_counts[g] != derived[g].second.size()) {
                return fail("FMT.ACTOR.PREFAB", "prefab group " + std::to_string(g)
                                                    + " does not match the derived group");
            }
            for (std::size_t k = 0; k < derived[g].second.size(); ++k) {
                group.seek(group_index_at[g] + k * 2);
                if (group.u16() != derived[g].second[k]) {
                    return fail("FMT.ACTOR.PREFAB", "prefab group " + std::to_string(g)
                                                        + "'s index list is not ascending-exhaustive");
                }
            }
        }
    }

    // The key array is `actor_count` self-entries plus aliases, merged and signed-sorted. Only the
    // aliases are content; the self-entries are derived from the rows.
    {
        std::vector<Symbol64> by_index;
        by_index.reserve(table.rows.size());
        for (const ActorRow& row : table.rows) by_index.push_back(row.nodeid);
        for (u64 i = 0; i < descs[0].count; ++i) {
            ByteReader key(bytes);
            key.seek(payload_at[0] + static_cast<std::size_t>(i) * 16);
            const auto nodeid = static_cast<Symbol64>(key.u64());
            const u64 index = key.u64();
            if (key.failed()) return fail("FMT.ACTOR.KEYS", key.error());
            if (index >= by_index.size()) {
                return fail("FMT.ACTOR.KEYS", "a key entry points outside the actor array");
            }
            if (by_index[static_cast<std::size_t>(index)] == nodeid) continue;
            table.aliases.push_back({nodeid, by_index[static_cast<std::size_t>(index)]});
        }
    }

    return Result<ActorTable>(std::move(table));
}

bool grow_actor_table_capacity(ActorTable& table, u64 actors) {
    if (table.header_slots.size() != kActorSlotCount) return false;
    std::vector<u64> counts(kActorSlotCount, 0);
    counts[0] = actors + table.aliases.size();
    for (std::size_t i = 2; i < kFirstBitSlot; ++i) counts[i] = actors;
    for (std::size_t i = kFirstBitSlot; i < kActorSlotCount; ++i) counts[i] = (actors + 63) / 64;
    bool grew = false;
    for (std::size_t i = 0; i < kActorSlotCount; ++i) {
        if (i == 1 || table.header_slots[i].capacity >= counts[i]) continue;
        table.header_slots[i].capacity = counts[i];
        grew = true;
    }
    return grew;
}

Result<std::vector<u8>> author_actor_table(const ActorTable& table) {
    std::vector<Diagnostic> diags;
    const auto fail = [&](const char* code, std::string message) {
        diags.push_back(blocking("CActorDataResourceWin10", code, std::move(message)));
        return Result<std::vector<u8>>(std::move(diags));
    };
    if (table.header_slots.size() != kActorSlotCount) {
        return fail("FMT.ACTOR.META", "the table carries metadata for a different header shape");
    }

    const u64 actor_count = table.rows.size();
    const u64 bit_words = (actor_count + 63) / 64;

    // Derived: the prefab groups, the key array, and the five bitfield word arrays.
    std::vector<std::pair<Symbol64, std::vector<u16>>> groups;
    for (std::size_t i = 0; i < table.rows.size(); ++i) {
        const Symbol64 prefab = table.rows[i].prefabid;
        if (static_cast<u64>(prefab) == kUnsetSymbol) continue;
        auto it = std::find_if(groups.begin(), groups.end(),
                               [&](const auto& e) { return e.first == prefab; });
        if (it == groups.end()) {
            groups.push_back({prefab, {static_cast<u16>(i)}});
        } else {
            it->second.push_back(static_cast<u16>(i));
        }
    }
    std::stable_sort(groups.begin(), groups.end(), [](const auto& a, const auto& b) {
        return signed64_less(static_cast<u64>(a.first), static_cast<u64>(b.first));
    });

    std::vector<std::pair<Symbol64, u64>> keys;
    keys.reserve(table.rows.size() + table.aliases.size());
    for (std::size_t i = 0; i < table.rows.size(); ++i) keys.push_back({table.rows[i].nodeid, i});
    for (const ActorAlias& alias : table.aliases) {
        const auto it = std::find_if(table.rows.begin(), table.rows.end(),
                                     [&](const ActorRow& row) { return row.nodeid == alias.target; });
        if (it == table.rows.end()) {
            return fail("FMT.ACTOR.ALIAS", "an actor alias names an actor this table does not hold");
        }
        keys.push_back({alias.alias, static_cast<u64>(it - table.rows.begin())});
    }
    // SR-SORT-SIGNED64: the engine's key array is sorted with SIGNED int64 comparison. An unsigned
    // sort puts the 0x8... half in the wrong place and the binary search fails silently.
    std::stable_sort(keys.begin(), keys.end(), [](const auto& a, const auto& b) {
        return signed64_less(static_cast<u64>(a.first), static_cast<u64>(b.first));
    });

    std::vector<u64> counts(kActorSlotCount, 0);
    counts[0] = keys.size();
    counts[1] = groups.size();
    for (std::size_t i = 2; i < 8; ++i) counts[i] = actor_count;
    for (std::size_t i = 0; i < 5; ++i) counts[kFirstBitSlot + i] = bit_words;

    // ★★★ GROWING A SLOT'S CAPACITY IS AN AUTHORING CAPABILITY, AND THIS IS ITS ONE RULE:
    //     `capacity = max(carried capacity, derived count)`.
    //
    //  ★ IT IS NOT A RETRACTION OF LAW D1. D1 exists because a count-DERIVED `size` closed 14/14
    //    CR15SyncGrabCRWin10 files and round-tripped 0 of them, on a type whose shipped capacity
    //    genuinely exceeds its count. The rule above never SHRINKS a carried capacity, so such a
    //    table still round-trips byte for byte; it only moves a slot the new content has overflowed,
    //    and only to the count.
    //
    //  ★★ THE VALUE IS MEASURED, NOT CHOSEN. On all 32 shipped CActorDataResourceWin10 files,
    //     capacity == count on 416 of 416 slots -- zero slack anywhere -- with grow_chunk 0,
    //     alignment 0 and flags 1 on 416/416. So `capacity = count` on a grown slot reproduces the
    //     invariant every shipped file of this type already holds, and on an UNMODIFIED level the
    //     max() is the identity and the bytes do not move. `tests/wave1_main.cpp` asserts that
    //     byte-identity over all 32 rather than asserting it here.
    //
    //  ★★★ [INFERRED FROM LOADER READING, NOT EXECUTED] -- this tag travels with the capability.
    //     `CBinaryStreamInspectorAttach::CPointerFixupInspector::InspectTable<CTable<T>>` reads
    //     `count`, consumes `stride * count` bytes, and then OVERWRITES `capacity` with `count`;
    //     the on-disk capacity and size are never used to size the read. Read in BOTH builds:
    //     libr15 (ARM64) for structure, and echovr.exe for the Windows one, with
    //     `CActorDataResource::Attach` requiring only that
    //     the TOTAL CONSUMED equal the stream length. The shipped corpus also carries capacity >
    //     count in three other types (CGMaterialResourceWin10 1,485 of 1,713 files,
    //     CStaticInstanceModelCRWin10 25/25, CInstanceModelCRWin10 17/17), so capacity == count is
    //     a property of THIS type's files and not an engine rule.
    //     ★ WHAT IS STILL OPEN: nobody has loaded a grown table IN THE ENGINE. This is a reading of
    //       the loader, not an executed test, and it is a named deferred in-engine check.
    std::vector<u8> header(kActorHeaderSize, 0);
    std::vector<u64> capacities(kActorSlotCount, 0);
    for (std::size_t i = 0; i < kActorSlotCount; ++i) {
        const TableSlotMeta& meta = table.header_slots[i];
        capacities[i] = meta.capacity < counts[i] ? counts[i] : meta.capacity;
        RadTableDesc d;
        d.size = static_cast<u64>(kActorSlotShapes[i].elem_size) * capacities[i];
        d.alignment = meta.alignment;
        d.flags = meta.flags;
        d.grow_chunk = meta.grow_chunk;
        d.capacity = capacities[i];
        d.count = counts[i];
        ByteWriter one;
        codec_bytes::write_desc(one, d);
        std::memcpy(header.data() + kActorDescOffsets[i], one.bytes().data(), 56);
    }
    std::memcpy(header.data() + kActorScalar56, &table.scalar56, 8);
    std::memcpy(header.data() + kActorScalar120, &table.scalar120, 8);
    for (u32 offset : kActorBitCountOffsets) std::memcpy(header.data() + offset, &actor_count, 8);

    ByteWriter out;
    out.raw(header);

    const auto align_slot = [&](std::size_t index, u64 count) {
        if (count == 0) return;
        const u32 declared = table.header_slots[index].alignment;
        const u32 floor = kActorSlotShapes[index].elem_align;
        out.align_to(declared > floor ? declared : floor);
    };

    align_slot(0, counts[0]);
    for (const auto& key : keys) {
        out.u64(static_cast<u64>(key.first));
        out.u64(key.second);
    }

    align_slot(1, counts[1]);
    for (const auto& group : groups) {
        out.u64(static_cast<u64>(group.first));
        RadTableDesc d;
        d.size = 2ull * group.second.size();
        d.alignment = table.group_template.alignment;
        d.flags = table.group_template.flags;
        d.grow_chunk = table.group_template.grow_chunk;
        d.capacity = group.second.size();
        d.count = group.second.size();
        codec_bytes::write_desc(out, d);
    }
    for (const auto& group : groups) {
        if (group.second.empty()) continue;
        out.align_to(table.group_template.alignment > 2 ? table.group_template.alignment : 2);
        for (u16 index : group.second) out.u16(index);
    }

    align_slot(2, actor_count);
    for (const ActorRow& row : table.rows) out.u64(static_cast<u64>(row.nodeid));
    align_slot(3, actor_count);
    for (const ActorRow& row : table.rows) out.u64(static_cast<u64>(row.name));
    align_slot(4, actor_count);
    for (const ActorRow& row : table.rows) out.u64(static_cast<u64>(row.prefabid));
    align_slot(5, actor_count);
    for (const ActorRow& row : table.rows) {
        out.f32(row.rot.x);
        out.f32(row.rot.y);
        out.f32(row.rot.z);
        out.f32(row.rot.w);
        out.f32(row.pos.x);
        out.f32(row.pos.y);
        out.f32(row.pos.z);
        out.f32(row.scale.x);
        out.f32(row.scale.y);
        out.f32(row.scale.z);
        out.u32(row.xf_pad0);
        out.u32(row.xf_pad1);
    }
    align_slot(6, actor_count);
    for (const ActorRow& row : table.rows) out.u16(static_cast<u16>(row.numpooled));
    align_slot(7, actor_count);
    for (const ActorRow& row : table.rows) out.u16(static_cast<u16>(row.parent));
    for (std::size_t b = 0; b < 5; ++b) {
        align_slot(kFirstBitSlot + b, bit_words);
        std::vector<u64> words(static_cast<std::size_t>(bit_words), 0);
        for (std::size_t i = 0; i < table.rows.size(); ++i) {
            if (table.rows[i].bits[b]) words[i / 64] |= (u64{1} << (i % 64));
        }
        for (u64 word : words) out.u64(word);
    }

    // ★★ THE ENGINE'S OWN ACCEPTANCE TEST, RE-DERIVED AND ASSERTED HERE. `CActorDataResource::Attach`
    //    does exactly one thing after walking the thirteen slots: it compares the bytes the walk
    //    consumed against the stream's length and raises
    //    "Attach size (%llu) doesn't match stream size (%llu)" when they differ. That is the whole
    //    contract, so the writer re-walks its own descriptors the way the inspector would -- pad to
    //    max(declared alignment, alignof(T)) only when count is non-zero, then count * stride -- and
    //    refuses if the total is not the length it just emitted. A capacity that moved `size` without
    //    moving the payload would sail past every count check and die here, which is the point.
    {
        std::size_t walked = kActorHeaderSize;
        const auto consume = [&](std::size_t index, u64 count, u64 stride) {
            if (count == 0) return;
            const u32 declared = table.header_slots[index].alignment;
            const u32 floor = kActorSlotShapes[index].elem_align;
            walked = codec_bytes::align_up(walked, declared > floor ? declared : floor);
            walked += static_cast<std::size_t>(count * stride);
        };
        consume(0, counts[0], kActorSlotShapes[0].elem_size);
        consume(1, counts[1], kActorSlotShapes[1].elem_size);
        // The prefab groups carry an inline index list each, outside any slot descriptor.
        for (const auto& group : groups) {
            if (group.second.empty()) continue;
            const u32 declared = table.group_template.alignment;
            walked = codec_bytes::align_up(walked, declared > 2 ? declared : 2);
            walked += 2 * group.second.size();
        }
        for (std::size_t i = 2; i < 8; ++i) consume(i, counts[i], kActorSlotShapes[i].elem_size);
        for (std::size_t b = 0; b < 5; ++b) {
            consume(kFirstBitSlot + b, bit_words, kActorSlotShapes[kFirstBitSlot + b].elem_size);
        }
        if (walked != out.bytes().size()) {
            return fail("FMT.ACTOR.STREAMLEN",
                        "the stream walk the engine performs consumes " + std::to_string(walked)
                            + " bytes and this table emitted " + std::to_string(out.bytes().size())
                            + "; CActorDataResource::Attach refuses a file where those differ");
        }
    }

    return Result<std::vector<u8>>(out.take());
}

// ─────────────────────────────────────────────────────────────────────────────
// CComponentSpaceResource
// ─────────────────────────────────────────────────────────────────────────────
Result<ComponentSpace> decode_component_space(std::span<const u8> bytes) {
    std::vector<Diagnostic> diags;
    const auto fail = [&](const char* code, std::string message) {
        diags.push_back(blocking("CComponentSpaceResourceWin10", code, std::move(message)));
        return Result<ComponentSpace>(std::move(diags));
    };
    if (bytes.size() < 64) return fail("FMT.CS.SHORT", "shorter than the fixed header");

    ByteReader r(bytes);
    r.skip(8);   // the level's own identity; written by PackageBuilder, never carried
    const RadTableDesc d = codec_bytes::read_desc(r);
    if (r.failed()) return fail("FMT.CS.HEADER", r.error());
    if (!desc_is_plausible(d)) return fail("FMT.CS.DESC", "the descriptor is not a RadTableDesc");
    u64 entry = 0;
    if (d.capacity != 0 && entry_size_of(d, entry) && entry != 16) {
        return fail("FMT.CS.STRIDE", "the entry stride is " + std::to_string(entry) + ", not 16");
    }
    if (64 + static_cast<std::size_t>(d.count) * 16 != bytes.size()) {
        return fail("FMT.CS.CLOSURE", "the entry array does not close at EOF");
    }

    ComponentSpace space;
    space.meta = meta_of(d);
    u64 previous = 0;
    for (u64 i = 0; i < d.count; ++i) {
        const auto system = static_cast<Symbol64>(r.u64());
        r.skip(8);   // resourcename: the level identity again
        if (i != 0 && !signed64_less(previous, static_cast<u64>(system))) {
            return fail("FMT.CS.ORDER", "the entries are not signed-ascending by system key");
        }
        previous = static_cast<u64>(system);
        space.systems.push_back(system);
    }
    if (r.failed()) return fail("FMT.CS.READ", r.error());
    return Result<ComponentSpace>(std::move(space));
}

Result<std::vector<u8>> author_component_space(const ComponentSpace& space,
                                               std::vector<u32>& identity_slots) {
    std::vector<Symbol64> sorted = space.systems;
    std::stable_sort(sorted.begin(), sorted.end(), [](Symbol64 a, Symbol64 b) {
        return signed64_less(static_cast<u64>(a), static_cast<u64>(b));
    });
    for (std::size_t i = 1; i < sorted.size(); ++i) {
        if (sorted[i] == sorted[i - 1]) {
            return Result<std::vector<u8>>(std::vector<Diagnostic>{
                blocking("CComponentSpaceResourceWin10", "FMT.CS.DUP",
                         "two entries declare the same component system; the engine binary-searches "
                         "this table and the second is unreachable")});
        }
    }
    if (space.meta.capacity < sorted.size()) {
        return Result<std::vector<u8>>(std::vector<Diagnostic>{
            blocking("CComponentSpaceResourceWin10", "FMT.CS.CAPACITY",
                     "capacity is below the number of declared systems")});
    }

    identity_slots.clear();
    ByteWriter out;
    identity_slots.push_back(0);
    out.u64(0);   // the level identity; PackageBuilder writes it and records the range
    RadTableDesc d;
    d.size = 16ull * space.meta.capacity;
    d.alignment = space.meta.alignment;
    d.flags = space.meta.flags;
    d.grow_chunk = space.meta.grow_chunk;
    d.capacity = space.meta.capacity;
    d.count = sorted.size();
    codec_bytes::write_desc(out, d);
    for (Symbol64 system : sorted) {
        out.u64(static_cast<u64>(system));
        identity_slots.push_back(static_cast<u32>(out.size()));
        out.u64(0);
    }
    return Result<std::vector<u8>>(out.take());
}

// ─────────────────────────────────────────────────────────────────────────────
// CGameLevelInfoResource
// ─────────────────────────────────────────────────────────────────────────────
std::vector<u8> author_level_info() {
    ByteWriter out;
    out.u64(0);              // the parent identity; PackageBuilder writes it
    out.u64(kUnsetSymbol);   // an unset symbol in 32/32 stock files
    return out.take();
}

Result<Symbol64> decode_level_info_parent(std::span<const u8> bytes) {
    if (bytes.size() != kLevelInfoSize) {
        return Result<Symbol64>(std::vector<Diagnostic>{
            blocking("CGameLevelInfoResourceWin10", "FMT.LEVELINFO.SIZE",
                     "the record is " + std::to_string(bytes.size()) + " bytes, not 16")});
    }
    ByteReader r(bytes);
    const auto parent = static_cast<Symbol64>(r.u64());
    if (r.u64() != kUnsetSymbol) {
        return Result<Symbol64>(std::vector<Diagnostic>{
            blocking("CGameLevelInfoResourceWin10", "FMT.LEVELINFO.TAIL",
                     "the second symbol is set; 32/32 stock files leave it unset")});
    }
    return Result<Symbol64>(parent);
}

}  // namespace echo::codecs
