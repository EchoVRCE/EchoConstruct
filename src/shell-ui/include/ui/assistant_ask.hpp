#pragma once
// A question one of the assistant's commands puts to the user: what it would do outside the map runs only after a yes.
// One question waits at a time. Main thread only. The state lives here because echo_agent is linked into tests that
// don't compile the editor's app sources.
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::shell {
struct Shell;
}

namespace echo::ui {

struct AssistantAsk {
    std::string what;   // the command, "piece.delete"
    std::string text;
    bool        danger{};   // it deletes or replaces something
    std::function<std::string(shell::Shell&)> about;   // what the yes stands for, as it is now (AskSpec::about)
    std::function<Status(shell::Shell&)>      run;
};

// How the last question went: "waiting", "denied", "done" (it ran or started) or "failed" with why.
struct AssistantAsked {
    std::string what, state, message;
};

// The user's yes to one call: it holds for one try, while the files it is about are as they were when he was asked.
struct OneYes {
    std::string                                  question;
    std::vector<std::filesystem::file_time_type> files_were;
    std::chrono::steady_clock::time_point        until;
};

struct AssistantAsks {
    std::shared_ptr<const AssistantAsk> unshown;
    AssistantAsked                      last;
    std::optional<OneYes>               yes;
    bool                                may_replace{};   // the user ticked "It may replace files without asking"
};
inline AssistantAsks& assistant_asks() {
    static AssistantAsks asks;
    return asks;
}

// False while another question waits for its answer.
inline bool post_assistant_ask(AssistantAsk ask) {
    AssistantAsks& asks = assistant_asks();
    if (asks.last.state == "waiting") return false;
    asks.last = {ask.what, "waiting", {}};
    asks.unshown = std::make_shared<const AssistantAsk>(std::move(ask));
    return true;
}

inline void settle_assistant_ask(std::string state, std::string message = {}) {
    AssistantAsked& last = assistant_asks().last;
    last.state = std::move(state);
    last.message = std::move(message);
}

enum class HeadsetAction : u8 { Install, Restore, GetGameData };

struct HeadsetNow {
    bool        tools_ready{};   // adb is on this PC
    bool        working{};
    std::string message;         // what it is doing, or how the last job ended
};

// The Quest headset window's work (quest_headset_ui.cpp); empty where the editor's app is not linked.
struct HeadsetHooks {
    // `level`: the Quest level the map takes the place of; nullopt: its own.
    std::function<Status(shell::Shell&, HeadsetAction, std::optional<std::string> level)> start;
    std::function<std::string(shell::Shell&)>                                             map_mark;   // the open map as it is now
    std::function<HeadsetNow()>                                                           now;
    std::function<std::string(std::string_view level)>                                    level_name;   // as the window shows it
};
inline HeadsetHooks& headset_hooks() {
    static HeadsetHooks hooks;
    return hooks;
}

}  // namespace echo::ui
