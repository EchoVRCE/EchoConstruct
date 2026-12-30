#pragma once
// The Quest report a map maker reads: whether the map fits, what is missing or looks different on the headset and what to
// do about it, then what is normal. The Export window and the report file both show this page, so they cannot differ.
// Real names only; the complete list with its codes is quest::kQuestReportList.
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::quest {
class ConversionReport;
}

namespace echo::ui {

inline constexpr std::string_view kQuestReportFile = "quest_report.md";

// One named thing of a line. `target` is what its row in the window selects or changes.
struct QuestPageItem {
    enum class Target : u8 { None, Object, Script, Material, Picture };
    std::string text;
    Target      target{Target::None};
    u64         id{};   // an object's nodeid, or the asset
};

enum class QuestShelf : u8 { Missing, Different, Normal };
std::string_view quest_shelf_title(QuestShelf) noexcept;

struct QuestPageLine {
    QuestShelf                 shelf{};
    std::string                text;     // "6 sounds stay silent"
    std::string                advice;   // why, and what to do; empty when the text says it all
    std::vector<QuestPageItem> items;    // the ones with a real name
    std::size_t                count{};  // of everything the text counts, named or not
};

struct QuestFitLine {
    std::string text;
    bool        over{};
};

struct QuestReportPage {
    std::string                verdict;
    bool                       fits{};
    std::vector<std::string>   stops;   // why no Quest file was made
    std::vector<QuestFitLine>  fit;
    std::vector<QuestPageLine> lines;   // by shelf
};

// Main thread, after foundation::fill_names. `file_bytes` is the written Quest file's size, 0 when there is none.
QuestReportPage quest_report_page(const quest::ConversionReport&, u64 file_bytes);
// "Crate, Lamp, Door and 24 more"; empty when nothing has a name.
std::string     quest_page_names(const QuestPageLine&);
// The page as the report file.
std::string     quest_report_text(const QuestReportPage&, std::string_view map);

}  // namespace echo::ui
