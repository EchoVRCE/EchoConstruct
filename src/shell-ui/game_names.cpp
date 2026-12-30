#include <ui/game_names.hpp>

#include <ui/names.hpp>

#include <echo/quest/report.hpp>

namespace echo::ui {

namespace {

// The display_symbol rule for a table name, as a pure read: a name that reads as an id or as an "unnamed <kind> #n"
// handle is not shown.
bool reads_as_handle(std::string_view name) noexcept {
    const std::size_t mark = name.rfind(" #");
    return name.starts_with("unnamed ") && mark != std::string_view::npos && mark + 2 < name.size();
}

class GameNames final : public foundation::IdNameSource {
public:
    explicit GameNames(std::shared_ptr<const NameTable> names) noexcept : names_(std::move(names)) {}

    std::optional<std::string_view> find(u64 id) const noexcept override {
        if (!names_) return std::nullopt;
        const std::string_view name = names_->lookup(id);
        if (name.empty() || has_id_token(name) || reads_as_handle(name)) return std::nullopt;
        return name;
    }
    bool unconfirmed(u64 id) const noexcept override { return names_ && names_->unconfirmed(id); }

private:
    std::shared_ptr<const NameTable> names_;
};

}  // namespace

std::shared_ptr<const foundation::IdNameSource> game_name_source(std::shared_ptr<const NameTable> names) {
    return std::make_shared<const GameNames>(std::move(names));
}

}  // namespace echo::ui

namespace echo::foundation {

// Defined here, not in quest: this is the first layer that holds both the report and the main thread's namer, and
// every result boundary that calls it (PlayJob::poll) is shell-ui code.
void fill_names(quest::ConversionReport& report) {
    for (quest::ConversionEntry& entry : report.entries_) {
        // Grouped by the text a hole indexes, so an unknown field fills with field 0 in one pass (FWR-116 m-R2-1).
        std::vector<NameHole>& holes = entry.name_holes;
        while (!holes.empty()) {
            std::string& text  = name_hole_text(entry, holes.front().field);
            const auto   other = std::stable_partition(holes.begin(), holes.end(), [&](const NameHole& h) {
                return &name_hole_text(entry, h.field) == &text;
            });
            std::vector<NameHole> same_text(holes.begin(), other);
            holes.erase(holes.begin(), other);
            fill_names(text, same_text);
        }
    }
    fill_diagnostic_names(report.stops_);
}

}  // namespace echo::foundation
