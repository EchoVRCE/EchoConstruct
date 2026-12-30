#pragma once
// The authored script graph: what the Graph panel edits, how an edit becomes one undo entry on the
// document's command stack, how a graph attaches to an actor through CScriptCR, and how it lowers to
// the ScriptGraph codegen compiles. Everything codegen cannot emit yet is refused BY NAME here,
// before a compile is attempted, so the panel can show the author which node to change.
#include <echo/foundation/keys.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/commands.hpp>

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace echo::script {

class EventRegistry;

enum class PinType : u8 { Int, Real, Symbol, SoundSymbol, Bool, Text, FixedText, Actor, Vector, Real2 };
PinType     pin_type_of_code(int type_code) noexcept;
int         variable_type_code(VarKind) noexcept;   // the engine type code a read of the variable carries; -1: none
std::string_view pin_type_name(PinType) noexcept;
bool        pin_type_accepts(PinType, VarKind) noexcept;

struct CatalogPort {
    std::string name;       // the wire string, e.g. "targetpos.x"
    int         type_code{};
    PinType     type{};
    bool        output{};   // a value node's result; every other port is an input
};

struct CatalogExit {
    u32         ordinal{};
    u64         name_hash{};
    friend bool operator==(const CatalogExit&, const CatalogExit&) = default;
};

// What a node is to the editor. Bind nodes are the game's registered node classes; the rest are
// intrinsics this editor authors itself and lowers to codegen's flow intrinsics and operator DAGs.
enum class NodeRole : u8 { Bind, Expression, OnStart, OnInitialize, OnEvent, Branch, SetVariable, GetVariable, SendEvent, Operator, PassThrough, End,
                            FunctionEntry, CallFunction, PlayTimeline, CallExternal, WaitUntil, Switch, Fork, While, SetParam, ForLoop, Toggle, WaitEvent, Repeat, Join, Shuffle, Random, OnRun,
                            CustomStep, OnCheckpoint, SetVariableByName, Limit };

struct NodeTypeInfo {
    NodeRole    role{NodeRole::Bind};
    std::string category;        // the Add menu's group for an intrinsic; empty for the game's classes
    std::string name;            // the registered type name, e.g. "DelayNode"
    std::string friendly;        // "Delay"
    std::string bind_class;      // "DELAYNODE"; empty when the shipped DLLs never bind it
    std::string alias_of;        // the registered type a module binds this class under; empty for registered types
    std::string module_class;    // "STRINGCONCAT": a helper class the shipped modules define and run themselves
                                 // (MODULE_CLASS_PORTS.tsv); empty for every engine type
    u64         typehash{};
    bool        is_expression{};
    bool        is_flow{};       // an entry: On Start, On Event
    // Operators: one step per line of the operator DAG, operands `0`.. naming the inputs in port order
    // and `#k` an earlier step; the last step is the result (codegen_expr.cpp's operator vocabulary).
    std::vector<std::string> steps;
    char                     result{};   // 'f', 'i' or 'b'
    // Helper rows (HELPER_CLASS_DESIGN 4.2): output port -> "#n" (step n) | "n" (input n); empty = the last step, as before
    std::vector<std::pair<std::string, std::string>> results;
    u64                      helper_key = 0;   // the helper row's key, for the agent docs and the ledger gate; 0 otherwise
    std::vector<CatalogPort> ports;
    std::vector<CatalogExit> exits;
    // Empty when codegen can emit the node; otherwise the sentence the panel shows.
    std::string unsupported;
};

// I2: an engine expression class is authorable iff its `Get` was read, every port binds and its row
// in the offline class sweep (data/scripts/expression_sweep.tsv, beside exit_pins' folder) is `pass`.
// Only the sweep itself loads with Ignored, to build the classes it has not judged yet.
enum class ExpressionSweep : u8 { Required, Ignored };
// Helper rows: Required gates each on the checked-in ledger. ExecCheck builds checked rows ungated and is
// for tools/script-harness/modload/helper_exec.cpp alone (grep row helper_execcheck_callers). In an executable
// that does not link the helper check harness's grant (detail::helper_exec_check_granted) it is Required.
enum class HelperLedgerUse : u8 { Required, ExecCheck };
namespace detail {
// false in every executable but the helper check harness: src/scripting/helper_exec_grant.cpp holds the library's
// definition alone in its TU, so the linker takes a harness's own definition instead and never pulls that one.
bool helper_exec_check_granted() noexcept;
inline bool        g_mutant_exec_check_granted = false;    // must-fail lever: ExecCheck builds ungated without the grant
inline std::string g_mutant_refuse_type;   // must-fail lever: the catalogue refuses this one class
inline bool        g_mutant_restrict_uncompilable = false;   // must-fail lever: add_node refuses unsupported types
inline bool        g_mutant_hide_aliases = false;   // must-fail lever: binding aliases are not placeable, as before EDGAPS
inline std::string g_mutant_drop_type;   // must-fail lever: the catalogue leaves out this one class
inline std::string g_mutant_plant_fault;   // must-fail lever: "<class>:kind|exit|output" plants that fault in the class's entry
inline bool        g_mutant_inout_no_writeback = false;   // must-fail lever: an in-out helper output lowers to its input as it came in
inline bool        g_mutant_flow_outputs_unchecked = false;   // must-fail lever: Shuffle/Random 'outputs' go unchecked, as before AUDITFIX
inline bool        g_mutant_flow_exits_unwarned = false;      // must-fail lever: no warning for Shuffle/Random exits that never or idly run
inline bool        g_mutant_unseeded_inputs = false;   // must-fail lever: add_node leaves expression inputs unset
inline bool        g_mutant_unnamed_backend_refusals = false;   // must-fail lever: codegen refusals keep the raw node id
inline bool        g_mutant_vector_pin_any_width = false;   // must-fail lever: a 16-byte input is a pin although its switch is off
inline bool        g_mutant_vector_width_unchecked = false; // must-fail lever: a three-number vector wires into a four-number input
inline bool        g_mutant_default_skips_vector = false;   // must-fail lever: add_node leaves a vector input's components unset
inline bool        g_mutant_stock_unset_zeroed = false;     // must-fail lever: a vector input nothing sets passes as zeros
inline bool        g_mutant_end_pin_zero = false;           // must-fail lever: an End always leaves through pin 0
inline bool        g_mutant_vector_kind_unreadable = false; // must-fail lever: Get Variable has no pin for a vector variable
inline bool        g_mutant_wire_three_lanes = false;       // must-fail lever: a four-number wire into a variable or argument lowers x, y, z only
inline bool        g_mutant_rotation_no_lanes = false;      // must-fail lever: a rotation variable has no number lanes
inline bool        g_mutant_branch_label_by_ordinal = false; // must-fail lever: a Branch exit is labelled by its pin number
inline bool        g_mutant_helper_refusal_ignores_key = false; // must-fail lever: a helper verdict counts whatever key it was checked at
inline bool        g_mutant_helper_ledger_ignores_seal = false; // must-fail lever: a ledger whose seal does not match its lines keeps its verdicts
}

// Script nodes are never restricted: the editor's palette, the Add menu and the agent's graph.add_node place
// every catalogue type but the Raw stand-in. An uncompilable one is placed with its warning; export refuses it.
bool placeable(const NodeTypeInfo&);

// What an uncompilable node shows beside its `unsupported` reason: placing it is allowed, exporting is not.
inline constexpr std::string_view kUncompilableNote =
    "The editor can't compile this node yet; the map will refuse to export until it can.";

// A helper row member whose direction differs from MODULE_CLASS_PORTS' output column (4.1): information, never a check.
struct HelperDirectionChange {
    std::string cls, member;
    bool        output{};   // the row's direction: true when the row computes the member
};

class NodeCatalog {
public:
    // `catalog_dir` holds SCRIPT_TYPE_CATALOG.tsv, DLL_BIND_TYPES.tsv, DLL_BIND_PORTS.tsv, the
    // EXPRESSION_* tables and MODULE_CLASS_PORTS.tsv; `exit_pins` is data/script_exit_pins.tsv.
    static Result<NodeCatalog> load(const std::filesystem::path& catalog_dir,
                                    const std::filesystem::path& exit_pins,
                                    ExpressionSweep sweep = ExpressionSweep::Required,
                                    HelperLedgerUse helpers = HelperLedgerUse::Required);

    std::span<const NodeTypeInfo> entries() const noexcept { return entries_; }
    // The events stock scripts listen for or send (data/script_events.tsv), most used first.
    struct StockEvent { u64 hash{}; u32 listeners{}, sends{}, scripts{}; };
    std::span<const StockEvent>   events() const noexcept { return events_; }
    const NodeTypeInfo*           find(std::string_view name) const noexcept;
    const SchemaTable&            schema() const noexcept { return schema_; }
    // "CLASS|member" of every input a shipped Get answers (EXPRESSION_INPUTS.tsv), its Get read or not
    const std::unordered_set<std::string>& expression_inputs() const noexcept { return expression_inputs_; }
    std::span<const HelperDirectionChange> helper_direction_changes() const noexcept { return helper_directions_; }
    // A described helper's entry is an import template only when its row says template=yes (4.4).
    bool is_helper_template(std::string_view cls) const { return helper_templates_.contains(cls); }

    // Best matches first. Subsequence match over the friendly and registered names; an empty query
    // lists every node, the ones codegen can emit first.
    std::vector<const NodeTypeInfo*> search(std::string_view query, std::size_t limit) const;

private:
    std::vector<NodeTypeInfo>                 entries_;
    std::vector<StockEvent>                   events_;
    std::map<std::string, std::size_t, std::less<>> by_name_;
    SchemaTable                               schema_;
    std::unordered_set<std::string>           expression_inputs_;
    std::vector<HelperDirectionChange>        helper_directions_;
    std::set<std::string, std::less<>>        helper_templates_;
};

// The name the Add menu shows for a registered type: "R15NetSetIntNode" -> "R15 Net Set Int".
std::string palette_label(std::string_view type);

inline constexpr std::string_view kOnStartType = "OnStart";
// Stock's initialize-pass entry (FLOW_EXIT marked entry.initialize): the steps after it run in the
// script's initialize pass, which logs a waiting node there as "Blocking node used in Initialize thread".
inline constexpr std::string_view kOnInitializeType = "OnInitialize";
// Stock's run entry (FLOW_EXIT marked entry.run): init_run starts a thread there.
inline constexpr std::string_view kOnRunType = "OnRun";
// Stock's checkpoint entry (FLOW_EXIT whose entry.checkpoint is the checkpoint's name hash): init_checkpoint
// starts a thread there when the level starts from that checkpoint.
inline constexpr std::string_view kOnCheckpointType = "OnCheckpoint";
inline constexpr std::string_view kOnEventType = "OnEvent";
inline constexpr std::string_view kPropertyModifierAddType = "R15NetPropertyModifierAddNode";
inline constexpr std::string_view kBranchType = "Branch";
inline constexpr std::string_view kSetVariableType = "SetVariable";
// The components a Set Variable of a vector variable takes one float each ("value.x", ...); empty for other kinds.
// A rotation is the four floats stock stores, in member order; the letters name the lanes and convert nothing.
inline constexpr std::string_view vector_components(VarKind k) {
    if (k == VarKind::Rotation) return detail::g_mutant_rotation_no_lanes ? "" : "xyzw";
    return k == VarKind::Real2 ? "xy" : k == VarKind::Real3 ? "xyz" : k == VarKind::Real4 ? "xyzw" : "";
}
inline bool is_vector_component_port(VarKind k, std::string_view port) {
    return port.size() == 7 && port.starts_with("value.") && vector_components(k).find(port[6]) != std::string_view::npos;
}
// The four ids of an asset element, in member order.
inline constexpr std::string_view kAssetElementParts[] = {"asset.type", "asset.name", "elementname", "elementtype"};
// What a Set Variable takes one by one ("value.<part>") and a read may take alone: a vector's numbers, an asset
// element's ids; empty for other kinds.
inline std::vector<std::string_view> variable_parts(VarKind k) {
    if (k == VarKind::AssetElement) return {std::begin(kAssetElementParts), std::end(kAssetElementParts)};
    const std::string_view lanes = vector_components(k);
    std::vector<std::string_view> parts;
    for (std::size_t lane = 0; lane < lanes.size(); ++lane) parts.push_back(lanes.substr(lane, 1));
    return parts;
}
inline PinType variable_part_type(VarKind k) { return k == VarKind::AssetElement ? PinType::Symbol : PinType::Real; }
inline bool is_variable_part(VarKind k, std::string_view part) {
    for (const std::string_view p : variable_parts(k)) {
        if (p == part) return true;
    }
    return false;
}
inline bool is_variable_part_port(VarKind k, std::string_view port) { return port.starts_with("value.") && is_variable_part(k, port.substr(6)); }
// Sets the enclosing function's text output (literal `output.fparam`, its byte offset in the parameter block).
inline constexpr std::string_view kSetFunctionOutputType = "SetFunctionOutput";
// Sets a number, flag or symbol output: the value pin takes the output's type, `size` its bytes in the block.
struct ScalarFunctionOutput {
    PinType          type;
    std::string_view node_type;
    std::string_view friendly;
    u64              size;
    char             op_type;   // the result letter of an `op:` root of the value's type
};
inline constexpr ScalarFunctionOutput kScalarFunctionOutputs[] = {
    {PinType::Int, "SetFunctionOutputInt", "Set Function Output (Int)", 4, 'i'},
    {PinType::Real, "SetFunctionOutputReal", "Set Function Output (Real)", 4, 'f'},
    {PinType::Bool, "SetFunctionOutputFlag", "Set Function Output (Flag)", 1, 'b'},
    {PinType::Symbol, "SetFunctionOutputSymbol", "Set Function Output (Symbol)", 8, 'q'},
};
inline const ScalarFunctionOutput* scalar_function_output(std::string_view node_type) {
    for (const ScalarFunctionOutput& s : kScalarFunctionOutputs) {
        if (s.node_type == node_type) return &s;
    }
    return nullptr;
}
// A function's real2/3/4 output, set one float per component (`value.x`, ...) as a vector Set Variable is.
struct VectorFunctionOutput {
    VarKind          kind;
    std::string_view node_type;
    std::string_view friendly;
};
inline constexpr VectorFunctionOutput kVectorFunctionOutputs[] = {
    {VarKind::Real2, "SetFunctionOutputReal2", "Set Function Output (Real2)"},
    {VarKind::Real3, "SetFunctionOutputReal3", "Set Function Output (Real3)"},
    {VarKind::Real4, "SetFunctionOutputReal4", "Set Function Output (Real4)"},
};
inline const VectorFunctionOutput* vector_function_output(std::string_view node_type) {
    for (const VectorFunctionOutput& v : kVectorFunctionOutputs) {
        if (v.node_type == node_type) return &v;
    }
    return nullptr;
}
inline constexpr std::string_view kGetVariableType = "GetVariable";
inline constexpr std::string_view kSendEventType = "SendEvent";
// Stock's body-less step (FLOW_NOBODY: continues through its one exit) and its explicit thread end
// (FLOW_EXIT in slot 0), so a stock script that uses them opens as a graph.
inline constexpr std::string_view kPassThroughType = "PassThrough";
inline constexpr std::string_view kEndType = "End";
// Stock's wait on a condition: the thread re-runs the node each step until `condition` holds, then
// continues by its one exit (an ending thread leaves at once).
inline constexpr std::string_view kWaitUntilType = "WaitUntil";
// Stock's thread fork (FLOW_FORK): exit 1 starts on a new thread, a copy of this one (its thread data,
// sentinels and update group), while this thread continues by exit 0. A full pool drops the fork.
inline constexpr std::string_view kForkType = "Fork";
// Stock's loop (FLOW_WHILE): each step it runs exit 0 on a pool thread that shares this thread's data,
// and starts it again once that thread has ended. It leaves by exit 1 only when its own thread is ending.
// Stock binds a `condition` and builds its accessor, but the loop never reads it.
inline constexpr std::string_view kWhileType = "While";
// Stock's repeat (FLOW_REPEAT): runs its body (exit 0) on a thread of its own, waits for it, and runs it
// again until the thread ends, then leaves by exit 1. Its body count is the thread data's `repeat_<id>_count__`.
inline constexpr std::string_view kRepeatType = "Repeat";
// Stock's shuffle (FLOW_SHUFFLE): leaves by each of its `outputs` exits once, in an order dealt from the graph
// seed, then starts over, dealt anew when `reshuffle` is set. Its order and the generator travel in saves.
// Exit 0 is stock's default pin; every other exit carries the node's own pin name.
inline constexpr std::string_view kShuffleType = "Shuffle";
// Stock's random exit (FLOW_RANDOM): leaves by exit `starttime % outputs`, the thread's start time alone drawing
// it, so it holds nothing to save. Exit 0 is stock's default pin; every other exit carries the node's own pin name.
inline constexpr std::string_view kRandomType = "Random";
// Stock's FOR LOOP (FLOW_FORLOOP): runs exit 0 `bound` times, one iteration at a time, each on a pool
// thread that shares this thread's data and reads the iteration's index; then leaves by exit 1. Its
// `count` is a set number or an expression, read once per step.
inline constexpr std::string_view kForLoopType = "ForLoop";
// Stock's set-by-name (FLOW_SETBYNAME): stores one yes or no in the script's yes/no variable that `name` names when it
// runs; a name no variable has sets nothing.
inline constexpr std::string_view kSetVariableByNameType = "SetVariableByName";
// Stock's toggle (FLOW_TOGGLE): each run flips the node's own `toggle_<id>` byte and leaves by exit 0 when
// that sets it, by exit 1 when it clears it, so runs alternate from exit 0. Save and load leave the byte out.
inline constexpr std::string_view kToggleType = "Toggle";
// Stock's limit (FLOW_LIMIT): the first `count` runs leave by exit 0, every later one by exit 1. The runs are
// counted in the node's own `limit_<id>`, which is saved and loaded.
inline constexpr std::string_view kLimitType = "Limit";
// Stock's wait-for-event (FLOW_WAITEVENT): the thread stops on the node until `event` is sent after it
// arrived, then leaves by exit 0. Its `event_<id>` counter counts those sends and is saved and loaded.
inline constexpr std::string_view kWaitEventType = "WaitForEvent";
// Stock's join (FLOW_JOIN): each arrival counts in the thread data's own `wait_<id>__`; the arrival that
// reaches `count` clears it and leaves by exit 0, the others leave by exit 1. The counter is saved and loaded.
inline constexpr std::string_view kJoinType = "Join";
// Stock's switch on a symbol variable (FLOW_SWITCH): `value` equal to case <i>'s key leaves by that case's
// pin, ~0 or any other value by the default pin. The pins are exit name hashes of the node's own exits.
inline constexpr std::string_view kSwitchType = "Switch";
inline std::string switch_case_port(std::size_t i, std::string_view field) { return "case." + std::to_string(i) + "." + std::string(field); }
// Stock's SPAWN_WAIT: starts one thread per "plays" link, each at a timeline clip, and continues once
// every one has ended, by its default exit, or by the pin a clip's node returned. Those pins are the
// played nodes' own (an abort, a branch), so an imported graph carries them as raw edges. An unlinked
// exit 0 or 1 ends the thread through the usual stub.
inline constexpr std::string_view kPlayTimelineType = "PlayTimeline";
// The clip-result pin stock's Play Timelines route most (117fac1072510252, 4c34ec4958bb0530); the others
// travel as raw edges.
inline constexpr u64 kPlayTimelineSecondExitHash = 0x54dc9984ca6bab28ull;
// A script function's entry (FLOW_EXIT: nothing runs it; its first exit leads to where the function's
// thread starts) and a call that starts that thread and waits for it (FLOW_CALLFUNCTION).
inline constexpr std::string_view kFunctionEntryType = "FunctionEntry";
inline constexpr std::string_view kCallFunctionType = "CallFunction";
// A call into another actor's script function by name (FLOW_CALLEXTERNAL): `function` names it, `actor`
// is whose script, `wait` holds the thread until it returns. Each argument is a port `arg<k>:<hash>`,
// k its position and hash the parameter's name, set to a value or a variable.
inline constexpr std::string_view kCallExternalType = "CallExternalFunction";
// The argument port's name for argument k, and the parameter hash and position back from one.
std::string external_arg_port(std::size_t k, u64 name);
std::optional<std::pair<std::size_t, u64>> parse_external_arg_port(std::string_view port);
// The same for output k of a call that waits: the port holds the read of the variable the output is copied into.
std::string external_out_port(std::size_t k, u64 name);
std::optional<std::pair<std::size_t, u64>> parse_external_out_port(std::string_view port);
// Measured over the stock lifts: every function's entry routes this pin, besides the default one,
// into its own slot-1 stub (9 entries in 3 scripts).
inline constexpr u64 kFunctionEntrySecondExitHash = 0x015913846bd64719ull;
// A new Fork's forked exit: the name 2 of the Gauss loader's 5 forks give it (e9a57ec0c6890cb1). Each stock
// fork names that pin after its own link, and an imported Fork keeps stock's name.
inline constexpr u64 kForkSecondExitHash = 0x6fb8c4112bf9d563ull;
// The exit names stock's toggles route (53339d34b24abe37, both of its toggles).
inline constexpr u64 kToggleFirstExitHash = 0x33f5911416eb8b76ull;
inline constexpr u64 kToggleSecondExitHash = 0x33f5911416fd8b72ull;
// The node classes that end a thread's frame, so an exec cycle through one of them is a poll, not a
// hang (I2). A cycle through none of them is refused with SCR.GRAPH.EXEC_LOOP_NO_WAIT.
inline constexpr std::string_view kLatentNodeTypes[] = {"DelayNode", "WaitAFrameNode"};
// I2's class sweep verdicts, relative to the data folder that holds script_exit_pins.tsv.
inline constexpr std::string_view kExpressionSweepFile = "scripts/expression_sweep.tsv";
// Measured over recon/script_flow: every stock branch returns these two pin hashes.
inline constexpr u64 kBranchTrueHash = 0x56ccd1bd99a59d3bull;
inline constexpr u64 kBranchFalseHash = 0x54dc9983c968aa39ull;
// An imported Branch keeps stock's pin numbers (False is pin 0 when only False is routed), so the name decides.
inline const char* branch_exit_label(const CatalogExit& x) {
    if (detail::g_mutant_branch_label_by_ordinal) return x.ordinal == 0 ? "true" : "false";
    return x.name_hash == kBranchTrueHash ? "true" : "false";
}
// The exits every stock while routes: the loop body and the way out (e9a57ec0c6890cb1, 2c99e0c17dfb7b7c).
inline constexpr u64 kWhileBodyHash = kBranchTrueHash;
inline constexpr u64 kWhileDoneHash = 0x37a1352f8c14a026ull;
// Measured over recon/script_lift: the 67 stock for loops route these same names, the body (ordinal 0) on
// all 67 and the way out (ordinal 1) on the 57 that route it.
inline constexpr u64 kForLoopBodyHash = kWhileBodyHash;
inline constexpr u64 kForLoopDoneHash = kWhileDoneHash;
// Measured: 391 of the 401 exit pins in the 567 stock scripts are ordinal 0 under this name hash.
// A bound node class no stock script routes out of takes this exit.
inline constexpr u64 kDefaultExitHash = 0x33f5911416f09172ull;

struct Literal {
    PinType     type{};
    u64         bits{};     // Int (sign-extended), Real (float bits), Symbol, Bool, Actor (see kMissingActor)
    std::string text;       // Text, FixedText
    bool        empty_text{}; // text is empty but present, unlike the zeroed member
    bool        game_none{};  // Actor: the engine's own "no object" (~0, as stock scripts write it), not a deleted one
    // Actor: `bits` is the level node id of an object this level does not place, named directly as the stock script
    // names it (b2's loader names an object of another level), which the game finds by that id at run time.
    bool        external{};
    friend bool operator==(const Literal&, const Literal&) = default;
};

inline constexpr std::string_view kRawType = "Raw";

// A lifted node the editor has no node type for, carried losslessly. lower() emits every field verbatim.
struct RawNodeRecord {
    NodeInstance                   node;            // full NodeId (slot + hash), type_class, port_values, props, body
    std::vector<ExecutionEdge>     exits;           // every lifted exit row with from == node.id
    std::vector<LiteralBinding>    literals;        // dst.node == node.id
    std::vector<VariablePortEdge>  var_reads;       // dst.node == node.id
    std::vector<VariableWriteEdge> var_writes;      // body == execute_node_<node>
    std::vector<DataEdge>          data_in;         // dst.node == node.id
    std::vector<ExpressionRoot>    expr_roots;      // dst.node == node.id
    std::vector<DerivedBinding>    derived;         // dst.node == node.id
    std::optional<AccessorOrder>   accessor_order;
    std::vector<std::string>       reasons;         // the importer sentences that made it raw
    friend bool operator==(const RawNodeRecord&, const RawNodeRecord&);
};
// A lifted edge whose endpoints are both kept but which no editor link can express.
struct RawEdge {
    ExecutionEdge t;
    friend bool operator==(const RawEdge&, const RawEdge&) = default;
};

// One key of a clip's curve, the six floats the game stores. Between two keys the game evaluates a
// cubic Bezier over values: this key's value, its out_value, the next key's in_value, the next value.
// The handle frames are stored but the game never reads them.
struct CurveKey {
    float frame{}, value{}, in_frame{}, in_value{}, out_frame{}, out_value{};
    friend bool operator==(const CurveKey&, const CurveKey&) = default;
};
// A curve animating one Real input of a clip node. The frame is clamped to [lo, hi] before sampling.
struct ClipCurve {
    std::string           port;
    float                 lo{}, hi{};
    std::vector<CurveKey> keys;
    friend bool operator==(const ClipCurve&, const ClipCurve&) = default;
};
// A node run as a timeline clip: a Play Timeline starts its thread, which waits for the window, runs
// the node every frame while it is open with each curve sampled at the clip's frame, and ends with it.
struct NodeClip {
    i64                    start_us{}, end_us{};   // the window, from when the Play Timeline started
    i64                    length_us{};            // where a fast-forward puts the clip
    float                  fps{30.0f};             // frames per second of the curves' frame axis
    std::vector<ClipCurve> curves;
    friend bool operator==(const NodeClip&, const NodeClip&) = default;
};

// A Set Variable that starts its variable's change listener when the value changes (stock's
// variabledelegate): `node` and `key` name the graph's SaveCounter, `start` the node the thread starts at.
struct VariableListenerStart {
    u64 node{};
    u64 key{};
    u32 start{};
    friend bool operator==(const VariableListenerStart&, const VariableListenerStart&) = default;
};

struct GraphNode {
    u32         id{};
    std::string type;       // NodeTypeInfo::name
    float       x{}, y{};
    std::map<std::string, Literal> literals;   // by port wire name
    std::string variable;   // Get Variable / Set Variable: the variable it reads or writes; Call Function: the function
    // A game node that holds its step while the initialize pass asks for a delayed init (stock's
    // `delayinit`): it yields and the pass runs it later. Unset takes the default waits_for_delayinit
    // gives; the lift sets it on every Set Variable it reads, so export never re-reads stock's body.
    std::optional<bool> delayinit;
    // Stock checks the delay before the first expression input, not after it (a lifted node only).
    bool delayinit_early = false;
    std::optional<VariableListenerStart> listener;   // Set Variable only
    // The node's own exit pins, when it leaves by pins its catalogue entry lacks (a stock End through
    // pin 312, a timeline's extra exits). Empty: the entry's exits. See node_exits().
    std::vector<CatalogExit> exits;
    // Exits stock routes nowhere, by ordinal: the thread ends there with no exit stub. A link from one wins.
    std::vector<u32> open_exits;
    std::optional<RawNodeRecord> raw;   // set iff type == kRawType; the editor id is then an alias of raw->node.id
    std::optional<NodeClip>      clip;  // a game node run as a timeline clip; it has no exits
    // A typed node imported from outside slot 0 (stock's objective nodes run slots -1 to -4 on one hash) keeps
    // its stock id here, and its editor id is an alias; lower() writes this id. Unset: the node's id is NodeId{id}.
    std::optional<NodeId> lifted_id;
    friend bool operator==(const GraphNode&, const GraphNode&) = default;
};
// The id lower() gives the node: a Raw node's lifted id, a typed node's lifted_id, or else its editor id.
NodeId lowered_id(const GraphNode&);

struct ExecLink {
    u32 from{};
    u32 exit{};             // CatalogExit::ordinal
    u32 to{};
    friend bool operator==(const ExecLink&, const ExecLink&) = default;
};

// A Play Timeline's "plays" link, in the order its threads start. A fast-forward skips a link marked so.
struct PlayLink {
    u32  from{};
    u32  to{};
    bool skip_on_fast_forward{};
    friend bool operator==(const PlayLink&, const PlayLink&) = default;
};

// A data wire: a value node's output into another node's input.
struct DataLink {
    u32         from{};
    std::string out_port;
    u32         to{};
    std::string in_port;
    friend bool operator==(const DataLink&, const DataLink&) = default;
};

struct GraphVariable {
    std::string name;
    VarKind     kind{VarKind::Real};
    // The name hash the module keys the variable by, and a level's per-row tables bind by. 0: the
    // name's rad_hash. An imported variable keeps its stock hash, so renaming it binds unchanged.
    u64         hash{};
    std::optional<u64> initial;   // the module's default value bits; none: zero
    std::optional<u64> id_key;    // the key script_set_variable also accepts; none: the name only
    std::optional<std::string> initial_text;   // a String variable's starting text, at most 63 characters; none: empty
    // A real2/real3/real4 variable's starting lanes, as the module's constant pool holds them (4 bytes a lane).
    std::optional<std::vector<u8>> initial_vector;
    friend bool operator==(const GraphVariable&, const GraphVariable&) = default;
};

struct VariableRead {
    std::string variable;
    u32         node{};
    std::string port;
    std::string component;   // one float of a real2/real3/real4 variable ("x"); empty: the whole value
    friend bool operator==(const VariableRead&, const VariableRead&) = default;
};

struct GraphComment {
    u32         id{};
    std::string text;
    float       x{}, y{}, w{300}, h{200};
    bool        collapsed{};   // drawn as its title bar alone, the nodes inside it hidden
    bool        lane{};        // a lane frame auto_layout made, which the next whole-graph auto layout replaces
    friend bool operator==(const GraphComment&, const GraphComment&) = default;
};

// An editor-only bend in one exec or data wire. A wire passes through its reroutes in the order the graph lists them.
// lower() never reads reroutes, so one cannot change the compiled script.
struct GraphReroute {
    u32         id{};
    float       x{}, y{};
    u32         from{}, to{};
    u32         exit{};      // an exec wire: the exit it leaves by
    std::string in_port;     // a data wire: the input it feeds; empty for an exec wire
    friend bool operator==(const GraphReroute&, const GraphReroute&) = default;
};

struct FunctionParamDecl {
    std::string name;
    VarKind     kind{VarKind::Real};
    u64         hash{};   // the name hash a call's argument port and the parameter block key it by; 0: rad_hash(name)
    bool        actor_name{};   // a Symbol the module types `actorname`: an actor given by its name
    friend bool operator==(const FunctionParamDecl&, const FunctionParamDecl&) = default;
};
struct GraphFunction {
    std::string                    name;
    std::vector<FunctionParamDecl> params;
    u32                            entry{};   // its FunctionEntry node; the thread starts where that node's first exit leads
    u64                            hash{};    // the name a call starts it under; 0: rad_hash(name)
    std::vector<u64>               aliases;   // further names script_function_call accepts for it
    u32                            semaphore{};
    u32                            concurrency{};   // how many calls from outside the script may run at once; 0 refuses them
    bool                           starts_at_end{}; // with no first step a call still starts a thread, at the Function node's own end
    u32                            full_concurrency{};   // how many further calls start where the entry's second exit leads
    friend bool operator==(const GraphFunction&, const GraphFunction&) = default;
};
// The order a node's input accessors run in, by port, carried from an imported stock graph.
struct GraphAccessorOrder {
    u32                      node{};
    std::vector<std::string> ports;
    friend bool operator==(const GraphAccessorOrder&, const GraphAccessorOrder&) = default;
};

// An imported operator chain's stock step order. lower() writes it in place of its own order while
// the operator nodes feeding that input still compute the same tree, so the engine expressions the
// chain reads are pulled in the order stock pulls them; an edit to the chain drops back to lower()'s.
struct GraphOperatorOrder {
    u32         node{};
    std::string port;
    std::string body;   // an `op:` body, its variables named as lower() names them
    friend bool operator==(const GraphOperatorOrder&, const GraphOperatorOrder&) = default;
};

// A listener stock starts at a node other than an On Event. The graph shows it as an On Event wired to
// that node; while that On Event leads only there, lower() puts the listener on the node itself and
// emits no On Event, as stock does. Rewired, the On Event lowers as its own entry.
struct GraphEntryFold {
    u32 on_event{};
    u32 target{};
    friend bool operator==(const GraphEntryFold&, const GraphEntryFold&) = default;
};

// Target sets (GOALFLASH-V3 §4.2): unit nodes repeated per runtime light or per listed object when the graph is
// generated, so the targets are read at build time, never frozen into the graph. target_sets.hpp holds the expansion.
enum class TargetKind : u8 { RuntimeLights, Objects };
enum class ModelPath : u8 { None = 0, Model = 1, InstanceModel = 2, Twin = 3 };   // Twin: reserved for the neon overlay
enum class TargetField : u8 { LightId, LightRestoreX, LightRestoreY, LightRestoreZ,
                              Actor, Material, Parameter, RestoreX, RestoreY, RestoreZ, RestoreW };
struct TargetBinding {
    u32         node{};
    std::string port;   // wire name, e.g. "color.x"
    TargetField field{};
    friend bool operator==(const TargetBinding&, const TargetBinding&) = default;
};
struct ObjectRow {   // captured when the graph is made
    Literal            actor;
    u64                material{};
    u64                parameter{};
    ModelPath          path{};
    std::array<f32, 4> restore{};
    friend bool operator==(const ObjectRow&, const ObjectRow&) = default;
};
struct TargetSet {
    std::string                        name;   // "lights", "models", "props": shown in warnings
    TargetKind                         kind{};
    ModelPath                          path{};            // Objects: only rows on this path expand here
    std::optional<f32>                 restore_scale;     // RuntimeLights: an author override; unset reads the data rule
    std::vector<u32>                   units;
    std::vector<TargetBinding>         bindings;
    std::vector<ObjectRow>             rows;              // Objects only, in picker order
    std::optional<std::pair<u16, u16>> shard;             // {k, K}: RuntimeLights keep document index % K == k
    friend bool operator==(const TargetSet&, const TargetSet&) = default;
};
class TargetSource;

struct AuthoredGraph {
    std::vector<GraphNode>     nodes;
    std::vector<ExecLink>      links;
    std::vector<DataLink>      data;
    std::vector<GraphVariable> variables;
    std::vector<VariableRead>  reads;
    std::vector<GraphComment>  comments;
    std::vector<GraphFunction> functions;
    std::vector<GraphAccessorOrder> accessor_orders;
    std::vector<GraphOperatorOrder> operator_orders;
    std::vector<PlayLink>      plays;
    std::vector<GraphEntryFold>     entry_folds;
    // The component name the graph runs under where it is attached, when other scripts reach it by a fixed name
    // (a mode's round script is `gamemode_script`). Empty: script_component_name of the graph's own name.
    std::string instance;
    // Stock's thread pool, carried from an imported graph: stock often sizes it above one thread per
    // entry. 0, or fewer threads than the graph's entries after an edit: sized from the entries.
    u32 thread_count{};
    u32 thread_data_count{};
    // An imported graph's highest id when it was imported: a node above it is the map maker's. 0: not imported.
    u32 stock_last_id{};
    bool rewired{};   // an imported graph in which a data wire was drawn
    std::vector<SaveCounter> save_counters;   // stock's listener counter layout, by lifted node id
    std::vector<TraceCall>   node_traces;     // stock's per-node trace calls, by lifted node id
    // What an imported stock graph carries that no editor node expresses, emitted by lower() verbatim.
    std::vector<RawEdge>            raw_edges;
    std::vector<FunctionDefinition> raw_functions;
    std::vector<ScriptVariable>     raw_variables;
    std::optional<std::vector<u64>> entry_order;    // the lifted order of the entry nodes
    std::map<u64, std::vector<u8>>  literal_pool;   // the lifted constant table raw content points into
    std::vector<GraphReroute>       reroutes;       // editor only
    std::vector<TargetSet>          target_sets;
    friend bool operator==(const AuthoredGraph&, const AuthoredGraph&) = default;

    const GraphNode* node(u32 id) const noexcept;
    GraphNode*       node(u32 id) noexcept;
    u32              next_id() const noexcept;   // above every node, comment and reroute id
};

// A text form, for the journal entry and the project file. parse(serialize(g)) == g.
std::string            serialize(const AuthoredGraph&);
Result<AuthoredGraph>  parse_graph(std::string_view);

// An Actor literal holds the object's ActorId while the level is open, so renaming the object
// cannot break it, and its nodeid on disk, because ActorIds are renumbered whenever a snapshot
// loads. kMissingActor is a reference whose object was deleted; 0 is no reference. A `game_none`
// literal also holds ~0 but lowers to it: the game's "no object", which stock scripts pass.
inline constexpr u64 kMissingActor = ~u64{0};
const model::Actor* referenced_actor(const model::Document&, const Literal&);
// The level node id an Actor literal lowers to: its actor's, the game's no-object, or an external literal's own;
// nullopt when its actor was deleted.
std::optional<u64>  lowered_actor(const model::Document&, const Literal&);
// An object's state ("door_open") kept in a shared value for players who join later. The step's name port holds the object
// itself, with the state as the literal's text, so a copied or pasted object gets a value of its own.
u64                 kept_state_name(u64 nodeid, std::string_view state);
bool                keeps_state(const GraphNode&);
bool                waits_for_kept_state(const AuthoredGraph&, u32 node);
// Writes those names out, for a server's program. The graph holds level node ids.
AuthoredGraph       with_kept_state_names(AuthoredGraph);
AuthoredGraph       actor_refs_to_nodeids(AuthoredGraph, const model::Document&);
AuthoredGraph       actor_refs_from_nodeids(AuthoredGraph, const model::Document&);

struct Edit {
    std::optional<AuthoredGraph> graph;
    std::string                  refusal;   // set when graph is empty
    bool                         unchanged{};   // refused only because the edit would change nothing
};

// Places any catalogue type: no script node is restricted. A type codegen cannot emit yet is
// placed too; unsupported_constructs names it, so Check lists it and export refuses.
Edit add_node(const AuthoredGraph&, const NodeCatalog&, std::string_view type, float x, float y);
// The game sends an event without a receiver (`peer`) to nobody in particular. A network send the user has just placed
// as `node` therefore goes to every player and to the sender's own scripts, unless it has a receiver already.
inline constexpr std::string_view kNetworkSendType = "R15NetSendEventNode";
bool has_receiver(const AuthoredGraph&, const GraphNode& send);
Edit with_receiver(Edit placed, const NodeCatalog&, u32 node);
// A node's ports as this graph types them: a Get/Set Variable node's value takes its variable's type.
// A Call Function's vector argument is one port whole; unless wired or read it is also one Real per
// component (`<param>.x`), the constant import lifts and the editor sets.
std::vector<CatalogPort> node_ports(const AuthoredGraph&, const NodeCatalog&, u32 node);
// A node's inputs in the order those that each ask the game something run in, in a player's game and on a server alike:
// first the ones an imported graph records an order for, then as node_ports lists them.
std::vector<std::string> input_order(const AuthoredGraph&, const NodeCatalog&, u32 node);
// The Call Function vector parameter `port` names whole, or one component of; nullptr for any other port.
const FunctionParamDecl* call_vector_param(const AuthoredGraph&, const GraphNode&, std::string_view port);
const FunctionParamDecl* call_vector_component(const AuthoredGraph&, const GraphNode&, std::string_view port);
// A Set Variable that stores a Call Function's output pin: wired from it into `value` alone and reached only from the
// call's exit, or from another such store of the same call. lower() folds it into the call's copy once it returns.
struct StoredCallOutput {
    u32                      call{};
    const FunctionParamDecl* param{};
};
std::optional<StoredCallOutput> stored_call_output(const AuthoredGraph&, const NodeCatalog&, const GraphNode&);
// The exit pins `n` has: its own list when set, else its catalogue entry's. Links, lower() and the
// canvas all read exits through this.
const std::vector<CatalogExit>& node_exits(const GraphNode& n, const NodeTypeInfo& e);
// A Switch's cases: the run of "case.<i>.key" literals from 0.
std::size_t switch_case_count(const GraphNode& n);
// A Switch's case table as the panel edits it. A case's key is a Symbol literal set through set_literal. A new
// case leaves by a new exit of its own (and a Switch without a default takes its first exit as one); a case or
// the default moves to another of the node's exits; removing a case also drops its exit, with that exit's link,
// when no other case and not the default leaves by it.
Edit add_switch_case(const AuthoredGraph&, const NodeCatalog&, u32 node);
Edit remove_switch_case(const AuthoredGraph&, const NodeCatalog&, u32 node, std::size_t k);
// Case k's pin (the default's when k is nullopt) becomes the node's exit `ordinal`.
Edit set_switch_exit(const AuthoredGraph&, const NodeCatalog&, u32 node, std::optional<std::size_t> k, u32 ordinal);
// Binds a Get/Set Variable node to a variable. Wires and literals that no longer type-check go with it.
Edit set_node_variable(const AuthoredGraph&, const NodeCatalog&, u32 node, std::string_view variable);
// A game step or Set Variable that waits while the initialize pass asks for a delayed init (stock's delayinit).
Edit set_delayinit(const AuthoredGraph&, const NodeCatalog&, u32 node, bool on);
// A Set Variable whose `value` an operator or engine expression computes.
bool set_variable_stores_expression(const AuthoredGraph&, const NodeCatalog&, u32 node);
// The node's mark, or when unset the default: a Set Variable storing an expression waits, as 2,497 of
// stock's 2,752 expression writes do; anything else runs at once.
bool waits_for_delayinit(const AuthoredGraph&, const NodeCatalog&, u32 node);
// The type rule connect_data and the Node Library palette share: an output of type `out` may feed an input of type `in`.
bool wire_types_fit(PinType out, PinType in);
// The component letters of an expression's vector port: x, y, z, and w where the port carries four numbers.
std::string_view vector_port_axes(const NodeTypeInfo&, std::string_view whole, bool output);
// The whole-vector input an engine expression's component port ("offset.x") belongs to; nullptr for any other port.
// connect_data takes a component as a set number only, never from a wire.
const CatalogPort* vector_input_of(const NodeTypeInfo&, std::string_view port);
// How many numbers a vector port of a placed node carries, as connect_data counts them: a vector variable's own
// count, else 4 where the node has a ".w" port beside it, else 3. A vector wire joins only equal counts.
int vector_numbers(const AuthoredGraph&, const NodeCatalog&, u32 node, const std::string& port, bool output);
// A data wire from an output to an input of the same type. Replaces what fed that input before.
Edit connect_data(const AuthoredGraph&, const NodeCatalog&, u32 from, std::string_view out_port, u32 to,
                  std::string_view in_port);
Edit remove_nodes(const AuthoredGraph&, std::span<const u32> ids);
Edit move_node(const AuthoredGraph&, u32 id, float x, float y);
// A reroute at (r.x, r.y) on the exec wire leaving r.from by r.exit for r.to or, with r.in_port set, on the data wire from
// r.from into r.to's r.in_port. It goes before the wire's `before`-th reroute, or after its last when it has fewer.
Edit add_reroute(const AuthoredGraph&, GraphReroute r, std::size_t before);
// Whether the wire `r` bends is still in the graph; a reroute whose wire is gone is neither drawn nor copied.
bool reroute_wire_exists(const AuthoredGraph&, const GraphReroute& r);
// The nodes and comments `ids` names, with the links, reads, reroutes and variables among them, as a graph of their own.
// Stock-kept nodes stay behind: their ids are the game's, so a second copy would collide when the graph lowers.
AuthoredGraph copy_nodes(const AuthoredGraph&, std::span<const u32> ids);
// `clip` added to `g` under fresh ids, moved so its top-left corner lands at (x, y). A variable `g` lacks comes with it;
// one `g` has under the same name and kind is shared. `added` receives the new node and comment ids.
Edit paste_nodes(const AuthoredGraph& g, const AuthoredGraph& clip, float x, float y, std::vector<u32>* added = nullptr);
// graph_ux_tests must-fails: a reroute that drops the wire it bends; a paste that drops the copied wires.
enum class CanvasEditMutant : u8 { None, RerouteDropsWire, PasteDropsWires };
void set_canvas_edit_mutant(CanvasEditMutant);
// Refuses an incompatible or duplicate connection with the sentence the panel shows as a tooltip.
Edit connect_exec(const AuthoredGraph&, const NodeCatalog&, u32 from, u32 exit, u32 to);
Edit connect_variable(const AuthoredGraph&, const NodeCatalog&, std::string_view variable, u32 node,
                      std::string_view port);
Edit disconnect_exec(const AuthoredGraph&, u32 from, u32 exit);
// Removes the variable read or the data wire feeding an input.
Edit disconnect_port(const AuthoredGraph&, u32 node, std::string_view port);
Edit set_literal(const AuthoredGraph&, const NodeCatalog&, u32 node, std::string_view port, Literal);
// On Event can list several events, each a stock listener starting the thread at the one node: the
// first is literal "event" (and "component"), listener k > 0 is "event.<k>" (and "component.<k>").
std::string listener_literal(std::string_view base, std::size_t k);
// The most threads one On Event listener may run at once; each one is a thread the engine allocates.
inline constexpr u64 kMaxListenLimit = 255;
// How many threads event k of On Event `n` may run at once: its "limit" literal, else 1.
u64 listener_limit(const GraphNode& n, std::size_t k);
std::size_t event_count(const GraphNode&);
// How many threads a script runs on, in a player's game and on a server alike. Steps added to an imported script add
// the threads they ask for to the count the game's file states.
u32 thread_count(const AuthoredGraph&);
// Listener k's port on the lowered node: `listen.<port>` for the first, `listen.<k>.<port>` for the next.
std::string listener_port(std::size_t k, std::string_view port);
Edit add_event(const AuthoredGraph&, const NodeCatalog&, u32 node);
Edit remove_event(const AuthoredGraph&, const NodeCatalog&, u32 node, std::size_t k);
// Every Symbol literal holding a key of `renames` set to its value through set_literal, the edit a user makes by
// retyping each one. `renamed` counts the literals changed; a graph holding none comes back unchanged.
Edit rename_symbol_literals(const AuthoredGraph&, const NodeCatalog&, const std::unordered_map<u64, u64>& renames, std::size_t& renamed);
// The SoundSymbol sibling of rename_symbol_literals: every SoundSymbol literal and variable initial whose event (low 32
// bits) is a key of `events` takes the mapped event, keeping the high half. Unchanged with `renamed` 0 when none matches.
Edit rename_sound_references(const AuthoredGraph&, const NodeCatalog&, const std::unordered_map<u32, u32>& events, std::size_t& renamed);
// The module key a variable is bound by: its kept hash, else its name's rad_hash.
u64 variable_key(const GraphVariable&);
// The variable not named `name` that the game knows by `key`: one renamed from a name with that key. Every edit that
// creates a variable asks this, so two variables never share one game key.
const GraphVariable* other_variable_keyed(const AuthoredGraph&, u64 key, std::string_view name);
inline bool g_mutant_shared_key_unchecked = false;   // must-fail lever: other_variable_keyed never finds one
// Refuses a taken name, and a name whose key a renamed variable still answers to.
Edit add_variable(const AuthoredGraph&, std::string_view name, VarKind);
Edit remove_variable(const AuthoredGraph&, std::string_view name);
// A text variable's starting text; empty clears it. The game's CFixedStringT<64> holds 63 characters.
inline constexpr std::size_t kMaxVariableText = 63;
// The bytes a real2/real3/real4/rotation variable's member holds, which GraphVariable::initial_vector must match; 0 for any other kind.
constexpr std::size_t vector_variable_bytes(VarKind k) noexcept {
    return 4 * vector_components(k).size();
}
// The size GraphVariable::initial_vector must have: a vector's lanes, or an asset element's four ids.
constexpr std::size_t initial_bytes_size(VarKind k) noexcept { return k == VarKind::AssetElement ? 32 : vector_variable_bytes(k); }
Edit set_variable_text(const AuthoredGraph&, std::string_view name, std::string_view text);
Edit add_comment(const AuthoredGraph&, std::string_view text, float x, float y, float w, float h);
Edit set_comment(const AuthoredGraph&, GraphComment);
Edit remove_comment(const AuthoredGraph&, u32 id);
// A timeline clip is a game step, or a Set Variable (which takes no curve).
inline bool can_be_clip(const NodeTypeInfo* e) {
    return e != nullptr && !e->is_expression && (e->role == NodeRole::Bind || e->role == NodeRole::SetVariable);
}
// Makes a game node a timeline clip (or, with nullopt, an ordinary step again). Refuses a clip that
// could not run as one: see clip_problem().
Edit set_node_clip(const AuthoredGraph&, const NodeCatalog&, u32 node, std::optional<NodeClip>);
// The sentence that says why this clip cannot run on that node; empty when it can.
std::string clip_problem(const AuthoredGraph&, const NodeCatalog&, const GraphNode&, const NodeClip&);
// A Play Timeline's "plays" link to a node, appended last, or its fast-forward mark changed in place.
Edit connect_play(const AuthoredGraph&, const NodeCatalog&, u32 from, u32 to, bool skip_on_fast_forward);
Edit disconnect_play(const AuthoredGraph&, u32 from, u32 to);
// S1b: a Raw node's literal (its index in raw->literals) set to `bits`. A constant in the stock rdata
// (is_rdata) is refused: its bits name pool bytes, not a value.
Edit set_raw_literal(const AuthoredGraph&, u32 node, std::size_t literal, u64 bits);
// S1b "Replace with value": the computed input raw->expr_roots[expression] becomes a literal of `bits`.
Edit replace_raw_expression(const AuthoredGraph&, u32 node, std::size_t expression, u64 bits);

struct GraphRefusal {
    u32         node{};     // 0 = the graph as a whole
    std::string code;
    std::string message;    // names the node by its friendly name
};

// Everything the graph uses that codegen does not support yet, by name. Empty = lowerable.
// Engine expressions add SCR.GRAPH.EXPR_INPUT_UNSET (an input with no literal, wire or variable),
// SCR.GRAPH.EXPR_CYCLE (a value that depends on itself) and SCR.GRAPH.EXEC_LOOP_NO_WAIT (an exec
// cycle through no kLatentNodeTypes node).
// The document resolves Actor literals; one whose object was deleted is refused by node and port.
std::vector<GraphRefusal> unsupported_constructs(const AuthoredGraph&, const NodeCatalog&, const model::Document&);

// A saved wire out of a member that a described helper entry now reads as an input (4.4); it loads as stored.
inline constexpr std::string_view kHelperPortInputCode = "SCR.GRAPH.HELPER_PORT_INPUT";
// Fix helper.remove_wire: removes the one wire a SCR.GRAPH.HELPER_PORT_OUTPUT or _INPUT finding names; nothing else
// changes. The finding may come as the Export gate shows it: node 0 and the message after a prefix of the stage's own.
Edit remove_helper_port_output_wire(const AuthoredGraph&, const NodeCatalog&, const GraphRefusal& finding);

// What compiles but will not do what the author likely meant (a Teleport left on Locator mode with
// no locator named). Check shows these beside the refusals; they never block.
// With the catalogue it also notes SCR.CHECK.TEXT_PORT_WIRE_IGNORED (see text_port_wire_ignored).
std::vector<GraphRefusal> graph_warnings(const AuthoredGraph&, const NodeCatalog* = nullptr);
// A text (type-code 5) input fed by a variable: the game's compiler passes the port's literal (none: the
// empty one) and ignores the wire, so lower() and codegen do too.
bool text_port_wire_ignored(const AuthoredGraph&, const NodeCatalog&, const GraphNode&, std::string_view port);

// The `op:` body lower() writes for the value of operator node `op`; nullopt with `error` set when
// its inputs cannot form one.
std::optional<std::string> operator_root_body(const AuthoredGraph&, const NodeCatalog&, u32 op, std::string& error,
                                              std::string_view out_port = {});
// Whether two `op:` bodies compute the same operator tree: steps are compared by value, so their order
// and repeated leaves do not matter.
bool same_operator_dag(std::string_view a, std::string_view b);
// The module member lower() gives a graph variable, as an `op:` body's `var` leaf names it.
std::string lowered_variable_member(const GraphVariable&);

// The ScriptGraph codegen compiles. Refuses with `unsupported_constructs` first.
Result<ScriptGraph> lower(const AuthoredGraph&, const NodeCatalog&, const model::Document&, std::string_view asset);

// The authored node a back-end refusal is about: its subject is node_name of the id, else its message names
// that id (a whole token) before any other node's, or 0.
u32 diagnostic_node(const AuthoredGraph&, const Diagnostic&);
// That refusal in user words (ER-07): each named node's friendly label in place of its raw id, what to do, subject = the id.
// The refusal stays a refusal; one that names no node is returned unchanged.
Diagnostic name_backend_refusal(const AuthoredGraph&, const NodeCatalog&, Diagnostic);

// lower + generate_cpp, with codegen's own refusals rewritten to name the node. events spells the project's
// own events, which the stock table does not know. A graph with target sets is expanded first, from `targets`, or
// with none from doc_target_source(doc) (Check mode); copies report under their unit node's id.
Result<GeneratedModule> generate(const AuthoredGraph&, const NodeCatalog&, const model::Document&, std::string_view asset,
                                 const EventRegistry* events = nullptr, const TargetSource* targets = nullptr);

// The level's graphs by name. Commands hold it by shared_ptr so an undo entry outlives the panel.
class GraphStore {
public:
    std::shared_ptr<const AuthoredGraph> get(std::string_view name) const;
    void set(std::string_view name, std::shared_ptr<const AuthoredGraph>);   // nullptr removes
    std::vector<std::string> names() const;
    u64 revision() const noexcept { return revision_; }
    void clear();

    // Graphs somebody else wrote that the user has not allowed to run yet. The mark survives edits, and a renamed or
    // copied graph has it too. `sha256` is of the text it came as.
    void                     mark_by_others(std::string_view name, std::string sha256);
    bool                     by_others(std::string_view name) const { return by_others_.contains(name); }
    std::size_t              count_by_others() const;   // of the graphs held now
    std::vector<std::string> allow_by_others();         // drops the marks; the sha256 of each
    // The same for one of the game's own scripts that somebody else changed; the document holds the changes.
    void                     mark_game_script_by_others(u64 asset, std::string sha256);
    bool                     game_script_by_others(u64 asset) const;

private:
    struct ByOthers {
        std::shared_ptr<const AuthoredGraph> last;   // empty for a game script
        std::string                          sha256;
    };
    std::map<std::string, std::shared_ptr<const AuthoredGraph>, std::less<>> graphs_;
    u64 revision_{};
    std::map<std::string, ByOthers, std::less<>> by_others_;
};

// One graph edit as one undo entry. Snapshots, not diffs: an edit is a user gesture on a graph of
// at most a few hundred nodes, and a swap cannot drift from what the panel showed.
class GraphEditCommand final : public model::Command {
public:
    GraphEditCommand(std::shared_ptr<GraphStore>, std::string graph,
                     std::shared_ptr<const AuthoredGraph> before,
                     std::shared_ptr<const AuthoredGraph> after, std::string label,
                     CommandId coalesce = CommandId{0});
    void        apply(model::DocumentEditor&) override;
    void        revert(model::DocumentEditor&) override;
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return coalesce_; }
    std::size_t approx_bytes() const override;

    const std::string&                          graph() const noexcept { return graph_; }
    const std::shared_ptr<const AuthoredGraph>& after() const noexcept { return after_; }

private:
    std::shared_ptr<GraphStore>          store_;
    std::string                          graph_;
    std::shared_ptr<const AuthoredGraph> before_;
    std::shared_ptr<const AuthoredGraph> after_;
    std::string                          label_;
    CommandId                            coalesce_;
};

// The CScriptCR component system, and the scriptasset a graph compiles to (A4: map-scoped).
Result<CsNameHash>          script_component_system();
Result<keys::MapScopedKey>  script_asset_key(std::string_view map, std::string_view graph);
Symbol64                    script_component_name(std::string_view graph);
Symbol64                    graph_component_name(std::string_view graph, const AuthoredGraph&);
// Clears DisableComponentOnInit on every graph row a project saved with it set; returns how many rows changed.
std::size_t                 reenable_graph_rows(model::Document& doc, const GraphStore& graphs);

// Where a level-wide graph attaches: the game has no level-scope script row, so it goes on the
// networked game-mode actor: no ncaTransform, carries R15NetId, is not a UI page (R15UIPage*) or a
// pooled actor. Arena's is the rules-script actor, whose graphs ticked in L7. Without one: the
// logic actor running the most scripts, then the busiest script host, then the parentless actor
// with the most descendants. Ties: most script rows, then the latest last row (fewest rows
// renumbered), then canonical order. Row counts move as graphs attach, so the editor pins its
// first pick in the project (EditorSession::level_script_host). nullopt on an empty level.
std::optional<ActorId>      level_script_owner(const model::Document&);

// The level's owner: the parentless actor with the most descendants (arena's 0x11E16A275C42EFB3).
// In game a graph on it loads and never ticks (L8a rung B), where the rules actor's ticks.
std::optional<ActorId>      level_root(const model::Document&);

// Actors whose script rows do not sit in adjacent slots. Every stock level keeps each actor's
// rows adjacent (4,122 of 4,122 rows), so edits keep them so, but split rows tick in game as
// adjacent ones do (L8a rung A).
std::vector<ActorId>        split_script_hosts(const model::Document&);

// Why no graph can attach to this level (the SCR.ATTACH.NO_TABLE sentence), or empty when one can.
std::string                 attach_unavailable(const model::Document&);

// Attach or detach one graph on one actor as ONE undo entry: the CScriptCR row, and the slots it
// moves (a table's slots are the dense range [0, rows)). A new row goes right after its actor's
// other rows, so rows above it move up one; a detached row's slot closes up. Both regroup the
// whole table (codecs::grouped_slots), so an actor split before the edit leaves it adjacent.
class ScriptAttachCommand final : public model::Command {
public:
    enum class Direction : u8 { Attach, Detach };
    void        apply(model::DocumentEditor&) override;
    void        revert(model::DocumentEditor&) override;
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override;

    struct SlotChange { ActorId actor; Symbol64 instance; u32 before, after; };

    // Built against the current document; refuses with a sentence (not attached, already
    // attached, no CScriptCR system in this build, a level with no CScriptCR table yet).
    static Result<std::unique_ptr<ScriptAttachCommand>> make(const model::Document&, ActorId,
                                                             Direction, std::string_view map,
                                                             std::string_view graph, std::string_view instance = {});

private:
    void insert(model::DocumentEditor&);
    void erase(model::DocumentEditor&);
    void slots(model::DocumentEditor&, bool forward);
    void plan_insert(const model::Document&);

    Direction                                        direction_{};
    ActorId                                          actor_{};
    CsNameHash                                       system_{};
    Symbol64                                         instance_{};
    std::vector<std::pair<FieldId, model::FieldValue>> fields_;
    std::vector<SlotChange>                          slot_changes_;
    std::vector<model::BodyPatch>                    table_patches_;   // creates the script table on a level without one
    std::string                                      label_;
};

// The graphs attached to an actor, as (graph name) by matching the row's scriptasset against the
// store's names under `map`. Rows whose asset no graph produces are reported as nullopt names.
struct Attached {
    ActorId                    actor{};
    Symbol64                   instance{};
    u64                        asset{};
    std::optional<std::string> graph;
};
std::vector<Attached> attached_scripts(const model::Document&, const GraphStore&, std::string_view map);

}  // namespace echo::script
