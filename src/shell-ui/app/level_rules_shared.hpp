#pragma once
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/document-model/gameplay.hpp>
#include <ui/content_stamp.hpp>
#include <ui/inherited_list.hpp>
#include <ui/level_layers.hpp>

#include "shell.hpp"

// level_rules_panel.cpp: the state and text helpers the Level & Rules sections share.
namespace echo::shell::level_rules {

struct RulesUi {
    model::gameplay::Gameplay pieces;
    std::optional<ui::ContentStamp> pieces_of;   // what `pieces` was read from
    u64          nav_revision{~0ull};   // bots_lack_navigation's layout check: reads where objects stand
    std::size_t  nav_deltas{~std::size_t{0}};
    std::size_t  nav_resets{~std::size_t{0}};
    bool         layout_changed{};
    std::array<char, kfclvl::kMaxMapNameLength + 1> name{};
    std::array<char, 64> custom{};   // 63, the gametype limit
    bool                 custom_editing{};
    bool                 custom_open{};
    bool         name_editing{};
    std::string  name_error;
    std::optional<std::vector<ui::HostChoice>> hosts;   // read once, from Shell::levels
    std::string  host_error;
    ui::InheritedPanelState inherited;
};

RulesUi& rules_ui();
void     dim_text(const char* text);
void     row_label(const char* text, float label_w);
void     report_status(Shell& s, const Status& status);

}  // namespace echo::shell::level_rules
