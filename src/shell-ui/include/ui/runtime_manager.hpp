#pragma once
// EVR-Runtime in the player's game folder, for the pages and the assistant: what is there, in plain words, and install,
// repair and remove on one worker thread. Every change waits for the user's yes to a question that says what it does.
#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <echo/evr/evr_runtime.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::ui {

inline constexpr const char* kRuntimeSite = "https://github.com/echo-vrce/EVR-Runtime";
inline constexpr const char* kRuntimeReleases = "https://github.com/echo-vrce/EVR-Runtime/releases";
inline constexpr const char* kNevrSite = "https://github.com/EchoTools/nevr-runtime";

enum class RuntimeAction : u8 { Install, Repair, Remove, PutBack };   // PutBack undoes a remove, or a change that was cut short

struct RuntimeNow {
    // Preparing asks GitHub for the release. Asking waits for the user's yes.
    enum class Step : u8 { Looking, Idle, Preparing, Asking, Working };
    Step                       step{Step::Looking};
    evr::Installed             installed;
    bool                       older_loader{};  // has_older_map_loader(installed)
    bool                       interrupted{};   // a change was cut short, by a crash for example
    bool                       removed{};       // taken out since the editor started: it can be put back
    std::vector<std::filesystem::path> old_maps;   // in nEVR's maps folder and not in this runtime's
    RuntimeAction              action{};
    bool                       by_assistant{};
    std::optional<evr::Release> release;
    evr::InstallPlan           plan;
    std::string                said;     // how the last action ended
    bool                       failed{};
    u64                        done_bytes{}, total_bytes{};
};

inline constexpr const char* kOwnBuildText = "This EVR-Runtime isn't an official release. EchoConstruct can't check who made it.";

std::string                  runtime_line(const evr::Installed&);     // "EVR-Runtime 1.0.1 is installed."
std::optional<RuntimeAction> runtime_offer(const RuntimeNow&);        // the one step that helps now
// The official release can take the place of what is installed: an own build, or a loader too old for maps with scripts.
bool                         offers_official(const RuntimeNow&);
// The version that the next start of the game uses can't load maps with scripts, by what its map loader reports.
bool                         has_older_map_loader(const evr::Installed&);
const char*                  runtime_action_name(RuntimeAction);      // "Install"
const char*                  runtime_action_text(RuntimeAction);      // what it changes, in one or two short sentences
std::string                  runtime_question(const RuntimeNow&);     // what a yes stands for: with sizes and folders
std::string                  runtime_problem(const evr::Problem&);    // why something was not done

class RuntimeManager {
public:
    RuntimeManager() = default;
    RuntimeManager(const RuntimeManager&) = delete;
    RuntimeManager& operator=(const RuntimeManager&) = delete;
    ~RuntimeManager();

    void set_seams(evr::Seams);   // for tests
    // `every_file` also compares the contents (about 30 MB). Nothing happens while a change runs.
    void       look(const std::filesystem::path& bin, bool every_file = false);
    RuntimeNow now() const;
    bool       busy() const { return busy_; }
    // Prepares the question. Refused, with the reason, while something runs or when there is nothing to do.
    Status prepare(RuntimeAction, bool by_assistant);
    void   answer(bool yes);
    void   stop();   // a download that runs
    void   shutdown();   // stops a download, waits for a change to the game folder; the app calls it before exit()
    void   copy_old_maps();

private:
    void start(std::function<void()> work);
    void read_folder(const std::filesystem::path& bin, bool every_file);
    void run(RuntimeAction, const std::optional<evr::Release>&);

    mutable std::mutex mutex_;
    RuntimeNow         now_;
    evr::Seams         seams_;
    evr::Progress      progress_;
    std::atomic<bool>  busy_{false};
    std::thread        worker_;
};

RuntimeManager& runtime_manager();

}  // namespace echo::ui
