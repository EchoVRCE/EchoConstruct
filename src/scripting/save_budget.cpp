#include <echo/scripting/save_budget.hpp>

#include <echo/scripting/event_registry.hpp>

#include "codegen_internal.hpp"

#include <algorithm>

namespace echo::script {
namespace {

// Bytes per item, as save_graph (codegen_saveload.cpp) writes them.
constexpr u64 kSectionCount     = 4;    // i32 entry count
constexpr u64 kEntryKey         = 8;    // u64 key before each value
constexpr u64 kGroupHeader      = 12;   // u64 group key, i32 entry count
constexpr u64 kThreadRecord     = 161;  // i32 index .. i64 spawnedthread
constexpr u64 kForLoopPark      = 12;   // i32 loop index, i64 node state
constexpr u64 kCallPark         = 12;   // i32 call sentinel, u64 function name
constexpr u64 kExternalCallPark = 56;   // the node buffer's first 56 bytes
constexpr u64 kThreadDataFixed  = 8 + 4 + 4 + 4 + 6 * 4;   // userdata, refcount, two counter-section counts, six empty sections
constexpr u64 kCounterEntry     = 12;   // u64 node, i32 counter

u64 sections_bytes(const SaveLayout& layout, bool full_text) {
    u64 bytes = 0;
    for (const SaveLayout::Section& s : layout.sections) {
        const u64 value = s.text ? (full_text ? kMaxVariableText + 1 : 1) : s.value_bytes;
        bytes += kSectionCount + u64{s.groups} * kGroupHeader + u64{s.entries} * (kEntryKey + value);
    }
    return bytes;
}

}  // namespace

Result<SaveLayout> save_layout(const ScriptGraph& graph, const SchemaTable& schema) {
    Result<detail::FlowPlan> flow = detail::plan_flow(graph);
    if (!flow.has_value()) return std::vector<Diagnostic>(flow.diagnostics().begin(), flow.diagnostics().end());
    Result<detail::VariablePlan> vars = detail::plan_variables(graph, schema, flow.value(), {});
    if (!vars.has_value()) return std::vector<Diagnostic>(vars.diagnostics().begin(), vars.diagnostics().end());
    const detail::FlowPlan&     f = flow.value();
    const detail::VariablePlan& v = vars.value();

    SaveLayout out;
    u32 events = 0, delegates = 0, variable_delegates = 0;
    std::vector<u64> groups, variable_groups;
    for (const detail::FlowPlan::SavedCounter& c : f.saved_counters) {
        if (c.group == 0) {
            ++events;
            continue;
        }
        ++(c.variable ? variable_delegates : delegates);
        std::vector<u64>& section = c.variable ? variable_groups : groups;
        if (std::ranges::find(section, c.group) == section.end()) section.push_back(c.group);
    }
    out.sections.push_back({"events", events, 4, false, 0});
    out.sections.push_back({"delegate groups", delegates, 4, false, static_cast<u32>(groups.size())});
    out.sections.push_back({"variable delegate groups", variable_delegates, 4, false, static_cast<u32>(variable_groups.size())});
    const auto full = std::ranges::count_if(graph.functions, [](const FunctionDefinition& fn) { return fn.full_k != 0; });
    out.sections.push_back({"function semaphores", static_cast<u32>(graph.functions.size() + full), 4, false, 0});
    out.sections.push_back({"limits", static_cast<u32>(f.limit_nodes.size()), 4, false, 0});
    // a shuffle's entry is its dealt count and generator state, then up to one int per exit (save_bound)
    out.sections.push_back({"shuffles", static_cast<u32>(f.shuffles.size()), 8, false, 0});
    for (const detail::FlowPlan::Shuffle& s : f.shuffles) out.shuffle_exits += static_cast<u32>(s.count);
    constexpr std::pair<VarKind, const char*> kValueSections[] = {
        {VarKind::Real, "real"},   {VarKind::Real2, "real2"},   {VarKind::Real3, "real3"},
        {VarKind::Real4, "real4"}, {VarKind::Rotation, "rotation"}, {VarKind::Int, "int"},
        {VarKind::Symbol, "symbol"}, {VarKind::SoundSymbol, "soundsymbol"}, {VarKind::Flag, "flag"},
        {VarKind::String, "string"}, {VarKind::Actor, "actor"},
    };
    for (const auto& [kind, name] : kValueSections) {
        const auto entries = std::ranges::count(v.saved, kind, &detail::VariablePlan::Saved::kind);
        const bool text = kind == VarKind::String;
        out.sections.push_back({name, static_cast<u32>(entries), text ? 0u : detail::var_size(kind), text, 0});
    }
    out.thread_pool      = f.thread_count;
    out.thread_data_pool = f.thread_data_count;
    out.while_nodes      = static_cast<u32>(f.while_nodes.size());
    out.forloop_nodes    = static_cast<u32>(f.forloop_nodes.size());
    out.repeat_nodes     = static_cast<u32>(f.repeat_nodes.size());
    out.join_nodes       = static_cast<u32>(f.join_nodes.size());
    for (const NodeInstance& n : graph.nodes) {
        if (n.type_class == "FLOW_CALLFUNCTION") ++out.call_nodes;
        if (n.type_class == "FLOW_CALLEXTERNAL") ++out.external_call_nodes;
    }
    for (const FunctionDefinition& fn : graph.functions) {
        u32 block = 8;   // u64 parameter count
        for (const FunctionParam& p : fn.params) block += 16 + detail::var_size(p.kind);
        out.call_param_blocks.push_back(block);
    }
    return out;
}

Result<SaveLayout> save_layout(const AuthoredGraph& g, const NodeCatalog& c, const model::Document& doc, std::string_view asset,
                               const EventRegistry* events) {
    Result<ScriptGraph> lowered = lower(g, c, doc, asset);
    if (!lowered.has_value()) return std::vector<Diagnostic>(lowered.diagnostics().begin(), lowered.diagnostics().end());
    for (auto& named : project_event_names(events)) lowered.value().event_names.push_back(std::move(named));
    return save_layout(lowered.value(), c.schema());
}

u64 save_bound(const SaveLayout& layout) {
    // A thread is parked on one node at a time, so it pays for the costliest parking record once.
    u64 park = 0;
    if (layout.forloop_nodes != 0 || layout.repeat_nodes != 0) park = kForLoopPark;   // a repeat parks as a for loop
    if (layout.call_nodes != 0) {
        const u32 block = layout.call_param_blocks.empty() ? 0 : std::ranges::max(layout.call_param_blocks);
        park = std::max(park, kCallPark + block);
    }
    if (layout.external_call_nodes != 0) park = std::max(park, kExternalCallPark);
    u64 threads = kSectionCount + u64{layout.thread_pool} * (kThreadRecord + park);
    u64 thread_data = kSectionCount + u64{layout.thread_data_pool} *
                                          (kThreadDataFixed + kCounterEntry * (u64{layout.while_nodes} + layout.forloop_nodes + layout.repeat_nodes + layout.join_nodes));
    if (detail::g_save_budget_mutant == detail::SaveBudgetMutant::BoundDropsThreads) threads = thread_data = kSectionCount;
    return layout.version_seed_bytes + sections_bytes(layout, true) + 4 * u64{layout.shuffle_exits} + threads + thread_data;
}

u64 save_floor(const SaveLayout& layout) {
    return layout.version_seed_bytes + sections_bytes(layout, false) + kSectionCount + kSectionCount;
}

}  // namespace echo::script
