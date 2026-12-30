#include <ui/custom_sounds.hpp>

#include <ui/app_jobs.hpp>
#include <ui/audio_parts.hpp>
#include <echo/codecs/wwise_bank_write.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/outside_name.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>

namespace echo::ui {

namespace fs = std::filesystem;

namespace {

constexpr char kHeader[] = "emk2-sounds\t1";
constexpr char kBankType[] = "CWWiseSoundBankResourceWin10";
constexpr int kMaxBankSalt = 15;   // D11: the publish rule accepts "<map>_sounds" and "#1".."#15"

CustomSoundsMutant g_mutant = CustomSoundsMutant::None;

std::string ascii_lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    return out;
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> cols;
    for (std::size_t tab; (tab = line.find('\t')) != std::string_view::npos; line.remove_prefix(tab + 1)) cols.push_back(line.substr(0, tab));
    cols.push_back(line);
    return cols;
}

template <class T>
bool parse_number(std::string_view text, T& value) {
    const auto r = std::from_chars(text.data(), text.data() + text.size(), value);
    return !text.empty() && r.ec == std::errc{} && r.ptr == text.data() + text.size();
}

bool valid_name(std::string_view name) {
    if (name.empty() || name.size() > 63) return false;
    return std::ranges::all_of(name, [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; });
}

std::string format_float(f32 value) {
    char text[32];
    std::snprintf(text, sizeof text, "%.9g", static_cast<double>(value));
    return text;
}

std::string salted(std::string_view base, u32 salt) {
    std::string text(base);
    if (salt > 0) text += "#" + std::to_string(salt);
    return text;
}

std::vector<u32> read_stock_ids(const fs::path& corpus) {
    std::vector<u32> ids;
    for (const fs::path& file : data_folder_files(corpus, kBankType)) {
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
        if (!bytes.has_value()) continue;
        const std::span<const u8> bank = codecs::wwise::bank_in_resource(bytes.value());
        if (bank.empty()) continue;
        const std::vector<u32> owned = codecs::wwise::ids_in_bank(bank);
        ids.insert(ids.end(), owned.begin(), owned.end());
    }
    std::ranges::sort(ids);
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

struct StockIdCache {
    std::mutex                                                      mutex;   // held across a read: one read per corpus
    std::map<fs::path, std::shared_ptr<const std::vector<u32>>> by_corpus;
};

StockIdCache& stock_id_cache() {
    static StockIdCache& cache = *new StockIdCache;   // never destroyed: a detached warm-up may still be running at exit
    return cache;
}

}  // namespace

void set_custom_sounds_mutant_for_test(CustomSoundsMutant mutant) noexcept { g_mutant = mutant; }

const CustomSound* CustomSoundSet::find(std::string_view name) const noexcept {
    const auto it = std::ranges::lower_bound(sounds, name, {}, &CustomSound::name);
    return it != sounds.end() && it->name == name ? &*it : nullptr;
}

std::shared_ptr<const std::vector<u32>> stock_wwise_ids(const fs::path& corpus) {
    StockIdCache& cache = stock_id_cache();
    const std::lock_guard lock(cache.mutex);
    std::shared_ptr<const std::vector<u32>>& ids = cache.by_corpus[corpus];
    if (!ids) ids = std::make_shared<const std::vector<u32>>(read_stock_ids(corpus));
    return ids;
}

void request_stock_wwise_ids(const fs::path& corpus) {
    ui::app_detach([corpus] {
        // A warm-up that fails leaves the first import to read the ids itself.
        try {
            (void)stock_wwise_ids(corpus);
        } catch (const std::exception&) {
        }
    });
}

std::vector<u64> custom_bank_names_for(std::string_view map) {
    std::vector<u64> names;
    const std::string base = std::string(map) + "_sounds";
    for (u32 salt = 0; salt <= kMaxBankSalt; ++salt) names.push_back(data_name_key(salted(base, salt)));
    return names;
}

fs::path custom_sounds_path(const fs::path& project_file) {
    fs::path path = project_file;
    path += ".sounds";
    return path;
}

bool write_custom_sounds(const fs::path& project_file, const CustomSoundSet& set) {
    const fs::path path = custom_sounds_path(project_file);
    std::error_code ec;
    if (set.empty() && g_mutant != CustomSoundsMutant::WriteEmpty) {
        fs::remove(path, ec);
        return !ec;
    }
    fs::path temp = path;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << kHeader << '\n';
        out << "bank\t" << set.bank_seed << '\t' << set.bank_id << '\t' << set.bank_name << '\n';
        for (const CustomSound& s : set.sounds) {
            out << s.name << '\t' << s.file << '\t' << format_float(s.volume_db) << '\t' << (s.positional_3d ? 1 : 0) << '\t'
                << format_float(s.max_distance_m) << '\t' << (s.loop ? 1 : 0) << '\t' << s.ids.sound << '\t' << s.ids.media << '\t'
                << s.ids.event << '\t' << s.ids.action << '\t' << s.ids.attenuation << '\n';
        }
        if (!out.flush()) {
            out.close();
            fs::remove(temp, ec);
            return false;
        }
    }
    fs::rename(temp, path, ec);
    if (ec) fs::remove(temp, ec);
    return fs::exists(path, ec) && !fs::exists(temp, ec);
}

CustomSoundSet read_custom_sounds(const fs::path& project_file) {
    CustomSoundSet set;
    set.project_dir = project_file.parent_path();
    std::ifstream in(custom_sounds_path(project_file), std::ios::binary);
    std::string line;
    if (!in || !std::getline(in, line)) return set;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line != kHeader) return set;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::vector<std::string_view> cols = split_tabs(line);
        if (cols.size() == 4 && cols[0] == "bank") {
            u32 id{};
            u64 name{};
            if (parse_number(cols[2], id) && parse_number(cols[3], name)) {
                set.bank_seed = cols[1];
                set.bank_id = id;
                set.bank_name = name;
            }
            continue;
        }
        CustomSound s;
        int positional{}, loop{};
        // The file is copied, replaced and deleted by this name, so it may not lead out of the project's folder.
        if (cols.size() != 11 || !valid_name(cols[0]) || !is_plain_relative_path(cols[1]) || !parse_number(cols[2], s.volume_db) || !parse_number(cols[3], positional)
            || !parse_number(cols[4], s.max_distance_m) || !parse_number(cols[5], loop) || !parse_number(cols[6], s.ids.sound)
            || !parse_number(cols[7], s.ids.media) || !parse_number(cols[8], s.ids.event) || !parse_number(cols[9], s.ids.action)
            || !parse_number(cols[10], s.ids.attenuation)) {
            continue;
        }
        s.name = cols[0];
        s.file = cols[1];
        s.positional_3d = positional != 0;
        s.loop = loop != 0;
        set.sounds.push_back(std::move(s));
    }
    // Sounds without a bank cannot export; a file that lost its bank line reads as having no sounds.
    if (set.bank_seed.empty() || set.bank_id == 0) set.sounds.clear();
    std::ranges::sort(set.sounds, {}, &CustomSound::name);
    set.sounds.erase(std::ranges::unique(set.sounds, {}, &CustomSound::name).begin(), set.sounds.end());
    if (set.sounds.empty()) {
        set.bank_seed.clear();
        set.bank_id = 0;
        set.bank_name = 0;
    }
    return set;
}

CustomSoundIds choose_custom_sound_ids(std::string_view seed, std::string_view name, std::span<const u32> stock, std::span<const u32> taken) {
    CustomSoundIds ids;
    std::vector<u32> chosen;
    const auto pick = [&](std::string_view role) {
        const std::string base = std::string(seed) + "|" + std::string(name) + "|" + std::string(role);
        for (u32 salt = 0;; ++salt) {
            const u32 id = codecs::wwise::fnv1a32(salted(base, salt));
            const bool in_stock = g_mutant != CustomSoundsMutant::SkipStockCheck && std::ranges::binary_search(stock, id);
            if (id == 0 || in_stock || std::ranges::find(taken, id) != taken.end()
                || std::ranges::find(chosen, id) != chosen.end()) {
                continue;
            }
            chosen.push_back(id);
            return id;
        }
    };
    ids.sound = pick("sound");
    ids.media = pick("media");
    ids.event = pick("event");
    ids.action = pick("action");
    ids.attenuation = pick("attenuation");
    return ids;
}

std::string choose_custom_bank_seed(std::string_view map, std::span<const u32> stock) {
    const std::string base = std::string(map) + "_sounds";
    for (u32 salt = 0; salt <= kMaxBankSalt; ++salt) {
        std::string seed = salted(base, salt);
        const u32 id = codecs::wwise::wwise_id(seed);
        if (id != 0 && !std::ranges::binary_search(stock, id)) return seed;
    }
    return {};
}

std::string custom_sound_name_problem(std::string_view name, const SoundEventCatalog& stock, const CustomSoundSet& set) {
    if (!valid_name(name)) return "A sound name is 1 to 63 letters, digits or underscores.";
    const std::string folded = ascii_lower(name);
    // First: the editor's catalog also lists this project's sounds.
    for (const CustomSound& s : set.sounds) {
        if (ascii_lower(s.name) == folded) return "This project already has a sound named '" + s.name + "'.";
    }
    for (const SoundEvent& e : stock.events()) {
        if (!e.name.empty() && ascii_lower(e.name) == folded) return "'" + std::string(name) + "' is already the name of a game sound.";
    }
    return {};
}

CustomSoundIds rechoose_custom_sound_ids(const CustomSoundIds& current, std::string_view seed, std::string_view name, std::span<const u32> stock,
                                         std::span<const u32> taken) {
    struct Role { u32 CustomSoundIds::*id; std::string_view word; };
    constexpr Role kRoles[] = {{&CustomSoundIds::sound, "sound"}, {&CustomSoundIds::media, "media"}, {&CustomSoundIds::event, "event"},
                               {&CustomSoundIds::action, "action"}, {&CustomSoundIds::attenuation, "attenuation"}};
    const auto clear = [&](u32 id, std::span<const u32> chosen) {
        return id != 0 && !std::ranges::binary_search(stock, id) && std::ranges::find(taken, id) == taken.end() &&
               std::ranges::find(chosen, id) == chosen.end();
    };
    CustomSoundIds out = current;
    std::vector<u32> chosen;
    std::vector<const Role*> repick;
    for (const Role& role : kRoles) {
        if (clear(current.*role.id, chosen)) chosen.push_back(current.*role.id);
        else repick.push_back(&role);
    }
    for (const Role* role : repick) {
        const std::string base = std::string(seed) + "|" + std::string(name) + "|" + std::string(role->word);
        for (u32 salt = 0;; ++salt) {
            const u32 id = codecs::wwise::fnv1a32(salted(base, salt));
            if (!clear(id, chosen)) continue;
            out.*role->id = id;
            chosen.push_back(id);
            break;
        }
    }
    return out;
}

std::string rechoose_custom_bank_seed(std::string_view current, std::span<const u32> stock, std::span<const u32> taken) {
    std::string_view base = current;
    u32 salt = 0;
    if (const std::size_t hash = current.rfind('#'); hash != std::string_view::npos && parse_number(current.substr(hash + 1), salt)) {
        base = current.substr(0, hash);
    }
    for (++salt; salt <= kMaxBankSalt; ++salt) {
        std::string seed = salted(base, salt);
        const u32 id = codecs::wwise::wwise_id(seed);
        if (id != 0 && !std::ranges::binary_search(stock, id) && std::ranges::find(taken, id) == taken.end()) return seed;
    }
    return {};
}

std::vector<u32> custom_sound_ids_taken(const CustomSoundSet& set) {
    std::vector<u32> ids;
    if (set.bank_id != 0) ids.push_back(set.bank_id);
    for (const CustomSound& s : set.sounds) ids.insert(ids.end(), {s.ids.sound, s.ids.media, s.ids.event, s.ids.action, s.ids.attenuation});
    return ids;
}

}  // namespace echo::ui
