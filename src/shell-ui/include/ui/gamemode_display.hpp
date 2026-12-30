#pragma once
// F10 D-DISPLAY: what a mode's screen parts show, checked and laid out. Pure functions over the spec, the document
// and the pattern library; the Gamemode page and mode_checks consume them. UI-free.
#include <echo/document-model/document.hpp>
#include <echo/document-model/mode_spec.hpp>
#include <echo/foundation/key_text.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo/scripting/screen_nodes.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace echo::ui::gamemode {

struct DisplayFinding { std::string code; std::string message; u32 part_id{}; std::string arg; };

// GM.DISPLAY.SAME_ELEMENT (Blocking): a pair of `screen` params (two parts, or two params of one part) where
//   (a) both are text params: a target's screen node writes text (script::writes_screen_text), so button
//       (PointerState) and Show targets never count and menus never fire;
//   (b) at least one is a periodic writer: an exec cycle that contains a DelayNode passes through one of its text
//       targets (score_text and clock_text loop through a Delay; message_on_event has no cycle and button_message's
//       poll loop has no Delay), so one-shot and per-press messages may share a box;
//   (c) both resolve (resolve_screen_arg) to the same (actor, component, element).
// GM.DISPLAY.CLOCK_TWO_ENDS (Warning): the spec has clock_text and a round-end source with a timer: the template
//   starter when it ends the round, or a part whose pattern is of kind round_end (round_timer_end). A timer is a
//   one-shot DelayNode (on no exec cycle; a score poll's loop Delay is not a timer) from which a SendEventGlobalNode
//   is exec-reachable. part_id is that part's id, 0 for the starter.
// Args that do not resolve are skipped (MODE.PART.ARG reports them). Each pattern's facts are computed once per call.
std::vector<DisplayFinding> display_findings(const model::Document&, const model::mode::ModeSpec&);
// The same against a given library; the two-argument form uses mode_starter_library() and finds nothing without it.
std::vector<DisplayFinding> display_findings(const model::Document&, const model::mode::ModeSpec&, const script::StarterLibrary&);

// rgba is 0xRRGGBBAA. For a value slot `label` is the placeholder text shown before the graph first writes and `arg` is
// the part's screen param to point at the element; a label slot's `arg` is empty. `widest` is as long as anything the
// slot shows in a match: its text has to fit at that length.
struct ScoreboardSlot { std::string element; std::string label; bool value{}; u32 part_id{}; std::string arg;
                        float x{}, y{}, w{}, h{}; u32 rgba{};   // canvas units, 2-column grid
                        std::string widest; };
// One label + one value per score_text and per value_text of a team's own points (team colour), and per clock_text, in
// part order: one row per part, the label in the left column. The win_message texts share a last row, side by side. A canvas narrower than two minimum columns stacks each label above its value instead. Element
// names are emk2_sb_<part_id>_l / _v, so a re-run is idempotent. Empty when the spec has no display parts or the
// canvas has no area.
std::vector<ScoreboardSlot> scoreboard_plan(const model::mode::ModeSpec&, float canvas_w, float canvas_h);
inline constexpr float kScoreboardMinColumn = 96.0f;
inline constexpr u32   kBlueRgba = 0x3c8cffffu, kOrangeRgba = 0xff8c1effu;

// "actor:<nodeid 16 hex>|<component>|<element>", the full form resolve_screen_arg reads.
foundation::KeyText full_screen_literal(const model::Actor&, u64 component, const script::ScreenKey& element);

namespace detail {
enum class DisplayMutant : u8 { None, AnyScreenParam, IgnoreElement, ClockStartersOnly, AnyCycle };
void set_display_mutant(DisplayMutant) noexcept;
}  // namespace detail

}  // namespace echo::ui::gamemode
