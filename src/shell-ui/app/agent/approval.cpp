#include "approval.hpp"

namespace echo::agent {

const char* approval_state_name(ApprovalState s) {
    switch (s) {
    case ApprovalState::Awaiting: return "awaiting_approval";
    case ApprovalState::Approved: return "approved";
    case ApprovalState::Denied: return "denied";
    case ApprovalState::Expired: return "expired";
    case ApprovalState::Cancelled: return "cancelled";
    }
    return "cancelled";
}

const char* install_kind_title(InstallKind kind) {
    switch (kind) {
    case InstallKind::Play: return "Play";
    case InstallKind::PlayStageOnly: return "stage the map for Play";
    case InstallKind::ExportIntoGame: return "Export into the game";
    case InstallKind::OpenProject: return "open a map";
    case InstallKind::NewProject: return "make a new map";
    case InstallKind::SaveTemplate: return "save the map as a template";
    }
    return "Play";
}

bool is_project_request(InstallKind kind) {
    return kind == InstallKind::OpenProject || kind == InstallKind::NewProject || kind == InstallKind::SaveTemplate;
}

ApprovalQueue::Enqueued ApprovalQueue::enqueue(InstallRequest request) {
    std::lock_guard lock(mutex_);
    if (!g_mutant_approvals_unlimited) {
        for (const Ticket& t : tickets_) {
            if (t.state == ApprovalState::Awaiting && t.request.session == request.session) return {t.id, false};
        }
    }
    const u32 id = next_++;
    tickets_.push_back({id, std::move(request), ApprovalState::Awaiting, std::chrono::steady_clock::now()});
    live_.fetch_add(1);
    return {id, true};
}

std::optional<ApprovalState> ApprovalQueue::state_for(u32 ticket, std::string_view session) const {
    std::lock_guard lock(mutex_);
    for (const Ticket& t : tickets_) {
        if (t.id == ticket && t.request.session == session) return t.state;
    }
    return std::nullopt;
}

void ApprovalQueue::cancel_unless_document(bool open, u64 generation) {
    std::lock_guard lock(mutex_);
    for (Ticket& t : tickets_) {
        if (t.state != ApprovalState::Awaiting) continue;
        // An open or new request may be made with no level open; the user opening or closing a map first cancels it.
        const bool stale = is_project_request(t.request.kind)
                               ? open != t.request.level_open || (open && t.request.at_request.gen != generation)
                               : !open || t.request.at_request.gen != generation;
        if (stale) settle_locked(t, ApprovalState::Cancelled);
    }
}

void ApprovalQueue::note_version(DocVer v) noexcept {
    seen_gen_.store(v.gen, std::memory_order_relaxed);
    seen_ver_.store(v.ver, std::memory_order_relaxed);
}

DocVer ApprovalQueue::version() const noexcept { return {seen_gen_.load(std::memory_order_relaxed), seen_ver_.load(std::memory_order_relaxed)}; }

std::optional<InstallRequest> ApprovalQueue::request(u32 ticket) const {
    std::lock_guard lock(mutex_);
    for (const Ticket& t : tickets_) {
        if (t.id == ticket) return t.request;
    }
    return std::nullopt;
}

void ApprovalQueue::set_unchecked(u32 ticket, std::vector<std::string> lines, std::string warnings) {
    std::lock_guard lock(mutex_);
    for (Ticket& t : tickets_) {
        if (t.id != ticket) continue;
        t.request.unchecked          = std::move(lines);
        t.request.unchecked_warnings = std::move(warnings);
        t.request.unchecked_known    = true;
        t.listed_at                  = version();
    }
}

ApprovalState ApprovalQueue::state(u32 ticket) const {
    std::lock_guard lock(mutex_);
    for (const Ticket& t : tickets_) {
        if (t.id == ticket) return t.state;
    }
    return ApprovalState::Cancelled;
}

void ApprovalQueue::settle_locked(Ticket& t, ApprovalState s) {
    t.state = s;
    changes_.push_back({t.id, s});
}

void ApprovalQueue::answer(u32 ticket, ApprovalState state) {
    std::lock_guard lock(mutex_);
    for (Ticket& t : tickets_) {
        if (t.id == ticket && t.state == ApprovalState::Awaiting) settle_locked(t, state);
    }
}

void ApprovalQueue::approve(u32 ticket, const UiClick&) {
    std::lock_guard lock(mutex_);
    for (Ticket& t : tickets_) {
        if (t.id != ticket || t.state != ApprovalState::Awaiting) continue;
        t.approved_at = version();
        settle_locked(t, ApprovalState::Approved);
    }
}
void ApprovalQueue::deny(u32 ticket) { answer(ticket, ApprovalState::Denied); }

void ApprovalQueue::mark_shown(u32 ticket) {
    std::lock_guard lock(mutex_);
    for (Ticket& t : tickets_) t.shown = t.shown || t.id == ticket;
}

void ApprovalQueue::withdraw(u32 ticket, std::string_view session) {
    std::lock_guard lock(mutex_);
    for (Ticket& t : tickets_) {
        if (t.id == ticket && t.request.session == session && t.state == ApprovalState::Awaiting) settle_locked(t, ApprovalState::Cancelled);
    }
}

void ApprovalQueue::cancel_session(std::string_view session) {
    std::lock_guard lock(mutex_);
    for (Ticket& t : tickets_) {
        if (t.request.session == session && t.state == ApprovalState::Awaiting) settle_locked(t, ApprovalState::Cancelled);
    }
}

std::vector<ApprovalQueue::Ticket> ApprovalQueue::awaiting() const {
    std::lock_guard     lock(mutex_);
    std::vector<Ticket> out;
    for (const Ticket& t : tickets_) {
        if (t.state == ApprovalState::Awaiting) out.push_back(t);
    }
    return out;
}

void ApprovalQueue::pump(std::chrono::steady_clock::time_point now) {
    if (live_.load(std::memory_order_relaxed) == 0) return;
    constexpr std::size_t kKeepSettled = 64;
    std::vector<std::pair<u32, ApprovalState>> changes;
    {
        std::lock_guard lock(mutex_);
        for (Ticket& t : tickets_) {
            if (t.state == ApprovalState::Awaiting && now - t.asked >= kExpiry) settle_locked(t, ApprovalState::Expired);
        }
        changes.swap(changes_);
        const DocVer open_map = version();
        for (Ticket& t : tickets_) {
            const bool any_version = t.request.kind == InstallKind::OpenProject || t.request.kind == InstallKind::NewProject;
            if (any_version || (t.approved_at.gen == open_map.gen && t.approved_at.ver == open_map.ver)) continue;
            if (std::erase(changes, std::pair{t.id, ApprovalState::Approved}) == 0) continue;
            t.state = ApprovalState::Awaiting;
            t.shown = false;
            t.request.notice = "The map changed, so this is asked again.";
        }
        live_.fetch_sub(static_cast<u32>(changes.size()));
        std::size_t settled = 0;
        for (const Ticket& t : tickets_) settled += t.state != ApprovalState::Awaiting;
        for (auto it = tickets_.begin(); settled > kKeepSettled && it != tickets_.end();) {
            if (it->state != ApprovalState::Awaiting) {
                it = tickets_.erase(it);
                --settled;
            } else {
                ++it;
            }
        }
    }
    if (on_change) {
        for (const auto& [ticket, state] : changes) on_change(ticket, state);
    }
}

}  // namespace echo::agent
