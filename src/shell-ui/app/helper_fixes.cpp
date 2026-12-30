// Fix helper.remove_wire (HELPER_CLASS_DESIGN 4.4) by registration, so Problems, the Play/Export gate, the graph panel
// and the agent's validate.fix all remove a wire that a helper row's turned member left, in one click and one undo step.
#include <memory>
#include <string>
#include <vector>

#include <echo/persistence/project.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/helper_classes.hpp>
#include <ui/controller.hpp>
#include <ui/fix_registry.hpp>
#include <ui/script_export.hpp>
#include <ui/session.hpp>

namespace echo::ui {
namespace {

Status refuse(std::string text) { return Status(std::vector{Diagnostic{Severity::Blocking, "PRE.FIX.HELPER_WIRE", std::move(text), {}, {}}}); }

Status remove_helper_wire(EditorController& c, const PreflightFinding& f) {
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    const std::shared_ptr<const script::AuthoredGraph> before = store ? store->get(f.graph) : nullptr;
    if (before == nullptr) return refuse("There is no graph '" + f.graph + "' to remove the wire from.");
    std::string why;
    const script::NodeCatalog* catalog = script_catalog(&why);
    if (catalog == nullptr) return refuse("The wire cannot be removed here: " + why);
    script::Edit edit = script::remove_helper_port_output_wire(*before, *catalog, {f.node, f.code, f.message});
    if (!edit.graph) return refuse(edit.refusal);
    std::erase_if(edit.graph->reroutes, [&](const script::GraphReroute& r) { return !script::reroute_wire_exists(*edit.graph, r); });
    const std::string label = "Remove wire in " + f.graph;
    persist::AuthoredCommand authored{
        std::make_unique<script::GraphEditCommand>(store, f.graph, before, std::make_shared<const script::AuthoredGraph>(std::move(*edit.graph)), label),
        persist::JournaledCommand{std::string(kGraphEditKind), {}}};
    return c.submit_command(std::move(authored), label);
}

const FixHandlerRegistration kRemoveHelperWire{PreflightFix::HelperRemoveWire, remove_helper_wire};
const KnownFixRegistration   kHelperPortOutput{script::kHelperPortOutputCode, PreflightFix::HelperRemoveWire, "Remove this wire"};
const KnownFixRegistration   kHelperPortInput{script::kHelperPortInputCode, PreflightFix::HelperRemoveWire, "Remove this wire"};

}  // namespace
}  // namespace echo::ui
