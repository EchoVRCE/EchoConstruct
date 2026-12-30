#include "json_util.hpp"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <charconv>
#include <mutex>
#include <ostream>
#include <unordered_map>

#include <echo/document-model/document.hpp>
#include <echo/foundation/work_counters.hpp>
#include <ui/names.hpp>
#include <ui/object_ref.hpp>

#include "row_source.hpp"

namespace echo::agent {

Json json_text_field(ui::UserText text) { return Json(text.str()); }

std::string without_folders(std::string_view text) {
    const auto letter    = [](char ch) { return std::isalpha(static_cast<unsigned char>(ch)) != 0; };
    const auto separator = [](char ch) { return ch == '\\' || ch == '/'; };
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const bool path = letter(text[i]) && i + 2 < text.size() && text[i + 1] == ':' && separator(text[i + 2]) && (i == 0 || !letter(text[i - 1]));
        if (path) {
            // A folder's name may hold spaces, so the path runs to a character no path holds or to the sentence's end.
            const std::size_t stop = std::min(text.find_first_of("\"'<>|*?:;,\r\n", i + 2), text.find(". ", i));
            i = text.substr(0, stop).find_last_of("\\/");
            continue;
        }
        out += text[i];
    }
    return out;
}

// The one friend of mcp::Json's written forms in the agent (FWR-149 R1 (a)): every key byte goes `o << HexKey`.
struct JsonKeys {
    static void write(std::ostream& o, const KeyText& key) {
        key.for_each_part([&](const KeyText::Part& p) {
            if (p.is_key) o << HexKey(p.value, p.spec);
            else o << p.text;
        });
    }
    static Json id(const HexKey& key, std::string_view prefix) {
        return Json::written([&](std::ostream& o) {
            if (!perf::mutant("f6s0-skip-prefix")) o << prefix;
            o << key;
        });
    }
    static Json id(const KeyText& key) {
        return Json::written([&](std::ostream& o) { write(o, key); });
    }
    static void member(Json& obj, const KeyText& key, Json value) {
        obj.set_written([&](std::ostream& o) { write(o, key); }, std::move(value));
    }
};

Json id_json(const HexKey& key, std::string_view prefix) { return JsonKeys::id(key, prefix); }
Json id_json(const KeyText& key) { return JsonKeys::id(key); }

void set_id(Json& obj, std::string_view field, HexKey id, IdKind kind, std::string_view prefix) {
    obj.set(field, id_json(id, prefix));
    obj.set(std::string(field) + "_name", foundation::id_name(id.value(), kind));
}

void set_id(Json& obj, std::string_view field, const KeyText& id) {
    obj.set(field, id_json(id));
    if (id.keyed()) obj.set(std::string(field) + "_name", foundation::id_name(id.key_value(0), id.key_kind(0)));
}

void set_keyed(Json& obj, const KeyText& key, Json value) { JsonKeys::member(obj, key, std::move(value)); }

namespace {

bool is_prose(std::string_view s) noexcept { return s.find_first_of(" \t\n") != std::string_view::npos; }

// The object and light handles the agent passes back to ops (FWR-96); their shape is the HandleTable's (FWR-109).
bool names_handle(std::string_view s) noexcept { return is_handle(s) && !perf::mutant("ux2c3-no-handle-name"); }

// The length of the id at the start of `s` that ops take only as it is spelled; 0: none.
std::size_t op_id_size(std::string_view s) noexcept {
    std::size_t prefix = 0;
    for (const std::string_view p : {"a:", "l:", "vz:", "mat:", "map:"})
        if (s.starts_with(p)) prefix = p.size();
    if (prefix == 0) return 0;
    std::size_t end = prefix;
    while (end < s.size() && std::isalnum(static_cast<unsigned char>(s[end])) != 0) ++end;
    return names_handle(s.substr(0, end)) || ui::has_id_token(s.substr(prefix, end - prefix)) ? end : 0;
}

bool is_id_field(const Json& j) {
    if (!j.is_string()) return false;
    const std::string& s = j.as_string();
    return !is_prose(s) && (ui::has_id_token(s) || names_handle(s));
}

// Answers one plan request on the main thread. Handles are looked up in maps built on first use within one call, so a
// long handle list costs O(actors + handles), not O(actors) per handle; the maps never outlive the call, so a document
// edited between two calls is never read through a stale pointer.
class MainNamer {
public:
    MainNamer(const ui::NameTable& names, const model::Document* doc) : names_(names), doc_(doc) {}

    Json text(std::string_view s) const { return json_text_field(ui::user_text(s, names_, doc_)); }

    // A sentence keeps each id an op takes, as an id field does, and gains the object's name: `a:123 (Blue wall)`.
    std::string prose(std::string_view s) {
        std::string out;
        std::size_t copied = 0;
        for (std::size_t at = 0; at < s.size();) {
            const bool        inside_word = at > 0 && std::isalnum(static_cast<unsigned char>(s[at - 1])) != 0;
            const std::size_t size        = inside_word ? 0 : op_id_size(s.substr(at));
            if (size == 0) {
                ++at;
                continue;
            }
            const std::string id(s.substr(at, size));
            out += ui::user_text(s.substr(copied, at - copied), names_, doc_).str() + id;
            const Json name = names_handle(id) ? handle(id) : text(s.substr(at + id.find(':') + 1, size - id.find(':') - 1));
            if (name.is_string() && !name.as_string().empty()) out += " (" + name.as_string() + ")";
            copied = at += size;
        }
        return out + ui::user_text(s.substr(copied), names_, doc_).str();
    }

    Json handle(const std::string& id) {
        if (doc_ == nullptr) return {};
        return handle_kind(id) == HandleKind::Actor ? actor_name(id) : light_name(id);
    }

private:
    // The name the GUI draws for the object: its nodeid through the same gate.
    Json actor_name(const std::string& handle) {
        const std::optional<u64> key = editor_handles().key_of(handle);
        if (!key) return {};
        if (actors_.empty())
            for (const model::Actor& a : doc_->actors) actors_.emplace(handle_key(a), &a);
        const auto it = actors_.find(*key);
        return it == actors_.end() ? Json{} : text(ui::object_ref_label(*doc_, *it->second, names_));
    }

    // The name the outliner and inspector show for the light (FWR-101), through the same gate.
    Json light_name(const std::string& handle) {
        const std::optional<LightId> id = light_of_handle(handle);
        if (!id) return {};
        if (lights_.empty())
            for (const model::SceneLight& light : doc_->lights) lights_.emplace(static_cast<u32>(light.id), &light);
        const auto it = lights_.find(static_cast<u32>(*id));
        return it == lights_.end() ? Json{} : text(light_shown_name(*it->second));
    }

    const ui::NameTable&                              names_;
    const model::Document*                            doc_;
    std::unordered_map<u64, const model::Actor*>      actors_;
    std::unordered_map<u32, const model::SceneLight*> lights_;
};

// Writes one result as the agent reads it from a finished pass's memo and answers. NamingPass::plan() walks in this
// order and saw every string this walk reads.
class Shower {
public:
    using Form = NamingPass::Form;
    Shower(const NamingPass::ShownMemo& memo, const std::vector<Json>& plain, const std::vector<Json>& answers)
        : memo_(memo), plain_(plain), answers_(answers) {}

    // An id field keeps its id and gains its name beside it; every other string is written by json_text_field().
    Json shown(const Json& value) {
        if (value.is_string()) {
            const NamingPass::ShownEntry& e = entry(value.as_string());
            return e.form == Form::Id ? value : e.form == Form::Plain ? plain_[e.slot] : answers_[e.slot];
        }
        if (value.is_array()) {
            Json out = Json::array();
            for (const Json& item : value.items()) out.push(shown(item));
            return out;
        }
        if (!value.is_object()) return value;
        Json out = Json::object();
        for (std::size_t i = 0; i < value.size(); ++i) {
            const std::string& key        = value.keys()[i];
            const Json&        item       = value.items()[i];
            if (key == "call" && item.is_object() && !perf::mutant("agent-call-shown")) {   // a suggested tool call is protocol bytes: sent back as it is
                Json        names = Json::object();
                Json        named_args = Json::object();   // the 0.1.10 defect, kept as a must-fail arm: names in the handle slots
                const Json& args  = item["args"];
                for (std::size_t j = 0; args.is_object() && j < args.size(); ++j) {
                    Json name = name_field(args.items()[j], shown(args.items()[j]));
                    named_args.set(args.keys()[j], name.is_null() ? args.items()[j] : name);
                    if (!name.is_null()) names.set(args.keys()[j] + "_name", std::move(name));
                }
                if (perf::mutant("agent-call-name-in-slot") && args.is_object()) {
                    Json sent = Json::object();
                    for (std::size_t j = 0; j < item.size(); ++j) sent.set(item.keys()[j], item.keys()[j] == "args" ? named_args : item.items()[j]);
                    out.set(key, std::move(sent));
                } else {
                    out.set(key, item);
                }
                if (names.size() != 0 && !value.find("call_names")) out.set("call_names", std::move(names));
                continue;
            }
            Json               shown_item = shown(item);
            Json               name       = name_field(item, shown_item);
            out.set(key, std::move(shown_item));
            if (name.is_null() || perf::mutant("ux2c-no-id-name")) continue;
            const std::string name_key = key + (item.is_array() ? "_names" : "_name");
            if (!value.find(name_key)) out.set(name_key, std::move(name));
        }
        return out;
    }

private:
    const NamingPass::ShownEntry& entry(const std::string& s) const {
        const auto it = memo_.find(s);
        assert(it != memo_.end() && "the plan saw every string");
        return it->second;
    }

    bool is_id(const Json& item) const { return item.is_string() && entry(item.as_string()).form == Form::Id; }

    // The name field for `item`, or Null when it names nothing. An array's entries with no name keep their shown form.
    Json name_field(const Json& item, const Json& shown_item) const {
        if (item.is_string()) return name_of(entry(item.as_string()));
        if (!item.is_array() || std::none_of(item.items().begin(), item.items().end(), [this](const Json& j) { return is_id(j); }))
            return {};
        Json list = Json::array();
        for (std::size_t i = 0; i < item.size(); ++i) {
            const Json& one  = item.items()[i];
            Json        name = one.is_string() ? name_of(entry(one.as_string())) : Json{};
            if (name.is_null()) list.push(shown_item.items()[i]);
            else list.push(std::move(name));
        }
        return list;
    }

    // An id field's name was answered on the main thread (FWR-85 holds: the worker names nothing).
    Json name_of(const NamingPass::ShownEntry& e) const {
        return e.form == Form::Id && e.slot != NamingPass::kNoSlot ? answers_[e.slot] : Json{};
    }

    const NamingPass::ShownMemo& memo_;
    const std::vector<Json>&     plain_;
    const std::vector<Json>&     answers_;
};

NamingPass::ShownMemo new_shown_memo() {
    const bool by_length = perf::mutant("of6-shown-memo-by-length");
    return NamingPass::ShownMemo(0, NamingPass::ShownKeyHash{by_length}, NamingPass::ShownKeyEq{by_length});
}

std::mutex  g_naming_stats_mutex;
NamingStats g_naming_stats;

}  // namespace

NamingPass::NamingPass(const AgentWire& wire) : memo_(new_shown_memo()) {
    if (wire.json_) {
        json_ = &*wire.json_;
        plan(*json_);
    } else {
        text_ = wire.text_;
        requests_.push_back(Request{Kind::Whole, text_});
    }
    if (perf::mutant("of6-name-order-sorted")) {
        std::vector<std::uint32_t> order(requests_.size());
        for (std::uint32_t i = 0; i < order.size(); ++i) order[i] = i;
        std::ranges::sort(order, {}, [this](std::uint32_t i) { return requests_[i].key; });
        std::vector<Request>       sorted;
        std::vector<std::uint32_t> moved_to(order.size());
        for (std::uint32_t i = 0; i < order.size(); ++i) {
            sorted.push_back(requests_[order[i]]);
            moved_to[order[i]] = i;
        }
        requests_ = std::move(sorted);
        for (auto& kv : memo_)
            if (kv.second.form != Form::Plain && kv.second.slot != kNoSlot) kv.second.slot = moved_to[kv.second.slot];
    }
}

NamingPass::NamingPass(const Json& result) : json_(&result), memo_(new_shown_memo()) { plan(result); }

void NamingPass::restart() noexcept {
    if (!perf::mutant("of6-shown-memo-keeps-on-restart")) answers_.clear();
}

// The order of Shower::shown(): a string, then each member's shown form before its name field, a call's args each
// shown then named.
void NamingPass::plan(const Json& value) {
    if (value.is_string()) return plan_string(value.as_string());
    if (value.is_array()) {
        for (const Json& item : value.items()) plan(item);
        return;
    }
    if (!value.is_object()) return;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const Json& item = value.items()[i];
        if (value.keys()[i] == "call" && item.is_object() && !perf::mutant("agent-call-shown")) {
            const Json& args = item["args"];
            for (std::size_t j = 0; args.is_object() && j < args.size(); ++j) {
                plan(args.items()[j]);
                plan_name_field(args.items()[j]);
            }
            continue;
        }
        plan(item);
        plan_name_field(item);
    }
}

// Each distinct string is classified and, when token-free, converted once (R2b). An id field's name request waits for
// plan_name_field(), so requests keep Shower's order: a member's texts before its names.
void NamingPass::plan_string(const std::string& s) {
    const auto [it, fresh] = memo_.try_emplace(s, ShownEntry{Form::Id});
    if (!fresh) return;
    if (is_prose(s) || !(ui::has_id_token(s) || names_handle(s))) {
        if (std::optional<ui::UserText> plain = ui::token_free_text(s)) {
            it->second = ShownEntry{Form::Plain, static_cast<std::uint32_t>(plain_.size())};
            plain_.push_back(json_text_field(std::move(*plain)));
            ++conversions_;
        } else {
            it->second = ShownEntry{Form::Answer, add(Kind::Prose, s)};
        }
    }
}

void NamingPass::plan_name_field(const Json& item) {
    if (item.is_string()) return plan_name_of(item.as_string());
    if (!item.is_array()) return;
    for (const Json& one : item.items())
        if (one.is_string()) plan_name_of(one.as_string());
}

// plan() saw `id` first, so its entry exists; only an id field not yet named gains a request.
void NamingPass::plan_name_of(const std::string& id) {
    ShownEntry& e = memo_.find(id)->second;
    if (e.form == Form::Id && e.slot == kNoSlot) e.slot = add(names_handle(id) ? Kind::Handle : Kind::Text, id);
}

std::uint32_t NamingPass::add(Kind kind, std::string_view key) {
    requests_.push_back(Request{kind, key});
    return static_cast<std::uint32_t>(requests_.size() - 1);
}

std::size_t NamingPass::name_some(const ui::NameTable& names, const model::Document* doc,
                                  std::chrono::steady_clock::duration budget, std::size_t max_count) {
    const auto start = std::chrono::steady_clock::now();
    MainNamer  namer(names, doc);
    std::size_t named = 0;
    while (!done() && named < max_count && (named == 0 || std::chrono::steady_clock::now() - start < budget)) {
        const Request& r = requests_[answers_.size()];
        if (r.kind == Kind::Text) {
            answers_.push_back(namer.text(r.key));
        } else if (r.kind == Kind::Prose) {
            answers_.push_back(Json(namer.prose(r.key)));
        } else if (r.kind == Kind::Handle) {
            answers_.push_back(namer.handle(std::string(r.key)));
        } else {
            // FWR-101's must-fail arms: the text named against no table, or numbered afresh on each call.
            const ui::NameTable no_names;
            if (perf::mutant("ux2c3-text-no-names")) {
                answers_.push_back(Json(ui::user_text(r.key, no_names).str()));
            } else {
                if (perf::mutant("ux2c3-text-per-call")) ui::clear_unnamed_numbers();
                answers_.push_back(Json(ui::user_text(r.key, names, doc).str()));
            }
        }
        ++named;
        ++conversions_;
    }
    return named;
}

ShownResult NamingPass::shown_result() const {
    assert(json_ != nullptr && done());
    return ShownResult(Shower(memo_, plain_, answers_).shown(*json_));
}

std::string NamingPass::shown() const {
    if (json_ == nullptr) return answers_.front().as_string();
    return shown_result().dump();
}

void note_naming_stats(const NamingStats& stats) {
    const std::scoped_lock lock(g_naming_stats_mutex);
    g_naming_stats = stats;
}

NamingStats last_naming_stats() {
    const std::scoped_lock lock(g_naming_stats_mutex);
    return g_naming_stats;
}

bool wants_id_names(const Json& result) {
    if (result.is_string()) return ui::has_id_token(result.as_string()) || names_handle(result.as_string());
    for (const Json& item : result.items())
        if (wants_id_names(item)) return true;
    return false;
}

ShownResult with_id_names(const Json& result, const ui::NameTable& names, const model::Document* doc) {
    NamingPass pass(result);
    pass.name_some(names, doc, std::chrono::steady_clock::duration::max(), pass.requests());
    return pass.shown_result();
}

AgentWire::AgentWire(std::string text) : text_(std::move(text)), json_(Json::parse(text_)) {}

bool AgentWire::wants_names() const { return json_ ? wants_id_names(*json_) : ui::has_id_token(text_); }

std::string AgentWire::shown(const ui::NameTable& names, const model::Document* doc) const {
    NamingPass pass(*this);
    pass.name_some(names, doc, std::chrono::steady_clock::duration::max(), pass.requests());
    return pass.shown();
}

}  // namespace echo::agent
