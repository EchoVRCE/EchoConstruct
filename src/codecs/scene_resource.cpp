#include <echo/codecs/scene_resource.hpp>

#include <echo/codecs/irradiance_volumes.hpp>

#include <codec_bytes/byte_reader.hpp>
#include <codec_bytes/byte_writer.hpp>

#include <cstring>
#include <string>

namespace echo::codecs {

namespace {

using codec_bytes::ByteReader;
using codec_bytes::ByteWriter;

template <class Row>
void read_rows(ByteReader& r, u64 count, std::vector<Row>& out) {
    if (count > r.remaining() / sizeof(Row)) {
        r.fail("a table's row count runs past the end of the file");
        return;
    }
    out.resize(static_cast<std::size_t>(count));
    if (count == 0) return;
    std::memcpy(out.data(), r.view(r.position(), out.size() * sizeof(Row)).data(), out.size() * sizeof(Row));
    r.skip(out.size() * sizeof(Row));
}

template <class Row>
void read_table(ByteReader& r, std::vector<Row>& out) {
    const u32 count = r.u32();
    read_rows(r, count, out);
}

template <class Row>
void read_table(ByteReader& r, SceneTailedTable<Row>& out) {
    read_table(r, out.rows);
    out.tail = r.u32();
}

template <class Row>
void write_table(ByteWriter& w, const std::vector<Row>& rows) {
    w.u32(static_cast<u32>(rows.size()));
    w.raw({reinterpret_cast<const u8*>(rows.data()), rows.size() * sizeof(Row)});
}

template <class Row>
void write_table(ByteWriter& w, const SceneTailedTable<Row>& table) {
    write_table(w, table.rows);
    w.u32(table.tail);
}

// Walkers for the sections carried verbatim. Each consumes exactly what the engine's deserialiser
// consumes, so closure at EOF checks every count on the way.

void skip_table(ByteReader& r, u64 stride) {
    const u64 count = r.u32();
    if (count > r.remaining() / stride) {
        r.fail("a table's row count runs past the end of the file");
        return;
    }
    r.skip(static_cast<std::size_t>(count * stride));
}

void skip_irradiance_volumes(ByteReader& r) {
    constexpr u64 kTableStride[5] = {120, 8, 8, 8, 8};
    for (const u64 stride : kTableStride) skip_table(r, stride);
    for (int block = 0; block < 4; ++block) skip_table(r, 1);
    r.skip(8);
}

void skip_shape_lists(ByteReader& r) {
    constexpr u64 kFixedShapeStride[4] = {12, 32, 16, 40};   // point, line, sphere, box
    for (int shape = 0; shape < 6; ++shape) {
        for (int hull = 0; hull < 2; ++hull) {
            skip_table(r, 16);
            r.skip(4);
        }
        const u32 count = r.u32();
        if (shape < 4) {
            if (count > r.remaining() / kFixedShapeStride[shape]) {
                r.fail("a shape list runs past the end of the file");
                return;
            }
            r.skip(count * kFixedShapeStride[shape]);
            continue;
        }
        for (u32 i = 0; i < count && !r.failed(); ++i) {
            if (shape == 4) {   // spline
                r.skip(4);
                skip_table(r, 4);
                skip_table(r, 12);
                r.skip(4);
                skip_table(r, 12);
                skip_table(r, 12);
            } else {            // convex
                skip_table(r, 16);
                r.skip(24);
                skip_table(r, 12);
            }
        }
    }
}

void skip_sound_volumes(ByteReader& r) {
    const u32 count = r.u32();
    for (u32 i = 0; i < count && !r.failed(); ++i) {
        r.skip(16);
        skip_table(r, 8);
        r.skip(8);
        const u32 groups = r.u32();
        for (u32 g = 0; g < groups && !r.failed(); ++g) {
            r.skip(8);
            skip_table(r, 4);
        }
        skip_table(r, 8);
        const u32 hulls = r.u32();
        for (u32 h = 0; h < hulls && !r.failed(); ++h) {
            skip_table(r, 16);
            r.skip(24);
            skip_table(r, 12);
        }
        skip_table(r, 16);
    }
}

void skip_sound_portal_groups(ByteReader& r) {
    const u32 count = r.u32();
    for (u32 i = 0; i < count && !r.failed(); ++i) skip_table(r, 8);
}

template <class Walk>
std::vector<u8> carry(ByteReader& r, Walk walk) {
    const std::size_t start = r.position();
    walk(r);
    if (r.failed()) return {};
    const std::span<const u8> section = r.view(start, r.position() - start);
    return {section.begin(), section.end()};
}

void read_node_graph(ByteReader& r, SceneNodeGraph& g) {
    read_table(r, g.vertices);
    read_table(r, g.edges);
    read_table(r, g.edges_by_target);
    read_table(r, g.edge_index_a);
    read_table(r, g.edge_index_b);
    read_table(r, g.vertex_of_node);
    read_table(r, g.free_list);
    for (u32& word : g.graph_words) word = r.u32();
    read_table(r, g.table_u32_a);
    read_table(r, g.slot_by_name);
    read_table(r, g.table_u32_b);
    read_table(r, g.names);
}

void write_node_graph(ByteWriter& w, const SceneNodeGraph& g) {
    write_table(w, g.vertices);
    write_table(w, g.edges);
    write_table(w, g.edges_by_target);
    write_table(w, g.edge_index_a);
    write_table(w, g.edge_index_b);
    write_table(w, g.vertex_of_node);
    write_table(w, g.free_list);
    for (const u32 word : g.graph_words) w.u32(word);
    write_table(w, g.table_u32_a);
    write_table(w, g.slot_by_name);
    write_table(w, g.table_u32_b);
    write_table(w, g.names);
}

Result<SceneResource> refuse(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CGSceneResourceWin10";
    return Result<SceneResource>(std::vector<Diagnostic>{std::move(d)});
}

}  // namespace

Result<SceneResource> decode_scene_resource(std::span<const u8> bytes) {
    SceneResource s;
    ByteReader r(bytes);
    read_table(r, s.lights);
    read_table(r, s.volumes_56);
    read_table(r, s.table_112);
    read_table(r, s.table_168);
    read_table(r, s.table_224);
    s.irradiance_volumes = carry(r, skip_irradiance_volumes);
    read_table(r, s.table_696);
    s.word_808 = r.u32();
    s.word_812 = r.u32();
    read_table(r, s.transforms_816);
    read_table(r, s.block_872);
    s.shape_lists = carry(r, skip_shape_lists);
    read_node_graph(r, s.node_graph);
    s.sound_volumes = carry(r, skip_sound_volumes);
    read_table(r, s.table_2720);
    s.sound_portal_groups = carry(r, skip_sound_portal_groups);
    read_table(r, s.symbols_2832);
    read_table(r, s.table_2888);
    s.word_2944 = r.u32();
    s.word_2948 = r.u32();
    s.bounds = r.read<SceneBox>();
    read_table(r, s.scene_sets.table0);
    read_table(r, s.scene_sets.index0);
    read_table(r, s.scene_sets.table1);
    read_table(r, s.scene_sets.index1);
    read_table(r, s.table_3216);
    read_table(r, s.table_3272);
    read_table(r, s.box_tree);
    for (std::vector<u64>& symbols : s.symbols_3392) read_table(r, symbols);

    if (r.failed()) {
        return refuse("FMT.SCENE.WALK", std::string("the section walk failed at byte ") +
                                            std::to_string(r.position()) + ": " + r.error());
    }
    if (r.remaining() != 0) {
        return refuse("FMT.SCENE.CLOSURE", "the section walk ended at byte " +
                                               std::to_string(r.position()) + " of " +
                                               std::to_string(bytes.size()));
    }
    return Result<SceneResource>(std::move(s));
}

Result<std::vector<u8>> encode_scene_resource(const SceneResource& s) {
    ByteWriter w;
    write_table(w, s.lights);
    write_table(w, s.volumes_56);
    write_table(w, s.table_112);
    write_table(w, s.table_168);
    write_table(w, s.table_224);
    w.raw(s.irradiance_volumes);
    write_table(w, s.table_696);
    w.u32(s.word_808);
    w.u32(s.word_812);
    write_table(w, s.transforms_816);
    write_table(w, s.block_872);
    w.raw(s.shape_lists);
    write_node_graph(w, s.node_graph);
    w.raw(s.sound_volumes);
    write_table(w, s.table_2720);
    w.raw(s.sound_portal_groups);
    write_table(w, s.symbols_2832);
    write_table(w, s.table_2888);
    w.u32(s.word_2944);
    w.u32(s.word_2948);
    w.put(s.bounds);
    write_table(w, s.scene_sets.table0);
    write_table(w, s.scene_sets.index0);
    write_table(w, s.scene_sets.table1);
    write_table(w, s.scene_sets.index1);
    write_table(w, s.table_3216);
    write_table(w, s.table_3272);
    write_table(w, s.box_tree);
    for (const std::vector<u64>& symbols : s.symbols_3392) write_table(w, symbols);
    return Result<std::vector<u8>>(w.take());
}

Result<std::vector<u8>> splice_irradiance_volumes(std::span<const u8> scene, std::span<const u8> volumes) {
    using V = std::vector<u8>;
    const Result<SceneResource> decoded = decode_scene_resource(scene);
    if (!decoded.ok()) return Result<V>(std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end()));
    const Result<IrradianceVolumesData> block = decode_irradiance_volumes(volumes);
    if (!block.ok()) return Result<V>(std::vector<Diagnostic>(block.diagnostics().begin(), block.diagnostics().end()));

    SceneResource s = decoded.value();
    s.irradiance_volumes.assign(volumes.begin(), volumes.end());
    return encode_scene_resource(s);
}

}  // namespace echo::codecs
