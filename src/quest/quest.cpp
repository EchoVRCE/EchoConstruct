#include <echo/quest/emit.hpp>
#include <echo/quest/module.hpp>

#include <echo/assembler/module.hpp>
#include <echo/codecs/module.hpp>
#include <echo/distribution/module.hpp>
#include <echo/foundation/module.hpp>
#include <echo/platform/module.hpp>
#include <echo/scripting/module.hpp>

namespace echo::modules {

const char* quest() {
    (void)foundation();
    (void)platform();
    (void)codecs();
    (void)scripting();
    (void)assembler();
    (void)distribution();
    return "quest";
}

}  // namespace echo::modules

namespace echo::quest {

bool class_allowed(TypeClass c, Scope scope) noexcept {
    switch (c) {
        case TypeClass::E0: return false;
        case TypeClass::E1: return scope == Scope::D2;
        case TypeClass::L:
        case TypeClass::T:
        case TypeClass::S: return true;
    }
    return false;
}

std::string_view type_class_name(TypeClass c) noexcept {
    switch (c) {
        case TypeClass::E0: return "E0";
        case TypeClass::E1: return "E1";
        case TypeClass::L: return "L";
        case TypeClass::T: return "T";
        case TypeClass::S: return "S";
    }
    return "?";
}

}  // namespace echo::quest
