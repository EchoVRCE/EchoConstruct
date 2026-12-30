"""Reference checks over the level resources inside a .kfclvl's ADDS package: every component-space
entry has its CR file, every CR file is declared, every system a declared one needs is declared, every
CR owner is an actor, and (against a reference
map) no resource still names an actor this map deleted. Stdlib only; check_kfclvl.py calls check_refs.
"""
import json
import os
import re
import struct
import zipfile
import zstd_compat as zstd

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
KEY_TABLE = os.path.join(ROOT, "src", "codecs", "component_space_keys.cpp")
REQUIREMENT_TABLE = os.path.join(ROOT, "src", "codecs", "system_requirements.cpp")
PACKAGE_DIR = "overlay/pkg/rad15/win10/"
ACTOR_TABLE = "CActorDataResourceWin10"
COMPONENT_SPACE = "CComponentSpaceResourceWin10"
LOAD_LIST = "carchiveresourceWin10"
# The engine raises (not logs) when one of these cannot resolve a referenced actor.
FATAL_REFERENCE_TYPES = {"CR15UIPageCRWin10": 'cr15uipagecs.cpp:62 "Could not find connected actor"',
                         "CR15UIPage2CRWin10": 'cr15uipage2cs.cpp:56 "Could not find connected actor"'}


class KeyTable:
    """The component-space keys the editor exports with: CS key <-> CR type hash, and type names."""

    def __init__(self, rad_hash):
        with open(KEY_TABLE, encoding="utf-8") as f:
            rows = re.findall(r'\{0x([0-9A-F]{16})ull, 0x([0-9A-F]{16})ull, "(\w+)"', f.read())
        if not rows:
            raise ValueError("no component-space keys parsed from " + KEY_TABLE)
        self.type_of_key = {int(key, 16): int(system, 16) for system, key, _ in rows}
        self.key_of_type = {t: k for k, t in self.type_of_key.items()}
        self.names = {int(system, 16): name for system, _, name in rows}
        with open(REQUIREMENT_TABLE, encoding="utf-8") as f:
            self.requirements = [(int(d, 16), int(r, 16), dn, rn) for d, r, dn, rn in
                                 re.findall(r'\{0x([0-9A-F]{16})ull, 0x([0-9A-F]{16})ull, "(\w+)", "(\w+)"', f.read())]
        if not self.requirements:
            raise ValueError("no system requirements parsed from " + REQUIREMENT_TABLE)
        for name in (ACTOR_TABLE, COMPONENT_SPACE, LOAD_LIST):
            self.names[rad_hash(name)] = name
        self.actor_table = rad_hash(ACTOR_TABLE)
        self.component_space = rad_hash(COMPONENT_SPACE)
        self.load_list = rad_hash(LOAD_LIST)
        self.model = rad_hash("CGInstancedModelResourceWin10")

    def name(self, type_hash):
        return self.names.get(type_hash, "type %016X" % type_hash)


class Package:
    """The ADDS package's resource index, reading resource bytes on demand (one decompress per frame)."""

    def __init__(self, z, package):
        raw = z.read(PACKAGE_DIR + "manifests/" + package)
        if raw[:4] != b"ZSTD":
            raise ValueError("package manifest does not start with ZSTD")
        header_size, = struct.unpack_from("<I", raw, 4)
        table = zstd.decompress(raw[header_size:])
        # u64 package count, then three 56-byte descriptors 64 bytes apart; count at +40
        counts = [struct.unpack_from("<Q", table, 8 + 64 * i + 40)[0] for i in range(3)]
        cursor = 192
        self.entries = {}
        for type_hash, name, frame, offset, size, _ in struct.iter_unpack("<QQIIII", table[cursor:cursor + 32 * counts[0]]):
            self.entries[(type_hash, name)] = (frame, offset, size)
        cursor += 32 * counts[0] + 40 * counts[1]
        self.frames = list(struct.iter_unpack("<IIII", table[cursor:cursor + 16 * counts[2]]))
        if len(self.entries) != counts[0] or len(self.frames) != counts[2]:
            raise ValueError("package manifest tables are shorter than their counts")
        self._z = z
        self._package = package
        self._parts = {}
        self._decompressed = {}

    def read(self, key):
        frame_index, offset, size = self.entries[key]
        frame = self._decompressed.get(frame_index)
        if frame is None:
            part_index, start, compressed_size, _ = self.frames[frame_index]
            part = self._parts.get(part_index)
            if part is None:
                part = self._parts[part_index] = self._z.read("%spackages/%s_%d" % (PACKAGE_DIR, self._package, part_index))
            frame = self._decompressed[frame_index] = zstd.decompress(part[start:start + compressed_size])
        if offset + size > len(frame):
            raise ValueError("resource %016X:%016X runs past its frame" % key)
        return frame[offset:offset + size]


def actor_nodeids(data):
    """Nodeid column of a CActorDataResource (layout as tests/ground_truth/mpl_arena_a/actor_decode.py;
    each descriptor holds capacity at +40 and count at +48, and the columns are packed by count)."""
    headers, = struct.unpack_from("<Q", data, 0 + 48)
    components, = struct.unpack_from("<Q", data, 64 + 48)
    nodeids, = struct.unpack_from("<Q", data, 128 + 48)
    cursor = 784 + 16 * headers
    index_lists = sum(struct.unpack_from("<Q", data, cursor + 64 * i + 8 + 48)[0] for i in range(components))
    cursor += 64 * components + 2 * index_lists
    cursor += -cursor % 8
    if cursor + 8 * nodeids > len(data):
        raise ValueError("actor table nodeid column runs past the resource")
    return set(struct.unpack_from("<%dQ" % nodeids, data, cursor))


def record_owners(data, ids, reference_ids):
    """Owner nodeid (record + 8) of each record of a CR resource, or None when the record array cannot be
    found. The array start is not fixed, so it is the first 8-aligned base where 90 % of the candidate
    owners are known actors (this map's or the reference's)."""
    if len(data) < 56:
        return []
    size, = struct.unpack_from("<Q", data, 8)
    capacity, count = struct.unpack_from("<QQ", data, 40)
    if count == 0:
        return []
    if capacity == 0 or count > capacity or size % capacity:
        return None
    stride = size // capacity
    for base in range(56, min(len(data), 56 * 40), 8):
        if base + stride * count > len(data):
            break
        owners = [struct.unpack_from("<Q", data, base + i * stride + 8)[0] for i in range(count)]
        if sum(o in ids or o in reference_ids for o in owners) >= max(1, int(0.9 * count)):
            return owners
    return None


def load_list_entries(data):
    """(type, name) entries of a carchiveresource (importers::decode_load_list): u32 dependency count and
    u64 archives, then u32 entry count and (u64 type, u64 name) pairs."""
    dependencies, = struct.unpack_from("<I", data, 0)
    at = 4 + 8 * dependencies
    count, = struct.unpack_from("<I", data, at)
    at += 4
    if at + 16 * count > len(data):
        raise ValueError("%s is shorter than its %d entries" % (LOAD_LIST, count))
    return list(struct.iter_unpack("<QQ", data[at:at + 16 * count]))


MODEL_HEADER_BYTES = 888
# (descriptor offset, row stride, alignment floor) of CGInstancedModelResource's 15 tables (mesh_resource.cpp).
MODEL_TABLES = [(0, 152, 8), (56, 112, 8), (112, 336, 8), (168, 336, 8), (224, 16, 4), (280, 16, 4), (336, 4, 4),
                (392, 4, 4), (448, 16, 4), (504, 24, 4), (576, 8, 8), (632, 24, 8), (688, 24, 4), (744, 16, 8),
                (800, 8, 8)]
MATERIAL_NAMES, SHADERSET_ROWS = 10, 11


def model_tables(header):
    """[(offset, count)] of the 15 tables, or None when they do not end at the end of the file."""
    offsets, cursor = [], MODEL_HEADER_BYTES
    for desc, stride, floor in MODEL_TABLES:
        count, = struct.unpack_from("<Q", header, desc + 48)
        alignment, = struct.unpack_from("<I", header, desc + 24)
        if count:
            align = max(alignment, floor)
            cursor += -cursor % align
        offsets.append((cursor, count))
        cursor += count * stride
    return offsets if cursor == len(header) else None


def model_row_problems(name, header):
    """Every stock shaderset row names its material twice, +8 symbol and +20 index (5,173 of 5,173 rows); a
    shipped model where they disagree is a copy whose rows still name the game's material. mesh_encoder.cpp's
    models (imports, kits) write both words, as stock does."""
    offsets = model_tables(header)
    if offsets is None:
        return ["model %016X: its tables do not end at the end of the file" % name]
    names_at, names = offsets[MATERIAL_NAMES]
    materials = struct.unpack_from("<%dQ" % names, header, names_at) if names else ()
    rows_at, rows = offsets[SHADERSET_ROWS]
    problems = []
    for r in range(rows):
        _, symbol, _, index = struct.unpack_from("<QQII", header, rows_at + 24 * r)
        if index >= len(materials):
            problems.append("model %016X: shaderset row %d names material slot %d of %d" % (name, r, index, len(materials)))
        elif materials[index] != symbol:
            problems.append("model %016X: shaderset row %d names material %016X but its material slot holds %016X"
                            % (name, r, symbol, materials[index]))
    return problems


def model_rows_self_test(corpus):
    """Every stock model passes; mutants of one stock model fail or pass as a shipped copy or import would."""
    failed = 0

    def check(ok, what):
        nonlocal failed
        print("  %-4s %s" % ("ok" if ok else "FAIL", what))
        failed += not ok

    instance_rows_self_test(check)
    header_dir = os.path.join(corpus, "CGInstancedModelResourceWin10")
    paths = sorted(os.listdir(header_dir)) if os.path.isdir(header_dir) else []
    stock, refused, sample = 0, [], None
    for leaf in paths:
        with open(os.path.join(header_dir, leaf), "rb") as f:
            header = f.read()
        name = int(leaf[2:18], 16)
        refused += model_row_problems(name, header)
        stock += 1
        offsets = model_tables(header)
        if sample is None and offsets and offsets[SHADERSET_ROWS][1] >= 2 and offsets[MATERIAL_NAMES][1] >= 1:
            sample = (name, header, offsets)
    check(stock > 0 and not refused, "every stock model passes unedited (%d models, %d refused)" % (stock, len(refused)))
    if sample is None:
        check(False, "a stock model with two shaderset rows to mutate")
        return failed
    name, header, offsets = sample
    names_at, names = offsets[MATERIAL_NAMES]
    rows_at, rows = offsets[SHADERSET_ROWS]

    def mutant(symbols=None, rename=False, index=None):
        h = bytearray(header)
        if rename:
            _, _, _, slot = struct.unpack_from("<QQII", h, rows_at)
            struct.pack_into("<Q", h, names_at + 8 * slot, 0x0123456789ABCDEF)
        for r in symbols or ():
            struct.pack_into("<Q", h, rows_at + 24 * r + 8, 0)
        if index is not None:
            struct.pack_into("<I", h, rows_at + 20, index)
        return model_row_problems(name, bytes(h))

    check(mutant(rename=True), "a copy that renamed its material but kept the game's row symbol is refused")
    check(mutant(symbols=range(rows)), "a model whose rows name no material by symbol (the pre-MOVABLE3 encoder) is refused")
    check(mutant(symbols=[0]), "one zero row symbol in a model whose other rows name materials is refused")
    check(mutant(index=names), "a row past the material slots is refused")
    return failed


DYNAMIC_INSTANCE_TABLE = "CInstanceModelCRWin10"
STATIC_INSTANCE_TABLE = "CStaticInstanceModelCRWin10"
MESHES, DRAWS = 0, 1
DYNAMIC_CLASS_AT = 880


def model_class_problems(name, header, dynamic):
    """The four places every stock model drawn by a CInstanceModelCR row (102) differs from every one drawn
    by a CStaticInstanceModelCR row (1,518). CGInstancedModel::Load takes a dynamic model's shadersets from
    its own rows, so a dynamic model whose rows name none is loaded with shaderset 0 (L20: heap corruption,
    then an access violation, at level load)."""
    what = "a movable (CInstanceModelCR)" if dynamic else "a static (CStaticInstanceModelCR)"
    flag, = struct.unpack_from("<I", header, DYNAMIC_CLASS_AT)
    problems = []
    if flag != (1 if dynamic else 0):
        problems.append("model %016X: %s row draws it but its +880 class word is %d" % (name, what, flag))
    if not dynamic:
        return problems
    offsets = model_tables(header)
    if offsets is None:
        return problems + ["model %016X: its tables do not end at the end of the file" % name]
    rows_at, rows = offsets[SHADERSET_ROWS]
    unnamed = [r for r in range(rows) if struct.unpack_from("<Q", header, rows_at + 24 * r)[0] == 0]
    if unnamed:
        problems.append("model %016X: %s row draws it but %d of its %d shaderset rows name no shaderset; the game "
                        "loads shaderset 0 and corrupts its heap" % (name, what, len(unnamed), rows))
    meshes_at, meshes = offsets[MESHES]
    static_meshes = [m for m in range(meshes) if struct.unpack_from("<I", header, meshes_at + 152 * m + 100)[0] & 0x28 != 0x08]
    if static_meshes:
        problems.append("model %016X: %s row draws it but %d of its %d mesh rows carry the static-instance flags"
                        % (name, what, len(static_meshes), meshes))
    draws_at, draws = offsets[DRAWS]
    static_draws = [d for d in range(draws) if struct.unpack_from("<I", header, draws_at + 112 * d + 84)[0] != 0x3008]
    if static_draws:
        problems.append("model %016X: %s row draws it but %d of its %d draws carry the static-instance word"
                        % (name, what, len(static_draws), draws))
    return problems


# CInstanceModelCRWin10's ten descriptors (cr_shapes.gen.cpp); the payloads follow the header packed by count,
# each at its element's alignment. Slot 2 is the asset pool every row's instance index points into.
INSTANCE_MODEL_DESCS = [0, 56, 120, 176, 232, 288, 344, 400, 456, 512]
INSTANCE_MODEL_HEADER_BYTES = 568
INSTANCE_MODEL_POOL = 2
# CStaticInstanceModelCRWin10 is laid out the same way with twelve; the last holds the rows, each naming its model.
STATIC_MODEL_DESCS = INSTANCE_MODEL_DESCS + [568, 624]
STATIC_MODEL_HEADER_BYTES = 680
STATIC_ROW_BYTES, STATIC_ROW_ASSET = 88, 32


def instance_table_slots(data, header_bytes, descs):
    """[(offset, count, stride)] of the table's payloads."""
    cursor, slots = header_bytes, []
    for desc in descs:
        size, = struct.unpack_from("<Q", data, desc + 8)
        capacity, count = struct.unpack_from("<QQ", data, desc + 40)
        stride = size // capacity if capacity else 0
        if stride:
            cursor += -cursor % min(8, stride & -stride)
        slots.append((cursor, count, stride))
        cursor += count * stride
    return slots


def instance_model_assets(data):
    at, count, stride = instance_table_slots(data, INSTANCE_MODEL_HEADER_BYTES, INSTANCE_MODEL_DESCS)[INSTANCE_MODEL_POOL]
    if count == 0:   # a level with no dynamic instance models: the table is its header alone
        return ()
    if stride != 8 or at + 8 * count > len(data):
        raise ValueError("%s's asset pool does not fit its file" % DYNAMIC_INSTANCE_TABLE)
    return struct.unpack_from("<%dQ" % count, data, at)


def static_row_assets(data):
    """The models the table's rows draw. Its asset pool can also list models no row draws: LoadAssets counts
    the rows of each and skips those, as in 11 stock levels (mpl_arena_a lists 17)."""
    at, count, stride = instance_table_slots(data, STATIC_MODEL_HEADER_BYTES, STATIC_MODEL_DESCS)[-1]
    if count and (stride != STATIC_ROW_BYTES or at + stride * count != len(data)):
        raise ValueError("%s's rows do not end at the end of the file" % STATIC_INSTANCE_TABLE)
    return {struct.unpack_from("<Q", data, at + STATIC_ROW_BYTES * i + STATIC_ROW_ASSET)[0] for i in range(count)}


def instance_rows_self_test(check):
    """A model is static only when a static row draws it, not when the static table merely lists it."""
    movable, fixed, level = 0xBE00000000000001, 0x7500000000000002, 1

    def table(header_bytes, descs, payloads):
        data = bytearray(header_bytes)
        for slot, (rows, stride) in payloads.items():
            struct.pack_into("<Q", data, descs[slot] + 8, len(rows) * stride)
            struct.pack_into("<QQ", data, descs[slot] + 40, len(rows), len(rows))
            data += b"".join(rows)
        return bytes(data)

    class Keys:
        model, load_list = "model", "load list"
        name = staticmethod(lambda t: t)

    class Tables:
        def __init__(self, drawn):
            pool = [struct.pack("<Q", m) for m in (movable, fixed)]
            rows = [struct.pack("<32xQ48x", m) for m in drawn]
            self.entries = {
                (STATIC_INSTANCE_TABLE, level): table(STATIC_MODEL_HEADER_BYTES, STATIC_MODEL_DESCS,
                                                      {INSTANCE_MODEL_POOL: (pool, 8), 11: (rows, STATIC_ROW_BYTES)}),
                (DYNAMIC_INSTANCE_TABLE, level): table(INSTANCE_MODEL_HEADER_BYTES, INSTANCE_MODEL_DESCS,
                                                       {INSTANCE_MODEL_POOL: (pool[:1], 8)}),
                ("model", movable): bytes(MODEL_HEADER_BYTES), ("model", fixed): bytes(MODEL_HEADER_BYTES)}

        def read(self, key):
            return self.entries[key]

    def drawn_by_both(drawn):
        return [p for p in instance_class_problems(Tables(drawn), level, Keys) if "both a movable and a static" in p]

    check(not drawn_by_both([fixed]), "a movable model the static table only lists passes")
    check(len(drawn_by_both([fixed, movable])) == 1, "a movable model a static row also draws is refused")


def instance_class_problems(package, level, keys):
    """Every model a CInstanceModelCR row draws is on the level's load list (CBaseInstanceModelCS::LoadAssets
    loads each by name), and a model the map ships is built for the one instance table that draws it."""
    models = {n for t, n in package.entries if t == keys.model}
    problems, drawn = [], {}
    for t, n in package.entries:
        table = keys.name(t)
        if n != level or table not in (DYNAMIC_INSTANCE_TABLE, STATIC_INSTANCE_TABLE):
            continue
        data = package.read((t, n))
        if table == DYNAMIC_INSTANCE_TABLE:
            assets = instance_model_assets(data)
            listed = ({name for type_hash, name in load_list_entries(package.read((keys.load_list, level)))
                       if type_hash == keys.model} if (keys.load_list, level) in package.entries else set())
            for asset in assets:
                if asset not in listed:
                    problems.append("%s draws model %016X, which the level's load list does not name and the map does "
                                    "not ship; the game crashes loading the level (L20)" % (table, asset))
            drawn_here = models.intersection(assets)
        else:
            drawn_here = models & static_row_assets(data)
        for model in drawn_here:
            drawn.setdefault(model, set()).add(table == DYNAMIC_INSTANCE_TABLE)
    for model, kinds in sorted(drawn.items()):
        if len(kinds) == 2:
            problems.append("model %016X is drawn by both a movable and a static row; the game builds the two "
                            "differently" % model)
            continue
        problems += model_class_problems(model, package.read((keys.model, model)), kinds.pop())
    return problems


def u64_words(data):
    return memoryview(data)[:len(data) // 8 * 8].cast("Q")


def reference_nodeids(path, keys):
    """The actor nodeids of a reference map's own level."""
    with zipfile.ZipFile(path) as z:
        manifest = json.loads(z.read("manifest.json").decode("utf-8"))
        package = Package(z, manifest["adds"]["package"])
        return frozenset(actor_nodeids(package.read((keys.actor_table, int(manifest["level_hash"], 16)))))


def check_refs(z, manifest, keys, reference_ids):
    """(problems, warnings, notes) for the map's own-level resources. Problems are hard failures."""
    problems, warnings, notes = [], [], []
    package = Package(z, manifest["adds"]["package"])
    level = int(manifest["level_hash"], 16)
    own = {t for t, n in package.entries if n == level}
    if keys.component_space not in own and keys.actor_table not in own:
        return problems, warnings, notes   # override-only map: no level of its own
    for t in (keys.component_space, keys.actor_table):
        if t not in own:
            problems.append("the package has no %s for its own level" % keys.name(t))
    if problems:
        return problems, warnings, notes

    space = package.read((keys.component_space, level))
    count, = struct.unpack_from("<Q", space, 56)
    entries = list(struct.iter_unpack("<QQ", space[64:64 + 16 * count]))
    if len(entries) != count:
        problems.append("%s is shorter than its %d entries" % (COMPONENT_SPACE, count))
    for key, resource in entries:
        type_hash = keys.type_of_key.get(key)
        if type_hash is None:
            problems.append("the component space declares system key %016X, which names no known CR type" % key)
        elif (type_hash, resource) not in package.entries:
            problems.append('the level declares %s but the package lacks it; the game stops with '
                            '"Cannot find resource 0x%016X:0x%016X"' % (keys.name(type_hash), type_hash, resource))
    # The engine streams every file the level's load list names (carchiveloader.cpp:981); one of the
    # level's own that the package lacks stops the load like an undeclared table.
    if keys.load_list in own:
        unlisted = {}
        for type_hash, name in load_list_entries(package.read((keys.load_list, level))):
            if name == level and (type_hash, name) not in package.entries:
                unlisted[type_hash] = unlisted.get(type_hash, 0) + 1
        for type_hash, n in sorted(unlisted.items(), key=lambda item: keys.name(item[0])):
            problems.append("the level's load list names %s (%d entries) but the package lacks it; the game stops with "
                            '"Cannot find resource 0x%016X:0x%016X"' % (keys.name(type_hash), n, type_hash, level))
    else:
        problems.append("the package has no %s for its own level" % LOAD_LIST)
    declared = {key for key, _ in entries}
    shipped_crs = sorted((t for t in own if t in keys.key_of_type), key=keys.name)
    for t in shipped_crs:
        if keys.key_of_type[t] not in declared:
            problems.append("the package ships %s but the component space does not declare it, so the game never loads it"
                            % keys.name(t))

    # R8: a declared system that looks another up when it initializes needs that one declared too, even
    # with no records of its own (system_requirements.cpp, from the engine's raise sites).
    for dependent, required, dependent_name, required_name in keys.requirements:
        if dependent in declared and required not in declared:
            problems.append('the level declares %s, which needs %s when it starts, but does not declare %s; the game stops '
                            'with "0x%016X not found in gamespace" (ccomponentsystem.h)'
                            % (dependent_name, required_name, required_name, required))

    for (type_hash, name) in sorted(package.entries):
        if type_hash == keys.model:
            problems += model_row_problems(name, package.read((type_hash, name)))
    problems += instance_class_problems(package, level, keys)

    ids = actor_nodeids(package.read((keys.actor_table, level)))
    for t in shipped_crs:
        owners = record_owners(package.read((t, level)), ids, reference_ids)
        if owners is None:
            warnings.append("%s: the record owners could not be located, so they were not checked" % keys.name(t))
            continue
        orphans = [o for o in owners if o >= 1 << 40 and o not in ids]
        if orphans:
            problems.append("%s: %d of %d records belong to actors missing from the actor table (first %016X)"
                            % (keys.name(t), len(orphans), len(owners), orphans[0]))

    if reference_ids:
        deleted = reference_ids - ids
        counts = {}
        for t in sorted(own - {keys.actor_table}, key=keys.name):
            words = u64_words(package.read((t, level)))
            if deleted.isdisjoint(words):
                continue
            hits = [(i * 8, v) for i, v in enumerate(words) if v in deleted]
            name = keys.name(t)
            counts[name] = len(hits)
            what = "%d references to %d actors missing from the actor table (first %016X at byte %d)" % (
                len(hits), len({v for _, v in hits}), hits[0][1], hits[0][0])
            if name in FATAL_REFERENCE_TYPES:
                problems.append("%s holds %s; the game stops with %s" % (name, what, FATAL_REFERENCE_TYPES[name]))
            else:
                warnings.append("%s holds %s" % (name, what))
        notes.append("dangling reference actors by type: " +
                     (", ".join("%s %d" % item for item in counts.items()) if counts else "none"))
    return problems, warnings, notes
