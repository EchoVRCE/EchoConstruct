#include "map_rows.hpp"

#include <echo/document-model/scene_lights.hpp>

#include <algorithm>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

#include "bytes.hpp"
#include "snapshot.hpp"

namespace echo::persist {
namespace {

using model::Document;

Status damaged(const std::string& what) {
    return Status({Diagnostic{Severity::Blocking, "CHANGES.DAMAGED", "The list of changes can't be read: " + what + ".", {}, {}}});
}

std::string hex(u64 v) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
    return text;
}

// The snapshot already has a checked form for every part of a Document, so a row is the snapshot of a document that
// holds that part alone.
struct Writer {
    Status status;

    void add(RowTable& table, std::string key, const Document& only, const ProjectSettings& settings = {}) {
        Result<std::vector<u8>> bytes = write_snapshot(only, settings);
        if (!bytes.has_value()) {
            for (const Diagnostic& d : bytes.diagnostics()) status.add(d);
            return;
        }
        table.rows.push_back({std::move(key), std::move(bytes.value())});
    }

    template <class T>
    void part(RowTable& table, std::string key, const Document& doc, T Document::*member) {
        Document only;
        only.*member = doc.*member;
        add(table, std::move(key), only);
    }

    template <class T>
    void part_if_set(RowTable& table, std::string key, const Document& doc, T Document::*member) {
        if (!(doc.*member == T{})) part(table, std::move(key), doc, member);
    }

    template <class T, class Key>
    void each(RowTable& table, const Document& doc, std::vector<T> Document::*member, const Key& key) {
        Document only;
        for (const T& item : doc.*member) {
            (only.*member).assign(1, item);
            add(table, key(item), only);
        }
    }
};

void write_light(ByteWriter& w, const model::SceneLight& light, const std::unordered_map<u32, u64>& nodeid_of) {
    w.u32v(static_cast<u32>(light.id));
    w.str(light.name);
    w.boolv(light.attached_to.has_value());
    const auto owner = light.attached_to ? nodeid_of.find(static_cast<u32>(*light.attached_to)) : nodeid_of.end();
    w.u64v(owner == nodeid_of.end() ? 0 : owner->second);
    w.blob(std::span(reinterpret_cast<const u8*>(&light.pose), sizeof light.pose));
    w.boolv(light.baked);
    w.blob(light.row);
}

bool read_light(ByteReader& r, model::SceneLight& light, const std::unordered_map<u64, ActorId>& actor_of) {
    light.id = static_cast<LightId>(r.u32v());
    light.name = r.str();
    const bool attached = r.boolv();
    const auto owner = actor_of.find(r.u64v());
    if (attached && owner == actor_of.end()) return false;
    if (attached) light.attached_to = owner->second;
    const std::vector<u8> pose = r.blob();
    light.baked = r.boolv();
    const std::vector<u8> row = r.blob();
    if (!r.ok() || !r.exhausted() || pose.size() != sizeof light.pose || row.size() != light.row.size()) return false;
    std::memcpy(&light.pose, pose.data(), pose.size());
    std::copy(row.begin(), row.end(), light.row.begin());
    return true;
}

void write_offsets(ByteWriter& w, const std::vector<u32>& offsets) {
    w.u32v(static_cast<u32>(offsets.size()));
    for (u32 offset : offsets) w.u32v(offset);
}

bool read_offsets(ByteReader& r, std::vector<u32>& offsets) {
    const u32 count = r.u32v();
    if (!r.plausible(count, sizeof(u32))) return false;
    offsets.resize(count);
    for (u32& offset : offsets) offset = r.u32v();
    return r.ok();
}

void write_carried(ByteWriter& w, const model::CarriedFile& f) {
    w.str(f.type_name);
    w.u64v(static_cast<u64>(f.type));
    w.blob(f.sha256);
    w.u64v(f.size);
    w.str(f.locator);
    w.str(f.not_read_from);
    write_offsets(w, f.identity_offsets);
    write_offsets(w, f.parent_offsets);
    w.str(f.stale_on_edit);
    w.u64v(f.name);
}

bool read_carried_file(ByteReader& r, model::CarriedFile& f) {
    f.type_name = r.str();
    f.type = static_cast<ResourceTypeHash>(r.u64v());
    const std::vector<u8> sha = r.blob();
    if (sha.size() != f.sha256.size()) return false;
    std::copy(sha.begin(), sha.end(), f.sha256.begin());
    f.size = r.u64v();
    f.locator = r.str();
    f.not_read_from = r.str();
    if (!read_offsets(r, f.identity_offsets) || !read_offsets(r, f.parent_offsets)) return false;
    f.stale_on_edit = r.str();
    f.name = r.u64v();
    return r.ok() && r.exhausted();
}

void make_keys_unique(RowTable& table) {
    std::unordered_set<std::string> seen;
    for (Row& row : table.rows) {
        const std::string first = row.key;
        for (u32 n = 2; !seen.insert(row.key).second; ++n) row.key = first + "#" + std::to_string(n);
    }
}

template <class T>
void append(std::vector<T>& to, std::vector<T>&& from) {
    to.insert(to.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end()));
}

bool read_part(MapContent& map, ChangeArea area, const Row& row) {
    if (area == ChangeArea::Level && row.key == "script_host") {
        ByteReader r(row.bytes);
        map.level_script_host = r.u64v();
        return r.ok() && r.exhausted();
    }
    Result<Snapshot> read = read_snapshot(row.bytes);
    if (!read.has_value() || !read.diagnostics().empty()) return false;
    Document& part = read.value().doc;
    Document& doc = map.doc;
    if (area != ChangeArea::Level) {
        append(doc.script_const_edits, std::move(part.script_const_edits));
        append(doc.stock_graph_edits, std::move(part.stock_graph_edits));
        append(doc.canvas_edits, std::move(part.canvas_edits));
        append(doc.vis_rules, std::move(part.vis_rules));
        return true;
    }
    const auto take = [&](auto Document::*member) {
        doc.*member = std::move(part.*member);
        return true;
    };
    if (row.key == "mode") return take(&Document::gamemode);
    if (row.key == "facts") return take(&Document::level);
    if (row.key == "name") return take(&Document::export_name);
    if (row.key == "backdrop.hidden") return take(&Document::hidden_backdrop);
    if (row.key == "backdrop.deleted") return take(&Document::deleted_backdrop);
    if (row.key == "backdrop.materials") return take(&Document::backdrop_materials);
    if (row.key == "backdrop.source") return take(&Document::backdrop_source);
    if (row.key == "kept_bakes") return take(&Document::kept_bakes);
    if (row.key == "zones") return take(&Document::vis_zones);
    if (row.key == "quest") return take(&Document::quest_overrides);
    if (row.key == "origins") return take(&Document::feature_origins);
    if (row.key == "marks") return take(&Document::derived_marks);
    if (row.key != "settings") return false;
    map.settings = std::move(read.value().settings);
    return take(&Document::schema_version);
}

}  // namespace

Result<std::vector<RowTable>> rows_of(const MapContent& map) {
    const Document&       doc = map.doc;
    std::vector<RowTable> tables;
    for (u8 area = static_cast<u8>(ChangeArea::Light); area <= static_cast<u8>(ChangeArea::Import); ++area) {
        tables.push_back({static_cast<ChangeArea>(area), {}});
    }
    const auto table_of = [&](ChangeArea area) -> RowTable& { return tables[static_cast<u8>(area) - static_cast<u8>(ChangeArea::Light)]; };
    RowTable& level = table_of(ChangeArea::Level);
    Writer out;

    std::unordered_map<u32, u64> nodeid_of;
    for (const model::Actor& a : doc.actors) nodeid_of.emplace(static_cast<u32>(a.id), static_cast<u64>(a.nodeid));
    for (const model::SceneLight& light : doc.lights) {
        ByteWriter w;
        write_light(w, light, nodeid_of);
        table_of(ChangeArea::Light).rows.push_back({hex(model::light_engine_id(light)), w.take()});
    }

    out.each(table_of(ChangeArea::ScriptValue), doc, &Document::script_const_edits, [](const model::ScriptConstEdit& e) { return hex(e.asset) + "/" + e.node + "/" + e.port; });
    out.each(table_of(ChangeArea::ScriptStep), doc, &Document::stock_graph_edits, [](const model::StockGraphEdits& e) { return hex(e.asset); });
    out.each(table_of(ChangeArea::ScreenField), doc, &Document::canvas_edits, [](const model::CanvasFieldEdit& e) { return hex(e.asset) + "/" + hex(e.element) + "/" + e.path; });
    out.each(table_of(ChangeArea::ZoneRule), doc, &Document::vis_rules, [](const model::VisObjectRule& e) { return hex(static_cast<u64>(e.actor)); });

    out.part(level, "mode", doc, &Document::gamemode);
    out.part(level, "facts", doc, &Document::level);
    out.part(level, "name", doc, &Document::export_name);
    out.part_if_set(level, "backdrop.hidden", doc, &Document::hidden_backdrop);
    out.part_if_set(level, "backdrop.deleted", doc, &Document::deleted_backdrop);
    out.part_if_set(level, "backdrop.materials", doc, &Document::backdrop_materials);
    out.part_if_set(level, "backdrop.source", doc, &Document::backdrop_source);
    out.part_if_set(level, "kept_bakes", doc, &Document::kept_bakes);
    out.part_if_set(level, "zones", doc, &Document::vis_zones);
    out.part_if_set(level, "quest", doc, &Document::quest_overrides);
    out.part_if_set(level, "origins", doc, &Document::feature_origins);
    out.part_if_set(level, "marks", doc, &Document::derived_marks);
    Document only;
    only.schema_version = doc.schema_version;
    out.add(level, "settings", only, map.settings);
    if (map.level_script_host) {
        ByteWriter w;
        w.u64v(*map.level_script_host);
        level.rows.push_back({"script_host", w.take()});
    }

    for (const ScriptGraphText& graph : map.graphs) table_of(ChangeArea::Script).rows.push_back({graph.name, std::vector<u8>(graph.text.begin(), graph.text.end())});
    for (const MintedEvent& event : map.minted_events) {
        ByteWriter w;
        w.u64v(event.hash);
        table_of(ChangeArea::Event).rows.push_back({event.name, w.take()});
    }
    for (const model::CarriedFile& file : map.carried.files) {
        ByteWriter w;
        write_carried(w, file);
        table_of(ChangeArea::Import).rows.push_back({file.type_name + "/" + hex(file.name), w.take()});
    }
    if (!out.status.ok()) return Result<std::vector<RowTable>>(std::vector<Diagnostic>(out.status.diagnostics().begin(), out.status.diagnostics().end()));
    for (RowTable& table : tables) make_keys_unique(table);
    return Result<std::vector<RowTable>>(std::move(tables));
}

Status set_rows(MapContent& map, std::span<const RowTable> tables) {
    Document& doc = map.doc;
    doc.lights.clear();
    doc.script_const_edits.clear();
    doc.stock_graph_edits.clear();
    doc.canvas_edits.clear();
    doc.vis_rules.clear();
    doc.hidden_backdrop.clear();
    doc.deleted_backdrop.clear();
    doc.backdrop_materials.clear();
    doc.backdrop_source = {};
    doc.kept_bakes.clear();
    doc.vis_zones = {};
    doc.quest_overrides = {};
    doc.feature_origins.clear();
    doc.derived_marks.clear();
    map.graphs.clear();
    map.minted_events.clear();
    map.carried.files.clear();
    map.level_script_host.reset();

    std::unordered_map<u64, ActorId> actor_of;
    for (const model::Actor& a : doc.actors) actor_of.emplace(static_cast<u64>(a.nodeid), a.id);

    for (const RowTable& table : tables) {
        for (const Row& row : table.rows) {
            ByteReader r(row.bytes);
            bool       ok = true;
            switch (table.area) {
                case ChangeArea::Light: ok = read_light(r, doc.lights.emplace_back(), actor_of); break;
                case ChangeArea::Script: map.graphs.push_back({row.key, std::string(row.bytes.begin(), row.bytes.end())}); break;
                case ChangeArea::Event: map.minted_events.push_back({row.key, r.u64v()}); break;
                case ChangeArea::Import: ok = read_carried_file(r, map.carried.files.emplace_back()); break;
                default: ok = read_part(map, table.area, row); break;
            }
            if (!ok) return damaged("the entry '" + row.key + "' does not read");
        }
    }
    return {};
}

}  // namespace echo::persist
