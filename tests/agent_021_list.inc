// What an assistant could do in 0.2.1, from that program's own docs. The list never shrinks by accident;
// cdn.* and nevr.* were removed on purpose and are left out.
constexpr const char* kOps021[] = {
    "add_component", "ambient_sound.set", "array", "backdrop.delete", "backdrop.material", "backdrop.restore",
    "bake.keep", "camera.view", "collision.set", "component.import_texture", "create", "delete",
    "display.set_customization", "display.set_slot", "effect.fork", "event.mint", "face.split", "file.set",
    "find.rename", "find.replace", "graph.add_case", "graph.add_comment", "graph.add_event", "graph.add_node",
    "graph.add_pattern", "graph.add_variable", "graph.attach", "graph.auto_layout", "graph.connect_data",
    "graph.connect_exec", "graph.connect_play", "graph.connect_variable", "graph.create", "graph.detach",
    "graph.disconnect_exec", "graph.disconnect_play", "graph.disconnect_port", "graph.export_file",
    "graph.from_starter", "graph.import_file", "graph.move_node", "graph.open_stock", "graph.promote_wire",
    "graph.remove_case", "graph.remove_event", "graph.remove_nodes", "graph.remove_variable", "graph.rename",
    "graph.save_pattern", "graph.set_clip", "graph.set_delayinit", "graph.set_literal", "graph.set_mode_rules",
    "graph.set_node_variable", "key.bind", "kit.save_selection", "level.host", "level.set", "library.favourite",
    "library.lists", "light.set", "material.assign", "material.back_faces", "material.convert", "material.create",
    "material.delete", "material.describe", "material.faces", "material.file", "material.layer_off", "material.layers",
    "material.library", "material.pass", "material.preset", "material.rebase", "material.rename", "material.set",
    "material.suggest", "material.swap_slot", "material.texture", "mesh.back_faces", "mesh.export", "mirror",
    "mode.basics", "mode.build", "mode.create", "mode.fix", "mode.goal_zone_set", "mode.goal_zones", "mode.menu",
    "mode.part.add", "mode.part.remove", "mode.part.set", "mode.reset", "mode.rule", "mode.rules_source",
    "mode.scoreboard", "mode.setting", "mode.template", "mode.unbuild", "model.movable", "model.remove",
    "model.remove_unused", "model.swap", "mover.make", "mover.path", "physics.set", "place", "play.changes",
    "play.start", "pose", "post.customize", "post.get", "post.set", "prefab.apply", "prefab.save", "probe.add",
    "probe.delete", "probe.extent", "probe.move", "probe.reset", "prop.make", "publish.thumbnail", "quest.fix",
    "quest.level.cancel", "quest.level.open", "quest.source.set", "quest.targets.set", "remove_component", "rename",
    "reparent", "resource.duplicate", "rules.set", "scatter", "scene.bookmark", "scene.find", "scene.go",
    "scene.group", "scene.list", "scene.rename_bookmark", "scene.select_group", "scene.similar", "scene.ungroup",
    "screen.add", "screen.button", "screen.layout", "screen.new", "screen.reset", "screen.set_field", "script.refs",
    "select", "select.children", "select.inverse", "select.parent", "select.similar", "set_fields", "share.export",
    "share.import", "share.zip", "smoothing.add", "smoothing.box", "smoothing.delete", "smoothing.filter",
    "snap.options", "sound.remove_inherited", "sound.remove_volumes", "sound_zone.set", "stock_graph.set",
    "stock_script.set", "texture.export", "texture.import", "texture.reload", "texture.reset", "texture.tint",
    "texture.use_map", "track.delete", "track.insert", "track.move", "transform", "validate.fix", "version.restore",
    "version.save", "view.eyes", "view.frame", "view.hide", "view.isolate", "view.lock", "view.show_all",
    "volumetric.add", "volumetric.delete", "volumetric.duplicate", "zone.add", "zone.delete", "zone.preview",
};
constexpr const char* kReads021[] = {
    "bodies", "catalog", "describe", "docs", "faces", "file", "find", "find.query", "gamemode", "graph_check",
    "history", "map_cost", "mover_path", "problems", "quest_levels", "quest_report", "scene", "screen_elements",
    "screens", "script", "space", "validate", "version.list", "view", "visibility", "visibility_from",
};
constexpr const char* kTools021[] = {
    "ec_docs", "ec_edit", "ec_history", "ec_job", "ec_read", "ec_render", "ec_status",
};
