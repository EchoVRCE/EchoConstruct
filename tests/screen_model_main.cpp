// screen_model_tests <corpus> [--mutant stale|rebuild]: SCREENUI P1. The screen cache over every stock canvas: its
// button index against an independent scan of the decoded fields, one build per edit state, no byte reads after the
// first build, an edit to another screen rebuilding nothing, and the LRU bound. Read-only on the corpus.
#include <ui/canvas_layouts.hpp>
#include <ui/canvas_set.hpp>
#include <ui/handle_math.hpp>
#include <ui/screen_model.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/renderer/affine.hpp>
#include <echo/renderer/canvas_layout.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

using namespace echo;
namespace fs = std::filesystem;

namespace {

int         g_checks = 0;
int         g_failures = 0;
std::string g_mutant;

bool check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) ++g_failures;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    return ok;
}

std::map<u64, std::vector<u8>> read_canvases(const fs::path& corpus) {
    std::map<u64, std::vector<u8>> out;
    for (const fs::directory_entry& e : fs::directory_iterator(corpus / "CUICanvasResourceWin10")) {
        const std::string stem = e.path().stem().string();
        if (e.path().extension() != ".bin" || stem.rfind("0x", 0) != 0) continue;
        std::ifstream in(e.path(), std::ios::binary);
        out.emplace(std::stoull(stem.substr(2), nullptr, 16), std::vector<u8>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()));
    }
    return out;
}

bool near(Vec3 a, Vec3 b) { return std::fabs(a.x - b.x) < 1e-3f && std::fabs(a.y - b.y) < 1e-3f && std::fabs(a.z - b.z) < 1e-3f; }

// The game places a screen by its corner. The viewport's handles stand on its middle, and a drag there still writes
// the corner: a move keeps the turn, a turn keeps the middle where it is.
void handles_on_the_screen() {
    const Quat quarter{0.f, 0.70710678f, 0.f, 0.70710678f};   // +x to -z
    const Trs  object{.rot = quarter, .pos = {3.f, 1.f, -2.f}, .scale = {5.f, 5.f, 5.f}};
    auto       quads = std::make_shared<render::CanvasQuads>();
    quads->header_mode = render::kCanvasModeWorld;
    quads->authored[0] = 1024.f;
    quads->authored[1] = 512.f;
    render::CanvasDraw draw;
    draw.mode = render::CanvasDrawMode::Free;
    draw.placement = render::CanvasDrawPlacement::World;
    draw.world = render::mat4_from_affine(render::affine_from_trs(object));
    draw.scale_min = draw.scale_max = 2.f;
    render::CanvasSet set;
    set.canvases.push_back(quads);
    set.draws.push_back(draw);

    const std::optional<Aabb> box = ui::screen_box(set, 0, object);
    if (!check(box && near(box->lo, {0.f, -1.f, 0.f}) && near(box->hi, {2.f, 0.f, 0.f}), "a 2 m wide screen hangs right of and below its object, whatever the object's scale")) return;
    const Vec3 middle{1.f, -0.5f, 0.f}, back{-1.f, 0.5f, 0.f};
    Trs        handle = ui::inspect::shifted(object, middle);
    check(near(handle.pos, {3.f, 0.5f, -3.f}), "the handles stand on the screen's middle");
    handle.pos.y += 4.f;
    check(near(ui::inspect::shifted(handle, back).pos, {3.f, 5.f, -2.f}), "a move of the handles moves the object by as much");
    handle.rot = ui::inspect::quat_mul(quarter, quarter);
    const Trs turned = ui::inspect::shifted(handle, back);
    check(near(turned.pos, {4.f, 5.f, -3.f}) && near(ui::inspect::shifted(turned, middle).pos, handle.pos), "a turn keeps the screen's middle in place");

    quads->facing = 1;
    check(!ui::screen_box(set, 0, object), "a screen that turns to the camera has no fixed middle");
}

// Independent of the cache: the decoded document's own "behaviour[k].type" fields naming the pointer behaviour.
std::size_t pointer_fields(const codecs::CanvasDoc& doc) {
    std::size_t n = 0;
    for (const codecs::CanvasElement& e : doc.elements)
        for (const codecs::CanvasField& f : e.fields) {
            if (f.path.rfind("behaviour[", 0) != 0 || f.path.size() < 5 || f.path.compare(f.path.size() - 5, 5, ".type") != 0 || f.width != 8) continue;
            u64 v = 0;
            std::memcpy(&v, doc.bytes.data() + f.offset, sizeof v);
            n += v == ui::r15_pointer_interact_type();
        }
    return n;
}

struct TextTarget { u64 canvas; u64 element; u32 capacity; };

std::optional<TextTarget> first_text(const std::map<u64, std::vector<u8>>& canvases) {
    for (const auto& [id, bytes] : canvases) {
        Result<codecs::CanvasDoc> doc = codecs::decode_canvas(bytes);
        if (!doc.ok()) continue;
        for (const codecs::CanvasElement& e : doc.value().elements)
            for (const codecs::CanvasField& f : e.fields)
                if (f.path == "text" && f.width >= 8) return TextTarget{id, e.name_sym, f.width};
    }
    return std::nullopt;
}

std::string text_of(const codecs::CanvasDoc& doc, u64 element) {
    for (const codecs::CanvasElement& e : doc.elements) {
        if (e.name_sym != element) continue;
        for (const codecs::CanvasField& f : e.fields)
            if (f.path == "text") return std::string(reinterpret_cast<const char*>(doc.bytes.data() + f.offset), strnlen(reinterpret_cast<const char*>(doc.bytes.data() + f.offset), f.width));
    }
    return {};
}

void set_edits(model::Document& doc, std::vector<model::CanvasFieldEdit> edits) {
    std::sort(edits.begin(), edits.end(), [](const model::CanvasFieldEdit& a, const model::CanvasFieldEdit& b) {
        return std::tie(a.asset, a.element, a.path) < std::tie(b.asset, b.element, b.path);
    });
    doc.canvas_edits = std::move(edits);
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    fs::path corpus;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--mutant") == 0 && i + 1 < argc) g_mutant = argv[++i];
        else corpus = argv[i];
    }
    if (corpus.empty() || !fs::is_directory(corpus / "CUICanvasResourceWin10")) {
        std::printf("usage: screen_model_tests <corpus> [--mutant stale|rebuild]\n");
        return 2;
    }
    const std::map<u64, std::vector<u8>> canvases = read_canvases(corpus);
    std::size_t reads = 0;
    ui::ScreenModelCache cache([&](u64 id) -> const std::vector<u8>* {
        ++reads;
        const auto it = canvases.find(id);
        return it != canvases.end() ? &it->second : nullptr;
    }, canvases.size() + 1);
    cache.set_ignore_edits_for_test(g_mutant == "stale");
    cache.set_always_rebuild_for_test(g_mutant == "rebuild");
    cache.set_parent_off_for_test(g_mutant == "parent-off");

    const model::Document stock;
    std::size_t buttons = 0, button_canvases = 0, independent = 0, laid_out = 0, problems = 0;
    for (const auto& [id, bytes] : canvases) {
        const std::shared_ptr<const ui::ScreenView> view = cache.view(stock, id);
        buttons += view->buttons.size();
        button_canvases += !view->buttons.empty();
        laid_out += view->rects_px.size() == view->doc.elements.size() && !view->doc.elements.empty();
        problems += !view->problems.empty();
        if (Result<codecs::CanvasDoc> doc = codecs::decode_canvas(bytes); doc.ok()) independent += pointer_fields(doc.value());
    }
    std::printf("      %zu canvases: %zu pointer buttons on %zu canvases (independent field scan %zu), %zu laid out, %zu with a problem\n",
                canvases.size(), buttons, button_canvases, independent, laid_out, problems);
    check(buttons > 0 && buttons == independent, "the button index equals the decoded fields' R15PointerInteractBehavior count");
    check(cache.builds() == canvases.size(), "one build per canvas on the first pass");

    // The tree law: each element's parent is its stored +92 (a loop cut reads -1), the children lists invert the
    // parents, and a walk from the roots reaches every element exactly once.
    std::size_t elements = 0, tree_faults = 0, loops_cut = 0, deepest = 0;
    for (const auto& [id, bytes] : canvases) {
        const std::shared_ptr<const ui::ScreenView> view = cache.view(stock, id);
        Result<codecs::UiCanvas> raw = codecs::decode_ui_canvas(bytes);
        if (!raw.ok() || view->doc.elements.empty()) continue;
        const std::size_t n = view->doc.elements.size();
        elements += n;
        bool ok = view->parents.size() == n && view->children.size() == n && raw.value().prims.size() == n;
        for (std::size_t i = 0; ok && i < n; ++i) {
            const i32 stored = raw.value().prims[i].parent;
            const bool valid = stored >= 0 && static_cast<std::size_t>(stored) < n && static_cast<std::size_t>(stored) != i;
            if (view->parents[i] == (valid ? stored : -1)) continue;
            if (valid && view->parents[i] == -1) ++loops_cut;
            else ok = false;
        }
        std::vector<u32> seen(n, 0);
        std::vector<std::pair<u32, std::size_t>> stack;
        for (u32 r : view->roots) stack.push_back({r, 1});
        while (ok && !stack.empty()) {
            const auto [at, depth] = stack.back();
            stack.pop_back();
            deepest = std::max(deepest, depth);
            if (at >= n || ++seen[at] > 1) ok = false;
            else
                for (u32 c : view->children[at]) {
                    if (view->parents[c] != static_cast<i32>(at)) ok = false;
                    stack.push_back({c, depth + 1});
                }
        }
        ok = ok && std::all_of(seen.begin(), seen.end(), [](u32 s) { return s == 1; });
        tree_faults += !ok;
    }
    std::printf("      element tree: %zu elements, %zu canvases break the law, %zu loop edges cut, deepest %zu\n", elements, tree_faults, loops_cut, deepest);
    check(elements > 0 && tree_faults == 0, "every canvas's element tree keeps its stored parents and reaches each element once");

    const std::size_t reads_before = reads;
    const std::uint64_t builds_before = cache.builds();
    for (int frame = 0; frame < 100; ++frame)
        for (const auto& [id, bytes] : canvases) (void)cache.view(stock, id);
    check(cache.builds() == builds_before, "100 more frames over every canvas build nothing");
    check(reads == reads_before, "and read no canvas bytes");

    const std::optional<TextTarget> target = first_text(canvases);
    if (!check(target.has_value(), "a stock canvas has a text element to edit")) return 1;
    const u64 other = canvases.begin()->first != target->canvas ? canvases.begin()->first : std::next(canvases.begin())->first;
    const std::string stock_text = text_of(cache.view(stock, target->canvas)->doc, target->element);

    model::Document doc;
    set_edits(doc, {{other, 0, "text", model::canvas_text_bytes("X"), 0}});
    std::uint64_t at = cache.builds();
    (void)cache.view(doc, target->canvas);
    check(cache.builds() == at, "an edit to another canvas rebuilds nothing here");

    set_edits(doc, {{other, 0, "text", model::canvas_text_bytes("X"), 0},
                    {target->canvas, target->element, "text", model::canvas_text_bytes("S1"), 0}});
    at = cache.builds();
    std::shared_ptr<const ui::ScreenView> edited = cache.view(doc, target->canvas);
    for (int frame = 0; frame < 100; ++frame) edited = cache.view(doc, target->canvas);
    check(cache.builds() == at + 1 && text_of(edited->doc, target->element) == "S1", "an edit to this canvas builds once and its text reads back");

    set_edits(doc, {{other, 0, "text", model::canvas_text_bytes("X"), 0}});
    at = cache.builds();
    const std::shared_ptr<const ui::ScreenView> undone = cache.view(doc, target->canvas);
    check(cache.builds() == at + 1 && text_of(undone->doc, target->element) == stock_text, "removing the edit (undo) builds once more and shows stock");

    ui::ScreenModelCache small([&](u64 id) -> const std::vector<u8>* {
        const auto it = canvases.find(id);
        return it != canvases.end() ? &it->second : nullptr;
    }, 4);
    std::vector<u64> ids;
    for (const auto& [id, bytes] : canvases)
        if (ids.size() < 5) ids.push_back(id);
    for (u64 id : ids) (void)small.view(stock, id);
    const std::uint64_t full = small.builds();
    (void)small.view(stock, ids.back());
    const bool recent_kept = small.builds() == full;
    (void)small.view(stock, ids.front());
    check(recent_kept && small.builds() == full + 1, "the LRU keeps the most recent views and evicts the oldest past its capacity");

    const std::shared_ptr<const ui::ScreenView> missing = cache.view(stock, 0x1234);
    check(!missing->problems.empty() && missing->problems.front().code == "CANVAS.NO_STOCK", "a canvas the install lacks gives CANVAS.NO_STOCK");

    // Guards: in the 3D view a screen holding a panel copied from another of the game's screens "could not be read".
    constexpr u32 kPanel = static_cast<u32>(codecs::UiPrimType::Group);
    std::vector<model::CanvasFieldEdit> panel_edits;
    for (const auto& [id, bytes] : canvases) {
        const Result<codecs::UiCanvas> donor = codecs::decode_ui_canvas(bytes);
        const std::optional<u32> prim = donor.ok() && id != target->canvas ? codecs::donor_prim_of(donor.value(), kPanel) : std::nullopt;
        if (!prim) continue;
        const codecs::CanvasElementAdd panel{kPanel, id, *prim, {0.f, 0.f, 64.f, 64.f}, 0};
        panel_edits.push_back({target->canvas, 0x51ull, std::string(codecs::kCanvasAddPath), codecs::encode_element_add(panel), 0});
        break;
    }
    ui::CanvasLayoutSources sources;
    sources.bytes = [&](u64 id) { const auto it = canvases.find(id); return it != canvases.end() ? std::optional(it->second) : std::nullopt; };
    sources.fonts.font = [](u64) -> const codecs::TtFont* { return nullptr; };
    sources.children.canvas = [](u64) -> const codecs::UiCanvas* { return nullptr; };
    ui::CanvasLayoutCache layouts(sources);
    set_edits(doc, panel_edits);
    check(!panel_edits.empty() && layouts.get(doc, target->canvas).reason != render::PlateReason::DecodeFailed, "the 3D view reads a screen with a panel copied from another screen");

    // Guards: a duplicate shows its original's texts until one of them changes; changing the original changed both.
    handles_on_the_screen();

    model::Document pair;
    for (u32 id = 1; id <= 2; ++id) {
        model::Actor a;
        a.id = static_cast<ActorId>(id);
        a.nodeid = static_cast<ActorNameHash>(id);
        model::ComponentInstance row;
        row.system = codecs::system_of_type("CCanvasUICRWin10");
        row.fields.push_back({FieldId{21}, model::FieldValue{registry::ValueKind::Sym, static_cast<Symbol64>(target->canvas)}});
        a.components.push_back(std::move(row));
        pair.actors.push_back(std::move(a));
    }
    model::CommandStack stack(pair);
    const auto type_on_first = [&](const char* text) {
        Result<persist::AuthoredCommand> typed = persist::author_actor_canvas_edits(pair, static_cast<ActorId>(1), {{target->element, "text", model::canvas_text_bytes(text)}}, "Type");
        if (check(typed.ok(), std::string("the text ") + text + " is typed" + (typed.ok() ? "" : ": " + typed.diagnostics().front().message))) stack.apply(std::move(typed.value().command));
    };
    // A changed object can move in the list, so it is found by its id.
    const auto actor = [&](u32 id) -> model::Actor& { return *std::ranges::find(pair.actors, static_cast<ActorId>(id), &model::Actor::id); };
    const auto text_on = [&](u32 id) {
        const model::CanvasFieldEdit* e = model::find_canvas_edit(pair, persist::actor_shown_canvas(actor(id)), target->element, "text");
        return e != nullptr ? e->value : std::vector<u8>();
    };
    type_on_first("ONE");
    actor(2).components = actor(1).components;   // as Duplicate leaves it
    type_on_first("TWO");
    check(text_on(1) == model::canvas_text_bytes("TWO") && text_on(2) == model::canvas_text_bytes("ONE"), "changing a screen leaves its duplicate as it was");

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
