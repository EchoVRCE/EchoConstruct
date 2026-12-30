#pragma once
// The app's producer context source (FW design 2.0 items 2 and 11): the one place the session facts a finding producer
// reads are gathered, and the seam's own "evidence" producer.
namespace echo::ui {
class EditorController;
struct ProducerContext;
}

namespace echo::shell {

struct Shell;

// Called by app_main at startup, before any panel or the agent validates, and again after GPU recovery; keeps the
// Shell* for the source. Row fw_seam_startup_context (--selftest-seam-context) checks the startup call.
void install_producer_context(Shell&);

// The same facts as ui::producer_context(), in one object that is refilled on every call: asking each frame costs no
// allocation. UI thread; valid until the next call.
const ui::ProducerContext& current_producer_context(const ui::EditorController&);

}  // namespace echo::shell
