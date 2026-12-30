// PREFABS_DESIGN_v2 §4.1, §5.1: the prefab recipes of data/templates/prefabs/prefabs.tsv.
#include <echo/foundation/primitives.hpp>
#include <ui/prefabs.hpp>

#include <ui/controller.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/session.hpp>
#include <ui/share_files.hpp>
#include <ui/stock_scripts.hpp>

#include <echo/foundation/app_data.hpp>
#include <echo/foundation/hex_key.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>

#include <windows.h>

namespace fs = std::filesystem;

namespace echo::ui {
namespace {

constexpr std::string_view kFileName = "prefabs.tsv";
constexpr std::string_view kImportedFileName = "imported_prefabs.tsv";   // prefab files the user added

fs::path environment_path(const wchar_t* name) {
    wchar_t buffer[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(name, buffer, MAX_PATH);
    return n > 0 && n < MAX_PATH ? fs::path(buffer) : fs::path();
}

fs::path user_prefabs_dir() {
    if (fs::path override_dir = environment_path(L"ECHO_PREFAB_LIBRARY"); !override_dir.empty()) return override_dir;
    const fs::path app_data = environment_path(L"APPDATA");
    return app_data_place("prefabs", app_data.empty() ? fs::path() : app_data / "EchoConstruct" / "prefabs");
}

// Up to 0.2.1 the added prefabs lay beside the stock ones in the program's folder, where the next version replaces them.
std::vector<fs::path> imported_files(const fs::path& stock_file) {
    const fs::path  before = stock_file.parent_path() / kImportedFileName, dir = user_prefabs_dir();
    if (dir.empty()) return {before};
    const fs::path  now = dir / kImportedFileName;
    std::error_code ec;
    if (!fs::exists(now, ec) && fs::is_regular_file(before, ec)) {
        fs::create_directories(dir, ec);
        fs::copy_file(before, now, ec);
    }
    return {now, before};
}

Diagnostic blocking(std::string code, std::string message) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}};
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> fields;
    std::size_t start = 0;
    for (;;) {
        const std::size_t tab = line.find('\t', start);
        fields.push_back(line.substr(start, tab == std::string_view::npos ? std::string_view::npos : tab - start));
        if (tab == std::string_view::npos) return fields;
        start = tab + 1;
    }
}

std::optional<double> parse_number(std::string_view text) {
    while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
    while (!text.empty() && text.back() == ' ') text.remove_suffix(1);
    if (text.empty()) return std::nullopt;
    if (text.front() == '+') text.remove_prefix(1);
    double v{};
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
    if (ec != std::errc{} || end != text.data() + text.size() || !std::isfinite(v)) return std::nullopt;
    return v;
}

std::optional<Vec3> parse_vec3(std::string_view text) {
    double xyz[3]{};
    int count = 0;
    std::size_t i = 0;
    while (i < text.size()) {
        if (text[i] == ' ' || text[i] == ',') {
            ++i;
            continue;
        }
        const std::size_t end = text.find_first_of(" ,", i);
        const std::string_view token = text.substr(i, end == std::string_view::npos ? std::string_view::npos : end - i);
        const std::optional<double> v = parse_number(token);
        if (!v || count == 3) return std::nullopt;
        xyz[count++] = *v;
        i += token.size();
    }
    if (count != 3) return std::nullopt;
    return Vec3{static_cast<f32>(xyz[0]), static_cast<f32>(xyz[1]), static_cast<f32>(xyz[2])};
}

std::optional<bool> parse_bool(std::string_view text) {
    std::string lower(text);
    std::ranges::transform(lower, lower.begin(), [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); });
    if (lower == "on" || lower == "true") return true;
    if (lower == "off" || lower == "false") return false;
    return std::nullopt;
}

std::optional<u64> parse_hex_event(std::string_view text) {
    if (!text.starts_with("0x") || text.size() < 3 || text.size() > 18) return std::nullopt;
    u64 v{};
    const auto [end, ec] = std::from_chars(text.data() + 2, text.data() + text.size(), v, 16);
    if (ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return v;
}

// What a TSV default may spell before a level's registry can judge it: 0x<hex> or an event name.
bool event_spelling(std::string_view text) {
    if (text.starts_with("0x")) return parse_hex_event(text).value_or(0) != 0;
    return !text.empty() && std::ranges::all_of(text, [](char ch) {
        return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' || ch == '/' || ch == '.' || ch == '-';
    });
}

std::optional<PrefabArgType> arg_type(std::string_view s) {
    if (s == "real") return PrefabArgType::Real;
    if (s == "vec3") return PrefabArgType::Vec3;
    if (s == "event") return PrefabArgType::Event;
    if (s == "bool") return PrefabArgType::Bool;
    return std::nullopt;
}

bool has_on_off_choices(const script::StarterParam& p) {
    const auto labelled = [&p](std::string_view label) { return std::ranges::any_of(p.choices, [&](const script::StarterChoice& c) { return c.label == label; }); };
    return p.choices.size() == 2 && labelled("on") && labelled("off");
}

// Why `param` cannot take an arg of `type`, or empty.
std::string param_mismatch(const script::StarterParam& p, PrefabArgType type) {
    switch (type) {
    case PrefabArgType::Real: return p.type == script::PinType::Real ? std::string() : "is not a real parameter";
    case PrefabArgType::Event:
        return p.type == script::PinType::Symbol && p.choices.empty() && !p.trigger && !p.item && !p.request && !p.own_value &&
                       p.value_class.empty()
                   ? std::string()
                   : "is not an event parameter";
    case PrefabArgType::Bool:
        if (p.type != script::PinType::Bool) return "is not a bool parameter";
        return has_on_off_choices(p) ? std::string() : "is a bool parameter without choices labelled on and off";
    case PrefabArgType::Vec3: return "takes no vec3 (a starter has no vector parameter)";
    }
    return "has an unknown type";
}

struct Draft {
    Prefab      prefab;
    std::size_t line{};
    std::string broken;   // the first problem; the prefab is dropped
    bool        duplicate{};
};

std::string validate(const Prefab& p, const script::StarterLibrary& starters) {
    if (p.title.empty() || p.sentence.empty()) return "has no title or sentence";
    using K = PrefabStepKind;
    const std::vector<K>& s = p.steps;
    const bool movable_only = s == std::vector<K>{K::Movable};
    const bool rows_only    = s == std::vector<K>{K::MoverRows};
    const bool rows_graph   = s == std::vector<K>{K::MoverRows, K::Graph};
    if (!movable_only && !rows_only && !rows_graph) return "has steps other than movable, mover_rows, or mover_rows then graph";
    const bool has_rows = rows_only || rows_graph;
    const script::Starter* starter = nullptr;
    if (rows_graph) {
        starter = starters.find(p.starter);
        if (starter == nullptr) return "names starter " + p.starter + ", which is not in starters.tsv";
        const auto object = std::ranges::find(starter->params, std::string_view("object"), &script::StarterParam::name);
        if (object == starter->params.end() || object->type != script::PinType::Actor) return "names starter " + p.starter + ", which has no object parameter";
    }
    int offsets = 0, durations = 0, turns = 0;
    for (std::size_t i = 0; i < p.args.size(); ++i) {
        const PrefabArg& a = p.args[i];
        for (std::size_t j = 0; j < i; ++j) {
            if (p.args[j].name == a.name) return "has two args named " + a.name;
            if (p.args[j].sink == a.sink && p.args[j].starter_param == a.starter_param) return "binds one sink with two args (" + p.args[j].name + ", " + a.name + ")";
        }
        if ((a.fallback.empty() && !a.fallback_event) || a.fallback == "-") return "arg " + a.name + " has no default";
        switch (a.type) {
        case PrefabArgType::Real: {
            const std::optional<double> v = parse_number(a.fallback);
            if (!v) return "arg " + a.name + " default " + a.fallback + " is not a number";
            if (a.minimum && *v < *a.minimum) return "arg " + a.name + " default " + a.fallback + " is below its min";
            break;
        }
        case PrefabArgType::Vec3:
            if (!parse_vec3(a.fallback)) return "arg " + a.name + " default " + a.fallback + " is not three numbers";
            break;
        case PrefabArgType::Event:
            if (!a.fallback_event && !event_spelling(a.fallback)) return "arg " + a.name + " default " + a.fallback + " is no event name or 0x<hash>";
            break;
        case PrefabArgType::Bool:
            if (!parse_bool(a.fallback)) return "arg " + a.name + " default " + a.fallback + " is not on or off";
            break;
        }
        if (a.minimum && a.type != PrefabArgType::Real) return "arg " + a.name + " has min=, which only a real arg takes";
        switch (a.sink) {
        case PrefabSink::RowsOffset:
        case PrefabSink::RowsDuration: {
            if (!has_rows) return "arg " + a.name + " sinks into the mover rows, and the prefab has no mover_rows step";
            const bool offset = a.sink == PrefabSink::RowsOffset;
            if (a.type != (offset ? PrefabArgType::Vec3 : PrefabArgType::Real)) return "arg " + a.name + (offset ? " sinks rows.offset and is not a vec3" : " sinks rows.duration and is not a real");
            ++(offset ? offsets : durations);
            break;
        }
        case PrefabSink::RowsTurn:
            if (!has_rows) return "arg " + a.name + " sinks into the mover rows, and the prefab has no mover_rows step";
            if (a.type != PrefabArgType::Vec3) return "arg " + a.name + " sinks rows.turn and is not a vec3";
            ++turns;
            break;
        case PrefabSink::GraphParam: {
            if (starter == nullptr) return "arg " + a.name + " sinks graph." + a.starter_param + ", and the prefab has no graph step";
            if (a.starter_param == "object") return "arg " + a.name + " binds the starter's object, which is the target";
            if (g_mutant_prefab_sink_unchecked) break;
            const auto param = std::ranges::find(starter->params, a.starter_param, &script::StarterParam::name);
            if (param == starter->params.end()) return "arg " + a.name + " sinks graph." + a.starter_param + ", which starter " + p.starter + " does not have";
            if (const std::string why = param_mismatch(*param, a.type); !why.empty()) return "arg " + a.name + ": " + p.starter + "'s " + a.starter_param + " " + why;
            break;
        }
        }
    }
    // A turn-only prefab (rows.turn, no rows.offset) is the one exception to "each once".
    if (has_rows && (durations != 1 || offsets > 1 || turns > 1 || offsets + turns == 0)) {
        return "binds rows.offset and rows.duration " + std::to_string(offsets) + " and " + std::to_string(durations) +
               " times; each once (rows.turn, at most once, may stand in for rows.offset)";
    }
    if (starter != nullptr) {
        for (const script::StarterParam& param : starter->params) {
            if (param.name == "object" || param.fallback) continue;
            const bool bound = std::ranges::any_of(p.args, [&](const PrefabArg& a) { return a.sink == PrefabSink::GraphParam && a.starter_param == param.name; });
            if (!bound) return "leaves " + p.starter + "'s " + param.name + " unbound, and it has no default";
        }
    }
    return {};
}

std::string apply_option(PrefabArg& a, std::string_view option) {
    const std::size_t eq = option.find('=');
    if (eq == std::string_view::npos) return "option " + std::string(option) + " is not <name>=<value>";
    const std::string_view key = option.substr(0, eq), value = option.substr(eq + 1);
    if (key == "min") {
        const std::optional<double> v = parse_number(value);
        if (!v) return "min=" + std::string(value) + " is not a number";
        a.minimum = *v;
    } else if (key == "label") {
        a.label = value;
    } else if (key == "tip") {
        a.tip = value;
    } else {
        return "option " + std::string(key) + " is not min, label or tip";
    }
    return {};
}

PrefabLibrary parse(std::string_view text, std::string_view manifest, const script::StarterLibrary& starters) {
    PrefabLibrary lib;
    std::vector<Draft> drafts;
    const auto draft_of = [&drafts](std::string_view key) -> Draft* {
        const auto it = std::ranges::find_if(drafts, [&](const Draft& d) { return d.prefab.key == key; });
        return it == drafts.end() ? nullptr : &*it;
    };
    const auto problem = [&](std::size_t line, const std::string& why) {
        lib.problems.push_back(std::string(manifest) + " line " + std::to_string(line) + ": " + why + ".");
    };
    std::size_t line_no = 0, start = 0;
    while (start <= text.size()) {
        const std::size_t nl = text.find('\n', start);
        std::string_view line = text.substr(start, nl == std::string_view::npos ? std::string_view::npos : nl - start);
        start = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string_view> f = split_tabs(line);
        if (f[0] == "prefab") {
            if (f.size() != 4) {
                problem(line_no, "a prefab row is prefab <key> <title> <sentence> (" + std::to_string(f.size()) + " columns; a tab inside the sentence splits it)");
                if (f.size() > 1 && !f[1].empty()) {
                    Draft* d = draft_of(f[1]);
                    if (d == nullptr) d = &drafts.emplace_back(Draft{Prefab{std::string(f[1])}, line_no, {}});
                    if (d->broken.empty()) d->broken = "has a broken prefab row";
                }
                continue;
            }
            if (Draft* d = draft_of(f[1])) {
                d->duplicate = true;
                problem(line_no, "prefab " + std::string(f[1]) + " is listed twice (also line " + std::to_string(d->line) + "); both are dropped");
                continue;
            }
            Draft d;
            d.prefab.key      = f[1];
            d.prefab.title    = f[2];
            d.prefab.sentence = f[3];
            d.line            = line_no;
            if (d.prefab.key.empty()) {
                problem(line_no, "a prefab row has no key");
                continue;
            }
            drafts.push_back(std::move(d));
            continue;
        }
        if (f[0] != "step" && f[0] != "arg") {
            problem(line_no, "a row is prefab, step or arg, not " + std::string(f[0]));
            continue;
        }
        Draft* d = f.size() > 1 ? draft_of(f[1]) : nullptr;
        if (d == nullptr) {
            problem(line_no, "a " + std::string(f[0]) + " row names prefab " + std::string(f.size() > 1 ? f[1] : "") + " before its prefab row");
            continue;
        }
        const auto broke = [&](const std::string& why) {
            if (d->broken.empty()) d->broken = why + " (line " + std::to_string(line_no) + ")";
        };
        if (f[0] == "step") {
            if (f.size() == 3 && f[2] == "movable") d->prefab.steps.push_back(PrefabStepKind::Movable);
            else if (f.size() == 3 && f[2] == "mover_rows") d->prefab.steps.push_back(PrefabStepKind::MoverRows);
            else if (f.size() == 4 && f[2] == "graph" && !f[3].empty()) {
                d->prefab.steps.push_back(PrefabStepKind::Graph);
                d->prefab.starter = f[3];
            } else {
                broke("has a step that is not movable, mover_rows or graph <starter>");
            }
            continue;
        }
        if (f.size() < 6) {
            broke("has an arg row that is not arg <key> <name> <type> <default> <sink> [options]");
            continue;
        }
        PrefabArg a;
        a.name     = f[2];
        a.fallback = f[4];
        const std::optional<PrefabArgType> type = arg_type(f[3]);
        if (a.name.empty() || !type) {
            broke("has arg " + a.name + " of type " + std::string(f[3]) + "; a type is real, vec3, event or bool");
            continue;
        }
        a.type = *type;
        if (a.type == PrefabArgType::Event && a.fallback.starts_with("0x")) {
            if (const std::optional<u64> hash = parse_hex_event(a.fallback); hash && *hash != 0) {
                a.fallback_event = hash;
                a.fallback.clear();
            }
        }
        const std::string_view sink = f[5];
        if (sink == "rows.offset") a.sink = PrefabSink::RowsOffset;
        else if (sink == "rows.duration") a.sink = PrefabSink::RowsDuration;
        else if (sink == "rows.turn") a.sink = PrefabSink::RowsTurn;
        else if (sink.starts_with("graph.") && sink.size() > 6) {
            a.sink          = PrefabSink::GraphParam;
            a.starter_param = sink.substr(6);
        } else {
            broke("has arg " + a.name + " with sink " + std::string(sink) + "; a sink is rows.offset, rows.duration, rows.turn or graph.<param>");
            continue;
        }
        std::string bad_option;
        for (std::size_t i = 6; i < f.size() && bad_option.empty(); ++i) bad_option = apply_option(a, f[i]);
        if (!bad_option.empty()) {
            broke("arg " + a.name + ": " + bad_option);
            continue;
        }
        if (a.label.empty()) a.label = a.name;
        d->prefab.args.push_back(std::move(a));
    }
    for (Draft& d : drafts) {
        if (d.duplicate) continue;
        std::string why = d.broken.empty() ? validate(d.prefab, starters) : d.broken;
        if (why.empty()) {
            lib.prefabs.push_back(std::move(d.prefab));
            continue;
        }
        lib.problems.push_back(std::string(manifest) + " line " + std::to_string(d.line) + ": prefab " + d.prefab.key + " " + why + "; it is dropped.");
    }
    if (drafts.empty()) lib.problems.push_back(std::string(manifest) + " lists no prefab.");
    return lib;
}

std::optional<fs::path> find_prefabs_file() {
    std::vector<fs::path> candidates;
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) != 0) {
        const fs::path dir = fs::path(exe).parent_path();
        candidates.push_back(dir / "templates" / "prefabs" / kFileName);
        candidates.push_back(dir / "data" / "templates" / "prefabs" / kFileName);
    }
    if (const std::optional<fs::path> scripts = find_stock_script_data()) candidates.push_back(scripts->parent_path() / "templates" / "prefabs" / kFileName);
    std::error_code ec;
    for (const fs::path& p : candidates) {
        if (fs::is_regular_file(p, ec)) return p;
    }
    return std::nullopt;
}

}  // namespace

const Prefab* PrefabLibrary::find(std::string_view key) const noexcept {
    const auto it = std::ranges::find(prefabs, key, &Prefab::key);
    return it == prefabs.end() ? nullptr : &*it;
}

Result<PrefabLibrary> parse_prefabs(std::string_view text, const script::StarterLibrary& starters) {
    return parse(text, kFileName, starters);
}

Result<PrefabLibrary> load_prefabs(const fs::path& file, const script::StarterLibrary& starters) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::vector{blocking("UI.PREFAB.UNAVAILABLE", "The prefab list " + echo::path_utf8(file) + " cannot be read.")};
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return parse(text, echo::path_utf8(file.filename()), starters);
}

namespace {

struct LoadedPrefabs {
    std::optional<PrefabLibrary> library;
    std::string                  reason;
    fs::path                     stock_file;
};

// Stock prefabs first, then the imported ones, so an import only ever appends (row indices held by menus stay valid).
LoadedPrefabs& loaded_prefabs() {
    static LoadedPrefabs loaded = [] {
        LoadedPrefabs l;
        const script::StarterLibrary* starters = gamemode::mode_starter_library(&l.reason);
        if (starters == nullptr) {
            l.reason = "Prefabs need the starter graphs, which did not load: " + l.reason;
            return l;
        }
        const std::optional<fs::path> file = find_prefabs_file();
        if (!file) {
            l.reason = "This editor has no templates/prefabs/prefabs.tsv.";
            return l;
        }
        Result<PrefabLibrary> stock = load_prefabs(*file, *starters);
        if (!stock.has_value()) {
            l.reason = stock.diagnostics().front().message;
            return l;
        }
        l.stock_file = *file;
        PrefabLibrary library = std::move(stock.value());
        std::vector<std::string> added;
        for (const fs::path& imported : imported_files(*file)) {
            std::error_code ec;
            if (!fs::is_regular_file(imported, ec)) continue;
            Result<PrefabLibrary> extra = load_prefabs(imported, *starters);
            if (!extra.has_value()) {
                library.problems.push_back(extra.diagnostics().front().message);
            } else {
                for (std::string& problem : extra.value().problems) library.problems.push_back(std::move(problem));
                for (Prefab& prefab : extra.value().prefabs) {
                    if (std::ranges::find(added, prefab.key) != added.end()) continue;
                    if (library.find(prefab.key) != nullptr) {
                        library.problems.push_back(std::string(kImportedFileName) + ": prefab " + prefab.key + " has a stock prefab's key; it is dropped.");
                        continue;
                    }
                    added.push_back(prefab.key);
                    library.prefabs.push_back(std::move(prefab));
                }
            }
        }
        l.library = std::move(library);
        return l;
    }();
    return loaded;
}

std::string read_text(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return in ? std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()) : std::string();
}

// `fn(line, fields)` for each non-comment row, CR stripped.
template <class Fn>
void for_each_row(std::string_view text, Fn&& fn) {
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t nl = text.find('\n', start);
        std::string_view line = text.substr(start, nl == std::string_view::npos ? std::string_view::npos : nl - start);
        start = nl == std::string_view::npos ? text.size() : nl + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        fn(line, split_tabs(line));
    }
}

std::string rows_of(std::string_view text, std::string_view key) {
    std::string rows;
    for_each_row(text, [&](std::string_view line, const std::vector<std::string_view>& f) {
        if (f.size() < 2 || f[1] != key) return;
        rows += line;
        rows += '\n';
    });
    return rows;
}

}  // namespace

const PrefabLibrary* prefab_library(std::string* why) {
    LoadedPrefabs& loaded = loaded_prefabs();
    if (why != nullptr) *why = loaded.reason;
    return loaded.library ? &*loaded.library : nullptr;
}

std::string prefab_rows(std::string_view key) {
    const LoadedPrefabs& loaded = loaded_prefabs();
    if (!loaded.library || loaded.library->find(key) == nullptr) return {};
    std::string rows = rows_of(read_text(loaded.stock_file), key);
    for (const fs::path& imported : imported_files(loaded.stock_file)) {
        if (rows.empty()) rows = rows_of(read_text(imported), key);
    }
    return rows;
}

Result<std::string> install_prefab_rows(std::string_view rows) {
    LoadedPrefabs& loaded = loaded_prefabs();
    if (!loaded.library) return std::vector{blocking("UI.PREFAB.UNAVAILABLE", "Prefabs did not load: " + loaded.reason)};
    const script::StarterLibrary* starters = gamemode::mode_starter_library(nullptr);
    if (starters == nullptr) return std::vector{blocking("UI.PREFAB.UNAVAILABLE", "Prefabs need the starter graphs, which did not load.")};
    PrefabLibrary parsed = parse(rows, "the prefab file", *starters);
    if (parsed.prefabs.size() != 1 || !parsed.problems.empty()) {
        const std::string why = !parsed.problems.empty() ? parsed.problems.front() : "it holds " + std::to_string(parsed.prefabs.size()) + " prefabs, not one";
        return std::vector{blocking("UI.PREFAB.FILE", "This prefab file does not load in this editor: " + why)};
    }
    Prefab prefab = std::move(parsed.prefabs.front());
    std::string key = prefab.key;
    for (int n = 2; loaded.library->find(key) != nullptr; ++n) key = prefab.key + "_" + std::to_string(n);
    std::string renamed;
    for_each_row(rows, [&](std::string_view line, const std::vector<std::string_view>& f) {
        if (f.size() < 2) return;
        renamed += f[0];
        renamed += '\t';
        renamed += key;
        renamed += line.substr(f[0].size() + 1 + f[1].size());
        renamed += '\n';
    });
    const fs::path file = imported_files(loaded.stock_file).front();
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    const std::string before = read_text(file);
    {
        std::ofstream out(file, std::ios::binary | std::ios::app);
        if (!before.empty() && before.back() != '\n') out << '\n';
        out << renamed;
        out.flush();
        if (!out) return std::vector{blocking("UI.PREFAB.WRITE", "Could not add the prefab to " + path_utf8(file) + "; check that the folder is writable.")};
    }
    prefab.key = key;
    loaded.library->prefabs.push_back(std::move(prefab));
    return key;
}

std::optional<u64> parse_event_arg(std::string_view text, const script::EventRegistry& registry) {
    if (text.starts_with("0x")) {
        const std::optional<u64> hash = parse_hex_event(text);
        return hash && *hash != 0 ? hash : std::nullopt;
    }
    if (text.empty()) return std::nullopt;
    for (const script::EventRef& e : registry.all()) {
        if (e.name == text) return e.hash;
    }
    // The spelling starters.tsv uses: a game event's name hashes to its id.
    if (const script::EventRef* e = registry.find(static_cast<u64>(rad_hash(text)))) return e->hash;
    return std::nullopt;
}

Result<PrefabValue> parse_prefab_value(const PrefabArg& arg, std::string_view text, const script::EventRegistry& registry) {
    const auto refuse = [&arg](std::string code, std::string why) {
        return Result<PrefabValue>(std::vector{blocking(std::move(code), arg.name + ": " + std::move(why))});
    };
    PrefabValue out{arg.name, {}};
    switch (arg.type) {
    case PrefabArgType::Real: {
        const std::optional<double> v = parse_number(text);
        if (!v) return refuse("UI.PREFAB.ARGS", "\"" + std::string(text) + "\" is not a number");
        if (arg.minimum && *v < *arg.minimum) return refuse("UI.PREFAB.ARGS", std::string(text) + " is below its least value " + std::to_string(*arg.minimum));
        if (arg.sink == PrefabSink::RowsDuration && *v <= 0.0) return refuse("UI.PREFAB.ARGS", "the duration is above 0 seconds");
        out.v = *v;
        return out;
    }
    case PrefabArgType::Vec3: {
        const std::optional<Vec3> v = parse_vec3(text);
        if (!v) return refuse("UI.PREFAB.ARGS", "\"" + std::string(text) + "\" is not three numbers (x y z)");
        if (arg.sink == PrefabSink::RowsOffset && v->x == 0.0f && v->y == 0.0f && v->z == 0.0f) return refuse("UI.PREFAB.ARGS", "the offset is not zero");
        out.v = *v;
        return out;
    }
    case PrefabArgType::Event: {
        const std::optional<u64> hash = parse_event_arg(text, registry);
        if (!hash) {
            if (text.starts_with("0x") || text.empty()) return refuse("UI.PREFAB.ARGS", "\"" + std::string(text) + "\" is no event: a name or 0x<hash>, never 0");
            return refuse("UI.PREFAB.EVENT_UNKNOWN", "\"" + std::string(text) + "\" is no event the game or this level knows");
        }
        if (registry.find(*hash) == nullptr) return refuse("UI.PREFAB.EVENT_UNKNOWN", std::string(text) + " is no event the game or this level knows");
        out.v = *hash;
        return out;
    }
    case PrefabArgType::Bool: {
        const std::optional<bool> v = parse_bool(text);
        if (!v) return refuse("UI.PREFAB.ARGS", "\"" + std::string(text) + "\" is not on or off");
        out.v = *v;
        return out;
    }
    }
    return refuse("UI.PREFAB.ARGS", "has an unknown type");
}

namespace {

std::atomic<u32> g_saved_generation{0};

// A title, sentence or label as one TSV cell.
std::string cell(std::string_view text) {
    std::string out(text);
    std::ranges::replace_if(out, [](char ch) { return ch == '\t' || ch == '\r' || ch == '\n'; }, ' ');
    return out;
}

// `text` without the prefab/step/arg rows of `key`.
std::string without_prefab(std::string_view text, std::string_view key) {
    std::string out;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t nl = text.find('\n', start);
        const std::size_t end = nl == std::string_view::npos ? text.size() : nl + 1;
        const std::string_view line = text.substr(start, end - start);
        start = end;
        const std::vector<std::string_view> f = split_tabs(line.substr(0, line.find_first_of("\r\n")));
        if (f.size() > 1 && f[1] == key && (f[0] == "prefab" || f[0] == "step" || f[0] == "arg")) continue;
        out += line;
    }
    return out;
}

}  // namespace

fs::path prefab_file(const EditorController& c, PrefabScope scope) {
    if (scope == PrefabScope::Project) {
        const fs::path& project = c.session().project_path();
        if (project.empty()) return {};
        fs::path file = project;
        file += ".prefabs.tsv";
        return file;
    }
    const fs::path dir = user_prefabs_dir();
    return dir.empty() ? fs::path() : dir / kFileName;
}

const PrefabLibrary* prefabs_for(const EditorController& c, std::string* why) {
    const PrefabLibrary* built_in = prefab_library(why);
    if (built_in == nullptr) return nullptr;
    static std::unique_ptr<PrefabLibrary> merged;
    static fs::path                       cached_project;
    static u32                            cached_generation = ~0u;
    const u32 generation = g_saved_generation.load();
    if (merged != nullptr && cached_project == c.session().project_path() && cached_generation == generation) return merged.get();

    // A fresh object before the old one goes, so its address differs and callers keyed on it rebuild.
    auto fresh = std::make_unique<PrefabLibrary>(*built_in);
    const script::StarterLibrary* starters = gamemode::mode_starter_library(nullptr);
    for (const PrefabScope scope : {PrefabScope::User, PrefabScope::Project}) {
        const fs::path file = prefab_file(c, scope);
        std::error_code ec;
        if (file.empty() || starters == nullptr || !fs::is_regular_file(file, ec)) continue;
        PrefabLibrary saved = parse(read_text(file), echo::path_utf8(file.filename()), *starters);
        for (Prefab& p : saved.prefabs) {
            if (fresh->find(p.key) != nullptr) {
                fresh->problems.push_back(echo::path_utf8(file.filename()) + ": saved prefab " + p.key + " has the key of one already listed; it is dropped.");
                continue;
            }
            fresh->prefabs.push_back(std::move(p));
        }
        for (std::string& problem : saved.problems) fresh->problems.push_back(std::move(problem));
    }
    merged            = std::move(fresh);
    cached_project    = c.session().project_path();
    cached_generation = generation;
    return merged.get();
}

void write_prefab_rows(std::ostream& out, const Prefab& p) {
    out << "prefab\t" << p.key << '\t' << cell(p.title) << '\t' << cell(p.sentence) << '\n';
    for (const PrefabStepKind step : p.steps) {
        if (step == PrefabStepKind::Movable) out << "step\t" << p.key << "\tmovable\n";
        else if (step == PrefabStepKind::MoverRows) out << "step\t" << p.key << "\tmover_rows\n";
        else out << "step\t" << p.key << "\tgraph\t" << p.starter << '\n';
    }
    constexpr const char* kTypes[] = {"real", "vec3", "event", "bool"};
    for (const PrefabArg& a : p.args) {
        out << "arg\t" << p.key << '\t' << a.name << '\t' << kTypes[static_cast<int>(a.type)] << '\t';
        // A spelling holds no tab or newline, so it needs no cell().
        if (a.fallback_event) out << foundation::HexKey(*a.fallback_event, foundation::k0xHex16);
        else out << cell(a.fallback);
        out << '\t';
        if (a.sink == PrefabSink::RowsOffset) out << "rows.offset";
        else if (a.sink == PrefabSink::RowsDuration) out << "rows.duration";
        else out << "graph." << a.starter_param;
        if (a.minimum) {
            char minimum[32];
            std::snprintf(minimum, sizeof minimum, "%.17g", *a.minimum);
            out << "\tmin=" << minimum;
        }
        if (!a.label.empty()) out << "\tlabel=" << cell(a.label);
        if (!a.tip.empty()) out << "\ttip=" << cell(a.tip);
        out << '\n';
    }
}

Result<fs::path> save_prefab(const EditorController& c, const Prefab& prefab, PrefabScope scope, bool replace) {
    const fs::path file = prefab_file(c, scope);
    if (file.empty()) {
        return std::vector{blocking("UI.PREFAB.IO", scope == PrefabScope::Project ? "Save the map first: its pieces are kept beside the map's file."
                                                                                  : "There is no user folder to keep saved prefabs in.")};
    }
    std::string why;
    const script::StarterLibrary* starters = gamemode::mode_starter_library(&why);
    if (starters == nullptr) return std::vector{blocking("UI.PREFAB.UNAVAILABLE", "Prefabs need the starter graphs, which did not load: " + why)};

    std::error_code ec;
    std::string text = read_text(file);
    if (text.empty() && fs::is_regular_file(file, ec) && fs::file_size(file, ec) != 0)   // writing now would lose the saved ones
        return std::vector{blocking("UI.PREFAB.IO", "The prefab list " + path_utf8(file) + " cannot be read, so nothing was saved. Close any program that holds it.")};
    if (!text.empty() && parse(text, kFileName, *starters).find(prefab.key) != nullptr) {
        if (!replace) {
            return std::vector{blocking("UI.PREFAB.EXISTS", "The " + std::string(scope == PrefabScope::Project ? "project" : "user") + " library already has a prefab called '" +
                                                                prefab.title + "'. Pick another name, or replace it.")};
        }
    }
    text = without_prefab(text, prefab.key);
    if (text.empty()) text = "# Saved prefabs (EchoConstruct): rows as in templates/prefabs/prefabs.tsv.\n";
    else if (text.back() != '\n') text += '\n';
    fs::create_directories(file.parent_path(), ec);
    fs::path temp = file;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        write_prefab_rows(out, prefab);
        out.close();
        if (!out) {
            fs::remove(temp, ec);
            return std::vector{blocking("UI.PREFAB.IO", "The prefab list " + echo::path_utf8(file) + " cannot be written.")};
        }
    }
    // What a reopen would read, from the bytes written: a row the loader drops is refused here, not found missing later.
    const PrefabLibrary check = parse(read_text(temp), kFileName, *starters);
    if (check.find(prefab.key) == nullptr) {
        fs::remove(temp, ec);
        const auto named = std::ranges::find_if(check.problems, [&](const std::string& p) { return p.find(prefab.key) != std::string::npos; });
        return std::vector{blocking("UI.PREFAB.SAVE_INVALID", "'" + prefab.title + "' would not load back: " +
                                                                  (named != check.problems.end() ? *named : std::string("its rows do not parse.")))};
    }
    fs::rename(temp, file, ec);
    if (ec) {
        fs::remove(temp, ec);
        return std::vector{blocking("UI.PREFAB.IO", "The prefab list " + echo::path_utf8(file) + " cannot be replaced.")};
    }
    g_saved_generation.fetch_add(1);
    return file;
}

}  // namespace echo::ui
