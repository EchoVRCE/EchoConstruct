#include <echo/shell-ui/module.hpp>

#include <echo/foundation/module.hpp>
#include <echo/spec-registry/module.hpp>
#include <echo/document-model/module.hpp>
#include <echo/codecs/module.hpp>
#include <echo/bakes/module.hpp>
#include <echo/scripting/module.hpp>
#include <echo/capture/module.hpp>
#include <echo/persistence/module.hpp>
#include <echo/importers/module.hpp>
#include <echo/assembler/module.hpp>
#include <echo/renderer/module.hpp>
#include <echo/distribution/module.hpp>

#include <ui/shell_panel.hpp>

namespace echo::modules {

const char* shell_ui() {
    (void)foundation();
    (void)spec_registry();
    (void)document_model();
    (void)codecs();
    (void)bakes();
    (void)scripting();
    (void)capture();
    (void)persistence();
    (void)importers();
    (void)assembler();
    (void)renderer();
    (void)distribution();
    (void)sizeof(ui::ShellPanel);
    return "shell-ui";
}

}  // namespace echo::modules
