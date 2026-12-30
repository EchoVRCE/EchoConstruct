#include "origin_log.hpp"

#include <cstdio>

namespace echo::maploader {

namespace {

const char* origin_token(Origin o) noexcept {
    switch (o) {
        case Origin::Api:       return "api";
        case Origin::Parent:    return "parent";
        case Origin::StateMask: return "statemask";
        case Origin::NetGame:   return "netgame";
        case Origin::Untraced:  return "untraced";
        case Origin::None:      return "none";
    }
    return "none";
}

class ExclusiveLock {
public:
    explicit ExclusiveLock(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockExclusive(&lock_); }
    ~ExclusiveLock() { ReleaseSRWLockExclusive(&lock_); }
    ExclusiveLock(const ExclusiveLock&) = delete;
    ExclusiveLock& operator=(const ExclusiveLock&) = delete;

private:
    SRWLOCK& lock_;
};

}  // namespace

Origin origin_of(std::uintptr_t return_address, std::uintptr_t image_base) noexcept {
    if (return_address < image_base || return_address - image_base > 0xFFFFFFFFu) return Origin::Untraced;
    const auto rva = static_cast<std::uint32_t>(return_address - image_base);
    for (const OriginSite& site : kOriginSites) {
        if (site.return_rva == rva) return site.origin;
    }
    return Origin::Untraced;
}

OriginLog::Entry* OriginLog::find(std::uint64_t level) noexcept {
    for (Entry& e : entries_) {
        if (e.level == level) return &e;
    }
    return nullptr;
}

// A free entry if there is one, else the one idle longest. Evicting it forgets a fire mark, which can
// only let an older record through once: the same exposure as before N3, never a lost current record
// while fewer than kCapacity levels are in flight.
OriginLog::Entry& OriginLog::find_or_claim(std::uint64_t level) noexcept {
    if (Entry* e = find(level)) return *e;
    Entry* victim = &entries_[0];
    for (Entry& e : entries_) {
        if (e.level == 0) {
            victim = &e;
            break;
        }
        const auto last = [](const Entry& x) { return x.record_seq > x.fire_seq ? x.record_seq : x.fire_seq; };
        if (last(e) < last(*victim)) victim = &e;
    }
    *victim = Entry{};
    victim->level = level;
    return *victim;
}

void OriginLog::record(std::uint64_t level, Origin origin) noexcept {
    if (level == 0) return;
    Origin replaced = Origin::None;
    {
        ExclusiveLock hold(lock_);
        Entry& e = find_or_claim(level);
        if (e.record_seq != 0 && e.origin != origin) replaced = e.origin;
        e.record_seq = ++seq_;
        e.origin = origin;
    }
    if (replaced != Origin::None && log_) {
        char line[96];
        std::snprintf(line, sizeof line, "loader.origin.replaced level=0x%016llX %s -> %s",
                      static_cast<unsigned long long>(level), origin_token(replaced), origin_token(origin));
        try {
            log_(line);
        } catch (...) {
        }
    }
}

Origin OriginLog::take(std::uint64_t level) noexcept {
    if (level == 0) return Origin::None;
    ExclusiveLock hold(lock_);
    Entry& e = find_or_claim(level);
    const Origin taken = e.record_seq > e.fire_seq ? e.origin : Origin::None;
    e.record_seq = 0;
    e.origin = Origin::None;
    e.fire_seq = ++seq_;
    return taken;
}

void OriginLog::drop(std::uint64_t level) noexcept {
    if (level == 0) return;
    ExclusiveLock hold(lock_);
    if (Entry* e = find(level)) *e = Entry{};
}

}  // namespace echo::maploader
