// `--interpret <checker library>`: a script's generated text exported as a program, checked, and run by the player's host
// (loader/script-host) in the place of the DLL built from the same text.
#pragma once

#include <windows.h>

#include <string>

namespace interpreted {

bool use(const std::wstring& checker);
bool in_use();

// The script the functions below serve from now on. Empty, or why there is none. `on_send` sees each event the script sends.
std::string open(const std::string& cpp, void (*on_send)(const void* event));

// A handle to give back with FreeLibrary, as a script's DLL has one.
HMODULE module();
void    setup(void* bindings);
// What a script's DLL has under this name: a step's body, a clip's entry, next_node. Null: the script has no such step.
void*   symbol(const std::string& name);

// Which expression type a question with these inputs is of.
const void* asked_type(const void* inputs);
// Exits taken at least once since open(), of all, as "used/all".
std::string exits_used();

// The harness cuts a call off by an exception, which leaves the host's own counts as they were.
void forget_cut_call();
// The parameters of a thread's call, which a compiled script keeps in the step buffer from byte 16 on.
void take_arguments(void* thread, const unsigned char* step_buffer);
void show_arguments(void* thread, unsigned char* step_buffer);

}  // namespace interpreted
