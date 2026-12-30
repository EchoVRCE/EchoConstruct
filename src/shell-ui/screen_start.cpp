#include <ui/screen_start.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string_view>
#include <unordered_map>

#include <echo/document-model/nested_edit.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/screen_nodes.hpp>
#include <ui/script_instances.hpp>
#include <ui/session.hpp>

namespace echo::ui {
namespace {

constexpr std::size_t kPrimHiddenAt = 16;   // UiPrimitive::unnamed: non-zero skips the prim and its children
constexpr u32         kNestedScreen = 7;    // a prim that draws another canvas at that canvas's own size

void set_out_of_view(codecs::UiPrimitive& prim, bool out) {
    const u32 hidden = out ? 1u : 0u;
    std::memcpy(prim.unnamed.data() + kPrimHiddenAt, &hidden, sizeof hidden);
}

bool out_of_view(const codecs::UiPrimitive& prim) {
    u32 hidden = 0;
    std::memcpy(&hidden, prim.unnamed.data() + kPrimHiddenAt, sizeof hidden);
    return hidden != 0;
}

f32 overlap(const std::array<f32, 4>& a, const std::array<f32, 4>& b) {
    const f32 w = std::min(a[2], b[2]) - std::max(a[0], b[0]), h = std::min(a[3], b[3]) - std::max(a[1], b[1]);
    return w > 0.f && h > 0.f ? w * h : 0.f;
}

// A symbol of the table: written out, any ("*"), or the value a variable of the script holds in the level ("@id").
struct TableSymbol {
    enum class Kind : u8 { Value, Any, Variable } kind{};
    u64 value{};
};

enum class StepKind : u8 { Text, Show, Alpha, Screen, Page, Open, Go };

struct TableRow {
    TableSymbol component, element;
    bool         on_page{};        // done to the screens the script's page holds elements of, once the page opens
    StepKind     kind{};
    f32         amount{};
    std::string text;
    u64         text_variable{};   // 0: `text` is the text
    u64         page_variable{};   // Go: names the actor of the page to open
    u64         script{};
};
using StartTable = std::unordered_map<u64, std::vector<TableRow>>;   // by script asset

std::optional<u64> hex(std::string_view s) {
    u64 value = 0;
    const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), value, 16);
    return error == std::errc{} && end == s.data() + s.size() ? std::optional(value) : std::nullopt;
}

std::optional<TableSymbol> symbol(std::string_view s) {
    if (s == "*") return TableSymbol{TableSymbol::Kind::Any};
    const bool variable = s.starts_with('@');
    const std::optional<u64> value = hex(variable ? s.substr(1) : s);
    if (!value) return std::nullopt;
    return TableSymbol{variable ? TableSymbol::Kind::Variable : TableSymbol::Kind::Value, *value};
}

std::optional<StepKind> row_kind(std::string_view s) {
    if (s == "text") return StepKind::Text;
    if (s == "show") return StepKind::Show;
    if (s == "alpha") return StepKind::Alpha;
    if (s == "screen") return StepKind::Screen;
    if (s == "page") return StepKind::Page;
    if (s == "open") return StepKind::Open;
    if (s == "go") return StepKind::Go;
    return std::nullopt;
}

StartTable read_table() {
    StartTable    table;
    std::ifstream in(executable_dir() / "data" / "ui" / "screen_start.tsv", std::ios::binary);
    if (!in) std::fprintf(stderr, "data/ui/screen_start.tsv is missing; screens show as their files leave them\n");
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#' || line.starts_with("script\t")) continue;
        std::string_view rest = line, cells[5];
        for (std::string_view& cell : cells) {
            const std::size_t tab = rest.find('\t');
            cell = rest.substr(0, tab);
            rest = tab == std::string_view::npos ? std::string_view{} : rest.substr(tab + 1);
        }
        const std::optional<u64>         script = hex(cells[0]);
        const bool                       on_page = cells[1] == "page";
        const std::optional<TableSymbol> component = symbol(on_page ? "*" : cells[1]), element = symbol(cells[2]);
        const std::optional<StepKind>     kind = row_kind(cells[3]);
        if (!script || !component || !element || !kind) {
            std::fprintf(stderr, "data/ui/screen_start.tsv: a row is not readable: %s\n", line.c_str());
            continue;
        }
        TableRow row{*component, *element, on_page, *kind};
        if (row.kind == StepKind::Text) {
            if (cells[4].starts_with('@')) {
                row.text_variable = hex(cells[4].substr(1)).value_or(0);
                if (row.text_variable == 0) continue;
            } else {
                row.text = cells[4];
            }
        } else if (row.kind == StepKind::Go) {
            row.page_variable = hex(cells[4].substr(std::min<std::size_t>(1, cells[4].size()))).value_or(0);
        } else {
            std::from_chars(cells[4].data(), cells[4].data() + cells[4].size(), row.amount);
        }
        row.script = *script;
        table[*script].push_back(std::move(row));
    }
    return table;
}

constexpr u64 kOwnActor = 0xC8C33E48297612B6ull;   // a stock script's name for the actor it is on

struct WriteRow {
    TableSymbol actor, component, element;
    bool        on_page{};   // the screens the script's page holds elements of
    bool        picture{};
};
using WriteTable = std::unordered_map<u64, std::vector<WriteRow>>;   // by script asset

WriteTable read_writes() {
    WriteTable    table;
    std::ifstream in(executable_dir() / "data" / "ui" / "screen_writes.tsv", std::ios::binary);
    if (!in) std::fprintf(stderr, "data/ui/screen_writes.tsv is missing; texts that scripts write are not marked\n");
    for (std::string line; std::getline(in, line);) {
        if (line.empty() || line.front() == '#' || line.starts_with("script\t")) continue;
        std::string_view rest = line, cells[5];
        for (std::string_view& cell : cells) {
            const std::size_t tab = rest.find('\t');
            cell = rest.substr(0, tab);
            rest = tab == std::string_view::npos ? std::string_view{} : rest.substr(tab + 1);
        }
        const bool                       on_page = cells[1] == "page";
        const std::optional<u64>         script = hex(cells[0]);
        const std::optional<TableSymbol> actor = symbol(on_page ? "*" : cells[1]), component = symbol(cells[2]), element = symbol(cells[3]);
        if (script && actor && component && element) table[*script].push_back({*actor, *component, *element, on_page, cells[4] == "picture"});
        else std::fprintf(stderr, "data/ui/screen_writes.tsv: a row is not readable: %s\n", line.c_str());
    }
    return table;
}

const std::vector<TableRow>* rows_of(const model::ComponentInstance& component) {
    static const StartTable table = read_table();
    const auto found = table.find(script::script_asset_of(component));
    return found != table.end() ? &found->second : nullptr;
}

template <class T>
std::optional<T> variable(const std::vector<script::StoredValue>& stored, u64 id) {
    for (const script::StoredValue& v : stored)
        if (v.key.id == id)
            if (const T* value = std::get_if<T>(&v.value)) return *value;
    return std::nullopt;
}

std::optional<u64> resolved(const TableSymbol& s, const std::vector<script::StoredValue>& stored) {
    return s.kind == TableSymbol::Kind::Variable ? variable<u64>(stored, s.value) : std::optional(s.value);
}

bool is_script(const model::ComponentInstance& c) {
    static const CsNameHash system = static_cast<CsNameHash>(rad_hash("CScriptCRWin10"));
    return c.system == system;
}

std::optional<ScreenStartStep> element_step(const TableRow& row, const std::vector<script::StoredValue>& stored) {
    if (row.kind != StepKind::Text && row.kind != StepKind::Show && row.kind != StepKind::Alpha) return std::nullopt;
    const std::optional<u64> element = resolved(row.element, stored);
    if (!element) return std::nullopt;
    ScreenStartStep step{*element, ScreenStartStep::What::Text, row.amount, row.text, row.script};
    if (row.kind == StepKind::Show) step.what = ScreenStartStep::What::Show;
    if (row.kind == StepKind::Alpha) step.what = ScreenStartStep::What::Alpha;
    if (row.text_variable != 0) {
        std::optional<std::string> text = variable<std::string>(stored, row.text_variable);
        if (!text) return std::nullopt;
        step.text = std::move(*text);
    }
    return step;
}

struct PageItem {
    u64 screen{}, component{}, element{};
};

std::vector<PageItem> page_items(const model::ComponentInstance& page) {
    std::vector<PageItem>            items;
    const Result<model::NestedTable> table = model::read_nested(page, "canvasitems");
    if (!table.ok()) return items;
    for (const model::NestedRow& row : table.value().rows) {
        PageItem item;
        for (const auto& [name, value] : row.leaves) {
            const Symbol64* symbol = std::get_if<Symbol64>(&value.v);
            const u64*      word = std::get_if<u64>(&value.v);
            const u64       held = symbol != nullptr ? static_cast<u64>(*symbol) : word != nullptr ? *word : 0;
            if (name == "SCanvasItemConnection_0") item.screen = held;
            else if (name == "SCanvasItemConnection_16") item.component = held;
            else if (name == "SCanvasItemConnection_24") item.element = held;
        }
        items.push_back(item);
    }
    return items;
}

constexpr u64 kAnyComponent = ~u64{0};

bool is_page(const model::ComponentInstance& c) {
    static const CsNameHash system = static_cast<CsNameHash>(rad_hash("CR15UIPageCRWin10"));
    return c.system == system;
}

}  // namespace

ScreenPageSteps screen_page_steps(const model::Document& doc) {
    struct Page {
        const model::Actor*   actor{};
        std::vector<PageItem> items;
        bool                  opens{};
        u64                   opens_instead{};
    };
    std::map<u64, Page> pages;
    ScreenPageSteps     steps;
    const auto each_script = [](const model::Actor& actor, const auto& visit) {
        for (const model::ComponentInstance* c : model::components_in_canonical_order(actor))
            if (const std::vector<TableRow>* rows = is_script(*c) ? rows_of(*c) : nullptr) visit(*rows, script::stored_values(*c));
    };
    for (const model::Actor& actor : doc.actors)
        for (const model::ComponentInstance& c : actor.components) {
            if (!is_page(c)) continue;
            Page& page = pages[static_cast<u64>(actor.nodeid)];
            page.actor = &actor;
            for (const PageItem& item : page_items(c)) {
                steps[item.screen].push_back({item.component, {item.element, ScreenStartStep::What::Show, 0.f, {}}});
                page.items.push_back(item);
            }
        }
    for (auto& [id, page] : pages)
        each_script(*page.actor, [&](const std::vector<TableRow>& rows, const std::vector<script::StoredValue>& stored) {
            for (const TableRow& row : rows) {
                if (row.kind == StepKind::Open) page.opens = true;
                if (row.kind == StepKind::Go) page.opens_instead = variable<script::ActorRefValue>(stored, row.page_variable).value_or(script::ActorRefValue{}).actor_name;
            }
        });
    for (const auto& [id, first] : pages) {
        if (!first.opens) continue;
        const Page* open = &first;
        for (std::size_t hops = 0; open->opens_instead != 0 && hops < pages.size(); ++hops) {
            const auto next = pages.find(open->opens_instead);
            if (next == pages.end()) break;
            open = &next->second;
        }
        each_script(*open->actor, [&](const std::vector<TableRow>& rows, const std::vector<script::StoredValue>& stored) {
            for (const TableRow& row : rows) {
                const std::optional<ScreenStartStep> step = row.on_page ? element_step(row, stored) : std::nullopt;
                if (!step) continue;
                for (const PageItem& item : open->items)
                    if (item.element == step->element) steps[item.screen].push_back({item.component, *step});
            }
        });
    }
    return steps;
}

ScreenStart screen_start(const model::Actor& actor, u64 component, const ScreenPageSteps& pages) {
    ScreenStart start;
    for (const model::ComponentInstance* c : model::components_in_canonical_order(actor)) {
        const std::vector<TableRow>* rows = is_script(*c) ? rows_of(*c) : nullptr;
        if (rows == nullptr) continue;
        const std::vector<script::StoredValue> stored = script::stored_values(*c);
        for (const TableRow& row : *rows) {
            if (row.on_page) continue;
            if (row.component.kind != TableSymbol::Kind::Any && resolved(row.component, stored) != component) continue;
            if (row.kind == StepKind::Screen) {
                start.off = row.amount == 0.f;
                continue;
            }
            if (std::optional<ScreenStartStep> step = element_step(row, stored)) start.steps.push_back(std::move(*step));
        }
    }
    if (const auto own = pages.find(static_cast<u64>(actor.nodeid)); own != pages.end()) {
        std::vector<ScreenStartStep> all;
        for (const ScreenPageStep& s : own->second)
            if (s.component == kAnyComponent || s.component == component) all.push_back(s.step);
        // the pages hide their elements before any script runs, but a page's own script runs after the screen's
        const auto shown = std::ranges::find_if(all, [](const ScreenStartStep& s) { return s.what != ScreenStartStep::What::Show || s.amount != 0.f; });
        start.steps.insert(start.steps.begin(), all.begin(), shown);
        start.steps.insert(start.steps.end(), shown, all.end());
    }
    return start;
}

std::vector<ScreenWriter> screen_writers(const model::Document& doc, const model::Actor& screen, u64 component, const ScreenStart& start,
                                         const script::GraphStore* own, std::string_view map) {
    static const WriteTable   table = read_writes();
    const u64                 screen_id = static_cast<u64>(screen.nodeid);
    std::vector<ScreenWriter> writers;
    const auto known = [&](u64 element, bool picture) {
        return std::ranges::find_if(writers, [&](const ScreenWriter& w) { return w.element == element && w.picture == picture; });
    };
    for (const ScreenStartStep& step : start.steps) {
        if (step.what != ScreenStartStep::What::Text || step.script == 0) continue;
        if (const auto earlier = known(step.element, false); earlier != writers.end()) earlier->script = step.script;   // the last one stays
        else writers.push_back({.element = step.element, .at_start = true, .script = step.script});
    }
    const auto add = [&](ScreenWriter writer) {
        if (known(writer.element, writer.picture) == writers.end()) writers.push_back(std::move(writer));
    };
    if (own != nullptr) {
        const script::ScreenNodeInfo& text = script::screen_node(script::ScreenNode::SetText);
        for (const script::Attached& attached : script::attached_scripts(doc, *own, map)) {
            const std::shared_ptr<const script::AuthoredGraph> graph = attached.graph ? own->get(*attached.graph) : nullptr;
            if (graph == nullptr) continue;
            for (const script::GraphNode& node : graph->nodes) {
                if (node.type != text.type) continue;
                const auto literal = [&](std::string_view port) {
                    const auto at = node.literals.find(std::string(port));
                    return at != node.literals.end() ? at->second.bits : 0;
                };
                if (literal(text.actor_port) == static_cast<u64>(static_cast<u32>(screen.id)) && literal(text.component_port) == component)
                    add({.element = literal(text.element_port), .own_script = *attached.graph});
            }
        }
    }
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& c : actor.components) {
            const auto rows = is_script(c) ? table.find(script::script_asset_of(c)) : table.end();
            if (rows == table.end()) continue;
            const std::vector<script::StoredValue> stored = script::stored_values(c);
            std::vector<PageItem>                  held;
            for (const model::ComponentInstance& page : actor.components)
                if (is_page(page)) std::ranges::move(page_items(page), std::back_inserter(held));
            for (const WriteRow& row : rows->second) {
                const std::optional<u64> element = resolved(row.element, stored);
                if (!element) continue;
                bool here = false;
                if (row.on_page) {
                    here = std::ranges::any_of(held, [&](const PageItem& item) {
                        return item.screen == screen_id && item.element == *element && (item.component == kAnyComponent || item.component == component);
                    });
                } else {
                    const u64 target = row.actor.kind == TableSymbol::Kind::Variable ? variable<script::ActorRefValue>(stored, row.actor.value).value_or(script::ActorRefValue{}).actor_name
                                       : row.actor.value == kOwnActor                ? static_cast<u64>(actor.nodeid)
                                                                                     : row.actor.value;
                    here = target == screen_id && (row.component.kind == TableSymbol::Kind::Any || resolved(row.component, stored) == component);
                }
                if (here) add({.element = *element, .picture = row.picture, .script = script::script_asset_of(c)});
            }
        }
    }
    return writers;
}

bool opens_own_page(const model::Actor& actor) {
    return std::any_of(actor.components.begin(), actor.components.end(), [](const model::ComponentInstance& c) {
        const std::vector<TableRow>* rows = is_script(c) ? rows_of(c) : nullptr;
        return rows != nullptr && std::any_of(rows->begin(), rows->end(), [](const TableRow& row) { return row.kind == StepKind::Page; });
    });
}

void apply_screen_start(codecs::UiCanvas& canvas, const ScreenStart& start, std::span<const model::CanvasFieldEdit> edits) {
    for (const ScreenStartStep& step : start.steps) {
        if (std::any_of(edits.begin(), edits.end(), [&](const model::CanvasFieldEdit& e) { return e.element == step.element; })) continue;
        for (codecs::UiPrimitive& prim : canvas.prims) {
            if (prim.name != step.element) continue;
            switch (step.what) {
            case ScreenStartStep::What::Show: set_out_of_view(prim, step.amount == 0.f); break;
            case ScreenStartStep::What::Alpha: prim.rgba[3] = step.amount; break;
            case ScreenStartStep::What::Text:
                if (prim.type != static_cast<u32>(codecs::UiPrimType::Text) || prim.text_slot >= canvas.u32s.size()) break;
                canvas.u32s[prim.text_slot] = static_cast<u32>(canvas.pool.size());
                prim.text_capacity = static_cast<u32>(step.text.size() + 1);
                canvas.pool.append(step.text).push_back('\0');
                break;
            }
        }
    }
}

std::vector<std::size_t> stacked_panels(const codecs::UiCanvas& canvas) {
    // A small nested screen (a clock, a minimap) is part of the picture; these fill a good part of it.
    constexpr f32 kLarge = 0.15f, kCovered = 0.6f;
    const std::array<f32, 2>              size = codecs::ui_canvas_authored_size(canvas);
    const std::vector<std::array<f32, 4>> rects = codecs::ui_canvas_layout(canvas);
    const auto area = [&](std::size_t i) { return overlap(rects[i], rects[i]); };
    std::vector<std::size_t> large, stacked;
    for (std::size_t i = 0; i < canvas.prims.size(); ++i) {
        const codecs::UiPrimitive& p = canvas.prims[i];
        if (p.type == kNestedScreen && p.parent < 0 && !out_of_view(p) && area(i) >= kLarge * size[0] * size[1]) large.push_back(i);
    }
    for (const std::size_t i : large) {
        const bool covered = std::ranges::any_of(large, [&](std::size_t other) {
            return other != i && overlap(rects[i], rects[other]) >= kCovered * std::min(area(i), area(other));
        });
        if (covered) stacked.push_back(i);
    }
    return stacked;
}

void show_stacked_panel(codecs::UiCanvas& canvas, std::span<const std::size_t> stacked, u64 shown) {
    for (const std::size_t i : stacked) set_out_of_view(canvas.prims[i], canvas.prims[i].name != shown);
}

u64 panel_shown_at_start(const codecs::UiCanvas& canvas, std::span<const std::size_t> stacked, const ScreenStart& start) {
    for (const ScreenStartStep& step : start.steps) {
        if (step.what != ScreenStartStep::What::Show || step.amount == 0.f) continue;
        if (std::ranges::any_of(stacked, [&](std::size_t i) { return canvas.prims[i].name == step.element; })) return step.element;
    }
    return kScreenAtStart;
}

std::vector<u64> elements_out_of_view(const codecs::UiCanvas& canvas) {
    std::vector<bool> out(canvas.prims.size());   // a parent comes before its children in the file
    std::vector<u64>  names;
    for (std::size_t i = 0; i < canvas.prims.size(); ++i) {
        const codecs::UiPrimitive& p = canvas.prims[i];
        const bool parent_out = p.parent >= 0 && static_cast<std::size_t>(p.parent) < i && out[static_cast<std::size_t>(p.parent)];
        out[i] = parent_out || out_of_view(p);
        if (out[i]) names.push_back(p.name);
    }
    std::ranges::sort(names);
    return names;
}

}  // namespace echo::ui
