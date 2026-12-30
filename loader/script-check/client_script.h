/* A script program after the checker has accepted it: what the checker (Rust, loader/script-check) hands to the host
 * (C++, loader/script-host). The file itself: docs/formats/client_script.md, whose names this header uses.
 *
 * The same for x64 and ARM64 with 64-bit pointers: fixed widths, no bool, no enum in a struct, no function pointer. Every
 * index here is inside its list and every value has the type its use needs: the host doesn't look again. The program owns
 * all memory; nothing in it changes or moves until client_script_close. */
#ifndef ECHO_CLIENT_SCRIPT_H
#define ECHO_CLIENT_SCRIPT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CLIENT_SCRIPT_INTERFACE 2u
#define CLIENT_SCRIPT_WHOLE 0xffu
#define CLIENT_SCRIPT_NO_STEP 0xffffu

/* X(identifier, name, type of the value it makes, operands, where it may stand). The number is the place in the list. */
/* ops */
#define CLIENT_SCRIPT_OPS(X) \
    X(CONST_F, "const.f", 'f', "i", '*') \
    X(CONST_I, "const.i", 'i', "i", '*') \
    X(CONST_B, "const.b", 'b', "B", '*') \
    X(CONST_Q, "const.q", 'q', "h", '*') \
    X(CONST_S, "const.s", 's', "t", '*') \
    X(CONST_A, "const.a", 'a', "h", '*') \
    X(VAR, "var", '?', "V", '*') \
    X(VAR_PART, "var.part", '?', "Vp", '*') \
    X(PARAM, "param", '?', "FA", '*') \
    X(PARAM_PART, "param.part", '?', "FAp", '*') \
    X(GAME_TIME, "game.time", 'q', "", '*') \
    X(GAME_DELTA, "game.delta", 'q', "", '*') \
    X(GAME_SEED, "game.seed", 'i', "", '*') \
    X(GAME_CLOSING, "game.closing", 'b', "", '*') \
    X(THREAD_START, "thread.start", 'q', "", '*') \
    X(THREAD_SPAWN, "thread.spawn", 'q', "", '*') \
    X(THREAD_TIMELINE, "thread.timeline", 'q', "", '*') \
    X(THREAD_END, "thread.end", 'q', "", '*') \
    X(THREAD_ACTOR, "thread.actor", 'q', "", '*') \
    X(THREAD_LOOP, "thread.loop", 'i', "", '*') \
    X(F_ADD, "f.add", 'f', "vv", '*') \
    X(F_SUB, "f.sub", 'f', "vv", '*') \
    X(F_MUL, "f.mul", 'f', "vv", '*') \
    X(F_DIV, "f.div", 'f', "vv", '*') \
    X(F_DIVZ, "f.divz", 'f', "vv", '*') \
    X(F_ROUND, "f.round", 'f', "vv", '*') \
    X(F_POWI, "f.powi", 'f', "vv", '*') \
    X(F_LERP, "f.lerp", 'f', "vvv", '*') \
    X(F_SIN, "f.sin", 'f', "v", '*') \
    X(F_INVSQRT, "f.invsqrt", 'f', "v", '*') \
    X(F_ACOS, "f.acos", 'f', "v", '*') \
    X(F_ATAN, "f.atan", 'f', "v", '*') \
    X(F_MIN, "f.min", 'f', "vv", '*') \
    X(F_MAX, "f.max", 'f', "vv", '*') \
    X(F_ABS, "f.abs", 'f', "v", '*') \
    X(F_NEG, "f.neg", 'f', "v", '*') \
    X(F_GT, "f.gt", 'b', "vv", '*') \
    X(F_GE, "f.ge", 'b', "vv", '*') \
    X(F_NE, "f.ne", 'b', "vv", '*') \
    X(F_UNORDERED, "f.unordered", 'b', "vv", '*') \
    X(F_EQ_UNORDERED, "f.eq_unordered", 'b', "vv", '*') \
    X(NOT, "not", 'b', "v", '*') \
    X(SELECT, "select", '?', "vvv", '*') \
    X(B_TO_I, "b.to_i", 'i', "v", '*') \
    X(I_ADD, "i.add", 'i', "vv", '*') \
    X(I_SUB, "i.sub", 'i', "vv", '*') \
    X(I_MUL, "i.mul", 'i', "vv", '*') \
    X(I_AND, "i.and", 'i', "vv", '*') \
    X(I_OR, "i.or", 'i', "vv", '*') \
    X(I_XOR, "i.xor", 'i', "vv", '*') \
    X(I_SHL, "i.shl", 'i', "vv", '*') \
    X(I_SHR, "i.shr", 'i', "vv", '*') \
    X(I_SAR, "i.sar", 'i', "vv", '*') \
    X(I_MULHI, "i.mulhi", 'i', "vv", '*') \
    X(I_DIV, "i.div", 'i', "vv", '*') \
    X(I_REM, "i.rem", 'i', "vv", '*') \
    X(I_EQ, "i.eq", 'b', "vv", '*') \
    X(I_NE, "i.ne", 'b', "vv", '*') \
    X(I_UGT, "i.ugt", 'b', "vv", '*') \
    X(I_UGE, "i.uge", 'b', "vv", '*') \
    X(I_ULT, "i.ult", 'b', "vv", '*') \
    X(I_ULE, "i.ule", 'b', "vv", '*') \
    X(I_GT, "i.gt", 'b', "vv", '*') \
    X(I_GE, "i.ge", 'b', "vv", '*') \
    X(I_LT, "i.lt", 'b', "vv", '*') \
    X(I_LE, "i.le", 'b', "vv", '*') \
    X(I_TO_F, "i.to_f", 'f', "v", '*') \
    X(U_TO_F, "u.to_f", 'f', "v", '*') \
    X(F_TO_I, "f.to_i", 'i', "v", '*') \
    X(Q_TO_F, "q.to_f", 'f', "v", '*') \
    X(Q_LOW, "q.low", 'i', "v", '*') \
    X(Q_SUB, "q.sub", 'q', "vv", '*') \
    X(Q_EQ, "q.eq", 'b', "vv", '*') \
    X(Q_NE, "q.ne", 'b', "vv", '*') \
    X(A_SPACE, "a.space", 'q', "v", '*') \
    X(A_INDEX, "a.index", 'i', "v", '*') \
    X(A_INDEX_HIGH, "a.index_high", 'i', "v", '*') \
    X(A_GENERATION, "a.generation", 'i', "v", '*') \
    X(A_NAME, "a.name", 'q', "v", '*') \
    X(A_JOIN, "a.join", 'a', "vvvv", '*') \
    X(A_NAMED, "a.named", 'a', "v", '*') \
    X(S_FIRST, "s.first", 'i', "v", '*') \
    X(S_JOIN, "s.join", 's', "vv", '*') \
    X(S_COMPARE, "s.compare", 'i', "vv", '*') \
    X(S_COMPARE_NOCASE, "s.compare_nocase", 'i', "vv", '*') \
    X(S_LENGTH, "s.length", 'i', "v", '*') \
    X(S_PART, "s.part", 's', "vvv", '*') \
    X(S_UPPER, "s.upper", 's', "v", '*') \
    X(VEC2, "vec2", '2', "vv", '*') \
    X(VEC3, "vec3", '3', "vvv", '*') \
    X(VEC4, "vec4", '4', "vvvv", '*') \
    X(ASSET, "asset", 'e', "vvvv", '*') \
    X(LANE, "lane", '?', "vp", '*') \
    X(ASK, "ask", 'k', "E", 'v') \
    X(IN, "in", '-', "knpv", 'v') \
    X(IN_BYTES, "in.bytes", '-', "knpb", 'v') \
    X(IN_TEXT, "in.text", '-', "knt", 'v') \
    X(ASK_RUN, "ask.run", '-', "k", 'v') \
    X(OUT, "out", '?', "kn", 'v') \
    X(RET, "ret", '-', "v", 'v') \
    X(TRACE_ARG, "trace.arg", '-', "v", '*') \
    X(TRACE, "trace", '-', "Bt", '*') \
    X(VALUE, "value", '?', "C", 's') \
    X(CURVE, "curve", 'f', "U", 's') \
    X(DELAY, "delay", '-', "", 's') \
    X(NEW, "new", '-', "T", 's') \
    X(SET, "set", '-', "npv", 's') \
    X(SET_BYTES, "set.bytes", '-', "npb", 's') \
    X(SET_TEXT, "set.text", '-', "nt", 's') \
    X(SET_TEXT_VALUE, "set.text_value", '-', "nv", 's') \
    X(RUN, "run", '-', "", 's') \
    X(RUN_CLIP, "run.clip", '-', "", 's') \
    X(STORE, "store", '-', "Vpv", 's') \
    X(STORE_BYTES, "store.bytes", '-', "Vpb", 's') \
    X(STORE_PARAM, "store.param", '-', "FApv", 's') \
    X(STORE_NAME, "store.name", '-', "Vv", 's') \
    X(FLAG_BY_NAME, "flag.by_name", '-', "vB", 's') \
    X(WATCH, "watch", '-', "Wb", 's') \
    X(LEAVE, "leave", '-', "P", 's') \
    X(LEAVE_PAST, "leave.past", '-', "P", 's') \
    X(LEAVE_ENDING, "leave.ending", '-', "P", 's') \
    X(PICK, "pick", '-', "vPP", 's') \
    X(HOLD_UNTIL, "hold_until", '-', "vP", 's') \
    X(WAIT_EVENT, "wait.event", '-', "", 's') \
    X(CASE, "case", '-', "hP", 's') \
    X(SWITCH, "switch", '-', "vPP", 's') \
    X(RANDOM, "random", '-', "i", 's') \
    X(TOGGLE, "toggle", '-', "", 's') \
    X(LIMIT, "limit", '-', "i", 's') \
    X(SHUFFLE, "shuffle", '-', "iB", 's') \
    X(JOIN, "join", '-', "i", 's') \
    X(FORK, "fork", '-', "P", 's') \
    X(WHILE, "while", '-', "", 's') \
    X(WHILE_IF, "while.if", '-', "v", 's') \
    X(FOR, "for", '-', "v", 's') \
    X(REPEAT_BEGIN, "repeat.begin", '-', "", 's') \
    X(REPEAT, "repeat", '-', "v", 's') \
    X(REPEAT_EVER, "repeat.ever", '-', "", 's') \
    X(SPAWN, "spawn", '-', "ShB", 's') \
    X(SPAWN_RUN, "spawn.run", '-', "", 's') \
    X(SEND, "send", '-', "vvvh", 's') \
    X(SEND_ONE, "send.one", '-', "Lvvvh", 's') \
    X(CALL, "call", '-', "F", 's') \
    X(ARG, "arg", '-', "Apv", 's') \
    X(CALL_RUN, "call.run", '-', "", 's') \
    X(RESULT, "result", '?', "FAp", 's') \
    X(XCALL, "xcall", '-', "hvvBB", 's') \
    X(XARG, "xarg", '-', "hv", 's') \
    X(XCALL_RUN, "xcall.run", '-', "", 's') \
    X(XRESULT, "xresult", '-', "hV", 's') \
    X(MISSING, "missing", '-', "", 's')
/* end of ops */

enum client_script_op {
#define CLIENT_SCRIPT_OP(id, name, result, operands, where) CLIENT_SCRIPT_OP_##id,
    CLIENT_SCRIPT_OPS(CLIENT_SCRIPT_OP)
#undef CLIENT_SCRIPT_OP
    CLIENT_SCRIPT_OP_COUNT
};

typedef struct { const uint8_t* at; uint32_t size; uint32_t unused; } client_script_bytes;   /* a text has a 0 after `size` bytes */

typedef struct {
    uint8_t  op;
    uint8_t  type;    /* of the value it makes: 'f' 'i' 'b' 'q' 's' 'a' '2' '3' '4' 'e'; 0: none */
    uint16_t count;   /* of operands */
    uint32_t first;   /* in `operands`; a `b` operand is one number, its place in `bytes`; the `n` of set.., in.. and out is
                         the place in the ports of its type */
} client_script_instruction;

typedef struct { uint32_t first, count; } client_script_range;

/* What the step list demands of an input whose value is worked out; the checker has seen the fixed ones. The host looks at the
 * filled input when the step or the question runs. When it fails, that isn't run: the step leaves by 0, the outputs are zeros,
 * one line in the log.
 *   1 whole number, low..high (signed)   2 every real finite            3 a player: outside low..high it becomes -1 and goes on
 *   4 a vector with a length             5 real, low..high (not NaN)    6 whole number, low or high
 *   7 a text of at most `high` bytes: a longer one isn't cut, it ends the script
 *   8 whole number from 0 to below what an expression answers. The 64 bits of `low` are that expression's type hash, not a
 *     number; it has no inputs, and its answer is one 32-bit whole number at the start of the output
 *   9 a link: `https://`, a host name with or without a port, and only the characters of RFC 3986 without the single quote;
 *     a % only before two hex digits
 *  10 whole number from 0 to the length of the list the step's inputs `actor` and `component` name, at that moment */
typedef struct { double low, high; uint8_t what, unused[7]; } client_script_guard;
typedef struct {
    uint64_t name;
    client_script_range guards;    /* in `guards` */
    uint32_t text;                 /* the name for the game, in `bytes` */
    uint8_t  type, size, output;   /* types as in client_script_input; size in bytes */
    uint8_t  present;              /* 0: this platform's game doesn't know it; don't ask for it, what is set goes nowhere */
} client_script_port;
typedef struct {
    uint64_t hash;
    client_script_range ports;     /* in `ports`, every input of the type, set or not */
    uint32_t flags;                /* 1: makes or searches something; 2: reaches other scripts */
    uint32_t per_frame, per_script;   /* how often it may run, 0: no limit; above it as when a guard fails */
    uint32_t unused;
} client_script_step_type;
typedef struct {
    uint64_t hash;
    client_script_range inputs;    /* in `inputs`, the slots the game asks through */
    client_script_range ports;     /* in `ports`: the inputs in the same order, then the outputs */
    uint32_t flags, per_frame, per_script, unused;
} client_script_expression_type;
typedef struct { uint64_t name; uint8_t type, width, unused[6]; } client_script_input;                      /* type 0 int, 1 real, 2 symbol, 3 sound symbol, 4 flag, 5 text pointer, 6 text, 7 object; width 1..64 bytes */
typedef struct { uint64_t type; client_script_range names; } client_script_name_list;                       /* in `names` */
typedef struct { uint64_t name, id; uint8_t kind, has_id; uint16_t unused; uint32_t initial; } client_script_variable;   /* initial: in `bytes`, or ~0 */
typedef struct { uint64_t name; uint8_t kind, actor_name; uint16_t unused; uint32_t unused2; } client_script_param;
typedef struct {
    client_script_range names;     /* in `function_names`: its own first */
    client_script_range params;    /* in `params` */
    uint32_t display;              /* in `bytes` */
    uint32_t running, full_running;
    uint32_t start, full_start;    /* steps, or CLIENT_SCRIPT_NO_STEP */
    uint32_t unused;
} client_script_function;
typedef struct { uint32_t fps, start, end; client_script_range keys; } client_script_curve;                 /* bits of floats; in `curve_keys` */
/* value_bytes: the values its code makes, each rounded up to 8 bytes */
typedef struct { client_script_range code; uint32_t value_count, value_bytes; uint8_t type, unused[3]; } client_script_value;   /* in `instructions` */
typedef struct { uint64_t id; client_script_range code, exits; uint32_t value_count, value_bytes; } client_script_step;         /* exits: in `exits`, by pin */
typedef struct { uint64_t pin; uint32_t to, unused; } client_script_exit;
typedef struct { int64_t start_us, end_us, length_us; uint32_t step, unused; } client_script_clip;
typedef struct { uint64_t checkpoint; uint32_t step; uint8_t when, unused[3]; } client_script_entry;        /* when: 0 initialize, 1 autorun, 2 run, 3 checkpoint */
typedef struct { uint64_t of; uint8_t kind, unused[7]; } client_script_condition;                           /* kind: 0 any, 1 constant, 2 variable, 3 value */
typedef struct {
    uint64_t event;
    uint32_t limit, step;
    uint8_t  direct, once, unused[6];   /* once: a thread that ends makes no room for another */
    client_script_condition actor, component, gate;
} client_script_listener;
typedef struct { uint64_t event; uint32_t step, unused; client_script_condition actor; } client_script_wait;
typedef struct { uint32_t variable, step, limit; uint8_t from_outside, unused[3]; } client_script_watch;
typedef struct { uint64_t group, key; uint32_t index; uint8_t of, in, unused[2]; } client_script_saved;     /* of: 0 nothing, 1 listener, 2 watch; in: 0 events, 1 event groups, 2 variable groups */

typedef struct {
    uint32_t interface_version;   /* CLIENT_SCRIPT_INTERFACE */
    uint32_t threads, thread_data;
    uint32_t step_type_count, expression_type_count, input_count, bytes_count, text_count, name_list_count, name_count, variable_count,
             function_count, function_name_count, param_count, curve_count, curve_key_count, value_count, step_count, exit_count, clip_count,
             entry_count, listener_count, wait_count, watch_count, saved_count, instruction_count, operand_count,
             port_count, guard_count;
    const client_script_step_type*       step_types;
    const client_script_expression_type* expression_types;
    const client_script_input*           inputs;
    const client_script_bytes*           bytes;
    const uint32_t*                      texts;              /* the file's texts: places in `bytes` */
    const client_script_name_list*       name_lists;
    const uint32_t*                      names;              /* places in `bytes` */
    const client_script_variable*        variables;
    const client_script_function*        functions;
    const uint64_t*                      function_names;
    const client_script_param*           params;
    const client_script_curve*           curves;
    const uint32_t*                      curve_keys;
    const client_script_value*           values;
    const client_script_step*            steps;
    const client_script_exit*            exits;
    const client_script_clip*            clips;
    const client_script_entry*           entries;
    const client_script_listener*        listeners;
    const client_script_wait*            waits;
    const client_script_watch*           watches;
    const client_script_saved*           saved;
    const client_script_instruction*     instructions;
    const uint64_t*                      operands;
    const client_script_port*            ports;
    const client_script_guard*           guards;
    uint64_t memory;              /* bytes a running script needs at most (rule 27), without the game's step buffers */
} client_script_program;

typedef struct {
    uint32_t platform;      /* 0 PC, 1 Quest: which column of the step list counts */
    uint32_t unused;
    uint64_t script_memory_max, map_memory_left;   /* bytes; the smaller one counts */
} client_script_limits;

/* Never lets a panic out. On a refusal it gives 0 and writes one sentence, ending in 0, into `why`. `bytes` is not kept. */
const client_script_program* client_script_open(const uint8_t* bytes, uint64_t size, const client_script_limits* limits, char* why, uint32_t why_size);
void client_script_close(const client_script_program* program);   /* 0 is allowed */

#ifdef __cplusplus
}
#endif
#endif
