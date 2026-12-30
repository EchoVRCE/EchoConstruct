#pragma once
// MCP_DESIGN 13.1 and 21.0: Play, Export into the game, and opening or making a map wait for the user's click. Any thread enqueues and never
// blocks; approving takes a UiClick, which only the shell's ConsentButton leads to.

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ui/play_start.hpp>

#include "scene_index.hpp"

namespace echo::shell {
class Consent;
}

namespace echo::agent {

enum class InstallKind : u8 { Play, PlayStageOnly, ExportIntoGame, OpenProject, NewProject, SaveTemplate };
// What the user is asked, in the words the E_BUSY reply and the card use: "Play", "open a map".
const char* install_kind_title(InstallKind);
bool        is_project_request(InstallKind);   // OpenProject, NewProject or SaveTemplate: the File menu's requests
enum class ApprovalState : u8 { Awaiting, Approved, Denied, Expired, Cancelled };
const char* approval_state_name(ApprovalState);

struct InstallRequest {
    // OpenProject: `map` is the map's name and `destination` its project file. NewProject: `map` is the new map's
    // name and `from` its start ("blank:<key>", "starter:<key>", "mine:<name>" or "level:<stem>"). OpenProject with
    // `from` "autosave" opens the autosave beside the map file instead of the file. SaveTemplate: `map` is the template's
    // name and `destination` the open map's name.
    std::string              session, client, map, destination, from;
    std::string              notice;   // an Info line the card shows, such as the stock-name notice
    std::vector<std::string> writes;
    std::vector<std::string> unchecked;   // the unchecked script parts the prompt lists above Approve
    bool                     unchecked_known{};   // the main thread has listed them; the prompt holds Approve until then
    std::string              unchecked_warnings;  // the same parts as the agent's `warnings` JSON array
    InstallKind              kind{InstallKind::Play};
    DocVer                   at_request;
    bool                     level_open{};   // OpenProject/NewProject: a level was open when the agent asked
    ui::PlayStart            start;          // Play kinds: where the player starts (args "start")
};

// Must-fail switch for agent_batch_tests: drop the one-awaiting-request-per-session limit.
inline bool g_mutant_approvals_unlimited = false;

class UiClick {
public:
    explicit UiClick(const shell::Consent&) noexcept {}
};

class ApprovalQueue {
public:
    struct Ticket {
        u32                                   id{};
        InstallRequest                        request;
        ApprovalState                         state{ApprovalState::Awaiting};
        std::chrono::steady_clock::time_point asked;
        bool                                  shown{};     // its question has been put to the user
        DocVer                                listed_at;   // the version request.unchecked was listed for
        DocVer                                approved_at;   // the version the user said yes to
    };
    static constexpr std::chrono::minutes kExpiry{10};

    struct Enqueued {
        u32  ticket{};
        bool fresh{};   // false: the session already had a request awaiting, and `ticket` is that one
    };
    // Any thread; never waits for the main thread. One awaiting request per session (13.1).
    Enqueued      enqueue(InstallRequest);
    ApprovalState state(u32 ticket) const;   // Cancelled for an unknown ticket
    std::optional<InstallRequest> request(u32 ticket) const;
    // The unchecked parts the request would ship, scanned on the main thread after it was queued.
    void          set_unchecked(u32 ticket, std::vector<std::string> lines, std::string warnings);
    std::optional<ApprovalState> state_for(u32 ticket, std::string_view session) const;   // nullopt: not that session's
    // The yes is for the open map as it is now: pump asks again instead of starting the job when it changed since.
    void          approve(u32 ticket, const UiClick&);
    void          deny(u32 ticket);
    void          mark_shown(u32 ticket);
    std::weak_ptr<const char> alive() const { return alive_; }   // a question may outlive the queue
    void          withdraw(u32 ticket, std::string_view session);      // ec_job cancel
    void          cancel_session(std::string_view session);            // the session was revoked or reaped
    // Main thread: a closed level, or a different document, cancels the requests made against the old one.
    void          cancel_unless_document(bool open, u64 generation);
    // The latest published version, for the card's "the level changed since the agent asked" line.
    void          note_version(DocVer v) noexcept;
    DocVer        version() const noexcept;
    std::function<void(u32 ticket, ApprovalState)> on_change;          // main thread; A6 starts the job on Approved

    std::vector<Ticket> awaiting() const;
    bool                idle() const noexcept { return live_.load(std::memory_order_relaxed) == 0; }
    bool                answer_waits() const { std::lock_guard lock(mutex_); return !changes_.empty(); }   // for the next pump
    // Main thread, once per frame: expires old tickets and delivers on_change. One atomic load while idle.
    void pump(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

private:
    void settle_locked(Ticket&, ApprovalState);
    void answer(u32 ticket, ApprovalState);

    mutable std::mutex                         mutex_;
    std::vector<Ticket>                        tickets_;
    std::vector<std::pair<u32, ApprovalState>> changes_;
    std::atomic<u32>                           live_{0};   // awaiting tickets plus undelivered changes
    u32                                        next_{1};
    std::atomic<u64>                           seen_gen_{0}, seen_ver_{0};
    std::shared_ptr<const char>                alive_{std::make_shared<const char>()};
};

}  // namespace echo::agent
