#include <ui/object_names.hpp>
#include <set>
// U2: a stock canvas kiosk enters another level through the editor's kit path, and every piece it brings
// equals stock byte for byte apart from its transform and its ids.
#include <ui/controller.hpp>
#include <ui/session.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/document-model/document.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/importers/stock_level.hpp>
#include <echo/assembler/canvas_stage.hpp>
#include <echo/assembler/carried_stage.hpp>
#include <echo/assembler/package.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/kit_closure.hpp>
#include <ui/map_builder.hpp>
#include <ui/canvas_rows.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/screen_edits.hpp>
#include <ui/screen_catalog.hpp>
#include <echo/importers/resource_closure.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/spec-registry/registry.hpp>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <optional>
#include <echo/persistence/project.hpp>
#include <echo/persistence/stock_kiosks.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <variant>
#include <vector>

using namespace echo;

namespace {

int g_passed = 0, g_failed = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    (ok ? g_passed : g_failed)++;
}

void install_canvases(const std::filesystem::path& corpus) {
    static std::map<u64, std::vector<u8>> store;
    static ui::ScreenModelCache           views([](u64 id) {
        const auto it = store.find(id);
        return it != store.end() ? &it->second : nullptr;
    });
    std::vector<u64> ids;
    for (const auto& [id, file] : canvas_files(corpus)) {
        std::ifstream in(file, std::ios::binary);
        store[id].assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        ids.push_back(id);
    }
    ui::screen_edits::set_canvas_source([](u64 id) {
        const auto it = store.find(id);
        return it != store.end() ? std::optional(it->second) : std::nullopt;
    }, std::move(ids));
    ui::gamemode::set_screen_view_source([](const model::Document& doc, u64 shown) { return views.view(doc, shown); });
}


void print(std::span<const Diagnostic> diags) {
    for (const Diagnostic& d : diags) std::printf("       %s: %s\n", d.code.c_str(), d.message.c_str());
}

std::string hex16(u64 v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::optional<u64> held_u64(const model::FieldValue& value) {
    if (const auto* sym = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*sym);
    if (const auto* raw = std::get_if<u64>(&value.v)) return *raw;
    return std::nullopt;
}

std::string type_name(const model::ComponentInstance& c) {
    const codecs::CrEmitter* e = codecs::cr_emitter_for_system(c.system);
    return e ? std::string(e->type_name) : hex16(static_cast<u64>(c.system));
}

bool same_bytes(const model::FieldValue& a, const model::FieldValue& b) {
    if (a.kind != b.kind || a.v.index() != b.v.index()) return false;
    return std::visit([&](const auto& x) {
        using T = std::decay_t<decltype(x)>;
        const T& y = std::get<T>(b.v);
        if constexpr (std::is_same_v<T, std::vector<u8>>) return x == y;
        else return std::memcmp(&x, &y, sizeof(T)) == 0;
    }, a.v);
}

std::string describe(const model::FieldValue& v) {
    if (const std::optional<u64> held = held_u64(v)) return hex16(*held);
    if (const auto* bytes = std::get_if<std::vector<u8>>(&v.v)) return std::to_string(bytes->size()) + " bytes";
    return "variant " + std::to_string(v.v.index()) + " kind " + std::to_string(static_cast<int>(v.kind));
}

struct Ids { std::unordered_set<u64> stock, placed; };

// A value may differ only where stock names a kiosk piece and the copy names an inserted one.
bool same_value(const model::FieldValue& a, const model::FieldValue& b, const Ids& ids) {
    if (same_bytes(a, b)) return true;
    const std::optional<u64> x = held_u64(a), y = held_u64(b);
    return a.v.index() == b.v.index() && x && y && ids.stock.contains(*x) && ids.placed.contains(*y);
}

// Two actor-table columns are placement, not content: the slot is the row the copy takes in the
// target level, and kit insertion resets the name symbol to unset (clear_placement_extras) because a
// stock name is unique to its source actor. Every other column must match stock.
bool placement_column(const model::ComponentInstance& c, FieldId field, const model::FieldValue& copy) {
    // The slot is the row the copy takes in its target table, so it can never match stock.
    if (field == codecs::slot_field()) return true;
    if (c.system != codecs::actor_extras_system()) return false;
    const auto* name = std::get_if<Symbol64>(&copy.v);
    return field == codecs::actor_extra_field(codecs::ActorExtra::NameSymbol) && name
        && static_cast<u64>(*name) == static_cast<u64>(codecs::kUnsetSymbol);
}

std::vector<const model::ComponentInstance*> compared_components(const model::Actor& a) {
    std::vector<const model::ComponentInstance*> out;
    for (const model::ComponentInstance& c : a.components) {
        if (type_name(c).rfind("CTransformCR", 0) != 0) out.push_back(&c);
    }
    return out;
}

// Empty when equal; otherwise the first difference, in words.
std::string first_difference(const model::Actor& stock, const model::Actor& placed, const Ids& ids) {
    const auto a = compared_components(stock), b = compared_components(placed);
    if (a.size() != b.size()) return "stock has " + std::to_string(a.size()) + " components, the copy " + std::to_string(b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        const std::string name = type_name(*a[i]);
        if (a[i]->system != b[i]->system) return name + " stands where the copy has " + type_name(*b[i]);
        if (static_cast<u64>(a[i]->instance_name) != static_cast<u64>(b[i]->instance_name)) return name + " instance name differs";
        if (a[i]->fields.size() != b[i]->fields.size()) return name + " field count differs";
        for (std::size_t f = 0; f < a[i]->fields.size(); ++f) {
            if (a[i]->fields[f].first == b[i]->fields[f].first && placement_column(*b[i], b[i]->fields[f].first, b[i]->fields[f].second)) continue;
            if (a[i]->fields[f].first != b[i]->fields[f].first || !same_value(a[i]->fields[f].second, b[i]->fields[f].second, ids)) {
                return name + " field " + std::to_string(f) + " (id " + std::to_string(static_cast<u32>(a[i]->fields[f].first)) + ") differs: stock "
                     + describe(a[i]->fields[f].second) + ", copy " + describe(b[i]->fields[f].second);
            }
        }
    }
    return {};
}

void drop_a_button(std::vector<model::Actor>& placed) {
    for (model::Actor& a : placed) {
        for (auto it = a.components.begin(); it != a.components.end(); ++it) {
            if (type_name(*it).rfind("CR15ButtonInteractCR", 0) == 0) {
                std::printf("       mutant: dropped %s from %s\n", type_name(*it).c_str(), hex16(static_cast<u64>(a.nodeid)).c_str());
                a.components.erase(it);
                return;
            }
        }
    }
}

}  // namespace

// --library (SCREENUI P5): "Add to this level" from the Screens page library, with a donor on another level. The
// screen comes from mpl_lobby_b2's world screens that mpl_arena_a does not load, is added to arena, exports, and its
// canvas reaches the exported load list through the closure (a control export without it does not list it).
struct ListedCanvas {
    bool                ok{};
    importers::LoadList list;
};

ListedCanvas listed_export(const ui::EditorController& c, const importers::CorpusResources& corpus, std::span<const u64> opened) {
    ListedCanvas out;
    Result<std::vector<model::CarriedBlob>> blobs = persist::resolve_carried(c.session().carried(), corpus.root());
    if (!blobs.has_value()) return print(blobs.diagnostics()), out;
    std::unique_ptr<model::CarriedFile> storage;
    Result<importers::LoadListReport> report = importers::extend_load_list(blobs.value(), storage, c.document(), corpus, "mpl_arena_a", "", opened);
    if (!report.has_value()) return print(report.diagnostics()), out;
    const auto type = static_cast<ResourceTypeHash>(rad_hash(registry::kArchiveType));
    for (const model::CarriedBlob& b : blobs.value()) {
        if (b.file->type != type) continue;
        Result<importers::LoadList> list = importers::decode_load_list(b.bytes);
        if (!list.has_value()) return print(list.diagnostics()), out;
        out.list = std::move(list.value());
        out.ok = true;
    }
    return out;
}

bool lists_name(const importers::LoadList& list, u64 name) {
    return std::any_of(list.entries.begin(), list.entries.end(), [&](const auto& e) { return e.second == name; });
}

bool shows_canvas(const model::Document& doc, ActorId actor, u64 canvas) {
    const ui::CanvasRowSet rows = ui::canvas_rows(doc);
    return std::any_of(rows.rows.begin(), rows.rows.end(), [&](const ui::CanvasRow& r) { return r.actor == actor && r.canvas == canvas; });
}

void library_add(const std::filesystem::path& corpus, std::span<const std::string> names, const std::filesystem::path& out) {
    const std::string target = "mpl_arena_a";
    std::filesystem::create_directories(out);
    ui::EditorController c;
    c.session().set_corpus(corpus);
    const Status opened_level = c.open_stock_level(corpus, target);
    print(opened_level.diagnostics());
    check(c.session().is_open(), "library: " + target + " opens");
    if (!c.session().is_open()) return;
    const std::vector<u64> opened = importers::row_values(c.document());
    Result<std::shared_ptr<const importers::CorpusResources>> resources = importers::CorpusResources::shared(corpus);
    check(resources.has_value(), "library: the corpus resources open");
    if (!resources.has_value()) return;

    std::vector<std::string> search{target};
    for (const std::string& n : names)
        if (n != target) search.push_back(n);
    const std::vector<u64> target_names = ui::level_archive_names(corpus, target);
    check(!target_names.empty(), "library: " + target + "'s archive lists its resources");
    // World screens of other levels that arena does not load, the last rows first: under the any-row mutant the donor
    // is then an actor of another canvas. A kit can build and still not place, so each candidate is tried on a probe.
    std::vector<persist::StockButtonPick> donors;
    u64 canvas = 0;
    std::size_t tried_total = 0, refused = 0;
    std::map<std::string, std::unique_ptr<importers::LoadedLevel>> loaded;
    for (const std::string& level : {std::string("mpl_lobby_b2"), std::string("mpl_combat_dyson"), std::string("mpl_lobby_b_combat"), std::string("mpl_tutorial_lobby")}) {
        if (!donors.empty()) break;
        Result<std::unique_ptr<importers::LoadedLevel>> doc = importers::import_level_document(corpus, level);
        if (!doc.has_value()) continue;
        const ui::CanvasRowSet level_rows = ui::canvas_rows(doc.value()->doc);
        loaded[level] = std::move(doc.value());
        std::unordered_set<u64> tried;
        for (auto it = level_rows.rows.rbegin(); it != level_rows.rows.rend() && donors.empty(); ++it) {
            const ui::CanvasRow& row = *it;
            if (row.mode != ui::CanvasMode::Free || row.placement != ui::CanvasPlacement::World || row.canvas == 0) continue;
            if (std::find(target_names.begin(), target_names.end(), row.canvas) != target_names.end() || !tried.insert(row.canvas).second) continue;
            ++tried_total;
            Status skipped;
            Result<std::vector<persist::StockButtonPick>> found = ui::EditorController::find_library_screen(corpus, row.canvas, search, skipped);
            if (!found.has_value()) {
                ++refused;
                continue;
            }
            ui::EditorController probe;
            probe.session().set_corpus(corpus);
            const Status placed = probe.open_stock_level(corpus, target).ok() ? probe.add_library_screen(found.value(), Trs{}, true) : Status{};
            if (!placed.ok() || !probe.session().is_open()) {
                ++refused;
                std::printf("       %s %s refused: %s\n", level.c_str(), hex16(row.canvas).c_str(),
                            placed.diagnostics().empty() ? "-" : placed.diagnostics().front().message.c_str());
                continue;
            }
            donors = std::move(found.value());
            canvas = row.canvas;
        }
    }
    const std::optional<persist::StockButtonPick> pick = donors.empty() ? std::nullopt : std::optional(donors.front());
    check(pick.has_value(), "library: a world screen another level holds and " + target + " does not load is added from the library (" +
                                std::to_string(tried_total) + " tried, " + std::to_string(refused) + " refused)");
    if (!pick) return;
    std::printf("       library canvas %s: donor %s\n", hex16(canvas).c_str(), pick->button.title.c_str());
    check(pick->button.level != target, "library: the donor is on another level (" + pick->button.level + ")");
    if (!loaded.contains(pick->button.level)) {
        Result<std::unique_ptr<importers::LoadedLevel>> extra = importers::import_level_document(corpus, pick->button.level);
        if (extra.has_value()) loaded[pick->button.level] = std::move(extra.value());
    }
    const auto donor_doc = loaded.find(pick->button.level);
    const model::Actor* donor_actor = donor_doc != loaded.end() && donor_doc->second
                                          ? model::find_actor_by_nodeid(donor_doc->second->doc, static_cast<ActorNameHash>(pick->button.actor)) : nullptr;
    check(donor_actor != nullptr && shows_canvas(donor_doc->second->doc, donor_actor->id, canvas),
          "library: the donor actor shows the library canvas " + hex16(canvas));

    const ListedCanvas control = listed_export(c, *resources.value(), opened);
    check(control.ok && !lists_name(control.list, canvas), "library: control: " + target + " exported without the screen does not list its canvas");

    std::unordered_set<u64> before;
    for (const model::Actor& a : c.document().actors) before.insert(static_cast<u64>(a.nodeid));
    Trs at;
    at.pos = {2.f, 1.5f, -6.f};
    const Status added = c.add_library_screen(donors, at, true);
    print(added.diagnostics());
    check(added.ok(), "library: Add to this level adds the screen from " + pick->button.level);
    std::size_t pieces = 0;
    bool copy_shows = false;
    for (const model::Actor& a : c.document().actors) {
        if (before.contains(static_cast<u64>(a.nodeid))) continue;
        ++pieces;
        copy_shows = copy_shows || shows_canvas(c.document(), a.id, canvas);
    }
    check(pieces > 0 && copy_shows, "library: " + std::to_string(pieces) + " pieces added, one shows the library canvas");

    ui::ExportOptions options;
    options.map_name = "emk2_library_add";
    options.output = out / "emk2_library_add.kfclvl";
    Result<ui::BuiltMap> built = ui::build_map_file(c.session(), options, "library add test");
    print(built.diagnostics());
    check(built.has_value(), "library: the level with the added screen exports");
    const ListedCanvas listed = listed_export(c, *resources.value(), opened);
    check(listed.ok && lists_name(listed.list, canvas), "library: the export's load list names the library canvas " + hex16(canvas));
    if (listed.ok) {
        Result<std::vector<importers::Entry>> missing =
            importers::missing_closure_entries(*resources.value(), listed.list, static_cast<u64>(rad_hash(target)), 0, c.document(), opened);
        if (!missing.has_value()) print(missing.diagnostics());
        check(missing.has_value() && missing.value().empty(),
              "library: every closure entry of the added screen is loaded (" + std::to_string(missing.has_value() ? missing.value().size() : 0) + " missing)");
    }

    // A canvas only the pre-map main menu loads (S4's, L24) has no level donor: refused with the reason.
    Status skipped;
    Result<std::vector<persist::StockButtonPick>> menu_only = ui::EditorController::find_library_screen(corpus, 0x9162798FE38F0CB1ull, search, skipped);
    check(!menu_only.has_value() && !menu_only.diagnostics().empty() && menu_only.diagnostics().front().code == "SCREEN.LIBRARY_NO_DONOR",
          "library: a main-menu-only canvas is refused SCREEN.LIBRARY_NO_DONOR");
}

// KIOSK2: every kiosk the Library offers brings its scripts and every object they name, a picture brings none, and a
// second one can stand in the same map.
void offered_kiosks(const std::filesystem::path& corpus, const std::filesystem::path& table, const std::vector<std::string>& names) {
    Result<std::vector<persist::LibraryKiosk>> offered = persist::read_library_kiosks(table, names);
    if (!offered.has_value()) print(offered.diagnostics());
    check(offered.has_value() && !offered.value().empty(), "the Library's kiosk list reads");
    if (!offered.has_value()) return;
    ui::EditorController c;
    c.session().set_corpus(corpus);
    check(c.open_stock_level(corpus, "mpl_arena_a").ok(), "the arena opens");
    if (!c.session().is_open()) return;
    const std::vector<u64> opened = importers::row_values(c.document());
    std::map<std::string, std::unique_ptr<importers::LoadedLevel>> levels;
    for (const persist::LibraryKiosk& k : offered.value()) {
        const std::string& title = k.kiosk.title;
        if (!levels.contains(k.kiosk.level)) {
            Result<std::unique_ptr<importers::LoadedLevel>> loaded = importers::import_level_document(corpus, k.kiosk.level);
            levels[k.kiosk.level] = loaded.has_value() ? std::move(loaded.value()) : nullptr;
        }
        if (levels[k.kiosk.level] == nullptr) {
            check(false, title + ": its level reads");
            continue;
        }
        const model::Document& source = levels[k.kiosk.level]->doc;
        Result<kits::Kit> kit = k.picture ? persist::kiosk_picture_kit(source, k.kiosk) : persist::working_kiosk_kit(source, k.kiosk);
        if (!kit.has_value()) {
            print(kit.diagnostics());
            check(false, title + ": it can be built");
            continue;
        }
        std::unordered_set<u64> members;
        for (const kits::Member& m : kit.value().members) members.insert(m.nodeid);
        std::size_t scripts = 0, outside = 0;
        for (const kits::Script& script : kit.value().scripts) {
            if (script.asset == 0) continue;   // a picture's note that its scripts stay behind
            ++scripts;
            for (const u64 named : persist::script_actordata_targets(source, script.host, script.asset)) outside += !members.contains(named);
        }
        check((scripts == 0) == k.picture && outside == 0,
              title + ": " + std::to_string(scripts) + " scripts, " + std::to_string(outside) + " objects they name left behind");
        for (const f32 x : {3.f, 7.f}) {
            const std::size_t before = c.document().actors.size();
            Trs at;
            at.pos = {x, 1.5f, -7.f};
            const Status added = c.add_library_kiosk(k, at);
            if (!added.ok()) print(added.diagnostics());
            check(added.ok() && c.document().actors.size() == before + members.size(), title + (x < 5.f ? ": it is placed whole" : ": a second one is placed whole"));
        }
    }
    Result<std::shared_ptr<const importers::CorpusResources>> resources = importers::CorpusResources::shared(corpus);
    check(resources.has_value(), "the corpus resources open");
    if (!resources.has_value()) return;
    const ListedCanvas listed = listed_export(c, *resources.value(), opened);
    check(listed.ok, "the arena with every kiosk twice exports its load list");
    if (!listed.ok) return;
    Result<std::vector<importers::Entry>> missing =
        importers::missing_closure_entries(*resources.value(), listed.list, static_cast<u64>(rad_hash("mpl_arena_a")), 0, c.document(), opened);
    if (!missing.has_value()) print(missing.diagnostics());
    check(missing.has_value() && missing.value().empty(), "every file the kiosks use is loaded by the map");
}

// `level` open with the editor's Duplicate: a screen the open map already holds is placed as a copy of it.
void open_with_duplicate(ui::EditorController& c, const std::filesystem::path& corpus, const std::string& level) {
    c.session().set_corpus(corpus);
    ui::EditOps ops;
    ops.duplicate = [&c](const model::Document& d, std::span<const ActorId> ids) { return persist::author_duplicate(d, ids, c.session().map_name()); };
    ops.compound  = [](std::vector<persist::AuthoredCommand> parts, std::string label) { return persist::author_compound(std::move(parts), std::move(label)); };
    c.set_edit_ops(std::move(ops));
    check(c.open_stock_level(corpus, level).ok(), level + " opens");
}

// Every shape New screen offers can be placed from the shipped list, with no search through the game's levels first:
// only the level the screen is copied from is read.
void offered_screens(const std::filesystem::path& corpus) {
    using Clock = std::chrono::steady_clock;
    namespace se = ui::screen_edits;
    const auto ms_since = [](Clock::time_point t) { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count(); };
    ui::EditorController c;
    open_with_duplicate(c, corpus, "mpl_arena_a");
    check(!se::shapes().empty(), "New screen offers " + std::to_string(se::shapes().size()) + " shapes");
    if (!c.session().is_open()) return;
    Trs at;
    at.pos = {0.f, 2.f, 0.f};
    for (const se::ScreenShape& shape : se::shapes()) {
        at.pos.x += 3.f;
        const Clock::time_point asked = Clock::now();
        Result<ActorId>         made = se::new_screen(c, at, false, shape.key);
        if (!made.has_value() && made.diagnostics().front().code == "E_BUSY") {
            se::wait_for_survey();
            const auto loaded = ms_since(asked);
            made = se::new_screen(c, at, false, shape.key);
            std::printf("       %s: its level loaded in %lld ms, placed after %lld ms\n", shape.key.c_str(), static_cast<long long>(loaded), static_cast<long long>(ms_since(asked)));
        } else {
            std::printf("       %s: placed after %lld ms\n", shape.key.c_str(), static_cast<long long>(ms_since(asked)));
        }
        if (!made.has_value()) print(made.diagnostics());
        const model::Actor* screen = made.has_value() ? model::find_actor(c.document(), made.value()) : nullptr;
        const std::optional<ui::gamemode::ScreenCanvas> row = screen != nullptr ? ui::gamemode::screen_canvas_row(c.document(), *screen) : std::nullopt;
        check(row && model::canvas_source(c.document(), row->shown) == shape.canvas, shape.key + ": the screen is placed and shows the listed canvas");
        // The game fails the level when a pressable screen has no surface of its own (cr15pointerinterfacecs.cpp:80).
        if (screen == nullptr || !codecs::actor_takes_button_presses(*screen)) continue;
        const std::vector<ui::PointerMeshRow> meshes = ui::pointer_meshes(c.document());
        check(std::ranges::any_of(meshes, [&](const ui::PointerMeshRow& m) { return m.actor == static_cast<u64>(screen->nodeid) && m.width > 0.f && m.height > 0.f; }),
              shape.key + ": the screen takes buttons and has the surface the game draws it on");
    }
    // This shape is the arena's pause screen, whose script switches it off while the match runs.
    Result<ActorId> blank = se::new_screen(c, at, true, "1024x512");
    print(blank.diagnostics());
    const model::Actor* own_screen = blank.ok() ? model::find_actor(c.document(), blank.value()) : nullptr;
    check(own_screen != nullptr && std::ranges::find(own_screen->components, codecs::system_of_type("CScriptCRWin10"), &model::ComponentInstance::system) == own_screen->components.end(),
          "a blank screen carries no script of the game's");
}

// A lobby map saved before CR15PointerMeshCR had a layout carries the kiosks' rows; a screen with buttons added since
// has its row in the model. The game refuses the level when either is missing.
void carried_pointer_meshes_joined() {
    constexpr u64 kKiosk = 0xA1, kDeletedKiosk = 0xB2, kAddedScreen = 0xC3;
    const auto table_of = [](std::initializer_list<u64> owners) {
        const u64       rows = owners.size();
        const u64       header[7] = {0, rows * 80, 0, u64{1} << 32, 0, rows, rows};
        std::vector<u8> bytes(56 + rows * 80);
        std::memcpy(bytes.data(), header, sizeof header);
        std::size_t at = 56;
        for (const u64 owner : owners) {
            const u64 name = owner + 1;
            std::memcpy(bytes.data() + at, &name, 8);
            std::memcpy(bytes.data() + at + 8, &owner, 8);
            at += 80;
        }
        return bytes;
    };
    model::Document doc;
    for (const u64 nodeid : {kKiosk, kAddedScreen}) {
        model::Actor& actor = doc.actors.emplace_back();
        actor.id = static_cast<ActorId>(static_cast<u32>(nodeid));
        actor.nodeid = static_cast<ActorNameHash>(nodeid);
    }
    model::CarriedFile file;
    file.type_name = "CR15PointerMeshCRWin10";
    file.type = static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(file.type_name)));
    model::CarriedBlob blob{&file, table_of({kKiosk, kDeletedKiosk}), {}};
    file.size = blob.bytes.size();

    BuilderState builder;
    CtxState     ctx(doc, builder);
    ctx.pkg().add(file.type, kSelfNamed, codecs::kNoSpec, table_of({kAddedScreen}));
    emit_carried(std::span(&blob, 1), ctx, {}, {});
    print(ctx.diagnostics);
    check(builder.artifacts.size() == 1 && builder.artifacts[0].bytes == table_of({kKiosk, kAddedScreen}),
          "an older map's kiosk surfaces and an added screen's ship in one table, without the deleted kiosk's");
}

// Drops the screens that refuse to be placed on a map, and the shapes left with none.
void keep_placeable(ui::EditorController& c, ui::screen_edits::NewScreenList& list) {
    for (std::size_t i = list.shapes.size(); i-- > 0;) {
        std::erase_if(list.donors[i], [&](const persist::StockButtonPick& donor) {
            const Status placed = c.add_library_screen(std::span(&donor, 1), Trs{}, true);
            if (!placed.ok()) std::printf("dropped %s\n", list.shapes[i].key.c_str()), print(placed.diagnostics());
            return !placed.ok();
        });
        if (!list.donors[i].empty()) continue;
        list.shapes.erase(list.shapes.begin() + static_cast<std::ptrdiff_t>(i));
        list.donors.erase(list.donors.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

bool make_new_screens(const std::filesystem::path& corpus, const std::filesystem::path& roster, const std::filesystem::path& file) {
    ui::EditorController c;
    c.session().set_corpus(corpus);
    Result<ui::screen_edits::NewScreenList> list = ui::screen_edits::survey_new_screens(c, roster);
    if (!list.has_value()) {
        print(list.diagnostics());
        return false;
    }
    // Two maps: a screen the open map holds is duplicated, any other is copied from its level.
    for (const char* level : {"mpl_arena_a", "mpl_lobby_b2"}) {
        ui::EditorController map;
        open_with_duplicate(map, corpus, level);
        if (!map.session().is_open()) return false;
        keep_placeable(map, list.value());
    }
    std::ofstream out(file, std::ios::binary);
    ui::screen_edits::write_new_screens(list.value(), out);
    return out.good();
}

// Maps saved before New blank screen dropped the game's script still carry it, which hides the screen in the game.
void older_blank_screens_lose_the_games_script(const std::filesystem::path& corpus) {
    namespace se = ui::screen_edits;
    ui::EditorController c;
    open_with_duplicate(c, corpus, "mpl_arena_a");
    if (!c.session().is_open()) return;
    static const CsNameHash script_system = codecs::system_of_type("CScriptCRWin10");
    const auto script_of = [&](ActorId id) -> std::optional<model::ComponentInstance> {
        const model::Actor* a = model::find_actor(c.document(), id);
        if (a == nullptr) return std::nullopt;
        const auto it = std::ranges::find(a->components, script_system, &model::ComponentInstance::system);
        return it != a->components.end() ? std::optional(*it) : std::nullopt;
    };
    const auto screen = [&](bool blank, const std::string& shape) {
        se::new_screen_ready(c, shape);
        se::wait_for_survey();
        Trs at;
        at.pos = {0.f, 2.f, 0.f};
        Result<ActorId> made = se::new_screen(c, at, blank, shape);
        print(made.diagnostics());
        check(made.ok(), "fixture: a " + shape + " screen");
        return made.ok() ? made.value() : ActorId{};
    };
    std::vector<ActorId> older, taken;
    std::optional<model::ComponentInstance> other_script;
    for (const se::ScreenShape& shape : se::shapes()) {
        if (!se::shape_offered(shape)) continue;
        const ActorId game = screen(false, shape.key);
        const std::optional<model::ComponentInstance> script = script_of(game);
        if (!script) continue;
        const ActorId blank = screen(true, shape.key);
        check(!script_of(blank), "a new blank " + shape.key + " screen carries no script of the game's");
        check(c.add_component(blank, script_system, *script, "As older editors left it").ok(), "fixture: " + shape.key + " with the game's script");
        taken.push_back(game);
        older.push_back(blank);
        if (shape.key != "1024x512") other_script = script;
    }
    check(older.size() >= 2 && other_script, "fixture: " + std::to_string(older.size()) + " offered shapes come with a script of the game's");
    if (!other_script) return;
    const ActorId chosen = screen(true, "1024x512");
    check(c.add_component(chosen, script_system, *other_script, "A script the maker chose").ok(), "fixture: a blank screen with another script");

    const Status told = se::drop_borrowed_scripts(c);
    print(told.diagnostics());
    check(told.ok() && told.diagnostics().size() == 1 && told.diagnostics().front().severity == Severity::Info, "one line says which screens were repaired");
    check(std::ranges::none_of(older, [&](ActorId id) { return script_of(id).has_value(); }), "every older blank screen loses the game's script");
    check(std::ranges::all_of(taken, [&](ActorId id) { return script_of(id).has_value(); }), "a screen taken from the game keeps its script");
    check(script_of(chosen).has_value(), "a script the maker chose stays on a blank screen");
    check(se::drop_borrowed_scripts(c).diagnostics().empty(), "and only once");
    check(c.undo() && std::ranges::all_of(older, [&](ActorId id) { return script_of(id).has_value(); }), "one Undo takes the repair back");

    // The same through a saved map: opening repairs what is open, never the files.
    const std::filesystem::path folder = std::filesystem::temp_directory_path() / "echo_older_blank_screens";
    std::error_code ignored;
    std::filesystem::remove_all(folder, ignored);
    std::filesystem::create_directories(folder);
    const std::filesystem::path map = folder / "older.emk2";
    const auto files = [&] {
        std::map<std::string, std::string> out;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(folder)) {
            if (!entry.is_regular_file()) continue;
            std::ifstream in(entry.path(), std::ios::binary);
            out[entry.path().string()].assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        return out;
    };
    const auto repairs_told = [](const Status& opened) {
        return std::ranges::count(opened.diagnostics(), std::string_view("UI.OPEN.SCREEN_SCRIPT"), [](const Diagnostic& d) { return std::string_view(d.code); });
    };
    // Opening gives the objects new ids; their names stay.
    const auto names_of = [&](const std::vector<ActorId>& ids) {
        std::set<std::string> names;
        for (const ActorId id : ids) names.insert(ui::shown_object_name(*model::find_actor(c.document(), id)));
        return names;
    };
    const auto with_script = [&](const std::set<std::string>& names) {
        return static_cast<std::size_t>(std::ranges::count_if(c.document().actors, [&](const model::Actor& a) { return names.contains(ui::shown_object_name(a)) && script_of(a.id); }));
    };
    const std::set<std::string> repaired = names_of(older);
    std::vector<ActorId> kept_ids = taken;
    kept_ids.push_back(chosen);
    const std::set<std::string> kept = names_of(kept_ids);
    check(with_script(repaired) == older.size() && with_script(kept) == kept_ids.size(), "fixture: every screen has its own name");
    check(c.save_project(map).ok(), "fixture: the older map is saved");
    const auto   saved = files();
    const Status opened = c.open_project(map);
    print(opened.diagnostics());
    check(opened.ok() && repairs_told(opened) == 1 && with_script(repaired) == 0, "opening the saved map repairs it, with one line");
    check(!saved.empty() && files() == saved, "opening writes no file of the map");
    check(with_script(kept) == kept_ids.size(), "the maker's script and the game's own screens stay after opening");
    check(c.undo() && with_script(repaired) == older.size() && c.redo(), "one Undo after opening takes the repair back");
    check(c.save_project(map).ok(), "fixture: the repaired map is saved");
    check(repairs_told(c.open_project(map)) == 0, "a repaired map opens without another repair");
    std::filesystem::remove_all(folder, ignored);
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 3) {
        std::printf("usage: stock_kiosk_tests <corpus> <level_roster.tsv> [--mutant drop-piece]\n");
        return 2;
    }
    const std::filesystem::path corpus = argv[1], roster = argv[2];
    const bool mutant = argc >= 5 && std::string_view(argv[3]) == "--mutant" && std::string_view(argv[4]) == "drop-piece";
    const std::filesystem::path root = roster.parent_path().parent_path();
    _putenv_s("ECHO_KITS_DIR", (root / "data" / "kits").string().c_str());

    Result<std::vector<persist::RosterEntry>> entries = persist::read_level_roster(roster);
    check(entries.has_value() && !entries.value().empty(), "the level roster reads");
    if (!entries.has_value()) return 1;
    persist::install_level_roster(entries.value());
    std::vector<std::string> names;
    std::map<std::string, std::string> parent_of;
    for (const persist::RosterEntry& e : entries.value()) {
        names.push_back(e.name);
        parent_of[e.name] = e.parent_name;
    }
    if (argc >= 5 && std::string_view(argv[3]) == "--library") {
        if (argc >= 7 && std::string_view(argv[5]) == "--mutant" && std::string_view(argv[6]) == "any-row") _putenv_s("ECHO_LIBRARY_ANY_ROW", "1");
        library_add(corpus, names, argv[4]);
        std::printf("\n%d passed, %d failed\n", g_passed, g_failed);
        return g_failed == 0 ? 0 : 1;
    }

    if (argc >= 4 && std::string_view(argv[3]) == "--offered") {
        offered_kiosks(corpus, root / "data" / "ui" / "library_kiosks.tsv", names);
        std::printf("\n%d passed, %d failed\n", g_passed, g_failed);
        return g_failed == 0 ? 0 : 1;
    }

    if (argc >= 4 && std::string_view(argv[3]) == "--new-screens") {
        install_canvases(corpus);
        offered_screens(corpus);
        older_blank_screens_lose_the_games_script(corpus);
        carried_pointer_meshes_joined();
        std::printf("\n%d passed, %d failed\n", g_passed, g_failed);
        return g_failed == 0 ? 0 : 1;
    }
    if (argc >= 5 && std::string_view(argv[3]) == "--make-new-screens") return make_new_screens(corpus, roster, argv[4]) ? 0 : 1;

    Result<std::vector<persist::StockKiosk>> kiosks = persist::read_stock_kiosks(root / "data" / "ui" / "kiosk_wiring.tsv", names);
    if (!kiosks.has_value()) print(kiosks.diagnostics());
    check(kiosks.has_value() && !kiosks.value().empty(),
          "the wiring lists " + std::to_string(kiosks.has_value() ? kiosks.value().size() : 0) + " canvas kiosks on roster levels");
    if (!kiosks.has_value() || kiosks.value().empty()) return 1;

    // The first kiosk that brings a script: canvas, buttons and script are what the menu promises.
    std::map<std::string, std::unique_ptr<importers::LoadedLevel>> levels;
    const persist::StockKiosk* chosen = nullptr;
    std::optional<kits::Kit> kit;
    for (const persist::StockKiosk& k : kiosks.value()) {
        if (!levels.contains(k.level)) {
            if (levels.size() >= 6) break;
            Result<std::unique_ptr<importers::LoadedLevel>> loaded = importers::import_level_document(corpus, k.level);
            if (!loaded.has_value()) {
                print(loaded.diagnostics());
                levels[k.level] = nullptr;
                continue;
            }
            levels[k.level] = std::move(loaded.value());
        }
        if (!levels[k.level]) continue;
        Result<kits::Kit> candidate = persist::stock_kiosk_kit(levels[k.level]->doc, k);
        if (!candidate.has_value()) {
            std::printf("       %s %s: ", k.level.c_str(), k.title.c_str());
            print(candidate.diagnostics());
            continue;
        }
        if (candidate.value().scripts.empty()) continue;
        chosen = &k;
        kit = std::move(candidate.value());
        break;
    }
    check(chosen != nullptr, "a stock kiosk with canvas, buttons and script plans as a kit");
    if (!chosen) return 1;
    const model::Document& stock = levels[chosen->level]->doc;
    std::printf("       %s, %s: actor %s, %zu pieces, %zu scripts\n", chosen->level.c_str(), chosen->title.c_str(),
                hex16(chosen->actor).c_str(), kit->members.size(), kit->scripts.size());

    const std::string target = parent_of[chosen->level].empty() ? chosen->level : parent_of[chosen->level];
    ui::EditorController c;
    c.session().set_corpus(corpus);
    const Status opened = c.open_stock_level(corpus, target);
    if (!opened.ok()) print(opened.diagnostics());
    check(c.session().is_open(), "the target level " + target + " opens");
    if (!c.session().is_open()) return 1;

    std::unordered_set<u64> before;
    for (const model::Actor& a : c.document().actors) before.insert(static_cast<u64>(a.nodeid));
    Trs at;
    at.pos = {3.f, 1.5f, -7.f};
    const Status added = c.add_stock_kiosk(*chosen, at);
    print(added.diagnostics());
    check(added.ok(), "Insert Stock Kiosk adds it through the kit path");

    std::vector<model::Actor> placed;
    for (const model::Actor& a : c.document().actors) {
        if (!before.contains(static_cast<u64>(a.nodeid))) placed.push_back(a);
    }
    check(placed.size() == kit->members.size(),
          "it brings " + std::to_string(placed.size()) + " pieces, stock has " + std::to_string(kit->members.size()));
    if (mutant) drop_a_button(placed);

    Ids ids;
    for (const kits::Member& m : kit->members) ids.stock.insert(m.nodeid);
    for (const model::Actor& a : placed) ids.placed.insert(static_cast<u64>(a.nodeid));
    std::vector<bool> used(placed.size(), false);
    for (const kits::Member& m : kit->members) {
        const model::Actor* original = model::find_actor_by_nodeid(stock, static_cast<ActorNameHash>(m.nodeid));
        std::string why = "no inserted piece";
        bool matched = false;
        for (std::size_t i = 0; original && i < placed.size() && !matched; ++i) {
            if (used[i]) continue;
            const std::string difference = first_difference(*original, placed[i], ids);
            if (difference.empty()) matched = used[i] = true;
            else if (why == "no inserted piece") why = difference;
        }
        check(matched, "kiosk piece " + hex16(m.nodeid) + " equals stock apart from transform and ids" + (matched ? "" : ": " + why));
    }

    // U1a2: the screen edited on one copy of the kiosk ships in the exported map as that copy's own canvas; a
    // second copy keeps the stock canvas.
    bool ignore_canvas = false;
    for (int i = 1; i < argc; ++i) ignore_canvas = ignore_canvas || std::string_view(argv[i]) == "ignore-canvas";
    const auto actor_by_id = [&](ActorId id) -> const model::Actor* {
        for (const model::Actor& a : c.document().actors) {
            if (a.id == id) return &a;
        }
        return nullptr;
    };
    std::optional<ActorId> first_id;
    for (const model::Actor& a : placed) {
        if (!first_id && persist::actor_shown_canvas(a) != 0) first_id = a.id;
    }
    check(first_id.has_value(), "the inserted kiosk has a canvas actor");
    if (!first_id) return 1;
    const u64 stock_canvas = persist::actor_shown_canvas(*actor_by_id(*first_id));

    std::unordered_set<u64> before_second;
    for (const model::Actor& a : c.document().actors) before_second.insert(static_cast<u64>(a.nodeid));
    Trs second_at;
    second_at.pos = {7.f, 1.5f, -7.f};
    check(c.add_stock_kiosk(*chosen, second_at).ok(), "a second copy of the kiosk inserts");
    std::optional<ActorId> second_id;
    for (const model::Actor& a : c.document().actors) {
        if (!before_second.contains(static_cast<u64>(a.nodeid)) && persist::actor_shown_canvas(a) != 0) second_id = a.id;
    }
    check(second_id.has_value() && persist::actor_shown_canvas(*actor_by_id(*second_id)) == stock_canvas,
          "the second copy shows the same stock canvas " + hex16(stock_canvas));
    if (!second_id) return 1;

    const std::map<u64, std::filesystem::path> canvas_paths = canvas_files(corpus);
    std::vector<u8> stock_bytes;
    if (const auto f = canvas_paths.find(stock_canvas); f != canvas_paths.end()) {
        std::ifstream in(f->second, std::ios::binary);
        stock_bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    Result<codecs::CanvasDoc> stock_doc = codecs::decode_canvas(stock_bytes);
    check(stock_doc.ok(), "the kiosk's stock canvas " + hex16(stock_canvas) + " decodes");
    if (!stock_doc.ok()) return 1;
    const auto text_in = [](const codecs::CanvasDoc& doc, u64 element) -> std::string {
        for (const codecs::CanvasElement& e : doc.elements) {
            if (e.name_sym != element) continue;
            for (const codecs::CanvasField& f : e.fields) {
                if (f.path != "text") continue;
                const auto begin = doc.bytes.begin() + f.offset;
                return std::string(begin, std::find(begin, begin + f.width, u8{0}));
            }
        }
        return "<no text field>";
    };
    std::optional<u64> element;
    const std::vector<codecs::CanvasElement>& elements = stock_doc.value().elements;
    for (const codecs::CanvasElement& e : elements) {
        const auto named = std::count_if(elements.begin(), elements.end(), [&](const codecs::CanvasElement& o) { return o.name_sym == e.name_sym; });
        const bool roomy = std::any_of(e.fields.begin(), e.fields.end(), [](const codecs::CanvasField& f) { return f.path == "text" && f.width >= 8; });
        if (!element && named == 1 && roomy) element = e.name_sym;
    }
    check(element.has_value(), "the kiosk's canvas has a uniquely named text element with room for 7 characters");
    if (!element) return 1;

    const std::string new_text = "EDITED";
    const std::string old_text = text_in(stock_doc.value(), *element);
    std::vector<persist::CanvasValue> values;
    values.push_back({*element, "text", model::canvas_text_bytes(new_text)});
    Result<persist::AuthoredCommand> edit = persist::author_actor_canvas_edits(c.document(), *first_id, std::move(values), "Edit screen text");
    print(edit.diagnostics());
    check(edit.ok() && c.submit_command(std::move(edit.value()), "Edit screen text").ok(), "the screen text edit goes in as one command");
    const u64 copy = persist::actor_shown_canvas(*actor_by_id(*first_id));
    check(copy != 0 && copy != stock_canvas, "the edited kiosk's uiasset names its own copy " + hex16(copy));
    check(persist::actor_shown_canvas(*actor_by_id(*second_id)) == stock_canvas, "the other kiosk still names the stock canvas");

    ui::ExportOptions options;
    options.map_name = "u1a2_kiosk_screen";
    options.output = std::filesystem::temp_directory_path() / "u1a2_kiosk_screen.kfclvl";
    if (ignore_canvas) options.canvas_mutant = "ignore-edits";
    Result<ui::BuiltMap> built = ui::build_map_file(c.session(), options, "canvas test");
    print(built.diagnostics());
    check(built.has_value(), "the level with both kiosks exports");
    if (!built.has_value()) return 1;
    const auto shipped_canvas = [&](u64 asset) -> std::optional<std::span<const u8>> {
        for (const auto& r : built.value().map.resources) {
            if (r.type_hash == canvas_resource_type() && r.resource_hash == asset) return r.bytes;
        }
        return std::nullopt;
    };
    const std::optional<std::span<const u8>> copy_bytes = shipped_canvas(copy);
    check(copy_bytes.has_value(), "the map ships the edited kiosk's canvas copy " + hex16(copy) + " as an add");
    if (copy_bytes) {
        Result<codecs::CanvasDoc> decoded = codecs::decode_canvas(*copy_bytes);
        check(decoded.ok(), "the shipped copy decodes");
        const std::string shown = decoded.ok() ? text_in(decoded.value(), *element) : std::string();
        check(shown == new_text, "the copy text reads back \"" + new_text + "\" (got \"" + shown + "\", stock \"" + old_text + "\")");
    }
    check(!shipped_canvas(stock_canvas).has_value(), "the other kiosk's stock canvas is not in the map, so it stays stock");


    // R-SCREEN: New screen copies a real stock screen (no buttons, no scripts) picked from the surveyed levels, and
    // a text added to it ships in its own canvas copy.
    {
        std::vector<std::string> surveyed;
        for (const auto& [name, level] : levels) {
            if (level) surveyed.push_back(name);
        }
        const auto canvas_paths_all = canvas_files(corpus);
        // The product's survey: the first kiosk levels may hold no screen that takes presses, so it reads on.
        Status survey_skipped;
        Result<persist::StockButtonPick> screen_pick = ui::EditorController::survey_stock_screens(corpus, kiosks.value(), roster, survey_skipped);
        print(survey_skipped.diagnostics());
        print(screen_pick.diagnostics());
        if (screen_pick.has_value() && !levels.contains(screen_pick.value().button.level)) {
            Result<std::unique_ptr<importers::LoadedLevel>> loaded = importers::import_level_document(corpus, screen_pick.value().button.level);
            if (loaded.has_value()) levels[screen_pick.value().button.level] = std::move(loaded.value());
            else print(loaded.diagnostics());
        }
        check(screen_pick.has_value(), "New screen picks a stock screen from the surveyed levels ("
                                           + std::to_string(screen_pick.has_value() ? screen_pick.value().surveyed : 0) + " screens)");
        if (screen_pick.has_value()) {
            std::printf("       picked %s on %s, group of %zu\n", screen_pick.value().button.title.c_str(),
                        screen_pick.value().button.level.c_str(), screen_pick.value().group_size);
            const persist::StockKiosk& picked = screen_pick.value().button;
            const auto picked_level = levels.find(picked.level);
            check(picked_level != levels.end() && picked_level->second
                      && persist::stock_kiosk_kit(picked_level->second->doc, picked).ok(),
                  "the picked screen is insertable (its kit builds)");

            // Must-fail: a stock screen that a script outside it names, forced as the pick, is refused and adds nothing.
            std::optional<persist::StockKiosk> shared;
            for (const std::string& name : surveyed) {
                for (const model::Actor& a : levels.at(name)->doc.actors) {
                    if (persist::actor_shown_canvas(a) == 0) continue;
                    persist::StockKiosk screen{name, static_cast<u64>(a.nodeid), 0, "Screen " + a.name, {}};
                    const Result<kits::Kit> screen_kit = persist::stock_kiosk_kit(levels.at(name)->doc, screen);
                    if (!screen_kit.ok() && !screen_kit.diagnostics().empty() && screen_kit.diagnostics().front().code == "KIOSK.SHARED_SCRIPT") {
                        shared = std::move(screen);
                        break;
                    }
                }
                if (shared) break;
            }
            check(shared.has_value(), "a stock screen that a script outside it names exists to force");
            if (shared) {
                const std::size_t actors_before = c.document().actors.size();
                persist::StockButtonPick forced = screen_pick.value();
                forced.button = *shared;
                Trs forced_at;
                forced_at.pos = {7.f, 1.5f, 7.f};
                const Status refused_screen = c.add_stock_screen(forced, forced_at);
                const std::vector<Diagnostic> why(refused_screen.diagnostics().begin(), refused_screen.diagnostics().end());
                const bool kit_reason = !why.empty() && why.front().code == "KIT.SCREEN_NOT_INSERTABLE"
                                        && why.front().message.starts_with("Nothing was added: the stock " + shared->title)
                                        && why.front().message.find("outside the kiosk names") != std::string::npos;
                std::printf("       forced %s on %s: %s\n", shared->title.c_str(), shared->level.c_str(),
                            why.empty() ? "(no reason)" : why.front().message.c_str());
                check(!refused_screen.ok() && kit_reason && c.document().actors.size() == actors_before,
                      "a forced non-insertable screen is refused (KIT.SCREEN_NOT_INSERTABLE, \"Nothing was added: ...\") and adds nothing");
            }
            std::unordered_set<u64> before_screen;
            for (const model::Actor& a : c.document().actors) before_screen.insert(static_cast<u64>(a.nodeid));
            Trs screen_at;
            screen_at.pos = {-7.f, 1.5f, 7.f};
            const Status placed_screen = c.add_stock_screen(screen_pick.value(), screen_at);
            print(placed_screen.diagnostics());
            check(placed_screen.ok(), "the stock screen inserts as a kit");
            std::optional<ActorId> screen_id;
            for (const model::Actor& a : c.document().actors) {
                if (!before_screen.contains(static_cast<u64>(a.nodeid)) && persist::actor_shown_canvas(a) != 0) screen_id = a.id;
            }
            const u64 screen_canvas = screen_id ? persist::actor_shown_canvas(*actor_by_id(*screen_id)) : 0;
            check(screen_canvas != 0 && canvas_paths_all.contains(screen_canvas),
                  "the new screen shows a stock canvas of the install " + hex16(screen_canvas));
            std::vector<u8> sbytes;
            if (const auto f = canvas_paths_all.find(screen_canvas); f != canvas_paths_all.end()) {
                std::ifstream in(f->second, std::ios::binary);
                sbytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            Result<codecs::UiCanvas> scanvas = codecs::decode_ui_canvas(sbytes);
            std::optional<std::pair<u64, u32>> donor;
            if (scanvas.ok()) {
                if (std::optional<u32> p = codecs::donor_prim_of(scanvas.value(), 1)) donor = std::pair{screen_canvas, *p};
            }
            for (auto it = canvas_paths_all.begin(); !donor && it != canvas_paths_all.end(); ++it) {
                std::ifstream in(it->second, std::ios::binary);
                const std::vector<u8> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
                Result<codecs::UiCanvas> other = codecs::decode_ui_canvas(bytes);
                if (!other.ok()) continue;
                if (std::optional<u32> p = codecs::donor_prim_of(other.value(), 1)) donor = std::pair{it->first, *p};
            }
            check(screen_id && donor, "a stock text to copy onto the new screen exists");
            if (screen_id && donor) {
                const u64 hello_element = static_cast<u64>(rad_hash("rscreen_hello"));
                std::vector<persist::CanvasValue> hello_values;
                hello_values.push_back({hello_element, std::string(codecs::kCanvasAddPath),
                                  codecs::encode_element_add({1, donor->first, donor->second, {16.f, 16.f, 300.f, 64.f}, 0})});
                hello_values.push_back({hello_element, "text", model::canvas_text_bytes("HELLO")});
                Result<persist::AuthoredCommand> add = persist::author_actor_canvas_edits(c.document(), *screen_id, std::move(hello_values), "Add screen text");
                print(add.diagnostics());
                check(add.ok() && c.submit_command(std::move(add.value()), "Add screen text").ok(), "a text is added to the new screen");
                const u64 screen_copy = persist::actor_shown_canvas(*actor_by_id(*screen_id));
                Result<std::vector<EditedCanvas>> copies = edited_canvas_copies(c.document(), corpus, persist::shown_canvases(c.document()));
                print(copies.diagnostics());
                const EditedCanvas* shipped_copy = nullptr;
                if (copies.ok()) {
                    for (const EditedCanvas& e : copies.value())
                        if (e.asset == screen_copy) shipped_copy = &e;
                }
                bool hello = false;
                if (shipped_copy) {
                    Result<codecs::UiCanvas> back = codecs::decode_ui_canvas(shipped_copy->bytes);
                    for (std::size_t i = 0; back.ok() && i < back.value().prims.size(); ++i) {
                        const codecs::UiPrimitive& p = back.value().prims[i];
                        hello = hello || (p.name == static_cast<u64>(rad_hash("rscreen_hello")) && codecs::text_of(back.value(), p) == "HELLO");
                    }
                }
                check(screen_copy != screen_canvas && hello, "the new screen's own copy ships with the added text \"HELLO\"");
            }
        }
    }

    std::printf("\n%d passed, %d failed\n", g_passed, g_failed);
    if (g_failed == 0) std::printf("ALL CHECKS PASSED\n");
    return g_failed == 0 ? 0 : 1;
}
