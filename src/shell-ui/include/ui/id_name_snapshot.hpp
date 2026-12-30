#pragma once
// Main thread only (asserts expect_naming_thread), but for document_ids.

#include <chrono>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <echo/foundation/id_name.hpp>

#include <echo_contracts.hpp>

namespace echo::model { struct Document; }

namespace echo::ui {

class NameTable;

// Names every id the document references (actors, resources and their stock refs) plus `extra`, through
// display_symbol, into a sorted flat vector. One-off per job launch, never per edit or frame.
std::shared_ptr<const foundation::IdNameSource> snapshot_id_names(const model::Document&, const NameTable&,
                                                                  std::span<const u64> extra = {});
// The same snapshot in two parts, for a job that may not hold a frame: the ids to name, sorted (on any thread), and
// their names, for as long as `until` allows a call. next() is null until all are named.
std::vector<u64> document_ids(const model::Document&);
class IdNameSteps {
public:
    explicit IdNameSteps(std::vector<u64> ids);
    std::shared_ptr<const foundation::IdNameSource> next(const model::Document&, const NameTable&,
                                                         std::chrono::steady_clock::time_point until);

private:
    std::vector<u64>                         ids_;
    std::vector<std::pair<u64, std::string>> rows_;
};
// The IdNamer the app installs: display_symbol, then the kind-aware unnamed form.
std::string app_id_name(u64 id, foundation::IdKind kind);

}  // namespace echo::ui
