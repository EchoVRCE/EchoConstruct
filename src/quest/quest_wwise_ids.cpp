#include <echo/quest/quest_wwise_ids.hpp>

#include <algorithm>
#include <cwctype>
#include <exception>
#include <iterator>
#include <map>
#include <mutex>

#include <echo/codecs/wwise_bank_write.hpp>

namespace echo::quest {

namespace {

struct Memo {
    std::mutex                                                     lock;
    std::map<std::wstring, std::shared_ptr<const std::vector<u32>>> ids;
};

Memo& memo() {
    static Memo m;
    return m;
}

// Windows paths compare without case; "D:\q\" and "d:/q" are one folder.
std::wstring memo_key(const QuestExportPaths& paths) {
    std::wstring key = paths.quest_data.lexically_normal().generic_wstring();
    while (key.size() > 1 && key.back() == L'/') key.pop_back();
    std::ranges::transform(key, key.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return key;
}

}  // namespace

std::vector<u32> quest_stock_wwise_ids(const QuestStockTwins& twins) {
    std::vector<u32> ids;
    for (const auto& [name, record] : twins.banks) {
        const std::vector<u32> own = codecs::wwise::ids_in_bank(codecs::wwise::bank_in_any_resource(record));
        ids.insert(ids.end(), own.begin(), own.end());
    }
    std::ranges::sort(ids);
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

// The compute runs outside the lock, so quest_wwise_ids_ready never waits behind a cold read; when two callers miss
// together the first insert wins and the other result is discarded.
std::shared_ptr<const std::vector<u32>> quest_wwise_ids(const QuestExportPaths& paths, std::string* why) {
    try {
        const std::wstring key = memo_key(paths);
        Memo& m = memo();
        {
            const std::lock_guard held(m.lock);
            if (const auto hit = m.ids.find(key); hit != m.ids.end()) return hit->second;
        }
        Result<QuestStockTwins> twins = load_quest_stock_twins(paths);
        if (!twins.has_value()) {
            if (why != nullptr)
                *why = twins.diagnostics().empty() ? "the Quest game data could not be opened" : twins.diagnostics().front().message;
            return nullptr;
        }
        auto ids = std::make_shared<const std::vector<u32>>(quest_stock_wwise_ids(twins.value()));
        const std::lock_guard held(m.lock);
        return m.ids.try_emplace(key, std::move(ids)).first->second;
    } catch (const std::exception& e) {
        if (why != nullptr) *why = e.what();
        return nullptr;
    }
}

std::shared_ptr<const std::vector<u32>> quest_wwise_ids_ready(const QuestExportPaths& paths) noexcept {
    try {
        const std::wstring key = memo_key(paths);
        Memo& m = memo();
        const std::lock_guard held(m.lock);
        const auto hit = m.ids.find(key);
        return hit != m.ids.end() ? hit->second : nullptr;
    } catch (...) {
        return nullptr;
    }
}

void publish_quest_wwise_ids(const QuestExportPaths& paths, std::shared_ptr<const std::vector<u32>> ids) {
    if (!ids) return;
    const std::wstring key = memo_key(paths);
    Memo& m = memo();
    const std::lock_guard held(m.lock);
    m.ids[key] = std::move(ids);
}

std::vector<u32> union_wwise_ids(std::span<const u32> a, std::span<const u32> b) {
    std::vector<u32> out;
    out.reserve(a.size() + b.size());
    std::ranges::set_union(a, b, std::back_inserter(out));
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

}  // namespace echo::quest
