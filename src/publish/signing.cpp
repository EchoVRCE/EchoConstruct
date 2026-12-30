#include <echo/publish/signing.hpp>

#include <algorithm>

#include <echo/foundation/work_counters.hpp>

#include "publish_internal.hpp"

namespace echo::publish {

std::filesystem::path credman_floor_file(const std::filesystem::path& settings_root, const std::array<u8, 8>& key_id, std::string_view channel) {
    return settings_root / "publish_floors" / (hex_of(key_id) + "." + std::string(channel) + ".floor");
}

ResolvedSigning resolve_signing_key(const SigningView& view, std::string_view channel) {
    ResolvedSigning out;
    out.state = ResolvedSigning::State::Waiting;
    const auto record_of = [&](const std::array<u8, 8>& id) -> const KeyRecord* {
        const auto it = std::find_if(view.keys.begin(), view.keys.end(), [&](const KeyRecord& k) { return k.id == id; });
        return it == view.keys.end() ? nullptr : &*it;
    };
    const auto bound = std::find_if(view.channels.begin(), view.channels.end(), [&](const ChannelRecord& c) { return c.name == channel; });
    const ChannelRecord* record = bound == view.channels.end() ? nullptr : &*bound;
    const bool players = perf::mutant("guard-on-name-main") ? channel == "main" : record && record->players;

    KeyRecord::Class cls = KeyRecord::Class::Own;
    if (record && record->key) {
        out.key = record_of(*record->key);
        if (!out.key) {
            out.findings.push_back(detail::blocking("PUBLISH.KEY_UNKNOWN", "Channel " + std::string(channel) + " is bound to key " +
                                                                               hex_of(*record->key) + ", which this PC has no record of. "
                                                                               "Import that key or choose another in Change signing key...",
                                                    std::string(channel)));
            return out;
        }
        if (record->previous && *record->previous != out.key->id)
            if (const KeyRecord* previous = record_of(*record->previous)) out.rotate_from = previous->public_line;
        if (out.key->store == KeyRecord::Store::Public) {
            out.state = ResolvedSigning::State::PublicOnly;
            return out;
        }
        cls = out.key->cls;
        out.floor_file = out.key->store == KeyRecord::Store::Credman ? credman_floor_file(view.settings_root, out.key->id, channel)
                                                                     : default_floor_file(out.key->file, channel);
    } else if (!view.legacy_key_file.empty()) {
        out.floor_file = default_floor_file(view.legacy_key_file, channel);
    } else {
        return out;
    }
    out.state = ResolvedSigning::State::Signer;

    if (!out.floor_file.is_absolute()) {
        out.findings.push_back(detail::blocking("PUBLISH.FLOOR_PATH", "The serial floor for channel " + std::string(channel) +
                                                                          " would not be at an absolute path, so it is not used; "
                                                                          "choose the key or the settings folder by its full path.",
                                                std::string(channel)));
        out.floor_file.clear();
    }
    if (cls != KeyRecord::Class::Official) {
        const char* what = cls == KeyRecord::Class::Test ? "a test key" : "your own key";
        if (players)
            out.findings.push_back(detail::blocking("PUBLISH.KEY_NOT_OFFICIAL", "Channel " + std::string(channel) +
                                                                                    " is the players' channel; only the official key signs it, "
                                                                                    "and this channel's key is " + what + ".",
                                                    std::string(channel)));
        else
            out.findings.push_back(Diagnostic{Severity::Info, "PUBLISH.KEY_OWN", std::string("Signed with ") + what + ", not the official one.",
                                              std::string(channel), std::nullopt});
    }
    return out;
}

}  // namespace echo::publish
