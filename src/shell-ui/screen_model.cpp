#include <ui/screen_model.hpp>

#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <string_view>

#include <ui/object_names.hpp>
#include <ui/stock_scripts.hpp>

namespace echo::ui {
namespace {

constexpr u64 kFnvOffset = 0xcbf29ce484222325ull;
constexpr u64 kFnvPrime = 0x100000001b3ull;

const codecs::CanvasField* field_named(const codecs::CanvasElement& e, std::string_view path) {
    const auto at = std::ranges::find(e.fields, path, &codecs::CanvasField::path);
    return at != e.fields.end() ? &*at : nullptr;
}

// The first line of a text, or "" for an element that shows none.
std::string words_shown(const codecs::CanvasDoc& doc, const codecs::CanvasElement& e) {
    const codecs::CanvasField* text = field_named(e, "text");
    if (text == nullptr) return {};
    const char* const at = reinterpret_cast<const char*>(doc.bytes.data() + text->offset);
    const std::string all(at, strnlen(at, text->width));
    return all.substr(0, all.find('\n'));
}

// "00" and "-- : --" say nothing by themselves.
bool says_something(std::string_view text) {
    return std::ranges::count_if(text, [](char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0 || (c & 0x80) != 0; }) > 1;
}

// "Bannertopgroup_bg" -> "banner_top_group_bg". The game also marks one side or one of several with a last letter: "bannerl".
std::string words_joined(std::string_view name) {
    std::string out, word;
    const auto  end_word = [&] {
        std::string apart = word.size() < 5 ? word : known_words_apart(word);
        if (apart.empty() && std::string_view("abcdelr").find(word.back()) != std::string_view::npos) {
            apart = known_words_apart(std::string_view(word).substr(0, word.size() - 1));
            if (!apart.empty()) apart += std::string(" ") + word.back();
        }
        out += apart.empty() ? word : apart;
        word.clear();
    };
    char before = '\0';
    for (const char c : name) {
        const bool letter = std::isalpha(static_cast<unsigned char>(c)) != 0;
        if (!letter || (std::isupper(static_cast<unsigned char>(c)) != 0 && std::islower(static_cast<unsigned char>(before)) != 0)) {
            end_word();
            if (letter) out += '_';
        }
        if (letter) word += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        else out += c;
        before = c;
    }
    end_word();
    std::ranges::replace(out, ' ', '_');
    return out;
}

// "team_orange_bg" is the dark copy behind the text "team_orange", or the backdrop of a group.
std::string from_game_name(std::string name, bool text) {
    if (name.starts_with('~')) name.erase(0, 1);
    name = words_joined(name);
    for (const std::string_view back : {"_bg", "_background", "_bckg"}) {
        if (!name.ends_with(back)) continue;
        name.erase(name.size() - back.size());
        name += text ? "_shadow" : "_background";
        break;
    }
    return plain_object_name(name);
}

u64 fnv(u64 h, const void* data, std::size_t n) noexcept {
    const auto* p = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * kFnvPrime;
    return h;
}

u64 fnv(u64 h, std::string_view s) noexcept {
    const u64 n = s.size();
    return fnv(fnv(h, &n, sizeof n), s.data(), s.size());
}

u64 fingerprint_of(u64 source, std::span<const model::CanvasFieldEdit> edits) noexcept {
    u64 h = fnv(kFnvOffset, &source, sizeof source);
    for (const model::CanvasFieldEdit& e : edits) {
        h = fnv(h, &e.element, sizeof e.element);
        h = fnv(h, e.path);
        h = fnv(h, std::string_view(reinterpret_cast<const char*>(e.value.data()), e.value.size()));
        h = fnv(h, &e.source, sizeof e.source);
    }
    return h;
}

// Parents from +92. A parent loop is cut where the walk first meets it, so every element is reached exactly once
// from the roots.
void build_tree(const std::vector<codecs::UiPrimitive>& prims, bool parent_off, ScreenView& view) {
    const std::size_t n = view.doc.elements.size();
    view.parents.assign(n, -1);
    for (std::size_t i = 0; i < n && i < prims.size(); ++i) {
        const i32 p = parent_off ? prims[i].parent + 1 : prims[i].parent;
        if (p >= 0 && static_cast<std::size_t>(p) < n && static_cast<std::size_t>(p) != i) view.parents[i] = p;
    }
    enum : u8 { kUnseen, kOnPath, kDone };
    std::vector<u8>  state(n, kUnseen);
    std::vector<u32> path;
    for (u32 i = 0; i < n; ++i) {
        u32 at = i;
        while (state[at] == kUnseen) {
            state[at] = kOnPath;
            path.push_back(at);
            if (view.parents[at] < 0) break;
            const u32 up = static_cast<u32>(view.parents[at]);
            if (state[up] == kOnPath) {
                view.parents[at] = -1;
                break;
            }
            at = up;
        }
        for (u32 p : path) state[p] = kDone;
        path.clear();
    }
    view.children.assign(n, {});
    for (u32 i = 0; i < n; ++i) {
        if (view.parents[i] < 0) view.roots.push_back(i);
        else view.children[static_cast<u32>(view.parents[i])].push_back(i);
    }
}

}  // namespace

std::vector<std::string> plain_element_names(const ScreenView& view, const std::function<std::string(u64)>& game_name) {
    const std::vector<codecs::CanvasElement>& elements = view.doc.elements;
    std::vector<std::string>                  names;
    std::map<std::string, u32>                uses;
    std::vector<bool>                         counted(elements.size());
    names.reserve(elements.size());
    for (std::size_t i = 0; i < elements.size(); ++i) {
        const codecs::CanvasElement& e = elements[i];
        const auto                   kind = static_cast<codecs::UiPrimType>(e.kind_code);
        const std::string            text = words_shown(view.doc, e);
        const bool                   speaks = says_something(text);
        std::string                  name = speaks ? text : from_game_name(game_name(e.name_sym), kind == codecs::UiPrimType::Text);
        counted[i] = !speaks;
        if (name.empty() && kind == codecs::UiPrimType::Sprite) {
            const codecs::CanvasField* picture = field_named(e, "resource");
            u64                        asset = 0;
            if (picture != nullptr && picture->width == sizeof asset) std::memcpy(&asset, view.doc.bytes.data() + picture->offset, sizeof asset);
            if (const std::string shown = asset != 0 ? from_game_name(game_name(asset), false) : std::string(); !shown.empty()) name = "Picture: " + shown;
        }
        if (name.empty()) {
            name = kind == codecs::UiPrimType::Text     ? "Text"
                   : kind == codecs::UiPrimType::Sprite ? "Picture"
                   : kind == codecs::UiPrimType::Group  ? "Group"
                                                        : "Panel";
        }
        if (counted[i]) ++uses[name];
        names.push_back(std::move(name));
    }
    std::map<std::string, u32> seen;
    for (std::size_t i = 0; i < names.size(); ++i) {
        const codecs::CanvasElement& e = elements[i];
        if (counted[i] && uses[names[i]] > 1) names[i] += " " + std::to_string(++seen[names[i]]);
        if (const std::string text = counted[i] ? words_shown(view.doc, e) : std::string(); !text.empty()) names[i] += "  \"" + text + "\"";
    }
    return names;
}

u64 r15_pointer_interact_type() noexcept {
    static const u64 type = rad_hash_seeded(~0ull, "R15PointerInteractBehavior");
    return type;
}

ScreenModelCache::ScreenModelCache(CanvasBytesView bytes, std::size_t capacity)
    : bytes_(std::move(bytes)), capacity_(capacity == 0 ? 1 : capacity) {}

void ScreenModelCache::clear() {
    entries_.clear();
    ages_.clear();
}

std::shared_ptr<const ScreenView> ScreenModelCache::view(const model::Document& doc, u64 shown) {
    const u64 source = model::canvas_source(doc, shown);
    const u64 fingerprint = ignore_edits_ ? source : fingerprint_of(source, model::canvas_edits_of(doc, shown));
    if (const auto it = entries_.find(shown); it != entries_.end()) {
        ages_.splice(ages_.begin(), ages_, it->second.age);
        if (it->second.fingerprint == fingerprint && !always_rebuild_) return it->second.view;
        it->second.fingerprint = fingerprint;
        it->second.view = build(doc, shown, source);
        return it->second.view;
    }
    if (entries_.size() >= capacity_) {
        entries_.erase(ages_.back());
        ages_.pop_back();
    }
    ages_.push_front(shown);
    Entry& entry = entries_[shown];
    entry.fingerprint = fingerprint;
    entry.age = ages_.begin();
    entry.view = build(doc, shown, source);
    return entry.view;
}

std::shared_ptr<const ScreenView> ScreenModelCache::build(const model::Document& doc, u64 shown, u64 source) {
    ++builds_;
    auto view = std::make_shared<ScreenView>();
    view->shown = shown;
    view->source = source;
    const std::vector<u8>* stock = bytes_ ? bytes_(source) : nullptr;
    if (stock == nullptr) {
        view->problems.push_back({Severity::Blocking, "CANVAS.NO_STOCK",
                                  "The canvas file was not found in your game install, so it cannot be shown or edited.", {}, std::nullopt});
        return view;
    }
    Result<codecs::CanvasDoc> plain = codecs::decode_canvas(*stock);
    if (!plain.ok()) {
        view->problems.push_back(plain.diagnostics().front());
        return view;
    }
    view->doc = std::move(plain.value());
    view->doc.asset = source;
    const std::span<const model::CanvasFieldEdit> edits = ignore_edits_ ? std::span<const model::CanvasFieldEdit>() : model::canvas_edits_of(doc, shown);
    if (!edits.empty()) {
        const codecs::CanvasBytesLookup donors = [this](u64 id) -> std::optional<std::vector<u8>> {
            const std::vector<u8>* bytes = bytes_(id);
            return bytes != nullptr ? std::optional<std::vector<u8>>(*bytes) : std::nullopt;
        };
        Result<codecs::CanvasDoc> edited = codecs::apply_canvas_edits_doc(*stock, source, edits, donors);
        if (edited.ok()) {
            view->doc = std::move(edited.value());
        } else {
            view->edits_fit = false;
            view->problems.push_back(edited.diagnostics().front());
        }
    }
    if (Result<std::vector<std::array<f32, 4>>> rects = codecs::canvas_layout_px(view->doc); rects.ok()) {
        view->rects_px = std::move(rects.value());
    } else {
        view->problems.push_back(rects.diagnostics().front());
    }
    if (Result<codecs::UiCanvas> decoded = codecs::decode_ui_canvas(view->doc.bytes); decoded.ok()) {
        build_tree(decoded.value().prims, parent_off_, *view);
        const std::vector<codecs::UiBehaviour>& behaviours = decoded.value().behaviours;
        for (u32 b = 0; b < behaviours.size(); ++b) {
            if (behaviours[b].type == r15_pointer_interact_type() && behaviours[b].prim < view->doc.elements.size())
                view->buttons.push_back({behaviours[b].prim, b});
        }
    }
    return view;
}

}  // namespace echo::ui
