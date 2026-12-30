#pragma once
// The script card (SCRIPTING_V3 §5.3): the rows a CScriptCR instance shows in the Inspector, built from the S3 model so
// tests can lint and drive them without drawing.

#include <ui/inspect.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/script_instances.hpp>

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui::script_card {

inline constexpr u64 kNoEvent = ~u64{0};   // EV1: an unset event param stores all ones

enum class RowKind : u8 { Number, Pair, Vector, Quad, Colour, Integer, Toggle, Event, Name, Text, Link };

struct CardRow {
    std::size_t param{};          // index into ScriptInstanceView::params
    RowKind     kind{};
    std::string label;
    std::string tooltip;
    std::string field;            // the raw name, shown only in the tooltip footer
    std::string unit;
    std::string disabled_reason;  // non-empty: drawn disabled, the reason in the tooltip
    bool        is_default{};     // no row on this object: the script's default, "+" sets one
    bool        can_revert{};     // a row the schema has a default for: "x" removes it
};

struct CardModel {
    std::string          title;
    bool                 graph_available{};
    std::vector<CardRow> named;
    std::vector<CardRow> unnamed;   // drawn under a collapsed "Unnamed parameters"
};

using ui::friendly_label;
std::string script_title(u64 asset);                      // ui::script_display_name, a raw symbol in words
CardModel   card_model(const model::Document&, const script::ScriptInstanceView&);   // titled by ui::script_display_name(doc, host, instance)
// --inspector-mutant no-script-cache: the drawn card rebuilds its rows every frame.
void        set_uncached(bool on);
std::vector<std::string> lint_card(const CardModel&);     // usability problems, empty when clean

const script::ScriptInstanceView* view_for(std::span<const script::ScriptInstanceView>, Symbol64 instance);
// Distinct hosts of `asset` on the open level, in document order.
std::vector<ActorId> script_hosts(const model::Document&, u64 asset);

// The card's commit path: one undo entry through the scope, or the refusal's plain-language message.
std::string commit_param(inspect::Scope&, const script::ScriptInstanceView&, const script::ScriptParam&,
                         const script::ScriptParamValue&);
std::string add_param(inspect::Scope&, const script::ScriptInstanceView&, const script::ScriptParam&);
std::string revert_param(inspect::Scope&, const script::ScriptInstanceView&, const script::ScriptParam&);

}  // namespace echo::ui::script_card
