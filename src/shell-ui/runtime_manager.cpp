#include <ui/runtime_manager.hpp>

#include <cstdio>
#include <cstdlib>
#include <utility>

#include <echo/distribution/game_maps.hpp>

namespace echo::ui {
namespace fs = std::filesystem;
namespace {

Status refusal(std::string why) { return Status({Diagnostic{Severity::Blocking, "RUNTIME.NOT_NOW", std::move(why), {}, {}}}); }

std::string megabytes(u64 bytes) {
    char text[32];
    std::snprintf(text, sizeof text, "%.0f MB", static_cast<double>(bytes) / 1e6);
    return text;
}

std::string damage(const evr::Installed& found) {
    const std::string name = "EVR-Runtime" + (found.version.empty() ? std::string() : " " + found.version);
    switch (found.fault) {
        case evr::Fault::LoaderMissing: return name + " can't start: its file hid.dll is gone.";
        case evr::Fault::NoActiveVersion: return "EVR-Runtime can't start: its note of which version to use is gone or damaged.";
        case evr::Fault::Unsigned: return name + " here isn't an official release, so the editor can't check it.";
        case evr::Fault::FilesMissing:
        case evr::Fault::FilesChanged: break;
        case evr::Fault::None: return name + " is installed.";
    }
    const std::size_t others = found.fault_files.empty() ? 0 : found.fault_files.size() - 1;
    std::string files = found.fault_files.empty() ? "a file" : found.fault_files.front();
    if (others > 0) files += " and " + std::to_string(others) + (others == 1 ? " other file" : " other files");
    const char* state = found.fault == evr::Fault::FilesMissing ? (others > 0 ? " are missing." : " is missing.") : (others > 0 ? " were changed." : " was changed.");
    return name + " is damaged: " + files + state;
}

std::vector<fs::path> maps_only_in_nevr(const fs::path& maps_dir) {
    std::vector<fs::path> out;
    wchar_t*    local = nullptr;
    std::size_t length = 0;
    if (_wdupenv_s(&local, &length, L"LOCALAPPDATA") != 0 || !local) return out;
    const fs::path folder = fs::path(local) / L"nevr" / L"echovr" / L"echomaps" / L"maps";
    std::free(local);
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code ignored;
        if (it->path().extension() == L".kfclvl" && !fs::exists(maps_dir / it->path().filename(), ignored)) out.push_back(it->path());
    }
    return out;
}

const char* done_text(RuntimeAction action) {
    switch (action) {
        case RuntimeAction::Install: return "EVR-Runtime is installed. It keeps itself up to date: look for UPDATES in the game's menu.";
        case RuntimeAction::Repair: return "EVR-Runtime is repaired.";
        case RuntimeAction::Remove: return "EVR-Runtime is out of the game. Your maps are still there.";
        case RuntimeAction::PutBack: return "The game folder is as it was before.";
    }
    return "";
}

}  // namespace

std::string runtime_line(const evr::Installed& found) {
    switch (found.state) {
        case evr::State::None: return "Not installed. Play needs it, and so do custom maps in your own game, online and with friends.";
        case evr::State::Ready: return "EVR-Runtime " + found.version + (found.own_build.empty() ? " is installed." : " is installed (own build).");
        case evr::State::OwnBuild: return "EVR-Runtime " + found.version + " is an own build, not an official release. Play asks you before it uses it.";
        case evr::State::Damaged: return damage(found);
        case evr::State::OldRuntime: return "This game still uses nEVR. EVR-Runtime can't run beside it.";
        case evr::State::Both: return "nEVR and EVR-Runtime are both in the game folder. They can't run together.";
        case evr::State::ForeignHid: return "Another mod already uses the file hid.dll, which EVR-Runtime needs too.";
    }
    return {};
}

std::optional<RuntimeAction> runtime_offer(const RuntimeNow& now) {
    if (now.interrupted) return RuntimeAction::PutBack;
    if (now.installed.state == evr::State::None) return now.removed ? RuntimeAction::PutBack : RuntimeAction::Install;
    if (now.installed.state == evr::State::Damaged) return RuntimeAction::Repair;
    if (now.installed.state == evr::State::Ready || now.installed.state == evr::State::OwnBuild) return RuntimeAction::Remove;
    return std::nullopt;
}

bool offers_official(const RuntimeNow& now) {
    if (now.interrupted) return false;
    const evr::State state = now.installed.state;
    return state == evr::State::OwnBuild || (state == evr::State::Ready && (now.older_loader || !now.installed.own_build.empty()));
}

bool has_older_map_loader(const evr::Installed& found) {
    if (found.release_dir.empty()) return false;
    const fs::path version = found.pending.empty() ? found.release_dir : found.release_dir.parent_path() / path_from_utf8(found.pending);
    return dist::is_older_map_loader(version / "EvrMapLoader.dll");
}

const char* runtime_action_name(RuntimeAction action) {
    switch (action) {
        case RuntimeAction::Install: return "Install";
        case RuntimeAction::Repair: return "Repair";
        case RuntimeAction::Remove: return "Remove";
        case RuntimeAction::PutBack: return "Put it back";
    }
    return "";
}

const char* runtime_action_text(RuntimeAction action) {
    switch (action) {
        case RuntimeAction::Install: return "Adds EVR-Runtime to your game folder. No file of the game is changed, and Remove takes it out again.";
        case RuntimeAction::Repair: return "Downloads the damaged parts of EVR-Runtime again. Your maps and settings stay.";
        case RuntimeAction::Remove: return "Takes EVR-Runtime out of your game folder. Your maps and settings stay.";
        case RuntimeAction::PutBack: return "Makes the game folder as it was before the last change.";
    }
    return "";
}

std::string runtime_question(const RuntimeNow& now) {
    const std::string bin = path_utf8(now.installed.bin);
    std::string       text = offers_official(now) && now.action == RuntimeAction::Install
                                 ? "The game then uses the newest official EVR-Runtime instead of the one it has. No file of the game is changed."
                                 : runtime_action_text(now.action);
    if (now.release) {
        const std::size_t files = now.plan.files.size();
        text += "\n\n" + std::to_string(files) + (files == 1 ? " file goes" : " files go") + " into\n" + bin + (files == 1 ? "" : "\n(most of them into its folder plugins)");
        text += "\n\nDownloaded from github.com/echo-vrce/EVR-Runtime: version " + now.release->version + ", " + megabytes(now.plan.download_bytes)
                + ". The editor checks that every file is the real one before it is used.";
        text += "\n\nMade by heisthecat31 and contributors, Apache License 2.0 with the EVR-Runtime Credit Condition.";
    } else {
        text += "\n\nThe folder is\n" + bin;
    }
    return text;
}

std::string runtime_problem(const evr::Problem& problem) {
    using R = evr::Reason;
    switch (problem.reason) {
        case R::None: return {};
        case R::Offline:
        case R::HttpStatus:
        case R::CutOff: return "GitHub could not be reached, so nothing was downloaded. Check your internet connection and try again.";
        case R::Cancelled: return "It was stopped.";
        case R::ForeignHost:
        case R::TooLarge:
        case R::Malformed:
        case R::NotReleaseKey:
        case R::BadSignature:
        case R::UnsafePath:
        case R::WrongSize:
        case R::WrongHash:
        case R::FileMissing: return "The download isn't the real EVR-Runtime, or it was damaged on the way, so it was not used. Try again later.";
        case R::UnsupportedFormat:
        case R::NeedsOtherLoader:
        case R::NoPcFiles: return "The newest EVR-Runtime needs a newer EchoConstruct. Update the editor, then try again.";
        case R::WrongChannel:
        case R::Expired: return "There is no current release of EVR-Runtime to download at the moment. Try again later.";
        case R::NotAGameFolder: return "Echo VR isn't in this folder. Choose the game folder again.";
        case R::GameRunning: return "Echo VR is running. Close it, then try again.";
        case R::NotWritable: return "Windows doesn't let the editor write into the game folder. Start EchoConstruct as administrator, then try again.";
        case R::LinkedFolder: return "The game's folder plugins is a link to another place, so the editor leaves it alone.";
        case R::NevrPresent: return "This game still uses nEVR. Take nEVR out first.";
        case R::ForeignHidDll: return "Another mod already uses the file hid.dll. Take that mod out first.";
        case R::OlderThanInstalled: return "A newer EVR-Runtime is already in the game folder.";
        case R::FailedToStartBefore: return "The newest EVR-Runtime failed to start in this game before, so it was not installed again. Wait for the next version.";
        case R::NoSpace: return "There is not enough free space on the disk.";
        case R::BackupFailed: return "The files could not be saved first, so nothing was changed.";
        case R::WriteFailed: return "A file could not be written: " + problem.subject + ".";
        case R::NotInstalled: return "EVR-Runtime isn't installed.";
        case R::NothingToUndo: return "There is nothing to put back.";
        case R::ChangedSince: return "The game folder was changed by something else since then, so it was left as it is.";
        case R::BadMapLoader: return "A part of EchoConstruct is missing. Install the editor again.";
        case R::NotOurFolder: return "The editor's own test folder holds files of something else, so it was left as it is: " + problem.subject + ".";
        case R::LinkFailed: return "Windows did not let the editor connect its test folder to the game's files.";
        case R::RuntimeDamaged: return "EVR-Runtime isn't complete.";
        case R::OwnBuildNotAccepted: return kOwnBuildText;
        case R::NameTaken: return "The game folder has a file with the name of the editor's test plugin that isn't from this editor, so it was left alone: " + problem.subject + ".";
        case R::OtherPlugins: return "EVR-Runtime's folder plugins\\local holds another plugin that is switched off (" + problem.subject + "). A test would switch it on too. Take it out of that folder first.";
        case R::BadConfig: return "EVR-Runtime's settings can't be read, so they were left as they are: " + problem.subject + ".";
    }
    return {};
}

RuntimeManager::~RuntimeManager() { shutdown(); }

void RuntimeManager::shutdown() {
    progress_.cancel = true;
    if (worker_.joinable()) worker_.join();
}

void RuntimeManager::set_seams(evr::Seams seams) {
    const std::lock_guard lock(mutex_);
    seams_ = std::move(seams);
}

void RuntimeManager::start(std::function<void()> work) {
    if (worker_.joinable()) worker_.join();   // busy_ was false, so the last run has returned
    busy_ = true;
    progress_.cancel = false;
    progress_.done = 0;
    progress_.total = 0;
    worker_ = std::thread([this, work = std::move(work)] {
        work();
        busy_ = false;
    });
}

void RuntimeManager::read_folder(const fs::path& bin, bool every_file) {
    evr::Installed        found = evr::inspect(bin, every_file, seams_);
    const bool            interrupted = evr::was_interrupted(bin, seams_);
    std::vector<fs::path> maps = found.state == evr::State::Ready ? maps_only_in_nevr(found.maps_dir) : std::vector<fs::path>{};
    const bool            older_loader = has_older_map_loader(found);
    const std::lock_guard lock(mutex_);
    now_.older_loader = older_loader;
    now_.installed = std::move(found);
    now_.interrupted = interrupted;
    now_.old_maps = std::move(maps);
}

void RuntimeManager::look(const fs::path& bin, bool every_file) {
    if (busy_) return;
    {
        const std::lock_guard lock(mutex_);
        if (now_.step == RuntimeNow::Step::Asking) return;
        if (now_.installed.bin != bin) now_ = {};
        if (every_file) now_.said.clear();   // the user asked again: the last result may no longer be true
        now_.step = RuntimeNow::Step::Looking;
    }
    start([this, bin, every_file] {
        read_folder(bin, every_file);
        const std::lock_guard lock(mutex_);
        now_.step = RuntimeNow::Step::Idle;
    });
}

RuntimeNow RuntimeManager::now() const {
    const std::lock_guard lock(mutex_);
    RuntimeNow            copy = now_;
    copy.done_bytes = progress_.done;
    copy.total_bytes = progress_.total;
    return copy;
}

Status RuntimeManager::prepare(RuntimeAction action, bool by_assistant) {
    if (busy_) return refusal("The editor is still working on EVR-Runtime. Wait for it to finish.");
    fs::path bin;
    {
        const std::lock_guard lock(mutex_);
        if (now_.step == RuntimeNow::Step::Asking) return refusal("A question about EVR-Runtime is already open.");
        if (now_.installed.bin.empty()) return refusal("Choose the game folder first.");
        const std::optional<RuntimeAction> offer = runtime_offer(now_);
        const bool install = action == RuntimeAction::Install && ((offer == RuntimeAction::PutBack && !now_.interrupted) || offers_official(now_));
        if (offer != action && !install)
            return refusal(runtime_line(now_.installed));
        bin = now_.installed.bin;
        now_.action = action;
        now_.by_assistant = by_assistant;
        now_.release.reset();
        now_.plan = {};
        now_.said.clear();
        now_.failed = false;
        now_.step = RuntimeNow::Step::Preparing;
        if (action != RuntimeAction::Install && action != RuntimeAction::Repair) {
            now_.step = RuntimeNow::Step::Asking;
            return {};
        }
    }
    start([this, bin] {
        evr::ReleaseCheck newest = evr::fetch_release(seams_, progress_);
        evr::InstallPlan  plan;
        if (newest.release) plan = evr::plan_install(bin, *newest.release, seams_);
        const evr::Problem&   problem = newest.release ? plan.refusal : newest.problem;
        const std::lock_guard lock(mutex_);
        now_.failed = !problem.ok();
        now_.said = now_.failed ? runtime_problem(problem) : plan.files.empty() ? "Nothing is missing: EVR-Runtime is complete." : "";
        if (now_.older_loader && now_.installed.own_build.empty() && newest.release && plan.refusal.ok() && plan.files.empty()) {
            now_.failed = true;
            now_.said = "A stable EVR-Runtime with the new map loader isn't out yet, so there is nothing newer to install. "
                        "Until it is, you can play maps without scripts. Look here again later.";
        }
        now_.step = now_.said.empty() ? RuntimeNow::Step::Asking : RuntimeNow::Step::Idle;
        now_.release = std::move(newest.release);
        now_.plan = std::move(plan);
    });
    return {};
}

void RuntimeManager::run(RuntimeAction action, const std::optional<evr::Release>& release) {
    fs::path bin;
    {
        const std::lock_guard lock(mutex_);
        bin = now_.installed.bin;
    }
    const evr::ChangeResult result = action == RuntimeAction::Remove   ? evr::remove_runtime(bin, seams_)
                                     : action == RuntimeAction::PutBack ? evr::undo_last(bin, seams_)
                                                                        : evr::run_install(bin, *release, seams_, progress_);
    read_folder(bin, false);
    const std::lock_guard lock(mutex_);
    now_.failed = !result.problem.ok();
    now_.said = now_.failed ? runtime_problem(result.problem) : done_text(action);
    if (!result.put_back.ok()) now_.said += " Part of the change is still in the game folder. Press Put it back.";
    if (!result.kept.empty()) now_.said += " Left alone, because something else changed it since: " + result.kept.front() + ".";
    if (!now_.failed) now_.removed = action == RuntimeAction::Remove;
    now_.step = RuntimeNow::Step::Idle;
}

void RuntimeManager::answer(bool yes) {
    std::optional<evr::Release> release;
    RuntimeAction               action{};
    {
        const std::lock_guard lock(mutex_);
        if (busy_ || now_.step != RuntimeNow::Step::Asking) return;
        now_.step = yes ? RuntimeNow::Step::Working : RuntimeNow::Step::Idle;
        if (!yes) return;
        release = now_.release;
        action = now_.action;
    }
    start([this, action, release] { run(action, release); });
}

void RuntimeManager::stop() { progress_.cancel = true; }

void RuntimeManager::copy_old_maps() {
    if (busy_) return;
    std::vector<fs::path> maps;
    fs::path              into;
    {
        const std::lock_guard lock(mutex_);
        if (now_.step != RuntimeNow::Step::Idle || now_.old_maps.empty()) return;
        maps = now_.old_maps;
        into = now_.installed.maps_dir;
        now_.step = RuntimeNow::Step::Working;
    }
    start([this, maps, into] {
        std::error_code ec;
        fs::create_directories(into, ec);
        std::size_t copied = 0;
        for (const fs::path& map : maps) {
            std::error_code failed;
            copied += fs::copy_file(map, into / map.filename(), fs::copy_options::skip_existing, failed) && !failed;
        }
        const std::lock_guard lock(mutex_);
        now_.failed = copied != maps.size();
        now_.said = std::to_string(copied) + " of " + std::to_string(maps.size()) + (maps.size() == 1 ? " map was" : " maps were") + " copied. The old files are still there too.";
        now_.old_maps.clear();
        now_.step = RuntimeNow::Step::Idle;
    });
}

RuntimeManager& runtime_manager() {
    static RuntimeManager manager;
    return manager;
}

}  // namespace echo::ui
