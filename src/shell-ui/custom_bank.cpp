#include <ui/custom_bank.hpp>

#include <algorithm>
#include <string>
#include <system_error>

#include <echo/codecs/wwise_bank_write.hpp>

namespace echo::ui {
namespace {

namespace wwise = codecs::wwise;

Diagnostic sound_refusal(const CustomSound& sound, std::string message) {
    return {Severity::Blocking, "UI.EXPORT.CUSTOM_SOUND", std::move(message), sound.name, {}};
}

Result<wwise::Pcm> read_sound_audio(const CustomSoundSet& set, const CustomSound& sound) {
    const std::filesystem::path wav = set.wav_path(sound);
    const std::string           where = path_utf8(wav);
    std::error_code             ec;
    if (set.project_dir.empty() || !std::filesystem::is_regular_file(wav, ec)) {
        return std::vector{sound_refusal(sound, "The project sound '" + sound.name + "' has no audio file: " + where +
                                                    " is missing. Put the WAV back there, or delete the sound and import it again.")};
    }
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(wav);
    if (!bytes.has_value()) {
        return std::vector{sound_refusal(sound, "The project sound '" + sound.name + "' could not be read from " + where + ".")};
    }
    Result<wwise::Pcm> pcm = wwise::read_wav(bytes.value());
    if (!pcm.has_value()) {
        std::string why;
        for (const Diagnostic& d : pcm.diagnostics()) why += " " + d.message;
        return std::vector{sound_refusal(sound, "The project sound '" + sound.name + "' cannot be used: " + where + " is not a WAV the editor reads." + why)};
    }
    return wwise::to_mono_48k(pcm.value());
}

}  // namespace

Result<std::optional<CustomBank>> build_custom_bank(const CustomSoundSet& set) {
    if (set.empty()) return std::optional<CustomBank>{};
    wwise::BankSpec        spec{set.bank_id, {}};
    std::vector<Diagnostic> refusals;
    CustomBank             bank{set.bank_name, {}, {}};
    for (const CustomSound& sound : set.sounds) {
        Result<wwise::Pcm> pcm = read_sound_audio(set, sound);
        if (!pcm.has_value()) {
            refusals.insert(refusals.end(), pcm.diagnostics().begin(), pcm.diagnostics().end());
            continue;
        }
        spec.sounds.push_back({sound.ids.sound, sound.ids.media, sound.ids.event, sound.ids.action, sound.ids.attenuation, sound.name,
                               std::move(pcm.value()), sound.volume_db, sound.positional_3d, sound.max_distance_m, sound.loop});
        bank.events.push_back(sound.ids.event);
    }
    if (!refusals.empty()) return refusals;
    Result<std::vector<u8>> built = wwise::build_bank(spec);
    if (!built.has_value()) {
        std::vector<Diagnostic> out(built.diagnostics().begin(), built.diagnostics().end());
        if (out.empty()) out.push_back({Severity::Blocking, "UI.EXPORT.CUSTOM_SOUND", "The project's sound bank could not be built.", {}, {}});
        return out;
    }
    bank.resource = wwise::wrap_resource(built.value());
    std::ranges::sort(bank.events);
    return std::optional<CustomBank>{std::move(bank)};
}

}  // namespace echo::ui
