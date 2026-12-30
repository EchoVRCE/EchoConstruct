#pragma once

#include <chrono>

namespace echo::shell {

struct Shell;

// The built-in agent server (MCP_DESIGN 15.2). Off by default and never remembered on: while it is off no thread,
// socket or allocation exists, and the per-frame pump is one pointer test.
// What the ops of ec_edit read from the editor. Set at the start, whether or not the server runs: starting maps, own
// scripts and replacing go through the same ops. It opens nothing.
void install_agent_services(Shell&);
void pump_agent_server();                   // once per frame, on the main thread
// Between frames, on the main thread: waits until `frame` is signalled (consuming it) or `until` passes, running the
// agent's queued find-owned items meanwhile; the next pump then keeps to its bookkeeping. `frame` may be null (bake
// pacing). Returns whether `frame` was taken.
bool wait_frame_running_agent_items(void* frame, std::chrono::steady_clock::time_point until);
void draw_agent_server_setting(Shell& s);   // Settings > Agents
void draw_agent_windows(Shell& s);          // every frame: the agent's Play/Export approval card
void stop_agent_server();                   // at shutdown, before the shell goes
bool agent_server_running();
bool assistant_connected();                 // a cached value, cheap enough for every frame

}  // namespace echo::shell
