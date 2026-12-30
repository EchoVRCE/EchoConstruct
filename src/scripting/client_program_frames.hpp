#pragma once
// The groups of lines the generator writes as one: a loop, a call, a listener. The exporter names each by one instruction,
// so it has to see the whole group. A line that is missing, added, changed or in another place is a refusal.
//
// Per line: '@' a name or a number, '~' any text, '#' the same name wherever it stands in the group, '%' the number of
// threads. "..." stands for lines that belong to no group. '?' and '!' in front: the group with all '?' lines, or the one
// with all '!' lines.

#include <string_view>

namespace echo::script {

inline constexpr std::string_view kFrames[] = {
    "EXECUTION_DATA* d = t.graph->data;",
    "EXECUTION_GRAPH* g = t.graph;",

    // while
    R"(if (t.endtime > 0) return 1;
?const bool loops = ~;
if (t.spawnedthread == -1) {
?if (!loops) return 1;
if (EXECUTION_THREAD* c = arm_thread(t.graph)) {
c->currentnode = next_node(t.currentnode, 0);
c->externalfunctioncallmemslot = t.externalfunctioncallmemslot;
c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;
c->functioncalldata = t.functioncalldata;
c->function_complete_sentinel = t.function_complete_sentinel;
if (c->function_complete_sentinel) ++*c->function_complete_sentinel;
c->manualupdate = true;
c->updategroup = t.updategroup;
c->data = t.data;
++t.data->while_#;
c->while_sentinel = &t.data->while_#;
++c->data->refcount__;
t.spawnedthread = c - t.graph->threads;
}
}
if (t.spawnedthread != -1) {
execute_thread(t.graph->threads[t.spawnedthread]);
if (t.data->while_# == 0) t.spawnedthread = -1;
}
return -1;)",

    // for
    R"(if (t.endtime > 0) return 1;
int* index = static_cast<int*>(t.nodebuffer);
if (t.nodestate == 0) {
*index = 0;
t.nodestate = 1;
}
?const int bound = static_cast<int>(~);
?while (*index < bound) {
!while (*index < @) {
if (t.spawnedthread == -1) {
EXECUTION_THREAD* c = arm_thread(t.graph);
if (c == nullptr) return -1;
c->currentnode = next_node(t.currentnode, 0);
c->externalfunctioncallmemslot = t.externalfunctioncallmemslot;
c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;
c->functioncalldata = t.functioncalldata;
c->manualupdate = true;
c->updategroup = t.updategroup;
c->data = t.data;
c->iteratorcount = *index;
++t.data->forloop_#;
c->forloop_sentinel = &t.data->forloop_#;
++c->data->refcount__;
t.spawnedthread = c - t.graph->threads;
}
execute_thread(t.graph->threads[t.spawnedthread]);
if (t.data->forloop_# != 0) return -1;
t.spawnedthread = -1;
++*index;
}
return 1;)",

    // repeat
    R"(if (t.data->repeat_# > 0) return -1;
if (t.endtime > 0) return 1;
?int* run = static_cast<int*>(t.nodebuffer);
?if (t.nodestate == 0) {
?*run = 0;
?t.nodestate = 1;
?}
?if (*run >= ~) return 1;
if (EXECUTION_THREAD* c = arm_thread(t.graph)) {
c->externalfunctioncallmemslot = t.externalfunctioncallmemslot;
c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;
c->function_complete_sentinel = t.function_complete_sentinel;
if (c->function_complete_sentinel) ++*c->function_complete_sentinel;
c->functioncalldata = t.functioncalldata;
c->data = t.data;
++t.data->repeat_#;
c->repeat_sentinel = &t.data->repeat_#;
++c->data->refcount__;
c->currentnode = next_node(t.currentnode, 0);
?c->iteratorcount = (*run)++;
}
return -1;)",

    // fork, once for each thread
    R"(if (EXECUTION_THREAD* c = arm_thread(t.graph)) {
c->currentnode = next_node(t.currentnode, @);
c->externalfunctioncallmemslot = t.externalfunctioncallmemslot;
c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;
c->functioncalldata = t.functioncalldata;
c->data = t.data;
++c->data->refcount__;
c->updategroup = t.updategroup;
static int* EXECUTION_THREAD::* const sentinels[] = {&EXECUTION_THREAD::event_sentinel,
&EXECUTION_THREAD::function_complete_sentinel, &EXECUTION_THREAD::function_semaphor_sentinel,
&EXECUTION_THREAD::timeline_sentinel, &EXECUTION_THREAD::while_sentinel, &EXECUTION_THREAD::forloop_sentinel,
&EXECUTION_THREAD::repeat_sentinel, &EXECUTION_THREAD::r15playcinobjective_sentinel};
for (int* EXECUTION_THREAD::* s : sentinels) {
c->*s = t.*s;
if (c->*s) ++*(c->*s);
}
})",

    // the parts of a timeline; '!': some of them are no clips and start now
    R"(int* nb = static_cast<int*>(t.nodebuffer);
i64* result = reinterpret_cast<i64*>(nb + 1);
if (t.nodestate != 0) return t.nodestate == 1 && *nb > 0 ? -1 : *result;
*nb = 0;
*result = 0;
static constexpr i64 nodes[] = {~};
static constexpr u64 skip[] = {~};
!static constexpr bool clip[] = {~};
for (int i = 0; i < @; ++i) {
if (t.fastforward && skip[i] != 0) continue;
EXECUTION_THREAD* c = arm_thread(t.graph);
if (c == nullptr) continue;
++*nb;
c->currentnode = nodes[i];
c->externalfunctioncallmemslot = t.externalfunctioncallmemslot;
c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;
c->functioncalldata = t.functioncalldata;
c->data = t.data;
++c->data->refcount__;
c->timeline_sentinel = nb;
c->timeline_result = result;
c->spawntime = t.graph->gametime;
?c->starttime = -1;
!c->starttime = clip[i] ? -1 : t.graph->gametime;
c->timelinestarttime = t.starttime;
?c->endtime = -1;
!c->endtime = clip[i] ? -1 : 0;
c->updategroup = t.updategroup;
}
t.nodestate = 1;
return -1;)",

    // the end of a clip
    R"(const i64 r = n.Execute(t);
if (r == -1) return -1;
if (r != 0 && t.timeline_sentinel && *t.timeline_result == 0) *t.timeline_result = r;
return 0;)",

    // a call of the script's own function; '?': it has parameters
    R"(char* nb = static_cast<char*>(t.nodebuffer);
*reinterpret_cast<u64*>(nb + 8) = @;
if (t.spawnedthread == -1) {
EXECUTION_THREAD* c = arm_thread(t.graph);
if (c == nullptr) return -1;
c->currentnode = static_cast<i64>(@);
c->data = t.data;
++c->data->refcount__;
c->function_complete_sentinel = reinterpret_cast<int*>(nb);
*reinterpret_cast<int*>(nb) = 1;
?@* args = reinterpret_cast<@*>(nb + 16);
?...
c->functioncalldata = nb + 16;
c->manualupdate = true;
c->updategroup = t.updategroup;
c->externalfunctioncallmemslot = -1;
c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;
t.spawnedthread = c - t.graph->threads;
}
if (t.spawnedthread != -2) {
EXECUTION_THREAD& c = t.graph->threads[t.spawnedthread];
execute_thread(c);
if (c.currentnode == -1) t.spawnedthread = -2;
})",

    // a call into another script; '?': it waits for the answer
    R"(char* nb = static_cast<char*>(t.nodebuffer);
!if (t.spawnedthread != -1) return 0;
?if (t.spawnedthread == -1) {
!{
...
if (!ext_exists(&t, a, target, #)) return 0;
memslot_t s{-1, -1};
?ext_reserveslot(&t, a, target, #, false, @, &s);
!ext_reserveslot(&t, a, target, #, true, @, &s);
if (s.a == -1 || s.b == -1) return 0;
*reinterpret_cast<u64*>(nb) = #;
*reinterpret_cast<memslot_t*>(nb + 8) = s;
*reinterpret_cast<actor_var_t*>(nb + 0x18) = a;
*reinterpret_cast<i64*>(nb + 0x30) = target;
...
?const bool own = ext_shouldownthread(&t, a, target);
?i64 group = -1;
?if (t.updategroup != -1 || own) group = ext_genupdategroup(&t, a, target);
?*reinterpret_cast<i64*>(nb + 0x10) = group;
?ext_call(&t, a, target, s, group, @);
!ext_call(&t, a, target, s, -1, @);
t.spawnedthread = 1;
}
?const actor_var_t a = *reinterpret_cast<const actor_var_t*>(nb + 0x18);
?const memslot_t s = *reinterpret_cast<const memslot_t*>(nb + 8);
?const i64 target = *reinterpret_cast<const i64*>(nb + 0x30);
?const i64 group = *reinterpret_cast<const i64*>(nb + 0x10);
?if (group != -1) ext_manualupdateupdategroup(&t, a, target, group);
?const int pending = ext_sentinelvalue(&t, a, target, s);
?ext_propagatecues(&t, a, target, s);
?if (pending > 0) return -1;
?...
?ext_freeslot(&t, a, target, s);
return 0;)",

    // the event a step sends
    R"(EXECUTION_GRAPH_EVENT ev;
ev.name = ~;
ev.actor = ~;
ev.actorname = ev.actor.nodeid;
ev.component = ~;
ev.userdata = ~;)",

    // a step that waits for an event
    R"(if (t.endtime <= 0) {
EXECUTION_DATA* d = t.graph->data;
if (!t.nodestate) {
d->event_# = 0;
t.nodestate = 1;
}
if (!d->event_#) return -1;
--d->event_#;
}
return 0;)",

    R"(if (++t.data->wait_# == @) {
t.data->wait_# = 0;
return 0;
}
return 1;)",

    R"(if (t.graph->data->limit_# >= @) return 1;
++t.graph->data->limit_#;
return 0;)",

    R"(d->toggle_# = !d->toggle_#;
return d->toggle_# ? 0 : 1;)",

    R"(const u64 key = static_cast<u64>(~);
if (key == ~) return static_cast<i64>(#);
static const u64 cases[][2] = {~};
for (const auto& c : cases) {
if (c[0] == key) return static_cast<i64>(c[1]);
}
return static_cast<i64>(#);)",

    // '?': the first one of the next round isn't the last one of this
    R"(if (d->shuffle_idx_# >= @) {
d->shuffle_idx_# = 0;
?const unsigned opener = d->shuffle_rng_#() % @;
?const int first = d->shuffle_out_#[opener];
?d->shuffle_out_#[opener] = d->shuffle_out_#[0];
?d->shuffle_out_#[0] = first;
?NRadUtils::Shuffle(d->shuffle_out_# + 1, @, d->shuffle_rng_#);
}
return d->shuffle_out_#[d->shuffle_idx_#++];)",
};

// A listener's start, in the event handler and in a step whose event only it can hear. '?': it tests the event.
inline constexpr std::string_view kListenerFrames[] = {
    R"(if (~g->data->flow_listener_# < @) {
EXECUTION_THREAD* s = start_thread(g, static_cast<i64>(@));
if (s) {
s->data->userdata__ = reinterpret_cast<void*>(~userdata);
s->sourceactor = ~actor.nodeid;
s->sourcecomponent = ~component;
?if (~) {
++g->data->flow_listener_#;
s->event_sentinel = &g->data->flow_listener_#;
?} else {
?free_thread(*s);
?}
}
})",
    // once: its end doesn't make room for another
    R"(if (~g->data->flow_listener_# < @) {
EXECUTION_THREAD* s = start_thread(g, static_cast<i64>(@));
if (s) {
s->data->userdata__ = reinterpret_cast<void*>(~userdata);
s->sourceactor = ~actor.nodeid;
s->sourcecomponent = ~component;
?if (~) {
++g->data->flow_listener_#;
?} else {
?free_thread(*s);
?}
}
})",
};

inline constexpr std::string_view kEventHandlerFrames[] = {
    "const EXECUTION_GRAPH_EVENT* ev = static_cast<const EXECUTION_GRAPH_EVENT*>(raw);",
    "(void)g; (void)raw;",
    R"(if (static_cast<u64>(ev->name) == ~) {
for (int i = 0; i < %; ++i) {
if (g->threads[i].currentnode == static_cast<i64>(@)) ++g->data->event_@;
}
})",
};

// A clip's own thread, around its step.
inline constexpr std::string_view kClipFrames[] = {
    R"(EXECUTION_GRAPH* g = t.graph;
if (t.endtime == -1) t.endtime = t.timelinestarttime + static_cast<i64>(@);
if (t.starttime == -1) t.starttime = t.timelinestarttime + static_cast<i64>(@);
if (t.fastforward) {
t.overridetime = static_cast<i64>(@);
#(t);
return 0;
}
if (t.nodestate == 0 && (g->aborting || t.spawntime > t.endtime)) {
*t.timeline_result = 0;
return 0;
}
const i64 r = *t.timeline_result;
if ((r == 0 || r == -1) && g->gametime < t.starttime) return g->gametime >= t.endtime ? 0 : -1;
if ((t.timeline_sentinel && *t.timeline_sentinel <= 0) || !(r == 0 || r == -1)) {
t.endtime = g->gametime;
if (g->gametime < t.starttime) return 0;
}
i64 ret = #(t);
if (t.endtime > 0 && g->gametime < t.endtime) ret = -1;
return ret;)",
};

}  // namespace echo::script
