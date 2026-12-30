#include <ui/gamemode_view.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/work_counters.hpp>
#include <ui/finding_text.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/value_sources.hpp>
#include <ui/stock_scripts.hpp>

#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/project.hpp>
#include <echo/scripting/proof_ledger.hpp>
#include <echo/scripting/screen_buttons.hpp>
#include <echo/scripting/screen_nodes.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <ui/controller.hpp>
#include <ui/fix_registry.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <ui/game_rules.hpp>
#include <ui/gamemode_checks.hpp>
#include <ui/gamemode_display.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/screen_edits.hpp>
#include <ui/screen_kinds.hpp>
#include <ui/mode_templates.hpp>
#include <ui/script_export.hpp>
#include <ui/session.hpp>

#if __has_include(<ui/gamemode_presets.hpp>)
#include <ui/gamemode_presets.hpp>
#include <ui/audio_parts.hpp>
#include <ui/object_names.hpp>
#define ECHO_GAMEMODE_PRESETS 1
#else
#define ECHO_GAMEMODE_PRESETS 0
#endif

#include <algorithm>
#include <cmath>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <charconv>
#include <iterator>
#include <cstdio>
#include <map>
#include <unordered_map>

namespace echo::ui::gamemode {

namespace {

namespace md = model::mode;

detail::ViewMutant g_mutant = detail::ViewMutant::None;
std::size_t        g_rebuilds = 0;
bool               g_team_unclamped = false;   // test plants: the heal leaves the team size, or the repeated gametype
bool               g_repeat_kept = false;

Status refusal(std::string code, std::string message) {
    return Status(std::vector{Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

std::string literal_text(const script::Literal& v, bool team) {
    char buf[32];
    switch (v.type) {
        case script::PinType::Int:
            if (team) return v.bits == 0 ? "blue" : "orange";
            std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(v.bits));
            return buf;
        case script::PinType::Real:
            std::snprintf(buf, sizeof buf, "%g", static_cast<double>(std::bit_cast<float>(static_cast<u32>(v.bits))));
            return buf;
        case script::PinType::Bool: return v.bits != 0 ? "true" : "false";
        case script::PinType::Symbol: return shown_symbol(v.bits);
        default: return v.text;
    }
}

// `literal` is the hash the page's picker writes or a name an agent gives.
bool event_sent(const script::EventRegistry& events, const foundation::KeyText& literal) {
    if (detail::parts_mutant() == detail::PartsMutant::UnsentSilent) return true;
    const std::optional<u64> hash = part_event_hash(literal);
    const script::EventRef*  e = hash ? events.find(*hash) : nullptr;
    return e != nullptr && script::event_has_sender(*e);
}

std::string arg_kind(const script::StarterParam& p) {
    if (p.screen) return "screen";
    if (p.team) return "team";
    if (p.own_value) return "own_value";
    if (p.request) return "request";
    if (!p.value_class.empty()) return "value";
    if (!p.choices.empty()) return "choice";
    if (p.type == script::PinType::Actor) return "actor";
    if (p.type == script::PinType::Symbol) return "event";
    return std::string(script::pin_type_name(p.type));
}

bool reads_a_press(const script::Starter& pattern, const script::StarterParam& p) {
    return std::ranges::any_of(p.targets, [&](const script::StarterTarget& t) {
        const script::GraphNode* n = pattern.graph.node(t.node);
        return n != nullptr && script::screen_node_for_type(n->type) == script::ScreenNode::PointerState;
    });
}

// An event, sound or number literal's text; "" for a literal that holds keys, which none of those is.
std::string_view text_of(const foundation::KeyText& literal) {
    if (const auto text = literal.text_form()) return *text;
    return {};
}

// The object an actor or screen literal names: "actor:<nodeid 16 hex>", optionally followed by "|...". A literal
// built in this session holds the nodeid as its first key; one read back from a file is parsed.
const model::Actor* actor_of_literal(const model::Document& doc, const foundation::KeyText& literal) {
    if (!literal.starts_with("actor:")) return nullptr;
    u64 nodeid{};
    if (const auto text = literal.text_form()) {
        if (text->size() < 6 + 16 || perf::mutant("f6c-forms-text-twin")) return nullptr;
        const std::string_view hex = text->substr(6, 16);
        const auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), nodeid, 16);
        if (ec != std::errc{} || ptr != hex.data() + hex.size()) return nullptr;
    } else {
        if (literal.key_kind(0) != foundation::IdKind::Actor) return nullptr;
        nodeid = literal.key_value(0);
    }
    return model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(nodeid));
}

// The element a screen literal names after its last '|' (a name, or a key: "0x<16 hex>" in a file's text); nullopt
// for an actor-only literal.
std::optional<script::ScreenKey> literal_element(const foundation::KeyText& literal) {
    if (const auto text = literal.text_form()) {
        const std::size_t bar = text->rfind('|');
        if (bar == std::string_view::npos) return std::nullopt;
        return script::ScreenKey(text->substr(bar + 1));
    }
    std::optional<script::ScreenKey> element;
    bool key_follows = false;
    literal.for_each_part([&](const foundation::KeyText::Part& p) {
        if (p.is_key) {
            if (key_follows) element = script::ScreenKey::of_symbol(p.value);
            key_follows = false;
            return;
        }
        const std::size_t bar = p.text.rfind('|');
        if (bar == std::string_view::npos) return;
        const std::string_view after = p.text.substr(bar + 1);
        key_follows = after.empty();
        element = after.empty() ? std::nullopt : std::optional(script::ScreenKey(after));
    });
    return element;
}

// The literal with everything after its last '|' replaced by an element name.
foundation::KeyText with_element_name(const foundation::KeyText& literal, std::string_view name) {
    if (const auto text = literal.text_form()) return foundation::KeyText(std::string(text->substr(0, text->rfind('|') + 1)) + std::string(name));
    std::vector<foundation::KeyText::Part> parts;
    literal.for_each_part([&](const foundation::KeyText::Part& p) { parts.push_back(p); });
    std::size_t last_bar = 0;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (!parts[i].is_key && parts[i].text.find('|') != std::string_view::npos) last_bar = i;
    }
    foundation::KeyText out;
    for (std::size_t i = 0; i < last_bar; ++i) {
        if (parts[i].is_key) out.key(foundation::HexKey(parts[i].value, parts[i].spec), parts[i].kind);
        else out.text(parts[i].text);
    }
    const std::string_view head = parts[last_bar].text;
    out.text(head.substr(0, head.rfind('|') + 1)).text(name);
    return out;
}

std::string shown_element(const script::ScreenKey& element) {
    return element.name.empty() ? foundation::id_name(element.symbol, foundation::IdKind::Element) : element.name;
}

// The symbol a screen literal's element is addressed by: "0x<16 hex>" as written, else the hash of the name.
u64 element_symbol(std::string_view element) {
    if (element.size() == 18 && element.starts_with("0x")) {
        u64 sym{};
        const auto [ptr, ec] = std::from_chars(element.data() + 2, element.data() + element.size(), sym, 16);
        if (ec == std::errc{} && ptr == element.data() + element.size()) return sym;
    }
    return static_cast<u64>(rad_hash(element));
}

// A canvas names an added element only by its hash. Choices whose hash is a name the mode knows (an arg's element,
// a scoreboard element of one of its parts) take that name, so the picker shows "emk2_sb_3_v" and matches the arg.
void name_choices(std::vector<ScreenChoice>& choices, const std::unordered_map<u64, std::string>& known) {
    for (ScreenChoice& choice : choices) {
        const std::optional<script::ScreenKey> element = literal_element(choice.literal);
        if (!element || !element->name.empty()) continue;
        const auto name = known.find(element->symbol);
        if (name == known.end()) continue;
        const std::string unnamed = screen_edits::ElementLabel{{}, element->symbol, true}.shown();
        if (choice.label.starts_with(unnamed)) choice.label.replace(0, unnamed.size(), name->second);
        choice.literal = with_element_name(choice.literal, name->second);
    }
}

// Sets one arg in a part's sorted arg list; false when it already had that literal.
bool set_arg(std::vector<md::PartArg>& args, std::string_view name, foundation::KeyText literal) {
    const auto at = std::ranges::lower_bound(args, name, std::less<>{}, &md::PartArg::name);
    if (at != args.end() && at->name == name) {
        if (at->literal == literal) return false;
        at->literal = std::move(literal);
    } else {
        args.insert(at, md::PartArg{std::string(name), std::move(literal)});
    }
    return true;
}

bool is_display(const script::Starter& pattern) {
    return std::ranges::any_of(pattern.params, &script::StarterParam::screen);
}

// What the picker and the part rows show depends only on the library, the family and the proof ledger, and costs a
// code generation per row, so it is cached apart from the document.
struct FamilyCache {
    const script::StarterLibrary*                library{};
    const script::ProofLedger*                   ledger{};
    std::string                                  family;
    bool                                         filled{};
    std::vector<ModeOffer>                       offers;
    std::string                                  unavailable;
    bool                                         presets{};
    std::vector<PatternChoice>                   addable;
    std::map<std::string, script::PatternStatus, std::less<>> pattern_tiers;
};

const script::PatternStatus& pattern_tier(FamilyCache& cache, const script::Starter& pattern, const script::NodeCatalog& catalog) {
    auto it = cache.pattern_tiers.find(pattern.key);
    if (it == cache.pattern_tiers.end()) it = cache.pattern_tiers.emplace(pattern.key, script::pattern_status(pattern, catalog, *cache.ledger)).first;
    return it->second;
}

void template_offers(FamilyCache& cache, const EditorController& c, const script::StarterLibrary& lib, const script::NodeCatalog& catalog) {
    const md::ModeSpec current = c.mode();
    for (const ModeTemplate& t : mode_templates(lib, cache.family)) {
        ModeOffer offer{.key = t.starter->key, .title = t.starter->title, .sentence = t.starter->sentence, .available = t.available};
        if (!t.available) offer.why_not = t.sentence;
        // The tier of what Build would generate: the starter with its server gate, planned on defaults.
        offer.status = pattern_tier(cache, *t.starter, catalog);
        if (t.available) {
            if (Result<ModeFromTemplate> spec = mode_from_template(current, current.rules, lib, offer.key); spec.has_value()) {
                if (Result<BuildPlan> plan = plan_mode_graph(spec.value().spec, c.document(), lib, catalog); plan.has_value()) {
                    offer.status = mode_graph_status(plan.value().graph, catalog, c.document(), *cache.ledger, &c.session().project_events());
                }
            }
        }
        cache.offers.push_back(std::move(offer));
    }
}

FamilyCache& family_cache(const EditorController& c, std::string_view family) {
    static FamilyCache cache;
    std::string why;
    const script::StarterLibrary* lib = mode_starter_library(&why);
    const script::ProofLedger&    ledger = script_proof_ledger();
    if (cache.filled && cache.library == lib && cache.ledger == &ledger && cache.family == family) return cache;
    cache = FamilyCache{.library = lib, .ledger = &ledger, .family = std::string(family), .filled = true};
    const script::NodeCatalog* catalog = lib ? script_catalog(&why) : nullptr;
    if (lib == nullptr || catalog == nullptr) {
        cache.unavailable = why.empty() ? "The script catalogue did not load." : why;
        return cache;
    }
#if ECHO_GAMEMODE_PRESETS
    std::string preset_error;
    if (const Presets* presets = mode_presets(&preset_error)) {
        cache.presets = true;
        for (const Preset& p : presets->rows) {
            if (p.family != family) continue;
            cache.offers.push_back(ModeOffer{.key = p.key, .title = p.title, .sentence = p.sentence, .submode = p.submode, .preset = true, .available = true,
                                             .status = preset_status(p, *lib, *catalog, ledger), .notes = p.notes});
        }
    } else {
        cache.unavailable = "Presets did not load (" + preset_error + "); the mode templates are offered instead.";
    }
    if (!cache.presets) template_offers(cache, c, *lib, *catalog);
#else
    template_offers(cache, c, *lib, *catalog);
#endif
    for (const script::StarterOffer& o : script::patterns_for(*lib, family)) {
        if (o.available) cache.addable.push_back({o.starter->key, o.starter->title, o.starter->sentence, is_display(*o.starter)});
    }
    return cache;
}

PartView part_view(FamilyCache& cache, const md::ModePart& part, const script::NodeCatalog* catalog) {
    PartView view{.id = part.id, .pattern = part.pattern, .title = part.pattern};
    const script::Starter* pattern = cache.library ? cache.library->find_pattern(part.pattern) : nullptr;
    if (pattern == nullptr) return view;
    view.known = true;
    view.title = pattern->title;
    view.sentence = pattern->sentence;
    view.display = is_display(*pattern);
    if (catalog != nullptr) view.status = pattern_tier(cache, *pattern, *catalog);
    for (const script::StarterParam& p : pattern->params) {
        PartArgView arg{.name = p.name, .kind = arg_kind(p), .object_kind = p.object_kind,
                        .required = !p.fallback.has_value() && !script::param_optional(*pattern, p), .button = p.screen && reads_a_press(*pattern, p)};
        if (p.fallback) arg.fallback = literal_text(*p.fallback, p.team);
        arg.sound = p.type == script::PinType::SoundSymbol;
        arg.hears = script::param_hears_event(*pattern, p);
        arg.value_class = p.value_class;
        for (const script::StarterChoice& c : p.choices) {
            arg.choices.push_back({c.label, c.label});
            if (p.fallback && p.fallback->bits == c.value.bits) arg.fallback = c.label;
        }
        if (const auto it = std::ranges::find(part.args, p.name, &md::PartArg::name); it != part.args.end()) arg.literal = it->literal;
        view.args.push_back(std::move(arg));
    }
    return view;
}

// The values a part can read: the ones the game or the mode publishes, and those the mode's own counters keep. A part
// with a team reads its team's half of a counter ("own:points"); one without names the half ("own:points_blue").
std::vector<ScreenChoice> value_choices(const EditorController& c, std::span<const PartView> parts, const PartView& reader, std::string_view node_class) {
    std::vector<ScreenChoice> out;
    for (const values::ValueSource& source : values::value_sources(c)) {
        if (source.offered && source.node_class == node_class) out.push_back({source.key, source.label});
    }
    const auto arg_of = [](const PartView& part, std::string_view kind) {
        const auto arg = std::ranges::find(part.args, kind, &PartArgView::kind);
        return arg != part.args.end() ? std::string(text_of(arg->literal.empty() ? foundation::KeyText(arg->fallback) : arg->literal)) : std::string();
    };
    const bool by_team = !arg_of(reader, "team").empty();
    for (const PartView& part : parts) {
        const std::string name = arg_of(part, "own_value"), team = arg_of(part, "team");
        if (name.empty() || node_class != "R15NetInt") continue;
        const std::string shown = by_team || team.empty() ? name : name + "_" + team;
        const std::string key = "own:" + shown;
        if (std::ranges::find(out, key, [](const ScreenChoice& choice) { return text_of(choice.literal); }) == out.end()) {
            out.push_back({key, shown + " (this mode's counter)"});
        }
    }
    return out;
}

bool mode_finding(const PreflightFinding& f) {
    return f.code.starts_with("MODE.") || f.code.starts_with("VAL.MODE.") || f.code.starts_with("SCR.") || f.code.starts_with("GM.DISPLAY.");
}

struct ViewCache {
    const EditorController*   controller{};
    const script::GraphStore* store{};
    u64                       content{}, document{};
    std::size_t               side_edits{};
    u64                       store_revision{};
    u64                       gate_generation{};
    std::string               level_mode;
    bool                      built{};
    GamemodeView              view;
};

const std::string& offer_key(const md::ModeSpec& mode) { return !mode.preset.empty() ? mode.preset : mode.template_key; }

void rebuild(GamemodeView& v, const EditorController& c, const script::GraphStore* store) {
    v = GamemodeView{};
    v.mode = c.mode();
    v.current_offer = offer_key(v.mode);
    FamilyCache& family = family_cache(c, v.mode.family);
    v.offers = family.offers;
    v.unavailable = family.unavailable;
    v.addable = family.addable;
    for (PatternChoice& p : v.addable) {   // the family part of part_offer is the cache's; the gate is read per view
        evidence::TemplateGate gate = evidence::template_gate(true, p.key);
        p.offered = gate.offered;
        p.why = std::move(gate.why);
        p.note = gate.note;
    }
    v.presets = family.presets;
    const script::NodeCatalog* catalog = family.library ? script_catalog() : nullptr;
    for (const md::ModePart& part : v.mode.parts) v.parts.push_back(part_view(family, part, catalog));
    const std::unordered_map<u64, std::string> known = known_element_names(v.mode);
    for (PartView& part : v.parts) {
        for (PartArgView& arg : part.args) {
            if (arg.kind == "value") arg.choices = value_choices(c, v.parts, part, arg.value_class);
            if (arg.kind != "screen") continue;
            if (const model::Actor* screen = actor_of_literal(c.document(), arg.literal)) {
                arg.choices = screen_choices(c.document(), *screen, arg.button);
                name_choices(arg.choices, known);
            }
        }
    }

    // The mode's own parts, not preset_missing: that lists the preset's args, which stay unset after a pick. Missing
    // objects reach the page as MODE.REQ findings.
    for (const PartView& part : v.parts) {
        for (const PartArgView& arg : part.args) {
            if (arg.required && arg.literal.empty()) v.picks.push_back(part.title + ": " + arg.name);
        }
    }

    v.runs_as = runs_as(v.mode, identity_table().rows);
    if (family.library != nullptr) {
        v.win = win_sentence(v.mode, v.mode.rules, *family.library);
        v.graph = graph_state(v.mode, store, *family.library, c);
        if (const script::Starter* base = v.mode.template_key.empty() ? nullptr : family.library->find(v.mode.template_key)) v.base = base->title;
    }
    for (const md::ModeSetting& s : v.mode.settings) {
        v.base_settings.push_back(s.label + " = " + (s.value_literal.empty() ? s.default_literal : s.value_literal));
    }
    const bool wants_event = std::ranges::any_of(v.parts, [](const PartView& p) {
        return std::ranges::any_of(p.args, [](const PartArgView& a) { return a.kind == "event"; });
    });
    if (wants_event && g_mutant != detail::ViewMutant::NoEventPicker) {
        const script::EventRegistry events = mode_events(c.document(), store, c.session().export_map_name(), &c.session().project_events());
        for (const script::EventRef& e : events.all()) {
            if (e.sources.empty() && !e.map_scoped) continue;
            EventChoice choice{.event = e.hash, .label = script::event_shown_name(e)};
            for (const script::EventSource& s : e.sources) {
                const bool object = s.kind == script::EventSourceKind::TriggerEnter || s.kind == script::EventSourceKind::TriggerExit ||
                                    s.kind == script::EventSourceKind::StockButton;
                choice.object = choice.object || object;
                choice.label += (&s == &e.sources.front() ? ": " : ", ") + s.label + " " + std::string(script::event_kind_label(s.kind));
            }
            if (e.sources.empty()) choice.label += ": nothing sends it yet";
            v.events.push_back(std::move(choice));
        }
        std::ranges::stable_partition(v.events, &EventChoice::object);
        for (PartView& part : v.parts) {
            for (PartArgView& arg : part.args) {
                if (arg.hears && !arg.literal.empty() && !event_sent(events, arg.literal)) arg.note = kNoSender;
            }
        }
    }
    if (store != nullptr && catalog != nullptr) {
        for (const script::Attached& a : script::attached_scripts(c.document(), *store, c.session().export_map_name())) {
            if (!a.graph || std::ranges::find(v.graphs, *a.graph, &LevelGraph::name) != v.graphs.end()) continue;
            if (const std::shared_ptr<const script::AuthoredGraph> graph = store->get(*a.graph)) {
                v.graphs.push_back({*a.graph, v.mode.rules_graph != 0 && a.asset == v.mode.rules_graph,
                                    mode_graph_status(*graph, *catalog, c.document(), script_proof_ledger(), &c.session().project_events()), graph_display_name(c.document(), *a.graph)});
            }
        }
    }
    if (store != nullptr && catalog != nullptr && v.mode.rules_graph != 0) {
        if (const std::optional<std::string> name = mode_graph_name(v.mode, *store, c.session().export_map_name())) {
            if (const std::shared_ptr<const script::AuthoredGraph> graph = store->get(*name)) {
                v.logic = mode_graph_status(*graph, *catalog, c.document(), script_proof_ledger(), &c.session().project_events());
            }
        }
    }
    // mode_finding takes none of the visibility rows, so nothing waits for them.
    for (PreflightFinding& f : preflight(c, store, PreflightIntent::Play, c.session().export_map_name(), {}, {}, {}, false)) {
        if (!mode_finding(f)) continue;
        const bool part_never_runs = f.code == "MODE.PART.EVENT" || f.code == "MODE.PART.ARG" || f.code == "MODE.PART.UNKNOWN";
        if (f.severity == Severity::Blocking || part_never_runs) ++v.to_fix;
        v.issues.push_back(std::move(f));
    }
}

}  // namespace

std::unordered_map<u64, std::string> known_element_names(const model::mode::ModeSpec& spec) {
    std::unordered_map<u64, std::string> known;
    for (const model::mode::ModePart& part : spec.parts) {
        for (const char* end : {"_l", "_v"}) {
            const std::string name = "emk2_sb_" + std::to_string(part.id) + end;
            known.emplace(element_symbol(name), name);
        }
        // Only a screen arg holds '|'; a tail whose hash is an element's is that element's name.
        for (const model::mode::PartArg& arg : part.args) {
            const std::optional<script::ScreenKey> element = literal_element(arg.literal);
            if (element && !element->name.empty() && !element->name.starts_with("0x")) known.emplace(element->symbol, element->name);
        }
    }
    return known;
}

const GamemodeView& gamemode_view(const EditorController& c, const script::GraphStore* store) {
    static ViewCache cache;
    const EditorController::Counters& counters = c.counters();
    const u64 store_revision = store ? store->revision() : 0;
    const std::string_view level_mode = persist::level_mode_token(c.session().document().level.mode);
    // The part offers the view holds change only when features.tsv is loaded again.
    const u64 gate_generation =
        detail::parts_mutant() == detail::PartsMutant::ViewIgnoresGate && cache.built ? cache.gate_generation : evidence::generation();
    if (!cache.built || cache.controller != &c || cache.store != store || cache.content != c.content_revision() || cache.document != c.document_generation() ||
        cache.side_edits != counters.side_edits || cache.store_revision != store_revision || cache.gate_generation != gate_generation ||
        cache.level_mode != level_mode) {
        cache.controller = &c;
        cache.store = store;
        cache.content = c.content_revision();
        cache.document = c.document_generation();
        cache.side_edits = counters.side_edits;
        cache.store_revision = store_revision;
        cache.gate_generation = gate_generation;
        cache.level_mode = level_mode;
        cache.built = true;
        rebuild(cache.view, c, store);
        ++g_rebuilds;
    }
    return cache.view;
}

const ModeOffer* started_from(const EditorController& c, const md::ModeSpec& mode) {
    const std::vector<ModeOffer>& offers = family_cache(c, mode.family).offers;
    const auto                    found = std::ranges::find(offers, offer_key(mode), &ModeOffer::key);
    return found != offers.end() ? &*found : nullptr;
}

foundation::KeyText actor_literal(const model::Actor& actor) {
    return foundation::KeyText({}, foundation::HexKey(static_cast<u64>(actor.nodeid), foundation::kActor16), foundation::IdKind::Actor);
}

std::string actor_shown_name(const model::Actor& actor) {
    return shown_object_name(actor);
}

std::string literal_actor_label(const model::Document& doc, const foundation::KeyText& literal) {
    if (literal.empty()) return "none";
    if (const model::Actor* actor = actor_of_literal(doc, literal)) return actor_shown_name(*actor);
    if (literal.starts_with("actor:")) return "a missing object";
    if (const auto text = literal.text_form()) return std::string(text->substr(0, text->find('|')));
    return "a missing object";
}

std::string EventChoice::persisted_literal() const { return foundation::key_spelling(foundation::HexKey(event, foundation::k0xHex16)); }

Status apply_offer(EditorController& c, script::GraphStore* store, std::string_view key, bool discard_edits, bool replace_own) {
    std::string why;
    const script::StarterLibrary* lib = mode_starter_library(&why);
    if (lib == nullptr) return refusal("GM.PAGE.LIBRARY", why);
#if ECHO_GAMEMODE_PRESETS
    if (const Presets* presets = mode_presets(); presets != nullptr && presets->find(key) != nullptr) {
        const script::NodeCatalog* catalog = script_catalog(&why);
        if (catalog == nullptr) return refusal("GM.PAGE.CATALOG", why);
        if (store == nullptr) return refusal("GM.PAGE.NO_LEVEL", "Open a level first.");
        return apply_preset(c, *presets, *lib, *catalog, key, discard_edits, replace_own);
    }
#endif
    (void)store;
    return apply_mode_template(c, *lib, key);
}

namespace detail {
namespace {
PartsMutant g_parts_mutant = PartsMutant::None;
}
void        set_parts_mutant(PartsMutant m) noexcept { g_parts_mutant = m; }
PartsMutant parts_mutant() noexcept { return g_parts_mutant; }
}  // namespace detail

PartOffer part_offer(const script::StarterLibrary& lib, std::string_view family, std::string_view pattern) {
    for (const script::StarterOffer& o : script::patterns_for(lib, std::string(family))) {
        if (o.starter->key != pattern) continue;
        if (!o.available) return {o.starter, false, "GM.PART.FAMILY", o.sentence};
        evidence::TemplateGate gate = evidence::template_gate(true, pattern);
        if (!gate.offered && detail::parts_mutant() != detail::PartsMutant::OfferIgnoresGate) {
            return {o.starter, false, "GM.PART.NOT_OFFERED", std::move(gate.why)};
        }
        return {o.starter, true, {}, {}};
    }
    return {nullptr, false, "GM.PART.UNKNOWN", "There is no pattern '" + std::string(pattern) + "' in the pattern library."};
}

// Two level musics would play over each other (3.12 edge cases).
constexpr std::array<std::string_view, 1> kOnePerModePatterns{"level_music"};

std::optional<Diagnostic> one_per_mode_refusal(const md::ModeSpec& spec, std::string_view pattern) {
    if (std::ranges::find(kOnePerModePatterns, pattern) == kOnePerModePatterns.end()) return std::nullopt;
    if (detail::parts_mutant() == detail::PartsMutant::OnePerModeIgnored) return std::nullopt;
    if (std::ranges::none_of(spec.parts, [&](const md::ModePart& p) { return p.pattern == pattern; })) return std::nullopt;
    const script::StarterLibrary* lib = mode_starter_library();
    const script::Starter* row = lib ? lib->find_pattern(std::string(pattern)) : nullptr;
    const std::string title = row ? row->title : std::string(pattern);
    return Diagnostic{Severity::Blocking, "GM.PART.ONE_PER_MODE",
                      "This mode already has a '" + title + "' part, and a mode plays only one. Change the one it has, or remove it first.", {}, {}};
}

std::vector<std::string> gated_shipped_parts(std::string_view presets_tsv, const script::StarterLibrary& lib) {
    std::vector<std::string> out;
    if (detail::parts_mutant() == detail::PartsMutant::ShippedCheckSkipped) return out;
    std::vector<std::string> families;
    std::size_t at = 0;
    for (int line_no = 1; at < presets_tsv.size(); ++line_no) {
        std::size_t end = presets_tsv.find('\n', at);
        if (end == std::string_view::npos) end = presets_tsv.size();
        std::string_view line = presets_tsv.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        std::vector<std::string_view> cols;
        for (std::size_t c = 0;;) {
            const std::size_t tab = line.find('\t', c);
            cols.push_back(line.substr(c, tab == std::string_view::npos ? std::string_view::npos : tab - c));
            if (tab == std::string_view::npos) break;
            c = tab + 1;
        }
        if (cols.size() < 3) continue;
        if (cols[0] == "mode" && cols[2] != "*" && std::ranges::find(families, cols[2]) == families.end()) families.emplace_back(cols[2]);
        if (cols[0] != "part") continue;
        const evidence::TemplateGate gate = evidence::template_gate(true, cols[2]);
        if (gate.offered && gate.note.empty()) continue;
        const script::Starter* row = lib.find_pattern(std::string(cols[2]));
        out.push_back("gamemodes.tsv:" + std::to_string(line_no) + ": the preset '" + std::string(cols[1]) + "' adds the part '" +
                      (row ? row->title : std::string(cols[2])) + "', which is not tested in game yet. Presets ship, so they may use only tested parts.");
    }
    std::vector<std::string> seen;
    for (const std::string& family : families) {
        for (const ModeTemplate& t : mode_templates(lib, family)) {
            if (t.starter == nullptr || std::ranges::find(seen, t.starter->key) != seen.end()) continue;
            seen.push_back(t.starter->key);
            const evidence::TemplateGate gate = evidence::template_gate(false, t.starter->key);
            if (!gate.offered || !gate.note.empty()) {
                out.push_back("starters.tsv: the mode template '" + t.starter->title +
                              "' is not tested in game yet. Mode templates ship, so they may use only tested starters.");
            }
        }
    }
    return out;
}

// A route that checks only the family offer (a must-fail lever) lets the evidence gate's refusal through.
bool refused_by(const PartOffer& offer, detail::PartsMutant family_only) {
    return !offer.offered && !(detail::parts_mutant() == family_only && offer.code == "GM.PART.NOT_OFFERED");
}

std::optional<Diagnostic> sound_name_refusal(std::string_view name) {
    if (detail::parts_mutant() == detail::PartsMutant::SoundAnyName) return std::nullopt;
    const auto refused = [](std::string code, std::string why) {
        return std::optional<Diagnostic>(Diagnostic{Severity::Blocking, std::move(code), std::move(why), {}, {}});
    };
    const std::shared_ptr<const SoundEventCatalog> catalog = sound_events();
    if (catalog->empty()) {
        const std::string why = sound_events_unavailable();
        return refused("GM.PART.SOUND_UNREAD", (why.empty() ? std::string("Your game's sound banks list no sound events") : "The sound list is not ready: " + why) +
                                                   ", so the sound '" + std::string(name) + "' cannot be checked.");
    }
    const auto lower = [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); };
    const bool listed = std::ranges::any_of(catalog->events(), [&](const SoundEvent& e) { return std::ranges::equal(e.name, name, {}, lower, lower); });
    if (!listed) {
        return refused("GM.PART.SOUND_UNKNOWN", "No sound event in your game's sound banks is named '" + std::string(name) + "'. Pick one from the sound list.");
    }
    return std::nullopt;
}

std::vector<std::string> unsent_event_args(const script::Starter& pattern, const md::ModePart& part, const script::EventRegistry& events) {
    std::vector<std::string> out;
    for (const md::PartArg& a : part.args) {
        const auto p = std::ranges::find(pattern.params, a.name, &script::StarterParam::name);
        if (p != pattern.params.end() && script::param_hears_event(pattern, *p) && !a.literal.empty() && !event_sent(events, a.literal)) out.push_back(a.name);
    }
    return out;
}

namespace {

// "point_zone_in" becomes "<map>/point_zone_in" when one event of the map has that name.
std::optional<Diagnostic> event_arg_refusal(const EditorController& c, const script::Starter& pattern, md::PartArg& arg) {
    const auto p = std::ranges::find(pattern.params, arg.name, &script::StarterParam::name);
    const std::string text(text_of(arg.literal));
    if (p == pattern.params.end() || arg_kind(*p) != "event" || text.empty() || text.starts_with("0x")) return std::nullopt;
    const script::EventRegistry events =
        mode_events(c.document(), c.session().graphs().get(), c.session().export_map_name(), &c.session().project_events());
    const script::EventMatch match = script::event_by_name(events, text);
    if (match.event != nullptr) arg.literal = match.event->name;
    if (match.choices.empty()) return std::nullopt;
    std::string names;
    for (const std::string& name : match.choices) names += (names.empty() ? "'" : ", '") + name + "'";
    return Diagnostic{Severity::Blocking, "GM.PART.EVENT_AMBIGUOUS", "'" + text + "' can be several events: " + names + ". Pick one of them.", {}, {}};
}

std::optional<Diagnostic> sound_arg_refusal(const script::Starter& pattern, std::span<const md::PartArg> args) {
    for (const md::PartArg& a : args) {
        const auto p = std::ranges::find(pattern.params, a.name, &script::StarterParam::name);
        if (p == pattern.params.end() || p->type != script::PinType::SoundSymbol || a.literal.empty()) continue;
        if (std::optional<Diagnostic> why = sound_name_refusal(text_of(a.literal))) return why;
    }
    return std::nullopt;
}

}  // namespace

std::optional<Diagnostic> name_event_args(const EditorController& c, const script::Starter& pattern, std::span<md::PartArg> args) {
    for (md::PartArg& arg : args) {
        if (std::optional<Diagnostic> refused = event_arg_refusal(c, pattern, arg)) return refused;
    }
    return std::nullopt;
}

Status add_part(EditorController& c, std::string_view pattern, std::vector<md::PartArg> args) {
    std::string why;
    const script::StarterLibrary* lib = mode_starter_library(&why);
    if (lib == nullptr) return refusal("GM.PAGE.LIBRARY", why);
    md::ModeSpec spec = c.session().mode_spec();
    const std::string family = c.mode().family;
    const PartOffer offer = part_offer(*lib, family, pattern);
    if (offer.pattern == nullptr || refused_by(offer, detail::PartsMutant::GuiFamilyOnly)) return refusal(offer.code, offer.why);
    if (const std::optional<Diagnostic> one = one_per_mode_refusal(spec, pattern)) return Status(std::vector<Diagnostic>{*one});
    if (spec.next_part_id == 0xffffffffu) return refusal("GM.PAGE.PART_ID", "This mode has used every part id; remove the mode and start again.");
    spec.kind = md::ModeKind::Custom;
    heal_mode_identity(spec, c.session().settings().level_name);
    md::ModePart part{.id = spec.next_part_id++, .pattern = std::string(pattern)};
    for (md::PartArg& arg : args) set_arg(part.args, arg.name, std::move(arg.literal));
    if (const std::optional<Diagnostic> sound = sound_arg_refusal(*offer.pattern, part.args)) return Status(std::vector<Diagnostic>{*sound});
    if (const std::optional<Diagnostic> event = name_event_args(c, *offer.pattern, part.args)) return Status(std::vector<Diagnostic>{*event});
    spec.parts.push_back(std::move(part));
    // The game adds up its own round wins to end the match, so a part that ends a round ends the match only when one is played.
    std::optional<model::rules::Edits> rules;
    if (family == "arena" && offer.pattern->ends_round) {
        rules = c.session().rule_edits();
        for (const char* count : {"round_rules|round_count", "round_rules|round_count_private"})
            rules->try_emplace({model::rules::File::ArenaRules, count}, "1");
    }
    return c.set_mode(std::move(spec), std::move(rules), "Add " + offer.pattern->title);
}

Status add_value_part(EditorController& c, const script::PublishedValue* value, std::string_view own_name, std::string_view own_class,
                      const foundation::KeyText& screen) {
    const std::string_view node_class = value != nullptr ? std::string_view(value->node_class) : own_class;
    const std::string literal = value != nullptr ? value->key : "own:" + std::string(own_name);
    const values::Format   format  = value != nullptr ? values::format_of(value->format) : values::Format::Int;
    const std::string_view pattern = values::value_pattern(format, node_class);
    return add_part(c, pattern, {{"screen", screen}, {"value", literal}});
}

Status set_part_arg(EditorController& c, u32 part_id, std::string_view arg, const foundation::KeyText& given) {
    md::PartArg changed{std::string(arg), given};
    md::ModeSpec spec = c.session().mode_spec();
    const auto part = std::ranges::find(spec.parts, part_id, &md::ModePart::id);
    if (part == spec.parts.end()) return refusal("MODE.PART.GONE", "That part is no longer in the mode.");
    const script::StarterLibrary* lib = mode_starter_library();
    if (const script::Starter* pattern = lib != nullptr ? lib->find_pattern(part->pattern) : nullptr; pattern != nullptr && !given.empty()) {
        if (const std::optional<Diagnostic> sound = sound_arg_refusal(*pattern, std::span(&changed, 1))) return Status(std::vector<Diagnostic>{*sound});
        if (const std::optional<Diagnostic> event = name_event_args(c, *pattern, std::span(&changed, 1))) return Status(std::vector<Diagnostic>{*event});
    }
    std::vector<md::PartArg>& args = part->args;
    if (given.empty()) {
        const auto at = std::ranges::lower_bound(args, arg, std::less<>{}, &md::PartArg::name);
        if (at == args.end() || at->name != arg) return Status{};
        args.erase(at);
    } else if (!set_arg(args, arg, changed.literal)) {
        return Status{};
    }
    return c.set_mode(std::move(spec), std::nullopt, "Set " + std::string(arg));
}

std::string screen_element_shown(const PartArgView& arg) {
    const auto chosen = std::ranges::find(arg.choices, arg.literal, &ScreenChoice::literal);
    if (chosen != arg.choices.end()) return chosen->label;
    const std::optional<script::ScreenKey> element = literal_element(arg.literal);
    if (!element) {
        if (arg.button) return "(no button picked)";
        return arg.choices.empty() ? std::string("(no text on this screen)") : arg.choices.front().label + " (the first text)";
    }
    return shown_element(*element) + " (not on this screen)";
}

std::vector<ScreenChoice> screen_choices(const model::Document& doc, const model::Actor& screen, bool button) {
    if (g_mutant == detail::ViewMutant::NoScreenChoices) return {};
    const std::vector<ScreenText> found = button ? screen_button_elements(doc, screen) : screen_text_elements(doc, screen);
    const bool several = std::ranges::any_of(found, [&](const ScreenText& t) { return t.component.symbol != found.front().component.symbol; });
    std::vector<ScreenChoice> out;
    out.reserve(found.size());
    const screen_edits::ElementNames names(doc, screen);
    for (const ScreenText& t : found) {
        const std::string shown = names.of(t.component.symbol, t.element.symbol).shown();
        const std::string component_shown = t.component.name.empty() ? foundation::id_name(t.component.symbol, foundation::IdKind::Object) : t.component.name;
        out.push_back({full_screen_literal(screen, t.component.symbol, t.element), several ? shown + " (" + component_shown + ")" : shown});
    }
    return out;
}

foundation::KeyText screen_pick(const model::Document& doc, const model::Actor& screen, bool button) {
    const std::vector<ScreenChoice> choices = screen_choices(doc, screen, button);
    // The actor-only form resolves to the first text element, which is never a button.
    if (choices.empty() || (choices.size() == 1 && !button)) return actor_literal(screen);
    return choices.front().literal;
}

std::vector<std::string> screens_sharing_page(const model::Document& doc, const model::Actor& screen) {
    const std::optional<ScreenCanvas> row = screen_canvas_row(doc, screen);
    if (!row || row->shown == 0 || model::canvas_source(doc, row->shown) == row->shown) return {};
    std::vector<std::string> names;
    for (const model::Actor& a : doc.actors) {
        if (a.id == screen.id) continue;
        for (u32 r = 0;; ++r) {
            const u64 shown = persist::actor_shown_canvas(a, r);
            if (shown == 0) break;
            if (shown == row->shown) {
                names.push_back(actor_shown_name(a));
                break;
            }
        }
    }
    return names;
}

namespace {

// The scoreboard's adds applied to the stock canvas after the page's earlier edits, as the export applies them, so a
// page that cannot take them is refused at the click rather than at export. The reason, or nullopt when they fit.
std::optional<std::string> scoreboard_misfit(const model::Document& doc, u64 shown, const std::vector<persist::CanvasValue>& values,
                                             const codecs::CanvasBytesLookup& stock_bytes) {
    const u64 source = model::canvas_source(doc, shown);
    const std::optional<std::vector<u8>> stock = stock_bytes ? stock_bytes(source) : std::nullopt;
    if (!stock) return std::string("its stock canvas is missing from your game install, so the editor can't check that the scoreboard fits");
    const std::span<const model::CanvasFieldEdit> earlier = model::canvas_edits_of(doc, shown);
    std::vector<model::CanvasFieldEdit> trial(earlier.begin(), earlier.end());
    for (const persist::CanvasValue& v : values) trial.push_back({shown, v.element, v.path, v.value, {}});
    const Result<codecs::CanvasDoc> applied = codecs::apply_canvas_edits_doc(*stock, source, trial, stock_bytes);
    if (applied.ok()) return std::nullopt;
    return applied.diagnostics().empty() ? std::string("the canvas format refused the new texts") : applied.diagnostics().front().message;
}

}  // namespace

Result<ScoreboardMade> make_scoreboard(EditorController& c, ActorId screen_id, const TextDonor& donor, const codecs::CanvasBytesLookup& stock_bytes) {
    const auto refuse = [](std::string code, std::string message) {
        return Result<ScoreboardMade>(std::vector{Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
    };
    const model::Document& doc = c.document();
    const model::Actor* screen = model::find_actor(doc, screen_id);
    if (screen == nullptr || !is_screen_actor(*screen)) return refuse("GM.SCOREBOARD.NO_SCREEN", "Select a screen object in the viewport first.");
    const std::string name = actor_shown_name(*screen);
    const std::optional<ScreenCanvas> row = screen_canvas_row(doc, *screen);
    if (!row || !row->view) {
        return refuse("GM.SCOREBOARD.NO_CANVAS", name + " shows no page the editor can read here. Open the level with its game data, or pick a "
                                                        "screen that shows a UI page.");
    }
    const codecs::CanvasDoc& canvas = row->view->doc;
    if (!canvas.framing_proven) {
        return refuse("GM.SCOREBOARD.LAYOUT", "The layout of " + name + "'s page is not fully decoded, so nothing can be added to it.");
    }
    if (const std::vector<std::string> sharing = screens_sharing_page(doc, *screen); !sharing.empty()) {
        std::string others;
        for (const std::string& n : sharing) others += (others.empty() ? "" : ", ") + n;
        return refuse("GM.SCOREBOARD.SHARED", "This page is shown by " + std::to_string(sharing.size() + 1) + " screens (also " + others +
                                                  "), so the scoreboard would show on all of them. Make this screen unique first: change any "
                                                  "element of the other screens on the Screen page, which gives each a page of its own.");
    }
    md::ModeSpec spec = c.session().mode_spec();
    const std::vector<ScoreboardSlot> plan = scoreboard_plan(spec, static_cast<float>(canvas.px_w), static_cast<float>(canvas.px_h));
    if (plan.empty()) {
        if (scoreboard_plan(spec, 1.0f, 1.0f).empty()) return refuse("GM.SCOREBOARD.NO_PARTS", "Add a team score or round clock display first.");
        return refuse("GM.SCOREBOARD.NO_AREA", name + "'s page has no area to lay a scoreboard out on.");
    }

    const auto exists = [&](u64 sym) {
        return std::ranges::any_of(canvas.elements, [&](const codecs::CanvasElement& e) { return e.name_sym == sym; }) ||
               model::find_canvas_edit(doc, row->shown, sym, codecs::kCanvasAddPath) != nullptr;
    };
    std::optional<std::pair<u64, u32>> text_donor;
    ScoreboardMade made{.stacked = static_cast<float>(canvas.px_w) < 2 * kScoreboardMinColumn};
    std::vector<persist::CanvasValue> values;
    bool args_changed = false;
    for (const ScoreboardSlot& slot : plan) {
        if (slot.value) {
            const auto part = std::ranges::find(spec.parts, slot.part_id, &md::ModePart::id);
            foundation::KeyText literal = g_mutant == detail::ViewMutant::ScoreboardActorOnly
                                              ? actor_literal(*screen)
                                              : full_screen_literal(*screen, row->component.symbol, script::ScreenKey(slot.element));
            if (part != spec.parts.end() && set_arg(part->args, slot.arg, std::move(literal))) args_changed = true;
        }
        const u64 sym = static_cast<u64>(rad_hash(slot.element));
        if (exists(sym)) continue;
        if (!text_donor && donor) text_donor = donor(model::canvas_source(doc, row->shown));
        if (!text_donor) return refuse("GM.SCOREBOARD.NO_DONOR", "No stock canvas in your game install has a text to copy the scoreboard's font from.");
        const codecs::CanvasElementAdd add{static_cast<u32>(codecs::UiPrimType::Text), text_donor->first, text_donor->second,
                                           {slot.x, slot.y, slot.x + slot.w, slot.y + slot.h}, 0};
        const std::array<f32, 4> rgba{static_cast<f32>((slot.rgba >> 24) & 0xffu) / 255.f, static_cast<f32>((slot.rgba >> 16) & 0xffu) / 255.f,
                                      static_cast<f32>((slot.rgba >> 8) & 0xffu) / 255.f, static_cast<f32>(slot.rgba & 0xffu) / 255.f};
        values.push_back({sym, std::string(codecs::kCanvasAddPath), codecs::encode_element_add(add)});
        values.push_back(screen_edits::on_top(doc, row->shown, canvas.elements.size(), sym, made.added));
        values.push_back({sym, "text", model::canvas_text_bytes(slot.label)});
        const u32 size = screen_edits::font_size_word(0, screen_edits::box_text_size(slot.w, slot.h, slot.widest));
        values.push_back({sym, "font_size", std::vector<u8>(reinterpret_cast<const u8*>(&size), reinterpret_cast<const u8*>(&size) + sizeof size)});
        values.push_back({sym, "rgba", model::canvas_f32_bytes(rgba)});
        ++made.added;
    }

    const std::string label = "Make scoreboard";
    Status done;
    if (!values.empty()) {
        if (g_mutant != detail::ViewMutant::ScoreboardSkipTrial) {
            if (const std::optional<std::string> misfit = scoreboard_misfit(doc, row->shown, values, stock_bytes)) {
                return refuse("GM.SCOREBOARD.CANVAS", name + "'s page can't take the scoreboard, so nothing was changed: " + *misfit);
            }
        }
        Result<persist::AuthoredCommand> cmd = persist::author_actor_canvas_edits(doc, screen_id, std::move(values), label, row->row);
        if (!cmd.has_value()) return Result<ScoreboardMade>(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
        done = c.submit_with_mode(std::move(cmd.value()), std::move(spec), label);
    } else if (args_changed) {
        done = c.set_mode(std::move(spec), std::nullopt, label);
    }
    if (!done.ok()) return Result<ScoreboardMade>(std::vector<Diagnostic>(done.diagnostics().begin(), done.diagnostics().end()));
    return made;
}

namespace {

constexpr std::string_view kMenuPattern = "button_show_screen";

struct MenuPage {
    const model::Actor* actor{};
    ScreenCanvas        row;
    std::string         name;
};

// One button of the menu: on `page`, it shows `target`.
struct MenuLink {
    std::size_t page{};
    std::size_t target{};
    script::ScreenKey element;   // as the part's button literal names it
};

bool canvas_has(const model::Document& doc, const ScreenCanvas& row, std::string_view name) {
    const u64 sym = static_cast<u64>(rad_hash(name));
    return std::ranges::any_of(row.view->doc.elements, [&](const codecs::CanvasElement& e) { return e.name_sym == sym; }) ||
           model::find_canvas_edit(doc, row.shown, sym, codecs::kCanvasAddPath) != nullptr;
}

// The page's button named `name`, as screen_button_elements lists it.
std::optional<script::ScreenKey> named_button(const model::Document& doc, const MenuPage& page, std::string_view name) {
    const u64 sym = element_symbol(name);
    for (const ScreenText& t : screen_button_elements(doc, *page.actor)) {
        if (t.component.symbol == page.row.component.symbol && t.element.symbol == sym) return t.element;
    }
    return std::nullopt;
}

// Whether a script of this level answers the button: an added copy is answered as its donor prim is, since the export
// gives the copy the donor's scripts. What cannot be read counts as answered.
bool answered_on_level(const EditorController& c, const ScreenCanvas& row, const script::ScreenKey& element, std::span<const u64> level_scripts) {
    u64 sym = element.symbol;
    if (const model::CanvasFieldEdit* record = model::find_canvas_edit(c.document(), row.shown, sym, codecs::kCanvasAddPath)) {
        Result<codecs::CanvasElementAdd> add = codecs::decode_element_add(record->value);
        if (!add.ok()) return true;
        const std::optional<std::vector<u8>> bytes = screen_edits::stock_canvas_bytes(add.value().donor_canvas);
        Result<codecs::UiCanvas> donor = bytes ? codecs::decode_ui_canvas(*bytes) : Result<codecs::UiCanvas>{};
        if (!donor.ok() || add.value().donor_prim >= donor.value().prims.size()) return true;
        sym = donor.value().prims[add.value().donor_prim].name;
    }
    Result<std::vector<script::ButtonBranch>> branches = script::stock_button_branches(c.session().corpus(), level_scripts, sym);
    return !branches.ok() || !branches.value().empty();
}

}  // namespace

Result<MenuMade> make_menu(EditorController& c, std::span<const ActorId> screens, const MenuButtons& named) {
    const auto refuse = [](std::string code, std::string message) {
        return Result<MenuMade>(std::vector{Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
    };
    const auto passed = [](std::span<const Diagnostic> d) { return Result<MenuMade>(std::vector<Diagnostic>(d.begin(), d.end())); };
    const model::Document& doc = c.document();
    std::string why;
    const script::StarterLibrary* lib = mode_starter_library(&why);
    if (lib == nullptr) return refuse("GM.PAGE.LIBRARY", why);
    const std::string family = c.mode().family;
    if (const PartOffer menu = part_offer(*lib, family, kMenuPattern); refused_by(menu, detail::PartsMutant::MenuFamilyOnly))
        return refuse(menu.code, menu.why);
    if (screens.size() < 2) return refuse("GM.MENU.ONE_PAGE", "A menu needs at least two screens: select its pages in order.");

    std::vector<MenuPage> pages;
    pages.reserve(screens.size());
    for (const ActorId id : screens) {
        const model::Actor* screen = model::find_actor(doc, id);
        if (screen == nullptr || !is_screen_actor(*screen)) return refuse("GM.MENU.NO_SCREEN", "Every page of a menu is a screen object; select only screens.");
        std::string name = actor_shown_name(*screen);
        if (std::ranges::any_of(pages, [&](const MenuPage& p) { return p.actor == screen; }))
            return refuse("GM.MENU.REPEATED_PAGE", name + " is selected twice; each screen is one page.");
        if (!codecs::actor_takes_button_presses(*screen)) {
            return refuse("GM.MENU.NOT_PRESSABLE", name + " does not take button presses, so its menu buttons could not be pressed. Use a screen the "
                                                          "player can point at, such as one New screen adds.");
        }
        std::optional<ScreenCanvas> row = screen_canvas_row(doc, *screen);
        if (!row || !row->view) return refuse("GM.MENU.NO_CANVAS", name + " shows no page the editor can read here.");
        const codecs::CanvasDoc& canvas = row->view->doc;
        if (!canvas.framing_proven) return refuse("GM.MENU.LAYOUT", "The layout of " + name + "'s page is not fully decoded, so no button can be added to it.");
        if (canvas.px_w <= 0 || canvas.px_h <= 0) return refuse("GM.MENU.NO_AREA", name + "'s page has no area to lay buttons out on.");
        if (const std::vector<std::string> sharing = screens_sharing_page(doc, *screen); !sharing.empty()) {
            return refuse("GM.MENU.SHARED", name + "'s page is also shown by " + sharing.front() + (sharing.size() > 1 ? " and others" : "") +
                                                ", so its menu buttons would show there too. Make this screen unique first on the Screen page.");
        }
        pages.push_back({screen, std::move(*row), std::move(name)});
    }

    const std::vector<u64> level_scripts = script::script_assets(doc);
    std::optional<screen_edits::ButtonDonor> donor;
    std::vector<MenuLink> links;
    std::vector<std::vector<screen_edits::ElementSpec>> adds(pages.size());
    for (std::size_t i = 0; i < pages.size(); ++i) {
        const MenuPage& page = pages[i];
        const f32 w = static_cast<f32>(page.row.view->doc.px_w), h = static_cast<f32>(page.row.view->doc.px_h);
        const f32 margin = 0.04f * std::min(w, h), bw = 0.22f * w, bh = 0.12f * h;
        for (const bool next : {false, true}) {
            if (next ? i + 1 == pages.size() : i == 0) continue;
            const std::size_t target = next ? i + 1 : i - 1;
            if (const std::string& wanted = next ? named.next : named.back; !wanted.empty()) {
                const std::optional<script::ScreenKey> element = named_button(doc, page, wanted);
                if (!element) return refuse("GM.MENU.NAMED_BUTTON", page.name + " has no button named " + wanted + ".");
                if (g_mutant != detail::ViewMutant::MenuAcceptScriptedDonor && answered_on_level(c, page.row, *element, level_scripts)) {
                    return refuse("GM.MENU.DONOR_SCRIPTED", wanted + " on " + page.name + " is answered by a script of this level, so a press would also "
                                                                "run that script's action. Leave the name out to add a fresh button.");
                }
                links.push_back({i, target, *element});
                continue;
            }
            std::string element = next ? "emk2_menu_next" : "emk2_menu_back";
            const f32 x0 = next ? w - margin - bw : margin;
            const std::array<f32, 4> button{x0, h - margin - bh, x0 + bw, h - margin};
            const std::array<f32, 4> caption{x0, button[1] - 0.25f * margin - 0.6f * bh, x0 + bw, button[1] - 0.25f * margin};
            if (!canvas_has(doc, page.row, element)) {
                if (!donor) {
                    Result<screen_edits::ButtonDonor> picked = screen_edits::stock_button_donor(c);
                    if (!picked.ok()) {
                        const std::string reason = picked.diagnostics().empty() ? std::string() : ": " + picked.diagnostics().front().message;
                        return refuse("GM.MENU.NO_BUTTON_DONOR", "No stock button can be copied for the menu" + reason);
                    }
                    donor = picked.value();
                }
                adds[i].push_back({.kind = screen_edits::ElementKind::Panel, .rect = button, .name = element, .donor = donor});
            }
            if (const std::string caption_name = element + "_label"; !canvas_has(doc, page.row, caption_name)) {
                adds[i].push_back({.kind = screen_edits::ElementKind::Text, .rect = caption, .name = caption_name, .text = next ? "Next" : "Back"});
            }
            links.push_back({i, target, script::ScreenKey(element)});
        }
    }

    const std::string label = "Make menu";
    MenuMade made;
    std::vector<persist::AuthoredCommand> commands;
    // Each page is built on what the one before left: a duplicated page gets its own copy when its original changes.
    model::Document     work = doc;
    model::CommandStack stack(work);
    for (std::size_t i = 0; i < pages.size(); ++i) {
        if (adds[i].empty()) continue;
        Result<screen_edits::PlannedAdd> planned = screen_edits::plan_add(c, pages[i].actor->id, pages[i].row.row, adds[i]);
        if (!planned.ok()) return passed(planned.diagnostics());
        made.added += planned.value().added.names.size();
        Result<persist::AuthoredCommand> cmd =
            persist::author_actor_canvas_edits(work, pages[i].actor->id, std::move(planned.value().values), label, pages[i].row.row);
        if (!cmd.ok()) return passed(cmd.diagnostics());
        Result<persist::AuthoredCommand> again = persist::rebind(cmd.value().entry);
        if (!again.ok()) return passed(again.diagnostics());
        stack.apply(std::move(again.value().command));
        commands.push_back(std::move(cmd.value()));
    }

    md::ModeSpec spec = c.session().mode_spec();
    bool parts_changed = false;
    for (const MenuLink& link : links) {
        const MenuPage& page = pages[link.page];
        foundation::KeyText button = full_screen_literal(*page.actor, page.row.component.symbol, link.element);
        foundation::KeyText target = actor_literal(*pages[g_mutant == detail::ViewMutant::MenuSelfLink ? link.page : link.target].actor);
        auto part = std::ranges::find_if(spec.parts, [&](const md::ModePart& p) {
            if (p.pattern != kMenuPattern) return false;
            const auto arg = std::ranges::find(p.args, std::string_view("button"), &md::PartArg::name);
            return arg != p.args.end() && arg->literal == button;
        });
        if (part == spec.parts.end()) {
            if (spec.next_part_id == 0xffffffffu) return refuse("GM.PAGE.PART_ID", "This mode has used every part id; remove the mode and start again.");
            spec.parts.push_back(md::ModePart{.id = spec.next_part_id++, .pattern = std::string(kMenuPattern)});
            part = std::prev(spec.parts.end());
            parts_changed = true;
        }
        parts_changed = set_arg(part->args, "button", std::move(button)) || parts_changed;
        parts_changed = set_arg(part->args, "target", std::move(target)) || parts_changed;
        made.parts.push_back(part->id);
    }

    Status done;
    if (!commands.empty() || parts_changed) {
        spec.kind = md::ModeKind::Custom;
        heal_mode_identity(spec, c.session().settings().level_name);
    }
    if (!commands.empty()) {
        Result<persist::AuthoredCommand> joined = persist::author_compound(std::move(commands), label);
        if (!joined.ok()) return passed(joined.diagnostics());
        done = c.submit_with_mode(std::move(joined.value()), std::move(spec), label);
    } else if (parts_changed) {
        done = c.set_mode(std::move(spec), std::nullopt, label);
    }
    if (!done.ok()) return passed(done.diagnostics());
    return made;
}

std::string legal_mode_name(std::string_view text, bool allow_dot) {
    std::string out;
    bool kept_any = false;
    for (const char ch : text) {
        const bool legal = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' ||
                           (allow_dot && ch == '.');
        if (legal) {
            out += ch;
            kept_any = true;
        } else if (out.empty() || out.back() != '_') {
            out += '_';
        }
    }
    if (!kept_any) return {};
    if (out.size() > 63) out.resize(63);
    return out;
}

std::size_t heal_mode_identity(md::ModeSpec& spec, std::string_view level_name) {
    std::size_t changed = 0;
    const bool name_heals = detail::g_mode_heal_mutant != detail::ModeHealMutant::NameKeepsEmpty;
    if (name_heals && spec.kind != md::ModeKind::Stock && (spec.name.empty() || legal_mode_name(spec.name, false) != spec.name)) {
        std::string name = legal_mode_name(spec.name, false);
        if (name.empty()) name = legal_mode_name(level_name, false);
        if (name.empty()) name = "custom_mode";
        spec.name = std::move(name);
        ++changed;
    }
    std::vector<std::string> gametypes;
    for (const std::string& g : spec.gametypes) {
        std::string clean = kfclvl::is_valid_gametype(g) ? g : legal_mode_name(g, true);
        const bool dropped = !kfclvl::is_valid_gametype(clean) || (!g_repeat_kept && std::ranges::find(gametypes, clean) != gametypes.end());
        if (dropped || clean != g) ++changed;
        if (!dropped) gametypes.push_back(std::move(clean));
    }
    spec.gametypes = std::move(gametypes);
    return changed;
}

namespace {

// [low, high]; a whole-number kind keeps to the whole numbers inside it. nullopt: not a number, or already inside.
std::optional<std::string> clamped_literal(model::rules::Kind kind, double low, double high, const std::string& literal) {
    const std::optional<double> value = model::rules::parse_literal(literal);
    if (!value) return std::nullopt;
    double target = std::isnan(*value) ? low : std::clamp(*value, low, high);
    if (kind == model::rules::Kind::Int) target = std::clamp(std::round(target), std::ceil(low), std::floor(high));
    if (target == *value) return std::nullopt;
    model::rules::Field shape{};
    shape.kind = kind;
    // A whole-number kind is written as one ("10", not "10.0") whatever the typed literal looked like.
    return model::rules::format_literal(shape, target, kind == model::rules::Kind::Int ? std::string_view() : std::string_view(literal));
}

}  // namespace

std::size_t clamp_mode_values(md::ModeSpec& spec) {
    if (detail::g_mode_heal_mutant == detail::ModeHealMutant::NoClamp) return 0;
    std::size_t changed = 0;
    if (const u32 most = md::kMaxPlayers / md::kTeamCount; !g_team_unclamped && spec.team_size > most) {
        spec.team_size = most;
        ++changed;
    }
    for (md::ModeSetting& s : spec.settings) {
        if (s.kind == model::rules::Kind::Bool || !(s.min < s.max)) continue;
        for (std::string* literal : {&s.default_literal, &s.value_literal}) {
            if (literal->empty()) continue;
            if (std::optional<std::string> next = clamped_literal(s.kind, s.min, s.max, *literal)) {
                *literal = std::move(*next);
                ++changed;
            }
        }
    }
    for (auto& [key, literal] : spec.rules) {
        const model::rules::Field* field = model::rules::field_for(key.first, key.second);
        if (field == nullptr || field->kind == model::rules::Kind::Bool) continue;
        const std::optional<double> value = model::rules::parse_literal(literal);
        if (!value || model::rules::check_value(*field, key.second, *value).empty()) continue;
        if (std::optional<std::string> next = clamped_literal(field->kind, field->min, field->max, literal)) {
            literal = std::move(*next);
            ++changed;
        }
    }
    return changed;
}

namespace {

const KnownFixRegistration kGametypeRepeated{"MODE.GAMETYPE.REPEATED", PreflightFix::GiveModeName, "List each kind of game once"};
const KnownFixRegistration kTeamSize{"MODE.TEAM_SIZE", PreflightFix::ClampRuleValue, "Fit the team size"};

std::string first_repeated(const std::vector<std::string>& names) {
    for (auto it = names.begin(); it != names.end(); ++it) {
        if (std::find(names.begin(), it, *it) != it) return *it;
    }
    return {};
}

}  // namespace

Status give_mode_name(EditorController& c) {
    md::ModeSpec spec = c.session().mode_spec();
    const std::string before = spec.name;
    const std::string repeated = first_repeated(spec.gametypes);
    std::size_t changed = heal_mode_identity(spec, c.session().settings().level_name);
    const bool listed_once = !repeated.empty() && std::ranges::count(spec.gametypes, repeated) == 1;
    // A combat mode the game data does not list (MODE.SUBMODE.UNKNOWN) falls back to the map's own.
    const std::vector<std::string>& submodes = combat_submode_keys();
    if (spec.family == "combat" && !spec.combat_mode.empty() && std::ranges::find(submodes, spec.combat_mode) == submodes.end()) {
        spec.combat_mode.clear();
        ++changed;
    }
    if (changed == 0) {
        return refusal("MODE.NAME.KEPT", "The mode's name and kinds of game are already ones the map file can hold.");
    }
    const std::string given = spec.name;
    Status done = c.set_mode(std::move(spec), std::nullopt, "Name the mode");
    if (done.ok() && given != before) {
        done.add(Diagnostic{Severity::Info, "MODE.NAME.GIVEN", "The mode is now called '" + given + "'; rename it in Map settings > Game mode.", given, {}});
    }
    if (done.ok() && listed_once) {
        done.add(Diagnostic{Severity::Info, "MODE.GAMETYPE.LISTED_ONCE",
                            "The kind of game '" + repeated + "' was listed twice; the repeat is removed. Undo puts it back.", repeated, {}});
    }
    return done;
}

Status clamp_rule_values(EditorController& c) {
    md::ModeSpec spec = c.session().mode_spec();
    model::rules::Edits spec_rules = std::exchange(spec.rules, c.session().rule_edits());
    std::size_t changed = clamp_mode_values(spec);
    const Result<StockRules> stock = stock_rules(read_balance_list(c.document()), c.session().corpus(), c.session().settings().level_name);
    if (stock.has_value() && stock.value().arena) changed += order_mercy_leads(stock.value().arena->resource.body, spec.rules);
    if (changed == 0) return refusal("MODE.SETTING.IN_RANGE", "Every mode setting and rule value is already inside its range.");
    model::rules::Edits rules = std::exchange(spec.rules, std::move(spec_rules));
    Status done = c.set_mode(std::move(spec), std::move(rules), "Bring values into range");
    if (done.ok()) {
        done.add(Diagnostic{Severity::Info, "MODE.SETTING.CLAMPED",
                            std::to_string(changed) + (changed == 1 ? " value was" : " values were") + " set to the nearest end of its range.", {}, {}});
    }
    return done;
}

std::size_t use_stock_gametypes(md::ModeSpec& spec, std::span<const dist::Identity> identities) {
    if (detail::g_mode_heal_mutant == detail::ModeHealMutant::NovelKept) return 0;
    const auto stock = std::ranges::find_if(identities, [&](const dist::Identity& i) { return i.family == spec.family && i.variant == "public"; });
    if (stock == identities.end()) return 0;
    std::size_t changed = 0;
    std::vector<std::string> gametypes;
    for (std::string& g : spec.gametypes) {
        if (dist::classify_gametype(identities, g) == dist::GametypeClass::Novel) {
            g = stock->gametype;
            ++changed;
        }
        if (std::ranges::find(gametypes, g) == gametypes.end()) gametypes.push_back(std::move(g));
    }
    spec.gametypes = std::move(gametypes);
    return changed;
}

std::array<u32, 2> team_spawn_shortfall(const md::ModeSpec& spec, std::span<const model::gameplay::Spawn> spawns) {
    if (detail::g_mode_heal_mutant == detail::ModeHealMutant::NoTeamFill || spec.team_size == 0 || spec.family == "social") return {0, 0};
    std::array<u32, 2> have{};
    for (const model::gameplay::Spawn& s : spawns) {
        if (s.team == model::gameplay::Team::Blue) ++have[0];
        else if (s.team == model::gameplay::Team::Orange) ++have[1];
    }
    return {have[0] < spec.team_size ? spec.team_size - have[0] : 0u, have[1] < spec.team_size ? spec.team_size - have[1] : 0u};
}

std::size_t order_mercy_leads(std::string_view stock_arena_body, model::rules::Edits& edits) {
    namespace rules = model::rules;
    if (detail::g_mode_heal_mutant == detail::ModeHealMutant::LeadsUnordered) return 0;
    const Result<std::vector<rules::Value>> stock = rules::known_values(rules::File::ArenaRules, stock_arena_body);
    if (!stock.has_value()) return 0;
    const auto stock_value = [&](std::string_view path) -> const rules::Value* {
        const auto it = std::ranges::find(stock.value(), path, &rules::Value::path);
        return it == stock.value().end() ? nullptr : &*it;
    };
    const rules::Value* lead = stock_value("mercy_win_point_spread");
    const rules::Value* private_lead = stock_value("mercy_win_point_spread_private");
    if (lead == nullptr || private_lead == nullptr || private_lead->field == nullptr) return 0;
    const auto effective = [&](const rules::Value& v) {
        const auto it = edits.find(rules::EditKey{rules::File::ArenaRules, v.path});
        const std::optional<double> edited = it == edits.end() ? std::nullopt : rules::parse_literal(it->second);
        return edited.value_or(v.number);
    };
    const double target = effective(*lead);
    if (effective(*private_lead) >= target) return 0;
    const rules::EditKey key{rules::File::ArenaRules, private_lead->path};
    if (target == private_lead->number) edits.erase(key);
    else edits[key] = rules::format_literal(*private_lead->field, target, private_lead->literal);
    return 1;
}

u32 rehome_range_start(std::span<const model::gameplay::Spawn> spawns) {
    constexpr u32 stride = model::gameplay::kTeamStride;
    if (detail::g_mode_heal_mutant == detail::ModeHealMutant::RehomeBlue) return 0;
    std::array<u32, 5> per_range{};   // blue, orange, spectator, social, social 4
    for (const model::gameplay::Spawn& s : spawns) {
        const std::optional<u32> first = model::spawn_range_start(s.id);
        if (first && *first / stride < per_range.size()) ++per_range[*first / stride];
    }
    if (per_range[0] + per_range[1] == 0 && per_range[3] + per_range[4] > 0) return 3 * stride;
    return per_range[1] < per_range[0] ? stride : 0;
}

namespace {

// Each borrowed spawn point repeats the same note: keep one line per code.
void add_once(Status& into, const Status& from) {
    for (const Diagnostic& d : from.diagnostics()) {
        const bool repeat = d.severity != Severity::Blocking &&
                            std::ranges::any_of(into.diagnostics(), [&](const Diagnostic& held) { return held.code == d.code; });
        if (!repeat) into.add(d);
    }
}

}  // namespace

Status use_stock_gametype(EditorController& c) {
    const IdentityTable& table = identity_table();
    if (table.rows.empty()) return refusal("MODE.GAMETYPE.NO_TABLE", "The game's list of kinds of game did not load: " + table.error);
    // The gametype comes from the family the level plays (c.mode()); the stored spec keeps its own family and rules.
    md::ModeSpec spec = c.session().mode_spec();
    const std::string stored_family = std::exchange(spec.family, c.mode().family);
    if (use_stock_gametypes(spec, table.rows) == 0) {
        return refusal("MODE.GAMETYPE.KEPT", "Every kind of game is one the game knows, or the " + spec.family + " family has no public kind of game to use.");
    }
    spec.family = stored_family;
    return c.set_mode(std::move(spec), std::nullopt, "Use the game's own kind of game");
}

Status fill_team_spawns(EditorController& c) {
    const std::array<u32, 2> need = team_spawn_shortfall(c.mode(), model::gameplay::read_gameplay(c.document()).spawns);
    if (need[0] == 0 && need[1] == 0) return refusal("MODE.SPAWNS.ENOUGH", "Both teams already have a spawn point for every player.");
    Status done;
    const std::pair<model::gameplay::Team, u32> teams[] = {{model::gameplay::Team::Blue, need[0]}, {model::gameplay::Team::Orange, need[1]}};
    for (const auto& [team, count] : teams) {
        for (u32 i = 0; i < count && done.ok(); ++i) add_once(done, c.add_spawn(team));
    }
    return done;
}

Status set_spawn_parent(EditorController& c) {
    const std::string parent = c.validation().mode_evidence().team_spawn_parent;
    if (!parent.empty()) {
        c.set_parent_level(parent);
        Status done;
        done.add(Diagnostic{Severity::Info, "MODE.PARENT.SET", "The parent level is now " + parent + "; change it in Level.", parent, {}});
        return done;
    }
    const std::vector<model::gameplay::Spawn> spawns = model::gameplay::read_gameplay(c.document()).spawns;
    Status done;
    bool added = false;
    for (const model::gameplay::Team team : {model::gameplay::Team::Blue, model::gameplay::Team::Orange}) {
        if (std::ranges::any_of(spawns, [team](const model::gameplay::Spawn& s) { return s.team == team; })) continue;
        added = true;
        add_once(done, c.add_spawn(team));
    }
    if (!added) return refusal("MODE.PARENT.KEPT", "Both teams already have a spawn point on this map.");
    return done;
}

Status set_mode_gametype(EditorController& c, std::string_view typed) {
    const std::string gametype = legal_mode_name(typed, true);
    if (!kfclvl::is_valid_gametype(gametype)) {
        return refusal("MODE.GAMETYPE", "'" + std::string(typed) + "' can't be a kind of game: use letters, digits, _ and . (at most 63).");
    }
    md::ModeSpec spec = c.session().mode_spec();
    if (!spec.gametypes.empty() && spec.gametypes.front() == gametype) return Status{};
    if (spec.gametypes.empty()) spec.gametypes.push_back(gametype);
    else spec.gametypes.front() = gametype;
    Status done = c.set_mode(std::move(spec), std::nullopt, "Kind of game");
    if (done.ok() && gametype != typed) {
        done.add(Diagnostic{Severity::Info, "MODE.GAMETYPE.CLEANED",
                            "'" + std::string(typed) + "' became '" + gametype + "': a kind of game holds only letters, digits, _ and .", gametype, {}});
    }
    return done;
}

// Typing never makes the name illegal. An emptied name stays empty while the field is open; MODE.NAME's fix names it.
Status rename_mode(EditorController& c, std::string_view typed) {
    const std::string name = legal_mode_name(typed, false);
    md::ModeSpec spec = c.session().mode_spec();
    if (spec.name == name) return Status{};
    spec.name = name;
    return c.set_mode(std::move(spec), std::nullopt, "Rename mode", true);
}

Status fix_issue(EditorController& c, const PreflightFinding& finding) {
    if (g_mutant == detail::ViewMutant::FixNoop) return Status{};
    return apply_fix(c, finding, {});
}

std::optional<Diagnostic> build_gate(const EditorController& c) {
    if (g_mutant == detail::ViewMutant::BuildGateStoredSpec) return build_refusal(c.session().mode_spec());
    return build_refusal(c.mode());
}

Status build_mode(EditorController& c, script::GraphStore* store, bool discard_edits, bool replace_own) {
    std::string why;
    const script::StarterLibrary* lib = mode_starter_library(&why);
    const script::NodeCatalog*    catalog = lib ? script_catalog(&why) : nullptr;
    if (catalog == nullptr) return refusal("GM.BUILD.CATALOG", why);
    if (store == nullptr) return refusal("GM.PAGE.NO_LEVEL", "Open a level first.");
    Result<BuildPlan> plan = plan_mode_graph(c.mode(), c.document(), *lib, *catalog);
    if (!plan.has_value()) return Status(std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end()));
    return build_mode_graph(c, *store, plan.value(), discard_edits, replace_own);
}

Status unbuild_mode(EditorController& c, script::GraphStore* store) {
    if (store == nullptr) return refusal("GM.PAGE.NO_LEVEL", "Open a level first.");
    return unbuild_mode_graph(c, *store, false);
}

Status reset_to_stock(EditorController& c, script::GraphStore* store) {
    const md::ModeSpec& stored = c.session().mode_spec();
    md::ModeSpec stock = stored;
    stock.name.clear();
    stock.kind = md::ModeKind::Stock;
    stock.settings.clear();
    stock.combat_mode.clear();
    stock.template_key.clear();
    stock.preset.clear();
    stock.parts.clear();
    const bool built = stored.rules_graph != 0 || !stored.template_built.empty();
    if (g_mutant == detail::ViewMutant::ResetKeepsGraph) stock.rules_graph = 0;
    else if (built && store != nullptr) return unbuild_mode_graph(c, *store, false, std::move(stock), {}, "Reset mode to stock");
    return c.set_mode(std::move(stock), model::rules::Edits{}, "Reset mode to stock");
}

namespace detail {
void set_view_mutant(ViewMutant m) noexcept { g_mutant = m; }
std::size_t view_rebuilds() noexcept { return g_rebuilds; }
void plant_team_unclamped_for_test(bool on) noexcept { g_team_unclamped = on; }
void plant_repeat_kept_for_test(bool on) noexcept { g_repeat_kept = on; }
}  // namespace detail

}  // namespace echo::ui::gamemode
