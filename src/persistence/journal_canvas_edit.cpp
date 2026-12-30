// U1a: the SetCanvasEdit command kind (mirrors S4P's SetScriptConst).
#include <echo/persistence/canvas_edits.hpp>
#include <echo/document-model/commands.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/foundation/stream_sinks.hpp>
#include <algorithm>
#include <cstdio>
#include <variant>
#include <vector>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include "canvas_edit_codec.hpp"
#include "journal_entry.hpp"

namespace echo::persist {
namespace {

constexpr std::string_view kSetCanvasEdit = "SetCanvasEdit";
using Row = std::optional<model::CanvasFieldEdit>;

Diagnostic refuse(std::string code, std::string subject, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = std::move(subject);
    d.message = std::move(message);
    return d;
}

// A refusal about one element of a canvas: the element is its subject by symbol, beside the field path.
Diagnostic refuse_element(std::string code, u64 element, std::string path, std::string message) {
    Diagnostic d = refuse(std::move(code), std::move(path), std::move(message));
    d.subject_id = element;
    d.subject_kind = foundation::IdKind::Element;
    return d;
}

u64 hash_text(std::span<const u8> bytes) {
    return static_cast<u64>(rad_hash(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size())));
}

class SetCanvasEditCommand final : public model::Command {
public:
    SetCanvasEditCommand(u64 asset, u64 element, std::string path, Row next, Row previous, std::string label)
        : asset_(asset), element_(element), path_(std::move(path)), next_(std::move(next)),
          previous_(std::move(previous)), label_(std::move(label)) {}
    void apply(model::DocumentEditor& e) override { put(e, next_); }
    void revert(model::DocumentEditor& e) override { put(e, previous_); }
    std::string label() const override { return label_; }
    CommandId coalesce_key() const override {
        foundation::HashInput key(hash_text);
        key << kSetCanvasEdit << '|' << std::to_string(asset_) << '|' << foundation::HexKey(element_, foundation::k0xHex16) << '|'
            << path_ << '|' << label_;
        return static_cast<CommandId>(key.finish() | 1u);
    }
    std::size_t approx_bytes() const override {
        return sizeof(*this) + 3 * path_.size() + label_.size() + (next_ ? next_->value.size() : 0) +
               (previous_ ? previous_->value.size() : 0);
    }

private:
    void put(model::DocumentEditor& e, const Row& row) const {
        if (row) e.set_canvas_edit(*row);
        else e.clear_canvas_edit(asset_, element_, path_);
    }

    u64         asset_;
    u64         element_;
    std::string path_;
    Row         next_;
    Row         previous_;
    std::string label_;
};

void write_row(ByteWriter& w, const Row& row) {
    w.boolv(row.has_value());
    if (row) write_canvas_edit(w, *row);
}

bool read_row(ByteReader& r, Row& row) {
    if (!r.boolv()) return r.ok();
    model::CanvasFieldEdit e;
    bool                   element_read = true;
    if (!read_canvas_edit(r, e, element_read)) return false;
    row = std::move(e);
    return true;
}

AuthoredCommand make_set_canvas_edit(u64 asset, u64 element, std::string path, Row next, Row previous,
                                     std::string label) {
    ByteWriter w;
    w.u64v(asset);
    write_canvas_element(w, element);
    w.str(path);
    write_row(w, next);
    write_row(w, previous);
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(kSetCanvasEdit);
    out.entry.payload = w.take();
    out.command = std::make_unique<SetCanvasEditCommand>(asset, element, std::move(path), std::move(next),
                                                         std::move(previous), std::move(label));
    return out;
}

bool names_field(const Row& row, u64 asset, u64 element, const std::string& path) {
    return !row || (row->asset == asset && row->element == element && row->path == path);
}

AuthoredCommand read_set_canvas_edit(ByteReader& r, const model::Document*, bool*) {
    const u64                asset = r.u64v();
    const std::optional<u64> element = read_canvas_element(r);
    std::string              path = r.str();
    Row next, previous;
    if (!r.ok() || !element || path.empty() || !read_row(r, next) || !read_row(r, previous)) return {};
    std::string label = r.str();
    if (!r.ok() || !names_field(next, asset, *element, path) || !names_field(previous, asset, *element, path)) return {};
    return make_set_canvas_edit(asset, *element, std::move(path), std::move(next), std::move(previous), std::move(label));
}

AuthoredCommand sample_set_canvas_edit() {
    model::CanvasFieldEdit next{0x1122334455667788ull, 0xabull, "text", {'H', 'i'}};
    return make_set_canvas_edit(next.asset, next.element, next.path, next, std::nullopt, "Canvas text");
}

Row row_of(const model::Document& doc, u64 asset, u64 element, std::string_view path) {
    for (const model::CanvasFieldEdit& e : doc.canvas_edits) {
        if (e.asset == asset && e.element == element && e.path == path) return e;
    }
    return std::nullopt;
}

}  // namespace

Result<AuthoredCommand> author_set_canvas_edit(const model::Document& doc, model::CanvasFieldEdit next, std::string label) {
    if (next.path.empty()) {
        return std::vector<Diagnostic>{refuse_element("PRJ.CANVAS_EDIT.KEY", next.element, next.path,
                                                      "The editor sent a screen change without saying what to change. Nothing was changed; copy details and report it.")};
    }
    Row previous = row_of(doc, next.asset, next.element, next.path);
    const u64   asset = next.asset;
    const u64   element = next.element;
    std::string path = next.path;
    return make_set_canvas_edit(asset, element, std::move(path), std::move(next), std::move(previous), std::move(label));
}

Result<AuthoredCommand> author_clear_canvas_edit(const model::Document& doc, u64 asset, u64 element,
                                                 std::string_view path, std::string label) {
    Row previous = row_of(doc, asset, element, path);
    if (!previous) {
        return std::vector<Diagnostic>{refuse_element("PRJ.CANVAS_EDIT.NONE", element, std::string(path),
                                                      "This screen setting has no change of yours to remove; it already shows the game's value.")};
    }
    return make_set_canvas_edit(asset, element, std::string(path), std::nullopt, std::move(previous), std::move(label));
}

namespace {

constexpr FieldId kUiAsset{21};

CsNameHash canvas_system() {
    static const CsNameHash system = [] {
        if (const CsNameHash s = codecs::system_of_type("CCanvasUICRWin10"); s != CsNameHash{}) return s;
        for (const codecs::ComponentSpaceKey& k : codecs::component_space_keys()) {
            if (k.type_name == "CCanvasUICRWin10") return static_cast<CsNameHash>(k.system);
        }
        return CsNameHash{};
    }();
    return system;
}

const model::ComponentInstance* canvas_row(const model::Actor& actor, u32 k = 0) {
    for (const model::ComponentInstance* c : model::components_in_canonical_order(actor)) {
        if (c->system != canvas_system()) continue;
        if (k == 0) return c;
        --k;
    }
    return nullptr;
}

u64 shown_by(const model::ComponentInstance& row) {
    for (const auto& [field, value] : row.fields) {
        if (field != kUiAsset) continue;
        u64 asset = 0;
        if (const Symbol64* s = std::get_if<Symbol64>(&value.v)) asset = static_cast<u64>(*s);
        else if (const u64* u = std::get_if<u64>(&value.v)) asset = *u;
        return asset == ~u64{0} ? 0 : asset;
    }
    return 0;
}

void name_canvas(model::ComponentInstance& row, u64 asset) {
    for (auto& [field, value] : row.fields) {
        if (field != kUiAsset) continue;
        if (std::holds_alternative<Symbol64>(value.v)) value.v = static_cast<Symbol64>(asset);
        else value.v = asset;
    }
}

std::string hex16(u64 v) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
    return text;
}

template <class T>
std::vector<Diagnostic> failure(const Result<T>& r) {
    return std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end());
}

}  // namespace

u64 actor_shown_canvas(const model::Actor& actor, u32 canvas_row_index) {
    const model::ComponentInstance* row = canvas_row(actor, canvas_row_index);
    return row != nullptr ? shown_by(*row) : 0;
}

void show_stock_canvases(const model::Document& doc, model::Actor& actor) {
    for (model::ComponentInstance& row : actor.components) {
        if (row.system != canvas_system()) continue;
        if (const u64 shown = shown_by(row); shown != 0) name_canvas(row, model::canvas_source(doc, shown));
    }
}

std::vector<u64> shown_canvases(const model::Document& doc) {
    std::vector<u64> out;
    for (const model::Actor& a : doc.actors) {
        for (const model::ComponentInstance& c : a.components) {
            if (c.system != canvas_system()) continue;
            if (const u64 asset = shown_by(c); asset != 0) out.push_back(asset);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<u64> actors_showing(const model::Document& doc, u64 canvas) {
    std::vector<u64> out;
    for (const model::Actor& a : doc.actors) {
        const bool shows = std::ranges::any_of(a.components, [&](const model::ComponentInstance& c) {
            const u64 asset = c.system == canvas_system() ? shown_by(c) : 0;
            return asset != 0 && (asset == canvas || model::canvas_source(doc, asset) == canvas);
        });
        if (shows) out.push_back(static_cast<u64>(a.nodeid));
    }
    return out;
}

u64 actor_canvas_copy(const model::Actor& actor, u64 source, u32 canvas_row_index) {
    std::string key = "canvas/" + hex16(source) + "/" + hex16(static_cast<u64>(actor.nodeid));
    if (canvas_row_index > 0) key += "/" + std::to_string(canvas_row_index);
    return static_cast<u64>(rad_hash(key));
}

namespace {

struct ActorCanvas {
    const model::Actor*             actor{};
    const model::ComponentInstance* row{};
    u64                             shown{}, source{}, copy{};
};

std::optional<ActorCanvas> actor_canvas(const model::Document& doc, ActorId id, u32 k) {
    const auto actor = std::find_if(doc.actors.begin(), doc.actors.end(), [&](const model::Actor& a) { return a.id == id; });
    if (actor == doc.actors.end()) return std::nullopt;
    const model::ComponentInstance* row = canvas_row(*actor, k);
    const u64 shown = row != nullptr ? shown_by(*row) : 0;
    if (shown == 0) return std::nullopt;
    const u64 source = model::canvas_source(doc, shown);
    return ActorCanvas{&*actor, row, shown, source, actor_canvas_copy(*actor, source, k)};
}

}  // namespace

std::optional<u64> actor_unique_element_name(const model::Document& doc, ActorId id, u64 element, u32 canvas_row) {
    const std::optional<ActorCanvas> c = actor_canvas(doc, id, canvas_row);
    if (!c) return std::nullopt;
    // "unique/<copy>/<element>" with the element as it is stored: the names every version has minted.
    foundation::HashInput name(hash_text);
    name << "unique/" << foundation::HexKey(c->copy) << '/' << foundation::HexKey(element, foundation::k0xHex16);
    return name.finish();
}

std::size_t screens_sharing_element(const model::Document& doc, u64 source, u64 element) {
    std::size_t screens = 0;
    for (const model::Actor& a : doc.actors) {
        for (const model::ComponentInstance& c : a.components) {
            if (c.system != canvas_system()) continue;
            const u64 shown = shown_by(c);
            if (shown != 0 && model::canvas_source(doc, shown) == source &&
                model::find_canvas_edit(doc, shown, element, codecs::kUniqueButtonPath) == nullptr)
                ++screens;
        }
    }
    return screens;
}

namespace {

// author_replace_component finds a row by system and instance name, so an earlier canvas row of the same name
// would take the re-point instead.
std::optional<Diagnostic> ambiguous_row(const ActorCanvas& c) {
    for (const model::ComponentInstance& other : c.actor->components) {
        if (&other == c.row) return std::nullopt;
        if (other.system == canvas_system() && other.instance_name == c.row->instance_name)
            return refuse("PRJ.CANVAS_EDIT.AMBIGUOUS_ROW", c.actor->name,
                          "This object has two screens with the same name, so the editor can't tell which one to change. Delete or rename one of them, then try again.");
    }
    return std::nullopt;
}

Diagnostic no_canvas(const model::Document& doc, ActorId id) {
    const auto actor = std::find_if(doc.actors.begin(), doc.actors.end(), [&](const model::Actor& a) { return a.id == id; });
    return refuse("PRJ.CANVAS_EDIT.NO_CANVAS", actor != doc.actors.end() ? actor->name : std::string(),
                  "This object has no screen to edit. Select an object that shows a screen, such as a kiosk.");
}

// Re-points the actor at its own copy and carries over every edit of the canvas it showed that `keep` accepts.
// Edits the copy still holds from an earlier life (and `keep` does not carry) are cleared, so the copy shows
// exactly what the actor showed.
using Problems = std::vector<Diagnostic>;

Problems repoint(const model::Document& doc, ActorId id, const ActorCanvas& c, u64 to, std::vector<AuthoredCommand>& parts,
                 const std::string& label) {
    model::ComponentInstance repointed = *c.row;
    name_canvas(repointed, to);
    Result<AuthoredCommand> cmd = author_replace_component(doc, id, std::move(repointed), label);
    if (!cmd.ok()) return failure(cmd);
    parts.push_back(std::move(cmd.value()));
    return {};
}

template <class Keep>
Problems move_to_own_copy(const model::Document& doc, ActorId id, const ActorCanvas& c, Keep keep,
                        std::vector<AuthoredCommand>& parts, const std::string& label) {
    if (Problems p = repoint(doc, id, c, c.copy, parts, label); !p.empty()) return p;
    const std::span<const model::CanvasFieldEdit> carried = model::canvas_edits_of(doc, c.shown);
    for (const model::CanvasFieldEdit& stale : model::canvas_edits_of(doc, c.copy)) {
        const bool overwritten = std::any_of(carried.begin(), carried.end(), [&](const model::CanvasFieldEdit& e) {
            return e.element == stale.element && e.path == stale.path && keep(e);
        });
        if (overwritten) continue;
        Result<AuthoredCommand> clear = author_clear_canvas_edit(doc, c.copy, stale.element, stale.path, label);
        if (!clear.ok()) return failure(clear);
        parts.push_back(std::move(clear.value()));
    }
    for (const model::CanvasFieldEdit& e : carried) {
        if (!keep(e)) continue;
        Result<AuthoredCommand> set = author_set_canvas_edit(doc, {c.copy, e.element, e.path, e.value, c.source}, label);
        if (!set.ok()) return failure(set);
        parts.push_back(std::move(set.value()));
    }
    return {};
}

// A duplicate shows its original's copy until it is changed. Before the original changes, each such duplicate gets a
// copy of its own.
Problems release_sharers(const model::Document& doc, const ActorCanvas& c, std::vector<AuthoredCommand>& parts, const std::string& label) {
    const auto shows_copy = [&](const model::ComponentInstance& row) { return row.system == canvas_system() && shown_by(row) == c.copy; };
    for (const model::Actor& a : doc.actors) {
        if (&a == c.actor || std::none_of(a.components.begin(), a.components.end(), shows_copy)) continue;
        for (u32 k = 0; const model::ComponentInstance* row = canvas_row(a, k); ++k) {
            if (!shows_copy(*row)) continue;
            const ActorCanvas sharer{&a, row, c.copy, c.source, actor_canvas_copy(a, c.source, k)};
            if (std::optional<Diagnostic> ambiguous = ambiguous_row(sharer)) return {*ambiguous};
            if (Problems p = move_to_own_copy(doc, a.id, sharer, [](const model::CanvasFieldEdit&) { return true; }, parts, label); !p.empty()) return p;
        }
    }
    return {};
}

Result<AuthoredCommand> one_entry(std::vector<AuthoredCommand> parts, std::string label) {
    if (parts.size() == 1) return std::move(parts.front());
    return author_compound(std::move(parts), std::move(label));
}

}  // namespace

Result<AuthoredCommand> author_actor_canvas_edits(const model::Document& doc, ActorId id, std::vector<CanvasValue> values,
                                                  std::string label, u32 canvas_row_index) {
    const std::optional<ActorCanvas> c = actor_canvas(doc, id, canvas_row_index);
    if (!c || values.empty()) return std::vector<Diagnostic>{no_canvas(doc, id)};
    const bool adds_a_button = std::any_of(values.begin(), values.end(), [](const CanvasValue& v) {
        return v.path == codecs::kCanvasAddPath && codecs::adds_button(v.value);
    });
    if (adds_a_button && !codecs::actor_takes_button_presses(*c->actor)) {
        return std::vector<Diagnostic>{refuse(
            "PRJ.CANVAS_EDIT.NOT_PRESSABLE", c->actor->name,
            "Buttons can't be added to this screen: it is drawn on the object's model, and the game only presses buttons "
            "on a screen it builds itself. Copying that in would add a second screen to the level. "
            ""
            "Add buttons to a screen that already takes presses, such as a kiosk "
            "screen.")};
    }
    std::vector<AuthoredCommand> parts;
    if (c->shown != c->copy) {
        if (std::optional<Diagnostic> ambiguous = ambiguous_row(*c)) return std::vector<Diagnostic>{*ambiguous};
        const auto keep = [&](const model::CanvasFieldEdit& e) {
            return std::none_of(values.begin(), values.end(),
                                [&](const CanvasValue& v) { return v.element == e.element && v.path == e.path; });
        };
        if (Problems p = move_to_own_copy(doc, id, *c, keep, parts, label); !p.empty()) return p;
    } else if (Problems p = release_sharers(doc, *c, parts, label); !p.empty()) {
        return p;
    }
    for (CanvasValue& v : values) {
        Result<AuthoredCommand> set =
            author_set_canvas_edit(doc, {c->copy, std::move(v.element), std::move(v.path), std::move(v.value), c->source}, label);
        if (!set.ok()) return failure(set);
        parts.push_back(std::move(set.value()));
    }
    return one_entry(std::move(parts), std::move(label));
}

Result<AuthoredCommand> author_actor_canvas_clear(const model::Document& doc, ActorId id, u64 element,
                                                  CanvasClear what, std::string label, u32 canvas_row_index) {
    const std::optional<ActorCanvas> c = actor_canvas(doc, id, canvas_row_index);
    if (!c) return std::vector<Diagnostic>{no_canvas(doc, id)};
    if (std::optional<Diagnostic> ambiguous = ambiguous_row(*c)) return std::vector<Diagnostic>{*ambiguous};
    const auto cleared = [&](const model::CanvasFieldEdit& e) {
        return e.element == element && (what == CanvasClear::Element || e.path != codecs::kCanvasAddPath);
    };
    const std::span<const model::CanvasFieldEdit> shown_edits = model::canvas_edits_of(doc, c->shown);
    if (std::none_of(shown_edits.begin(), shown_edits.end(), cleared)) {
        return std::vector<Diagnostic>{refuse_element("PRJ.CANVAS_EDIT.NONE", element, {},
                                                      "This screen part has no changes of yours to reset; it already shows the game's version.")};
    }
    std::vector<AuthoredCommand> parts;
    if (c->shown == c->copy) {
        if (Problems p = release_sharers(doc, *c, parts, label); !p.empty()) return p;
    }
    const bool keeps_any = std::any_of(shown_edits.begin(), shown_edits.end(), [&](const model::CanvasFieldEdit& e) { return !cleared(e); });
    if (!keeps_any) {
        // Nothing of the copy is left: the actor shows the stock canvas again, so no empty copy is left named
        // by a uiasset that the export would not ship.
        if (Problems p = repoint(doc, id, *c, c->source, parts, label); !p.empty()) return p;
    }
    if (c->shown == c->copy) {
        for (const model::CanvasFieldEdit& e : shown_edits) {
            if (!cleared(e)) continue;
            Result<AuthoredCommand> clear = author_clear_canvas_edit(doc, c->copy, e.element, e.path, label);
            if (!clear.ok()) return failure(clear);
            parts.push_back(std::move(clear.value()));
        }
    } else if (keeps_any) {
        const auto keep = [&](const model::CanvasFieldEdit& e) { return !cleared(e); };
        if (Problems p = move_to_own_copy(doc, id, *c, keep, parts, label); !p.empty()) return p;
    }
    return one_entry(std::move(parts), std::move(label));
}

namespace journal {
std::span<const Entry> canvas_edit_journal_entries() noexcept {
    static const std::array<Entry, 1> kEntries{{
        {kSetCanvasEdit, &read_set_canvas_edit, &sample_set_canvas_edit},
    }};
    return kEntries;
}
}  // namespace journal

}  // namespace echo::persist
