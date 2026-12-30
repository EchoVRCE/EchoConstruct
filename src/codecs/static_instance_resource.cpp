#include <echo/codecs/static_instance_resource.hpp>

#include <codec_bytes/byte_reader.hpp>
#include <codec_bytes/byte_writer.hpp>

#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cstring>
#include <string>

namespace echo::codecs {

namespace {

using codec_bytes::ByteReader;
using codec_bytes::ByteWriter;

struct TableSlot {
    u32  offset;
    u32  stride;
    bool is_map;
};

constexpr TableSlot kSlots[6] = {
    {0x000, sizeof(StaticInstanceAsset), true},
    {0x040, sizeof(StaticInstance), true},
    {0x080, sizeof(StaticInstanceMesh), true},
    {0x0C0, sizeof(KeyValue64), false},
    {0x0F8, sizeof(u64), false},
    {0x130, sizeof(KeyValue64), false},
};

template <class T>
Result<T> refuse(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CGStaticInstanceResourceWin10";
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

template <class Row>
void read_rows(ByteReader& r, u64 count, std::vector<Row>& out) {
    out.resize(static_cast<std::size_t>(count));
    const std::span<const u8> payload = r.view(r.position(), out.size() * sizeof(Row));
    if (!payload.empty()) std::memcpy(out.data(), payload.data(), payload.size());
    r.skip(payload.size());
}

template <class Row>
void write_rows(ByteWriter& w, const std::vector<Row>& rows) {
    w.raw({reinterpret_cast<const u8*>(rows.data()), rows.size() * sizeof(Row)});
}

// Keys ascend as SIGNED int64 on every stock level (and as unsigned on only 8 of 32), and the
// engine binary-searches them, so a row out of that order would silently never be found.
template <class Row, class Key>
bool keys_ascending(const std::vector<Row>& rows, Key key) {
    for (std::size_t i = 1; i < rows.size(); ++i) {
        if (static_cast<std::int64_t>(key(rows[i - 1])) >= static_cast<std::int64_t>(key(rows[i]))) return false;
    }
    return true;
}

// model_slot indexes the level's CStaticInstanceModelCR table one-to-one on every stock level.
bool model_slots_are_permutation(const std::vector<StaticInstance>& instances) {
    std::vector<bool> taken(instances.size(), false);
    for (const StaticInstance& inst : instances) {
        if (inst.model_slot >= taken.size() || taken[inst.model_slot]) return false;
        taken[inst.model_slot] = true;
    }
    return true;
}

}  // namespace

u64 lightmap_mesh_key(u64 actor, u32 mesh) {
    return rad_hash_seeded(actor, "mesh-" + std::to_string(mesh));
}

namespace {
bool mesh_key_less(const StaticInstanceMesh& row, u64 key) {
    return static_cast<i64>(row.bake_id) < static_cast<i64>(key);
}
}  // namespace

const StaticInstanceMesh* find_lightmap_mesh(const StaticInstanceResource& file, u64 key) {
    const auto it = std::lower_bound(file.meshes.begin(), file.meshes.end(), key, mesh_key_less);
    return it != file.meshes.end() && it->bake_id == key ? &*it : nullptr;
}

std::vector<StaticInstanceMesh> lightmap_meshes_of(const StaticInstanceResource& file, u64 actor) {
    std::vector<StaticInstanceMesh> rows;
    while (const StaticInstanceMesh* row = find_lightmap_mesh(file, lightmap_mesh_key(actor, static_cast<u32>(rows.size())))) {
        rows.push_back(*row);
    }
    return rows;
}

void put_lightmap_mesh(StaticInstanceResource& file, const StaticInstanceMesh& row) {
    const auto it = std::lower_bound(file.meshes.begin(), file.meshes.end(), row.bake_id, mesh_key_less);
    if (it != file.meshes.end() && it->bake_id == row.bake_id) {
        *it = row;
    } else {
        file.meshes.insert(it, row);
    }
}

Result<StaticInstanceResource> decode_static_instance_resource(std::span<const u8> bytes) {
    if (bytes.size() < kStaticInstanceHeaderBytes) {
        return refuse<StaticInstanceResource>("FMT.SI.SHORT", "shorter than the 376-byte header");
    }
    StaticInstanceResource out;
    ByteReader r(bytes);
    u64 counts[6]{};
    for (std::size_t i = 0; i < 6; ++i) {
        r.seek(kSlots[i].offset);
        const u64 data_pointer = r.u64();
        const u64 byte_size = r.u64();
        const u64 allocator = r.u64();
        StaticTableHeader& h = out.headers[i];
        h.alignment = r.u32();
        h.flags = r.u32();
        h.grow_chunk = r.u64();
        const u64 capacity = r.u64();
        counts[i] = r.u64();
        if (kSlots[i].is_map) h.map_word = r.u64();

        const std::string table = "table " + std::to_string(i);
        if (data_pointer != 0 || allocator != 0) {
            return refuse<StaticInstanceResource>("FMT.SI.POINTER",
                                                  table + " stores a non-zero pointer on disk");
        }
        // Bounding the count by the file size first keeps count x stride (and the payload sum) from
        // wrapping on a crafted header.
        if (counts[i] > bytes.size() / kSlots[i].stride) {
            return refuse<StaticInstanceResource>("FMT.SI.COUNT",
                                                  table + " states more rows than the file could hold");
        }
        if (capacity != counts[i]) {
            return refuse<StaticInstanceResource>(
                "FMT.SI.CAPACITY", table + " has capacity != count, which no stock level has");
        }
        if (byte_size != counts[i] * kSlots[i].stride) {
            return refuse<StaticInstanceResource>("FMT.SI.SIZE",
                                                  table + " states a byte size that is not count x stride");
        }
        // Payloads follow each other with no padding; an alignment request would add some, and no
        // stock file makes one, so the rule for it is unverified.
        if (h.alignment != 0) {
            return refuse<StaticInstanceResource>("FMT.SI.ALIGN", table + " requests alignment");
        }
    }
    out.word_168 = r.u64();
    out.lightmap_uv_bytes = r.u64();

    u64 payload_bytes = 0;
    for (std::size_t i = 0; i < 6; ++i) payload_bytes += counts[i] * kSlots[i].stride;
    if (payload_bytes != bytes.size() - kStaticInstanceHeaderBytes) {
        return refuse<StaticInstanceResource>(
            "FMT.SI.CLOSURE", "the six payloads total " + std::to_string(payload_bytes) +
                                  " bytes but the file has " +
                                  std::to_string(bytes.size() - kStaticInstanceHeaderBytes) +
                                  " after the header");
    }
    read_rows(r, counts[0], out.assets);
    read_rows(r, counts[1], out.instances);
    read_rows(r, counts[2], out.meshes);
    read_rows(r, counts[3], out.shadersets);
    read_rows(r, counts[4], out.actor_set);
    read_rows(r, counts[5], out.resource_map);
    if (r.failed() || r.remaining() != 0) {
        return refuse<StaticInstanceResource>("FMT.SI.CLOSURE", "the payload walk did not end at EOF");
    }
    return Result<StaticInstanceResource>(std::move(out));
}

Result<std::vector<u8>> encode_static_instance_resource(const StaticInstanceResource& res) {
    const std::size_t counts[6] = {res.assets.size(),     res.instances.size(),
                                   res.meshes.size(),     res.shadersets.size(),
                                   res.actor_set.size(),  res.resource_map.size()};
    if (!keys_ascending(res.assets, [](const StaticInstanceAsset& r) { return r.model; }) ||
        !keys_ascending(res.instances, [](const StaticInstance& r) { return r.actor; }) ||
        !keys_ascending(res.meshes, [](const StaticInstanceMesh& r) { return r.bake_id; }) ||
        !keys_ascending(res.actor_set, [](u64 key) { return key; }) ||
        !keys_ascending(res.resource_map, [](const KeyValue64& r) { return r.key; })) {
        return refuse<std::vector<u8>>("FMT.SI.ORDER",
                                       "a keyed table is not strictly ascending by signed key; the engine "
                                       "binary-searches it, so sort the rows before encoding");
    }
    if (!model_slots_are_permutation(res.instances)) {
        return refuse<std::vector<u8>>("FMT.SI.MODEL_SLOT",
                                       "instance model_slot values are not a permutation of 0..n-1; each "
                                       "instance owns one CStaticInstanceModelCR row, so a new instance "
                                       "takes slot n");
    }
    ByteWriter w;
    for (std::size_t i = 0; i < 6; ++i) {
        const StaticTableHeader& h = res.headers[i];
        if (h.alignment != 0) {
            return refuse<std::vector<u8>>("FMT.SI.ALIGN", "table " + std::to_string(i) +
                                                                " requests alignment");
        }
        w.u64(0);
        w.u64(static_cast<u64>(counts[i]) * kSlots[i].stride);
        w.u64(0);
        w.u32(h.alignment);
        w.u32(h.flags);
        w.u64(h.grow_chunk);
        w.u64(counts[i]);
        w.u64(counts[i]);
        if (kSlots[i].is_map) w.u64(h.map_word);
    }
    w.u64(res.word_168);
    w.u64(res.lightmap_uv_bytes);
    write_rows(w, res.assets);
    write_rows(w, res.instances);
    write_rows(w, res.meshes);
    write_rows(w, res.shadersets);
    write_rows(w, res.actor_set);
    write_rows(w, res.resource_map);
    return Result<std::vector<u8>>(w.take());
}

}  // namespace echo::codecs
