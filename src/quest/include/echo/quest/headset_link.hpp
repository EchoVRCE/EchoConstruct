#pragma once
// A map on a Quest headset that has EVR-Runtime, and off it again. The game's own data is never written: the pack goes into
// the runtime's folder (/sdcard/Android/media/<app>/files/EVR), as if the runtime had downloaded it.
//
// What is ours there: a line for our pack in cdn/cdn.json, its folder in cdn/packs/, "cdn_manifest" in config.json (so that
// the runtime doesn't clean the pack away), and a <file>.echoconstruct beside each of the two files with what it held before.
// The list in cdn.json goes in last and out first, so an interrupted copy leaves the original game.
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/quest/quest_content_pack.hpp>
#include <echo/scripting/toolchain_install.hpp>

namespace echo::quest {

inline constexpr std::string_view kRuntimePage = "https://github.com/echo-vrce/EVR-Runtime";

struct AdbResult {
    bool        started{};
    bool        timed_out{};
    int         exit_code{-1};
    std::string output;   // stdout and stderr
    bool        ok() const { return started && !timed_out && exit_code == 0; }
};

// Google's adb: every command for the headset goes through here, so the tests drive a stand-in.
class Adb {
public:
    virtual ~Adb() = default;
    virtual AdbResult run(std::span<const std::string> arguments, std::chrono::milliseconds timeout) = 0;
};
// Runs `exe` hidden. Setting *cancel ends the command that is running.
std::unique_ptr<Adb> make_adb(std::filesystem::path exe, const std::atomic<bool>* cancel);

// The chosen adb.exe, EchoConstruct's own copy, PATH, the Android SDK, Unity's, SideQuest's or Meta's; empty when none.
std::filesystem::path find_adb();
Status                save_chosen_adb(const std::filesystem::path& exe);
// Google's platform tools into EchoConstruct's app data folder. Call only after the user accepted Google's terms.
Status install_headset_tools(script::InstallProgress&, const script::AndroidToolsSeams& = {});

struct HeadsetProgress {
    std::atomic<int>  step{}, steps{};
    std::atomic<bool> cancel{};
    void              say(std::string text);
    std::string       said() const;

private:
    mutable std::mutex mutex_;
    std::string        text_;
};

// Whether `game_data` (a copy of the headset's game data) still is what the headset holds under any old pack of ours.
Result<bool> game_data_matches(Adb&, const std::filesystem::path& game_data);
// Copies the headset's own game data into a new dated folder under `root` and returns it. A pack an earlier EchoConstruct
// put into the game's data is left out. The combat pack comes along (copy_combat_pack); its notes are the result's Info lines.
Result<std::filesystem::path> copy_game_data(Adb&, const std::filesystem::path& root, HeadsetProgress&);
// Copies the combat pack EVR-Runtime uses on the headset to `root`/combat (combat_layer.hpp), each file checked against its
// pack.json, and lists it in `root`/combat-contents.txt. Nothing is copied when that pack is there already. Returns Info notes
// that say why there is no new copy; an earlier copy then stays.
std::vector<Diagnostic> copy_combat_pack(Adb&, const std::filesystem::path& root, HeadsetProgress&);

// Puts a content pack (quest_content_pack.hpp) on, in place of one of ours that is there. Refuses, changing nothing:
// QUEST.HEADSET.NO_RUNTIME, .RUNTIME_OFF (switched off or too old), .UPDATED (the pack was made from another version of the
// game), .FULL and .RUNNING. An Info diagnostic says when the runtime had switched the earlier map off.
// The player's config.json and cdn.json are first copied to `pc_copies`/<headset>; .PC_FULL or .PC_WRITE when they can't be.
Status put_on_headset(Adb&, const std::filesystem::path& zip, const std::filesystem::path& pc_copies, HeadsetProgress&);
// Takes our pack off, and one an earlier EchoConstruct put into the game's data. What the runtime or the player changed
// meanwhile stays; a file nobody changed gets its old bytes back. Then the copy in `pc_copies` goes.
Status take_off_headset(Adb&, const std::filesystem::path& pc_copies, HeadsetProgress&);
// In the editor's own data folder.
std::filesystem::path headset_copies_folder();

// EVR-Runtime's own lines of the headset's log.
Status save_headset_log(Adb&, const std::filesystem::path& file, HeadsetProgress&);

// The same steps for somebody without the editor: the text of the INSTALL.txt beside the zip.
std::string put_on_by_hand(const ContentPack&, const std::string& zip_sha256, const std::string& pack_json_sha256);

}  // namespace echo::quest
