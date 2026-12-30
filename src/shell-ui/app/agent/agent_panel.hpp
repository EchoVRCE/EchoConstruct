#pragma once

#include "bridge.hpp"
#include "framed_view.hpp"

namespace echo::shell {
struct Shell;
}

namespace echo::agent {

// Every frame while the agent server runs: a card per awaiting Play/Export request, with Approve and Deny.
void draw_agent_approvals(shell::Shell&, ApprovalQueue&);
// The same in the new layout, where each request is one question (shell_layout.hpp's ask), oldest first.
void ask_agent_approvals(shell::Shell&, ApprovalQueue&);
// Every frame: shows the question a command left for the user (ui/assistant_ask.hpp) and runs it after a yes.
void ask_assistant_question(shell::Shell&);
// The Assistant window and Settings > Assistant: the recent agent batches, newest first.
void draw_agent_activity(const Bridge&, float height);
// Every frame: after a view.frame, "The assistant framed: Door A" with Back (the view before) and Dismiss.
void draw_framed_view_chip(ui::EditorController&);

}  // namespace echo::agent
