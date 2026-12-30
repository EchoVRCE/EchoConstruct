#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

// Must-fail switches: a harness turns lift kinds off for one run (mod_load --lift-off), so a kind's
// must-fail needs no rebuild. The product never turns one off.
// A name is a flow recognizer kind (FUNCALL, VARWRITE_STRING, ...) or one of lift_switch_names().

// Sets the kinds that are off. Returns the names that match no switch; nothing changes unless every
// name matches. Call it before any lift runs: the set is read without a lock.
std::vector<std::string> set_lift_kinds_off(const std::vector<std::string>& kinds);

// True when `kind` is off. Each true answer counts one skipped site.
bool lift_kind_off(std::string_view kind);

// "<kind> <sites>" per off kind, one per line; empty when none is off.
std::string lift_off_report();

// The switches that are not recognizer kinds, each guarding one lift or import rule.
std::vector<std::string_view> lift_switch_names();

}  // namespace echo::script
