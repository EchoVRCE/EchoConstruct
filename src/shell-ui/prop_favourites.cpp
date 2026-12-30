#include <ui/prop_favourites.hpp>

#include <echo/foundation/hex_key.hpp>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <system_error>

namespace echo::ui {
namespace {

namespace fs = std::filesystem;

std::string cell(std::string_view text) {
    std::string out(text);
    std::ranges::replace_if(out, [](char ch) { return ch == '\t' || ch == '\r' || ch == '\n'; }, ' ');
    return out;
}

auto find_key(std::vector<LibraryPick>& picks, const PropKey& key) {
    return std::ranges::find(picks, key, &LibraryPick::key);
}

struct OpenLists {
    bool           seen{};
    fs::path       project;
    PropFavourites lists;
    u64            revision{};
    u64            generation{~u64{0}};
};

OpenLists& open_lists() {
    static OpenLists lists;
    return lists;
}

PropFavourites read_lists(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return {};
    return PropFavourites::parse(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
}

void write_lists(const OpenLists& o) {
    if (o.project.empty() || g_mutant_favourites_not_saved) return;
    const fs::path file = prop_favourites_path(o.project);
    const fs::path temp = fs::path(file) += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        o.lists.write_tsv(out);
        if (!out) return;
    }
    std::error_code ec;
    fs::rename(temp, file, ec);
}

OpenLists& follow(const fs::path& project, bool may_carry = false) {
    OpenLists& o = open_lists();
    if (o.seen && o.project == project) return o;
    const bool carry = may_carry && o.seen && o.project.empty() && !project.empty() && !o.lists.empty()
                       && !fs::exists(prop_favourites_path(project));
    o.seen = true;
    o.project = project;
    if (carry) {
        write_lists(o);
    } else {
        o.lists = project.empty() ? PropFavourites{} : read_lists(prop_favourites_path(project));
    }
    ++o.revision;
    return o;
}

}  // namespace

bool PropFavourites::is_favourite(const PropKey& key) const noexcept {
    return std::ranges::find(favourites_, key, &LibraryPick::key) != favourites_.end();
}

bool PropFavourites::set_favourite(const PropKey& key, std::string_view label, bool on) {
    const auto it = find_key(favourites_, key);
    if (on == (it != favourites_.end())) return false;
    if (on) favourites_.push_back({key, cell(label)});
    else favourites_.erase(it);
    return true;
}

void PropFavourites::note_used(const PropKey& key, std::string_view label) {
    if (const auto it = find_key(recent_, key); it != recent_.end()) recent_.erase(it);
    recent_.insert(recent_.begin(), {key, cell(label)});
    if (recent_.size() > kRecentKept) recent_.resize(kRecentKept);
}

void PropFavourites::write_tsv(std::ostream& out) const {
    out << "# EchoConstruct Library lists: kind, prop key, name\n";
    for (const LibraryPick& p : favourites_) out << "favourite\t" << p.key << '\t' << p.label << '\n';
    for (const LibraryPick& p : recent_) out << "recent\t" << p.key << '\t' << p.label << '\n';
}

PropFavourites PropFavourites::parse(std::string_view tsv) {
    PropFavourites lists;
    std::size_t    start = 0;
    while (start < tsv.size()) {
        const std::size_t nl = tsv.find('\n', start);
        std::string_view  line = tsv.substr(start, nl == std::string_view::npos ? std::string_view::npos : nl - start);
        start = nl == std::string_view::npos ? tsv.size() : nl + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const std::size_t tab1 = line.find('\t');
        const std::size_t tab2 = tab1 == std::string_view::npos ? tab1 : line.find('\t', tab1 + 1);
        if (tab2 == std::string_view::npos || tab2 == tab1 + 1) continue;
        const std::string_view kind = line.substr(0, tab1);
        const std::optional<PropKey> key = parse_prop_key(line.substr(tab1 + 1, tab2 - tab1 - 1));
        const std::string_view label = line.substr(tab2 + 1);
        if (!key) continue;
        if (kind == "favourite") {
            lists.set_favourite(*key, label, true);
        } else if (kind == "recent" && lists.recent_.size() < kRecentKept && find_key(lists.recent_, *key) == lists.recent_.end()) {
            lists.recent_.push_back({*key, std::string(label)});
        }
    }
    return lists;
}

std::size_t PropKeyHash::operator()(const PropKey& k) const noexcept {
    const std::size_t level = std::hash<std::string>{}(k.level);
    return level ^ (std::hash<u64>{}(k.actor) * 0x9E3779B97F4A7C15ull) ^ (std::hash<u64>{}(k.model) + (level << 6) + (level >> 2));
}

std::ostream& operator<<(std::ostream& out, const PropKey& key) {
    return out << key.level << '/' << foundation::HexKey(key.actor) << '/' << foundation::HexKey(key.model);
}

std::optional<PropKey> parse_prop_key(std::string_view text) {
    const std::size_t model_at = text.rfind('/');
    if (model_at == std::string_view::npos || model_at == 0) return std::nullopt;
    const std::size_t actor_at = text.rfind('/', model_at - 1);
    if (actor_at == std::string_view::npos || actor_at == 0) return std::nullopt;
    const std::string_view actor_digits = text.substr(actor_at + 1, model_at - actor_at - 1), model_digits = text.substr(model_at + 1);
    if (actor_digits.size() != 16 || model_digits.size() != 16) return std::nullopt;
    const std::optional<u64> actor = foundation::parse_hex(actor_digits);
    const std::optional<u64> model = foundation::parse_hex(model_digits);
    if (!actor || !model) return std::nullopt;
    return PropKey{std::string(text.substr(0, actor_at)), *actor, *model};
}

fs::path prop_favourites_path(const fs::path& project) {
    if (project.empty()) return {};
    fs::path file = project;
    file += ".library.tsv";
    return file;
}

const PropFavourites& library_lists(const fs::path& project) { return follow(project).lists; }

void follow_library_project(const fs::path& project, u64 document_generation) {
    OpenLists& o = open_lists();
    // Save As keeps the document's generation; an open makes a new one.
    follow(project, o.generation == document_generation);
    o.generation = document_generation;
}

bool set_favourite(const fs::path& project, const PropKey& key, std::string_view label, bool on) {
    OpenLists& o = follow(project);
    if (!o.lists.set_favourite(key, label, on)) return false;
    ++o.revision;
    write_lists(o);
    return true;
}

void note_prop_used(const fs::path& project, const PropKey& key, std::string_view label) {
    OpenLists& o = follow(project);
    o.lists.note_used(key, label);
    ++o.revision;
    write_lists(o);
}

u64 library_lists_revision() noexcept { return open_lists().revision; }

}  // namespace echo::ui
