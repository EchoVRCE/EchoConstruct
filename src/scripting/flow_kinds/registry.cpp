#include "recognizer.hpp"

#include "../step_exec.hpp"

namespace echo::script::flow {
namespace {

// A kind that also claims steps it cannot fill in: those are read by what they do.
template <RecognizeFn recognize>
bool or_by_effects(const BodyCtx& body, FlowNodeRow& out) {
    if (!recognize(body, out)) return false;
    complete_by_effects(body, out);
    return true;
}

// The first recognizer that claims a body names its kind, so a shape that another kind's shape also
// matches goes first. One line per kind; a null entry is a kind nobody recognizes yet.
constexpr Recognizer kRecognizers[] = {
    {"STUB", recognize_stub},
    {"NODEFN", recognize_nodefn},
    {"TOGGLE", recognize_toggle},
    {"LIMIT", recognize_limit},
    {"SHUFFLE", recognize_shuffle},
    {"WAIT_EVENT", recognize_wait_event},
    {"JOIN", recognize_join},
    {"VARWRITE_DELEGATE", recognize_varwrite_delegate},
    {"FORK", recognize_fork},
    {"REPEAT", recognize_repeat},
    {"SPAWN_WAIT", recognize_spawn_wait},
    {"COND_VAR", recognize_cond_var},
    {"RANDOM_BRANCH", recognize_random_branch},
    {"COND_EXPR", recognize_cond_expr},
    {"WAIT_UNTIL", recognize_wait_until},
    {"SWITCH_VAR", recognize_switch_var},
    {"SWITCH_EXPR", recognize_switch_expr},
    {"WHILE", recognize_while},
    {"FORLOOP", recognize_forloop},
    {"FUNCALL", recognize_funcall},
    {"SET_BY_NAME", recognize_set_by_name},
    {"FUNCTION_OUTPUT", or_by_effects<recognize_function_output>},
    {"EVENT_SEND_INLINED", recognize_event_send_inlined},
    {"COND_VAR_CMP", or_by_effects<recognize_cond_var_cmp>},
    {"EVENT_SEND", recognize_event_send},
    {"EVENT_SEND_RAW", nullptr},
    {"BIND_CALL", or_by_effects<recognize_bind_call>},
    {"BIND_INLINED", recognize_bind_inlined},
    {"VARWRITE_DI", recognize_varwrite_di},
    {"SPAWN", recognize_spawn},
    {"VARWRITE_STRING", recognize_varwrite_string},
    {"TIMED", recognize_timed},
    {"VARWRITE", recognize_varwrite},
    {"EXPR_DEP", or_by_effects<recognize_expr_dep>},
    {"EXPR_DEP", recognize_step_effects},   // the accessor inlined
};

}  // namespace

std::span<const Recognizer> recognizers() { return kRecognizers; }

}  // namespace echo::script::flow
