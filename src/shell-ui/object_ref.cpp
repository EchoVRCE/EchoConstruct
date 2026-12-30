#include <ui/object_ref.hpp>
#include <echo/document-model/document.hpp>
#include <algorithm>
#include <cctype>
#include <utility>

namespace echo::ui {
namespace {

constexpr std::string_view kDot = " \xC2\xB7 ";   // " · "

std::string folded(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return out;
}

// A generated Hierarchy label may be the kind itself: "Script 14".
bool names_its_kind(const OutlineEntry& entry) {
    return !entry.recovered && !entry.renamed && contains_ignore_case(entry.label, actor_kind_name(entry.kind));
}

// A recovered name without the hash a prefab-only label carries beside it.
std::string recovered_text(const ActorLabel& label) {
    if (label.source != LabelSource::Prefab) return label.text;
    return label.text.substr(0, label.text.find("  "));
}

ObjectRefIndex g_published;
ObjectFocus    g_focus;

}  // namespace

std::string object_ref_label(const OutlineEntry& entry, const OutlineEntry* parent) {
    std::string label = entry.label;
    if (!names_its_kind(entry)) label.append(kDot).append(actor_kind_name(entry.kind));
    if (!entry.recovered && !entry.renamed && parent != nullptr) label.append(kDot).append("in ").append(parent->label);
    return label;
}

void ObjectRefIndex::rebuild(const model::Document& doc, const ActorOutline& outline) {
    doc_ = &doc;
    ++generation_;
    refs_.clear();
    by_nodeid_.clear();
    by_actor_.clear();
    if (outline.size() != doc.actors.size()) return;
    refs_.reserve(doc.actors.size());
    by_nodeid_.reserve(doc.actors.size());
    by_actor_.reserve(doc.actors.size());
    for (u32 i = 0; i < doc.actors.size(); ++i) by_actor_.emplace(static_cast<u32>(doc.actors[i].id), i);
    for (u32 i = 0; i < doc.actors.size(); ++i) {
        const model::Actor& actor = doc.actors[i];
        const OutlineEntry* parent = nullptr;
        if (actor.parent) {
            if (const auto it = by_actor_.find(static_cast<u32>(*actor.parent)); it != by_actor_.end()) parent = &outline[it->second];
        }
        ObjectRef& ref = refs_.emplace_back(ObjectRef{actor.id, static_cast<u64>(actor.nodeid), object_ref_label(outline[i], parent), {}});
        ref.folded = folded(ref.label);
        by_nodeid_.emplace(ref.nodeid, i);
    }
}

const ObjectRef* ObjectRefIndex::by_nodeid(u64 nodeid) const {
    const auto it = by_nodeid_.find(nodeid);
    return it != by_nodeid_.end() ? &refs_[it->second] : nullptr;
}

const ObjectRef* ObjectRefIndex::by_actor(ActorId id) const {
    const auto it = by_actor_.find(static_cast<u32>(id));
    return it != by_actor_.end() && it->second < refs_.size() ? &refs_[it->second] : nullptr;
}

void ObjectRefIndex::search(std::string_view query, std::vector<u32>& out) const {
    out.clear();
    std::vector<std::string> words;
    const std::string        needle = folded(query);
    for (std::size_t at = 0; at < needle.size();) {
        const std::size_t end = std::min(needle.find(' ', at), needle.size());
        if (end > at) words.push_back(needle.substr(at, end - at));
        at = end + 1;
    }
    for (u32 i = 0; i < refs_.size(); ++i) {
        const std::string& label = refs_[i].folded;
        if (std::ranges::all_of(words, [&](const std::string& w) { return label.find(w) != std::string::npos; })) out.push_back(i);
    }
}

const ObjectRefIndex& object_refs() { return g_published; }

void publish_object_refs(const model::Document& doc, const ActorOutline& outline) { g_published.rebuild(doc, outline); }

std::string object_ref_label(const model::Document& doc, const model::Actor& actor, const NameTable& names,
                             const EditorLabels* renames) {
    if (g_published.describes(doc)) {
        if (const ObjectRef* ref = g_published.by_actor(actor.id)) return ref->label;
    }
    return object_ref_label(actor, actor.parent ? model::find_actor(doc, *actor.parent) : nullptr, names, renames);
}

std::string object_ref_label(const model::Actor& actor, const model::Actor* parent, const NameTable& names,
                             const EditorLabels* renames) {
    const auto renamed = [renames](const model::Actor& a) -> const std::string* {
        if (renames == nullptr) return nullptr;
        const auto it = renames->find(static_cast<u64>(a.nodeid));
        return it != renames->end() ? &it->second : nullptr;
    };
    const std::string_view kind = actor_kind_name(actor_kind_of(actor, false));
    if (const std::string* name = renamed(actor)) return *name + std::string(kDot) + std::string(kind);
    const ActorLabel own = actor_label_of(actor, names);
    if (own.source != LabelSource::Hash) return recovered_text(own) + std::string(kDot) + std::string(kind);
    std::string label(kind);
    if (parent != nullptr) {
        label.append(kDot).append("in ");
        if (const std::string* name = renamed(*parent)) {
            label.append(*name);
        } else {
            const ActorLabel above = actor_label_of(*parent, names);
            label.append(above.source != LabelSource::Hash ? recovered_text(above) : std::string(actor_kind_name(actor_kind_of(*parent, true))));
        }
    }
    return label;
}

std::string object_ref_label_of(const model::Document& doc, u64 nodeid, const NameTable& names) {
    if (nodeid == 0) return "None";
    if (g_published.describes(doc)) {
        const ObjectRef* ref = g_published.by_nodeid(nodeid);
        return ref != nullptr ? ref->label : std::string("Missing object");
    }
    const model::Actor* actor = model::find_actor_by_nodeid(doc, ActorNameHash{nodeid});
    return actor != nullptr ? object_ref_label(doc, *actor, names) : std::string("Missing object");
}

bool reads_as_raw_index(std::string_view text) noexcept {
    static constexpr std::string_view kForms[] = {"object #", "object ", "actor #", "(actor ", "actor "};
    const auto lower = [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); };
    const auto same_folded = [&](std::string_view a, std::string_view b) {
        return a.size() == b.size() && std::ranges::equal(a, b, [&](char x, char y) { return lower(x) == lower(y); });
    };
    // "Team Object 1" is the kind's numbered Hierarchy label: the form's word ends a kind name that starts a word.
    const auto ends_kind_name = [&](std::size_t word_end) {
        for (std::size_t k = 0; k < kActorKindCount; ++k) {
            const std::string_view kind = actor_kind_name(static_cast<ActorKind>(k));
            if (kind.size() > word_end) continue;
            const std::size_t start = word_end - kind.size();
            if (start > 0 && std::isalnum(static_cast<unsigned char>(text[start - 1])) != 0) continue;
            if (same_folded(text.substr(start, kind.size()), kind)) return true;
        }
        return false;
    };
    for (std::string_view form : kForms) {
        const bool bare_word = form.back() == ' ' && std::isalpha(static_cast<unsigned char>(form.front())) != 0;
        for (std::size_t at = 0; at + form.size() < text.size(); ++at) {
            bool match = true;
            for (std::size_t k = 0; k < form.size() && match; ++k) match = lower(text[at + k]) == form[k];
            if (!match || std::isdigit(static_cast<unsigned char>(text[at + form.size()])) == 0) continue;
            if (bare_word && ends_kind_name(at + form.size() - 1)) continue;
            return true;
        }
    }
    return false;
}

void hover_object(std::optional<ActorId> hovered) {
    g_focus.list_open = true;
    if (hovered) g_focus.hovered = hovered;
}

void show_object(ActorId id) { g_focus.shown = id; }

ObjectFocus take_object_focus() { return std::exchange(g_focus, {}); }

}  // namespace echo::ui
