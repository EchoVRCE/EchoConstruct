#pragma once
// JSON helpers shared by the agent's read kinds: argument decoding and compact, rounded output (MCP_DESIGN 4.3).
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/key_text.hpp>
#include <echo/mcp/json.hpp>
#include <echo_contracts.hpp>

namespace echo::model { struct Document; }
namespace echo::ui { class NameTable; class UserText; }

namespace echo::agent {

using foundation::HexKey;
using foundation::IdKind;
using foundation::KeyText;
using mcp::Json;

// The one writer of an agent JSON text field (FWR-93 d): it takes the display gate's output, never a raw string.
Json json_text_field(ui::UserText text);

// `text` with every full path cut to its last name: a build's message names its log, and the folder holds the user's name.
std::string without_folders(std::string_view text);

class ShownResult;
// AI parity (FWR-81): a result as the agent reads it, with the names the GUI draws. Prose holding an id reads the
// name in place. An id field (a string with no whitespace, which the agent passes back to ops: a hex id or an a:/l:
// handle) keeps its id and gains
// "<key>_name" beside it; an array of ids gains "<key>_names". An object that already has that key keeps its own.
// Every string that is not an id field is written by json_text_field().
ShownResult with_id_names(const Json& result, const ui::NameTable&, const model::Document*);

// A result as the agent receives it. Only with_id_names() makes one, so no string reaches the agent unless it is an
// id field or json_text_field() wrote it (FWR-93 d).
class ShownResult {
public:
    const Json& json() const noexcept { return json_; }
    std::string dump() const { return json_.dump(); }

private:
    explicit ShownResult(Json json) : json_(std::move(json)) {}
    friend ShownResult with_id_names(const Json&, const ui::NameTable&, const model::Document*);
    friend class NamingPass;
    Json json_;
};
// True when with_id_names() would change `result`.
bool wants_id_names(const Json& result);

// A tool's wire text, parsed once: a JSON result, or plain text such as a guide page, a prompt or the
// instructions. Both forms are named by this one path against the caller's table and document, so the agent reads
// the GUI's names and its persisted "unnamed <kind> #n" numbers whichever form it gets (FWR-101).
class AgentWire {
public:
    explicit AgentWire(std::string text);
    bool        wants_names() const;
    std::string shown(const ui::NameTable&, const model::Document*) const;

private:
    friend class NamingPass;
    std::string         text_;
    std::optional<Json> json_;
};

// One naming of a result, cut so the main thread only names (OWNERFIX6 F3). The plan, made on any thread, lists in
// with_id_names()' own order the first use of each string holding an id token and of each handle; every other string
// is shown by the worker. name_some() answers requests on the main thread, in plan order, so unnamed numbers are
// assigned in first-use order; shown() then writes the reply on any thread. The pass reads `wire` or `result` in place,
// so they must outlive it.
class NamingPass {
public:
    explicit NamingPass(const AgentWire& wire);
    explicit NamingPass(const Json& result);
    NamingPass(const NamingPass&)            = delete;
    NamingPass& operator=(const NamingPass&) = delete;

    std::size_t requests() const noexcept { return requests_.size(); }
    bool        done() const noexcept { return answers_.size() == requests_.size(); }
    // Main thread: answers requests from where the last call stopped, until `budget` has passed after at least one,
    // or `max_count` are answered. Returns how many it answered.
    std::size_t name_some(const ui::NameTable&, const model::Document*, std::chrono::steady_clock::duration budget,
                          std::size_t max_count);
    // A name source moved under the pass: every answer is dropped and the next call starts again at request 0. The
    // token-free strings' shown forms read no name source, so they stay.
    void        restart() noexcept;
    // Any thread, once done(): the reply as the agent reads it.
    std::string shown() const;
    ShownResult shown_result() const;   // of a JSON result
    // Strings converted, counting each answer again after a restart, and distinct strings that needed a conversion:
    // equal when every distinct string was converted once (R2b).
    std::size_t conversions() const noexcept { return conversions_; }
    std::size_t distinct_conversions() const noexcept { return plain_.size() + requests_.size(); }

    // The per-pass memo of every string in the result, keyed by its exact bytes: the hash picks the bucket and a hit
    // compares bytes (R2b). An id field is shown as itself and named by the answer at `slot`, once its name is
    // planned; a string with an id token is shown by the answer at `slot`; any other string by plain_[slot].
    enum class Form : std::uint8_t { Id, Answer, Plain };
    static constexpr std::uint32_t kNoSlot = UINT32_MAX;
    struct ShownEntry {
        Form          form;
        std::uint32_t slot = kNoSlot;
    };
    struct ShownKeyHash {
        bool        by_length = false;
        std::size_t operator()(std::string_view s) const noexcept { return by_length ? s.size() : std::hash<std::string_view>{}(s); }
    };
    struct ShownKeyEq {
        bool by_length = false;
        bool operator()(std::string_view a, std::string_view b) const noexcept { return by_length ? a.size() == b.size() : a == b; }
    };
    using ShownMemo = std::unordered_map<std::string_view, ShownEntry, ShownKeyHash, ShownKeyEq>;

private:
    enum class Kind : std::uint8_t { Text, Prose, Handle, Whole };
    struct Request {
        Kind             kind;
        std::string_view key;
    };
    void          plan(const Json& value);
    void          plan_string(const std::string& s);
    void          plan_name_field(const Json& item);
    void          plan_name_of(const std::string& id);
    std::uint32_t add(Kind kind, std::string_view key);

    const Json*          json_ = nullptr;
    std::string_view     text_;
    std::vector<Request> requests_;
    ShownMemo            memo_;
    std::vector<Json>    plain_;
    std::vector<Json>    answers_;
    std::size_t          conversions_ = 0;
};

// The last finished naming pass that went through the main thread (OWNERFIX6 F3's per-find print, I4a).
struct NamingStats {
    std::size_t requests{};
    std::size_t slices{};
    std::size_t restarts{};
    std::size_t past_cut{};      // items that named past the slice cut; must stay 0
    double      slices_ms{};     // summed main-thread time of the slices
    double      max_slice_ms{};
    std::size_t conversions{};            // R2b: equals distinct_conversions when each string was converted once
    std::size_t distinct_conversions{};
};
void        note_naming_stats(const NamingStats&);
NamingStats last_naming_stats();

// A Blocking diagnostic whose `subject` carries the one-sentence fix the tool error reports.
inline Diagnostic agent_error(std::string code, std::string message, std::string fix) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(fix)};
}

inline bool read_vec3(const Json& j, Vec3& out) {
    if (!j.is_array() || j.size() != 3) return false;
    for (std::size_t i = 0; i < 3; ++i)
        if (!j[i].is_number()) return false;
    out = {static_cast<f32>(j[std::size_t{0}].as_number()), static_cast<f32>(j[1].as_number()), static_cast<f32>(j[2].as_number())};
    return true;
}

// Rounded to `precision` decimals; -0 prints as 0.
inline Json num(double v, int precision = 2) {
    const double scale = std::pow(10.0, precision);
    double       r = std::round(v * scale) / scale;
    if (r == 0.0) r = 0.0;
    return Json(r);
}
inline Json vec_json(Vec3 v, int precision = 2) {
    Json a = Json::array();
    a.push(num(v.x, precision));
    a.push(num(v.y, precision));
    a.push(num(v.z, precision));
    return a;
}

// An id the agent passes back to ops, as a JSON string: a machine key (FWR-98), never text for a person. A handle
// prefix ("mat:", "tex:", "vz:") is part of the key. The key's bytes reach the string only through `out << key`.
Json id_json(const HexKey& key, std::string_view prefix = {});   // "<prefix><key>"
Json id_json(const KeyText& key);
// The one writer of an agent id field: the key, and "<field>_name" beside it, the name the GUI draws (FWR-81).
void set_id(Json& obj, std::string_view field, HexKey id, IdKind kind, std::string_view prefix = {});
// The field, plus "<field>_name" for its first key part; a text form ("a:12") gets no name here.
void set_id(Json& obj, std::string_view field, const KeyText& id);
// A member whose KEY is machine text (read_scene's legend, the agent field-name keys of FWR-149 R3).
void set_keyed(Json& obj, const KeyText& key, Json value);

// The error object a read returns for a failed Result: {code, message, fix}.
template <class R>
Json error_json(const R& failed) {
    Json e = Json::object();
    for (const Diagnostic& d : failed.diagnostics()) {
        if (d.severity != Severity::Blocking) continue;
        e.set("code", d.code);
        e.set("message", d.message);
        if (!d.subject.empty()) e.set("fix", d.subject);
        return e;
    }
    e.set("code", "E_INTERNAL");
    e.set("message", "the query produced no value");
    return e;
}

}  // namespace echo::agent
